#include "live/receiver.hpp"

#include "core/log.hpp"
#include "core/time.hpp"
#include "protocol/codec.hpp"
#include "live/bitstream.hpp"

#include <algorithm>

namespace ph::live {

namespace {

constexpr std::string_view k_log = "live";
constexpr int64_t k_feedback_interval_us = 250'000;
constexpr int64_t k_keyframe_retry_us = 1'000'000;

} // namespace

receiver_t::receiver_t(receiver_config_t config, callbacks_t callbacks)
    : m_config(std::move(config)), m_callbacks(std::move(callbacks)), m_audio_only(m_config.m_audio_only) {
    m_pipe = std::make_shared<media::byte_pipe_t>(m_config.m_pipe_bytes);
    m_generation = 1;
}

receiver_t::~receiver_t() {
    std::shared_ptr<receive_peer_t> peer;
    std::vector<std::shared_ptr<receive_peer_t>> retired;
    {
        std::lock_guard lock(m_mutex);
        peer = std::move(m_peer);
        retired = std::move(m_retired);
        if (m_pipe) {
            m_pipe->close();
        }
    }
    if (peer) {
        peer->close();
    }
    for (auto& old : retired) {
        old->close();
    }
}

int64_t receiver_t::unwrap(uint32_t rtp, bool& have, uint32_t& last, int64_t& ext) {
    if (!have) {
        have = true;
        last = rtp;
        ext = rtp;
        return ext;
    }
    const auto delta = static_cast<int32_t>(rtp - last);
    ext += delta;
    last = rtp;
    return ext;
}

std::shared_ptr<receive_peer_t> receiver_t::create_peer(uint64_t peer_id) {
    peer_base_t::callbacks_t callbacks;
    callbacks.m_on_signal = [this](json_t message) {
        if (m_callbacks.m_on_signal) {
            m_callbacks.m_on_signal(std::move(message));
        }
    };
    callbacks.m_on_state = [this, peer_id](peer_state_t state) {
        {
            std::lock_guard lock(m_mutex);
            if (peer_id != m_peer_id) {
                return;
            }
        }
        log::info(k_log, "stream {}: {}", m_config.m_stream_id, to_string(state));
        if (m_callbacks.m_on_changed) {
            m_callbacks.m_on_changed();
        }
    };
    callbacks.m_on_control = [this, peer_id](const json_t& message) {
        std::lock_guard lock(m_mutex);
        if (peer_id == m_peer_id) {
            m_remote.apply_control(message);
        }
    };
    callbacks.m_on_control_open = [this, peer_id] {
        std::shared_ptr<receive_peer_t> peer;
        bool video = true;
        {
            std::lock_guard lock(m_mutex);
            if (peer_id != m_peer_id) {
                return;
            }
            peer = m_peer;
            video = !m_audio_only;
        }
        if (peer) {
            peer->send_control(json_t{{"t", "video"}, {"on", video}});
        }
    };
    receive_peer_t::media_callbacks_t media;
    media.m_on_video = [this, peer_id](std::vector<std::byte> data, uint32_t rtp, int64_t arrival) {
        on_video(peer_id, std::move(data), rtp, arrival);
    };
    media.m_on_audio = [this, peer_id](std::vector<std::byte> data, uint32_t rtp, int64_t arrival) {
        on_audio(peer_id, std::move(data), rtp, arrival);
    };
    media.m_on_video_frame_start = [this, peer_id](int64_t arrival, uint32_t rtp) {
        std::lock_guard lock(m_mutex);
        if (peer_id == m_peer_id && m_have_video_rtp) {
            const auto delta = static_cast<int32_t>(rtp - m_last_video_rtp);
            m_estimator.on_frame(arrival, (m_video_ext + delta) * 1000 / 90);
        }
    };
    media.m_on_video_bytes = [this, peer_id](int64_t arrival, size_t bytes) {
        std::lock_guard lock(m_mutex);
        if (peer_id == m_peer_id) {
            m_estimator.on_bytes(arrival, bytes);
        }
    };
    return std::make_shared<receive_peer_t>(m_config.m_transport, std::move(callbacks), std::move(media));
}

void receiver_t::handle_signal(const json_t& message) {
    protocol::field_reader_t fields(message);
    const auto type = fields.string("type", 16);
    if (type == "offer") {
        fields.string("sdp", protocol::limits::k_max_signal_bytes);
    }
    if (!fields.ok()) {
        return;
    }
    if (type == "offer") {
        const auto peer_id = ++m_next_peer_id;
        std::shared_ptr<receive_peer_t> candidate;
        try {
            candidate = create_peer(peer_id);
        } catch (const std::exception& e) {
            log::warn(k_log, "stream {}: cannot create receiver: {}", m_config.m_stream_id, e.what());
            return;
        }
        if (!candidate->handle_signal(message)) {
            return;
        }
        {
            std::lock_guard lock(m_mutex);
            if (m_peer) {
                m_retired.push_back(std::move(m_peer));
            }
            m_peer = std::move(candidate);
            m_peer_id = peer_id;
            m_remote = {};
            m_estimator = bandwidth_estimator_t{};
            m_prev_received = 0;
            m_prev_lost = 0;
            m_prev_frames = 0;
            m_prev_frames_us = 0;
            m_received_fps = 0;
            m_latency_ms = -1;
            m_last_feedback_us = 0;
            m_have_video_rtp = false;
            m_have_audio_rtp = false;
            restart_pipe_locked();
        }
        if (m_callbacks.m_on_changed) {
            m_callbacks.m_on_changed();
        }
        return;
    }
    std::shared_ptr<receive_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        peer = m_peer;
    }
    if (peer) {
        (void)peer->handle_signal(message);
    }
}

