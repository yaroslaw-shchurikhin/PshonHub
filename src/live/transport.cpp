#include "live/transport.hpp"

#include "core/log.hpp"
#include "core/time.hpp"
#include "protocol/codec.hpp"

#include <rtc/rtc.hpp>

#include <cmath>
#include <format>
#include <cstdlib>
#include <random>
#include <utility>

namespace ph::live {

namespace {

constexpr std::string_view k_log = "live";
constexpr int k_pt_h264 = 96;
constexpr int k_pt_hevc = 97;
constexpr int k_pt_av1 = 98;
constexpr int k_pt_opus = 111;
constexpr size_t k_nack_store = 2048;
constexpr int64_t k_min_pli_interval_us = 300'000;
constexpr size_t k_max_signal_candidates = 64;
// Полезная нагрузка RTP с запасом под заголовки SRTP, расширения и туннели (VPN, PPPoE).
constexpr size_t k_max_fragment = 1180;

void init_logger() {
    static std::once_flag once;
    std::call_once(once, [] {
        // PH_RTC_LOG=verbose — подробный журнал ICE/DTLS для диагностики соединений.
        const char* env = std::getenv("PH_RTC_LOG");
        const bool verbose = env && std::string_view(env) == "verbose";
        rtc::InitLogger(verbose ? rtc::LogLevel::Verbose : rtc::LogLevel::Warning,
                        [](rtc::LogLevel level, const std::string& message) {
                            log::write(level <= rtc::LogLevel::Warning ? log::level_t::warn : log::level_t::info, "rtc",
                                       message);
                        });
    });
}

uint32_t random_u32() {
    static thread_local std::mt19937 rng(std::random_device{}());
    return rng();
}

rtc::Configuration make_configuration(const transport_config_t& config) {
    rtc::Configuration cfg;
    for (const auto& server : config.m_ice) {
        try {
            rtc::IceServer ice(server.m_url);
            if (!server.m_username.empty()) {
                ice.username = server.m_username;
                ice.password = server.m_credential;
            }
            cfg.iceServers.push_back(std::move(ice));
        } catch (const std::exception& e) {
            log::warn(k_log, "ICE server {} ignored: {}", server.m_url, e.what());
        }
    }
    cfg.iceTransportPolicy = config.m_relay_only ? rtc::TransportPolicy::Relay : rtc::TransportPolicy::All;
    cfg.mtu = 1280;
    if (!config.m_bind_address.empty()) {
        cfg.bindAddress = config.m_bind_address;
    }
    return cfg;
}

peer_state_t map_state(rtc::PeerConnection::State state) {
    switch (state) {
    case rtc::PeerConnection::State::New:
    case rtc::PeerConnection::State::Connecting: return peer_state_t::connecting;
    case rtc::PeerConnection::State::Connected: return peer_state_t::connected;
    case rtc::PeerConnection::State::Disconnected: return peer_state_t::disconnected;
    case rtc::PeerConnection::State::Failed: return peer_state_t::failed;
    case rtc::PeerConnection::State::Closed: return peer_state_t::closed;
    }
    return peer_state_t::connecting;
}

const char* candidate_type(rtc::Candidate::Type type) {
    switch (type) {
    case rtc::Candidate::Type::Host: return "host";
    case rtc::Candidate::Type::ServerReflexive: return "srflx";
    case rtc::Candidate::Type::PeerReflexive: return "prflx";
    case rtc::Candidate::Type::Relayed: return "relay";
    case rtc::Candidate::Type::Unknown: break;
    }
    return "unknown";
}

std::optional<video_codec_t> codec_of(const std::string& format) {
    if (format == "H264" || format == "h264") {
        return video_codec_t::h264;
    }
    if (format == "H265" || format == "h265") {
        return video_codec_t::hevc;
    }
    if (format == "AV1" || format == "av1") {
        return video_codec_t::av1;
    }
    return std::nullopt;
}

int payload_type(video_codec_t codec) {
    switch (codec) {
    case video_codec_t::h264: return k_pt_h264;
    case video_codec_t::hevc: return k_pt_hevc;
    case video_codec_t::av1: return k_pt_av1;
    }
    return k_pt_h264;
}

// Диагностика: отбрасывает долю исходящих пакетов видео до шифрования — как потеря в сети.
// Повторы по NACK идут в обход этого звена (через обработчик повторов), поэтому доходят.
class loss_simulator_t final : public rtc::MediaHandler {
public:
    explicit loss_simulator_t(double ratio) : m_ratio(ratio) {}
    void outgoing(rtc::message_vector& messages, const rtc::message_callback&) override {
        std::erase_if(messages, [this](const rtc::message_ptr& message) {
            if (message->type == rtc::Message::Control) {
                return false;
            }
            m_random ^= m_random << 13;
            m_random ^= m_random >> 7;
            m_random ^= m_random << 17;
            return static_cast<double>(m_random % 1'000'000) < m_ratio * 1'000'000;
        });
    }

private:
    double m_ratio = 0;
    uint64_t m_random = 0x9E3779B97F4A7C15ULL;
};

} // namespace

const char* to_string(peer_state_t state) {
    switch (state) {
    case peer_state_t::connecting: return "connecting";
    case peer_state_t::connected: return "connected";
    case peer_state_t::disconnected: return "disconnected";
    case peer_state_t::failed: return "failed";
    case peer_state_t::closed: return "closed";
    }
    return "unknown";
}

const char* to_string(route_t route) {
    switch (route) {
    case route_t::unknown: return "unknown";
    case route_t::direct: return "direct";
    case route_t::relay: return "relay";
    }
    return "unknown";
}

// ---- общая часть ---------------------------------------------------------------

peer_base_t::peer_base_t(const transport_config_t& config, callbacks_t callbacks) : m_callbacks(std::move(callbacks)) {
    init_logger();
    m_pc = std::make_shared<rtc::PeerConnection>(make_configuration(config));
    m_pc->onStateChange([this](rtc::PeerConnection::State state) {
        const auto mapped = map_state(state);
        m_state = mapped;
        if (m_callbacks.m_on_state) {
            m_callbacks.m_on_state(mapped);
        }
    });
    m_pc->onLocalDescription([this](rtc::Description description) {
        std::lock_guard lock(m_mutex);
        m_pending_description = json_t{{"type", description.typeString()}, {"sdp", std::string(description)}};
    });
    m_pc->onLocalCandidate([this](rtc::Candidate candidate) {
        std::lock_guard lock(m_mutex);
        if (m_pending_candidates.size() < k_max_signal_candidates) {
            m_pending_candidates.push_back(json_t{{"c", std::string(candidate)}, {"mid", candidate.mid()}});
        }
    });
    m_pc->onGatheringStateChange([this](rtc::PeerConnection::GatheringState state) {
        if (state == rtc::PeerConnection::GatheringState::Complete) {
            std::lock_guard lock(m_mutex);
            m_gathering_done = true;
        }
    });
}

peer_base_t::~peer_base_t() {
    close();
}

void peer_base_t::close() {
    if (m_closing.exchange(true)) {
        return;
    }
    // Колбэки ссылаются на this: отключаются до закрытия, чтобы поток libdatachannel их не вызвал.
    m_pc->onStateChange(nullptr);
    m_pc->onLocalDescription(nullptr);
    m_pc->onLocalCandidate(nullptr);
    m_pc->onGatheringStateChange(nullptr);
    m_pc->onDataChannel(nullptr);
    m_pc->onTrack(nullptr);
    detach_media();
    std::shared_ptr<rtc::DataChannel> channel;
    {
        std::lock_guard lock(m_mutex);
        channel = std::move(m_control);
    }
    if (channel) {
        channel->onOpen(nullptr);
        channel->onMessage(nullptr);
    }
    try {
        m_pc->close();
    } catch (const std::exception& e) {
        log::debug(k_log, "close: {}", e.what());
    }
    m_state = peer_state_t::closed;
}

void peer_base_t::attach_control(std::shared_ptr<rtc::DataChannel> channel) {
    {
        std::lock_guard lock(m_mutex);
        if (m_closing || m_control) {
            return;
        }
        m_control = channel;
    }
    channel->onOpen([this] {
        if (m_callbacks.m_on_control_open) {
            m_callbacks.m_on_control_open();
        }
    });
    channel->onMessage([this](rtc::message_variant data) {
        const auto* text = std::get_if<std::string>(&data);
        if (!text || text->size() > 16 * 1024 || !m_callbacks.m_on_control) {
            return;
        }
        auto message = json_t::parse(*text, nullptr, false);
        if (message.is_object()) {
            m_callbacks.m_on_control(message);
        }
    });
}

status_t peer_base_t::handle_signal(const json_t& message) {
    protocol::field_reader_t fields(message);
    const auto type = fields.string("type", 16);
    try {
        if (type == "offer" || type == "answer") {
            auto sdp = fields.string("sdp", protocol::limits::k_max_signal_bytes);
            if (!fields.ok()) {
                return make_error(errc_t::parse, "invalid SDP field");
            }
            m_pc->setRemoteDescription(rtc::Description(std::move(sdp), type));
            return {};
        }
        if (type == "candidates") {
            const auto* list = fields.array("list", k_max_signal_candidates);
            fields.boolean("done", false);
            if (!list || !fields.ok()) {
                return make_error(errc_t::parse, "invalid ICE candidate list");
            }
            std::vector<rtc::Candidate> candidates;
            for (const auto& entry : *list) {
                protocol::field_reader_t candidate(entry);
                auto text = candidate.string("c", protocol::limits::k_max_signal_bytes);
                auto mid = candidate.string("mid", 256, false);
                if (!candidate.ok()) {
                    return make_error(errc_t::parse, "invalid ICE candidate");
                }
                candidates.emplace_back(std::move(text), std::move(mid));
            }
            for (auto& candidate : candidates) {
                m_pc->addRemoteCandidate(std::move(candidate));
            }
            return {};
        }
    } catch (const std::exception& e) {
        log::warn(k_log, "bad signaling message ({}): {}", type, e.what());
        return make_error(errc_t::parse, e.what());
    }
    return make_error(errc_t::parse, "invalid signaling type");
}

void peer_base_t::flush_signals() {
    json_t description;
    json_t candidates;
    {
        std::lock_guard lock(m_mutex);
        if (!m_pending_description.is_null()) {
            description = std::exchange(m_pending_description, {});
            m_description_sent = true;
        }
        if (m_description_sent && !m_done_sent && (!m_pending_candidates.empty() || m_gathering_done)) {
            candidates = json_t{{"type", "candidates"}, {"list", std::move(m_pending_candidates)}, {"done", m_gathering_done}};
            m_pending_candidates.clear();
            m_done_sent = m_gathering_done;
        }
    }
    if (m_callbacks.m_on_signal) {
        if (!description.is_null()) {
            m_callbacks.m_on_signal(std::move(description));
        }
        if (!candidates.is_null()) {
            m_callbacks.m_on_signal(std::move(candidates));
        }
    }
}

void peer_base_t::send_control(const json_t& message) {
    std::shared_ptr<rtc::DataChannel> channel;
    {
        std::lock_guard lock(m_mutex);
        channel = m_control;
    }
    if (!channel) {
        return;
    }
    try {
        if (channel->isOpen()) {
            channel->send(message.dump());
        }
    } catch (const std::exception& e) {
        log::debug(k_log, "control send: {}", e.what());
    }
}

peer_stats_t peer_base_t::stats() const {
    peer_stats_t stats;
    stats.m_state = m_state.load();
    if (!m_pc) {
        return stats;
    }
    rtc::Candidate local;
    rtc::Candidate remote;
    if (m_pc->getSelectedCandidatePair(&local, &remote)) {
        stats.m_local_type = candidate_type(local.type());
        stats.m_remote_type = candidate_type(remote.type());
        stats.m_route = local.type() == rtc::Candidate::Type::Relayed || remote.type() == rtc::Candidate::Type::Relayed
                            ? route_t::relay
                            : route_t::direct;
        stats.m_ipv6 = remote.family() == rtc::Candidate::Family::Ipv6;
    }
    if (const auto rtt = m_pc->rtt()) {
        stats.m_rtt_ms = rtt->count();
    }
    stats.m_bytes_sent = m_pc->bytesSent() + m_media_bytes_sent->load();
    stats.m_bytes_received = m_pc->bytesReceived() + m_media_bytes_received->load();
    return stats;
}

// ---- отправитель -----------------------------------------------------------------

namespace {

// Последнее звено цепочки отправки: считает байты RTP/RTCP, фактически ушедшие в транспорт
// (счётчики PeerConnection учитывают только канал данных).
class byte_counter_t final : public rtc::MediaHandler {
public:
    explicit byte_counter_t(std::shared_ptr<std::atomic<uint64_t>> bytes) : m_bytes(std::move(bytes)) {}
    void outgoing(rtc::message_vector& messages, const rtc::message_callback&) override {
        uint64_t total = 0;
        for (const auto& message : messages) {
            total += message->size();
        }
        *m_bytes += total;
    }

private:
    std::shared_ptr<std::atomic<uint64_t>> m_bytes;
};

} // namespace

struct send_peer_t::keyframe_callback_t {
    rtc::synchronized_callback<> m_callback;
};

send_peer_t::send_peer_t(const transport_config_t& config, const send_peer_config_t& media, callbacks_t callbacks,
                         std::function<void()> on_keyframe_request)
    : peer_base_t(config, std::move(callbacks)), m_media(media) {
    const std::string msid = "ph-" + m_media.m_cname;
    if (m_media.m_video) {
        const auto codec = *m_media.m_video;
        const uint32_t ssrc = random_u32() | 1;
        rtc::Description::Video description("video", rtc::Description::Direction::SendOnly);
        switch (codec) {
        case video_codec_t::h264:
            description.addH264Codec(k_pt_h264, "profile-level-id=640034;packetization-mode=1;level-asymmetry-allowed=1");
            break;
        case video_codec_t::hevc: description.addH265Codec(k_pt_hevc); break;
        case video_codec_t::av1: description.addAV1Codec(k_pt_av1); break;
        }
        description.addSSRC(ssrc, m_media.m_cname, msid, "video");
        m_video = m_pc->addTrack(description);
        auto rtp = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, m_media.m_cname, payload_type(codec),
                                                                 rtc::RtpPacketizer::VideoClockRate);
        rtp->startTimestamp = 0;
        std::shared_ptr<rtc::RtpPacketizer> packetizer;
        switch (codec) {
        case video_codec_t::h264:
            packetizer = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, rtp, k_max_fragment);
            break;
        case video_codec_t::hevc:
            packetizer = std::make_shared<rtc::H265RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, rtp, k_max_fragment);
            break;
        case video_codec_t::av1:
            packetizer = std::make_shared<rtc::AV1RtpPacketizer>(rtc::AV1RtpPacketizer::Packetization::TemporalUnit, rtp,
                                                                 k_max_fragment);
            break;
        }
        packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtp));
        packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>(k_nack_store));
        m_keyframe_callback = std::make_shared<keyframe_callback_t>();
        m_keyframe_callback->m_callback = std::move(on_keyframe_request);
        packetizer->addToChain(std::make_shared<rtc::PliHandler>([callback = m_keyframe_callback] {
            callback->m_callback();
        }));
        m_pacing = std::make_shared<rtc::PacingHandler>(20'000'000.0, std::chrono::milliseconds(2), 4096);
        m_pacing->onOverflow([overflows = m_overflows] { ++*overflows; });
        if (config.m_debug_loss > 0) {
            packetizer->addToChain(std::make_shared<loss_simulator_t>(config.m_debug_loss));
        }
        // Счётчик до равномерной отправки: она отправляет пакеты по таймеру в обход следующих звеньев.
        packetizer->addToChain(std::make_shared<byte_counter_t>(m_media_bytes_sent));
        packetizer->addToChain(m_pacing);
        m_video->setMediaHandler(packetizer);
    }
    if (m_media.m_audio) {
        const uint32_t ssrc = random_u32() | 1;
        rtc::Description::Audio description("audio", rtc::Description::Direction::SendOnly);
        description.addOpusCodec(k_pt_opus, "minptime=10;useinbandfec=1;stereo=1;sprop-stereo=1");
        description.addSSRC(ssrc, m_media.m_cname, msid, "audio");
        m_audio = m_pc->addTrack(description);
        auto rtp = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, m_media.m_cname, k_pt_opus, k_audio_rate);
        rtp->startTimestamp = 0;
        auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(rtp);
        packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtp));
        packetizer->addToChain(std::make_shared<byte_counter_t>(m_media_bytes_sent));
        m_audio->setMediaHandler(packetizer);
    }
    attach_control(m_pc->createDataChannel("ctl"));
}

