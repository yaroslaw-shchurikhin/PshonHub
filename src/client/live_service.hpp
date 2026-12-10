#pragma once

#include "client/room_client.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "live/codec.hpp"
#include "live/receiver.hpp"
#include "live/sender.hpp"
#include "platform/capture/capture.hpp"
#include "sources/live/live_source.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ph::client {

struct live_start_options_t {
    std::string m_source_id;   // из list_sources(); "test" — испытательный источник
    std::string m_name;        // название трансляции (пусто — имя участника)
    capture::audio_mode_t m_audio = capture::audio_mode_t::system;
    std::string m_audio_app;           // приложение при audio_mode_t::application
    bool m_include_own_audio = false;
    bool m_cursor = true;
    int m_width = 0;           // 0 — исходный размер
    int m_height = 0;
    double m_fps = 60;
    int64_t m_bitrate = 0;     // 0 — автоматически
    live::codec_preference_t m_codec = live::codec_preference_t::automatic;
    std::string m_encoder;     // пусто — автоматически
    bool m_hardware = true;
    live::quality_mode_t m_mode = live::quality_mode_t::balanced;
    bool m_hdr = false;
    int m_audio_bitrate = 128'000;
    bool m_relay_only = false; // только через TURN (адрес не виден зрителям)
};

enum class live_state_t { idle, preparing, starting, live };

struct live_caps_t {
    bool m_probing = false;
    bool m_decoders_ready = false; // декодеры известны: можно смотреть
    bool m_encoders_ready = false; // кодировщики проверены: можно транслировать
    bool m_backend_ok = false;
    std::string m_backend_error;
    capture::backend_caps_t m_backend;
    live::media_caps_t m_media;
    bool m_listing = false;
    std::vector<capture::source_t> m_sources;
    std::string m_sources_error;
};

struct live_watch_diag_t {
    std::string m_stream;
    std::string m_state; // пусто — идёт
    live::receiver_stats_t m_stats;
    double m_latency_ms = -1;
    double m_speed = 1;
    // Перезапуски с опорного кадра из-за отставания (регулятор задержки): плеер просмотра загружает
    // поток заново, подписка на эфир та же.
    uint64_t m_latency_restarts = 0;
};

// Кадр локального предпросмотра своего эфира (до старта или во время эфира): RGBA8, уменьшенный до
// размера предпросмотра. Без кодирования, сети и звука.
struct live_preview_frame_t {
    uint64_t m_serial = 0;
    int m_width = 0;
    int m_height = 0;
    int m_source_width = 0;
    int m_source_height = 0;
    std::vector<uint8_t> m_rgba;
};

// Прямые трансляции в клиенте: захват и отправка своей трансляции, соединения со
// трансляциями других участников для плеера. Методы — в GUI-потоке; захват, кодирование и
// сеть работают в своих потоках, блокирующие операции — в пуле.
class live_service_t {
public:
    using notify_t = std::function<void(const std::string& text, bool error)>;

    using backend_factory_t = std::function<std::unique_ptr<capture::backend_t>()>;

    live_service_t(room_client_t& room, worker_pool_t& pool, task_queue_t& main, notify_t notify,
                   backend_factory_t backend_factory = capture::make_backend);
    ~live_service_t();
    void shutdown();
    live_service_t(const live_service_t&) = delete;
    live_service_t& operator=(const live_service_t&) = delete;

    std::shared_ptr<sources::live_hub_t> hub() const;
    bool on_stream_error(int64_t seq, const std::string& code, const std::string& message);
    void on_stream_message(const std::string& type, const protocol::json_t& message);
    void tick(int64_t now_us);
    int64_t next_wakeup_ms() const;

    const live_caps_t& caps() const { return m_caps; }
    // Проверка возможностей (encoders — ещё и кодировщиков, это секунды) и список источников.
    void probe(bool encoders);
    void list_sources();

