// Точка входа десктопного клиента: окна SDL3, общий GL-контекст, контексты ImGui,
// событийный цикл без активного ожидания.

#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/time.hpp"
#include "image/image.hpp"
#include "platform/platform.hpp"
#include "ui/app.hpp"
#include "ui/gl.hpp"
#include "ui/theme.hpp"
#include "ui/video_target.hpp"
#include "ui/views.hpp"

#include <imgui_internal.h>

#include <cstdio>
#include <cstdlib>
#include <string_view>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl3.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>

using namespace ph;

namespace {

constexpr std::string_view k_log = "main";
constexpr int64_t k_input_redraw_ms = 350;  // ImGui нужно несколько кадров после ввода (hover, анимации)
constexpr int k_default_w = 1280;
constexpr int k_default_h = 780;
constexpr int k_pip_default_w = 480;

// Семейство декодера для самотеста: «videotoolbox» и «videotoolbox-copy» — одно аппаратное
// декодирование, пусто и «no» — программное.
std::string_view hwdec_family(std::string_view hwdec) {
    if (hwdec == "no") {
        return {};
    }
    if (hwdec.ends_with("-copy")) {
        hwdec.remove_suffix(5);
    }
    return hwdec;
}

#if defined(__APPLE__)
constexpr const char* k_glsl = "#version 150";
#else
constexpr const char* k_glsl = "#version 330 core";
#endif

std::atomic<bool> g_wake_pending{false};
Uint32 g_wake_event = 0;

void wakeup() {
    // Объединяем пробуждения: в очереди SDL не больше одного такого события.
    if (!g_wake_pending.exchange(true)) {
        SDL_Event event{};
        event.type = g_wake_event;
        SDL_PushEvent(&event);
    }
}

struct window_t {
    SDL_Window* m_window = nullptr;
    ImGuiContext* m_imgui = nullptr;
    int64_t m_redraw_until_ms = 0;
    bool m_dirty = true;

    SDL_WindowID id() const { return m_window ? SDL_GetWindowID(m_window) : 0; }
    bool visible() const {
        if (!m_window) {
            return false;
        }
        const SDL_WindowFlags flags = SDL_GetWindowFlags(m_window);
        return (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) == 0;
    }
    void touch(int64_t now_ms) {
        m_dirty = true;
        m_redraw_until_ms = now_ms + k_input_redraw_ms;
    }
};

float ui_scale_for(SDL_Window* window, const config::settings_t& settings) {
    if (settings.m_ui_scale > 0) {
        return settings.m_ui_scale;
    }
    const float scale = SDL_GetDisplayContentScale(SDL_GetDisplayForWindow(window));
    return scale > 0 ? scale : 1.0f;
}

ImGuiContext* create_imgui(SDL_Window* window, SDL_GLContext gl, const std::filesystem::path& resources,
                           const config::settings_t& settings) {
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ui::load_fonts(io.Fonts, resources);
    ImGui_ImplSDL3_InitForOpenGL(window, gl);
    ImGui_ImplOpenGL3_Init(k_glsl);
    ui::apply_theme(settings.m_theme, ui_scale_for(window, settings));
    return ctx;
}

void destroy_imgui(window_t& w) {
    if (!w.m_imgui) {
        return;
    }
    ImGui::SetCurrentContext(w.m_imgui);
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(w.m_imgui);
    w.m_imgui = nullptr;
}

SDL_WindowID event_window(const SDL_Event& e) {
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return e.key.windowID;
    case SDL_EVENT_TEXT_INPUT: return e.text.windowID;
    case SDL_EVENT_TEXT_EDITING: return e.edit.windowID;
    case SDL_EVENT_MOUSE_MOTION: return e.motion.windowID;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: return e.button.windowID;
    case SDL_EVENT_MOUSE_WHEEL: return e.wheel.windowID;
    case SDL_EVENT_DROP_FILE:
    case SDL_EVENT_DROP_TEXT:
    case SDL_EVENT_DROP_BEGIN:
    case SDL_EVENT_DROP_COMPLETE: return e.drop.windowID;
    default:
        if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST) {
            return e.window.windowID;
        }
        return 0;
    }
}

// Иконка окна (панель задач, переключатель окон) из ресурсов приложения.
void set_window_icon(SDL_Window* window, const std::filesystem::path& resources) {
    if (platform::app_icon_from_bundle()) {
        return;
    }
    std::ifstream in(resources / "icons" / "pshonhub.png", std::ios::binary);
    const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto image = image::decode(as_bytes(data), image_limits_t{});
    if (!image) {
        return;
    }
    SDL_Surface* surface = SDL_CreateSurfaceFrom(image->m_width, image->m_height, SDL_PIXELFORMAT_RGBA32,
                                                 image->m_pixels.data(), image->m_width * 4);
    if (surface) {
        SDL_SetWindowIcon(window, surface);
        SDL_DestroySurface(surface);
    }
}

// Глобальное состояние PiP для hit-test (вызывается SDL синхронно в GUI-потоке).
ui::pip_ui_state_t* g_pip_state = nullptr;

SDL_HitTestResult SDLCALL pip_hit_test(SDL_Window* window, const SDL_Point* p, void*) {
    int w = 0;
    int h = 0;
    SDL_GetWindowSize(window, &w, &h);
    const int edge = 8;
    const bool left = p->x < edge;
    const bool right = p->x >= w - edge;
    const bool top = p->y < edge;
    const bool bottom = p->y >= h - edge;
    if (top && left) {
        return SDL_HITTEST_RESIZE_TOPLEFT;
    }
    if (top && right) {
        return SDL_HITTEST_RESIZE_TOPRIGHT;
    }
    if (bottom && left) {
        return SDL_HITTEST_RESIZE_BOTTOMLEFT;
    }
    if (bottom && right) {
        return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
    }
    if (left) {
        return SDL_HITTEST_RESIZE_LEFT;
    }
    if (right) {
        return SDL_HITTEST_RESIZE_RIGHT;
    }
    if (top) {
        return SDL_HITTEST_RESIZE_TOP;
    }
    if (bottom) {
        return SDL_HITTEST_RESIZE_BOTTOM;
    }
    if (g_pip_state && g_pip_state->m_controls_visible) {
        const auto& r = g_pip_state->m_controls_rect;
        const float x = static_cast<float>(p->x);
        const float y = static_cast<float>(p->y);
        if (r[2] > 0 && x >= r[0] && y >= r[1] && x < r[0] + r[2] && y < r[1] + r[3]) {
            return SDL_HITTEST_NORMAL;
        }
        const auto& t = g_pip_state->m_top_rect;
        if (t[2] > 0 && x >= t[0] && y >= t[1] && x < t[0] + t[2] && y < t[1] + t[3]) {
            return SDL_HITTEST_NORMAL;
        }
    }
    return SDL_HITTEST_DRAGGABLE;
}

class application_t {
public:
    int run(int argc, char** argv);

private:
    bool init();
    void shutdown();
    void process_event(const SDL_Event& e);
    void frame();
    void live_resize_frame(SDL_WindowID id);
    static bool SDLCALL event_watch(void* user, SDL_Event* e);
    void render_window(window_t& w, bool pip, const ui::video_frame_t& video);
    void handle_requests(const ui::window_requests_t& requests);
    void open_pip();
    void close_pip();
    void apply_pip_window();
    void apply_hotkeys();
    void restore_main_geometry();
    void save_geometry();
    int compute_timeout_ms();
    void selftest_step(int64_t now_ms);
    void selftest_live_step(int64_t now_ms);
    std::string live_state_text() const {
        return m_app->playback().phase() == client::local_phase_t::error ? m_app->playback().error()
                                                                          : ui::live_placeholder_text(*m_app);
    }
    void update_video_decoding(bool video_visible, int64_t now_ms);
    void save_screenshot(const std::string& path, int width, int height);

    // Самотест: сценарий без участия пользователя со снимками окон (для проверки и CI).
    struct selftest_t {
        std::filesystem::path m_dir;
        std::string m_url;
        std::string m_server;
        int m_step = 0;
        int64_t m_step_at_ms = 0;
        uint64_t m_generation = 0;
        int64_t m_revision = 0; // ревизия воспроизведения комнаты до переключения раздела
        int64_t m_saved_video_off_delay_ms = 0; // укороченная задержка выключения видео на время полного экрана
        double m_position = 0;
        std::string m_hwdec; // декодер до сворачивания: после возврата видео должен быть тем же
        bool m_failed = false;
        std::vector<std::string> m_report;
        std::string m_saved_auth_browser;
        // Переопределения вида для снимков (PSHONHUB_SELFTEST_THEME/SCALE/SIZE) не сохраняются в настройки.
        std::optional<config::theme_t> m_saved_theme;
        std::optional<float> m_saved_ui_scale;
        bool m_size_override = false;
        // Трансляция: «stream» — ведёт трансляцию, «watch» — смотрит её (второй процесс).
        std::string m_live_role;
        std::string m_stream_id;
        std::string m_live_room_id;
        std::vector<double> m_latencies;
        uint64_t m_frames = 0;
        int64_t m_list_ms = 0;
    };
    std::optional<selftest_t> m_selftest;
    std::string m_screenshot_main;
    std::string m_screenshot_pip;
    int m_exit_code = 0;

