#include "platform/capture/capture.hpp"

#include "core/log.hpp"
#include "core/time.hpp"

#include <fcntl.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

#if PH_CAPTURE_XCB
#include <xcb/xcb.h>
#if PH_CAPTURE_XCB_SHM
#include <xcb/shm.h>
#endif
#if PH_CAPTURE_XCB_RANDR
#include <xcb/randr.h>
#endif
#if PH_CAPTURE_XCB_XFIXES
#include <xcb/xfixes.h>
#endif
#endif

#if PH_CAPTURE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>
#endif

#if PH_CAPTURE_PORTAL
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#endif

#if PH_CAPTURE_VAAPI
#include <va/va.h>
#include <va/va_drm.h>
#endif

namespace ph::capture {
namespace {

constexpr const char* k_log = "capture";
// Кадр может одновременно ждать в нескольких группах кодирования (последний, ожидающий, отложенный)
// и храниться отправителем для сравнения со следующим; при нехватке буфера захват пропускает кадр.
constexpr int k_pool_size = 8;

template <typename T>
bool parse_id(std::string_view text, std::string_view prefix, T& out) {
    if (!text.starts_with(prefix)) {
        return false;
    }
    text.remove_prefix(prefix.size());
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return ec == std::errc{} && ptr == text.data() + text.size();
}

bool wayland_session() {
    const char* type = std::getenv("XDG_SESSION_TYPE");
    if (type && std::string_view(type) == "wayland") {
        return true;
    }
    return std::getenv("WAYLAND_DISPLAY") != nullptr && std::getenv("DISPLAY") == nullptr;
}

// Буфер кадра в памяти процесса из пула: возвращается в пул, когда кадр больше никому не нужен.
// Если свободных нет, кадр пропускается — очередь не растёт.
class cpu_pool_t : public std::enable_shared_from_this<cpu_pool_t> {
public:
    std::shared_ptr<std::vector<uint8_t>> acquire(size_t size) {
        std::lock_guard lock(m_mutex);
        if (m_in_use >= k_pool_size) {
            return nullptr;
        }
        std::vector<uint8_t>* buffer = nullptr;
        if (!m_free.empty()) {
            buffer = m_free.back().release();
            m_free.pop_back();
        } else {
            buffer = new std::vector<uint8_t>();
        }
        buffer->resize(size);
        ++m_in_use;
        std::weak_ptr<cpu_pool_t> weak = weak_from_this();
        return std::shared_ptr<std::vector<uint8_t>>(buffer, [weak](std::vector<uint8_t>* b) {
            if (auto pool = weak.lock()) {
                std::lock_guard lock(pool->m_mutex);
                --pool->m_in_use;
                pool->m_free.emplace_back(b);
            } else {
                delete b;
            }
        });
    }

private:
    std::mutex m_mutex;
    std::vector<std::unique_ptr<std::vector<uint8_t>>> m_free;
    int m_in_use = 0;
};

video_frame_t bgra_frame(int width, int height, int stride, const uint8_t* pixels, std::shared_ptr<void> hold) {
    video_frame_t frame;
    frame.m_capture_us = time::steady_us();
    frame.m_width = width;
    frame.m_height = height;
    frame.m_format = pixel_format_t::bgra;
    frame.m_storage = frame_storage_t::cpu;
    frame.m_full_range = true;
    frame.m_cpu.m_format = pixel_format_t::bgra;
    frame.m_cpu.m_planes[0] = pixels;
    frame.m_cpu.m_strides[0] = stride;
    frame.m_hold = std::move(hold);
    return frame;
}

// Общее для сеансов: колбэки под замком, остановка сообщается один раз.
struct sink_t {
    std::mutex m_mutex;
    callbacks_t m_callbacks;
    bool m_stopped = false;
    std::atomic<bool> m_stop_reported{false};

    void video(const video_frame_t& frame) {
        std::lock_guard lock(m_mutex);
        if (!m_stopped && m_callbacks.m_on_video) {
            m_callbacks.m_on_video(frame);
        }
    }
    void audio(const audio_frame_t& frame) {
        std::lock_guard lock(m_mutex);
        if (!m_stopped && m_callbacks.m_on_audio) {
            m_callbacks.m_on_audio(frame);
        }
    }
    void stopped(std::string reason) {
        if (m_stop_reported.exchange(true)) {
            return;
        }
        std::lock_guard lock(m_mutex);
        if (!m_stopped && m_callbacks.m_on_stopped) {
            m_callbacks.m_on_stopped(std::move(reason));
        }
    }
    void close() {
        std::lock_guard lock(m_mutex);
        m_stopped = true;
    }
};

// Частота кадров захвата, общая для потока захвата и вызывающих.
struct pacing_t {
    std::mutex m_mutex;
    double m_fps = 60;
    std::atomic<bool> m_repeat{false};