    live_state_t state() const { return m_state; }
    const std::string& stream_id() const { return m_stream_id; }
    const live_start_options_t& options() const { return m_options; }
    int64_t started_us() const { return m_started_us; }
    void start(const live_start_options_t& options);
    // Перезапуск уже идущего эфира с новыми параметрами: прежний захват останавливается до старта нового.
    void restart(const live_start_options_t& options);
    void stop();
    // Битрейт видео во время трансляции (0 — автоматически).
    void set_bitrate(int64_t bitrate);
    // Предпросмотр источника в диалоге до начала эфира (пустой source_id — остановить предпросмотр).
    void set_dialog_preview(const std::string& source_id, bool cursor);
    // Локальный предпросмотр уже идущего эфира (плитка на сцене или открытый диалог): кадры берутся
    // прямо из захвата без кодирования.
    void set_live_preview(bool active);
    // Забрать свежий кадр предпросмотра, если его номер больше last_serial.
    bool take_preview_frame(uint64_t& last_serial, live_preview_frame_t& out) const;
    bool preview_loading() const { return m_preview_loading; }
    const std::string& preview_error() const { return m_preview_error; }
    const live::sender_stats_t& sender_stats() const { return m_sender_stats; }
    std::vector<live_watch_diag_t> watch_diagnostics() const;
    // Сколько запросов просмотра (stream_watch) отправлено серверу с запуска: новая подписка на эфир
    // или переподключение. Перенос плитки между окнами его не меняет (проверяет самотест).
    uint64_t watch_requests() const { return m_watch_requests; }

    // Расчёт до начала: битрейт видео по параметрам (0 в options — автоматический), бит/с.
    int64_t planned_video_bitrate(const live_start_options_t& options, int source_width, int source_height) const;

private:
    struct feed_t;
    struct hub_state_t;
    struct watch_t;
    struct capture_sink_t;
    struct capture_start_t;
    struct preview_buffer_t;

    void start_with_cleanup(const live_start_options_t& options, std::shared_ptr<capture::session_t> old_capture,
                            std::shared_ptr<live::sender_t> old_sender);
    void stop_dialog_preview(bool submit_stop);
    void update_capture_rate();
    void sync_hub();
    void update_watches(int64_t now_us);
    void request_watch(watch_t& watch, int64_t now_us);
    void drop_receiver(watch_t& watch);
    void fail_watch(watch_t& watch, const std::string& reason);
    void on_session(const std::string& stream, const protocol::json_t& message);
    void announce();
    void finish_cancelled_start();
    void create_sender();
    void stop_local(const std::string& reason, bool notify_server);
    live::transport_config_t transport_from(const protocol::json_t& ice) const;
    protocol::json_t decode_caps() const;

    room_client_t& m_room;
    worker_pool_t& m_pool;
    task_queue_t& m_main;
    notify_t m_notify;
    backend_factory_t m_backend_factory;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    uint64_t m_watch_requests = 0;
    std::shared_ptr<std::atomic<int64_t>> m_clock_offset = std::make_shared<std::atomic<int64_t>>(0);
    std::shared_ptr<hub_state_t> m_hub;
    live_caps_t m_caps;
    std::shared_ptr<capture::backend_t> m_backend;
    std::shared_ptr<capture::backend_t> m_test_backend;

    // Своя трансляция.
    std::string m_room_id;
    live_state_t m_state = live_state_t::idle;
    live_start_options_t m_options;
    std::string m_stream_id;
    int64_t m_started_us = 0;
    std::shared_ptr<capture_sink_t> m_sink;
    std::shared_ptr<capture::session_t> m_capture;
    std::shared_ptr<capture_start_t> m_capture_start;
    std::shared_ptr<live::sender_t> m_sender;
    live::transport_config_t m_transport;
    live::sender_stats_t m_sender_stats;
    int64_t m_stats_us = 0;
    bool m_demand = false;
    bool m_live_preview = false;
    double m_capture_fps = 0;
    int m_announced_w = 0;
    int m_announced_h = 0;
    std::string m_announced_codec;
    uint64_t m_start_serial = 0;
    int64_t m_start_seq = 0;
    int64_t m_start_deadline_us = 0;
    int64_t m_cancelled_start_seq = 0;
    int64_t m_cancelled_start_deadline_us = 0;

    // Локальный предпросмотр (общий буфер для предпросмотра до старта и во время эфира).
    std::shared_ptr<preview_buffer_t> m_preview;
    std::string m_preview_source;
    bool m_preview_cursor = true;
    bool m_preview_loading = false;
    std::string m_preview_error;
    uint64_t m_preview_serial = 0;
    std::shared_ptr<capture::session_t> m_preview_capture;
    std::shared_ptr<capture_start_t> m_preview_start;
    std::shared_ptr<capture::backend_t> m_preview_test_backend;

    std::map<std::string, std::unique_ptr<watch_t>> m_watches;
};

} // namespace ph::client