send_peer_t::~send_peer_t() {
    close();
}

void send_peer_t::detach_media() {
    if (m_keyframe_callback) {
        m_keyframe_callback->m_callback = nullptr;
    }
}

void send_peer_t::start() {
    try {
        m_pc->setLocalDescription(rtc::Description::Type::Offer);
    } catch (const std::exception& e) {
        log::warn(k_log, "offer: {}", e.what());
        m_state = peer_state_t::failed;
    }
}

bool send_peer_t::video_open() const {
    return m_video && m_video->isOpen();
}

bool send_peer_t::audio_open() const {
    return m_audio && m_audio->isOpen();
}

void send_peer_t::send_video(const encoded_frame_t& frame, uint32_t rtp_timestamp) {
    if (!video_open()) {
        return;
    }
    try {
        rtc::FrameInfo info(rtp_timestamp);
        info.isKeyFrame = frame.m_key;
        m_video->sendFrame(frame.m_data->data(), frame.m_data->size(), info);
    } catch (const std::exception& e) {
        log::debug(k_log, "send video: {}", e.what());
    }
}

void send_peer_t::send_audio(const encoded_audio_t& frame, uint32_t rtp_timestamp) {
    if (!audio_open()) {
        return;
    }
    try {
        m_audio->sendFrame(frame.m_data->data(), frame.m_data->size(), rtc::FrameInfo(rtp_timestamp));
    } catch (const std::exception& e) {
        log::debug(k_log, "send audio: {}", e.what());
    }
}

