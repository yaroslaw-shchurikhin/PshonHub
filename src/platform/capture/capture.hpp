#pragma once

#include "core/cancel.hpp"
#include "core/result.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Захват экрана, окон и звука средствами ОС. Остальной код видит только этот интерфейс:
// кадры с метками времени steady_us (core/time.hpp) и звук в float.
namespace ph::capture {

enum class source_kind_t { display, window, application, portal };

struct source_t {
    std::string m_id;     // стабилен в пределах сеанса ОС
    source_kind_t m_kind = source_kind_t::display;
    std::string m_title;  // название дисплея или заголовок окна
    std::string m_app;    // приложение-владелец (окна и приложения)
    int m_width = 0;      // размер в пикселях (0 — станет известен при захвате)
    int m_height = 0;
    double m_refresh = 0; // частота обновления дисплея, Гц (0 — неизвестна)
    bool m_hdr = false;   // источник может отдавать HDR
};

enum class pixel_format_t { bgra, nv12, p010 };
// Где лежат пиксели: в памяти процесса или в объекте графической подсистемы ОС.
enum class frame_storage_t { cpu, cv_pixel_buffer };

struct cpu_view_t {
    pixel_format_t m_format = pixel_format_t::bgra;
    const uint8_t* m_planes[2] = {nullptr, nullptr};
    int m_strides[2] = {0, 0};
};

enum class color_t { bt709, bt2020_pq };

// Кадр живёт, пока жив m_hold; m_map_cpu даёт доступ к пикселям из памяти процесса
// (для кадров GPU — копирование или отображение памяти, это дороже).
struct video_frame_t {
    int64_t m_capture_us = 0;
    int m_width = 0;
    int m_height = 0;
    pixel_format_t m_format = pixel_format_t::bgra;
    frame_storage_t m_storage = frame_storage_t::cpu;
    color_t m_color = color_t::bt709;
    bool m_full_range = false;
    void* m_native = nullptr; // CVPixelBufferRef при cv_pixel_buffer
    cpu_view_t m_cpu;         // при cpu
    std::function<bool(cpu_view_t& view)> m_map_cpu;
    std::shared_ptr<void> m_hold;
};

struct audio_frame_t {
    int64_t m_capture_us = 0; // момент первого отсчёта
    int m_sample_rate = 48000;
    int m_channels = 2;
    std::vector<float> m_samples; // чередующиеся каналы
};

enum class audio_mode_t { none, system, application };

struct options_t {
    std::string m_source_id;
    int m_width = 0; // 0 — исходный размер источника
    int m_height = 0;
    double m_fps = 60;
    bool m_cursor = true;
    audio_mode_t m_audio = audio_mode_t::system;
    std::string m_audio_app; // при audio_mode_t::application — идентификатор приложения из list_sources
    // Не захватывать звук самого PshonHub (иначе зрители слышат эхо комнаты).
    bool m_exclude_own_audio = true;
    bool m_hdr = false;
    cancel_token_t m_cancel;
};

// Колбэки вызываются из потоков захвата и не должны блокировать надолго.
struct callbacks_t {
    std::function<void(const video_frame_t&)> m_on_video;
    std::function<void(const audio_frame_t&)> m_on_audio;
    // Источник закрыт, дисплей отключён, разрешение отозвано и т. п.
    std::function<void(std::string reason)> m_on_stopped;
};

class session_t {
public:
    virtual ~session_t() = default;
    virtual audio_mode_t audio_mode() const { return audio_mode_t::none; }
    virtual bool excludes_own_audio() const { return false; }
    // 0 — приостановить доставку кадров (зрителей нет); звук продолжается.
    virtual void set_frame_rate(double fps) = 0;
    // Повторить последний кадр (для опорного кадра на статичном экране).
    virtual void repeat_last_frame() = 0;
    virtual void stop() = 0;
};

struct backend_caps_t {
    std::string m_name; // "ScreenCaptureKit", "Windows Graphics Capture", "PipeWire"
    bool m_displays = false;
    bool m_windows = false;
    bool m_applications = false;
    bool m_system_audio = false;
    bool m_application_audio = false;
    bool m_exclude_own_audio = false;
    bool m_hdr = false;
    bool m_scaling = false;  // захват сам уменьшает кадр до заданного размера
    bool m_zero_copy = false; // кадры передаются кодировщику без копирования в память процесса
    bool m_system_picker = false; // источник выбирается в окне ОС (портал), а не в списке приложения
};

class backend_t {
public:
    virtual ~backend_t() = default;
    virtual backend_caps_t caps() const = 0;
    // Блокирующие методы — только из рабочих потоков.
    virtual result_t<std::vector<source_t>> list_sources() = 0;
    virtual result_t<std::unique_ptr<session_t>> start(const options_t& options, callbacks_t callbacks) = 0;
};

std::unique_ptr<backend_t> make_backend();
// Испытательный источник: движущаяся картинка и тон 440 Гц (тесты, самотест, отладка без экрана).
std::unique_ptr<backend_t> make_test_backend();

// Аппаратное декодирование, которое предоставляет ОС (VideoToolbox, D3D11, VA-API).
struct hw_decode_t {
    bool m_h264 = false;
    bool m_hevc = false;
    bool m_hevc10 = false;
    bool m_av1 = false;
};
hw_decode_t query_hw_decode();

// Процессорное время процесса (пользователь + система), мкс; -1 — недоступно.
int64_t process_cpu_time_us();

} // namespace ph::capture