void receiver_t::restart_pipe_locked() {
    if (m_muxer || m_origin_capture_us) {
        if (m_pipe) {
            m_pipe->close();
        }
        m_pipe = std::make_shared<media::byte_pipe_t>(m_config.m_pipe_bytes);
        ++m_generation;
    }
    m_muxer.reset();
    m_origin_capture_us.reset();
    m_newest_pts_us = -1;
    m_last_write_us = 0;
    m_need_key = true;
    m_last_keyframe_request_us = 0;
}

bool receiver_t::ensure_muxer_locked(bool from_video_key) {
    if (m_muxer) {
        return true;
    }
    // Только звук — поток плеера без видеодорожки; при включении видео поток начнётся заново.
    std::optional<video_codec_t> codec;
    if (m_peer && !m_audio_only) {
        codec = m_peer->video_codec();
    }
    const bool audio = m_peer && m_peer->has_audio();
    // Размер до первого сообщения отправителя неизвестен; декодер берёт настоящий из потока.
    const int width = m_remote.m_width > 0 ? m_remote.m_width : 16;
    const int height = m_remote.m_height > 0 ? m_remote.m_height : 16;
    auto muxer = stream_muxer_t::open(m_pipe, codec, width, height, audio);
    if (!muxer) {
        if (!m_muxer_failed) {
            m_muxer_failed = true;
            log::error(k_log, "stream {}: {}", m_config.m_stream_id, muxer.error().m_message);
        }
        return false;
    }
    m_muxer_failed = false;
    m_muxer = std::move(*muxer);
    m_need_key = !from_video_key;
    return true;
}

void receiver_t::on_video(uint64_t peer_id, std::vector<std::byte> data, uint32_t rtp, int64_t arrival_us) {
    (void)arrival_us;
    bool changed = false;
    bool want_key = false;
    {
        std::lock_guard lock(m_mutex);
        if (peer_id != m_peer_id) {
            return;
        }
        const int64_t ext = unwrap(rtp, m_have_video_rtp, m_last_video_rtp, m_video_ext);
        const int64_t capture_us = ext * 1000 / 90;
        if (!m_peer || m_audio_only || m_paused) {
            return;
        }
        const auto codec = m_peer->video_codec();
        if (!codec) {
            return;
        }
        const bool key = is_keyframe(*codec, data);
        if (!m_muxer) {
            if (!key) {
                want_key = true;
            } else if (ensure_muxer_locked(true)) {
                m_origin_capture_us = capture_us;
                changed = true;
            }
        }
        if (m_muxer && m_need_key) {
            if (!key) {
                want_key = true;
            } else {
                m_need_key = false;
            }
        }
        if (m_muxer && !m_need_key && m_origin_capture_us) {
            if (!m_muxer->write_video(data, capture_us - *m_origin_capture_us, key)) {
                log::warn(k_log, "stream {}: player does not read, restarting stream", m_config.m_stream_id);
                ++m_resyncs;
                restart_pipe_locked();
                changed = true;
            } else {
                m_newest_pts_us = std::max(m_newest_pts_us, capture_us - *m_origin_capture_us);
                m_last_write_us = time::steady_us();
            }
        }
        const int64_t now = time::steady_us();
        if (want_key && now - m_last_keyframe_request_us < k_keyframe_retry_us) {
            want_key = false;
        } else if (want_key) {
            m_last_keyframe_request_us = now;
        }
    }
    if (want_key) {
        std::shared_ptr<receive_peer_t> peer;
        {
            std::lock_guard lock(m_mutex);
            if (peer_id == m_peer_id) {
                peer = m_peer;
            }
        }
        if (peer) {
            peer->request_keyframe();
        }
    }
    if (changed && m_callbacks.m_on_changed) {
        m_callbacks.m_on_changed();
    }
}