    std::filesystem::path m_resources;
    std::filesystem::path m_data;
    SDL_GLContext m_gl = nullptr;
    window_t m_main;
    window_t m_pip;
    bool m_pip_open = false;
    std::unique_ptr<ui::app_t> m_app;
    ui::main_ui_state_t m_main_state;
    ui::pip_ui_state_t m_pip_state;
    ui::video_target_t m_video;
    ImVec2 m_video_request{0, 0};
    std::unique_ptr<platform::global_hotkeys_t> m_hotkeys;
    std::optional<platform::hotkey_t> m_pending_hotkey;
    bool m_running = true;
    bool m_in_frame = false;
    int m_last_video_w = 0;
    int m_last_video_h = 0;
    // Видео нигде не видно с этого момента (0 — видно). Выключается не сразу: переключение между
    // окнами и короткое сворачивание не должны дёргать видеодорожку.
    int64_t m_video_hidden_since_ms = 0;
    int64_t m_video_off_delay_ms = 10'000;
};

bool application_t::init() {
    SDL_SetHint(SDL_HINT_APP_NAME, "PshonHub");
#if defined(__linux__)
    // VA-API interop в mpv требует EGL; на X11 SDL по умолчанию создаёт GLX-контекст.
    SDL_SetHint(SDL_HINT_VIDEO_FORCE_EGL, "1");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        log::error(k_log, "SDL_Init: {}", SDL_GetError());
        return false;
    }
    g_wake_event = SDL_RegisterEvents(1);

#if defined(__APPLE__)
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
#endif
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    m_main.m_window = SDL_CreateWindow("PshonHub", k_default_w, k_default_h,
                                       SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                           SDL_WINDOW_HIDDEN);
    if (!m_main.m_window) {
        log::error(k_log, "SDL_CreateWindow: {}", SDL_GetError());
        return false;
    }
    SDL_SetWindowMinimumSize(m_main.m_window, 760, 480);
    m_gl = SDL_GL_CreateContext(m_main.m_window);
    if (!m_gl) {
        log::error(k_log, "SDL_GL_CreateContext: {}", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(m_main.m_window, m_gl);
    SDL_GL_SetSwapInterval(m_selftest ? 0 : 1);
    if (!ui::gl::load()) {
        log::error(k_log, "required OpenGL functions are missing");
        return false;
    }

    m_data = platform::data_dir();
    m_resources = platform::resource_dir();
    log::add_sink([file = std::make_shared<std::ofstream>(m_data / "pshonhub.log", std::ios::trunc)](const log::record_t& r) {
        // Время UTC: по нему жалобу «пропал звук около часа ночи» можно сопоставить с журналом сервера.
        const std::chrono::sys_time<std::chrono::milliseconds> at{std::chrono::milliseconds(r.m_time_ms)};
        *file << std::format("{:%Y-%m-%d %H:%M:%S}Z ", at) << "[" << log::level_name(r.m_level) << "] " << r.m_channel
              << ": " << r.m_text << "\n";
        file->flush();
    });
    log::info(k_log, "PshonHub {} on {}, data: {}", PH_APP_VERSION, platform::platform_name(), path_to_utf8(m_data));

    ui::app_t::paths_t paths{m_data, m_resources, m_data / "settings.json"};
    const bool null_audio = m_selftest && std::getenv("PSHONHUB_SELFTEST_NULL_AUDIO");
    m_app = std::make_unique<ui::app_t>(paths, wakeup, null_audio);
    m_app->set_automatic_updates(!m_selftest);
    if (m_selftest) {
        auto& s = m_app->settings();
        if (const char* theme = std::getenv("PSHONHUB_SELFTEST_THEME")) {
            m_selftest->m_saved_theme = s.m_theme;
            s.m_theme = std::string_view(theme) == "light" ? config::theme_t::light : config::theme_t::dark;
        }
        if (const char* scale = std::getenv("PSHONHUB_SELFTEST_SCALE")) {
            m_selftest->m_saved_ui_scale = s.m_ui_scale;
            s.m_ui_scale = std::strtof(scale, nullptr);
        }
    }
    const auto& settings = m_app->settings();
    m_main.m_imgui = create_imgui(m_main.m_window, m_gl, m_resources, settings);

#if defined(__linux__)
    const SDL_PropertiesID props = SDL_GetWindowProperties(m_main.m_window);
    if (void* x11 = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr)) {
        m_app->player().set_x11_display(x11);
    }
    if (void* wl = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)) {
        m_app->player().set_wayland_display(wl);
    }
#endif
    if (!m_app->player().init(
            [](void*, const char* name) { return reinterpret_cast<void*>(SDL_GL_GetProcAddress(name)); }, nullptr)) {
        m_app->notify("Не удалось инициализировать вывод видео (libmpv render API)", ui::toast_level_t::error);
    }

    restore_main_geometry();
    if (const char* size = m_selftest ? std::getenv("PSHONHUB_SELFTEST_SIZE") : nullptr) {
        int w = 0;
        int h = 0;
        if (std::sscanf(size, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
            SDL_SetWindowSize(m_main.m_window, w, h);
            m_selftest->m_size_override = true;
        }
    }
    if (m_selftest && !m_selftest->m_live_role.empty() && platform::window_caps().m_positioning) {
        SDL_Rect bounds{};
        if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(m_main.m_window), &bounds)) {
            int min_w = 0;
            int min_h = 0;
            SDL_GetWindowMinimumSize(m_main.m_window, &min_w, &min_h);
            const int width = std::max(min_w, bounds.w * 3 / 4);
            const int height = std::max(min_h, std::min(k_default_h, bounds.h));
            const int x = m_selftest->m_live_role == "watch" ? bounds.x + std::max(0, bounds.w - width) : bounds.x;
            SDL_SetWindowSize(m_main.m_window, width, height);
            SDL_SetWindowPosition(m_main.m_window, x, bounds.y);
        }
    }
    set_window_icon(m_main.m_window, m_resources);
    SDL_ShowWindow(m_main.m_window);
    m_main.touch(time::steady_ms()); // несколько первых кадров, пока ImGui стабилизирует раскладку
    m_hotkeys = platform::make_global_hotkeys();
    apply_hotkeys();
    m_app->check_dependencies();
    g_pip_state = &m_pip_state;
    SDL_AddEventWatch(event_watch, this);
    return true;
}