    double fps() {
        std::lock_guard lock(m_mutex);
        return m_fps;
    }
    void set(double fps) {
        std::lock_guard lock(m_mutex);
        m_fps = fps;
    }
};

// ---------------------------------------------------------------------------------------------
// X11 (XCB): экраны и окна; изображение — XShmGetImage в разделяемую память без лишнего копирования.
#if PH_CAPTURE_XCB

struct xcb_deleter_t {
    void operator()(void* p) const { std::free(p); }
};
template <typename T>
using xcb_reply_t = std::unique_ptr<T, xcb_deleter_t>;

xcb_atom_t intern(xcb_connection_t* c, const char* name) {
    xcb_reply_t<xcb_intern_atom_reply_t> reply(
        xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr));
    return reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
}

std::string get_string(xcb_connection_t* c, xcb_window_t w, xcb_atom_t property, xcb_atom_t type) {
    xcb_reply_t<xcb_get_property_reply_t> reply(
        xcb_get_property_reply(c, xcb_get_property(c, 0, w, property, type, 0, 1024), nullptr));
    if (!reply || xcb_get_property_value_length(reply.get()) <= 0) {
        return {};
    }
    const auto* data = static_cast<const char*>(xcb_get_property_value(reply.get()));
    std::string value(data, static_cast<size_t>(xcb_get_property_value_length(reply.get())));
    if (const auto zero = value.find('\0'); zero != std::string::npos && property == XCB_ATOM_WM_CLASS) {
        // WM_CLASS — «экземпляр\0класс\0»: для интерфейса нужен класс.
        const std::string cls = value.substr(zero + 1);
        value = cls.empty() ? value.substr(0, zero) : cls.substr(0, cls.find('\0'));
    }
    while (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return value;
}

struct x_connection_t {
    xcb_connection_t* m_conn = nullptr;
    xcb_screen_t* m_screen = nullptr;
    bool m_shm = false;

    x_connection_t() {
        int screen_index = 0;
        m_conn = xcb_connect(nullptr, &screen_index);
        if (!m_conn || xcb_connection_has_error(m_conn)) {
            return;
        }
        auto it = xcb_setup_roots_iterator(xcb_get_setup(m_conn));
        for (int i = 0; i < screen_index && it.rem; ++i) {
            xcb_screen_next(&it);
        }
        m_screen = it.rem ? it.data : nullptr;
#if PH_CAPTURE_XCB_SHM
        xcb_reply_t<xcb_shm_query_version_reply_t> shm(
            xcb_shm_query_version_reply(m_conn, xcb_shm_query_version(m_conn), nullptr));
        m_shm = shm != nullptr;
#endif
    }
    ~x_connection_t() {
        if (m_conn) {
            xcb_disconnect(m_conn);
        }
    }
    x_connection_t(const x_connection_t&) = delete;
    x_connection_t& operator=(const x_connection_t&) = delete;

    bool ok() const { return m_conn && !xcb_connection_has_error(m_conn) && m_screen; }

    // Захват возможен только для 32 бит на пиксель с младшим байтом первым (BGRX).
    bool bgrx() const {
        const xcb_setup_t* setup = xcb_get_setup(m_conn);
        if (setup->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) {
            return false;
        }
        auto it = xcb_setup_pixmap_formats_iterator(setup);
        for (; it.rem; xcb_format_next(&it)) {
            if (it.data->depth == m_screen->root_depth) {
                return it.data->bits_per_pixel == 32;
            }
        }
        return false;
    }
};

struct monitor_t {
    std::string m_name;
    int m_x = 0;
    int m_y = 0;
    int m_width = 0;
    int m_height = 0;
    double m_refresh = 0;
    bool m_primary = false;
};

std::vector<monitor_t> list_monitors(x_connection_t& x) {
    std::vector<monitor_t> out;
#if PH_CAPTURE_XCB_RANDR
    xcb_connection_t* c = x.m_conn;
    xcb_reply_t<xcb_randr_get_monitors_reply_t> monitors(
        xcb_randr_get_monitors_reply(c, xcb_randr_get_monitors(c, x.m_screen->root, 1), nullptr));
    xcb_reply_t<xcb_randr_get_screen_resources_current_reply_t> resources(xcb_randr_get_screen_resources_current_reply(
        c, xcb_randr_get_screen_resources_current(c, x.m_screen->root), nullptr));
    if (monitors) {
        auto it = xcb_randr_get_monitors_monitors_iterator(monitors.get());
        for (; it.rem; xcb_randr_monitor_info_next(&it)) {
            monitor_t m;
            m.m_x = it.data->x;
            m.m_y = it.data->y;
            m.m_width = it.data->width;
            m.m_height = it.data->height;
            m.m_primary = it.data->primary != 0;
            xcb_reply_t<xcb_get_atom_name_reply_t> name(
                xcb_get_atom_name_reply(c, xcb_get_atom_name(c, it.data->name), nullptr));
            if (name) {
                m.m_name.assign(xcb_get_atom_name_name(name.get()),
                                static_cast<size_t>(xcb_get_atom_name_name_length(name.get())));
            }
            out.push_back(std::move(m));
        }
    }
    if (resources) {
        // Частота обновления — по режиму CRTC, начало которого совпадает с монитором.
        const auto* modes = xcb_randr_get_screen_resources_current_modes(resources.get());
        const int mode_count = xcb_randr_get_screen_resources_current_modes_length(resources.get());
        const auto* crtcs = xcb_randr_get_screen_resources_current_crtcs(resources.get());
        const int crtc_count = xcb_randr_get_screen_resources_current_crtcs_length(resources.get());
        for (int i = 0; i < crtc_count; ++i) {
            xcb_reply_t<xcb_randr_get_crtc_info_reply_t> crtc(xcb_randr_get_crtc_info_reply(
                c, xcb_randr_get_crtc_info(c, crtcs[i], resources->config_timestamp), nullptr));
            if (!crtc || crtc->mode == XCB_NONE) {
                continue;
            }
            for (int k = 0; k < mode_count; ++k) {
                if (modes[k].id != crtc->mode || modes[k].htotal == 0 || modes[k].vtotal == 0) {
                    continue;
                }
                const double refresh =
                    static_cast<double>(modes[k].dot_clock) / (static_cast<double>(modes[k].htotal) * modes[k].vtotal);
                for (auto& m : out) {
                    if (m.m_x == crtc->x && m.m_y == crtc->y && m.m_refresh == 0) {
                        m.m_refresh = std::round(refresh * 100) / 100;
                    }
                }
            }
        }
    }
#endif
    if (out.empty()) {
        monitor_t whole;
        whole.m_width = x.m_screen->width_in_pixels;
        whole.m_height = x.m_screen->height_in_pixels;
        whole.m_primary = true;
        out.push_back(whole);
    }
    return out;
}

struct x_window_t {
    xcb_window_t m_id = 0;
    std::string m_title;
    std::string m_app;
    int m_width = 0;
    int m_height = 0;
};

std::vector<x_window_t> list_windows(x_connection_t& x) {
    std::vector<x_window_t> out;
    xcb_connection_t* c = x.m_conn;
    const xcb_atom_t client_list = intern(c, "_NET_CLIENT_LIST");
    const xcb_atom_t net_name = intern(c, "_NET_WM_NAME");
    const xcb_atom_t utf8 = intern(c, "UTF8_STRING");
    const xcb_atom_t net_pid = intern(c, "_NET_WM_PID");
    xcb_reply_t<xcb_get_property_reply_t> list(xcb_get_property_reply(
        c, xcb_get_property(c, 0, x.m_screen->root, client_list, XCB_ATOM_WINDOW, 0, 4096), nullptr));
    std::vector<xcb_window_t> ids;
    if (list && xcb_get_property_value_length(list.get()) > 0) {
        const auto* data = static_cast<const xcb_window_t*>(xcb_get_property_value(list.get()));
        ids.assign(data, data + xcb_get_property_value_length(list.get()) / static_cast<int>(sizeof(xcb_window_t)));
    } else {
        // Без диспетчера окон списка клиентов нет: окна верхнего уровня — дети корневого.
        xcb_reply_t<xcb_query_tree_reply_t> tree(
            xcb_query_tree_reply(c, xcb_query_tree(c, x.m_screen->root), nullptr));
        if (tree) {
            const xcb_window_t* children = xcb_query_tree_children(tree.get());
            ids.assign(children, children + xcb_query_tree_children_length(tree.get()));
        }
    }
    const int count = static_cast<int>(ids.size());
    const auto own_pid = static_cast<uint32_t>(getpid());
    for (int i = 0; i < count; ++i) {
        const xcb_window_t w = ids[i];
        xcb_reply_t<xcb_get_property_reply_t> pid(
            xcb_get_property_reply(c, xcb_get_property(c, 0, w, net_pid, XCB_ATOM_CARDINAL, 0, 1), nullptr));
        if (pid && xcb_get_property_value_length(pid.get()) >= 4 &&
            *static_cast<const uint32_t*>(xcb_get_property_value(pid.get())) == own_pid) {
            continue;
        }
        xcb_reply_t<xcb_get_window_attributes_reply_t> attrs(
            xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, w), nullptr));
        if (!attrs || attrs->map_state != XCB_MAP_STATE_VIEWABLE) {
            continue;
        }
        xcb_reply_t<xcb_get_geometry_reply_t> geometry(xcb_get_geometry_reply(c, xcb_get_geometry(c, w), nullptr));
        if (!geometry || geometry->width < 64 || geometry->height < 64) {
            continue;
        }
        x_window_t win;
        win.m_id = w;
        win.m_title = get_string(c, w, net_name, utf8);
        if (win.m_title.empty()) {
            win.m_title = get_string(c, w, XCB_ATOM_WM_NAME, XCB_ATOM_STRING);
        }
        win.m_app = get_string(c, w, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING);
        if (win.m_title.empty()) {
            continue;
        }
        win.m_width = geometry->width;
        win.m_height = geometry->height;
        out.push_back(std::move(win));
    }
    return out;
}

// Сегмент разделяемой памяти X: в него сервер кладёт изображение, кодировщик читает оттуда же.
struct shm_buffer_t {
    xcb_connection_t* m_conn = nullptr;
#if PH_CAPTURE_XCB_SHM
    xcb_shm_seg_t m_seg = 0;
#endif
    uint8_t* m_data = nullptr;
    size_t m_size = 0;
    std::vector<uint8_t> m_heap; // без MIT-SHM: изображение копируется из ответа сервера

