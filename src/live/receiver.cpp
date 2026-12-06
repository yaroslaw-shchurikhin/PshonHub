#include "live/receiver.hpp"

#include "core/log.hpp"
#include "core/time.hpp"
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

void receiver_t::create_peer() {
    peer_base_t::callbacks_t callbacks;
    callbacks.m_on_signal = [this](json_t message) {
        if (m_callbacks.m_on_signal) {
            m_callbacks.m_on_signal(std::move(message));
        }
    };
    callbacks.m_on_state = [this](peer_state_t state) {
        log::info(k_log, "stream {}: {}", m_config.m_stream_id, to_string(state));
        if (m_callbacks.m_on_changed) {
            m_callbacks.m_on_changed();
        }
    };
    callbacks.m_on_control = [this](const json_t& message) { on_control(message); };
    callbacks.m_on_control_open = [this] {
        std::shared_ptr<receive_peer_t> peer;
        bool video = true;
        {
            std::lock_guard lock(m_mutex);
            peer = m_peer;
            video = !m_audio_only;
        }
        if (peer) {
            peer->send_control(json_t{{"t", "video"}, {"on", video}});
        }
    };
    receive_peer_t::media_callbacks_t media;
    media.m_on_video = [this](std::vector<std::byte> data, uint32_t rtp, int64_t arrival) {
        on_video(std::move(data), rtp, arrival);
    };
    media.m_on_audio = [this](std::vector<std::byte> data, uint32_t rtp, int64_t arrival) {
        on_audio(std::move(data), rtp, arrival);
    };
    media.m_on_video_frame_start = [this](int64_t arrival, uint32_t rtp) {
        std::lock_guard lock(m_mutex);
        if (m_have_video_rtp) {
            const auto delta = static_cast<int32_t>(rtp - m_last_video_rtp);
            m_estimator.on_frame(arrival, (m_video_ext + delta) * 1000 / 90);
        }
    };
    media.m_on_video_bytes = [this](int64_t arrival, size_t bytes) {
        std::lock_guard lock(m_mutex);
        m_estimator.on_bytes(arrival, bytes);
    };
    auto peer = std::make_shared<receive_peer_t>(m_config.m_transport, std::move(callbacks), std::move(media));
    std::lock_guard lock(m_mutex);
    if (m_peer) {
        m_retired.push_back(std::move(m_peer));
    }
    m_peer = std::move(peer);
}

void receiver_t::handle_signal(const json_t& message) {
    const std::string type = message.is_object() ? message.value("type", "") : "";
    if (type == "offer") {
        // Новое предложение — новое соединение (отправитель восстанавливает связь после сбоя).
        create_peer();
        std::lock_guard lock(m_mutex);
        m_have_video_rtp = false;
        m_have_audio_rtp = false;
        restart_pipe_locked();
    }
    std::shared_ptr<receive_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        peer = m_peer;
    }
    if (peer) {
        peer->handle_signal(message);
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

void receiver_t::on_video(std::vector<std::byte> data, uint32_t rtp, int64_t arrival_us) {
    (void)arrival_us;
    bool changed = false;
    bool want_key = false;
    {
        std::lock_guard lock(m_mutex);
        const int64_t ext = unwrap(rtp, m_have_video_rtp, m_last_video_rtp, m_video_ext);
        const int64_t capture_us = ext * 1000 / 90;
        if (!m_peer || m_audio_only) {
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
            peer = m_peer;
        }
        if (peer) {
            peer->request_keyframe();
        }
    }
    if (changed && m_callbacks.m_on_changed) {
        m_callbacks.m_on_changed();
    }
}

void receiver_t::on_audio(std::vector<std::byte> data, uint32_t rtp, int64_t arrival_us) {
    (void)arrival_us;
    bool changed = false;
    {
        std::lock_guard lock(m_mutex);
        const int64_t ext = unwrap(rtp, m_have_audio_rtp, m_last_audio_rtp, m_audio_ext);
        const int64_t capture_us = ext * 1000 / 48;
        if (!m_peer) {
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

void receiver_t::on_control(const json_t& message) {
    const std::string type = message.value("t", "");
    std::lock_guard lock(m_mutex);
    if (type == "info") {
        m_remote.m_valid = true;
        m_remote.m_epoch_server_us = message.value("epoch", int64_t{0});
        m_remote.m_codec = message.value("codec", "");
        m_remote.m_encoder = message.value("enc", "");
        m_remote.m_hardware = message.value("hw", false);
        m_remote.m_width = std::clamp(message.value("w", 0), 0, 32768);
        m_remote.m_height = std::clamp(message.value("h", 0), 0, 32768);
        m_remote.m_fps = std::clamp(message.value("fps", 0.0), 0.0, 1000.0);
        m_remote.m_audio = message.value("audio", false);
    } else if (type == "st") {
        m_remote.m_capture_fps = std::clamp(message.value("cap", 0.0), 0.0, 1000.0);
        m_remote.m_encoded_fps = std::clamp(message.value("enc_fps", 0.0), 0.0, 1000.0);
        m_remote.m_encode_ms = std::clamp(message.value("enc_ms", 0.0), 0.0, 10'000.0);
        m_remote.m_target_bps = std::clamp<int64_t>(message.value("bps", int64_t{0}), 0, 100'000'000'000);
        const int w = message.value("w", 0);
        const int h = message.value("h", 0);
        if (w > 0 && h > 0) {
            m_remote.m_width = std::min(w, 32768);
            m_remote.m_height = std::min(h, 32768);
        }
    }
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