void application_t::restore_main_geometry() {
    const auto& g = m_app->settings().m_main_window;
    if (g.m_width >= 760 && g.m_height >= 480) {
        SDL_SetWindowSize(m_main.m_window, g.m_width, g.m_height);
    }
    if (g.m_x >= 0 && g.m_y >= 0 && platform::window_caps().m_positioning) {
        const SDL_Point point{g.m_x + 40, g.m_y + 40};
        if (SDL_GetDisplayForPoint(&point) != 0) {
            SDL_SetWindowPosition(m_main.m_window, g.m_x, g.m_y);
        }
    } else {
        SDL_SetWindowPosition(m_main.m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    if (g.m_maximized) {
        SDL_MaximizeWindow(m_main.m_window);
    }
}

void application_t::save_geometry() {
    auto& s = m_app->settings();
    const SDL_WindowFlags flags = SDL_GetWindowFlags(m_main.m_window);
    // Размер окна, заданный самотесту через PSHONHUB_SELFTEST_SIZE, не должен стать сохранённым.
    const bool keep_main = m_selftest && m_selftest->m_size_override;
    if (!keep_main) {
        s.m_main_window.m_maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    }
    if (!keep_main && !(flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) {
        SDL_GetWindowPosition(m_main.m_window, &s.m_main_window.m_x, &s.m_main_window.m_y);
        SDL_GetWindowSize(m_main.m_window, &s.m_main_window.m_width, &s.m_main_window.m_height);
    }
    if (m_pip.m_window && m_pip_open) {
        SDL_GetWindowPosition(m_pip.m_window, &s.m_pip_window.m_x, &s.m_pip_window.m_y);
        SDL_GetWindowSize(m_pip.m_window, &s.m_pip_window.m_width, &s.m_pip_window.m_height);
    }
}

void application_t::apply_hotkeys() {
    if (!m_hotkeys) {
        return;
    }
    m_hotkeys->disable();
    if (m_app->settings().m_global_hotkeys && m_hotkeys->supported()) {
        if (!m_hotkeys->enable([this](platform::hotkey_t key) {
                m_pending_hotkey = key;
                wakeup();
            })) {
            log::warn(k_log, "global hotkeys are unavailable");
        }
    }
}

void application_t::open_pip() {
    auto& s = m_app->settings();
    if (!m_pip.m_window) {
        int w = s.m_pip_window.m_width >= 160 ? s.m_pip_window.m_width : k_pip_default_w;
        int h = s.m_pip_window.m_height >= 90 ? s.m_pip_window.m_height : k_pip_default_w * 9 / 16;
        m_pip.m_window = SDL_CreateWindow("PshonHub — PiP", w, h,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_BORDERLESS |
                                              SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
        if (!m_pip.m_window) {
            m_app->notify(std::string("Не удалось создать окно PiP: ") + SDL_GetError(), ui::toast_level_t::error);
            return;
        }
        SDL_SetWindowMinimumSize(m_pip.m_window, 200, 112);
        set_window_icon(m_pip.m_window, m_resources);
        SDL_SetWindowHitTest(m_pip.m_window, pip_hit_test, nullptr);
        const bool positioned = s.m_pip_window.m_x >= 0 && s.m_pip_window.m_y >= 0;
        const SDL_Point saved{s.m_pip_window.m_x + 20, s.m_pip_window.m_y + 20};
        if (positioned && SDL_GetDisplayForPoint(&saved) != 0) {
            SDL_SetWindowPosition(m_pip.m_window, s.m_pip_window.m_x, s.m_pip_window.m_y);
        } else {
            // По умолчанию — правый нижний угол рабочей области текущего монитора.
            SDL_Rect usable{};
            if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(m_main.m_window), &usable)) {
                SDL_SetWindowPosition(m_pip.m_window, usable.x + usable.w - w - 24, usable.y + usable.h - h - 24);
            }
        }
        SDL_GL_MakeCurrent(m_pip.m_window, m_gl);
        m_pip.m_imgui = create_imgui(m_pip.m_window, m_gl, m_resources, s);
        ImGui::SetCurrentContext(m_main.m_imgui);
    }
    apply_pip_window();
    SDL_ShowWindow(m_pip.m_window);
    SDL_RaiseWindow(m_pip.m_window);
    m_pip_open = true;
    m_main_state.m_in_pip = true;
    if (s.m_pip_hide_main) {
        SDL_HideWindow(m_main.m_window);
    }
    m_pip.touch(time::steady_ms());
    m_video.clear_frame();
}


void application_t::close_pip() {
    if (!m_pip_open) {
        return;
    }
    save_geometry();
    SDL_HideWindow(m_pip.m_window);
    m_pip_open = false;
    m_main_state.m_in_pip = false;
    SDL_ShowWindow(m_main.m_window);
    SDL_RaiseWindow(m_main.m_window);
    m_main.touch(time::steady_ms());
    m_video.clear_frame();
}

void application_t::apply_pip_window() {
    if (!m_pip.m_window) {
        return;
    }
    const auto& s = m_app->settings();
    const auto caps = platform::window_caps();
    if (caps.m_always_on_top) {
        SDL_SetWindowAlwaysOnTop(m_pip.m_window, s.m_pip_always_on_top);
        platform::configure_pip_window(m_pip.m_window, s.m_pip_always_on_top);
    }
    if (!SDL_SetWindowOpacity(m_pip.m_window, s.m_pip_opacity)) {
        log::debug(k_log, "window opacity unsupported: {}", SDL_GetError());
    }
    apply_hotkeys();
}

void application_t::handle_requests(const ui::window_requests_t& r) {
    if (r.m_video_size_px.x > 0) {
        m_video_request = r.m_video_size_px;
    }
    if (r.m_toggle_pip) {
        m_pip_open ? close_pip() : open_pip();
    }
    if (r.m_close_pip) {
        close_pip();
    }
    if (r.m_toggle_fullscreen) {
        const bool fs = (SDL_GetWindowFlags(m_main.m_window) & SDL_WINDOW_FULLSCREEN) != 0;
        SDL_SetWindowFullscreen(m_main.m_window, !fs);
    }
    if (r.m_theme_changed) {
        for (window_t* w : {&m_main, &m_pip}) {
            if (w->m_imgui) {
                ImGuiContext* prev = ImGui::GetCurrentContext();
                ImGui::SetCurrentContext(w->m_imgui);
                ui::apply_theme(m_app->settings().m_theme, ui_scale_for(w->m_window, m_app->settings()));
                ImGui::SetCurrentContext(prev);
                w->touch(time::steady_ms());
            }
        }
    }
    if (r.m_apply_pip_window) {
        apply_pip_window();
    }
    if (r.m_open_background_file) {
        // Фильтры должны жить до вызова колбэка.
        static const SDL_DialogFileFilter k_filters[] = {{"Изображения", "png;jpg;jpeg;webp"}};
        SDL_ShowOpenFileDialog(
            [](void* user, const char* const* files, int) {
                // Колбэк может прийти из другого потока — передаём результат в GUI-поток.
                if (!files || !files[0]) {
                    return;
                }
                auto* self = static_cast<application_t*>(user);
                const std::string file = files[0];
                self->m_app->queue().post([self, file] { self->m_app->upload_background_file(utf8_to_path(file)); });
            },
            this, m_main.m_window, k_filters, 1, nullptr, false);
    }
}

void application_t::process_event(const SDL_Event& e) {
    const int64_t now_ms = time::steady_ms();
    if (e.type == g_wake_event) {
        g_wake_pending = false;
        return;
    }
    if (e.type == SDL_EVENT_QUIT) {
        m_running = false;
        return;
    }
    const SDL_WindowID id = event_window(e);
    window_t* target = id == m_main.id() ? &m_main : (m_pip.m_window && id == m_pip.id() ? &m_pip : nullptr);
    if (!target) {
        return;
    }
    if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        if (target == &m_pip) {
            close_pip();
        } else {
            m_running = false;
        }
        return;
    }
    if (e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
        m_main_state.m_fullscreen = e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
    }
    if (e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED || e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED) {
        ImGuiContext* prev = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(target->m_imgui);
        ui::apply_theme(m_app->settings().m_theme, ui_scale_for(target->m_window, m_app->settings()));
        ImGui::SetCurrentContext(prev);
    }
    // Ссылка или файл, перетащенные на окно, — в конец очереди.
    if ((e.type == SDL_EVENT_DROP_TEXT || e.type == SDL_EVENT_DROP_FILE) && target == &m_main && e.drop.data) {
        std::string_view text(e.drop.data);
        text = text.substr(0, text.find_first_of("\r\n")); // из списка ссылок — первая
        if (!m_app->room().in_room()) {
            m_app->notify("Сначала войдите в комнату", ui::toast_level_t::warning);
        } else if (m_app->add_external_link(text)) {
            m_main_state.m_tab = ui::sidebar_tab_t::queue;
            m_main_state.m_watch.m_queue_open = true; // в широком режиме очередь под плеером
        } else {
            m_app->notify("Ссылка не распознана ни одним источником", ui::toast_level_t::warning);
        }
        m_main.m_dirty = true;
    }
    ImGui::SetCurrentContext(target->m_imgui);
    ImGui_ImplSDL3_ProcessEvent(&e);
    target->touch(now_ms);
}

void application_t::update_video_decoding(bool video_visible, int64_t now_ms) {
    const auto& st = m_app->player().status();
    if (video_visible || !m_app->settings().m_video_off_when_hidden) {
        m_video_hidden_since_ms = 0;
        if (!st.m_video_enabled && !m_app->playback().audio_only()) {
            m_app->playback().set_video_enabled(true, time::steady_us());
        }
        return;
    }
    if (m_video_hidden_since_ms == 0) {
        m_video_hidden_since_ms = now_ms;
    } else if (st.m_video_enabled && st.m_has_media && now_ms - m_video_hidden_since_ms >= m_video_off_delay_ms) {
        m_app->playback().set_video_enabled(false, time::steady_us());
    }
}

int application_t::compute_timeout_ms() {
    const int64_t now_us = time::steady_us();
    const int64_t now_ms = now_us / 1000;
    int64_t timeout = m_app->next_wakeup_ms(now_us);
    for (window_t* w : {&m_main, &m_pip}) {
        if (!w->m_window || !w->visible()) {
            continue;
        }
        if (w->m_dirty) {
            return 0;
        }
        if (w->m_redraw_until_ms > now_ms) {
            timeout = std::min<int64_t>(timeout, 16);
        }
    }
    if (m_main.visible() && ui::main_needs_animation(*m_app, m_main_state)) {
        timeout = std::min<int64_t>(timeout, 33);
    }
    if (m_pip_open && m_pip_state.m_controls_visible) {
        timeout = std::min<int64_t>(timeout, std::max<int64_t>(16, m_pip_state.m_controls_until_ms - now_ms));
    }
    // Время на экране обновляется дважды в секунду, если кадров видео нет (например, аудио).
    if (m_app->playback().room_playing()) {
        timeout = std::min<int64_t>(timeout, 500);
    }
    return static_cast<int>(std::clamp<int64_t>(timeout, 0, 5000));
}

void application_t::render_window(window_t& w, bool pip, const ui::video_frame_t& video) {
    SDL_GL_MakeCurrent(w.m_window, m_gl);
    ImGui::SetCurrentContext(w.m_imgui);
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ui::window_requests_t requests;
    if (pip) {
        ui::draw_pip_window(*m_app, m_pip_state, video, requests);
    } else {
        ui::draw_main_window(*m_app, m_main_state, video, requests);
    }
    ImGui::Render();
    int width = 0;
    int height = 0;
    SDL_GetWindowSizeInPixels(w.m_window, &width, &height);
    const auto& g = ui::gl::fn();
    g.Viewport(0, 0, width, height);
    const ImVec4 bg = pip ? ImVec4(0, 0, 0, 1) : ui::palette().m_bg;
    g.ClearColor(bg.x, bg.y, bg.z, 1.0f);
    g.Clear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    std::string& shot = pip ? m_screenshot_pip : m_screenshot_main;
    if (!shot.empty()) {
        save_screenshot(shot, width, height);
        shot.clear();
    }
    SDL_GL_SwapWindow(w.m_window);
    w.m_dirty = false;
    const bool shows_video = pip == m_pip_open;
    if (shows_video) {
        m_app->player().report_swap();
    }
    // Окно видео ведёт размер текстуры; обработку запросов делаем после кадра.
    if (!shows_video) {
        requests.m_video_size_px = ImVec2(0, 0);
    }
    handle_requests(requests);
}

bool SDLCALL application_t::event_watch(void* user, SDL_Event* e) {
    // Пока пользователь тянет край окна, macOS и Windows крутят собственный модальный цикл и run()
    // стоит: без этого видео замирает, синхронизация не тикает, а новая область окна — мусор.
    // SDL присылает EXPOSED с data1 = 1 из главного потока именно для перерисовки отсюда.
    if (e->type == SDL_EVENT_WINDOW_EXPOSED && e->window.data1 == 1) {
        static_cast<application_t*>(user)->live_resize_frame(e->window.windowID);
    }
    return true;
}

void application_t::live_resize_frame(SDL_WindowID id) {
    if (m_in_frame || !m_running) {
        return;
    }
    const int64_t now_ms = time::steady_ms();
    if (id == m_main.id()) {
        m_main.touch(now_ms);
    } else if (m_pip.m_window && id == m_pip.id()) {
        m_pip.touch(now_ms);
    }
    frame();
}

void application_t::frame() {
    m_in_frame = true;
    struct in_frame_reset_t {
        bool& m_flag;
        ~in_frame_reset_t() { m_flag = false; }
    } in_frame_reset{m_in_frame};
    const int64_t now_us = time::steady_us();
    const int64_t now_ms = now_us / 1000;
    if (m_app->queue().drain() > 0) {
        m_main.m_dirty = true;
        m_pip.m_dirty = m_pip_open;
    }
    m_app->tick(now_us);
    if (m_selftest) {
        if (m_selftest->m_live_role.empty()) {
            selftest_step(now_ms);
        } else {
            selftest_live_step(now_ms);
        }
    }

    if (m_pending_hotkey) {
        const auto key = *m_pending_hotkey;
        m_pending_hotkey.reset();
        auto& pb = m_app->playback();
        switch (key) {
        case platform::hotkey_t::play_pause: pb.toggle_pause(); break;
        case platform::hotkey_t::toggle_pip: m_pip_open ? close_pip() : open_pip(); break;
        case platform::hotkey_t::seek_back: pb.seek_relative(-10); break;
        case platform::hotkey_t::seek_forward: pb.seek_relative(10); break;
        case platform::hotkey_t::next: pb.next(); break;
        }
        m_main.m_dirty = true;
        m_pip.m_dirty = m_pip_open;
    }

    // PiP: соотношение сторон окна следует за видео.
    const auto& st = m_app->player().status();
    if (m_pip.m_window && st.m_width > 0 && st.m_height > 0 &&
        (st.m_width != m_last_video_w || st.m_height != m_last_video_h)) {
        m_last_video_w = st.m_width;
        m_last_video_h = st.m_height;
        const float ar = static_cast<float>(st.m_width) / static_cast<float>(st.m_height);
        SDL_SetWindowAspectRatio(m_pip.m_window, ar, ar);
    }

    window_t& video_window = m_pip_open ? m_pip : m_main;
    const bool video_visible = video_window.visible() && !(m_pip_open && !m_pip.m_imgui);
    update_video_decoding(video_visible, now_ms);
    if (m_app->player().frame_pending()) {
        SDL_GL_MakeCurrent(video_window.m_window, m_gl);
        if (video_visible && m_video_request.x > 0) {
            m_video.render(m_app->player(), static_cast<int>(m_video_request.x), static_cast<int>(m_video_request.y));
            video_window.m_dirty = true;
        } else {
            // Окно скрыто или свёрнуто: кадр поглощается без отрисовки.
            m_app->player().skip_frame();
        }
    }
    ui::video_frame_t video;
    video.m_texture = m_video.texture();
    video.m_width = m_video.width();
    video.m_height = m_video.height();
    video.m_video_width = st.m_width;
    video.m_video_height = st.m_height;
    video.m_valid = m_video.has_frame();

    const bool animate_main = ui::main_needs_animation(*m_app, m_main_state);
    if (m_main.visible() && (m_main.m_dirty || m_main.m_redraw_until_ms > now_ms || animate_main ||
                             m_app->playback().room_playing())) {
        render_window(m_main, false, video);
    }
    if (m_pip_open && m_pip.visible() &&
        (m_pip.m_dirty || m_pip.m_redraw_until_ms > now_ms || m_pip_state.m_controls_visible)) {
        render_window(m_pip, true, video);
    }
}

int application_t::run(int argc, char** argv) {
    log::add_sink(log::stderr_sink());
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--debug") {
            log::set_min_level(log::level_t::debug);
        } else if (arg == "--selftest" && i + 1 < argc) {
            m_selftest.emplace();
            m_selftest->m_dir = utf8_to_path(argv[++i]);
            m_selftest->m_url = "https://www.youtube.com/watch?v=aqz-KE-bpKQ";
            m_video_off_delay_ms = 500;
        } else if (arg == "--selftest-url" && i + 1 < argc && m_selftest) {
            m_selftest->m_url = argv[++i];
        } else if (arg == "--selftest-server" && i + 1 < argc && m_selftest) {
            m_selftest->m_server = argv[++i];
        } else if (arg == "--selftest-live" && i + 1 < argc && m_selftest) {
            m_selftest->m_live_role = argv[++i];
        }
    }
    if (!init()) {
        shutdown();
        return 1;
    }
    // Ссылка-приглашение в аргументах командной строки (значения параметров самотеста — не она).
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--selftest" || arg == "--selftest-url" || arg == "--selftest-server" || arg == "--selftest-live") {
            ++i;
            continue;
        }
        if (arg.starts_with("pshonhub://") || arg.starts_with("ws://") || arg.starts_with("wss://")) {
            m_app->join(arg, {});
        }
    }
    while (m_running) {
        SDL_Event event;
        if (SDL_WaitEventTimeout(&event, compute_timeout_ms())) {
            process_event(event);
            while (SDL_PollEvent(&event)) {
                process_event(event);
            }
        }
        if (!m_running) {
            break;
        }
        frame();
        if (m_app->exit_requested()) {
            m_running = false;
        }
    }
    shutdown();
    return m_exit_code;
}