    ~shm_buffer_t() {
#if PH_CAPTURE_XCB_SHM
        if (m_seg != 0) {
            xcb_shm_detach(m_conn, m_seg);
            xcb_flush(m_conn);
        }
        if (m_data && m_heap.empty()) {
            shmdt(m_data);
        }
#endif
    }
};

class x11_session_t final : public session_t {
public:
    x11_session_t(std::shared_ptr<sink_t> sink, double fps, xcb_drawable_t drawable, bool window, monitor_t area,
                  bool cursor)
        : m_sink(std::move(sink)), m_drawable(drawable), m_window(window), m_area(area), m_cursor(cursor) {
        m_pacing.set(fps);
        m_thread = std::thread([this] { loop(); });
    }
    ~x11_session_t() override { stop(); }

    void set_frame_rate(double fps) override { m_pacing.set(fps); }
    void repeat_last_frame() override { m_pacing.m_repeat = true; }

    void stop() override {
        m_sink->close();
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

private:
    void loop() {
        x_connection_t x;
        if (!x.ok() || !x.bgrx()) {
            m_sink->stopped("X11: нет подключения к дисплею или неподдерживаемый формат пикселей");
            return;
        }
        auto next = std::chrono::steady_clock::now();
        int64_t geometry_checked_us = 0;
        while (!m_stop) {
            const double fps = m_pacing.fps();
            const bool repeat = m_pacing.m_repeat.exchange(false);
            if (fps <= 0 && !repeat) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                next = std::chrono::steady_clock::now();
                continue;
            }
            if (fps > 0) {
                next += std::chrono::microseconds(static_cast<int64_t>(1e6 / fps));
                const auto now = std::chrono::steady_clock::now();
                if (next < now - std::chrono::milliseconds(100)) {
                    next = now; // не догоняем пропущенное
                }
                std::this_thread::sleep_until(next);
            }
            const int64_t now_us = time::steady_us();
            if (m_window && now_us - geometry_checked_us > 500'000) {
                geometry_checked_us = now_us;
                xcb_generic_error_t* error = nullptr;
                xcb_reply_t<xcb_get_geometry_reply_t> geometry(
                    xcb_get_geometry_reply(x.m_conn, xcb_get_geometry(x.m_conn, m_drawable), &error));
                if (!geometry) {
                    std::free(error);
                    m_sink->stopped("окно закрыто");
                    return;
                }
                m_area.m_width = geometry->width & ~1;
                m_area.m_height = geometry->height & ~1;
            }
            grab(x);
            if (xcb_connection_has_error(x.m_conn)) {
                m_sink->stopped("X11: соединение с дисплеем потеряно");
                return;
            }
        }
    }

    std::shared_ptr<shm_buffer_t> acquire(x_connection_t& x, size_t size) {
        for (auto& b : m_pool) {
            if (b.use_count() == 1 && b->m_size == size) {
                return b;
            }
        }
        if (m_pool.size() >= k_pool_size) {
            // Буферы другого размера (окно изменилось) освобождаются, занятые — нет.
            std::erase_if(m_pool, [&](const auto& b) { return b.use_count() == 1; });
            if (m_pool.size() >= k_pool_size) {
                return nullptr;
            }
        }
        auto buffer = std::make_shared<shm_buffer_t>();
        buffer->m_conn = x.m_conn;
        buffer->m_size = size;
#if PH_CAPTURE_XCB_SHM
        if (x.m_shm) {
            const int id = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
            if (id >= 0) {
                void* data = shmat(id, nullptr, 0);
                if (data != reinterpret_cast<void*>(-1)) {
                    buffer->m_data = static_cast<uint8_t*>(data);
                    buffer->m_seg = xcb_generate_id(x.m_conn);
                    xcb_generic_error_t* error = xcb_request_check(
                        x.m_conn, xcb_shm_attach_checked(x.m_conn, buffer->m_seg, static_cast<uint32_t>(id), 0));
                    if (error) {
                        // Сервер на другой машине (ssh -X): разделяемая память недоступна.
                        std::free(error);
                        buffer->m_seg = 0;
                        shmdt(data);
                        buffer->m_data = nullptr;
                        x.m_shm = false;
                    }
                }
                shmctl(id, IPC_RMID, nullptr);
            }
        }
#endif
        if (!buffer->m_data) {
            buffer->m_heap.resize(size);
            buffer->m_data = buffer->m_heap.data();
        }
        m_pool.push_back(buffer);
        return buffer;
    }

    void grab(x_connection_t& x) {
        const int w = m_area.m_width;
        const int h = m_area.m_height;
        if (w < 2 || h < 2) {
            return;
        }
        const int16_t gx = m_window ? 0 : static_cast<int16_t>(m_area.m_x);
        const int16_t gy = m_window ? 0 : static_cast<int16_t>(m_area.m_y);
        const size_t size = static_cast<size_t>(w) * h * 4;
        auto buffer = acquire(x, size);
        if (!buffer) {
            return; // все буферы ещё у кодировщиков: кадр пропускается
        }
        xcb_generic_error_t* error = nullptr;
        bool ok = false;
#if PH_CAPTURE_XCB_SHM
        if (buffer->m_seg != 0) {
            xcb_reply_t<xcb_shm_get_image_reply_t> reply(xcb_shm_get_image_reply(
                x.m_conn,
                xcb_shm_get_image(x.m_conn, m_drawable, gx, gy, static_cast<uint16_t>(w), static_cast<uint16_t>(h),
                                  ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, buffer->m_seg, 0),
                &error));
            ok = reply != nullptr;
        }
#endif
        if (!ok && !error && buffer->m_heap.size() == size) {
            xcb_reply_t<xcb_get_image_reply_t> reply(xcb_get_image_reply(
                x.m_conn,
                xcb_get_image(x.m_conn, XCB_IMAGE_FORMAT_Z_PIXMAP, m_drawable, gx, gy, static_cast<uint16_t>(w),
                              static_cast<uint16_t>(h), ~0u),
                &error));
            if (reply && static_cast<size_t>(xcb_get_image_data_length(reply.get())) >= size) {
                std::memcpy(buffer->m_data, xcb_get_image_data(reply.get()), size);
                ok = true;
            }
        }
        if (error) {
            // Окно свёрнуто или перекрыто экраном другого размера: кадр пропускается.
            if (!m_error_logged) {
                m_error_logged = true;
                log::warn(k_log, "X11: изображение не получено (ошибка {}), кадры пропускаются", error->error_code);
            }
            std::free(error);
            return;
        }
        if (!ok) {
            return;
        }
        // Альфа X11 не определена: кодировщику она не нужна, но для BGRA делаем непрозрачной.
        if (m_cursor) {
            draw_cursor(x, buffer->m_data, w, h, gx, gy);
        }
        m_sink->video(bgra_frame(w, h, w * 4, buffer->m_data, buffer));
    }

