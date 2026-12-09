#pragma once

#include "player/player.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct mpv_handle;
struct mpv_render_context;
struct mpv_stream_cb_info;

namespace ph::player {

struct mpv_config_t {
    std::string m_hwdec = "auto-safe";
    int m_cache_mib = 150;
    double m_readahead_seconds = 20;
    std::string m_log_level = "warn";
    std::string m_vo = "libmpv"; // "null" — без вывода изображения (проверки без окна)
    std::string m_ao;            // пусто — по умолчанию; "null" — без звука
    // Кадр отдаётся к отрисовке не раньше времени показа, и отрисовка его не ждёт (video-timing-offset=0).
    // Нужно плеерам, которые рисуются в одном потоке с другими: ожидание одного (до 50 мс) задерживает
    // кадры остальных, и эфир с частотой выше частоты цикла отстаёт.
    bool m_render_without_wait = false;
};

// Бэкенд на libmpv. Видео выводится через Render API в FBO приложения.
// Правило Render API: GUI-поток рендерит кадры, поэтому все команды mpv отправляются
// асинхронно, а состояние читается только из событий observe_property —
// блокирующих вызовов mpv из GUI-потока нет.
class mpv_player_t final : public player_t, public gl_video_output_t {
public:
    // wakeup вызывается из потоков mpv; должен только будить цикл событий.
    mpv_player_t(mpv_config_t config, std::function<void()> wakeup);
    ~mpv_player_t() override;

    mpv_player_t(const mpv_player_t&) = delete;
    mpv_player_t& operator=(const mpv_player_t&) = delete;

    bool ok() const { return m_mpv != nullptr; }

    // Linux: дисплей X11/Wayland для аппаратного декодирования VA-API с interop (до init()).
    void set_x11_display(void* display) { m_x11_display = display; }
    void set_wayland_display(void* display) { m_wl_display = display; }
    std::string version() const;

    uint64_t load(const media::playback_request_t& request, const load_options_t& options) override;
    void stop() override;
    void set_paused(bool paused) override;
    void seek(double position) override;
    void set_speed(double speed) override;
    void set_volume(double volume) override;
    void set_muted(bool muted) override;
    void set_video_enabled(bool enabled) override;
    void set_audio_track(int64_t id) override;
    void set_subtitle_track(int64_t id) override;
    void add_subtitle(const media::subtitle_option_t& subtitle) override;
    void process_events() override;
    const player_status_t& status() const override { return m_status; }
    std::vector<player_event_t> take_events() override;

    bool init(void* (*get_proc_address)(void* ctx, const char* name), void* ctx) override;
    void shutdown() override;
    bool frame_pending() override;
    void render(int fbo, int width, int height, bool wait_for_display_time) override;
    void skip_frame() override;
    void report_swap() override;

    // Сборка EDL-адреса из раздельных потоков (видео + аудио). Открыто для тестов.
    static std::string build_url(const media::playback_request_t& request);
    static std::string build_stream_lavf_options(int64_t http_chunk_size);

private:
    void command(std::initializer_list<const char*> args);
    void set_string(const char* name, const std::string& value);
    void set_flag(const char* name, bool value);
    void set_double(const char* name, double value);
    void note_network_error(const std::string& text);
    void cancel_pipes();
    static int open_pipe(void* self, char* uri, mpv_stream_cb_info* info);

    // Потоки внутри процесса (playback_request_t::m_pipe) по номеру загрузки: mpv открывает их
    // по адресу phpipe://<номер> из своего потока демультиплексора.
    std::mutex m_pipes_mutex;
    std::map<uint64_t, std::shared_ptr<media::byte_pipe_t>> m_pipes;
    // Уже открытые mpv пайпы — держим слабые ссылки, чтобы прервать чтение до mpv_render_context_free.
    std::vector<std::weak_ptr<media::byte_pipe_t>> m_open_pipes;

    mpv_handle* m_mpv = nullptr;
    mpv_render_context* m_render = nullptr;
    std::pair<void* (*)(void*, const char*), void*> m_proc_address{nullptr, nullptr};
    void* m_x11_display = nullptr;
    void* m_wl_display = nullptr;
    std::function<void()> m_wakeup;
    player_status_t m_status;
    std::vector<player_event_t> m_events;
    bool m_load_pending = false;
    bool m_has_curl_max_request_size = false;
    bool m_last_error_forbidden = false;
    std::string m_last_error_log;
    // Серия сетевых ошибок во время воспроизведения (см. stream_failing).
    int64_t m_net_errors_first_us = 0;
    int64_t m_net_errors_last_us = 0;
    int m_net_errors = 0;
    bool m_stream_failing_reported = false;
};

} // namespace ph::player