void application_t::save_screenshot(const std::string& path, int width, int height) {
    std::vector<unsigned char> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    const auto& g = ui::gl::fn();
    g.PixelStorei(GL_PACK_ALIGNMENT, 1);
    g.ReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    stbi_flip_vertically_on_write(1);
    if (stbi_write_png(path.c_str(), width, height, 4, pixels.data(), width * 4)) {
        log::info("selftest", "screenshot {}", path);
    }
    const auto name = utf8_to_path(path).filename();
    if (m_selftest && m_selftest->m_live_role == "watch" &&
        (name == "31-watching.png" || name == "33-reconnected.png")) {
        // У испытательного рабочего стола светлый нейтральный фон и окно с зелёным градиентом.
        size_t light = 0;
        size_t color = 0;
        for (int y = height / 5; y < 4 * height / 5; ++y) {
            for (int x = width / 20; x < 3 * width / 5; ++x) {
                const size_t i = (static_cast<size_t>(y) * width + x) * 4;
                const int r = pixels[i];
                const int g = pixels[i + 1];
                const int b = pixels[i + 2];
                light += r > 190 && std::abs(r - g) < 20 && std::abs(g - b) < 20;
                color += g >= 112 && g <= 190 && r + 35 < g && b + 35 < g;
            }
        }
        const size_t area = static_cast<size_t>(width) * height;
        if (light < area / 20 || color < area / 1000) {
            log::error("selftest", "live fixture missing in {} (light={}, color={})", path, light, color);
            m_selftest->m_failed = true;
            m_selftest->m_step = 100;
        } else {
            log::info("selftest", "live fixture visible in {} (light={}, color={})", path_to_utf8(name), light, color);
        }
    }
}