    void draw_cursor(x_connection_t& x, uint8_t* pixels, int w, int h, int origin_x, int origin_y) {
#if PH_CAPTURE_XCB_XFIXES
        if (!m_xfixes_checked) {
            m_xfixes_checked = true;
            xcb_reply_t<xcb_xfixes_query_version_reply_t> version(
                xcb_xfixes_query_version_reply(x.m_conn, xcb_xfixes_query_version(x.m_conn, 4, 0), nullptr));
            m_xfixes = version != nullptr;
        }
        if (!m_xfixes) {
            return;
        }
        if (m_window) {
            // Положение окна на экране — для перевода координат указателя.
            xcb_reply_t<xcb_translate_coordinates_reply_t> pos(xcb_translate_coordinates_reply(
                x.m_conn, xcb_translate_coordinates(x.m_conn, m_drawable, x.m_screen->root, 0, 0), nullptr));
            if (!pos) {
                return;
            }
            origin_x = pos->dst_x;
            origin_y = pos->dst_y;
        }
        xcb_reply_t<xcb_xfixes_get_cursor_image_reply_t> cursor(
            xcb_xfixes_get_cursor_image_reply(x.m_conn, xcb_xfixes_get_cursor_image(x.m_conn), nullptr));
        if (!cursor) {
            return;
        }
        const uint32_t* image = xcb_xfixes_get_cursor_image_cursor_image(cursor.get());
        const int left = cursor->x - cursor->xhot - origin_x;
        const int top = cursor->y - cursor->yhot - origin_y;
        for (int cy = 0; cy < cursor->height; ++cy) {
            const int y = top + cy;
            if (y < 0 || y >= h) {
                continue;
            }
            for (int cx = 0; cx < cursor->width; ++cx) {
                const int px = left + cx;
                if (px < 0 || px >= w) {
                    continue;
                }
                const uint32_t argb = image[cy * cursor->width + cx];
                const uint32_t a = argb >> 24;
                if (a == 0) {
                    continue;
                }
                uint8_t* dst = pixels + (static_cast<size_t>(y) * w + px) * 4;
                // Изображение указателя — с предумноженной альфой.
                for (int ch = 0; ch < 3; ++ch) {
                    const uint32_t src = (argb >> (ch * 8)) & 0xFF;
                    dst[ch] = static_cast<uint8_t>(src + dst[ch] * (255 - a) / 255);
                }
            }
        }
#else
        (void)x;
        (void)pixels;
        (void)w;
        (void)h;
        (void)origin_x;
        (void)origin_y;
#endif
    }

    std::shared_ptr<sink_t> m_sink;
    pacing_t m_pacing;
    xcb_drawable_t m_drawable;
    bool m_window;
    monitor_t m_area;
    bool m_cursor;
    bool m_xfixes_checked = false;
    bool m_xfixes = false;
    bool m_error_logged = false;
    std::vector<std::shared_ptr<shm_buffer_t>> m_pool;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

#endif // PH_CAPTURE_XCB

// ---------------------------------------------------------------------------------------------
// PipeWire: звук системы и отдельных приложений; изображение из портала (Wayland).
#if PH_CAPTURE_PIPEWIRE

void pw_init_once() {
    static std::once_flag once;
    std::call_once(once, [] { pw_init(nullptr, nullptr); });
}

struct pw_node_info_t {
    uint32_t m_id = 0;
    std::string m_serial;
    std::string m_app;
    std::string m_binary;
    std::string m_name;
};

// Потоки вывода звука приложений (Stream/Output/Audio) по реестру PipeWire.
std::vector<pw_node_info_t> list_audio_streams() {
    pw_init_once();
    struct state_t {
        pw_main_loop* m_loop = nullptr;
        pw_core* m_core = nullptr;
        int m_pending = 0;
        std::vector<pw_node_info_t> m_nodes;
    } state;
    state.m_loop = pw_main_loop_new(nullptr);
    if (!state.m_loop) {
        return {};
    }
    pw_context* context = pw_context_new(pw_main_loop_get_loop(state.m_loop), nullptr, 0);
    state.m_core = context ? pw_context_connect(context, nullptr, 0) : nullptr;
    if (!state.m_core) {
        if (context) {
            pw_context_destroy(context);
        }
        pw_main_loop_destroy(state.m_loop);
        return {};
    }
    pw_registry* registry = pw_core_get_registry(state.m_core, PW_VERSION_REGISTRY, 0);

    pw_registry_events registry_events{};
    registry_events.version = PW_VERSION_REGISTRY_EVENTS;
    registry_events.global = [](void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
        auto* s = static_cast<state_t*>(data);
        if (!props || std::string_view(type) != PW_TYPE_INTERFACE_Node) {
            return;
        }
        const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!media_class || std::string_view(media_class) != "Stream/Output/Audio") {
            return;
        }
        pw_node_info_t node;
        node.m_id = id;
        auto get = [&](const char* key) {
            const char* v = spa_dict_lookup(props, key);
            return v ? std::string(v) : std::string();
        };
        node.m_serial = get(PW_KEY_OBJECT_SERIAL);
        node.m_app = get(PW_KEY_APP_NAME);
        node.m_binary = get(PW_KEY_APP_PROCESS_BINARY);
        node.m_name = get(PW_KEY_NODE_NAME);
        if (node.m_app.empty()) {
            node.m_app = !node.m_binary.empty() ? node.m_binary : node.m_name;
        }
        s->m_nodes.push_back(std::move(node));
    };
    spa_hook registry_listener{};
    pw_registry_add_listener(registry, &registry_listener, &registry_events, &state);

    pw_core_events core_events{};
    core_events.version = PW_VERSION_CORE_EVENTS;
    core_events.done = [](void* data, uint32_t id, int seq) {
        auto* s = static_cast<state_t*>(data);
        if (id == PW_ID_CORE && seq == s->m_pending) {
            pw_main_loop_quit(s->m_loop);
        }
    };
    core_events.error = [](void* data, uint32_t id, int, int, const char*) {
        if (id == PW_ID_CORE) {
            pw_main_loop_quit(static_cast<state_t*>(data)->m_loop);
        }
    };
    spa_hook core_listener{};
    pw_core_add_listener(state.m_core, &core_listener, &core_events, &state);
    state.m_pending = pw_core_sync(state.m_core, PW_ID_CORE, 0);

    // Защита от зависшего демона.
    spa_source* timer = pw_loop_add_timer(
        pw_main_loop_get_loop(state.m_loop),
        [](void* data, uint64_t) { pw_main_loop_quit(static_cast<state_t*>(data)->m_loop); }, &state);
    timespec timeout{2, 0};
    pw_loop_update_timer(pw_main_loop_get_loop(state.m_loop), timer, &timeout, nullptr, false);
    pw_main_loop_run(state.m_loop);

    spa_hook_remove(&core_listener);
    spa_hook_remove(&registry_listener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
    pw_core_disconnect(state.m_core);
    pw_context_destroy(context);
    pw_main_loop_destroy(state.m_loop);
    return std::move(state.m_nodes);
}

// Поток PipeWire в своём потоке ОС. Колбэки — в потоке цикла PipeWire.
class pw_stream_runner_t {
public:
    ~pw_stream_runner_t() { stop(); }

    // fd < 0 — обычное подключение к демону; иначе — удалённый доступ из портала.
    bool start(int fd, const char* name, pw_properties* props, uint32_t target, const spa_pod** params,
               uint32_t n_params, const pw_stream_events* events, void* data, std::string& error) {
        pw_init_once();
        m_loop = pw_thread_loop_new("ph-capture", nullptr);
        if (!m_loop) {
            pw_properties_free(props);
            error = "PipeWire: цикл не создан";
            return false;
        }
        m_context = pw_context_new(pw_thread_loop_get_loop(m_loop), nullptr, 0);
        if (!m_context || pw_thread_loop_start(m_loop) < 0) {
            pw_properties_free(props);
            error = "PipeWire: контекст не создан";
            return false;
        }
        pw_thread_loop_lock(m_loop);
        m_core = fd >= 0 ? pw_context_connect_fd(m_context, fcntl(fd, F_DUPFD_CLOEXEC, 3), nullptr, 0)
                         : pw_context_connect(m_context, nullptr, 0);
        if (!m_core) {
            pw_thread_loop_unlock(m_loop);
            pw_properties_free(props);
            error = "PipeWire недоступен (демон не запущен?)";
            return false;
        }
        m_stream = pw_stream_new(m_core, name, props);
        if (!m_stream) {
            pw_thread_loop_unlock(m_loop);
            error = "PipeWire: поток не создан";
            return false;
        }
        pw_stream_add_listener(m_stream, &m_listener, events, data);
        const int rc = pw_stream_connect(m_stream, PW_DIRECTION_INPUT, target,
                                         static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                                                      PW_STREAM_FLAG_MAP_BUFFERS),
                                         params, n_params);
        pw_thread_loop_unlock(m_loop);
        if (rc < 0) {
            error = std::string("PipeWire: ") + spa_strerror(rc);
            return false;
        }
        return true;
    }