void receiver_t::on_audio(uint64_t peer_id, std::vector<std::byte> data, uint32_t rtp, int64_t arrival_us) {
    (void)arrival_us;
    bool changed = false;
    {
        std::lock_guard lock(m_mutex);
        if (peer_id != m_peer_id) {
            return;
        }
        const int64_t ext = unwrap(rtp, m_have_audio_rtp, m_last_audio_rtp, m_audio_ext);
        const int64_t capture_us = ext * 1000 / 48;
        if (!m_peer || m_paused) {
            return;
        }
        if (!m_muxer) {
            // Без видео (только звук или видео у отправителя нет) поток начинается со звука.
            const bool no_video = m_audio_only || !m_peer->video_codec();
            if (!no_video || !ensure_muxer_locked(false)) {
                return;
            }
            m_origin_capture_us = capture_us;
            changed = true;
        }
        if (!m_origin_capture_us) {
            return;
        }
        const int64_t pts = capture_us - *m_origin_capture_us;
        if (pts >= 0 && !m_muxer->write_audio(data, pts)) {
            ++m_resyncs;
            restart_pipe_locked();
            changed = true;
        } else if (pts >= 0) {
            m_newest_pts_us = std::max(m_newest_pts_us, pts);
            m_last_write_us = time::steady_us();
        }
    }
    if (changed && m_callbacks.m_on_changed) {
        m_callbacks.m_on_changed();
    }
}