void application_t::selftest_step(int64_t now_ms) {
    auto& t = *m_selftest;
    const auto& st = m_app->player().status();
    const auto elapsed = now_ms - t.m_step_at_ms;
    const auto next = [&](std::string note = {}) {
        if (!note.empty()) {
            log::info("selftest", "step {}: {}", t.m_step, note);
            t.m_report.push_back(note);
        }
        ++t.m_step;
        t.m_step_at_ms = now_ms;
        m_main.m_dirty = true;
        m_pip.m_dirty = m_pip_open;
    };
    const auto fail = [&](const std::string& why) {
        log::error("selftest", "FAILED at step {}: {}", t.m_step, why);
        t.m_failed = true;
        t.m_step = 100;
    };
    const auto shot = [&](bool pip, const char* name) {
        std::error_code ec;
        std::filesystem::create_directories(t.m_dir, ec);
        (pip ? m_screenshot_pip : m_screenshot_main) = path_to_utf8(t.m_dir / name);
    };
    // Окно ImGui главного окна, отрисованное в последнем кадре, по части имени (дочерние окна
    // называются путём от родителя).
    const auto active_window = [&](std::string_view part) -> const ImGuiWindow* {
        ImGui::SetCurrentContext(m_main.m_imgui);
        for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
            if (w->Active && std::string_view(w->Name).find(part) != std::string_view::npos) {
                return w;
            }
        }
        return nullptr;
    };
    // Смена раскладки не трогает воспроизведение: ни команды комнате, ни перезагрузки потока.
    const auto wide_unchanged = [&]() {
        if (m_app->room().room().m_playback.m_revision != t.m_revision) {
            fail("layout change sent a room playback command");
            return false;
        }
        if (st.m_load_generation != t.m_generation || m_app->playback().override_item()) {
            fail("layout change reloaded or replaced the stream");
            return false;
        }
        return true;
    };
    switch (t.m_step) {
    case 0:
        if (elapsed > 1200) {
            shot(false, "00-lobby.png");
            next("lobby rendered");
        }
        break;
    case 1:
        if (t.m_server.empty()) {
            m_app->connect_local();
        } else {
            m_app->connect_server(t.m_server);
            client::create_room_options_t options;
            options.m_name = "Самотест";
            m_app->create_room(options);
        }
        next();
        break;
    case 2:
        if (m_app->room().in_room()) {
            m_app->add_input(t.m_url, "end");
            next("joined room, adding " + t.m_url);
        } else if (elapsed > 10'000) {
            fail("could not enter a room");
        }
        break;
    case 3:
        if (st.m_has_media && st.m_started && !st.m_paused && st.m_position > 3.0) {
            t.m_generation = st.m_load_generation;
            next(std::format("playing at {:.1f}s, hwdec={}, {}x{}", st.m_position, st.m_hwdec, st.m_width, st.m_height));
        } else if (elapsed > 60'000) {
            fail("playback did not start: " + m_app->playback().error());
        }
        break;
    case 4:
        if (elapsed > 1500) {
            shot(false, "01-main-playing.png");
            t.m_position = st.position_now(time::steady_us());
            next("main window captured");
        }
        break;
    case 5:
        if (m_screenshot_main.empty() && !m_pip_open) {
            open_pip();
            t.m_step_at_ms = now_ms;
            log::info("selftest", "PiP opened");
        }
        if (m_pip_open && elapsed > 2000) {
            // Элементы управления поверх кадра — на снимке (внедрённую позицию мыши SDL перезаписывает).
            m_pip_state.m_force_controls = true;
            m_pip.m_dirty = true;
        }
        if (m_pip_open && elapsed > 2500) {
            m_pip_state.m_controls_until_ms = now_ms + 3000;
            m_pip_state.m_controls_visible = true;
            shot(true, "02-pip.png");
            const double pos = st.position_now(time::steady_us());
            if (st.m_load_generation != t.m_generation) {
                fail("stream was reloaded when switching to PiP");
            } else if (pos < t.m_position + 1.5) {
                fail(std::format("position did not advance in PiP ({:.2f} -> {:.2f})", t.m_position, pos));
            } else {
                next(std::format("PiP without reload, position {:.2f} -> {:.2f}", t.m_position, pos));
            }
        }
        break;
    case 6:
        m_pip_state.m_force_controls = false;
        if (elapsed > 600) {
            close_pip();
            next("PiP closed");
        }
        break;
    case 7:
        if (elapsed > 1500) {
            shot(false, "03-main-after-pip.png");
            if (st.m_load_generation != t.m_generation) {
                fail("stream was reloaded when returning from PiP");
            } else {
                next("returned to main window without reload");
            }
        }
        break;
    case 8: {
        // Фон комнаты: генерируем изображение, загружаем и применяем.
        const int w = 1600;
        const int h = 900;
        std::vector<unsigned char> px(static_cast<size_t>(w) * h * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                unsigned char* p = px.data() + (static_cast<size_t>(y) * w + x) * 3;
                const bool stripe = ((x + y) / 60) % 2 == 0;
                p[0] = static_cast<unsigned char>(40 + 180 * x / w);
                p[1] = static_cast<unsigned char>(stripe ? 90 : 30);
                p[2] = static_cast<unsigned char>(200 - 150 * y / h);
            }
        }
        const auto file = t.m_dir / "background-source.png";
        std::error_code ec;
        std::filesystem::create_directories(t.m_dir, ec);
        stbi_flip_vertically_on_write(0);
        stbi_write_png(path_to_utf8(file).c_str(), w, h, 3, px.data(), w * 3);
        m_app->upload_background_file(file);
        next("background image generated and uploading");
        break;
    }
    case 9: {
        auto& upload = m_app->background_upload();
        if (upload.m_result) {
            protocol::background_t bg;
            bg.m_kind = protocol::background_kind_t::image;
            bg.m_asset = upload.m_result->m_id;
            bg.m_origin = upload.m_origin;
            bg.m_dim = 0.35;
            bg.m_blur = 0.15;
            upload.m_result.reset();
            m_app->apply_background(bg);
            next("background uploaded and applied");
        } else if (!upload.m_busy && !upload.m_error.empty()) {
            fail("background upload failed: " + upload.m_error);
        } else if (elapsed > 15'000) {
            fail("background upload timed out");
        }
        break;
    }
    case 10:
        if (m_app->room().room().m_settings.m_background.m_kind == protocol::background_kind_t::image &&
            m_app->backdrop().visible(ImGui::GetTime()) && !m_app->backdrop().animating(ImGui::GetTime()) &&
            elapsed > 800) {
            shot(false, "05-room-background.png");
            next("room background visible");
        } else if (!m_app->backdrop().error().empty()) {
            fail("backdrop error: " + m_app->backdrop().error());
        } else if (elapsed > 15'000) {
            fail("backdrop did not appear");
        }
        break;
    case 11:
        if (elapsed > 500) {
            m_main_state.m_room_settings_open = true;
            next();
        }
        break;
    case 12:
        if (elapsed > 900) {
            shot(false, "06-room-settings.png");
            next("room settings captured");
        }
        break;
    case 13:
        if (elapsed > 300) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            // Окно настроек комнаты могло ещё не открыться — закрывать нечего.
            if (ImGui::GetCurrentContext()->OpenPopupStack.Size > 0) {
                ImGui::ClosePopupToLevel(0, false);
            }
            m_main_state.m_settings_open = true;
            m_main_state.m_settings_tab = ui::settings_tab_t::network;
            next();
        }
        break;
    case 14:
        if (elapsed > 800) {
            shot(false, "04-settings.png");
            next("settings captured");
        }
        break;
    case 15:
        if (elapsed > 300) {
            m_main_state.m_settings_tab = ui::settings_tab_t::playback;
            // Показать подсказки входа из браузера; значение возвращается на шаге 17 до сохранения.
            t.m_saved_auth_browser = m_app->settings().m_youtube_auth_browser;
            m_app->settings().m_youtube_auth_browser = "chrome";
            next();
        }
        break;
    case 16:
        if (elapsed > 800) {
            shot(false, "07-settings-playback.png");
            next("playback settings captured");
        }
        break;
    case 17:
        m_app->settings().m_youtube_auth_browser = t.m_saved_auth_browser;
        if (elapsed > 300) {
            m_main_state.m_settings_tab = ui::settings_tab_t::updates;
            next();
        }
        break;
    case 18:
        if (elapsed > 800) {
            shot(false, "10-settings-updates.png");
            next("updates settings captured");
        }
        break;
    case 19:
        m_app->settings().m_youtube_auth_browser = t.m_saved_auth_browser;
        if (elapsed > 300) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            if (ImGui::GetCurrentContext()->OpenPopupStack.Size > 0) {
                ImGui::ClosePopupToLevel(0, false);
            }
            m_main_state.m_settings_open = false;
            next();
        }
        break;
    case 20:
        // Контекстное меню строки очереди: правый щелчок по первой строке списка.
        if (elapsed > 500) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            const ImGuiWindow* list = nullptr;
            for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
                if (std::string_view(w->Name).find("##queue_list") != std::string_view::npos && w->Active) {
                    list = w;
                }
            }
            if (!list) {
                fail("queue list not found");
                break;
            }
            const float row_y = list->Pos.y + ui::scaled(ui::tok::thumb_h) * 0.5f;
            ImGuiIO& io = ImGui::GetIO();
            io.AddMousePosEvent(list->Pos.x + list->Size.x * 0.3f, row_y);
            io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
            io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
            // Образец письменностей из запасных шрифтов — виден на снимке во всплывающем сообщении.
            m_app->notify("Шрифты: 𝗕𝗼𝗹𝗱 𝘐𝘵𝘢𝘭𝘪𝘤 𝔉𝔯𝔞𝔨 𝟏𝟐𝟑 ★ ♫ ✓ → 漢字 한글", ui::toast_level_t::info);
            next();
        }
        break;
    case 21:
        if (elapsed > 800) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            if (ImGui::GetCurrentContext()->OpenPopupStack.Size == 0) {
                fail("queue context menu did not open");
                break;
            }
            shot(false, "08-queue-menu.png");
            next("queue context menu captured");
        }
        break;
    case 22:
        if (elapsed > 300) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            ImGui::ClosePopupToLevel(0, false);
            m_main_state.m_tab = ui::sidebar_tab_t::history;
            next();
        }
        break;
    case 23:
        if (elapsed > 800) {
            if (m_app->history().empty()) {
                fail("watch history is empty");
                break;
            }
            shot(false, "09-history.png");
            next("history captured");
        }
        break;
    case 24:
        if (elapsed > 300) {
            m_main_state.m_tab = ui::sidebar_tab_t::members;
            m_main_state.m_companion_open = true;
            m_app->room().request_companion_code();
            next();
        }
        break;
    case 25:
        if (elapsed > 1000) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            if (ImGui::GetCurrentContext()->OpenPopupStack.Size == 0) {
                fail("companion dialog did not open");
                break;
            }
            if (m_app->room().companion_code().m_code.empty()) {
                fail("companion code was not received");
                break;
            }
            shot(false, "11-companion.png");
            next("companion dialog captured");
        }
        break;
    case 26:
        if (elapsed > 300) {
            ImGui::SetCurrentContext(m_main.m_imgui);
            ImGui::ClosePopupToLevel(0, false);
            m_main_state.m_tab = ui::sidebar_tab_t::queue;
            if (!ui::streams_section_available(*m_app)) {
                fail("room has no streams section");
                break;
            }
            // Раздел «Эфиры» — только навигация: ни эфира, ни команды комнате.
            t.m_revision = m_app->room().room().m_playback.m_revision;
            t.m_generation = st.m_load_generation;
            m_main_state.m_section = ui::room_section_t::streams;
            next();
        }
        break;
    case 27:
        if (elapsed > 1000) {
            if (m_app->room().room().m_playback.m_revision != t.m_revision || st.m_load_generation != t.m_generation ||
                m_app->playback().override_item()) {
                fail("switching to the streams section changed playback");
                break;
            }
            // Раздел возвращается на следующем шаге: снимок делается при отрисовке этого кадра.
            shot(false, "12-streams-section.png");
            next("streams section captured, room playback untouched");
        }
        break;
    case 28:
        // Широкий режим общего плеера: только раскладка окна. Ревизия воспроизведения комнаты,
        // поток и позиция не меняются; дальше — очередь под плеером, PiP, полный экран, «Эфиры».
        m_main_state.m_section = ui::room_section_t::watch;
        t.m_revision = m_app->room().room().m_playback.m_revision;
        t.m_generation = st.m_load_generation;
        t.m_position = st.position_now(time::steady_us());
        m_main_state.m_watch = {.m_wide = true, .m_queue_open = false};
        next("wide mode on");
        break;
    case 29:
        if (elapsed > 1500) {
            const double pos = st.position_now(time::steady_us());
            if (!wide_unchanged()) {
                break;
            }
            if (!active_window("##watch_wide") || active_window("##sidebar")) {
                fail("wide layout is not drawn");
                break;
            }
            if (pos < t.m_position + 1.0) {
                fail(std::format("position did not advance in wide mode ({:.2f} -> {:.2f})", t.m_position, pos));
                break;
            }
            shot(false, "13-wide-mode.png");
            next(std::format("wide mode captured, same stream, position {:.2f} -> {:.2f}", t.m_position, pos));
        }
        break;
    case 30:
        if (elapsed > 300) {
            m_main_state.m_watch.m_queue_open = true;
            next();
        }
        break;
    case 31:
        if (elapsed > 900) {
            const ImGuiWindow* list = active_window("##queue_list");
            if (!list || std::string_view(list->Name).find("##wide_queue") == std::string_view::npos) {
                fail("queue list is not shown below the player");
                break;
            }
            if (!wide_unchanged()) {
                break;
            }
            shot(false, "14-wide-queue.png");
            next("queue panel open below the player");
        }
        break;
    case 32:
        if (m_screenshot_main.empty() && !m_pip_open) {
            open_pip();
            t.m_step_at_ms = now_ms;
        }
        if (m_pip_open && elapsed > 2000) {
            if (!wide_unchanged()) {
                break;
            }
            close_pip();
            next("PiP from wide mode without reload");
        }
        break;
    case 33:
        if (elapsed > 1200) {
            if (!wide_unchanged()) {
                break;
            }
            if (!m_main_state.m_watch.m_wide) {
                fail("wide mode was lost after PiP");
                break;
            }
            // Анимация смены пространства macOS дольше укороченной задержки самотеста (500 мс), и окно
            // ещё какое-то время после неё помечено перекрытым: видео выключалось бы и догоняло звук
            // перемоткой. До шага сворачивания — обычная задержка, как у пользователя.
            t.m_saved_video_off_delay_ms = std::exchange(m_video_off_delay_ms, int64_t{10'000});
            SDL_SetWindowFullscreen(m_main.m_window, true);
            next("back from PiP in wide mode, entering fullscreen");
        }
        break;
    case 34:
        // Снимок — когда кадр уже отрисован в текстуру размера полноэкранной области (до этого
        // показывается растянутый кадр прежнего размера).
        if (m_main_state.m_fullscreen && elapsed > 1500 && st.m_video_enabled && st.m_started && !st.m_seeking &&
            m_video.width() == static_cast<int>(m_video_request.x) && m_video.height() == static_cast<int>(m_video_request.y)) {
            if (!wide_unchanged()) {
                break;
            }
            shot(false, "15-wide-fullscreen.png");
            next("fullscreen from wide mode without reload");
        } else if (elapsed > 15'000) {
            // Без оконного менеджера окно может не перейти в полноэкранный режим — проверять нечего.
            log::info("selftest", "window did not enter fullscreen, fullscreen check skipped");
            SDL_SetWindowFullscreen(m_main.m_window, false);
            next();
        }
        break;
    case 35:
        if (m_main_state.m_fullscreen && m_screenshot_main.empty()) {
            SDL_SetWindowFullscreen(m_main.m_window, false);
            t.m_step_at_ms = now_ms;
        } else if (!m_main_state.m_fullscreen && elapsed > 1500) {
            if (!wide_unchanged()) {
                break;
            }
            if (!m_main_state.m_watch.m_wide || !active_window("##watch_wide")) {
                fail("wide mode was lost after fullscreen");
                break;
            }
            if (!st.m_video_enabled) {
                fail("video was switched off by the fullscreen transition");
                break;
            }
            shot(false, "16-wide-after-fullscreen.png");
            next("left fullscreen, still in wide mode");
        } else if (elapsed > 10'000) {
            fail("window did not leave fullscreen");
        }
        break;
    case 36:
        if (m_screenshot_main.empty() && m_main_state.m_section != ui::room_section_t::streams) {
            m_main_state.m_section = ui::room_section_t::streams;
            t.m_step_at_ms = now_ms;
        } else if (m_main_state.m_section == ui::room_section_t::streams && elapsed > 1000) {
            // «Эфиры» не зависят от широкого режима: своя раскладка со списком эфиров.
            if (!active_window("##streams_panel") || active_window("##watch_wide")) {
                fail("streams section is affected by wide mode");
                break;
            }
            if (!wide_unchanged()) {
                break;
            }
            shot(false, "17-wide-streams.png");
            next("streams section keeps its layout in wide mode");
        }
        break;
    case 37:
        // Раздел возвращается после снимка: снимок делается при отрисовке следующего кадра.
        if (m_screenshot_main.empty() && m_main_state.m_section == ui::room_section_t::streams) {
            m_main_state.m_section = ui::room_section_t::watch;
            t.m_step_at_ms = now_ms;
        } else if (m_main_state.m_section == ui::room_section_t::watch && elapsed > 800) {
            if (!m_main_state.m_watch.m_wide || !active_window("##watch_wide")) {
                fail("wide mode was lost after visiting the streams section");
                break;
            }
            m_main_state.m_watch.m_wide = false;
            next("wide mode off");
        }
        break;
    case 38:
        // Снимок — после кадра, отрисованного в текстуру нового размера области видео.
        if (elapsed > 1200 && st.m_video_enabled && st.m_started && !st.m_seeking &&
            m_video.width() == static_cast<int>(m_video_request.x) && m_video.height() == static_cast<int>(m_video_request.y)) {
            const double pos = st.position_now(time::steady_us());
            if (!wide_unchanged()) {
                break;
            }
            if (!active_window("##sidebar") || active_window("##watch_wide")) {
                fail("normal layout did not come back");
                break;
            }
            if (pos < t.m_position + 5.0) {
                fail(std::format("position did not advance through mode changes ({:.2f} -> {:.2f})", t.m_position, pos));
                break;
            }
            shot(false, "18-normal-after-wide.png");
            next(std::format("normal layout back, same stream, position {:.2f} -> {:.2f}", t.m_position, pos));
        } else if (elapsed > 10'000) {
            fail(std::format("no fresh frame after leaving wide mode (enabled={}, started={}, seeking={})",
                             st.m_video_enabled, st.m_started, st.m_seeking));
        }
        break;
    case 39:
        // Свёрнутое окно: видео выключается, звук (позиция) идёт, поток не перезагружается.
        if (t.m_saved_video_off_delay_ms > 0) {
            m_video_off_delay_ms = t.m_saved_video_off_delay_ms;
        }
        SDL_MinimizeWindow(m_main.m_window);
        t.m_generation = st.m_load_generation;
        t.m_hwdec = st.m_hwdec;
        t.m_position = st.position_now(time::steady_us());
        next("main window minimized");
        break;
    case 40:
        if (!st.m_video_enabled) {
            const double pos = st.position_now(time::steady_us());
            if (elapsed < 2500) {
                break; // пусть позиция пройдёт заметно без видео
            }
            if (pos < t.m_position + 1.5) {
                fail(std::format("position did not advance without video ({:.2f} -> {:.2f}; paused={} buffering={} "
                                 "seeking={} started={} eof={}; room playing={})",
                                 t.m_position, pos, st.m_paused, st.m_buffering, st.m_seeking, st.m_started, st.m_eof,
                                 m_app->playback().room_playing()));
                break;
            }
            SDL_RestoreWindow(m_main.m_window);
            t.m_position = pos;
            next(std::format("video off while minimized, position {:.2f}", pos));
        } else if (elapsed > 5000) {
            if (m_main.visible()) {
                // Без оконного менеджера (Xvfb в CI) окно не сворачивается — проверять нечего.
                log::info("selftest", "window was not minimized by the system, video-off check skipped");
                t.m_step = 100;
            } else {
                fail("video stayed enabled in a minimized window");
            }
        }
        break;
    case 41:
        if (st.m_video_enabled && m_main.visible() && st.m_width > 0 && st.m_started && !st.m_seeking &&
            elapsed > 1500) {
            const double pos = st.position_now(time::steady_us());
            if (st.m_load_generation != t.m_generation) {
                fail("stream was reloaded when the video came back");
            } else if (pos < t.m_position) {
                fail(std::format("position went back after restore ({:.2f} -> {:.2f})", t.m_position, pos));
            } else {
                shot(false, "11-restored.png");
                next(std::format("video back after restore, {}x{}, position {:.2f}", st.m_width, st.m_height, pos));
            }
        } else if (elapsed > 10'000) {
            fail(std::format("video did not come back (enabled={}, visible={}, {}x{})", st.m_video_enabled,
                             m_main.visible(), st.m_width, st.m_height));
        }
        break;
    case 42:
        // mpv сообщает декодер вернувшегося видео не сразу. Важно, что аппаратное декодирование не
        // сменилось программным: без GPU-интеропа (виртуальные машины CI) mpv может вернуться с
        // вариантом «-copy» того же декодера.
        if (hwdec_family(st.m_hwdec) == hwdec_family(t.m_hwdec) && elapsed > 800) {
            log::info("selftest", "decoder after restore: {}", st.m_hwdec.empty() ? "-" : st.m_hwdec);
            t.m_step = 100;
        } else if (elapsed > 10'000) {
            fail(std::format("decoder changed after restore: {} -> {}", t.m_hwdec, st.m_hwdec));
        }
        break;
    default:
        log::info("selftest", "{}", t.m_failed ? "RESULT: FAILED" : "RESULT: OK");
        m_exit_code = t.m_failed ? 1 : 0;
        m_running = false;
        break;
    }
}

