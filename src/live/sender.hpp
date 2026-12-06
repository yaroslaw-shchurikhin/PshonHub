#pragma once

#include "core/worker_pool.hpp"
#include "live/audio_encoder.hpp"
#include "live/codec.hpp"
#include "live/transport.hpp"
#include "live/video_encoder.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ph::live {

struct sender_config_t {
    std::string m_stream_id;
    codec_preference_t m_codec = codec_preference_t::automatic;
    std::string m_encoder;          // имя кодировщика FFmpeg; пусто — автоматически
    bool m_hardware = true;         // false — только программное кодирование
    int m_width = 0;                // 0 — исходный размер
    int m_height = 0;
    double m_fps = 60;
    int64_t m_bitrate = 0;          // 0 — автоматически по размеру и частоте
    quality_mode_t m_mode = quality_mode_t::balanced;
    bool m_hdr = false;
    bool m_audio = true;
    int m_audio_bitrate = 128'000;
    transport_config_t m_transport;
    media_caps_t m_caps;
};

struct viewer_caps_t {
    std::vector<decode_cap_t> m_decoders;
    bool m_audio_only = false;
};

struct sender_viewer_stats_t {
    std::string m_id;
    peer_stats_t m_peer;
    std::string m_codec;
    bool m_video = true;
    int64_t m_estimate_bps = 0;   // оценка зрителя (измерена у него)
    double m_loss = 0;
    double m_jitter_ms = 0;
    double m_latency_ms = -1;     // оценка задержки у зрителя
    int m_restarts = 0;
};

struct sender_group_stats_t {
    video_codec_t m_codec = video_codec_t::h264;
    std::string m_encoder_label;
    std::string m_encoder_name;
    bool m_hardware = false;
    bool m_zero_copy = false;
    int m_width = 0;
    int m_height = 0;
    double m_encoded_fps = 0;
    double m_encode_ms = 0;
    int64_t m_target_bps = 0;
    int64_t m_max_bps = 0;
    int64_t m_actual_bps = 0;
    bool m_capped = false;         // постоянное качество, m_target_bps — потолок
    uint64_t m_dropped_frames = 0; // кадры захвата, не дошедшие до кодировщика (он был занят)
    int m_viewers = 0;
    std::string m_error;
};

struct sender_stats_t {
    double m_capture_fps = 0;
    double m_unchanged_fps = 0;   // из них кадров без изменений (не кодируются и не отправляются)
    int m_capture_width = 0;
    int m_capture_height = 0;
    std::vector<sender_group_stats_t> m_groups;
    std::vector<sender_viewer_stats_t> m_viewers;
    int64_t m_outgoing_bps = 0;   // все соединения вместе, измерено
    int64_t m_audio_bps = 0;
    bool m_active = false;        // кодирование идёт (есть зрители)
};

// Отправитель трансляции: принимает кадры захвата, кодирует (один кодировщик на кодек, кадры
// общие для всех зрителей с этим кодеком) и отправляет каждому зрителю по его соединению.
// Медленный зритель не задерживает остальных: у каждого своя очередь равномерной отправки.
// Без зрителей кодирование останавливается, кодировщики освобождаются.
class sender_t {
public:
    struct callbacks_t {
        // Любой поток; сообщение сигнализации для зрителя (интеграция пересылает его через сервер).
        std::function<void(const std::string& viewer, json_t message)> m_on_signal;
        // Нужны ли кадры захвата (есть зрители с видео).
        std::function<void(bool needed)> m_on_demand;
        std::function<void()> m_on_changed;
    };

    sender_t(sender_config_t config, callbacks_t callbacks);
    ~sender_t();
    sender_t(const sender_t&) = delete;
    sender_t& operator=(const sender_t&) = delete;

    // Поток захвата.
    void push_video(const capture::video_frame_t& frame);
    void push_audio(const capture::audio_frame_t& frame);

    // Поток интеграции (GUI).
    void add_viewer(const std::string& viewer, const viewer_caps_t& caps);
    void remove_viewer(const std::string& viewer);
    void handle_signal(const std::string& viewer, const json_t& message);
    void set_clock_offset(int64_t server_minus_steady_us);
    void set_bitrate(int64_t bitrate);
    void set_transport(const transport_config_t& transport);
    void tick(int64_t now_us);

    sender_stats_t stats() const;
    size_t viewer_count() const;
    // Расчётный исходящий поток при n зрителях (до начала трансляции).
    static int64_t estimate_outgoing(int64_t video_bps, int audio_bps, int viewers);

private:
    struct group_t;
    struct viewer_t;

    void group_loop(group_t& group);
    static void retire_group(group_t& group);
    void ensure_group(video_codec_t codec, const encoder_desc_t& encoder);
    void connect_viewer(const std::string& id);
    void on_control(const std::string& viewer, const json_t& message);
    void request_keyframe(video_codec_t codec, bool viewer_waiting = false);
    void update_rates(int64_t now_us, std::vector<std::pair<std::shared_ptr<send_peer_t>, int64_t>>& pacing);
    json_t viewer_info(const viewer_t& viewer);
    void send_stats();
    int64_t max_bitrate(const group_t& group) const;
    uint32_t video_rtp(int64_t capture_us) const;
    uint32_t audio_rtp(int64_t capture_us) const;
    void notify_changed();

    sender_config_t m_config;
    callbacks_t m_callbacks;
    const int64_t m_epoch_us;
    std::atomic<int64_t> m_manual_bitrate;
    std::atomic<int64_t> m_clock_offset_us{0};

    mutable std::mutex m_mutex;
    std::map<std::string, std::unique_ptr<viewer_t>> m_viewers;
    std::map<video_codec_t, std::shared_ptr<group_t>> m_groups;
    worker_pool_t m_retirement{1};
    std::unique_ptr<audio_encoder_t> m_audio;
    std::mutex m_audio_mutex;
    std::string m_audio_error;

    // Частота захвата (измеряется по приходящим кадрам).
    int64_t m_capture_window_start_us = 0;
    int m_capture_frames = 0;
    int m_unchanged_frames = 0;
    double m_capture_fps = 0;
    double m_unchanged_fps = 0;
    // Предыдущий кадр захвата в памяти процесса — для пропуска одинаковых кадров.
    std::mutex m_previous_mutex;
    std::optional<capture::video_frame_t> m_previous;
    size_t m_diff_row = 0;
    std::atomic<double> m_capture_fps_now{0};
    int m_capture_width = 0;
    int m_capture_height = 0;
    uint64_t m_audio_bytes = 0;
    int64_t m_audio_bps = 0;
    uint64_t m_bytes_sent_prev = 0;
    int64_t m_bytes_sent_prev_us = 0;
    int64_t m_outgoing_bps = 0;
    int64_t m_last_stats_us = 0;
    std::atomic<bool> m_demand{false};
    bool m_refresh_capture = false;
};

} // namespace ph::live
