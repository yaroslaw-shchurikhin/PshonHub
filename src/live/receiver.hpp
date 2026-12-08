#pragma once

#include "live/rate_control.hpp"
#include "live/stream_muxer.hpp"
#include "live/transport.hpp"
#include "media/byte_pipe.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace ph::live {

struct receiver_config_t {
    std::string m_stream_id;
    transport_config_t m_transport;
    bool m_audio_only = false;
    size_t m_pipe_bytes = 16 * 1024 * 1024;
};

// Сведения от отправителя (канал управления): что он кодирует и чем.
struct remote_info_t {
    bool m_valid = false;
    std::string m_codec;
    std::string m_encoder;
    bool m_hardware = false;
    int m_width = 0;
    int m_height = 0;
    double m_fps = 0;
    bool m_audio = false;
    int64_t m_epoch_server_us = 0; // серверное время нулевой метки RTP отправителя
    // Последняя статистика отправителя.
    double m_capture_fps = 0;
    double m_encoded_fps = 0;
    double m_encode_ms = 0;
    int64_t m_target_bps = 0;

    bool apply_control(const json_t& message);
};

struct receiver_stats_t {
    peer_stats_t m_peer;
    remote_info_t m_remote;
    receive_stats_t m_video;
    receive_stats_t m_audio;
    int64_t m_receive_bps = 0;  // измерено
    int64_t m_estimate_bps = 0; // оценка пропускной способности (отправлена отправителю)
    double m_loss = 0;
    double m_received_fps = 0;  // собранные кадры
    size_t m_pipe_bytes = 0;    // ещё не прочитано плеером
    int m_resyncs = 0;
};

// Зритель трансляции: соединение с отправителем, сборка кадров, поток NUT для плеера, оценка
// пропускной способности и обратная связь отправителю.
class receiver_t {
public:
    struct callbacks_t {
        std::function<void(json_t message)> m_on_signal; // любой поток
        std::function<void()> m_on_changed;              // новый поток для плеера, смена состояния
    };

    receiver_t(receiver_config_t config, callbacks_t callbacks);
    ~receiver_t();
    receiver_t(const receiver_t&) = delete;
    receiver_t& operator=(const receiver_t&) = delete;

    // Сигнализация и tick вызываются из одного управляющего потока.
    void handle_signal(const json_t& message);
    void tick(int64_t now_us);

    // Поток для плеера. Номер растёт при каждом новом потоке (после перезапуска с опорного кадра).
    std::shared_ptr<media::byte_pipe_t> pipe() const;
    uint64_t pipe_generation() const;
    // Серверное время момента захвата, соответствующего нулевой позиции текущего потока (мкс);
    // nullopt — поток ещё не начался или неизвестно время отправителя.
    std::optional<int64_t> origin_server_us() const;
    bool started() const;

    void set_audio_only(bool audio_only);
    // Плеер на паузе: пришедшее не пишется в его поток (см. media::live_feed_t::set_paused).
    void set_paused(bool paused);
    // Начать новый поток с ближайшего опорного кадра (плеер отстал или потерял поток).
    void resync();
    void report_latency(double latency_ms);
    // Плеер дошёл до последних записанных данных (position_s — позиция от нулевой метки), а новых
    // нет дольше 100 мс: автор не присылает кадров (экран не меняется) или сеть задержала поток.
    bool waiting_for_data(double position_s, int64_t now_us) const;
    receiver_stats_t stats() const;

private:
    void on_video(uint64_t peer_id, std::vector<std::byte> data, uint32_t rtp, int64_t arrival_us);
    void on_audio(uint64_t peer_id, std::vector<std::byte> data, uint32_t rtp, int64_t arrival_us);
    std::shared_ptr<receive_peer_t> create_peer(uint64_t peer_id);
    void restart_pipe_locked();
    bool ensure_muxer_locked(bool from_video_key);
    static int64_t unwrap(uint32_t rtp, bool& have, uint32_t& last, int64_t& ext);

    receiver_config_t m_config;
    callbacks_t m_callbacks;
    std::shared_ptr<receive_peer_t> m_peer;
    std::vector<std::shared_ptr<receive_peer_t>> m_retired;

    mutable std::mutex m_mutex;
    uint64_t m_next_peer_id = 0;
    uint64_t m_peer_id = 0;
    remote_info_t m_remote;
    std::shared_ptr<media::byte_pipe_t> m_pipe;
    uint64_t m_generation = 0;
    std::unique_ptr<stream_muxer_t> m_muxer;
    std::optional<int64_t> m_origin_capture_us; // время захвата (от эпохи отправителя) нулевой позиции
    int64_t m_newest_pts_us = -1;  // самая поздняя метка, записанная в поток плеера
    int64_t m_last_write_us = 0;   // когда это было (steady)
    bool m_need_key = true;
    bool m_audio_only = false;
    bool m_paused = false;
    bool m_muxer_failed = false;
    int m_resyncs = 0;

    bool m_have_video_rtp = false;
    uint32_t m_last_video_rtp = 0;
    int64_t m_video_ext = 0;
    bool m_have_audio_rtp = false;
    uint32_t m_last_audio_rtp = 0;
    int64_t m_audio_ext = 0;

    bandwidth_estimator_t m_estimator;
    uint64_t m_prev_received = 0;
    uint64_t m_prev_lost = 0;
    uint64_t m_prev_frames = 0;
    int64_t m_prev_frames_us = 0;
    double m_received_fps = 0;
    double m_latency_ms = -1;
    int64_t m_last_feedback_us = 0;
    int64_t m_last_keyframe_request_us = 0;
};

} // namespace ph::live