// Самотест трансляции: два процесса с общим сервером (--selftest-server обязателен).
// stream: комната «Самотест трансляции», испытательный источник, ждёт зрителя и его ухода.
// watch: находит комнату, смотрит у себя, проверяет задержку и частоту, «только звук»,
// затем ставит трансляцию в очередь для всех и выходит.
void application_t::selftest_live_step(int64_t now_ms) {
    auto& t = *m_selftest;
    const auto elapsed = now_ms - t.m_step_at_ms;
    const auto next = [&](std::string note = {}) {
        if (!note.empty()) {
            log::info("selftest", "live {} step {}: {}", t.m_live_role, t.m_step, note);
        }
        ++t.m_step;
        t.m_step_at_ms = now_ms;
        m_main.m_dirty = true;
    };
    const auto fail = [&](const std::string& why) {
        log::error("selftest", "live {} FAILED at step {}: {}", t.m_live_role, t.m_step, why);
        t.m_failed = true;
        t.m_step = 100;
    };
    const auto shot = [&](const char* name) {
        std::error_code ec;
        std::filesystem::create_directories(t.m_dir, ec);
        m_screenshot_main = path_to_utf8(t.m_dir / name);
    };
    const auto close_popups = [&] {
        ImGui::SetCurrentContext(m_main.m_imgui);
        if (ImGui::GetCurrentContext()->OpenPopupStack.Size > 0) {
            ImGui::ClosePopupToLevel(0, false);
        }
    };
    constexpr std::string_view k_room = "Самотест трансляции";
#if !PH_HAVE_LIVE
    (void)k_room;
    (void)elapsed;
    (void)next;
    (void)shot;
    (void)close_popups;
    if (t.m_step < 100) {
        fail("this build has no live streaming");
    }
#else
    auto* live = m_app->live();
    auto& room = m_app->room();
    const auto& st = m_app->player().status();
    if (t.m_server.empty() || !live) {
        fail("--selftest-server is required");
    }
    if (t.m_live_role == "stream") {
        switch (t.m_step) {
        case 0:
            m_app->connect_server(t.m_server);
            {
                client::create_room_options_t options;
                options.m_name = std::string(k_room);
                options.m_visibility = protocol::visibility_t::public_room;
                m_app->create_room(options);
            }
            next();
            break;
        case 1:
            if (room.in_room() && room.server_supports("live")) {
                m_main_state.m_section = ui::room_section_t::streams;
                m_main_state.m_live_source = "test";
                m_main_state.m_live_open = true;
                next("room created");
            } else if (elapsed > 10'000) {
                fail("could not create a room with live support");
            }
            break;
        case 2:
            if (live->caps().m_encoders_ready && !live->caps().m_probing && elapsed > 1500) {
                shot("20-live-dialog.png");
                next(std::format("dialog captured, {} encoders", live->caps().m_media.m_encoders.size()));
            } else if (elapsed > 30'000) {
                fail("encoder probe did not finish");
            }
            break;
        case 3:
            if (elapsed > 500) {
                close_popups();
                // Параметры — из настроек (кодек, кодировщик, звук, частота), источник — испытательный.
                auto options = ui::live_options_from_settings(*m_app, m_main_state, nullptr);
                // PSHONHUB_LIVE_TEST_SOURCE=test:idle — проверка задержки на неподвижном экране.
                const char* source = std::getenv("PSHONHUB_LIVE_TEST_SOURCE");
                options.m_source_id = source != nullptr && std::string_view(source).starts_with("test") ? source : "test:idle";
                if (std::getenv("PSHONHUB_LIVE_TEST_SOFTWARE")) {
                    options.m_fps = 24;
                    options.m_hardware = false;
                    options.m_codec = live::codec_preference_t::h264;
                }
                options.m_name = "Испытательная трансляция";
                live->start(options);
                next("start requested");
            }
            break;
        case 4:
            if (live->state() == client::live_state_t::live && room.stream(live->stream_id())) {
                t.m_stream_id = live->stream_id();
                next("streaming as " + t.m_stream_id);
            } else if (live->state() == client::live_state_t::idle && elapsed > 1000) {
                fail("streaming did not start");
            } else if (elapsed > 20'000) {
                fail("streaming start timed out");
            }
            break;
        case 5:
            if (elapsed > 1500) {
                shot("21-live-streaming.png");
                next("streaming captured, waiting for a viewer");
            }
            break;
        case 6:
            if (const auto* s = room.stream(t.m_stream_id); s && !s->m_viewers.empty()) {
                // Заглушку своего эфира в общем плеере снимаем в разделе «Смотреть вместе».
                m_main_state.m_section = ui::room_section_t::watch;
                next("viewer joined");
            } else if (elapsed > 120'000) {
                fail("no viewer within 120 s");
            }
            break;
        case 7: {
            // Зритель показал трансляцию всем: у автора — заглушка вместо своего же потока.
            const auto* item = room.current_item();
            if (item && item->m_source == "live" && m_app->playback().phase() == client::local_phase_t::ready &&
                elapsed > 1000) {
                shot("23-streamer-placeholder.png");
                const auto& stats = live->sender_stats();
                for (const auto& g : stats.m_groups) {
                    log::info("selftest", "sender group {} via {}, {}x{} {:.0f} fps, encode {:.1f} ms, {} kbit/s",
                              live::to_string(g.m_codec), g.m_encoder_name, g.m_width, g.m_height, g.m_encoded_fps,
                              g.m_encode_ms, g.m_actual_bps / 1000);
                }
                next("own stream is the room item");
            } else if (elapsed > 120'000) {
                fail("stream was not put into the room queue");
            }
            break;
        }
        case 8: {
            std::error_code ec;
            const bool rejoined = std::filesystem::is_regular_file(t.m_dir / "33-reconnected.png", ec);
            if (const auto* s = room.stream(t.m_stream_id); rejoined && s && s->m_viewers.empty() && elapsed > 1000) {
                live->stop();
                next("viewer left, stopping");
            } else if (elapsed > 120'000) {
                fail("viewer did not finish reconnect and leave");
            }
            break;
        }
        case 9:
            if (live->state() == client::live_state_t::idle && room.streams().empty() && elapsed > 500) {
                t.m_step = 100;
            } else if (elapsed > 10'000) {
                fail("stream did not stop");
            }
            break;
        default:
            log::info("selftest", "{}", t.m_failed ? "RESULT: FAILED" : "RESULT: OK");
            m_exit_code = t.m_failed ? 1 : 0;
            m_running = false;
            break;
        }
        return;
    }
    // watch
    const auto diag = [&]() -> std::optional<client::live_watch_diag_t> {
        for (auto& d : live->watch_diagnostics()) {
            if (d.m_stream == t.m_stream_id) {
                return d;
            }
        }
        return std::nullopt;
    };
    switch (t.m_step) {
    case 0:
        m_app->connect_server(t.m_server);
        m_app->settings().m_show_diagnostics = true;
        next();
        break;
    case 1:
        if (room.state() == client::connection_state_t::connected) {
            for (const auto& r : m_app->public_rooms()) {
                if (r.m_name == k_room) {
                    m_app->join(r.m_id, {});
                    next("joining " + r.m_id);
                    return;
                }
            }
            if (now_ms - t.m_list_ms > 1000) {
                t.m_list_ms = now_ms;
                room.list_rooms();
            }
        }
        if (elapsed > 120'000) {
            fail("room not found");
        }
        break;
    case 2:
        if (room.in_room() && !room.streams().empty()) {
            t.m_stream_id = room.streams().front().m_id;
            t.m_live_room_id = room.room().m_room_id;
            // Переход в раздел «Эфиры» сам ничего не открывает и комнате ничего не отправляет.
            t.m_revision = room.room().m_playback.m_revision;
            t.m_generation = st.m_load_generation;
            m_main_state.m_section = ui::room_section_t::streams;
            next("stream listed: " + t.m_stream_id);
        } else if (elapsed > 60'000) {
            fail("no stream in the room");
        }
        break;
    case 3:
        if (elapsed > 1200) {
            if (m_app->playback().override_item() || diag() || room.room().m_playback.m_revision != t.m_revision ||
                st.m_load_generation != t.m_generation) {
                fail(std::format("opening the streams section started a stream or changed room playback "
                                 "(revision {} -> {}, load {} -> {})", t.m_revision, room.room().m_playback.m_revision,
                                 t.m_generation, st.m_load_generation));
                break;
            }
            // Действие — на следующем шаге: снимок делается при отрисовке этого кадра.
            shot("30-streams-section.png");
            next("streams section is navigation only");
        }
        break;
    case 4:
        // То же действие, что у кнопки «Смотреть у себя»: по id эфира.
        if (!m_app->run_stream_action(client::stream_action_t::watch_here, t.m_stream_id)) {
            fail("watch here is not available for the stream");
            break;
        }
        // Плашка диагностики в углу кадра может закрыть окно испытательного изображения, по
        // которому проверяются снимки 31 и 33: на время этих снимков она скрыта.
        m_app->settings().m_show_diagnostics = false;
        next("watching here by stream id");
        break;
    case 5:
        if (st.m_has_media && st.m_started && st.m_width > 0 && m_app->playback().phase() == client::local_phase_t::ready) {
            next(std::format("first frame after {} ms, {}x{}, hwdec={}", elapsed, st.m_width, st.m_height,
                             st.m_hwdec.empty() ? "-" : st.m_hwdec));
        } else if (elapsed > 30'000) {
            fail("stream did not start playing: " + live_state_text());
        }
        break;
    case 6: {
        // Задержка (оценка по часам сервера) и частота кадров после разгона.
        if (elapsed < 3000) {
            break;
        }
        const auto d = diag();
        if (d && d->m_latency_ms > 0) {
            t.m_latencies.push_back(d->m_latency_ms);
        }
        if (elapsed > 3000 && elapsed < 3100 && d) {
            t.m_frames = d->m_stats.m_video.m_frames;
        }
        if (elapsed > 8000) {
            if (!d || t.m_latencies.size() < 10) {
                fail("no latency measurements");
                break;
            }
            auto sorted = t.m_latencies;
            std::ranges::sort(sorted);
            const double p50 = sorted[sorted.size() / 2];
            const double p95 = sorted[sorted.size() * 95 / 100];
            const double fps = static_cast<double>(d->m_stats.m_video.m_frames - t.m_frames) / 5.0;
            shot("31-watching.png");
            // Ожидаемая частота — объявленная автором (настройки потока могут быть ниже 60).
            const auto* info = m_app->room().stream(t.m_stream_id);
            double expected = info && info->m_fps > 0 ? info->m_fps : 60;
            // Источник с паузами: одинаковые кадры не отправляются, гарантирован лишь повтор раз в 100 мс.
            const char* source = std::getenv("PSHONHUB_LIVE_TEST_SOURCE");
            if (source == nullptr || std::string_view(source) == "test:idle") {
                expected = 10;
            }
            if (fps < expected * 0.8) {
                fail(std::format("only {:.1f} frames per second received", fps));
            } else if (p50 > 400) {
                fail(std::format("latency too high: p50 {:.0f} ms", p50));
            } else if (std::getenv("PSHONHUB_SELFTEST_EXPECT_RELAY") && d->m_stats.m_peer.m_route != live::route_t::relay) {
                fail("expected a relayed ICE route");
            } else {
                const auto& peer = d->m_stats.m_peer;
                log::info("selftest", "ICE route {} ({}/{})", live::to_string(peer.m_route),
                          peer.m_local_type, peer.m_remote_type);
                next(std::format("{} via {}, {:.1f} fps received, player latency p50 {:.0f} ms p95 {:.0f} ms (estimate), "
                                 "mpv decoder {}",
                                 d->m_stats.m_remote.m_codec, d->m_stats.m_remote.m_encoder, fps, p50, p95,
                                 st.m_hwdec.empty() ? "-" : st.m_hwdec));
            }
        }
        break;
    }
    case 7:
        m_app->settings().m_show_diagnostics = true;
        m_app->playback().set_audio_only(true, time::steady_us());
        if (const auto d = diag()) {
            t.m_frames = d->m_stats.m_video.m_frames;
        }
        next("audio only on");
        break;
    case 8:
        if (elapsed > 12'000) {
            const auto d = diag();
            if (!d) {
                fail("watch disappeared");
                break;
            }
            // За первую секунду могли дойти кадры, отправленные до переключения.
            const uint64_t frames = d->m_stats.m_video.m_frames;
            if (frames > t.m_frames + 90) {
                fail(std::format("video kept arriving in audio-only mode ({} frames)", frames - t.m_frames));
                break;
            }
            if (st.m_video_enabled) {
                fail("video decoding stayed enabled");
                break;
            }
            m_app->playback().set_audio_only(false, time::steady_us());
            const uint64_t after = frames - t.m_frames;
            t.m_frames = frames;
            next(std::format("audio only: {} video frames after switching, decoder off", after));
        }
        break;
    case 9:
        if (const auto d = diag(); d && d->m_stats.m_video.m_frames > t.m_frames + 60 && st.m_video_enabled &&
                                   st.m_width > 0 && elapsed > 1500) {
            next("video is back");
        } else if (elapsed > 10'000) {
            fail("video did not come back after audio-only");
        }
        break;
    case 10:
        if (!m_app->run_stream_action(client::stream_action_t::return_to_room, t.m_stream_id)) {
            fail("return to room is not available while watching here");
            break;
        }
        next("returning to the room");
        break;
    case 11: {
        // Очередь комнаты пуста: возврат — это снятие подмены, плеер без эфира, «Смотреть у себя» снова доступно.
        if (!m_app->playback().override_item() && !st.m_has_media && !diag() &&
            m_app->stream_action_state(client::stream_action_t::watch_here, t.m_stream_id).m_enabled && elapsed > 800) {
            shot("34-returned-to-room.png");
            next("back to room playback");
        } else if (elapsed > 10'000) {
            fail("did not return to room playback");
        }
        break;
    }
    case 12:
        if (!m_app->run_stream_action(client::stream_action_t::show_to_all, t.m_stream_id)) {
            fail("show to everyone is not available");
            break;
        }
        next("stream put into the room queue");
        break;
    case 13: {
        const auto* item = room.current_item();
        if (item && item->m_source == "live" && !m_app->playback().override_item() && st.m_started && st.m_width > 0 &&
            m_app->playback().phase() == client::local_phase_t::ready && elapsed > 2000) {
            t.m_revision = room.room().m_playback.m_revision;
            t.m_generation = st.m_load_generation;
            m_main_state.m_section = ui::room_section_t::watch;
            next("room plays the stream");
        } else if (elapsed > 30'000) {
            fail("room item did not play: " + live_state_text());
        }
        break;
    }
    case 14:
        if (elapsed > 800) {
            // Только ревизия комнаты: поколение загрузки у эфира меняет и регулятор задержки (переоткрытие ленты).
            if (room.room().m_playback.m_revision != t.m_revision) {
                fail(std::format("switching back to the shared section changed room playback (revision {} -> {})",
                                 t.m_revision, room.room().m_playback.m_revision));
                break;
            }
            shot("32-room-live-item.png");
            next("shared section shows the room item");
        }
        break;
    case 15:
        m_app->disconnect();
        next("disconnected viewer from server");
        break;
    case 16:
        if (room.state() == client::connection_state_t::offline && !room.in_room() && !st.m_has_media) {
            m_app->connect_server(t.m_server);
            m_app->join(t.m_live_room_id, {});
            next("reconnecting viewer");
        } else if (elapsed > 10'000) {
            fail("viewer did not disconnect");
        }
        break;
    case 17:
        if (room.in_room() && room.stream(t.m_stream_id)) {
            m_main_state.m_section = ui::room_section_t::streams;
            if (!m_app->run_stream_action(client::stream_action_t::watch_here, t.m_stream_id)) {
                fail("watch here is not available after reconnect");
                break;
            }
            m_app->settings().m_show_diagnostics = false; // снимок 33 проверяется по изображению

            next("watching after reconnect");
        } else if (elapsed > 20'000) {
            fail("viewer did not rejoin the room");
        }
        break;
    case 18:
        if (const auto d = diag(); d && d->m_stats.m_video.m_frames > 20 && st.m_has_media && st.m_started &&
                                   st.m_width > 0 && m_app->playback().phase() == client::local_phase_t::ready) {
            const auto& peer = d->m_stats.m_peer;
            if (std::getenv("PSHONHUB_SELFTEST_EXPECT_RELAY") && peer.m_route != live::route_t::relay) {
                fail("expected a relayed ICE route after reconnect");
                break;
            }
            log::info("selftest", "ICE route after reconnect {} ({}/{})", live::to_string(peer.m_route),
                      peer.m_local_type, peer.m_remote_type);
            shot("33-reconnected.png");
            next("video received after reconnect");
        } else if (elapsed > 30'000) {
            fail("stream did not play after reconnect: " + live_state_text());
        }
        break;
    case 19:
        if (elapsed > 1000) {
            room.leave_room();
            next("left the room");
        }
        break;
    case 20:
        if (room.streams().empty() && elapsed > 1500) {
            t.m_step = 100;
        }
        break;
    default:
        log::info("selftest", "{}", t.m_failed ? "RESULT: FAILED" : "RESULT: OK");
        m_exit_code = t.m_failed ? 1 : 0;
        m_running = false;
        break;
    }
#endif
}

