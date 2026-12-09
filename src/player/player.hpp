#pragma once

#include "media/source.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ph::player {

struct track_t {
    int64_t m_id = 0;
    std::string m_title;
    std::string m_language;
    bool m_external = false;
};

// Последнее известное состояние плеера (обновляется событиями бэкенда).
struct player_status_t {
    uint64_t m_load_generation = 0; // растёт с каждым load(); события старых загрузок отбрасываются
    bool m_has_media = false;       // файл открыт
    bool m_started = false;         // первый кадр после загрузки или перемотки показан
    bool m_paused = true;
    bool m_buffering = false;       // ожидание данных из сети
    bool m_seeking = false;
    bool m_eof = false;
    bool m_seekable = false;
    bool m_video_enabled = true;    // видеодорожка декодируется (см. set_video_enabled)
    double m_position = 0;
    int64_t m_position_time_us = 0; // локальное монотонное время замера позиции
    double m_duration = 0;
    // Начало файла в его метках времени. У перематываемого эфира (позиции — метки потока) —
    // начало окна перемотки; конец окна — m_start_time + m_duration.
    double m_start_time = 0;
    double m_speed = 1.0;
    double m_volume = 100;
    bool m_muted = false;
    double m_cache_seconds = 0;
    int m_buffering_percent = 100;
    std::string m_hwdec;            // текущее аппаратное декодирование ("no" — программное)
    std::string m_video_codec;
    int m_width = 0;
    int m_height = 0;
    double m_fps = 0;
    int64_t m_dropped_frames = 0;
    std::vector<track_t> m_audio_tracks;
    std::vector<track_t> m_sub_tracks;
    int64_t m_audio_id = 0;
    int64_t m_sub_id = 0;
    std::string m_error;

    // Позиция «сейчас» с экстраполяцией от последнего замера.
    double position_now(int64_t now_us) const {
        if (!m_has_media || m_paused || m_buffering || m_seeking || m_eof || !m_started) {
            return m_position;
        }
        return m_position + static_cast<double>(now_us - m_position_time_us) / 1e6 * m_speed;
    }
    bool stable() const { return m_has_media && m_started && !m_buffering && !m_seeking; }
};

// stream_failing — файл не завершился, но часть данных (например, отдельная аудиодорожка)
// подряд не загружается: воспроизведение идёт без звука или без видео, нужны новые ссылки.
enum class player_event_kind_t { loaded, restarted, ended, failed, stream_failing };

struct player_event_t {
    player_event_kind_t m_kind;
    uint64_t m_load_generation = 0;
    std::string m_message;
    bool m_http_forbidden = false; // 403/410: вероятно, истекла ссылка потока
};

struct load_options_t {
    double m_start = 0;
    bool m_paused = true;
    std::string m_http_proxy; // URL HTTP-прокси для этой загрузки (пусто — напрямую)
};

// Бэкенд воспроизведения. Не знает об источниках и синхронизации — только играет
// то, что передано в playback_request_t. Все методы вызываются из GUI-потока и не блокируют.
class player_t {
public:
    virtual ~player_t() = default;

    virtual uint64_t load(const media::playback_request_t& request, const load_options_t& options) = 0;
    virtual void stop() = 0;
    virtual void set_paused(bool paused) = 0;
    virtual void seek(double position) = 0;
    virtual void set_speed(double speed) = 0;
    virtual void set_volume(double volume) = 0;
    virtual void set_muted(bool muted) = 0;
    virtual void set_audio_track(int64_t id) = 0;
    virtual void set_subtitle_track(int64_t id) = 0; // 0 — выключить
    virtual void add_subtitle(const media::subtitle_option_t& subtitle) = 0;
    // Выключить видеодорожку, пока видео нигде не видно (окно свёрнуто): звук продолжается, а
    // декодирование и загрузка видео останавливаются. Действует и на следующие загрузки.
    virtual void set_video_enabled(bool enabled) = 0;

    // Разбирает накопленные события бэкенда; вызывать после пробуждения цикла.
    virtual void process_events() = 0;
    virtual const player_status_t& status() const = 0;
    virtual std::vector<player_event_t> take_events() = 0;
};

// Вывод видео в OpenGL. Отделён от player_t: альтернативный бэкенд может
// реализовать другой способ вывода (D3D11, Vulkan) без изменения логики приложения.
class gl_video_output_t {
public:
    virtual ~gl_video_output_t() = default;
    // Требует текущий GL-контекст.
    virtual bool init(void* (*get_proc_address)(void* ctx, const char* name), void* ctx) = 0;
    virtual void shutdown() = 0;
    // true, если готов новый кадр (вызывать после пробуждения цикла).
    virtual bool frame_pending() = 0;
    // wait_for_display_time: дождаться времени показа кадра — звук и видео совпадают точнее, но вызов
    // блокируется до нескольких десятков мс. Без ожидания — когда в том же цикле рисуются другие плееры.
    virtual void render(int fbo, int width, int height, bool wait_for_display_time) = 0;
    // Кадр поглощается без отрисовки (окно свёрнуто), чтобы плеер не ждал; времени показа не ждёт.
    virtual void skip_frame() = 0;
    virtual void report_swap() = 0;
};

} // namespace ph::player