    void stop() {
        if (!m_loop) {
            return;
        }
        pw_thread_loop_lock(m_loop);
        if (m_stream) {
            spa_hook_remove(&m_listener);
            pw_stream_destroy(m_stream);
            m_stream = nullptr;
        }
        if (m_core) {
            pw_core_disconnect(m_core);
            m_core = nullptr;
        }
        pw_thread_loop_unlock(m_loop);
        pw_thread_loop_stop(m_loop);
        if (m_context) {
            pw_context_destroy(m_context);
            m_context = nullptr;
        }
        pw_thread_loop_destroy(m_loop);
        m_loop = nullptr;
    }

    pw_stream* stream() const { return m_stream; }
    pw_thread_loop* loop() const { return m_loop; }

private:
    pw_thread_loop* m_loop = nullptr;
    pw_context* m_context = nullptr;
    pw_core* m_core = nullptr;
    pw_stream* m_stream = nullptr;
    spa_hook m_listener{};
};

class pw_audio_t {
public:
    explicit pw_audio_t(std::shared_ptr<sink_t> sink) : m_sink(std::move(sink)) {}

    bool start(const std::string& target_serial, std::string& error) {
        pw_properties* props =
            pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE,
                              "Screen", PW_KEY_NODE_NAME, "pshonhub-live-audio", nullptr);
        if (target_serial.empty()) {
            // Звук системы — монитор устройства вывода по умолчанию.
            pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        } else {
            pw_properties_set(props, PW_KEY_TARGET_OBJECT, target_serial.c_str());
            pw_properties_set(props, "node.dont-fallback", "true");
            pw_properties_set(props, "node.dont-reconnect", "true");
        }
        uint8_t buffer[1024];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = 48000;
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
        m_events.version = PW_VERSION_STREAM_EVENTS;
        m_events.process = [](void* data) { static_cast<pw_audio_t*>(data)->process(); };
        m_events.state_changed = [](void* data, pw_stream_state, pw_stream_state state, const char* message) {
            static_cast<pw_audio_t*>(data)->state_changed(state, message);
        };
        if (!m_runner.start(-1, "PshonHub Live audio", props, PW_ID_ANY, params, 1, &m_events, this, error)) {
            return false;
        }
        std::unique_lock lock(m_mutex);
        if (!m_ready.wait_for(lock, std::chrono::seconds(3), [this] { return m_streaming || !m_error.empty(); })) {
            error = "PipeWire: источник звука не подключился";
            return false;
        }
        error = m_error;
        return error.empty();
    }

    void stop() { m_runner.stop(); }

private:
    void state_changed(pw_stream_state state, const char* message) {
        std::string lost;
        {
            std::lock_guard lock(m_mutex);
            if (state == PW_STREAM_STATE_STREAMING) {
                m_streaming = true;
            } else if (state == PW_STREAM_STATE_ERROR || (state == PW_STREAM_STATE_UNCONNECTED && m_streaming)) {
                m_error = message ? message : "соединение со звуковым устройством потеряно";
                if (m_streaming) {
                    lost = m_error;
                }
            }
        }
        m_ready.notify_one();
        if (!lost.empty()) {
            m_sink->stopped("захват звука прерван: " + lost);
        }
    }

    void process() {
        pw_buffer* b = pw_stream_dequeue_buffer(m_runner.stream());
        if (!b) {
            return;
        }
        const spa_data& d = b->buffer->datas[0];
        if (d.data && d.chunk && d.chunk->size > 0) {
            const size_t count = d.chunk->size / sizeof(float);
            audio_frame_t frame;
            frame.m_sample_rate = 48000;
            frame.m_channels = 2;
            frame.m_samples.resize(count & ~size_t{1});
            std::memcpy(frame.m_samples.data(), static_cast<const uint8_t*>(d.data) + d.chunk->offset,
                        frame.m_samples.size() * sizeof(float));
            frame.m_capture_us = time::steady_us() - static_cast<int64_t>(frame.m_samples.size() / 2) * 1'000'000 / 48000;
            m_sink->audio(frame);
        }
        pw_stream_queue_buffer(m_runner.stream(), b);
    }

    std::shared_ptr<sink_t> m_sink;
    std::mutex m_mutex;
    std::condition_variable m_ready;
    bool m_streaming = false;
    std::string m_error;
    pw_stream_events m_events{};
    pw_stream_runner_t m_runner;
};

#endif // PH_CAPTURE_PIPEWIRE

// ---------------------------------------------------------------------------------------------
// XDG Desktop Portal (ScreenCast): пользователь выбирает экран или окно в окне системы.
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE

constexpr const char* k_portal_bus = "org.freedesktop.portal.Desktop";
constexpr const char* k_portal_path = "/org/freedesktop/portal/desktop";
constexpr const char* k_screencast = "org.freedesktop.portal.ScreenCast";
constexpr int64_t k_portal_timeout_us = 180'000'000; // выбор в окне системы

struct gerror_t {
    GError* m_error = nullptr;
    ~gerror_t() {
        if (m_error) {
            g_error_free(m_error);
        }
    }
    std::string text() const { return m_error ? m_error->message : "ошибка D-Bus"; }
};