void application_t::shutdown() {
    SDL_RemoveEventWatch(event_watch, this);
    g_pip_state = nullptr;
    if (m_app) {
        if (m_selftest) {
            if (m_selftest->m_saved_theme) {
                m_app->settings().m_theme = *m_selftest->m_saved_theme;
            }
            if (m_selftest->m_saved_ui_scale) {
                m_app->settings().m_ui_scale = *m_selftest->m_saved_ui_scale;
            }
        }
        save_geometry();
        m_app->save_settings();
        m_app->install_update_on_exit();
    }
    if (m_hotkeys) {
        m_hotkeys->disable();
    }
    if (m_gl) {
        SDL_GL_MakeCurrent(m_main.m_window, m_gl);
        m_video.release();
    }
    if (m_app) {
        m_app->thumbnails().clear();
        m_app->backdrop().release();
        m_app->player().shutdown();
    }
    destroy_imgui(m_pip);
    destroy_imgui(m_main);
    m_app.reset();
    if (m_pip.m_window) {
        SDL_DestroyWindow(m_pip.m_window);
    }
    if (m_gl) {
        SDL_GL_DestroyContext(m_gl);
    }
    if (m_main.m_window) {
        SDL_DestroyWindow(m_main.m_window);
    }
    SDL_Quit();
}

} // namespace

int main(int argc, char** argv) {
    application_t app;
    return app.run(argc, argv);
}