void send_peer_t::set_pacing(int64_t bps) {
    if (m_pacing) {
        // Запас над битрейтом кодировщика: опорный кадр уходит за несколько кадровых интервалов.
        m_pacing->setBitrate(static_cast<double>(std::max<int64_t>(bps, 500'000)) * 2.0);
    }
}

// ---- зритель ---------------------------------------------------------------------

struct receive_media_state_t {
    std::mutex m_mutex;
    receive_peer_t::media_callbacks_t m_callbacks;
    std::atomic<int64_t> m_rtt_us{50'000};
};

// Собирает кадры до депакетизатора: упорядочение, NACK, PLI после потерь, статистика.
class receive_handler_t final : public rtc::MediaHandler {
public:
    receive_handler_t(assembler_config_t config, bool video, std::shared_ptr<receive_media_state_t> media,
                      std::shared_ptr<std::atomic<uint64_t>> bytes)
        : m_assembler(config), m_video(video), m_media(std::move(media)), m_bytes(std::move(bytes)) {}

    void incoming(rtc::message_vector& messages, const rtc::message_callback& send) override {
        const int64_t now = time::steady_us();
        rtc::message_vector out;
        std::vector<uint32_t> frame_starts;
        size_t video_bytes = 0;
        std::vector<uint16_t> nacks;
        bool keyframe = false;
        rtc::SSRC ssrc = 0;
        {
            std::lock_guard lock(m_mutex);
            for (auto& message : messages) {
                if (message->type == rtc::Message::Control) {
                    out.push_back(std::move(message));
                    continue;
                }
                if (message->size() < sizeof(rtc::RtpHeader)) {
                    continue;
                }
                *m_bytes += message->size();
                const auto* header = reinterpret_cast<const rtc::RtpHeader*>(message->data());
                ssrc = header->ssrc();
                m_ssrc = ssrc;
                const uint32_t ts = header->timestamp();
                update_jitter(ts, now);
                if (m_video) {
                    if (!m_have_ts || ts != m_last_frame_ts) {
                        m_have_ts = true;
                        m_last_frame_ts = ts;
                        frame_starts.push_back(ts);
                    }
                    video_bytes += message->size();
                }
                const auto bytes = message->size();
                m_assembler.push(header->seqNumber(), ts, m_video ? header->marker() != 0 : true,
                                 std::move(message), now, bytes);
            }
            m_assembler.poll(now);
            for (auto& frame : m_assembler.take_frames()) {
                for (auto& packet : frame) {
                    out.push_back(std::move(packet));
                }
            }
            nacks = m_assembler.take_nacks(now, m_media->m_rtt_us.load());
            keyframe = m_assembler.take_keyframe_request();
            ssrc = m_ssrc;
        }
        if (m_video) {
            std::lock_guard lock(m_media->m_mutex);
            const auto& callbacks = m_media->m_callbacks;
            if (callbacks.m_on_video_frame_start) {
                for (const auto ts : frame_starts) {
                    callbacks.m_on_video_frame_start(now, ts);
                }
            }
            if (video_bytes > 0 && callbacks.m_on_video_bytes) {
                callbacks.m_on_video_bytes(now, video_bytes);
            }
        }
        messages.swap(out);
        if (!nacks.empty() && ssrc != 0) {
            auto message = rtc::make_message(rtc::RtcpNack::Size(static_cast<unsigned>(nacks.size())), rtc::Message::Control);
            auto* nack = reinterpret_cast<rtc::RtcpNack*>(message->data());
            unsigned int count = 0;
            uint16_t pid = 0;
            for (const uint16_t seq : nacks) {
                nack->addMissingPacket(&count, &pid, seq);
            }
            nack->preparePacket(ssrc, count);
            message->resize(rtc::RtcpNack::Size(count));
            m_nacked += nacks.size();
            send(message);
        }
        if (keyframe) {
            m_keyframe_wanted = true;
        }
    }

    bool take_keyframe_wanted() { return m_keyframe_wanted.exchange(false); }

    receive_stats_t stats() const {
        std::lock_guard lock(m_mutex);
        const auto& s = m_assembler.stats();
        receive_stats_t out;
        out.m_packets = s.m_received;
        out.m_lost = s.m_lost;
        out.m_recovered = s.m_recovered;
        out.m_frames = s.m_frames;
        out.m_dropped_frames = s.m_dropped_frames;
        out.m_nacked = m_nacked.load();
        out.m_jitter_ms = m_jitter / (m_video ? 90.0 : 48.0);
        return out;
    }

private:
    // Межпакетный джиттер по RFC 3550 (A.8) в единицах метки времени.
    void update_jitter(uint32_t ts, int64_t now_us) {
        const double rate = m_video ? 90'000.0 : 48'000.0;
        const double arrival = static_cast<double>(now_us) * rate / 1e6;
        const double transit = arrival - static_cast<double>(ts);
        if (m_have_transit) {
            double d = transit - m_last_transit;
            // Пакеты одного кадра имеют одну метку, разница прихода внутри кадра — не джиттер сети.
            if (ts != m_last_transit_ts) {
                d = std::abs(d);
                m_jitter += (d - m_jitter) / 16.0;
            }
        }
        m_have_transit = true;
        m_last_transit = transit;
        m_last_transit_ts = ts;
    }

    mutable std::mutex m_mutex;
    frame_assembler_t<rtc::message_ptr> m_assembler;
    bool m_video;
    std::shared_ptr<receive_media_state_t> m_media;
    std::shared_ptr<std::atomic<uint64_t>> m_bytes;
    rtc::SSRC m_ssrc = 0;
    bool m_have_ts = false;
    uint32_t m_last_frame_ts = 0;
    bool m_have_transit = false;
    double m_last_transit = 0;
    uint32_t m_last_transit_ts = 0;
    double m_jitter = 0;
    std::atomic<bool> m_keyframe_wanted{false};
    std::atomic<uint64_t> m_nacked{0};
};

receive_peer_t::receive_peer_t(const transport_config_t& config, callbacks_t callbacks, media_callbacks_t media)
    : peer_base_t(config, std::move(callbacks)), m_media(std::make_shared<receive_media_state_t>()) {
    m_media->m_callbacks = std::move(media);
    m_pc->onTrack([this](std::shared_ptr<rtc::Track> track) { on_track(std::move(track)); });
    m_pc->onDataChannel([this](std::shared_ptr<rtc::DataChannel> channel) {
        if (channel->label() == "ctl") {
            attach_control(std::move(channel));
        }
    });
}

receive_peer_t::~receive_peer_t() {
    close();
}

void receive_peer_t::detach_media() {
    std::lock_guard lock(m_media->m_mutex);
    m_media->m_callbacks = {};
}

void receive_peer_t::on_track(std::shared_ptr<rtc::Track> track) {
    const auto description = track->description();
    if (description.type() == "video") {
        std::optional<video_codec_t> codec;
        for (const int pt : description.payloadTypes()) {
            if (const auto* map = description.rtpMap(pt)) {
                if ((codec = codec_of(map->format))) {
                    break;
                }
            }
        }
        if (!codec) {
            log::warn(k_log, "offered video codec is not supported");
            return;
        }
        std::shared_ptr<rtc::MediaHandler> depacketizer;
        switch (*codec) {
        case video_codec_t::h264: depacketizer = std::make_shared<rtc::H264RtpDepacketizer>(); break;
        case video_codec_t::hevc: depacketizer = std::make_shared<rtc::H265RtpDepacketizer>(); break;
        case video_codec_t::av1: depacketizer = std::make_shared<rtc::AV1RtpDepacketizer>(); break;
        }
        assembler_config_t assembler;
        auto handler = std::make_shared<receive_handler_t>(assembler, true, m_media, m_media_bytes_received);
        track->setMediaHandler(depacketizer);
        track->chainMediaHandler(handler);
        track->chainMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
        track->onFrame([media = m_media](rtc::binary data, rtc::FrameInfo info) {
            std::lock_guard lock(media->m_mutex);
            if (media->m_callbacks.m_on_video) {
                media->m_callbacks.m_on_video(std::move(data), info.timestamp, time::steady_us());
            }
        });
        std::lock_guard lock(m_tracks_mutex);
        m_video = std::move(track);
        m_video_codec = codec;
        m_video_handler = std::move(handler);
    } else if (description.type() == "audio") {
        assembler_config_t assembler;
        assembler.m_nack = false;
        assembler.m_max_wait_us = 40'000;
        auto handler = std::make_shared<receive_handler_t>(assembler, false, m_media, m_media_bytes_received);
        track->setMediaHandler(std::make_shared<rtc::OpusRtpDepacketizer>());
        track->chainMediaHandler(handler);
        track->chainMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
        track->onFrame([media = m_media](rtc::binary data, rtc::FrameInfo info) {
            std::lock_guard lock(media->m_mutex);
            if (media->m_callbacks.m_on_audio) {
                media->m_callbacks.m_on_audio(std::move(data), info.timestamp, time::steady_us());
            }
        });
        std::lock_guard lock(m_tracks_mutex);
        m_audio = std::move(track);
        m_audio_handler = std::move(handler);
    }
}

std::optional<video_codec_t> receive_peer_t::video_codec() const {
    std::lock_guard lock(m_tracks_mutex);
    return m_video_codec;
}

bool receive_peer_t::has_audio() const {
    std::lock_guard lock(m_tracks_mutex);
    return m_audio != nullptr;
}

void receive_peer_t::set_rtt(int64_t rtt_us) {
    m_media->m_rtt_us = std::clamp<int64_t>(rtt_us, 1'000, 2'000'000);
}

void receive_peer_t::request_keyframe() {
    std::shared_ptr<rtc::Track> video;
    {
        std::lock_guard lock(m_tracks_mutex);
        video = m_video;
        if (m_video_handler) {
            m_video_handler->take_keyframe_wanted();
        }
    }
    const int64_t now = time::steady_us();
    if (!video || now - m_last_pli_us.load() < k_min_pli_interval_us) {
        return;
    }
    m_last_pli_us = now;
    try {
        if (video->isOpen()) {
            video->requestKeyframe();
        }
    } catch (const std::exception& e) {
        log::debug(k_log, "keyframe request: {}", e.what());
    }
}

void receive_peer_t::service() {
    flush_signals();
    std::shared_ptr<receive_handler_t> handler;
    {
        std::lock_guard lock(m_tracks_mutex);
        handler = m_video_handler;
    }
    if (handler && handler->take_keyframe_wanted()) {
        request_keyframe();
    }
}

receive_stats_t receive_peer_t::video_stats() const {
    std::shared_ptr<receive_handler_t> handler;
    {
        std::lock_guard lock(m_tracks_mutex);
        handler = m_video_handler;
    }
    return handler ? handler->stats() : receive_stats_t{};
}

receive_stats_t receive_peer_t::audio_stats() const {
    std::shared_ptr<receive_handler_t> handler;
    {
        std::lock_guard lock(m_tracks_mutex);
        handler = m_audio_handler;
    }
    return handler ? handler->stats() : receive_stats_t{};
}

} // namespace ph::live