class portal_t {
public:
    portal_t() {
        m_ctx = g_main_context_new();
        g_main_context_push_thread_default(m_ctx);
        gerror_t error;
        m_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error.m_error);
        if (m_bus) {
            std::string sender = g_dbus_connection_get_unique_name(m_bus) + 1; // без «:»
            std::replace(sender.begin(), sender.end(), '.', '_');
            m_sender = sender;
        }
        g_main_context_pop_thread_default(m_ctx);
    }
    ~portal_t() {
        close();
        if (m_bus) {
            g_object_unref(m_bus);
        }
        g_main_context_unref(m_ctx);
    }
    portal_t(const portal_t&) = delete;
    portal_t& operator=(const portal_t&) = delete;

    bool available() const { return m_bus != nullptr; }

    uint32_t property_u(const char* name) {
        gerror_t error;
        GVariant* reply =
            g_dbus_connection_call_sync(m_bus, k_portal_bus, k_portal_path, "org.freedesktop.DBus.Properties", "Get",
                                        g_variant_new("(ss)", k_screencast, name), G_VARIANT_TYPE("(v)"),
                                        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &error.m_error);
        if (!reply) {
            return 0;
        }
        GVariant* inner = nullptr;
        g_variant_get(reply, "(v)", &inner);
        const uint32_t value = g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(inner) : 0;
        g_variant_unref(inner);
        g_variant_unref(reply);
        return value;
    }

    // Выбор и запуск: узел PipeWire и дескриптор удалённого доступа.
    result_t<void> open(bool cursor, const cancel_token_t& cancel) {
        const uint32_t cursor_modes = property_u("AvailableCursorModes");
        const uint32_t source_types = property_u("AvailableSourceTypes");
        const uint32_t cursor_mode = cursor && (cursor_modes & 2) ? 2u : (cursor_modes & 1 ? 1u : 0u);

        auto created = request("CreateSession", cancel, [&](const std::string& token) {
            GVariantBuilder options;
            g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
            g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string(("phs" + token).c_str()));
            return g_variant_new("(a{sv})", &options);
        });
        if (!created) {
            return created.error();
        }
        const char* session = nullptr;
        if (!g_variant_lookup(*created, "session_handle", "&s", &session) || !session) {
            g_variant_unref(*created);
            return make_error(errc_t::unsupported, "портал не создал сеанс захвата");
        }
        m_session = session;
        g_variant_unref(*created);

        auto selected = request("SelectSources", cancel, [&](const std::string& token) {
            GVariantBuilder options;
            g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
            g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(source_types ? source_types & 3 : 1));
            g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
            if (cursor_mode != 0) {
                g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(cursor_mode));
            }
            return g_variant_new("(oa{sv})", m_session.c_str(), &options);
        });
        if (!selected) {
            return selected.error();
        }
        g_variant_unref(*selected);

        auto started = request("Start", cancel, [&](const std::string& token) {
            GVariantBuilder options;
            g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
            return g_variant_new("(osa{sv})", m_session.c_str(), "", &options);
        });
        if (!started) {
            return started.error();
        }
        GVariant* streams = g_variant_lookup_value(*started, "streams", G_VARIANT_TYPE("a(ua{sv})"));
        if (streams && g_variant_n_children(streams) > 0) {
            GVariant* props = nullptr;
            g_variant_get_child(streams, 0, "(u@a{sv})", &m_node, &props);
            g_variant_lookup(props, "size", "(ii)", &m_width, &m_height);
            g_variant_unref(props);
        }
        if (streams) {
            g_variant_unref(streams);
        }
        g_variant_unref(*started);
        if (m_node == 0) {
            return make_error(errc_t::cancelled, "источник не выбран");
        }

        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
        GUnixFDList* fds = nullptr;
        gerror_t error;
        GVariant* reply = g_dbus_connection_call_with_unix_fd_list_sync(
            m_bus, k_portal_bus, k_portal_path, k_screencast, "OpenPipeWireRemote",
            g_variant_new("(oa{sv})", m_session.c_str(), &options), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 5000,
            nullptr, &fds, nullptr, &error.m_error);
        if (!reply) {
            return make_error(errc_t::unsupported, "портал не открыл PipeWire: " + error.text());
        }
        int32_t index = 0;
        g_variant_get(reply, "(h)", &index);
        g_variant_unref(reply);
        m_fd = fds ? g_unix_fd_list_get(fds, index, nullptr) : -1;
        if (fds) {
            g_object_unref(fds);
        }
        if (m_fd < 0) {
            return make_error(errc_t::unsupported, "портал не передал дескриптор PipeWire");
        }
        return {};
    }

    void close() {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
        if (!m_session.empty() && m_bus) {
            GVariant* reply = g_dbus_connection_call_sync(m_bus, k_portal_bus, m_session.c_str(),
                                                          "org.freedesktop.portal.Session", "Close", nullptr, nullptr,
                                                          G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
            if (reply) {
                g_variant_unref(reply);
            }
            m_session.clear();
        }
    }

    int fd() const { return m_fd; }
    uint32_t node() const { return m_node; }
    int width() const { return m_width; }
    int height() const { return m_height; }

private:
    template <typename F>
    result_t<GVariant*> request(const char* method, const cancel_token_t& cancel, F make_args) {
        struct response_t {
            bool m_done = false;
            uint32_t m_code = 2;
            GVariant* m_results = nullptr;
        } response;
        const std::string token = "ph" + std::to_string(++m_token);
        const std::string path = std::string(k_portal_path) + "/request/" + m_sender + "/" + token;
        g_main_context_push_thread_default(m_ctx);
        const guint subscription = g_dbus_connection_signal_subscribe(
            m_bus, k_portal_bus, "org.freedesktop.portal.Request", "Response", path.c_str(), nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
               gpointer data) {
                auto* r = static_cast<response_t*>(data);
                g_variant_get(params, "(u@a{sv})", &r->m_code, &r->m_results);
                r->m_done = true;
            },
            &response, nullptr);
        gerror_t error;
        GVariant* reply =
            g_dbus_connection_call_sync(m_bus, k_portal_bus, k_portal_path, k_screencast, method, make_args(token),
                                        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &error.m_error);
        const int64_t deadline = time::steady_us() + k_portal_timeout_us;
        while (reply && !response.m_done && !cancel.cancelled() && time::steady_us() < deadline) {
            if (!g_main_context_iteration(m_ctx, FALSE)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        g_dbus_connection_signal_unsubscribe(m_bus, subscription);
        g_main_context_pop_thread_default(m_ctx);
        if (!reply) {
            return make_error(errc_t::unsupported, "портал захвата экрана недоступен: " + error.text());
        }
        g_variant_unref(reply);
        if (!response.m_done) {
            if (cancel.cancelled()) {
                return make_error(errc_t::cancelled, "выбор источника отменён");
            }
            return make_error(errc_t::timeout, "выбор источника не завершён");
        }
        if (response.m_code != 0) {
            if (response.m_results) {
                g_variant_unref(response.m_results);
            }
            return make_error(errc_t::cancelled, response.m_code == 1 ? "выбор источника отменён"
                                                                      : "портал отказал в захвате экрана");
        }
        return response.m_results;
    }

    GMainContext* m_ctx = nullptr;
    GDBusConnection* m_bus = nullptr;
    std::string m_sender;
    std::string m_session;
    int m_token = 0;
    int m_fd = -1;
    uint32_t m_node = 0;
    int m_width = 0;
    int m_height = 0;
};

bool portal_available() {
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) {
        return false;
    }
    GVariant* reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                  "org.freedesktop.DBus", "NameHasOwner",
                                                  g_variant_new("(s)", k_portal_bus), G_VARIANT_TYPE("(b)"),
                                                  G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
    gboolean has = FALSE;
    if (reply) {
        g_variant_get(reply, "(b)", &has);
        g_variant_unref(reply);
    }
    if (!has) {
        // Портал запускается по требованию (D-Bus activation): проверяем, что он объявлен.
        reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                            "org.freedesktop.DBus", "ListActivatableNames", nullptr,
                                            G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
        if (reply) {
            GVariantIter* names = nullptr;
            g_variant_get(reply, "(as)", &names);
            const gchar* name = nullptr;
            while (g_variant_iter_loop(names, "&s", &name)) {
                if (std::string_view(name) == k_portal_bus) {
                    has = TRUE;
                }
            }
            g_variant_iter_free(names);
            g_variant_unref(reply);
        }
    }
    g_object_unref(bus);
    return has;
}

// Кадры из PipeWire-потока портала копируются в буферы пула (буфер PipeWire надо вернуть сразу).
class portal_video_t {
public:
    portal_video_t(std::shared_ptr<sink_t> sink, double fps) : m_sink(std::move(sink)), m_pool(std::make_shared<cpu_pool_t>()) {
        m_pacing.set(fps);
    }