bool remote_info_t::apply_control(const json_t& message) {
    protocol::field_reader_t fields(message);
    const auto type = fields.string("t", 16);
    auto remote = *this;
    if (type == "info") {
        remote.m_valid = true;
        remote.m_epoch_server_us = fields.integer("epoch", -INT64_MAX / 2, INT64_MAX / 2, false);
        remote.m_codec = fields.string("codec", protocol::limits::k_max_stream_codec, false);
        remote.m_encoder = fields.string("enc", 256, false);
        remote.m_hardware = fields.boolean("hw", false);
        remote.m_width = static_cast<int>(fields.integer("w", 0, 32768, false));
        remote.m_height = static_cast<int>(fields.integer("h", 0, 32768, false));
        remote.m_fps = fields.number("fps", 0, 1000, false);
        remote.m_audio = fields.boolean("audio", false);
    } else if (type == "st") {
        remote.m_capture_fps = fields.number("cap", 0, 1000, false);
        remote.m_encoded_fps = fields.number("enc_fps", 0, 1000, false);
        remote.m_encode_ms = fields.number("enc_ms", 0, 10'000, false);
        remote.m_target_bps = fields.integer("bps", 0, 100'000'000'000, false);
        const auto w = fields.integer("w", 0, 32768, false);
        const auto h = fields.integer("h", 0, 32768, false);
        if (w > 0 && h > 0) {
            remote.m_width = static_cast<int>(w);
            remote.m_height = static_cast<int>(h);
        }
    } else {
        return false;
    }
    if (!fields.ok()) {
        return false;
    }
    *this = std::move(remote);
    return true;
}

void receiver_t::tick(int64_t now_us) {
    std::shared_ptr<receive_peer_t> peer;
    std::vector<std::shared_ptr<receive_peer_t>> retired;
    {
        std::lock_guard lock(m_mutex);
        peer = m_peer;
        retired = std::move(m_retired);
        m_retired.clear();
    }
    for (auto& old : retired) {
        old->close();
    }
    if (!peer) {
        return;
    }
    peer->service();
    const auto peer_stats = peer->stats();
    if (peer_stats.m_rtt_ms >= 0) {
        peer->set_rtt(peer_stats.m_rtt_ms * 1000);
    }
    const auto video = peer->video_stats();
    json_t feedback;
    bool want_key = false;
    {
        std::lock_guard lock(m_mutex);
        const uint64_t received = video.m_packets - std::min(video.m_packets, m_prev_received);
        const uint64_t lost = video.m_lost - std::min(video.m_lost, m_prev_lost);
        m_prev_received = video.m_packets;
        m_prev_lost = video.m_lost;
        m_estimator.on_loss(now_us, received + lost, lost);
        m_estimator.update(now_us);
        if (m_prev_frames_us == 0 || now_us - m_prev_frames_us >= 1'000'000) {
            if (m_prev_frames_us > 0) {
                m_received_fps = static_cast<double>(video.m_frames - std::min(video.m_frames, m_prev_frames)) * 1e6 /
                                 static_cast<double>(now_us - m_prev_frames_us);
            }
            m_prev_frames = video.m_frames;
            m_prev_frames_us = now_us;
        }
        if (now_us - m_last_feedback_us >= k_feedback_interval_us) {
            m_last_feedback_us = now_us;
            feedback = json_t{{"t", "fb"},
                              {"bw", m_estimator.estimate_bps()},
                              {"loss", m_estimator.loss_ratio()},
                              {"jit", video.m_jitter_ms},
                              {"lat", m_latency_ms}};
        }
        if (!m_muxer && !m_audio_only && peer_stats.m_state == peer_state_t::connected &&
            now_us - m_last_keyframe_request_us > k_keyframe_retry_us) {
            m_last_keyframe_request_us = now_us;
            want_key = true;
        }
    }
    if (!feedback.is_null()) {
        peer->send_control(feedback);
    }
    if (want_key) {
        peer->request_keyframe();
    }
}

std::shared_ptr<media::byte_pipe_t> receiver_t::pipe() const {
    std::lock_guard lock(m_mutex);
    return m_pipe;
}

uint64_t receiver_t::pipe_generation() const {
    std::lock_guard lock(m_mutex);
    return m_generation;
}

bool receiver_t::waiting_for_data(double position_s, int64_t now_us) const {
    std::lock_guard lock(m_mutex);
    return m_newest_pts_us >= 0 && position_s * 1e6 >= static_cast<double>(m_newest_pts_us) - 1000.0 &&
           now_us - m_last_write_us >= 100'000;
}

std::optional<int64_t> receiver_t::origin_server_us() const {
    std::lock_guard lock(m_mutex);
    if (!m_origin_capture_us || !m_remote.m_valid || m_remote.m_epoch_server_us == 0) {
        return std::nullopt;
    }
    return m_remote.m_epoch_server_us + *m_origin_capture_us;
}

bool receiver_t::started() const {
    std::lock_guard lock(m_mutex);
    return m_muxer != nullptr;
}

void receiver_t::set_audio_only(bool audio_only) {
    std::shared_ptr<receive_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        if (m_audio_only == audio_only) {
            return;
        }
        m_audio_only = audio_only;
        if (!audio_only) {
            m_need_key = true;
            if (m_muxer && !m_muxer->has_video()) {
                restart_pipe_locked();
            }
        }
        peer = m_peer;
    }
    if (peer) {
        peer->send_control(json_t{{"t", "video"}, {"on", !audio_only}});
        if (!audio_only) {
            peer->request_keyframe();
        }
    }
}

void receiver_t::set_paused(bool paused) {
    std::lock_guard lock(m_mutex);
    m_paused = paused;
}

void receiver_t::resync() {
    {
        std::lock_guard lock(m_mutex);
        ++m_resyncs;
        restart_pipe_locked();
    }
    std::shared_ptr<receive_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        peer = m_peer;
    }
    if (peer) {
        peer->request_keyframe();
    }
}

void receiver_t::report_latency(double latency_ms) {
    std::lock_guard lock(m_mutex);
    m_latency_ms = latency_ms;
}

receiver_stats_t receiver_t::stats() const {
    receiver_stats_t stats;
    std::shared_ptr<receive_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        peer = m_peer;
        stats.m_remote = m_remote;
        stats.m_receive_bps = m_estimator.receive_rate_bps();
        stats.m_estimate_bps = m_estimator.estimate_bps();
        stats.m_loss = m_estimator.loss_ratio();
        stats.m_received_fps = m_received_fps;
        stats.m_pipe_bytes = m_pipe ? m_pipe->buffered() : 0;
        stats.m_resyncs = m_resyncs;
    }
    if (peer) {
        stats.m_peer = peer->stats();
        stats.m_video = peer->video_stats();
        stats.m_audio = peer->audio_stats();
    }
    return stats;
}

} // namespace ph::live