    bool start(int fd, uint32_t node, std::string& error) {
        uint8_t buffer[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        spa_rectangle size_default{1920, 1080};
        spa_rectangle size_min{1, 1};
        spa_rectangle size_max{16384, 16384};
        spa_fraction rate_default{60, 1};
        spa_fraction rate_min{0, 1};
        spa_fraction rate_max{1000, 1};
        const spa_pod* params[1];
        params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
            SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&size_default, &size_min, &size_max),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate_default, &rate_min, &rate_max)));
        m_events.version = PW_VERSION_STREAM_EVENTS;
        m_events.param_changed = [](void* data, uint32_t id, const spa_pod* param) {
            static_cast<portal_video_t*>(data)->param_changed(id, param);
        };
        m_events.process = [](void* data) { static_cast<portal_video_t*>(data)->process(); };
        m_events.state_changed = [](void* data, pw_stream_state, pw_stream_state state, const char* message) {
            auto* self = static_cast<portal_video_t*>(data);
            if (state == PW_STREAM_STATE_ERROR) {
                self->m_sink->stopped(std::string("захват экрана остановлен: ") + (message ? message : "PipeWire"));
            } else if (state == PW_STREAM_STATE_UNCONNECTED && self->m_streaming) {
                self->m_sink->stopped("захват экрана остановлен системой");
            } else if (state == PW_STREAM_STATE_STREAMING) {
                self->m_streaming = true;
            }
        };
        pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                 PW_KEY_MEDIA_ROLE, "Screen", nullptr);
        return m_runner.start(fd, "PshonHub Live", props, node, params, 1, &m_events, this, error);
    }

    void set_frame_rate(double fps) { m_pacing.set(fps); }

    void repeat_last_frame() {
        if (!m_runner.loop()) {
            return;
        }
        // Экран без изменений — PipeWire не присылает кадров: повтор в потоке цикла.
        pw_loop_invoke(
            pw_thread_loop_get_loop(m_runner.loop()),
            [](spa_loop*, bool, uint32_t, const void*, size_t, void* data) {
                auto* self = static_cast<portal_video_t*>(data);
                if (self->m_last && self->m_pacing.fps() > 0) {
                    video_frame_t frame = *self->m_last;
                    frame.m_capture_us = time::steady_us();
                    self->m_sink->video(frame);
                }
                return 0;
            },
            0, nullptr, 0, false, this);
    }

    void stop() {
        m_runner.stop();
        m_last.reset();
    }

private:
    void param_changed(uint32_t id, const spa_pod* param) {
        if (!param || id != SPA_PARAM_Format) {
            return;
        }
        spa_video_info_raw info{};
        if (spa_format_video_raw_parse(param, &info) < 0) {
            return;
        }
        m_width = static_cast<int>(info.size.width);
        m_height = static_cast<int>(info.size.height);
        // Только память процесса (DMA-BUF без модификаторов мы не запрашивали).
        uint8_t buffer[256];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        const spa_pod* params[1];
        params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
            SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd))));
        pw_stream_update_params(m_runner.stream(), params, 1);
    }

    void process() {
        pw_buffer* b = pw_stream_dequeue_buffer(m_runner.stream());
        if (!b) {
            return;
        }
        const spa_data& d = b->buffer->datas[0];
        const double fps = m_pacing.fps();
        const int64_t now = time::steady_us();
        const bool due = fps > 0 && now - m_last_emit_us >= static_cast<int64_t>(0.9e6 / fps);
        if (due && d.data && d.chunk && d.chunk->size > 0 && m_width > 1 && m_height > 1) {
            const int w = m_width & ~1;
            const int h = m_height & ~1;
            const int src_stride = d.chunk->stride > 0 ? d.chunk->stride : m_width * 4;
            if (static_cast<size_t>(src_stride) * (h - 1) + static_cast<size_t>(w) * 4 <= d.chunk->size) {
                auto pixels = m_pool->acquire(static_cast<size_t>(w) * h * 4);
                if (pixels) {
                    const auto* src = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
                    for (int y = 0; y < h; ++y) {
                        std::memcpy(pixels->data() + static_cast<size_t>(y) * w * 4,
                                    src + static_cast<size_t>(y) * src_stride, static_cast<size_t>(w) * 4);
                    }
                    auto frame = bgra_frame(w, h, w * 4, pixels->data(), pixels);
                    m_last_emit_us = now;
                    m_last = std::make_shared<video_frame_t>(frame);
                    m_sink->video(frame);
                }
            }
        }
        pw_stream_queue_buffer(m_runner.stream(), b);
    }

    std::shared_ptr<sink_t> m_sink;
    std::shared_ptr<cpu_pool_t> m_pool;
    pacing_t m_pacing;
    pw_stream_events m_events{};
    pw_stream_runner_t m_runner;
    int m_width = 0;
    int m_height = 0;
    int64_t m_last_emit_us = 0;
    bool m_streaming = false;
    std::shared_ptr<video_frame_t> m_last;
};

#endif // PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE

// Сеанс Linux: изображение (X11 или портал) и звук (PipeWire) независимы.
class linux_session_t final : public session_t {
public:
    explicit linux_session_t(std::shared_ptr<sink_t> sink) : m_sink(std::move(sink)) {}
    ~linux_session_t() override { stop(); }
    audio_mode_t audio_mode() const override { return m_audio_mode; }

    void set_frame_rate(double fps) override {
#if PH_CAPTURE_XCB
        if (m_x11) {
            m_x11->set_frame_rate(fps);
        }
#endif
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE
        if (m_portal_video) {
            m_portal_video->set_frame_rate(fps);
        }
#endif
        (void)fps;
    }

    void repeat_last_frame() override {
#if PH_CAPTURE_XCB
        if (m_x11) {
            m_x11->repeat_last_frame();
        }
#endif
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE
        if (m_portal_video) {
            m_portal_video->repeat_last_frame();
        }
#endif
    }

    void stop() override {
        m_sink->close();
#if PH_CAPTURE_XCB
        if (m_x11) {
            m_x11->stop();
        }
#endif
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE
        if (m_portal_video) {
            m_portal_video->stop();
        }
        if (m_portal) {
            m_portal->close();
        }
#endif
#if PH_CAPTURE_PIPEWIRE
        if (m_audio) {
            m_audio->stop();
        }
#endif
    }

    std::shared_ptr<sink_t> m_sink;
    audio_mode_t m_audio_mode = audio_mode_t::none;
#if PH_CAPTURE_XCB
    std::unique_ptr<x11_session_t> m_x11;
#endif
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE
    std::unique_ptr<portal_t> m_portal;
    std::unique_ptr<portal_video_t> m_portal_video;
#endif
#if PH_CAPTURE_PIPEWIRE
    std::unique_ptr<pw_audio_t> m_audio;
#endif
};

class linux_backend_t final : public backend_t {
public:
    linux_backend_t() {
        m_wayland = wayland_session();
#if PH_CAPTURE_XCB
        if (!m_wayland) {
            x_connection_t x;
            m_x11 = x.ok() && x.bgrx();
        }
#endif
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE
        m_portal = portal_available();
#endif
    }

    backend_caps_t caps() const override {
        backend_caps_t caps;
        std::string name;
        if (m_x11) {
            name = "X11";
        }
        if (m_portal) {
            name += name.empty() ? "PipeWire (портал)" : " + PipeWire (портал)";
        }
        caps.m_name = name.empty() ? "нет" : name;
        caps.m_displays = m_x11;
        caps.m_windows = m_x11;
        caps.m_system_picker = m_portal;
#if PH_CAPTURE_PIPEWIRE
        caps.m_system_audio = true;
        caps.m_application_audio = true;
#endif
        return caps;
    }

    result_t<std::vector<source_t>> list_sources() override {
        std::vector<source_t> sources;
#if PH_CAPTURE_XCB
        if (m_x11) {
            x_connection_t x;
            if (x.ok()) {
                int index = 0;
                for (const auto& m : list_monitors(x)) {
                    source_t s;
                    s.m_id = std::format("x:{},{},{},{}", m.m_x, m.m_y, m.m_width, m.m_height);
                    s.m_kind = source_kind_t::display;
                    s.m_title = "Экран " + std::to_string(++index) + (m.m_name.empty() ? "" : " (" + m.m_name + ")");
                    s.m_width = m.m_width;
                    s.m_height = m.m_height;
                    s.m_refresh = m.m_refresh;
                    sources.push_back(std::move(s));
                }
                for (const auto& w : list_windows(x)) {
                    source_t s;
                    s.m_id = "xw:" + std::to_string(w.m_id);
                    s.m_kind = source_kind_t::window;
                    s.m_title = w.m_title;
                    s.m_app = w.m_app;
                    s.m_width = w.m_width & ~1;
                    s.m_height = w.m_height & ~1;
                    sources.push_back(std::move(s));
                }
            }
        }
#endif
        if (m_portal) {
            source_t s;
            s.m_id = "portal";
            s.m_kind = source_kind_t::portal;
            s.m_title = "Экран или окно — выбор в окне системы";
            sources.push_back(std::move(s));
        }
#if PH_CAPTURE_PIPEWIRE
        // Приложения со звуком — для захвата звука одного приложения.
        std::vector<std::string> apps;
        for (const auto& node : list_audio_streams()) {
            if (node.m_app.empty() || node.m_app == "PshonHub" ||
                std::find(apps.begin(), apps.end(), node.m_app) != apps.end()) {
                continue;
            }
            apps.push_back(node.m_app);
            source_t s;
            s.m_id = "pa:" + node.m_app;
            s.m_kind = source_kind_t::application;
            s.m_title = node.m_app;
            s.m_app = node.m_binary;
            sources.push_back(std::move(s));
        }
#endif
        if (sources.empty()) {
            return make_error(errc_t::unsupported,
                              m_wayland ? "захват экрана в Wayland требует xdg-desktop-portal и PipeWire"
                                        : "нет доступа к дисплею X11");
        }
        return sources;
    }

    result_t<std::unique_ptr<session_t>> start(const options_t& options, callbacks_t callbacks) override {
        auto sink = std::make_shared<sink_t>();
        sink->m_callbacks = std::move(callbacks);
        auto session = std::make_unique<linux_session_t>(sink);
        const std::string& id = options.m_source_id;
        bool video = false;
#if PH_CAPTURE_XCB
        if (id.starts_with("x:")) {
            monitor_t area;
            if (std::sscanf(id.c_str(), "x:%d,%d,%d,%d", &area.m_x, &area.m_y, &area.m_width, &area.m_height) != 4 ||
                area.m_width < 2 || area.m_height < 2) {
                return make_error(errc_t::invalid_argument, "неверный идентификатор экрана");
            }
            area.m_width &= ~1;
            area.m_height &= ~1;
            x_connection_t x;
            if (!x.ok()) {
                return make_error(errc_t::unsupported, "нет доступа к дисплею X11");
            }
            session->m_x11 =
                std::make_unique<x11_session_t>(sink, options.m_fps, x.m_screen->root, false, area, options.m_cursor);
            video = true;
        } else if (uint32_t window = 0; parse_id(id, "xw:", window)) {
            x_connection_t x;
            if (!x.ok()) {
                return make_error(errc_t::unsupported, "нет доступа к дисплею X11");
            }
            xcb_reply_t<xcb_get_geometry_reply_t> geometry(
                xcb_get_geometry_reply(x.m_conn, xcb_get_geometry(x.m_conn, window), nullptr));
            if (!geometry) {
                return make_error(errc_t::not_found, "окно не найдено (закрыто?)");
            }
            monitor_t area;
            area.m_width = geometry->width & ~1;
            area.m_height = geometry->height & ~1;
            session->m_x11 = std::make_unique<x11_session_t>(sink, options.m_fps, window, true, area, options.m_cursor);
            video = true;
        }
#endif
#if PH_CAPTURE_PORTAL && PH_CAPTURE_PIPEWIRE
        if (id == "portal") {
            session->m_portal = std::make_unique<portal_t>();
            if (!session->m_portal->available()) {
                return make_error(errc_t::unsupported, "нет подключения к D-Bus сеанса");
            }
            auto opened = session->m_portal->open(options.m_cursor, options.m_cancel);
            if (!opened) {
                return opened.error();
            }
            session->m_portal_video = std::make_unique<portal_video_t>(sink, options.m_fps);
            std::string error;
            if (!session->m_portal_video->start(session->m_portal->fd(), session->m_portal->node(), error)) {
                return make_error(errc_t::unsupported, error);
            }
            video = true;
        }
#endif
        if (!video && !id.empty()) {
            return make_error(errc_t::invalid_argument, "неизвестный источник захвата");
        }
#if PH_CAPTURE_PIPEWIRE
        if (options.m_audio != audio_mode_t::none) {
            std::string target;
            if (options.m_audio == audio_mode_t::application) {
                const std::string app = options.m_audio_app.starts_with("pa:") ? options.m_audio_app.substr(3) : "";
                for (const auto& node : list_audio_streams()) {
                    if (!app.empty() && node.m_app == app) {
                        target = node.m_serial.empty() ? std::to_string(node.m_id) : node.m_serial;
                        break;
                    }
                }
                if (target.empty()) {
                    return make_error(errc_t::not_found, "приложение для звука не найдено (не воспроизводит звук?)");
                }
            }
            session->m_audio = std::make_unique<pw_audio_t>(sink);
            std::string error;
            if (!session->m_audio->start(target, error)) {
                return make_error(errc_t::unsupported, "звук не захватывается: " + error);
            }
            session->m_audio_mode = options.m_audio;
        }
#else
        if (options.m_audio != audio_mode_t::none) {
            return make_error(errc_t::unsupported, "захват звука требует PipeWire");
        }
#endif
        if (!video && session->audio_mode() == audio_mode_t::none) {
            return make_error(errc_t::invalid_argument, "нечего захватывать");
        }
        return std::unique_ptr<session_t>(std::move(session));
    }

private:
    bool m_wayland = false;
    bool m_x11 = false;
    bool m_portal = false;
};

} // namespace

std::unique_ptr<backend_t> make_backend() {
    return std::make_unique<linux_backend_t>();
}

hw_decode_t query_hw_decode() {
    hw_decode_t caps;
#if PH_CAPTURE_VAAPI
    const int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return caps;
    }
    VADisplay display = vaGetDisplayDRM(fd);
    int major = 0;
    int minor = 0;
    if (display && vaInitialize(display, &major, &minor) == VA_STATUS_SUCCESS) {
        std::vector<VAProfile> profiles(static_cast<size_t>(std::max(vaMaxNumProfiles(display), 1)));
        int count = 0;
        if (vaQueryConfigProfiles(display, profiles.data(), &count) == VA_STATUS_SUCCESS) {
            auto decodes = [&](VAProfile profile) {
                if (std::find(profiles.begin(), profiles.begin() + count, profile) == profiles.begin() + count) {
                    return false;
                }
                std::vector<VAEntrypoint> entries(static_cast<size_t>(std::max(vaMaxNumEntrypoints(display), 1)));
                int n = 0;
                if (vaQueryConfigEntrypoints(display, profile, entries.data(), &n) != VA_STATUS_SUCCESS) {
                    return false;
                }
                return std::find(entries.begin(), entries.begin() + n, VAEntrypointVLD) != entries.begin() + n;
            };
            caps.m_h264 = decodes(VAProfileH264High) || decodes(VAProfileH264Main);
            caps.m_hevc = decodes(VAProfileHEVCMain);
            caps.m_hevc10 = decodes(VAProfileHEVCMain10);
            caps.m_av1 = decodes(VAProfileAV1Profile0);
        }
        vaTerminate(display);
    }
    close(fd);
#endif
    return caps;
}

int64_t process_cpu_time_us() {
    timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
        return -1;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000 + ts.tv_nsec / 1000;
}

} // namespace ph::capture
