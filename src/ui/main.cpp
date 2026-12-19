// Точка входа десктопного клиента: окна SDL3, общий GL-контекст, контексты ImGui,
// событийный цикл без активного ожидания.

#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/strings.hpp"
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
#include <pshon/app/imgui.hpp>
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl3.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

using namespace ph;

namespace {

constexpr std::string_view k_log = "main";
constexpr int64_t k_input_redraw_ms = 350;  // ImGui нужно несколько кадров после ввода (hover, анимации)
constexpr int k_default_w = 1280;
constexpr int k_default_h = 780;
constexpr int k_pip_default_w = 480;
constexpr double k_pip_max_screen_share = 0.9; // доля рабочей области, больше которой PiP не растёт сам
// Самотест эфиров: снимки, на которых проверяется испытательное изображение в кадрах эфиров.
constexpr std::string_view k_fixture_shots[] = {"31-watching.png", "33-reconnected.png", "40-a-watches-b.png",
                                                           "41-b-watches-a.png", "42-two-broadcasts.png", "43-focus.png",
                                                           "44-b-reconnected.png", "45-a-ended.png",
                                                           "47-shared-tile.png", "48-shared-removed.png",
                                                           "49-shared-main.png", "53-detached-a.png",
                                                           "54-detached-b.png", "56-a-returned.png",
                                                           "57-thumb-switched.png", "58-a-detached.png",
                                                           "59-streams-list.png"};
// Сколько снимок с проверкой ждёт кадров эфиров (переоткрытие потока сторожем задержки — секунды).
constexpr int64_t k_fixture_shot_wait_ms = 10'000;

bool is_fixture_shot(std::string_view name) {
    return std::ranges::find(k_fixture_shots, name) != std::end(k_fixture_shots);
}

// SDL_SetWindowAspectRatio подгоняет окно под новые пропорции, только уменьшая ширину или высоту:
// видео с разными пропорциями подряд (16:9, 4:3, вертикальное) сжимали PiP с каждой сменой до
// минимального размера. Здесь площадь окна сохраняется, а окно остаётся прижатым к ближайшему углу
// рабочей области — PiP обычно стоит в углу экрана.
void fit_window_to_aspect(SDL_Window* window, float aspect) {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    SDL_GetWindowPosition(window, &x, &y);
    SDL_GetWindowSize(window, &w, &h);
    double new_w = std::sqrt(static_cast<double>(w) * h * aspect);
    double new_h = new_w / aspect;
    SDL_Rect usable{};
    const bool has_usable =
        SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &usable) && usable.w > 0 && usable.h > 0;
    if (has_usable) {
        const double fit = std::min({1.0, usable.w * k_pip_max_screen_share / new_w,
                                     usable.h * k_pip_max_screen_share / new_h});
        new_w *= fit;
        new_h *= fit;
    }
    int min_w = 0;
    int min_h = 0;
    SDL_GetWindowMinimumSize(window, &min_w, &min_h);
    const double grow = std::max({1.0, min_w / new_w, min_h / new_h});
    const int nw = static_cast<int>(std::lround(new_w * grow));
    const int nh = static_cast<int>(std::lround(new_h * grow));
    platform::set_pip_aspect_ratio(window, aspect);
    SDL_SetWindowSize(window, nw, nh);
    if (!has_usable || !platform::window_caps().m_positioning) {
        return;
    }
    const bool right = x + w / 2 > usable.x + usable.w / 2;
    const bool bottom = y + h / 2 > usable.y + usable.h / 2;
    const int nx = std::clamp(right ? x + w - nw : x, usable.x, std::max(usable.x, usable.x + usable.w - nw));
    const int ny = std::clamp(bottom ? y + h - nh : y, usable.y, std::max(usable.y, usable.y + usable.h - nh));
    if (nx != x || ny != y) {
        SDL_SetWindowPosition(window, nx, ny);
    }
}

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
    pshon::app::session_t m_session;
    int64_t m_redraw_until_ms = 0;
    // Кадр к этому моменту без событий ввода (window_requests_t::m_redraw_at_ms последнего кадра; 0 — нет).
    int64_t m_redraw_at_ms = 0;
    bool m_dirty = true;
    // Перекрытие другими окнами не считается скрытием (самотест: его окна делят рабочий стол с чужими
    // окнами, которые тест не контролирует). Свёрнутое и скрытое окно по-прежнему скрыто.
    bool m_ignore_occlusion = false;
    bool m_occluded = false; // последнее событие окна — OCCLUDED (для журнала самотеста)

    SDL_WindowID id() const { return m_window ? SDL_GetWindowID(m_window) : 0; }
    bool due(int64_t now_ms) const { return m_dirty || m_redraw_until_ms > now_ms || (m_redraw_at_ms != 0 && m_redraw_at_ms <= now_ms); }
    bool visible() const {
        if (!m_window) {
            return false;
        }
        const SDL_WindowFlags hidden = SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | (m_ignore_occlusion ? 0 : SDL_WINDOW_OCCLUDED);
        return (SDL_GetWindowFlags(m_window) & hidden) == 0;
    }
    void touch(int64_t now_ms) {
        m_dirty = true;
        m_redraw_until_ms = now_ms + k_input_redraw_ms;
    }
};

// Отдельное окно ОС с эфиром, открытым у себя (просмотр — по id в ключе карты окон). Окно не владеет
// ни просмотром, ни текстурой кадра: текстура остаётся за просмотром (m_tile_targets) и переходит
// обратно в плитку комнаты при возврате.
struct detached_window_t {
    window_t m_win;
    ui::detached_ui_state_t m_state;
    std::optional<ui::window_requests_t::tile_t> m_request; // место и размер кадра по последнему кадру окна
    std::string m_screenshot;
};

float ui_scale_for(SDL_Window* window, const config::settings_t& settings) {
    if (settings.m_ui_scale > 0) {
        return settings.m_ui_scale;
    }
    const float scale = SDL_GetDisplayContentScale(SDL_GetDisplayForWindow(window));
    return scale > 0 ? scale : 1.0f;
}

bool create_imgui(window_t& target, SDL_GLContext gl, const std::filesystem::path& resources,
                  const config::settings_t& settings) {
    if (!target.m_session.start(
            [&](ImGuiIO& io) {
                io.IniFilename = nullptr;
                ui::load_fonts(io.Fonts, resources);
                return true;
            },
            [&] { return ImGui_ImplSDL3_InitForOpenGL(target.m_window, gl); },
            {ImGui_ImplSDL3_Shutdown, ImGui_ImplSDL3_NewFrame},
            [] { return ImGui_ImplOpenGL3_Init(k_glsl); },
            {ImGui_ImplOpenGL3_Shutdown, ImGui_ImplOpenGL3_NewFrame})) {
        log::error(k_log, "ImGui initialization failed");
        return false;
    }
    ui::apply_theme(settings.m_theme, ui_scale_for(target.m_window, settings));
    return true;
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
    bool begin_window_frame(window_t& w);
    void end_window_frame(window_t& w, ImVec4 bg, std::string& shot,
                          const std::map<uint64_t, ui::window_requests_t::tile_t>& tiles);
    void handle_requests(const ui::window_requests_t& requests);
    // Отдельные окна эфиров: привести к broadcast_layout().m_detached (открыть новые, закрыть лишние).
    void sync_detached_windows();
    bool open_detached(uint64_t watch);
    void close_detached_window(uint64_t watch, std::string_view reason);
    void render_detached(uint64_t watch, detached_window_t& dw);
    void set_detached_on_top(detached_window_t& dw, bool on_top);
    window_t* find_window(SDL_WindowID id);
    player::gl_video_output_t* tile_output(uint64_t watch) const;
    void open_pip();
    void close_pip();
    void release_pip_mouse_buttons(SDL_MouseButtonFlags os_buttons_mask);
    void apply_pip_window();
    void apply_hotkeys();
    void restore_main_geometry();
    void save_geometry();
    int compute_timeout_ms();
    void selftest_step(int64_t now_ms);
    void selftest_live_step(int64_t now_ms);
    void selftest_multi_step(int64_t now_ms);
    // Главный кадр «Эфиров» с плиткой общего видео: одна плитка на всю сцену, список «В эфире» поверх
    // сцены, управление поверх кадра (указатель, покой, Tab). "" — идёт, "ok" — готово, иначе — причина сбоя.
    std::string selftest_stage_overlay(int64_t now_ms);
    // Самотест свободной раскладки: жест мышью в главном окне (нажать в from, провести к to, отпустить),
    // по одному кадру на вызов; true — жест завершён. Плитки сцены «Эфиров» в координатах окна.
    bool selftest_gesture(ImVec2 from, ImVec2 to);
    std::vector<client::broadcast_tile_t> selftest_stage_tiles(ImVec2& origin, ImVec2& size);
    // Свободная раскладка в самотесте: двигает и меняет размер плиток настоящими жестами и проверяет
    // места; общий для обычного самотеста и самотеста на три клиента. "" — шаг идёт, "ok" — готово,
    // иначе — причина сбоя.
    std::string selftest_free_layout(int64_t now_ms, const std::function<std::string()>& media_ok);
    std::string live_state_text() const {
        return m_app->playback().phase() == client::local_phase_t::error ? m_app->playback().error()
                                                                          : ui::live_placeholder_text(*m_app);
    }
    void update_video_decoding(bool video_visible, int64_t now_ms);
    void update_tiles(int64_t now_ms);
    void update_own_preview();
    void release_tiles();
    void save_screenshot(const std::string& path, int width, int height,
                         const std::map<uint64_t, ui::window_requests_t::tile_t>& tiles);
    bool fixture_shot_ready(const std::string& path, const std::map<uint64_t, ui::window_requests_t::tile_t>& tiles,
                            int64_t now_ms);

    // Самотест: сценарий без участия пользователя со снимками окон (для проверки и CI).
    struct selftest_t {
        std::filesystem::path m_dir;
        std::string m_url;
        std::string m_server;
        int m_step = 0;
        int64_t m_step_at_ms = 0;
        uint64_t m_generation = 0;
        int64_t m_revision = 0; // ревизия воспроизведения комнаты до переключения раздела
        int64_t m_fixture_wait_since_ms = 0; // снимок с проверкой ждёт кадров эфиров с этого момента (0 — не ждёт)
        int64_t m_fixture_wait_step_ms = 0;  // время шага в начале этого ожидания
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
        // Три клиента (два эфира и зритель): эфиры А и Б, их просмотры у зрителя и замеры.
        std::string m_stream_a;
        std::string m_stream_b;
        uint64_t m_watch_a = 0;
        uint64_t m_watch_b = 0;
        uint64_t m_frames_a = 0;
        uint64_t m_frames_b = 0;
        uint64_t m_load_a = 0;
        uint64_t m_load_b = 0;
        const void* m_player_a = nullptr;
        const void* m_player_b = nullptr;
        bool m_shared_shot = false;
        // Свободная раскладка: шаг проверки, номер кадра жеста и места до смены режима.
        int m_free_step = 0;
        int64_t m_free_at_ms = 0;
        int m_gesture_phase = 0;
        bool m_free_done = false;
        std::map<client::tile_id_t, client::free_rect_t> m_free_before;
        size_t m_deferred_queue_before = 0;
        bool m_deferred_seeded = false;
        bool m_deferred_progress_cleaned = false;
        std::map<client::tile_id_t, ImVec4> m_free_shown; // показанные места (x, y, w, h) до смены режима
        ImVec2 m_free_expect_pos{0, 0};
        ImVec2 m_free_expect_size{0, 0};
        ImVec2 m_gesture_from{0, 0};
        ImVec2 m_gesture_to{0, 0};
        int m_free_return = 0; // шаг, к которому вернуться после щелчка, поднявшего плитку
        int m_window_w = 0;
        int m_window_h = 0;
        // Раскладка «Эфиров» из настроек пользователя: самотест начинает с сетки и не оставляет свою.
        std::string m_saved_broadcast_layout;
        std::vector<config::tile_place_t> m_saved_broadcast_places;
        bool m_saved_rejoin_last_room = false;
        // Общее видео в самотесте на три клиента (PSHONHUB_SELFTEST_SHARED_URL).
        std::string m_shared_url;
        uint64_t m_room_load = 0;      // поколение загрузки плеера комнаты: плитка не должна его менять
        int64_t m_room_revision = 0;   // ревизия шкалы до действий только у себя
        double m_room_target = 0;     // позиция после перемотки комнаты
        // Отдельные окна эфиров: запросы просмотра до переноса (новых быть не должно), место и индекс
        // плитки до отсоединения, экран, куда передвинули окно.
        uint64_t m_watch_requests = 0;
        uint64_t m_restarts_a = 0;
        uint64_t m_restarts_b = 0;
        // Базовая точка проверки загрузок: загрузки и перезапуски обоих просмотров не менялись с m_settle_since_ms.
        uint64_t m_settle_key = 0;
        int64_t m_settle_since_ms = 0;
        bool m_detached_once = false;
        bool m_detached_placed = false;
        client::free_rect_t m_detach_rect;
        size_t m_detach_index = 0;
        client::broadcast_layout_mode_t m_detach_mode = client::broadcast_layout_mode_t::grid;
        SDL_DisplayID m_move_display = 0;
        SDL_Point m_move_to{0, 0};
        // Главный кадр «Эфиров»: шаг проверки управления поверх кадра и списка «В эфире», число нажатий
        // Tab до кнопок управления, сцена до открытия списка (её размер от списка не зависит).
        int m_overlay_step = 0;
        int64_t m_overlay_at_ms = 0;
        bool m_overlay_done = false;
        int m_overlay_tabs = 0;
        ImVec2 m_overlay_origin{0, 0};
        ImVec2 m_overlay_stage{0, 0};
        uint64_t m_thumb_requests = 0; // запросы просмотра до выбора миниатюры (новых быть не должно)
    };
    std::optional<selftest_t> m_selftest;
    // Указатель самотеста: подаётся в ImGui главного окна после событий SDL каждый кадр, поэтому
    // настоящая мышь (и запасной путь backend'а через глобальное положение) жест не сбивает.
    struct selftest_pointer_t {
        ImVec2 m_pos{0, 0};
        bool m_down = false;
    };
    std::optional<selftest_pointer_t> m_selftest_pointer;
    // Клавиша самотеста: нажатие и отпускание подаются в ImGui главного окна при следующем его кадре.
    std::optional<ImGuiKey> m_selftest_key;
    std::string m_screenshot_main;
    std::string m_screenshot_pip;
    int m_exit_code = 0;

    std::filesystem::path m_resources;
    std::filesystem::path m_data;
    SDL_GLContext m_gl = nullptr;
    window_t m_main;
    window_t m_pip;
    bool m_pip_open = false;
    platform::window_cursor_t m_pip_probe;
    std::unique_ptr<ui::app_t> m_app;
    ui::main_ui_state_t m_main_state;
    ui::pip_ui_state_t m_pip_state;
    uint64_t m_chat_revision = 0;
    size_t m_chat_visible = 0;
    uint64_t m_streamers_revision = 0;
    ui::video_target_t m_video;
    ui::video_target_t m_own_preview;
    uint64_t m_own_preview_serial = 0;
    int m_own_preview_src_w = 0;
    int m_own_preview_src_h = 0;
    ImVec2 m_video_request{0, 0};
    // Плитки эфиров, открытых у себя: текстура по id просмотра и вывод в OpenGL каждого их плеера.
    // Плеер с готовым выводом может перейти к другому просмотру (запас broadcast_watches_t), а
    // текстура остаётся за просмотром, пока он открыт.
    std::map<uint64_t, ui::video_target_t> m_tile_targets;
    std::map<uint64_t, ui::window_requests_t::tile_t> m_tile_requests; // по последнему кадру главного окна
    std::set<player::gl_video_output_t*> m_tile_outputs;
    // Кадр эфира нигде не виден с этого момента (по id просмотра): плитка в другом разделе, окно свёрнуто.
    std::map<uint64_t, int64_t> m_tile_hidden_since_ms;
    // Отдельные окна эфиров по id просмотра и их последние места (окно открывается там же снова, пока
    // просмотр открыт).
    std::map<uint64_t, detached_window_t> m_detached;
    std::map<uint64_t, SDL_Rect> m_detached_places;
    std::unique_ptr<platform::global_hotkeys_t> m_hotkeys;
    std::optional<platform::hotkey_t> m_pending_hotkey;
    bool m_running = true;
    bool m_in_frame = false;
    // Обмен буферов ждёт обновления экрана (вне самотеста или с PSHONHUB_SELFTEST_VSYNC).
    bool m_vsync = true;
    // В этом проходе цикла одно окно уже дождалось обновления экрана: остальные его не ждут.
    bool m_vsync_waited = false;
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
    // Самотест рисует без ожидания обновления экрана, чтобы шаги шли быстро; PSHONHUB_SELFTEST_VSYNC
    // включает его, как в обычном запуске (цикл кадров не быстрее частоты экрана).
    m_vsync = !m_selftest || std::getenv("PSHONHUB_SELFTEST_VSYNC") != nullptr;
    SDL_GL_SetSwapInterval(m_vsync ? 1 : 0);
    if (!ui::gl::load()) {
        log::error(k_log, "required OpenGL functions are missing");
        return false;
    }

    m_data = platform::data_dir();
    m_resources = platform::resource_dir();
    constexpr size_t k_keep_log_runs = 10;
    if (auto run_log = log::open_run_log(m_data / "logs", "pshonhub", k_keep_log_runs); run_log.m_sink) {
        log::add_sink(std::move(run_log.m_sink));
    }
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
        m_selftest->m_saved_broadcast_layout = s.m_broadcast_layout;
        m_selftest->m_saved_broadcast_places = s.m_broadcast_places;
        m_selftest->m_saved_rejoin_last_room = s.m_rejoin_last_room;
        m_app->broadcast_layout() = {};
    }
    const auto& settings = m_app->settings();
    if (!create_imgui(m_main, m_gl, m_resources, settings)) {
        return false;
    }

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
    if (m_selftest) {
        // Окно самотеста, закрытое чужим окном, выключало бы видео через 500 мс и переставало рисовать
        // кадры — шаги ждали бы до тайм-аута или проверяли бы выключенное видео. Сворачивание и скрытие,
        // которые самотест делает сам, по-прежнему считаются.
        m_main.m_ignore_occlusion = true;
        m_pip.m_ignore_occlusion = true;
    }
    if (m_selftest && !m_selftest->m_live_role.empty() && platform::window_caps().m_positioning) {
        SDL_Rect bounds{};
        if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(m_main.m_window), &bounds)) {
            int min_w = 0;
            int min_h = 0;
            SDL_GetWindowMinimumSize(m_main.m_window, &min_w, &min_h);
            int width = std::max(min_w, bounds.w * 3 / 4);
            int height = std::max(min_h, std::min(k_default_h, bounds.h));
            if (m_selftest->m_size_override) {
                SDL_GetWindowSize(m_main.m_window, &width, &height); // PSHONHUB_SELFTEST_SIZE
            }
            // Окна не закрывают друг друга полностью: закрытое окно считается скрытым, и видео в нём выключается.
            const std::string& role = m_selftest->m_live_role;
            int x = bounds.x;
            int y = bounds.y;
            if (role == "watch" || role == "multi-b") {
                x = bounds.x + std::max(0, bounds.w - width);
            } else if (role == "multi-watch") {
                x = bounds.x + std::max(0, bounds.w - width) / 2;
                // Малые окна (PSHONHUB_SELFTEST_SIZE): окна авторов слева и справа закрыли бы окно зрителя
                // посередине целиком — оно ниже них.
                if (m_selftest->m_size_override) {
                    y = bounds.y + std::max(0, bounds.h - height);
                }
            }
            SDL_SetWindowSize(m_main.m_window, width, height);
            SDL_SetWindowPosition(m_main.m_window, x, y);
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
        if (!SDL_GL_MakeCurrent(m_pip.m_window, m_gl) || !create_imgui(m_pip, m_gl, m_resources, s)) {
            SDL_GL_MakeCurrent(m_main.m_window, m_gl);
            SDL_DestroyWindow(m_pip.m_window);
            m_pip.m_window = nullptr;
            m_app->notify("Не удалось инициализировать PiP", ui::toast_level_t::error);
            return;
        }
        ImGui::SetCurrentContext(m_main.m_session.context());
        SDL_GL_MakeCurrent(m_main.m_window, m_gl);
    }
    apply_pip_window();
    SDL_ShowWindow(m_pip.m_window);
    SDL_RaiseWindow(m_pip.m_window);
    m_pip_open = true;
    m_main_state.m_in_pip = true;
    m_app->set_pip_open(true);
    // В «Эфирах» со стримами на сцене главное окно не скрываем, чтобы стримы продолжали идти рядом с PiP.
    const bool keep_main =
        m_main_state.m_section == ui::room_section_t::streams &&
        (m_app->broadcast_layout().has_broadcast_tiles() || m_app->broadcast_layout().has_own_stream());
    const int64_t now_ms = time::steady_ms();
    if (s.m_pip_hide_main && !keep_main) {
        SDL_HideWindow(m_main.m_window);
    } else {
        m_main.touch(now_ms);
    }
    m_pip_probe = {};
    m_pip_state.m_hovered = false;
    m_pip_state.m_controls_visible = false;
    m_pip_state.m_controls_until_ms = 0;
    m_pip_state.m_last_mouse = {-1, -1};
    m_pip_state.m_controls_rect = {0, 0, 0, 0};
    m_pip_state.m_top_rect = {0, 0, 0, 0};
    m_pip_state.m_seek = {};
    release_pip_mouse_buttons(0);
    m_pip.touch(now_ms);
    m_video.clear_frame();
}

void application_t::release_pip_mouse_buttons(SDL_MouseButtonFlags os_buttons_mask) {
    if (!m_pip.m_window || !m_pip.m_session.context()) {
        return;
    }
    ImGuiContext* prev = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(m_pip.m_session.context());
    const ImGuiIO& io = ImGui::GetIO();
    struct button_map_t {
        int m_imgui;
        Uint8 m_sdl;
        SDL_MouseButtonFlags m_mask;
    };
    static constexpr button_map_t k_buttons[] = {
        {0, SDL_BUTTON_LEFT, SDL_BUTTON_LMASK},
        {1, SDL_BUTTON_RIGHT, SDL_BUTTON_RMASK},
        {2, SDL_BUTTON_MIDDLE, SDL_BUTTON_MMASK},
        {3, SDL_BUTTON_X1, SDL_BUTTON_X1MASK},
        {4, SDL_BUTTON_X2, SDL_BUTTON_X2MASK},
    };
    for (const auto& b : k_buttons) {
        if (io.MouseDown[b.m_imgui] && (os_buttons_mask & b.m_mask) == 0) {
            SDL_Event up{};
            up.type = SDL_EVENT_MOUSE_BUTTON_UP;
            up.button.windowID = m_pip.id();
            up.button.button = b.m_sdl;
            ImGui_ImplSDL3_ProcessEvent(&up);
            m_pip.m_dirty = true;
        }
    }
    ImGui::SetCurrentContext(prev);
}

void application_t::close_pip() {
    if (!m_pip_open) {
        return;
    }
    save_geometry();
    release_pip_mouse_buttons(0);
    if (m_pip.m_session.context()) {
        ImGuiContext* prev = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(m_pip.m_session.context());
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        ImGui::SetCurrentContext(prev);
    }
    SDL_CaptureMouse(false);
    m_pip_state = {};
    m_pip_probe = {};
    SDL_HideWindow(m_pip.m_window);
    m_pip_open = false;
    m_main_state.m_in_pip = false;
    m_app->set_pip_open(false);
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
    } else if (r.m_exit_fullscreen) {
        if ((SDL_GetWindowFlags(m_main.m_window) & SDL_WINDOW_FULLSCREEN) != 0) {
            SDL_SetWindowFullscreen(m_main.m_window, false);
        }
    }
    if (r.m_theme_changed) {
        std::vector<window_t*> windows{&m_main, &m_pip};
        for (auto& [watch, dw] : m_detached) {
            windows.push_back(&dw.m_win);
        }
        for (window_t* w : windows) {
            if (w->m_session.context()) {
                ImGuiContext* prev = ImGui::GetCurrentContext();
                ImGui::SetCurrentContext(w->m_session.context());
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
    window_t* target = find_window(id);
    if (!target) {
        return;
    }
    if (e.type == SDL_EVENT_WINDOW_OCCLUDED || e.type == SDL_EVENT_WINDOW_EXPOSED) {
        // В журнале самотеста видно, когда окно закрывали другие окна: иначе выключенное видео не объяснить.
        const bool occluded = e.type == SDL_EVENT_WINDOW_OCCLUDED;
        if (m_selftest && occluded != target->m_occluded) {
            log::info(k_log, "window {} {}{}", id, occluded ? "occluded by other windows" : "no longer occluded",
                      target->m_ignore_occlusion ? " (ignored by the self-test)" : "");
        }
        target->m_occluded = occluded;
    }
    if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        if (target == &m_pip) {
            close_pip();
        } else if (target == &m_main) {
            m_running = false;
        } else {
            // Окно эфира закрыли кнопкой окна ОС: эфир у себя закрывается, как «Не смотреть». Окно уберёт
            // sync_detached_windows в начале кадра; второй эфир и комната не затрагиваются.
            for (const auto& [watch, dw] : m_detached) {
                if (&dw.m_win == target) {
                    m_app->close_detached(watch);
                    break;
                }
            }
        }
        return;
    }
    // Полноэкранный режим: у главного окна и у отдельных окон эфиров он свой.
    if (e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
        const bool fs = e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
        if (target == &m_main) {
            m_main_state.m_fullscreen = fs;
            if (!fs) {
                m_main_state.m_fullscreen_watch.reset();
            } else if (!m_main_state.m_fullscreen_watch && m_main_state.m_section == ui::room_section_t::streams) {
                const auto candidate = m_app->broadcast_layout().default_fullscreen_watch(m_main_state.m_hovered_watch);
                if (candidate && m_app->broadcasts().find(*candidate)) {
                    m_main_state.m_fullscreen_watch = candidate;
                }
            }
        } else {
            for (auto& [watch, dw] : m_detached) {
                if (&dw.m_win == target) {
                    dw.m_state.m_fullscreen = fs;
                    dw.m_state.m_on_top = platform::window_on_top(dw.m_win.m_window);
                    break;
                }
            }
        }
    }
    if (e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED || e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED) {
        if (target->m_session.context()) {
            ImGuiContext* prev = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(target->m_session.context());
            ui::apply_theme(m_app->settings().m_theme, ui_scale_for(target->m_window, m_app->settings()));
            ImGui::SetCurrentContext(prev);
        }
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
    if (target->m_session.context()) {
        ImGui::SetCurrentContext(target->m_session.context());
        ImGui_ImplSDL3_ProcessEvent(&e);
    }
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

void application_t::update_tiles(int64_t now_ms) {
    auto& broadcasts = m_app->broadcasts();
    const auto& layout = m_app->broadcast_layout();
    // Вывод видео нового плеера готовится при текущем GL-контексте; освобождается при завершении.
    for (auto* p : broadcasts.players()) {
        auto* output = dynamic_cast<player::gl_video_output_t*>(p);
        if (!output || m_tile_outputs.contains(output)) {
            continue;
        }
        SDL_GL_MakeCurrent(m_main.m_window, m_gl);
#if defined(__linux__)
        if (auto* mpv = dynamic_cast<player::mpv_player_t*>(p)) {
            const SDL_PropertiesID props = SDL_GetWindowProperties(m_main.m_window);
            mpv->set_x11_display(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
            mpv->set_wayland_display(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
        }
#endif
        if (!output->init([](void*, const char* name) { return reinterpret_cast<void*>(SDL_GL_GetProcAddress(name)); },
                          nullptr)) {
            log::error(k_log, "cannot initialise video output for a broadcast player");
        }
        m_tile_outputs.insert(output);
    }
    // Текстуры и счётчики закрытых просмотров.
    for (auto it = m_tile_targets.begin(); it != m_tile_targets.end();) {
        if (!broadcasts.find(it->first)) {
            SDL_GL_MakeCurrent(m_main.m_window, m_gl);
            it->second.release();
            it = m_tile_targets.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(m_tile_hidden_since_ms, [&](const auto& e) { return !broadcasts.find(e.first); });
    auto& frames = m_main_state.m_tile_frames;
    frames.clear();
    for (const auto& watch : broadcasts.watches()) {
        // Где показан кадр этого эфира: плитка главного окна или его отдельное окно. Видимость у каждого
        // своя: окно эфира на другом экране видно, когда главное окно свёрнуто, и наоборот.
        window_t* window = &m_main;
        const ui::window_requests_t::tile_t* request = nullptr;
        bool pending = false; // окно эфира только что открыто и ещё не нарисовало кадр: он вот-вот будет виден
        if (layout.detached(client::tile_id_t::broadcast(watch->id()))) {
            const auto dw = m_detached.find(watch->id());
            window = dw == m_detached.end() ? nullptr : &dw->second.m_win;
            request = dw == m_detached.end() || !dw->second.m_request ? nullptr : &*dw->second.m_request;
            pending = dw == m_detached.end() || (!request && dw->second.m_win.visible());
        } else if (const auto it = m_tile_requests.find(watch->id()); it != m_tile_requests.end()) {
            request = &it->second;
        }
        const bool visible = window && window->visible() && request && request->m_size_px.x > 0;
        // Видео выключается, если кадра не видно дольше задержки (другой раздел, окно свёрнуто): звук
        // эфира продолжается, автор перестаёт присылать видео.
        int64_t& hidden_since = m_tile_hidden_since_ms[watch->id()];
        if (visible || pending || !m_app->settings().m_video_off_when_hidden) {
            hidden_since = 0;
            broadcasts.set_video_enabled(watch->id(), true);
        } else if (hidden_since == 0) {
            hidden_since = now_ms;
        } else if (now_ms - hidden_since >= m_video_off_delay_ms) {
            broadcasts.set_video_enabled(watch->id(), false);
        }
        auto* output = dynamic_cast<player::gl_video_output_t*>(watch->player());
        auto& target = m_tile_targets[watch->id()];
        if (output && output->frame_pending()) {
            if (visible) {
                SDL_GL_MakeCurrent(m_main.m_window, m_gl);
                // Плеер эфира кадр раньше времени показа не отдаёт (m_render_without_wait), ждать нечего.
                target.render(*output, static_cast<int>(request->m_size_px.x), static_cast<int>(request->m_size_px.y),
                              false);
                window->m_dirty = true;
            } else {
                output->skip_frame();
            }
        }
        ui::video_frame_t frame;
        frame.m_texture = target.texture();
        frame.m_width = target.width();
        frame.m_height = target.height();
        if (const auto* player = watch->player()) {
            frame.m_video_width = player->status().m_width;
            frame.m_video_height = player->status().m_height;
        }
        frame.m_valid = target.has_frame() && output != nullptr;
        frames.emplace(watch->id(), frame);
        if (const auto dw = m_detached.find(watch->id()); dw != m_detached.end()) {
            dw->second.m_state.m_frame = frame;
        }
    }
}

player::gl_video_output_t* application_t::tile_output(uint64_t watch) const {
    const auto* w = m_app->broadcasts().find(watch);
    return w ? dynamic_cast<player::gl_video_output_t*>(w->player()) : nullptr;
}

window_t* application_t::find_window(SDL_WindowID id) {
    if (id == 0) {
        return nullptr;
    }
    if (id == m_main.id()) {
        return &m_main;
    }
    if (m_pip.m_window && id == m_pip.id()) {
        return &m_pip;
    }
    for (auto& [watch, dw] : m_detached) {
        if (dw.m_win.id() == id) {
            return &dw.m_win;
        }
    }
    return nullptr;
}

void application_t::sync_detached_windows() {
    const std::vector<uint64_t> wanted = m_app->broadcast_layout().detached_watches();
    std::vector<uint64_t> gone;
    for (const auto& [watch, dw] : m_detached) {
        if (std::ranges::find(wanted, watch) == wanted.end()) {
            gone.push_back(watch);
        }
    }
    for (const uint64_t watch : gone) {
        // Просмотр открыт — эфир вернули в комнату; закрыт — эфир завершён, вышли из комнаты или «Не смотреть».
        close_detached_window(watch, m_app->broadcasts().find(watch) ? "returned to the room" : "watch closed");
    }
    std::erase_if(m_detached_places, [&](const auto& e) { return !m_app->broadcasts().find(e.first); });
    for (const uint64_t watch : wanted) {
        if (!m_detached.contains(watch) && !open_detached(watch)) {
            m_app->return_broadcast(watch); // окна нет — эфир остаётся плиткой в комнате
        }
    }
}

bool application_t::open_detached(uint64_t watch_id) {
    const auto* watch = m_app->broadcasts().find(watch_id);
    if (!watch) {
        return false;
    }
    const auto& s = m_app->settings();
    // Размеры окна — в единицах окна ОС; интерфейс в них масштабирован так же, как в главном окне.
    const float scale = ui_scale_for(m_main.m_window, s);
    const int w = static_cast<int>(ui::tok::detached_w * scale);
    const int h = static_cast<int>(ui::tok::detached_w * 9.0f / 16.0f * scale);
    const auto* info = m_app->room().stream(watch->stream_id());
    const auto* owner = info ? m_app->room().member(info->m_owner) : nullptr;
    const std::string title = std::format("{} — PshonHub", owner ? owner->m_name : watch->title());
    SDL_Window* window = SDL_CreateWindow(title.c_str(), w, h,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                              SDL_WINDOW_HIDDEN);
    if (!window) {
        m_app->notify(std::string("Не удалось открыть отдельное окно эфира: ") + SDL_GetError(), ui::toast_level_t::error);
        log::error(k_log, "cannot create a window for watch {}: {}", watch_id, SDL_GetError());
        return false;
    }
    SDL_SetWindowMinimumSize(window, static_cast<int>(ui::tok::detached_min_w * scale),
                             static_cast<int>(ui::tok::detached_min_h * scale));
    set_window_icon(window, m_resources);
    const auto caps = platform::window_caps();
    if (caps.m_positioning) {
        // Прежнее место этого просмотра, если его экран ещё подключён; иначе — столбец у правого края
        // рабочей области экрана главного окна, второе окно под первым.
        const auto saved = m_detached_places.find(watch_id);
        const SDL_Point probe = saved == m_detached_places.end() ? SDL_Point{-1, -1}
                                                                 : SDL_Point{saved->second.x + 20, saved->second.y + 20};
        if (saved != m_detached_places.end() && SDL_GetDisplayForPoint(&probe) != 0) {
            SDL_SetWindowSize(window, saved->second.w, saved->second.h);
            SDL_SetWindowPosition(window, saved->second.x, saved->second.y);
        } else {
            SDL_Rect usable{};
            if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(m_main.m_window), &usable)) {
                const int margin = static_cast<int>(ui::tok::detached_margin * scale);
                const int k = static_cast<int>(m_detached.size());
                const int x = std::max(usable.x, usable.x + usable.w - w - margin);
                const int y = std::clamp(usable.y + margin + k * (h + margin), usable.y,
                                         std::max(usable.y, usable.y + usable.h - h));
                SDL_SetWindowPosition(window, x, y);
            }
        }
    }
    detached_window_t dw;
    dw.m_win.m_window = window;
    dw.m_win.m_ignore_occlusion = m_main.m_ignore_occlusion;
    dw.m_state.m_watch = watch_id;
    dw.m_state.m_on_top_unsupported = caps.m_always_on_top ? std::string() : caps.m_always_on_top_note;
    if (!SDL_GL_MakeCurrent(window, m_gl) || !create_imgui(dw.m_win, m_gl, m_resources, s)) {
        SDL_GL_MakeCurrent(m_main.m_window, m_gl);
        SDL_DestroyWindow(window);
        return false;
    }
    ImGui::SetCurrentContext(m_main.m_session.context());
    SDL_GL_MakeCurrent(m_main.m_window, m_gl);
    SDL_ShowWindow(window);
    dw.m_win.touch(time::steady_ms());
    int x = 0;
    int y = 0;
    SDL_GetWindowPosition(window, &x, &y);
    log::info(k_log, "watch {}: separate window {} opened at {},{} {}x{} on display {}", watch_id, SDL_GetWindowID(window),
              x, y, w, h, SDL_GetDisplayForWindow(window));
    m_detached.emplace(watch_id, std::move(dw));
    return true;
}

void application_t::close_detached_window(uint64_t watch, std::string_view reason) {
    const auto it = m_detached.find(watch);
    if (it == m_detached.end()) {
        return;
    }
    detached_window_t& dw = it->second;
    if ((SDL_GetWindowFlags(dw.m_win.m_window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) == 0) {
        SDL_Rect place{};
        SDL_GetWindowPosition(dw.m_win.m_window, &place.x, &place.y);
        SDL_GetWindowSize(dw.m_win.m_window, &place.w, &place.h);
        m_detached_places[watch] = place;
    }
    SDL_GL_MakeCurrent(m_main.m_window, m_gl);
    dw.m_win.m_session.stop();
    ImGui::SetCurrentContext(m_main.m_session.context());
    SDL_DestroyWindow(dw.m_win.m_window);
    m_detached.erase(it);
    // Кадр эфира переходит в плитку главного окна (или текстура освобождается вместе с просмотром).
    m_main.touch(time::steady_ms());
    log::info(k_log, "watch {}: separate window closed ({}), {} left", watch, reason, m_detached.size());
}

void application_t::set_detached_on_top(detached_window_t& dw, bool on_top) {
    if (!dw.m_state.m_on_top_unsupported.empty()) {
        return;
    }
    if (!platform::set_window_on_top(dw.m_win.m_window, on_top)) {
        m_app->notify("Система не позволила закрепить окно эфира поверх остальных", ui::toast_level_t::warning);
    }
    dw.m_state.m_on_top = platform::window_on_top(dw.m_win.m_window);
    log::info(k_log, "watch {}: separate window on top {} (requested {})", dw.m_state.m_watch, dw.m_state.m_on_top,
              on_top);
    dw.m_win.touch(time::steady_ms());
}

void application_t::render_detached(uint64_t watch, detached_window_t& dw) {
    if (!begin_window_frame(dw.m_win)) {
        return;
    }
    ImGui::NewFrame();
    ui::window_requests_t requests;
    ui::draw_detached_window(*m_app, dw.m_state, requests);
    std::map<uint64_t, ui::window_requests_t::tile_t> tiles;
    if (const auto it = requests.m_tiles.find(watch); it != requests.m_tiles.end()) {
        tiles.emplace(*it);
    }
    end_window_frame(dw.m_win, ui::palette().m_video_bg, dw.m_screenshot, tiles);
    dw.m_win.m_redraw_at_ms = requests.m_redraw_at_ms;
    if (auto* output = tile_output(watch)) {
        output->report_swap();
    }
    if (tiles.empty()) {
        dw.m_request.reset();
    } else {
        dw.m_request = tiles.begin()->second;
    }
    if (requests.m_toggle_fullscreen) {
        const bool fs = (SDL_GetWindowFlags(dw.m_win.m_window) & SDL_WINDOW_FULLSCREEN) != 0;
        SDL_SetWindowFullscreen(dw.m_win.m_window, !fs);
    } else if (requests.m_exit_fullscreen) {
        if ((SDL_GetWindowFlags(dw.m_win.m_window) & SDL_WINDOW_FULLSCREEN) != 0) {
            SDL_SetWindowFullscreen(dw.m_win.m_window, false);
        }
    }
    if (requests.m_set_on_top) {
        set_detached_on_top(dw, *requests.m_set_on_top);
    }
}

void application_t::update_own_preview() {
#if PH_HAVE_LIVE
    if (auto* live = m_app->live()) {
        const bool main_vis = m_main.visible();
        const bool running = live->state() != client::live_state_t::idle;
        const bool dialog_prev = main_vis && m_main_state.m_live_dialog_visible && m_main_state.m_live_dialog_preview;
        const bool stage_prev = main_vis && running && !m_main_state.m_fullscreen &&
                                m_main_state.m_section == ui::room_section_t::streams &&
                                m_app->broadcast_layout().has_own_stream();
        if (!running && dialog_prev && !m_main_state.m_live_source.empty()) {
            live->set_dialog_preview(m_main_state.m_live_source, m_app->settings().m_live_cursor);
        } else {
            live->set_dialog_preview({}, true);
        }
        live->set_live_preview(running && (stage_prev || dialog_prev));

        const bool active = (running && (stage_prev || dialog_prev)) ||
                            (!running && dialog_prev && !m_main_state.m_live_source.empty());
        if (!active || (!running && live->preview_loading())) {
            if (m_own_preview.has_frame()) {
                m_own_preview.clear_frame();
            }
            if (!active) {
                m_own_preview_serial = 0;
                m_own_preview_src_w = 0;
                m_own_preview_src_h = 0;
            }
        } else {
            client::live_preview_frame_t next;
            if (live->take_preview_frame(m_own_preview_serial, next)) {
                SDL_GL_MakeCurrent(m_main.m_window, m_gl);
                m_own_preview.upload_rgba(next.m_rgba.data(), next.m_width, next.m_height);
                m_own_preview_src_w = next.m_source_width;
                m_own_preview_src_h = next.m_source_height;
                m_main.m_dirty = true;
            }
        }
    }
#endif
    ui::video_frame_t& own = m_main_state.m_own_preview_frame;
    own.m_texture = m_own_preview.texture();
    own.m_width = m_own_preview.width();
    own.m_height = m_own_preview.height();
    own.m_video_width = m_own_preview_src_w;
    own.m_video_height = m_own_preview_src_h;
    own.m_valid = m_own_preview.has_frame();
}

void application_t::release_tiles() {
    for (auto& [id, target] : m_tile_targets) {
        target.release();
    }
    m_tile_targets.clear();
    for (auto* output : m_tile_outputs) {
        output->shutdown();
    }
    m_tile_outputs.clear();
}

int application_t::compute_timeout_ms() {
    const int64_t now_us = time::steady_us();
    const int64_t now_ms = now_us / 1000;
    int64_t timeout = m_app->next_wakeup_ms(now_us);
    std::vector<window_t*> windows{&m_main, &m_pip};
    for (auto& [watch, dw] : m_detached) {
        windows.push_back(&dw.m_win);
        if (dw.m_win.visible() && ui::detached_needs_animation(*m_app, dw.m_state)) {
            timeout = std::min<int64_t>(timeout, 33);
        }
    }
    for (window_t* w : windows) {
        if (!w->m_window || !w->visible()) {
            continue;
        }
        if (w->m_dirty) {
            return 0;
        }
        if (w->m_redraw_until_ms > now_ms) {
            timeout = std::min<int64_t>(timeout, 16);
        }
        if (w->m_redraw_at_ms != 0) {
            timeout = std::min<int64_t>(timeout, std::max<int64_t>(0, w->m_redraw_at_ms - now_ms));
        }
    }
    if (m_main.visible() && ui::main_needs_animation(*m_app, m_main_state)) {
        timeout = std::min<int64_t>(timeout, 33);
    }
    if (m_pip_open && m_pip_state.m_controls_visible) {
        timeout = std::min<int64_t>(timeout, std::max<int64_t>(16, m_pip_state.m_controls_until_ms - now_ms));
    }
    // Если окно PiP открыто без фокуса или ОС потеряла события движения мыши, опрашиваем курсор.
    if (m_pip_open && m_pip.visible() && !m_selftest) {
        timeout = std::min<int64_t>(timeout, 100);
    }
    // Время на экране обновляется дважды в секунду, если кадров видео нет (например, аудио).
    if (m_app->playback().room_playing()) {
        timeout = std::min<int64_t>(timeout, 500);
    }
    return static_cast<int>(std::clamp<int64_t>(timeout, 0, 5000));
}

bool application_t::begin_window_frame(window_t& w) {
    if (!w.m_window || !m_gl || !w.m_session.ready()) {
        return false;
    }
    if (!SDL_GL_MakeCurrent(w.m_window, m_gl)) {
        log::warn(k_log, "SDL_GL_MakeCurrent failed: {}", SDL_GetError());
        return false;
    }
    return w.m_session.prepare_frame();
}

void application_t::end_window_frame(window_t& w, ImVec4 bg, std::string& shot,
                                     const std::map<uint64_t, ui::window_requests_t::tile_t>& tiles) {
    ImGui::Render();
    int width = 0;
    int height = 0;
    SDL_GetWindowSizeInPixels(w.m_window, &width, &height);
    const auto& g = ui::gl::fn();
    g.Viewport(0, 0, width, height);
    g.ClearColor(bg.x, bg.y, bg.z, 1.0f);
    g.Clear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    bool waiting = false;
    if (!shot.empty()) {
        waiting = !fixture_shot_ready(shot, tiles, time::steady_ms());
        if (!waiting) {
            save_screenshot(shot, width, height, tiles);
            shot.clear();
        }
    }
    // Обновления экрана ждёт только первое видимое окно прохода цикла. Если ждут все (главное окно и
    // окна эфиров), проход длится столько обновлений экрана, сколько окон, и эфир с частотой выше
    // частоты цикла отстаёт. Перекрытое окно не ждёт: macOS придерживает его обмен буферов.
    const bool occluded = (SDL_GetWindowFlags(w.m_window) & SDL_WINDOW_OCCLUDED) != 0;
    const bool wait = m_vsync && !m_vsync_waited && !occluded;
    m_vsync_waited = m_vsync_waited || wait;
    // Интервал задаётся перед каждым обменом: у одних систем он принадлежит контексту, у других — окну.
    SDL_GL_SetSwapInterval(wait ? 1 : 0);
    SDL_GL_SwapWindow(w.m_window);
    w.m_dirty = waiting; // снимок отложен — следующий кадр без ожидания событий
}

bool application_t::fixture_shot_ready(const std::string& path,
                                       const std::map<uint64_t, ui::window_requests_t::tile_t>& tiles, int64_t now_ms) {
    if (!m_selftest || m_selftest->m_live_role.empty() || !is_fixture_shot(path_to_utf8(utf8_to_path(path).filename()))) {
        return true;
    }
    // Сторож задержки может переоткрыть поток эфира в любой момент; пока кадра нет, плитка показывает
    // заставку, и проверка изображения провалилась бы не из-за проверяемого шага. Снимок ждёт кадров.
    const auto shows_frame = [&](uint64_t watch) {
        const auto* w = m_app->broadcasts().find(watch);
        const auto frame = m_main_state.m_tile_frames.find(watch);
        return w && w->phase() == client::broadcast_phase_t::playing && frame != m_main_state.m_tile_frames.end() &&
               frame->second.m_valid;
    };
    const bool ready = std::ranges::all_of(tiles, [&](const auto& tile) { return shows_frame(tile.first); });
    auto& since = m_selftest->m_fixture_wait_since_ms;
    if (ready || (since != 0 && now_ms - since >= k_fixture_shot_wait_ms)) {
        if (since != 0) {
            log::info("selftest", "{}: waited {} ms for broadcast frames{}", path, now_ms - since,
                      ready ? "" : ", taking it anyway");
        }
        since = 0;
        return true;
    }
    if (since == 0) {
        since = now_ms;
        m_selftest->m_fixture_wait_step_ms = now_ms - m_selftest->m_step_at_ms;
    }
    return false;
}

void application_t::render_window(window_t& w, bool pip, const ui::video_frame_t& video) {
    if (!begin_window_frame(w)) {
        return;
    }
    if (pip && !m_selftest) {
        ImGuiIO& io = ImGui::GetIO();
        if (m_pip_probe.m_state == platform::cursor_state_t::inside) {
            io.AddMousePosEvent(m_pip_probe.m_x, m_pip_probe.m_y);
        } else if (m_pip_probe.m_state == platform::cursor_state_t::outside && !ImGui::IsAnyMouseDown()) {
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        }
    }
    if (!pip && m_selftest_pointer) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(m_selftest_pointer->m_pos.x, m_selftest_pointer->m_pos.y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, m_selftest_pointer->m_down);
    }
    if (!pip && m_selftest_key) {
        // Нажатие и отпускание ImGui разносит по двум кадрам (очередь событий по кадрам).
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(*m_selftest_key, true);
        io.AddKeyEvent(*m_selftest_key, false);
        m_selftest_key.reset();
        w.m_dirty = true;
    }
    ImGui::NewFrame();
    ui::window_requests_t requests;
    if (pip) {
        ui::draw_pip_window(*m_app, m_pip_state, video, requests);
    } else {
        ui::draw_main_window(*m_app, m_main_state, video, requests);
    }
    end_window_frame(w, pip ? ImVec4(0, 0, 0, 1) : ui::palette().m_bg, pip ? m_screenshot_pip : m_screenshot_main,
                     m_tile_requests);
    const bool shows_video = pip == m_pip_open;
    if (shows_video) {
        m_app->player().report_swap();
    }
    w.m_redraw_at_ms = requests.m_redraw_at_ms;
    if (!pip) {
        m_tile_requests = requests.m_tiles;
        // Кадры плиток этого окна; у отдельного окна эфира — свой (render_detached).
        for (const uint64_t id : m_app->broadcasts().ids()) {
            if (!m_detached.contains(id)) {
                if (auto* output = tile_output(id)) {
                    output->report_swap();
                }
            }
        }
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
    if (window_t* w = find_window(id)) {
        w->touch(now_ms);
    }
    frame();
}

void application_t::frame() {
    m_in_frame = true;
    struct in_frame_reset_t {
        bool& m_flag;
        ~in_frame_reset_t() { m_flag = false; }
    } in_frame_reset{m_in_frame};
    m_vsync_waited = false;
    const int64_t now_us = time::steady_us();
    const int64_t now_ms = now_us / 1000;
    if (m_app->queue().drain() > 0) {
        m_main.m_dirty = true;
        m_pip.m_dirty = m_pip_open;
        for (auto& [watch, dw] : m_detached) {
            dw.m_win.m_dirty = true;
        }
    }
    m_app->set_window_visible(m_main.m_window &&
                              (SDL_GetWindowFlags(m_main.m_window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) == 0);
    m_app->tick(now_us);
    const uint64_t chat_rev = m_app->chat().revision();
    const size_t chat_vis = m_app->chat().visible_count(now_ms);
    if (chat_rev != m_chat_revision || chat_vis != m_chat_visible) {
        m_chat_revision = chat_rev;
        m_chat_visible = chat_vis;
        m_main.m_dirty = true;
    }
    const uint64_t streamers_rev = m_app->streamers().revision();
    if (streamers_rev != m_streamers_revision) {
        m_streamers_revision = streamers_rev;
        m_main.m_dirty = true;
    }
    if (m_selftest) {
        if (m_selftest->m_live_role.empty()) {
            selftest_step(now_ms);
        } else if (m_selftest->m_fixture_wait_since_ms != 0) {
            // Снимок с проверкой изображения ждёт кадров эфиров (fixture_shot_ready): шаг не идёт дальше и
            // не меняет сцену до снимка, время шага на это ожидание остановлено.
            m_selftest->m_step_at_ms = now_ms - m_selftest->m_fixture_wait_step_ms;
        } else if (m_selftest->m_live_role.starts_with("multi-")) {
            selftest_multi_step(now_ms);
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
        fit_window_to_aspect(m_pip.m_window, static_cast<float>(st.m_width) / static_cast<float>(st.m_height));
    }

    window_t& video_window = m_pip_open ? m_pip : m_main;
    const bool video_visible = video_window.visible() && !(m_pip_open && !m_pip.m_session.context());
    update_video_decoding(video_visible, now_ms);
    // Комната в фоне или её эфир открыт плиткой: видео не декодируется, и последний кадр в текстуре
    // устарел. Без сброса возвращённая плитка общего видео показала бы стоп-кадр до первого нового.
    if (m_app->playback().away() && m_video.has_frame()) {
        m_video.clear_frame();
    }
    if (m_app->player().frame_pending()) {
        if (video_visible && m_video_request.x > 0 && video_window.m_window && m_gl &&
            SDL_GL_MakeCurrent(video_window.m_window, m_gl)) {
            // Пока открыты эфиры, ожидание времени показа кадра комнаты (до 50 мс) задержало бы их кадры в
            // этом же цикле: эфир с частотой выше частоты цикла отставал бы и перезапускался.
            const bool wait = m_app->broadcasts().empty();
            m_video.render(m_app->player(), static_cast<int>(m_video_request.x), static_cast<int>(m_video_request.y),
                           wait);
            video_window.m_dirty = true;
        } else {
            // Окно скрыто или свёрнуто: кадр поглощается без отрисовки.
            m_app->player().skip_frame();
        }
    }
    // Окна эфиров открываются и закрываются до кадров: возврат, конец эфира, выход из комнаты и закрытие
    // окна в прошлом кадре или событии уже изменили раскладку.
    sync_detached_windows();
    update_tiles(now_ms);
    update_own_preview();
    ui::video_frame_t video;
    video.m_texture = m_video.texture();
    video.m_width = m_video.width();
    video.m_height = m_video.height();
    video.m_video_width = st.m_width;
    video.m_video_height = st.m_height;
    video.m_valid = m_video.has_frame();

    const bool animate_main = ui::main_needs_animation(*m_app, m_main_state);
    if (m_main.visible() && (m_main.due(now_ms) || animate_main || m_app->playback().room_playing())) {
        render_window(m_main, false, video);
    }
    if (m_pip_open && m_pip.visible() && !m_selftest) {
        const auto probe = platform::probe_window_cursor(m_pip.m_window);
        if (probe.m_state != platform::cursor_state_t::unsupported) {
            release_pip_mouse_buttons(SDL_GetGlobalMouseState(nullptr, nullptr));
            if (probe.m_state == platform::cursor_state_t::inside) {
                if (m_pip_probe.m_state != platform::cursor_state_t::inside || probe.m_x != m_pip_probe.m_x ||
                    probe.m_y != m_pip_probe.m_y) {
                    m_pip.touch(now_ms);
                }
            } else if (m_pip_probe.m_state == platform::cursor_state_t::inside || m_pip_state.m_hovered ||
                       m_pip_state.m_controls_visible) {
                m_pip.touch(now_ms);
            }
            m_pip_probe = probe;
        }
    }
    if (m_pip_open && m_pip.visible() &&
        (m_pip.m_dirty || m_pip.m_redraw_until_ms > now_ms || m_pip_state.m_controls_visible)) {
        render_window(m_pip, true, video);
    }
    for (auto& [watch, dw] : m_detached) {
        if (dw.m_win.visible() && (dw.m_win.due(now_ms) || !dw.m_screenshot.empty() ||
                                   ui::detached_needs_animation(*m_app, dw.m_state))) {
            render_detached(watch, dw);
        }
    }
    if (m_main.m_session.context()) {
        ImGui::SetCurrentContext(m_main.m_session.context());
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
    bool joined_from_arg = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--selftest" || arg == "--selftest-url" || arg == "--selftest-server" || arg == "--selftest-live") {
            ++i;
            continue;
        }
        if (arg.starts_with("pshonhub://") || arg.starts_with("ws://") || arg.starts_with("wss://")) {
            if (!m_selftest) {
                m_app->clear_rejoin_last_room();
            }
            m_app->join(arg, {});
            joined_from_arg = true;
        }
    }
    if (!m_selftest && !joined_from_arg) {
        m_app->auto_rejoin_last_room();
    }
    while (m_running) {
        SDL_Event event;
        pshon::app::pump_once(
            [&] { return SDL_WaitEventTimeout(&event, compute_timeout_ms()); },
            [&] { return SDL_PollEvent(&event); },
            [&] {
                process_event(event);
                return m_running;
            },
            [&] {
                if (m_running) {
                    frame();
                    if (m_app->exit_requested()) {
                        m_running = false;
                    }
                }
            });
    }
    shutdown();
    return m_exit_code;
}

void application_t::save_screenshot(const std::string& path, int width, int height,
                                    const std::map<uint64_t, ui::window_requests_t::tile_t>& tiles) {
    std::vector<unsigned char> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    const auto& g = ui::gl::fn();
    g.PixelStorei(GL_PACK_ALIGNMENT, 1);
    g.ReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    stbi_flip_vertically_on_write(1);
    if (stbi_write_png(path.c_str(), width, height, 4, pixels.data(), width * 4)) {
        log::info("selftest", "screenshot {}", path);
    }
    const auto name = utf8_to_path(path).filename();
    if (!m_selftest || m_selftest->m_live_role.empty()) {
        return;
    }

    if (!is_fixture_shot(path_to_utf8(name))) {
        return;
    }
    // У испытательного рабочего стола светлый нейтральный фон и окно с зелёным градиентом. Проверяется
    // кадр каждой плитки эфира (место — из последнего кадра окна); без плиток — левая часть окна.
    struct region_t {
        int m_x0, m_y0, m_x1, m_y1; // сверху вниз, пиксели кадрового буфера
    };
    std::vector<region_t> regions;
    for (const auto& [id, tile] : tiles) {
        regions.push_back({static_cast<int>(tile.m_pos_px.x), static_cast<int>(tile.m_pos_px.y),
                           static_cast<int>(tile.m_pos_px.x + tile.m_size_px.x), static_cast<int>(tile.m_pos_px.y + tile.m_size_px.y)});
    }
    if (regions.empty()) {
        regions.push_back({width / 20, height / 5, 3 * width / 5, 4 * height / 5});
    }
    for (const auto& r : regions) {
        size_t light = 0;
        size_t color = 0;
        const int x0 = std::clamp(r.m_x0, 0, width);
        const int x1 = std::clamp(r.m_x1, 0, width);
        const int y0 = std::clamp(r.m_y0, 0, height);
        const int y1 = std::clamp(r.m_y1, 0, height);
        for (int y = y0; y < y1; ++y) {
            const size_t row = static_cast<size_t>(height - 1 - y); // строки GL идут снизу вверх
            for (int x = x0; x < x1; ++x) {
                const size_t i = (row * width + x) * 4;
                const int cr = pixels[i];
                const int cg = pixels[i + 1];
                const int cb = pixels[i + 2];
                light += cr > 190 && std::abs(cr - cg) < 20 && std::abs(cg - cb) < 20;
                color += cg >= 112 && cg <= 190 && cr + 35 < cg && cb + 35 < cg;
            }
        }
        const size_t area = static_cast<size_t>(std::max(1, x1 - x0)) * static_cast<size_t>(std::max(1, y1 - y0));
        if (light < area / 20 || color < area / 1000) {
            log::error("selftest", "live fixture missing in {} at {},{} (light={}, color={})", path, x0, y0, light, color);
            m_selftest->m_failed = true;
            m_selftest->m_step = 100;
            return;
        }
        log::info("selftest", "live fixture region {},{} {}x{}: light={}, color={}", x0, y0, x1 - x0, y1 - y0, light, color);
    }
    log::info("selftest", "live fixture visible in {} ({} region{})", path_to_utf8(name), regions.size(),
              regions.size() == 1 ? "" : "s");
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
        ImGui::SetCurrentContext(m_main.m_session.context());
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
        if (st.m_load_generation != t.m_generation || m_app->watching_broadcasts()) {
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
            if (!m_app->settings().m_pip_hide_main && !m_main.visible()) {
                fail("main window was hidden when opening PiP");
                break;
            }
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
            if (m_main.visible()) {
                shot(false, "02a-main-in-pip.png");
            }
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
        if (elapsed > 600 && m_screenshot_main.empty() && m_screenshot_pip.empty()) {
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
            ImGui::SetCurrentContext(m_main.m_session.context());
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
            log::info("selftest", "step {}: updates settings captured", t.m_step);
            t.m_report.emplace_back("updates settings captured");
            t.m_step = 67;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 67:
        if (elapsed > 300 && m_screenshot_main.empty()) {
            m_main_state.m_settings_tab = ui::settings_tab_t::general;
            t.m_step = 68;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 68:
        if (elapsed > 800) {
            shot(false, "04a-settings-general.png");
            log::info("selftest", "step {}: general settings captured", t.m_step);
            t.m_report.emplace_back("general settings captured");
            t.m_step = 19;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 19:
        m_app->settings().m_youtube_auth_browser = t.m_saved_auth_browser;
        if (elapsed > 300 && m_screenshot_main.empty()) {
            ImGui::SetCurrentContext(m_main.m_session.context());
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
            ImGui::SetCurrentContext(m_main.m_session.context());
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
            ImGui::SetCurrentContext(m_main.m_session.context());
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
            ImGui::SetCurrentContext(m_main.m_session.context());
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
            t.m_revision = m_app->room().room().m_playback.m_revision;
            t.m_generation = st.m_load_generation;
            log::info("selftest", "step 23: history captured");
            t.m_report.push_back("history captured");
            t.m_step = 64;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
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
            ImGui::SetCurrentContext(m_main.m_session.context());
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
            ImGui::SetCurrentContext(m_main.m_session.context());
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
                m_app->watching_broadcasts()) {
                fail("switching to the streams section changed playback");
                break;
            }
            // Раздел возвращается на следующем шаге: снимок делается при отрисовке этого кадра.
            shot(false, "12-streams-section.png");
            next("streams section captured, room playback untouched");
        }
        break;
    case 28:
        // Плитка общего видео у себя: тот же плеер комнаты, без новой загрузки и без команд комнате.
        // Добавляется после кадра со снимком 12: снимок делается при отрисовке, а не при запросе.
        if (!t.m_shared_shot && !m_app->broadcast_layout().has_shared() && m_screenshot_main.empty()) {
            m_app->add_shared_tile();
            t.m_step_at_ms = now_ms;
            log::info("selftest", "step {}: shared video tile added", t.m_step);
            break;
        }
        if (m_app->broadcast_layout().has_shared()) {
            if (elapsed < 1500 || !m_screenshot_main.empty()) {
                break;
            }
            if (m_app->room().room().m_playback.m_revision != t.m_revision || st.m_load_generation != t.m_generation ||
                m_app->playback().away() || !st.m_video_enabled || !m_video.has_frame()) {
                fail("shared video tile changed room playback or shows no frame");
                break;
            }
            if (!t.m_shared_shot) {
                t.m_shared_shot = true;
                shot(false, "19-shared-tile.png");
                break;
            }
            if (!t.m_overlay_done) {
                // Главный кадр, список «В эфире» и управление поверх кадра — шаг 61, затем снова сюда.
                t.m_overlay_step = 0;
                t.m_overlay_at_ms = now_ms;
                t.m_step = 61;
                t.m_step_at_ms = now_ms;
                break;
            }
            if (!t.m_free_done) {
                // Свободная раскладка с той же плиткой — шаг 60, затем снова сюда.
                t.m_free_step = 0;
                t.m_free_at_ms = now_ms;
                t.m_step = 60;
                t.m_step_at_ms = now_ms;
                break;
            }
            m_app->remove_shared_tile();
            if (st.m_load_generation != t.m_generation || m_app->playback().away()) {
                fail("removing the shared video tile changed room playback");
                break;
            }
            log::info("selftest", "step {}: shared video tile captured and removed, same room session", t.m_step);
            t.m_step_at_ms = now_ms;
            break;
        }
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
            if (!active_window("##streams_stage") || active_window("##watch_wide")) {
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
                t.m_step = m_app->room().is_local() ? 100 : 65;
                t.m_step_at_ms = now_ms;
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
            t.m_step = m_app->room().is_local() ? 100 : 65;
            t.m_step_at_ms = now_ms;
        } else if (elapsed > 10'000) {
            fail(std::format("decoder changed after restore: {} -> {}", t.m_hwdec, st.m_hwdec));
        }
        break;
    default:
        log::info("selftest", "{}", t.m_failed ? "RESULT: FAILED" : "RESULT: OK");
        m_exit_code = t.m_failed ? 1 : 0;
        m_running = false;
        break;
    case 64:
        if (!m_screenshot_main.empty()) {
            break;
        }
        if (m_main_state.m_history_search[0] == '\0') {
            if (m_app->history().empty()) {
                fail("watch history is empty");
                break;
            }
            const auto& first = m_app->history().front().m_item;
            const std::string_view raw = str::trim(first.m_title).empty() ? first.m_locator : first.m_title;
            const std::string query = str::truncate_utf8(str::trim(raw), 12);
            if (query.empty() || m_app->search_history(query).empty() ||
                !m_app->search_history("__no_such_history_item__").empty()) {
                fail("watch history search check failed");
                break;
            }
            const size_t n = std::min(query.size(), m_main_state.m_history_search.size() - 1);
            std::copy_n(query.data(), n, m_main_state.m_history_search.data());
            m_main_state.m_history_search[n] = '\0';
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (elapsed > 300) {
            shot(false, "09a-history-search.png");
            log::info("selftest", "step 64: history search captured");
            t.m_report.push_back("history search captured");
            t.m_step = 62;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 62:
        if (!m_screenshot_main.empty()) {
            break;
        }
        m_main_state.m_history_search[0] = '\0';
        if (!m_app->chat().active()) {
            m_app->chat().set_test_feed(
                std::vector<media::chat_message_t>{
                    {"c1", "Streamer", "u1", 0xFF4444u, {media::chat_badge_t::broadcaster},
                     "Привет всем на эфире!", false, ""},
                    {"c2", "ModBlue", "u2", 0x0011AAu, {media::chat_badge_t::moderator},
                     "Тёмно-синий ник должен хорошо читаться на тёмном фоне.", false, ""},
                    {"c3", "Viewer", "u3", 0x33DD88u, {media::chat_badge_t::subscriber},
                     "Очень длинное сообщение зрителя, которое должно аккуратно переноситься по ширине боковой "
                     "панели без обрезки и наложения.",
                     false, ""},
                    {"c4", "Donor", "u4", 0xFFCC00u, {media::chat_badge_t::vip},
                     "Спасибо за классный стрим!", true, "Super Chat · 100 ₽"},
                    {"c5", "MutedUser", "u5", std::nullopt, {}, "это сообщение удалено", false, ""},
                    {"c6", "Guest", "u6", std::nullopt, {}, "А здесь эмоут текстом: KEKW", false, ""},
                },
                client::chat_view_state_t::connected, "Twitch", {"c5"});
            m_main_state.m_tab = ui::sidebar_tab_t::chat;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (elapsed > 500) {
            if (!m_app->chat().active() || m_main_state.m_tab != ui::sidebar_tab_t::chat) {
                fail("chat tab did not appear or was not selected");
                break;
            }
            if (m_app->room().room().m_playback.m_revision != t.m_revision || st.m_load_generation != t.m_generation) {
                fail("chat tab changed room playback");
                break;
            }
            shot(false, "28-chat-tab.png");
            next("chat tab captured");
        }
        break;
    case 63:
        if (!m_screenshot_main.empty()) {
            break;
        }
        if (m_app->chat().active()) {
            m_app->chat().set_test_feed(std::nullopt, client::chat_view_state_t::off);
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (elapsed > 300) {
            if (m_main_state.m_tab != ui::sidebar_tab_t::queue) {
                fail("sidebar did not fall back to queue after chat closed");
                break;
            }
            if (m_app->room().room().m_playback.m_revision != t.m_revision || st.m_load_generation != t.m_generation) {
                fail("hiding chat tab changed room playback");
                break;
            }
            shot(false, "29-chat-hidden.png");
            log::info("selftest", "step 63: chat hidden captured");
            t.m_report.push_back("chat hidden captured");
            t.m_step = 66;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 65:
        if (!m_screenshot_main.empty()) {
            break;
        }
        if (!m_main_state.m_room_switcher_visible) {
            if (elapsed > 3000) {
                fail("room switcher popup did not open");
                break;
            }
            m_main_state.m_room_switcher_request_open = true;
            m_main.m_dirty = true;
            break;
        }
        if (elapsed > 500) {
            shot(false, "30-room-switcher.png");
            log::info("selftest", "step 65: room switcher captured");
            t.m_report.push_back("room switcher captured");
            t.m_step = 100;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 66: {
        if (!m_screenshot_main.empty()) {
            break;
        }
        if (m_main_state.m_room_switcher_visible) {
            ImGui::SetCurrentContext(m_main.m_session.context());
            ImGui::ClosePopupToLevel(0, false);
            m_main.m_dirty = true;
            break;
        }
        if (m_app->room().streamers().empty()) {
            std::string err;
            m_app->add_room_streamer("https://www.twitch.tv/nix", err);
            m_app->add_room_streamer("https://www.youtube.com/@kuplinovplay", err);
            m_app->add_room_streamer("https://kick.com/bratishkinoff", err);
            m_app->add_room_streamer("https://kick.com/xqc", err);
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (m_app->room().streamers().size() < 4) {
            if (elapsed > 3000) {
                fail("streamers did not sync in local room");
            }
            break;
        }
        if (m_main_state.m_section != ui::room_section_t::streamers) {
            std::map<std::string, media::streamer_status_t> statuses;
            for (const auto& s : m_app->room().streamers()) {
                media::streamer_status_t st;
                st.m_streamer_id = s.m_id;
                if (s.m_platform == "twitch") {
                    st.m_state = media::streamer_check_state_t::live;
                    st.m_display_name = "Nix";
                    st.m_title = "СМОТРИМ ПЛЕЙ-ОФФ ТУРНИРА | ДЕНЬ 3";
                    st.m_viewers = 38400;
                    st.m_watch_url = s.m_locator;
                } else if (s.m_platform == "youtube") {
                    st.m_state = media::streamer_check_state_t::live;
                    st.m_display_name = "Kuplinov ► Play";
                    st.m_title = "ВЕЧЕРНИЙ СТРИМ — ПРОХОДИМ НОВИНКУ БЕЗ СПОЙЛЕРОВ";
                    st.m_viewers = 14200;
                    st.m_watch_url = "https://www.youtube.com/watch?v=dQw4w9WgXcQ";
                } else if (s.m_channel == "bratishkinoff") {
                    st.m_state = media::streamer_check_state_t::offline;
                    st.m_display_name = "bratishkinoff";
                } else {
                    st.m_state = media::streamer_check_state_t::error;
                    st.m_display_name = "xQc";
                    st.m_error = "Нет ответа от Kick (проверим позже)";
                }
                statuses.emplace(s.m_id, std::move(st));
            }
            m_app->streamers().set_test_statuses(std::move(statuses), now_ms);
            m_main_state.m_section = ui::room_section_t::streamers;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (elapsed > 400) {
            shot(false, "22-streamers.png");
            log::info("selftest", "step 66: streamers section captured");
            t.m_report.push_back("streamers section captured");
            t.m_step = 69;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    }
    case 69:
        if (!m_screenshot_main.empty()) {
            break;
        }
        m_app->streamers().set_test_statuses(std::nullopt);
        m_main_state.m_section = ui::room_section_t::watch;
        t.m_deferred_seeded = false;
        t.m_deferred_progress_cleaned = false;
        t.m_step = 76;
        t.m_step_at_ms = now_ms;
        m_main.m_dirty = true;
        break;
    case 76: {
        if (!t.m_deferred_seeded) {
            t.m_deferred_seeded = true;
            media_item_t v1;
            v1.m_source = "direct";
            v1.m_locator = "https://example.com/tears-of-steel.mp4";
            v1.m_title = "Tears of Steel";
            v1.m_author = "Blender Foundation";
            v1.m_duration = 734.0;
            m_app->room().deferred_add({v1}, {}, v1.m_title, 301.0, 1, false);

            std::vector<media_item_t> pl;
            for (int i = 1; i <= 4; ++i) {
                media_item_t ep;
                ep.m_source = "direct";
                ep.m_locator = std::format("https://example.com/mit-{}.mp4", i);
                ep.m_title = std::format("Лекция {}. Алгоритмы и структуры данных", i + 2);
                ep.m_author = "MIT OpenCourseWare";
                ep.m_duration = 2800.0 + static_cast<double>(i * 120);
                ep.m_group_id = "selftest-pl";
                ep.m_group_title = "MIT 6.006 · Введение в алгоритмы";
                pl.push_back(std::move(ep));
            }
            // Добавляем в «На потом» 2-ю лекцию как одиночное видео с сохранённой позицией и убираем запись,
            // чтобы в локальной таблице прогресса комнаты появилась недосмотренная серия плейлиста.
            media_item_t ep_prog = pl[1];
            ep_prog.m_group_id.clear();
            ep_prog.m_group_title.clear();
            m_app->room().deferred_add({ep_prog}, {}, ep_prog.m_title, 845.0, 1, false);
            m_app->room().deferred_add(pl, "selftest-pl", "MIT 6.006 · Введение в алгоритмы", 0.0, 6, false);
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        const auto& entries = m_app->room().deferred().m_entries;
        if (entries.size() >= 3 && !t.m_deferred_progress_cleaned) {
            for (const auto& e : entries) {
                if (e.m_kind == protocol::deferred_kind_t::video && !e.m_items.empty() &&
                    e.m_items.front().m_locator == "https://example.com/mit-2.mp4") {
                    t.m_deferred_progress_cleaned = true;
                    m_app->room().deferred_remove(e.m_id);
                    break;
                }
            }
        }
        if (!t.m_deferred_progress_cleaned || entries.size() != 2 ||
            !m_app->room().progress_for("direct", "https://example.com/mit-2.mp4")) {
            if (elapsed > 3000) {
                fail("deferred entries did not sync in local room");
            }
            break;
        }
        m_main_state.m_section = ui::room_section_t::watch;
        m_main_state.m_tab = ui::sidebar_tab_t::queue;
        m_main_state.m_queue_view = ui::queue_view_t::deferred;
        for (const auto& e : entries) {
            if (e.m_kind == protocol::deferred_kind_t::playlist) {
                m_main_state.m_expanded_deferred.insert(e.m_id);
            }
        }
        t.m_step = 77;
        t.m_step_at_ms = now_ms;
        m_main.m_dirty = true;
        break;
    }
    case 77: {
        if (!m_screenshot_main.empty()) {
            break;
        }
        if (elapsed > 400) {
            shot(false, "23-deferred.png");
            log::info("selftest", "step 77: deferred list captured");
            t.m_report.push_back("deferred list captured");
            const auto& entries = m_app->room().deferred().m_entries;
            const auto it = std::ranges::find(entries, protocol::deferred_kind_t::playlist,
                                              &protocol::deferred_entry_t::m_kind);
            if (it == entries.end() || it->m_items.empty()) {
                fail("deferred playlist missing before partial take");
                break;
            }
            t.m_deferred_queue_before = m_app->room().room().m_queue.m_items.size();
            m_app->take_deferred(it->m_id, it->m_items.front().m_id, "end");
            t.m_step = 78;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    }
    case 78: {
        if (!m_screenshot_main.empty()) {
            break;
        }
        const auto& qitems = m_app->room().room().m_queue.m_items;
        const auto& entries = m_app->room().deferred().m_entries;
        const auto pl = std::ranges::find(entries, protocol::deferred_kind_t::playlist,
                                          &protocol::deferred_entry_t::m_kind);
        if (qitems.size() == t.m_deferred_queue_before + 1 && pl != entries.end() && pl->m_items.size() == 3 &&
            pl->m_total_items == 6) {
            // Убираем взятое тестовое видео и очищаем полку перед продолжением самотеста.
            m_app->room().queue_remove(qitems.back().m_id);
            m_app->room().deferred_clear();
            m_app->toasts().clear();
            m_main_state.m_expanded_deferred.clear();
            m_main_state.m_queue_view = ui::queue_view_t::queue;
            t.m_step = 24;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (elapsed > 3000) {
            fail("partial take from deferred playlist did not update queue and deferred list");
        }
        break;
    }
    case 61: {
        if (m_app->room().room().m_playback.m_revision != t.m_revision || st.m_load_generation != t.m_generation ||
            m_app->playback().away() || !m_app->broadcast_layout().has_shared()) {
            m_selftest_pointer.reset();
            fail("main frame check changed room playback or the shared tile");
            break;
        }
        const std::string result = selftest_stage_overlay(now_ms);
        if (result == "ok") {
            m_app->set_broadcast_layout_mode(client::broadcast_layout_mode_t::grid);
            t.m_overlay_done = true;
            t.m_step = 28;
            t.m_step_at_ms = now_ms;
            log::info("selftest", "step 61: main frame, streams list and video controls checked; same room session");
            t.m_report.push_back("main frame and video controls checked");
        } else if (!result.empty()) {
            m_selftest_pointer.reset();
            fail("main frame: " + result);
        } else if (elapsed > 60'000) {
            m_selftest_pointer.reset();
            fail("main frame check timed out at its step " + std::to_string(t.m_overlay_step));
        }
        break;
    }
    case 60: {
        // Свободная раскладка: настоящие жесты мышью (указатель самотеста) по плитке общего видео —
        // размер, сдвиг, сетка и обратно, малое окно. Воспроизведение комнаты при этом не меняется.
        const auto media_ok = [&]() -> std::string {
            if (m_app->room().room().m_playback.m_revision != t.m_revision || st.m_load_generation != t.m_generation ||
                m_app->playback().away() || !st.m_video_enabled || !m_video.has_frame() ||
                !m_app->broadcast_layout().has_shared()) {
                return "room playback or the shared tile changed";
            }
            return {};
        };
        const std::string result = selftest_free_layout(now_ms, media_ok);
        if (result == "ok") {
            m_app->set_broadcast_layout_mode(client::broadcast_layout_mode_t::grid);
            t.m_free_done = true;
            t.m_step = 28;
            t.m_step_at_ms = now_ms;
            log::info("selftest", "step 60: free layout moved, resized, restored; same room session");
            t.m_report.push_back("free layout checked");
        } else if (!result.empty()) {
            m_selftest_pointer.reset();
            fail("free layout: " + result);
        } else if (elapsed > 60'000) {
            m_selftest_pointer.reset();
            fail("free layout check timed out at its step " + std::to_string(t.m_free_step));
        }
        break;
    }
    }
}

std::string application_t::selftest_stage_overlay(int64_t now_ms) {
    auto& t = *m_selftest;
    const auto elapsed = now_ms - t.m_overlay_at_ms;
    const auto next = [&](int step = -1) {
        t.m_overlay_step = step >= 0 ? step : t.m_overlay_step + 1;
        t.m_overlay_at_ms = now_ms;
        m_main.m_dirty = true;
    };
    const auto shot = [&](const char* name) {
        std::error_code ec;
        std::filesystem::create_directories(t.m_dir, ec);
        m_screenshot_main = path_to_utf8(t.m_dir / name);
    };
    ImVec2 origin;
    ImVec2 stage;
    const auto tiles = selftest_stage_tiles(origin, stage);
    const auto shared = client::tile_id_t::shared_video();
    const auto overlay = [&]() -> const ui::video_overlay_state_t* {
        const auto it = m_main_state.m_tile_overlays.find(shared);
        return it == m_main_state.m_tile_overlays.end() ? nullptr : &it->second;
    };
    const auto alpha = [&] { return overlay() ? overlay()->m_alpha : -1.0f; };
    const auto focused = [&] { return overlay() && overlay()->m_focused; };
    // Одна плитка в главном кадре — вся сцена, без полосы миниатюр.
    const auto single_main = [&]() -> std::string {
        if (tiles.size() != 1 || !tiles[0].m_main || tiles[0].m_thumb || tiles[0].m_w != stage.x || tiles[0].m_h != stage.y) {
            return std::format("single video does not fill the stage ({} tiles, {:.0f}x{:.0f} on {:.0f}x{:.0f})",
                               tiles.size(), tiles.empty() ? 0.0f : tiles[0].m_w, tiles.empty() ? 0.0f : tiles[0].m_h,
                               stage.x, stage.y);
        }
        return {};
    };
    const auto same_stage = [&](const char* when) -> std::string {
        if (origin.x != t.m_overlay_origin.x || origin.y != t.m_overlay_origin.y || stage.x != t.m_overlay_stage.x ||
            stage.y != t.m_overlay_stage.y) {
            return std::format("{}: the stage moved from {:.0f},{:.0f} {:.0f}x{:.0f} to {:.0f},{:.0f} {:.0f}x{:.0f}", when,
                               t.m_overlay_origin.x, t.m_overlay_origin.y, t.m_overlay_stage.x, t.m_overlay_stage.y,
                               origin.x, origin.y, stage.x, stage.y);
        }
        return single_main();
    };
    const ImVec2 center(origin.x + stage.x * 0.5f, origin.y + stage.y * 0.5f);
    const int64_t idle_ms = static_cast<int64_t>(ui::tok::overlay_idle_seconds * 1000.0f);
    const int64_t hidden_ms = idle_ms + static_cast<int64_t>(ui::tok::overlay_hide_seconds * 1000.0f) + 400;

    switch (t.m_overlay_step) {
    case 0:
        // Главный кадр — та же функция, что у кнопки; указатель вне окна.
        m_app->set_broadcast_layout_mode(client::broadcast_layout_mode_t::focus);
        m_selftest_pointer = selftest_pointer_t{ImVec2(-FLT_MAX, -FLT_MAX), false};
        next();
        return {};
    case 1:
        if (elapsed < 600) {
            return {};
        }
        if (auto why = single_main(); !why.empty()) {
            return why;
        }
        t.m_overlay_origin = origin;
        t.m_overlay_stage = stage;
        m_main_state.m_streams_list_open = true; // та же переменная, что у подсказки пустой сцены
        next();
        return {};
    case 2:
        if (elapsed < 400) {
            return {};
        }
        if (!m_main_state.m_streams_list_visible) {
            return "the streams list did not open";
        }
        if (auto why = same_stage("streams list open"); !why.empty()) {
            return why;
        }
        shot("20-streams-list.png");
        next();
        return {};
    case 3:
        if (!m_screenshot_main.empty()) {
            return {};
        }
        ImGui::SetCurrentContext(m_main.m_session.context());
        ImGui::ClosePopupToLevel(0, false);
        next();
        return {};
    case 4:
        // В покое (указатель вне кадра дольше задержки): управления не видно, только подпись.
        if (elapsed < 400) {
            return {};
        }
        if (m_main_state.m_streams_list_visible) {
            return "the streams list did not close";
        }
        if (auto why = same_stage("streams list closed"); !why.empty()) {
            return why;
        }
        if (alpha() != 0.0f) {
            return std::format("video controls are visible at rest (alpha {:.2f})", alpha());
        }
        shot("21-main-at-rest.png");
        next();
        return {};
    case 5:
        if (!m_screenshot_main.empty()) {
            return {};
        }
        m_selftest_pointer = selftest_pointer_t{ImVec2(center.x - 24, center.y), false};
        next();
        return {};
    case 6:
        if (elapsed > 150) {
            m_selftest_pointer = selftest_pointer_t{center, false}; // движение над кадром
            next();
        }
        return {};
    case 7:
        if (elapsed < 150) {
            return {};
        }
        if (alpha() != 1.0f) {
            return std::format("video controls did not appear on pointer movement (alpha {:.2f})", alpha());
        }
        shot("22-main-controls.png");
        next();
        return {};
    case 8:
        // Указатель покоится над кадром (не над кнопками): управление гаснет после задержки.
        if (elapsed >= idle_ms && alpha() == 0.0f) {
            log::info("selftest", "main frame: controls faded after {} ms of pointer rest", elapsed);
            m_selftest_pointer = selftest_pointer_t{ImVec2(-FLT_MAX, -FLT_MAX), false};
            // Клавиатурная навигация идёт по окну в фокусе — как после щелчка по главному окну.
            ImGui::SetCurrentContext(m_main.m_session.context());
            ImGui::SetWindowFocus("##main");
            next();
            return {};
        }
        if (elapsed < hidden_ms + 2000) {
            return {};
        }
        return std::format("video controls did not fade after {} ms of pointer rest (alpha {:.2f})", elapsed, alpha());
    case 9:
        if (elapsed < 200) {
            return {};
        }
        // Нажатие и отпускание ImGui разбирает по кадру на каждое, а итог Tab применяет кадром позже. При медленных
        // кадрах (виртуальная машина CI) новые Tab копились бы в очереди и уводили фокус с кнопок уже после проверки:
        // следующее нажатие — только когда предыдущее разобрано до конца.
        if (const ImGuiContext& g = *m_main.m_session.context();
            m_selftest_key || !g.InputEventsQueue.empty() || g.NavMoveSubmitted || g.NavMoveScoringItems ||
            g.NavMoveForwardToNextFrame) {
            m_main.m_dirty = true;
            return {};
        }
        // Клавиатура: Tab, пока фокус не дойдёт до кнопок управления кадра (они есть и скрытыми).
        if (focused()) {
            log::info("selftest", "main frame: controls focused after {} Tab presses", t.m_overlay_tabs);
            next();
            return {};
        }
        if (t.m_overlay_tabs >= 120) {
            return "video controls are not reachable with Tab";
        }
        ++t.m_overlay_tabs;
        m_selftest_key = ImGuiKey_Tab;
        t.m_overlay_at_ms = now_ms - 140; // следующий Tab — через кадр-другой
        m_main.m_dirty = true;
        return {};
    case 10:
        // Фокус на кнопке держит управление видимым и после задержки покоя.
        if (elapsed < hidden_ms) {
            return {};
        }
        if (!focused() || alpha() != 1.0f) {
            return std::format("video controls with keyboard focus faded (focused {}, alpha {:.2f})", focused(), alpha());
        }
        shot("23-main-keyboard.png");
        next();
        return {};
    case 11:
        if (!m_screenshot_main.empty()) {
            return {};
        }
        ImGui::SetCurrentContext(m_main.m_session.context());
        ImGui::SetWindowFocus(nullptr); // фокус ушёл из окна
        m_main.m_dirty = true;
        next();
        return {};
    case 12:
        if (!focused() && alpha() == 0.0f) {
            m_selftest_pointer.reset();
            return "ok";
        }
        if (elapsed < hidden_ms + 2000) {
            return {};
        }
        return std::format("video controls stayed after focus left (focused {}, alpha {:.2f})", focused(), alpha());
    default: return "unknown step";
    }
}

// Снимки проверки свободной раскладки: обычный самотест (одна плитка общего видео) и самотест на три клиента.
const char* names_free(bool multi, int i) {
    static constexpr const char* k_single[] = {"24-free-layout.png", "25-free-grid.png", "26-free-restored.png",
                                               "27-free-small.png"};
    static constexpr const char* k_multi[] = {"50-free-layout.png", "51-free-grid.png", "52-free-restored.png",
                                              "53-free-small.png"};
    return multi ? k_multi[i] : k_single[i];
}

bool application_t::selftest_gesture(ImVec2 from, ImVec2 to) {
    auto& t = *m_selftest;
    constexpr int k_moves = 8;
    const int phase = t.m_gesture_phase++;
    m_main.m_dirty = true;
    if (phase == 0) {
        m_selftest_pointer = selftest_pointer_t{from, false}; // наведение: окно под указателем известно
    } else if (phase <= 1 + k_moves) {
        const float k = static_cast<float>(phase - 1) / k_moves;
        m_selftest_pointer = selftest_pointer_t{ImVec2(from.x + (to.x - from.x) * k, from.y + (to.y - from.y) * k), true};
    } else if (phase == 2 + k_moves) {
        m_selftest_pointer = selftest_pointer_t{to, false};
    } else if (phase == 3 + k_moves) {
        m_selftest_pointer = selftest_pointer_t{ImVec2(-FLT_MAX, -FLT_MAX), false}; // указатель ушёл: без подсказок на снимке
    } else {
        m_selftest_pointer.reset();
        t.m_gesture_phase = 0;
        return true;
    }
    return false;
}

std::vector<client::broadcast_tile_t> application_t::selftest_stage_tiles(ImVec2& origin, ImVec2& size) {
    ImGui::SetCurrentContext(m_main.m_session.context());
    for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (w->Active && std::string_view(w->Name).find("##streams_stage") != std::string_view::npos) {
            origin = w->Pos;
            size = w->Size;
            return client::broadcast_tiles(m_app->broadcast_layout(), size.x, size.y, ui::broadcast_tile_metrics());
        }
    }
    return {};
}

std::string application_t::selftest_free_layout(int64_t now_ms, const std::function<std::string()>& media_ok) {
    auto& t = *m_selftest;
    auto& layout = m_app->broadcast_layout();
    const bool multi = t.m_live_role.starts_with("multi-");
    const auto elapsed = now_ms - t.m_free_at_ms;
    const auto next = [&](int step = -1) {
        t.m_free_step = step >= 0 ? step : t.m_free_step + 1;
        t.m_free_at_ms = now_ms;
        m_main.m_dirty = true;
    };
    const auto shot = [&](const char* name) {
        std::error_code ec;
        std::filesystem::create_directories(t.m_dir, ec);
        m_screenshot_main = path_to_utf8(t.m_dir / name);
    };
    const auto metrics = ui::broadcast_tile_metrics();
    ImVec2 origin;
    ImVec2 stage;
    const auto tiles = selftest_stage_tiles(origin, stage);
    const auto find = [&](client::tile_id_t id) -> const client::broadcast_tile_t* {
        const auto it = std::ranges::find(tiles, id, &client::broadcast_tile_t::m_id);
        return it == tiles.end() ? nullptr : &*it;
    };
    // Плитка, которую двигают (первый эфир, иначе общее видео), и плитка, у которой меняют размер
    // (общее видео, иначе та же).
    const auto mover = [&] {
        for (const auto& id : layout.m_order) {
            if (!id.is_shared()) {
                return id;
            }
        }
        return layout.m_order.front();
    };
    const auto sizer = [&] { return layout.has_shared() ? client::tile_id_t::shared_video() : mover(); };
    const auto close_px = [](float a, float b) { return std::abs(a - b) <= 2.0f; };
    const auto stored_px = [&](client::tile_id_t id) {
        const auto& r = layout.free_place(id)->m_rect;
        return ImVec4(r.m_x * stage.x, r.m_y * stage.y, r.m_w * stage.x, r.m_h * stage.y);
    };
    // Все плитки на сцене, у каждой заголовок открыт на всю высоту (как в client_tests, с шагом в пиксель).
    const auto usable = [&]() -> std::string {
        if (tiles.size() != layout.m_order.size() || tiles.empty()) {
            return std::format("free layout shows {} of {} tiles", tiles.size(), layout.m_order.size());
        }
        for (size_t i = 0; i < tiles.size(); ++i) {
            const auto& b = tiles[i];
            if (b.m_x < 0 || b.m_y < 0 || b.m_x + b.m_w > stage.x + 0.5f || b.m_y + b.m_h > stage.y + 0.5f) {
                return std::format("tile {} is outside the stage {:.0f}x{:.0f}", i, stage.x, stage.y);
            }
            const float bottom = b.m_y + metrics.m_header;
            float run = 0;
            float best = 0;
            for (float x = b.m_x; x < b.m_x + b.m_w; x += 1.0f) {
                bool covered = false;
                for (size_t j = i + 1; j < tiles.size(); ++j) {
                    const auto& o = tiles[j];
                    covered = covered || (x >= o.m_x && x < o.m_x + o.m_w && o.m_y < bottom && o.m_y + o.m_h > b.m_y);
                }
                run = covered ? 0 : run + 1;
                best = std::max(best, run);
            }
            if (best < std::min(metrics.m_grab, b.m_w) - 1) {
                return std::format("tile {} header is covered ({:.0f} px visible)", i, best);
            }
        }
        return media_ok();
    };
    const auto grab_point = [&](const client::broadcast_tile_t& b) {
        return ImVec2(origin.x + b.m_x + ui::scaled(ui::tok::space_lg), origin.y + b.m_y + metrics.m_header * 0.5f);
    };
    const auto handle_point = [&](const client::broadcast_tile_t& b) {
        const float inset = ui::scaled(ui::tok::space_sm) + ui::scaled(ui::tok::tile_resize_handle) * 0.5f;
        return ImVec2(origin.x + b.m_x + b.m_w - inset, origin.y + b.m_y + b.m_h - inset);
    };
    // Видимая точка верхней полосы вне кнопок (там, где плитку можно взять), nullopt — полоса закрыта. В
    // свободной раскладке у полосы две кнопки справа: звук и «в отдельное окно» (у общего видео — «убрать»).
    const auto visible_grab = [&](client::tile_id_t id) -> std::optional<ImVec2> {
        const auto it = std::ranges::find(tiles, id, &client::broadcast_tile_t::m_id);
        const float line = it->m_y + metrics.m_header * 0.5f;
        const float title_w = it->m_w - (ui::scaled(ui::tok::control_h) + ui::scaled(ui::tok::space_xs)) * 2 -
                              ui::scaled(ui::tok::space_sm) * 2;
        for (float x = it->m_x + ui::scaled(ui::tok::space_sm); x < it->m_x + title_w; x += 4.0f) {
            const bool covered = std::any_of(std::next(it), tiles.end(), [&](const auto& o) {
                return x >= o.m_x && x < o.m_x + o.m_w && o.m_y < it->m_y + metrics.m_header && o.m_y + o.m_h > it->m_y;
            });
            if (!covered) {
                return ImVec2(origin.x + x, origin.y + line);
            }
        }
        return std::nullopt;
    };
    // Плитка не сверху — сначала щелчок по видимой части верхней полосы (как сделал бы пользователь), потом
    // жест. true — щелчок назначен.
    const auto raise_first = [&](client::tile_id_t id) -> std::optional<std::string> {
        if (tiles.back().m_id == id) {
            return std::nullopt;
        }
        const auto point = visible_grab(id);
        if (!point) {
            return std::string("tile header is not reachable to raise it");
        }
        t.m_gesture_from = *point;
        t.m_gesture_to = *point;
        t.m_free_return = t.m_free_step;
        next(20);
        return std::string();
    };
    // Сдвинуть плитку за заголовок на delta: ожидаемое место — в пределах сцены.
    const auto prepare_move = [&](client::tile_id_t id, ImVec2 delta) {
        const auto* b = find(id);
        t.m_gesture_from = grab_point(*b);
        t.m_gesture_to = ImVec2(t.m_gesture_from.x + delta.x, t.m_gesture_from.y + delta.y);
        t.m_free_expect_pos = ImVec2(std::clamp(b->m_x + delta.x, 0.0f, std::max(0.0f, stage.x - b->m_w)),
                                     std::clamp(b->m_y + delta.y, 0.0f, std::max(0.0f, stage.y - b->m_h)));
        t.m_free_expect_size = ImVec2(b->m_w, b->m_h);
    };
    const auto check_place = [&](client::tile_id_t id, const char* what) -> std::string {
        const ImVec4 r = stored_px(id);
        if (!close_px(r.x, t.m_free_expect_pos.x) || !close_px(r.y, t.m_free_expect_pos.y) || !close_px(r.z, t.m_free_expect_size.x) ||
            !close_px(r.w, t.m_free_expect_size.y)) {
            return std::format("{}: tile at {:.0f},{:.0f} {:.0f}x{:.0f}, expected {:.0f},{:.0f} {:.0f}x{:.0f}", what, r.x,
                               r.y, r.z, r.w, t.m_free_expect_pos.x, t.m_free_expect_pos.y, t.m_free_expect_size.x,
                               t.m_free_expect_size.y);
        }
        // Место сохранено в настройках по слоту плитки.
        const auto& places = m_app->settings().m_broadcast_places;
        const auto& slot = layout.free_place(id)->m_slot;
        const auto saved = std::ranges::find(places, slot, &config::tile_place_t::m_slot);
        const auto& rect = layout.free_place(id)->m_rect;
        if (saved == places.end() || saved->m_x != rect.m_x || saved->m_w != rect.m_w || m_app->settings().m_broadcast_layout != "free") {
            return std::format("{}: place of slot {} is not saved in settings", what, slot);
        }
        return usable();
    };
    const auto remember_shown = [&] {
        t.m_free_before.clear();
        t.m_free_shown.clear();
        for (const auto& tile : tiles) {
            t.m_free_before[tile.m_id] = layout.free_place(tile.m_id)->m_rect;
            t.m_free_shown[tile.m_id] = ImVec4(tile.m_x, tile.m_y, tile.m_w, tile.m_h);
        }
    };

    switch (t.m_free_step) {
    case 0:
        m_app->set_broadcast_layout_mode(client::broadcast_layout_mode_t::free); // та же функция, что у кнопки
        next();
        return {};
    case 1:
        if (elapsed < 800) {
            return {};
        }
        if (auto why = usable(); !why.empty()) {
            return "entering free layout: " + why;
        }
        remember_shown();
        next(30);
        return {};
    case 30: {
        if (elapsed < 400) {
            return {};
        }
        if (auto r = raise_first(sizer())) {
            return *r;
        }
        // Изменить размер ручкой в углу кадра: к левому верхнему углу на 40 % ширины и 35 % высоты.
        const auto* b = find(sizer());
        const float min_w = std::min(metrics.m_min_w, stage.x);
        const float min_h = std::min(metrics.m_min_h, stage.y);
        t.m_gesture_from = handle_point(*b);
        t.m_gesture_to = ImVec2(t.m_gesture_from.x - b->m_w * 0.4f, t.m_gesture_from.y - b->m_h * 0.35f);
        t.m_free_expect_size = ImVec2(std::clamp(b->m_w * 0.6f, min_w, std::max(min_w, stage.x - b->m_x)),
                                      std::clamp(b->m_h * 0.65f, min_h, std::max(min_h, stage.y - b->m_y)));
        // Минимальный размер у края сцены: плитка сдвигается внутрь, чтобы остаться на сцене.
        t.m_free_expect_pos = ImVec2(std::min(b->m_x, stage.x - t.m_free_expect_size.x),
                                     std::min(b->m_y, stage.y - t.m_free_expect_size.y));
        log::info("selftest", "free layout: {} tiles on stage {:.0f}x{:.0f}, resizing {:.0f}x{:.0f}", tiles.size(),
                  stage.x, stage.y, b->m_w, b->m_h);
        next(2);
        return {};
    }
    case 20:
        if (selftest_gesture(t.m_gesture_from, t.m_gesture_to)) {
            next(21);
        }
        return {};
    case 21:
        if (elapsed > 400) {
            next(t.m_free_return);
        }
        return {};
    case 2:
    case 4:
    case 12:
        if (selftest_gesture(t.m_gesture_from, t.m_gesture_to)) {
            next();
        }
        return {};
    case 3: {
        if (elapsed < 500) {
            return {};
        }
        if (auto why = check_place(sizer(), "resize"); !why.empty()) {
            return why;
        }
        for (const auto& [id, rect] : t.m_free_before) {
            if (id != sizer() && layout.free_place(id)->m_rect != rect) {
                return "resizing one tile moved another";
            }
        }
        log::info("selftest", "free layout: resized to {:.0f}x{:.0f}", t.m_free_expect_size.x, t.m_free_expect_size.y);
        remember_shown();
        next(31);
        return {};
    }
    case 31:
        if (auto r = raise_first(mover())) {
            return *r;
        }
        prepare_move(mover(), ImVec2(stage.x * 0.2f, stage.y * 0.15f));
        next(4);
        return {};
    case 5: {
        if (elapsed < 500) {
            return {};
        }
        if (auto why = check_place(mover(), "move"); !why.empty()) {
            return why;
        }
        for (const auto& [id, rect] : t.m_free_before) {
            if (id != mover() && layout.free_place(id)->m_rect != rect) {
                return "moving one tile moved the stored place of another";
            }
        }
        log::info("selftest", "free layout: moved to {:.0f},{:.0f}", t.m_free_expect_pos.x, t.m_free_expect_pos.y);
        shot(names_free(multi, 0));
        next();
        return {};
    }
    case 6:
        if (!m_screenshot_main.empty()) {
            return {}; // снимок делается при отрисовке
        }
        remember_shown();
        m_app->set_broadcast_layout_mode(client::broadcast_layout_mode_t::grid);
        next();
        return {};
    case 7: {
        if (elapsed < 800) {
            return {};
        }
        // Сетка: плитки рядом, свободные места не тронуты.
        const auto grid = client::broadcast_tiles(layout, stage.x, stage.y, metrics);
        if (grid.size() != tiles.size()) {
            return "grid lost a tile";
        }
        for (size_t i = 0; i < grid.size(); ++i) {
            if (grid[i].m_id != tiles[i].m_id || !close_px(grid[i].m_x, tiles[i].m_x) || !close_px(grid[i].m_w, tiles[i].m_w)) {
                return "grid layout is not drawn after free layout";
            }
        }
        for (const auto& [id, rect] : t.m_free_before) {
            if (!layout.free_place(id) || layout.free_place(id)->m_rect != rect) {
                return "grid layout changed a stored free place";
            }
        }
        if (auto why = media_ok(); !why.empty()) {
            return "grid: " + why;
        }
        shot(names_free(multi, 1));
        next();
        return {};
    }
    case 8:
        if (!m_screenshot_main.empty()) {
            return {};
        }
        m_app->set_broadcast_layout_mode(client::broadcast_layout_mode_t::free);
        next();
        return {};
    case 9: {
        if (elapsed < 800) {
            return {};
        }
        // Обратно в свободную раскладку: те же плитки (те же id) на тех же местах.
        for (const auto& [id, shown] : t.m_free_shown) {
            const auto* b = find(id);
            if (!b || !close_px(b->m_x, shown.x) || !close_px(b->m_y, shown.y) || !close_px(b->m_w, shown.z) || !close_px(b->m_h, shown.w)) {
                return "free layout was not restored after grid";
            }
            if (layout.free_place(id)->m_rect != t.m_free_before[id]) {
                return "stored free place changed after grid";
            }
        }
        if (auto why = usable(); !why.empty()) {
            return "restored: " + why;
        }
        log::info("selftest", "free layout: restored after grid, same tiles and places");
        shot(names_free(multi, 2));
        next();
        return {};
    }
    case 10: {
        if (!m_screenshot_main.empty()) {
            return {};
        }
        // Уменьшить окно до минимума и сдвинуть плитку там; затем вернуть размер окна.
        if (multi || t.m_size_override) {
            return "ok";
        }
        SDL_GetWindowSize(m_main.m_window, &t.m_window_w, &t.m_window_h);
        SDL_SetWindowSize(m_main.m_window, 760, 480);
        next();
        return {};
    }
    case 11: {
        if (elapsed < 1500) {
            return {};
        }
        int w = 0;
        int h = 0;
        SDL_GetWindowSize(m_main.m_window, &w, &h);
        if (w > 800 || h > 520) {
            log::info("selftest", "window did not shrink ({}x{}), small-window free layout check skipped", w, h);
            SDL_SetWindowSize(m_main.m_window, t.m_window_w, t.m_window_h);
            next(14);
            return {};
        }
        if (auto why = usable(); !why.empty()) {
            return std::format("small window {}x{}: {}", w, h, why);
        }
        log::info("selftest", "free layout: window {}x{}, stage {:.0f}x{:.0f}, moving the tile", w, h, stage.x, stage.y);
        next(32);
        return {};
    }
    case 32:
        if (auto r = raise_first(mover())) {
            return *r;
        }
        prepare_move(mover(), ImVec2(-stage.x * 0.15f, -stage.y * 0.1f));
        next(12);
        return {};
    case 13: {
        if (elapsed < 500) {
            return {};
        }
        if (auto why = check_place(mover(), "move in a small window"); !why.empty()) {
            return why;
        }
        remember_shown();
        shot(names_free(multi, 3));
        next();
        return {};
    }
    case 14:
        if (!m_screenshot_main.empty()) {
            return {};
        }
        if (t.m_window_w > 0) {
            SDL_SetWindowSize(m_main.m_window, t.m_window_w, t.m_window_h);
        }
        next();
        return {};
    case 15: {
        if (elapsed < 1500) {
            return {};
        }
        // Окно снова большое: плитки там, куда их поставили (те же доли сцены).
        for (const auto& tile : tiles) {
            const ImVec4 r = stored_px(tile.m_id);
            if (!close_px(tile.m_x, r.x) || !close_px(tile.m_y, r.y) || !close_px(tile.m_w, r.z) || !close_px(tile.m_h, r.w)) {
                return "tile is not at its stored place after the window grew back";
            }
        }
        if (auto why = usable(); !why.empty()) {
            return "window restored: " + why;
        }
        return "ok";
    }
    default: break;
    }
    return {};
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
        ImGui::SetCurrentContext(m_main.m_session.context());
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
                if (const char* fps = std::getenv("PSHONHUB_SELFTEST_LIVE_FPS")) {
                    options.m_fps = std::strtod(fps, nullptr);
                }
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
                next("streaming captured");
            }
            break;
        case 6:
            if (m_screenshot_main.empty()) {
                m_app->add_own_stream_tile();
                next("opening own preview tile");
            }
            break;
        case 7:
            if (m_main_state.m_own_preview_frame.m_valid && elapsed > 500) {
                shot("22-own-preview-tile.png");
                next("own preview tile captured");
            } else if (elapsed > 10'000) {
                fail("own stream preview frame did not arrive");
            }
            break;
        case 8:
            if (m_screenshot_main.empty()) {
                // Проверка PiP для общего видео рядом со своим эфиром: главное окно остаётся видимым.
                m_app->add_shared_tile();
                open_pip();
                if (!m_main.visible()) {
                    fail("main window was hidden when opening PiP alongside own stream");
                    break;
                }
                next("PiP opened without hiding main");
            }
            break;
        case 9:
            if (elapsed > 500) {
                shot("22a-shared-pip-in-streams.png");
                next("shared PiP in streams captured");
            }
            break;
        case 10:
            if (m_screenshot_main.empty()) {
                close_pip();
                m_app->remove_shared_tile();
                m_main_state.m_live_advanced = true;
                m_main_state.m_live_open = true;
                next("opening live params dialog");
            }
            break;
        case 11:
            if (m_main_state.m_live_dialog_visible && m_main_state.m_own_preview_frame.m_valid && elapsed > 500) {
                shot("22b-live-dialog-running.png");
                next("live params dialog captured");
            } else if (elapsed > 10'000) {
                fail("live dialog did not open while streaming");
            }
            break;
        case 12:
            if (m_screenshot_main.empty()) {
                close_popups();
                m_app->remove_own_stream_tile();
                next("waiting for a viewer");
            }
            break;
        case 13:
            if (const auto* s = room.stream(t.m_stream_id); s && !s->m_viewers.empty()) {
                // Заглушку своего эфира в общем плеере снимаем в разделе «Смотреть вместе».
                m_main_state.m_section = ui::room_section_t::watch;
                next("viewer joined");
            } else if (elapsed > 120'000) {
                fail("no viewer within 120 s");
            }
            break;
        case 14: {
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
        case 15: {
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
        case 16:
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
    // Эфир, открытый у себя, — плитка раздела «Эфиры» со своим плеером.
    const auto tile = [&]() { return m_app->broadcasts().find_stream(t.m_stream_id); };
    const auto tile_playing = [&] {
        const auto* w = tile();
        return w && w->player() && w->phase() == client::broadcast_phase_t::playing && w->player()->status().m_width > 0;
    };
    const auto tile_text = [&] {
        const auto* w = tile();
        return w ? w->state_text() : std::string("плитки нет");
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
            if (m_app->watching_broadcasts() || diag() || room.room().m_playback.m_revision != t.m_revision ||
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
        // Плашка диагностики может закрыть окно испытательного изображения, по которому проверяются
        // снимки 31 и 33: на время этих снимков она скрыта.
        m_app->settings().m_show_diagnostics = false;
        next("watching here by stream id");
        break;
    case 5:
        if (tile_playing()) {
            const auto& ts = tile()->player()->status();
            next(std::format("first frame after {} ms, {}x{}, hwdec={}", elapsed, ts.m_width, ts.m_height,
                             ts.m_hwdec.empty() ? "-" : ts.m_hwdec));
        } else if (elapsed > 30'000) {
            fail("stream did not start playing: " + tile_text());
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
            if (!d || t.m_latencies.size() < 10 || !tile() || !tile()->player()) {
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
            const char* max_latency = std::getenv("PSHONHUB_LIVE_MAX_LATENCY_MS");
            const double latency_limit = max_latency ? std::strtod(max_latency, nullptr) : 400.0;
            if (fps < expected * 0.8) {
                fail(std::format("only {:.1f} frames per second received", fps));
            } else if (p50 > latency_limit) {
                fail(std::format("latency too high: p50 {:.0f} ms (limit {:.0f})", p50, latency_limit));
            } else if (std::getenv("PSHONHUB_SELFTEST_EXPECT_RELAY") && d->m_stats.m_peer.m_route != live::route_t::relay) {
                fail("expected a relayed ICE route");
            } else {
                const auto& peer = d->m_stats.m_peer;
                log::info("selftest", "ICE route {} ({}/{})", live::to_string(peer.m_route),
                          peer.m_local_type, peer.m_remote_type);
                const auto& ts = tile()->player()->status();
                next(std::format("{} via {}, {:.1f} fps received, player latency p50 {:.0f} ms p95 {:.0f} ms (estimate), "
                                 "mpv decoder {}",
                                 d->m_stats.m_remote.m_codec, d->m_stats.m_remote.m_encoder, fps, p50, p95,
                                 ts.m_hwdec.empty() ? "-" : ts.m_hwdec));
            }
        }
        break;
    }
    case 7:
        // Плитка не видна (другой раздел): после задержки её видео выключается, звук остаётся, а автор
        // перестаёт присылать видео. Плеер комнаты стоит: участник для комнаты «отошёл».
        m_app->settings().m_show_diagnostics = true;
        m_main_state.m_section = ui::room_section_t::watch;
        if (const auto d = diag()) {
            t.m_frames = d->m_stats.m_video.m_frames;
        }
        next("tile hidden");
        break;
    case 8:
        if (elapsed > 1500 && elapsed < 1600) {
            shot("35-away-placeholder.png");
        }
        if (elapsed > 12'000) {
            const auto d = diag();
            const auto* w = tile();
            if (!d || !w || !w->player()) {
                fail("watch disappeared while hidden");
                break;
            }
            // За первую секунду (и задержку выключения) могли дойти кадры, отправленные до переключения.
            const uint64_t frames = d->m_stats.m_video.m_frames;
            if (frames > t.m_frames + 90) {
                fail(std::format("video kept arriving for a hidden tile ({} frames)", frames - t.m_frames));
                break;
            }
            if (w->player()->status().m_video_enabled) {
                fail("video decoding stayed enabled for a hidden tile");
                break;
            }
            if (!m_app->playback().away() || st.m_has_media) {
                fail("room playback was not suspended while watching here");
                break;
            }
            m_main_state.m_section = ui::room_section_t::streams;
            const uint64_t after = frames - t.m_frames;
            t.m_frames = frames;
            next(std::format("hidden tile: {} video frames after switching, decoder off, room away", after));
        }
        break;
    case 9:
        if (const auto d = diag(); d && d->m_stats.m_video.m_frames > t.m_frames + 60 && tile_playing() &&
                                   tile()->player()->status().m_video_enabled && elapsed > 1500) {
            next("video is back");
        } else if (elapsed > 10'000) {
            fail("video did not come back for the visible tile");
        }
        break;
    case 10:
        if (!m_app->run_stream_action(client::stream_action_t::stop_watching, t.m_stream_id)) {
            fail("stop watching is not available while watching here");
            break;
        }
        next("returning to the room");
        break;
    case 11: {
        // Очередь комнаты пуста: возврат — это закрытие плитки, плеер комнаты без эфира, «Смотреть у себя» снова доступно.
        if (!m_app->watching_broadcasts() && !m_app->playback().away() && !st.m_has_media && !diag() &&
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
        if (item && item->m_source == "live" && !m_app->watching_broadcasts() && st.m_started && st.m_width > 0 &&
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
        if (const auto d = diag(); d && d->m_stats.m_video.m_frames > 20 && tile_playing()) {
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
            fail("stream did not play after reconnect: " + tile_text());
        }
        break;
    case 19:
        if (elapsed > 1000) {
            room.leave_room();
            next("left the room");
        }
        break;
    case 20:
        // Выход из комнаты отпускает просмотр: плитки нет, сервер убирает зрителя.
        if (room.streams().empty() && !m_app->watching_broadcasts() && elapsed > 1500) {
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

// Самотест на три клиента: «multi-a» и «multi-b» ведут эфиры и смотрят друг друга, «multi-watch»
// смотрит оба сразу. Клиенты согласуют шаги через список эфиров комнаты и файлы-метки в каталоге
// снимков: зритель пишет «multi-end-a» (автору А пора завершить эфир) и «multi-done».
void application_t::selftest_multi_step(int64_t now_ms) {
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
    const auto marker = [&](const char* name) {
        std::error_code ec;
        return std::filesystem::is_regular_file(t.m_dir / name, ec);
    };
    const auto put_marker = [&](const char* name) { std::ofstream(t.m_dir / name) << t.m_live_role << "\n"; };
    // Снимок отдельного окна эфира (делается при его следующем кадре).
    const auto shot_window = [&](uint64_t watch, const char* name) {
        const auto it = m_detached.find(watch);
        if (it == m_detached.end()) {
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(t.m_dir, ec);
        it->second.m_screenshot = path_to_utf8(t.m_dir / name);
        it->second.m_win.m_dirty = true;
        return true;
    };
    const auto window_shown = [&](uint64_t watch) {
        const auto it = m_detached.find(watch);
        return it != m_detached.end() && it->second.m_win.visible() && it->second.m_request &&
               it->second.m_state.m_frame.m_valid;
    };
    const auto window_text = [&](uint64_t watch) {
        const auto it = m_detached.find(watch);
        if (it == m_detached.end()) {
            return std::string("no window");
        }
        SDL_Window* w = it->second.m_win.m_window;
        int x = 0;
        int y = 0;
        int pw = 0;
        int ph = 0;
        SDL_GetWindowPosition(w, &x, &y);
        SDL_GetWindowSizeInPixels(w, &pw, &ph);
        return std::format("window {} at {},{} {}x{} px, display {} (scale {:.2f}, density {:.2f}), on top {}",
                           SDL_GetWindowID(w), x, y, pw, ph, SDL_GetDisplayForWindow(w), SDL_GetWindowDisplayScale(w),
                           SDL_GetWindowPixelDensity(w), platform::window_on_top(w));
    };
    constexpr std::string_view k_room = "Самотест эфиров";
    constexpr int64_t k_wait_ms = 150'000;
#if !PH_HAVE_LIVE
    (void)elapsed;
    (void)next;
    (void)shot;
    (void)marker;
    (void)put_marker;
    (void)k_room;
    if (t.m_step < 100) {
        fail("this build has no live streaming");
    }
#else
    auto* live = m_app->live();
    auto& room = m_app->room();
    auto& broadcasts = m_app->broadcasts();
    if (t.m_server.empty() || !live) {
        fail("--selftest-server is required");
    }
    const auto frames_of = [&](const std::string& stream) -> uint64_t {
        for (const auto& d : live->watch_diagnostics()) {
            if (d.m_stream == stream) {
                return d.m_stats.m_video.m_frames;
            }
        }
        return 0;
    };
    const auto playing = [&](uint64_t id) {
        const auto* w = broadcasts.find(id);
        return w && w->player() && w->phase() == client::broadcast_phase_t::playing && w->player()->status().m_width > 0;
    };
    const auto load_of = [&](uint64_t id) -> uint64_t {
        const auto* w = broadcasts.find(id);
        return w && w->player() ? w->player()->status().m_load_generation : 0;
    };
    const auto restarts_of = [&](const std::string& stream) -> uint64_t {
        for (const auto& d : live->watch_diagnostics()) {
            if (d.m_stream == stream) {
                return d.m_latency_restarts;
            }
        }
        return 0;
    };
    // Загрузки плеера просмотра после load_before, которые не объясняет регулятор задержки (он сам
    // перезапускает отстающий поток с опорного кадра — та же подписка, это не следствие переноса окна).
    const auto extra_loads = [&](uint64_t id, const std::string& stream, uint64_t load_before, uint64_t restarts_before) {
        return static_cast<int64_t>(load_of(id) - load_before) - static_cast<int64_t>(restarts_of(stream) - restarts_before);
    };
    // Сторож задержки переоткрыл поток после базовой точки: пока плеер ждёт опорного кадра, эфир не
    // играет и кадров мало — это не сбой проверяемого шага, шаг ждёт (в пределах своего тайм-аута).
    // Счётчик перезапусков растёт раньше загрузки плеера, поэтому до опорного кадра extra_loads < 0;
    // сбой проверяемого шага — только лишняя загрузка (extra_loads > 0).
    const auto restarted = [&](const std::string& stream, uint64_t restarts_before) {
        return restarts_of(stream) != restarts_before;
    };
    // Перезапуск регулятора загружает плеер не сразу, а когда придёт опорный кадр. Базовую точку берём,
    // когда загрузки и перезапуски обоих просмотров не менялись 1,5 с: иначе загрузка от перезапуска
    // до неё попала бы в проверку после неё.
    const auto settled = [&] {
        const uint64_t key = load_of(t.m_watch_a) * 1'000'003 + load_of(t.m_watch_b) * 10'007 +
                             restarts_of(t.m_stream_a) * 101 + restarts_of(t.m_stream_b);
        if (key != t.m_settle_key || t.m_settle_since_ms == 0) {
            t.m_settle_key = key;
            t.m_settle_since_ms = now_ms;
            return false;
        }
        if (now_ms - t.m_settle_since_ms < 1500) {
            return false;
        }
        t.m_settle_since_ms = 0;
        return true;
    };
    const auto foreign_stream = [&]() -> const protocol::stream_info_t* {
        for (const auto& s : room.streams()) {
            if (s.m_owner != room.member_id()) {
                return &s;
            }
        }
        return nullptr;
    };
    const auto start_stream = [&](const char* name) {
        auto options = ui::live_options_from_settings(*m_app, m_main_state, nullptr);
        options.m_source_id = "test:idle";
        if (const char* fps = std::getenv("PSHONHUB_SELFTEST_LIVE_FPS")) {
            options.m_fps = std::strtod(fps, nullptr);
        }
        options.m_name = name;
        live->start(options);
    };
    const auto join_room = [&] {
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
        if (elapsed > k_wait_ms) {
            fail("room not found");
        }
    };
    const auto finish = [&] {
        log::info("selftest", "{}", t.m_failed ? "RESULT: FAILED" : "RESULT: OK");
        m_exit_code = t.m_failed ? 1 : 0;
        m_running = false;
    };
    const auto& st = m_app->player().status();
    if (t.m_step == 0) {
        // Общее видео комнаты: ссылка на ролик, который раздаёт scripts/selftest-live.py. Нет ссылки
        // (нет ffmpeg) — шаги с общим видео пропускаются.
        const char* shared = std::getenv("PSHONHUB_SELFTEST_SHARED_URL");
        t.m_shared_url = shared ? shared : "";
    }
    const bool with_shared = !t.m_shared_url.empty();
    // Замеры отправки своего эфира: исходящий поток, захват, кодирование, пропущенные кадры.
    const auto log_sender = [&](const char* when) {
        const auto& ss = live->sender_stats();
        std::string groups;
        for (const auto& g : ss.m_groups) {
            groups += std::format(" [{} {} {}x{} {:.1f} fps, actual {} kbit/s, dropped {}, viewers {}]",
                                  live::display_name(g.m_codec), g.m_encoder_label, g.m_width, g.m_height,
                                  g.m_encoded_fps, g.m_actual_bps / 1000, g.m_dropped_frames, g.m_viewers);
        }
        log::info("selftest", "live {} sender {}: outgoing {} kbit/s (audio {} kbit/s), capture {}x{} {:.1f} fps{}",
                  t.m_live_role, when, ss.m_outgoing_bps / 1000, ss.m_audio_bps / 1000, ss.m_capture_width,
                  ss.m_capture_height, ss.m_capture_fps, groups);
    };
    // Замеры приёма эфиров у зрителя: поток, кадры, потери, переподключения; пропущенные кадры плееров.
    const auto log_receivers = [&](const char* when) {
        for (const auto& d : live->watch_diagnostics()) {
            const auto& rs = d.m_stats;
            const auto* w = broadcasts.find_stream(d.m_stream);
            log::info("selftest",
                      "live {} receive {} {}: {} kbit/s, {:.1f} fps, {}x{}, loss {:.2f}%, lost {} recovered {}, resyncs {}, "
                      "latency {:.0f} ms, player dropped {}",
                      t.m_live_role, when, d.m_stream, rs.m_receive_bps / 1000, rs.m_received_fps, rs.m_remote.m_width,
                      rs.m_remote.m_height, rs.m_loss * 100, rs.m_video.m_lost, rs.m_video.m_recovered, rs.m_resyncs,
                      d.m_latency_ms, w && w->player() ? w->player()->status().m_dropped_frames : -1);
        }
        log::info("selftest", "live {} room player {}: {}x{}, dropped {}", t.m_live_role, when, st.m_width, st.m_height,
                  st.m_dropped_frames);
    };
    // Состояние плеера комнаты для журнала: поколение загрузки, позиция, пауза, видео, звук, расхождение.
    const auto room_state = [&] {
        return std::format("room load {}, pos {:.2f}, paused {}, video {}, muted {}, drift {:.3f} s, away {}",
                           st.m_load_generation, st.position_now(time::steady_us()), st.m_paused, st.m_video_enabled,
                           st.m_muted, m_app->playback().diagnostics().m_drift, m_app->playback().away());
    };

    if (t.m_live_role == "multi-a" || t.m_live_role == "multi-b") {
        const bool a = t.m_live_role == "multi-a";
        switch (t.m_step) {
        case 0:
            m_app->connect_server(t.m_server);
            m_app->settings().m_show_diagnostics = false;
            if (a) {
                client::create_room_options_t options;
                options.m_name = std::string(k_room);
                options.m_visibility = protocol::visibility_t::public_room;
                m_app->create_room(options);
                next("creating the room");
            } else {
                next();
            }
            break;
        case 1:
            if (a) {
                if (room.in_room() && room.server_supports("live")) {
                    if (with_shared) {
                        // Общее видео комнаты: идёт у всех, пока авторы и зритель смотрят эфиры.
                        m_app->add_input(t.m_shared_url, "play");
                    }
                    next(with_shared ? "room created, shared video added" : "room created");
                } else if (elapsed > 10'000) {
                    fail("could not create a room with live support");
                }
            } else {
                join_room();
            }
            break;
        case 2:
            if (room.in_room() && live->caps().m_decoders_ready) {
                m_main_state.m_section = ui::room_section_t::streams;
                start_stream(a ? "Эфир А" : "Эфир Б");
                next("start requested");
            } else if (elapsed > 30'000) {
                fail("not in the room");
            }
            break;
        case 3:
            if (live->state() == client::live_state_t::live && room.stream(live->stream_id())) {
                next("streaming as " + live->stream_id());
            } else if (live->state() == client::live_state_t::idle && elapsed > 1000) {
                fail("streaming did not start");
            } else if (elapsed > 30'000) {
                fail("streaming start timed out");
            }
            break;
        case 4:
            // Автор тоже зритель: эфир другого автора — плиткой у себя.
            if (const auto* other = foreign_stream()) {
                t.m_stream_id = other->m_id;
                if (!m_app->run_stream_action(client::stream_action_t::watch_here, other->m_id)) {
                    fail("watch here is not available for the other stream");
                    break;
                }
                t.m_watch_a = broadcasts.find_stream(other->m_id)->id();
                next("watching " + other->m_id);
            } else if (elapsed > k_wait_ms) {
                fail("the other stream did not appear");
            }
            break;
        case 5:
            if (playing(t.m_watch_a) && frames_of(t.m_stream_id) > 20) {
                // Общее видео у автора без плитки — в фоне: тот же элемент на шкале комнаты, без видео и звука.
                if (with_shared && room.current_item() &&
                    (!m_app->room_in_background() || !st.m_has_media || st.m_video_enabled || !st.m_muted)) {
                    if (elapsed < 20'000) {
                        break;
                    }
                    fail("room playback is not kept in the background while watching: " + room_state());
                    break;
                }
                shot(a ? "40-a-watches-b.png" : "41-b-watches-a.png");
                log_sender("while watching the other stream");
                next("the other stream plays while streaming; " + room_state());
            } else if (elapsed > 40'000) {
                fail("the other stream did not play");
            }
            break;
        case 6:
            // Автор А смотрит эфир Б в отдельном окне: оно закроется, когда А выйдет из комнаты (шаг 9).
            if (a && !t.m_detached_once && m_screenshot_main.empty()) {
                t.m_detached_once = true;
                if (!m_app->detach_broadcast(t.m_watch_a)) {
                    fail("could not move the watch of B to a separate window");
                    break;
                }
                log::info("selftest", "live multi-a: watching B in a separate window");
            }
            if (a && !t.m_detached_placed && m_detached.contains(t.m_watch_a) && window_shown(t.m_watch_a)) {
                // Внизу слева: окна зрителя открываются справа и не закрывают это окно целиком.
                SDL_Window* w = m_detached.at(t.m_watch_a).m_win.m_window;
                SDL_Rect usable{};
                int ww = 0;
                int wh = 0;
                SDL_GetWindowSize(w, &ww, &wh);
                if (platform::window_caps().m_positioning &&
                    SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(w), &usable)) {
                    SDL_SetWindowPosition(w, usable.x, usable.y + std::max(0, usable.h - wh));
                }
                t.m_detached_placed = shot_window(t.m_watch_a, "58-a-detached.png");
                log::info("selftest", "live multi-a: {}", window_text(t.m_watch_a));
            }
            // Пока идут все три клиента — замер отправки раз в 10 с.
            if (now_ms - t.m_list_ms > 10'000) {
                t.m_list_ms = now_ms;
                log_sender("while the viewer watches both streams and the shared video");
            }
            if (a) {
                // Зритель проверил оба эфира и просит завершить эфир А.
                if (marker("multi-end-a")) {
                    log_sender("before ending");
                    live->stop();
                    next("ending own stream; " + room_state());
                } else if (elapsed > k_wait_ms) {
                    fail("viewer did not ask to end stream A");
                }
            } else if (!room.stream(t.m_stream_id)) {
                // Эфир А завершён: его плитка у Б закрывается, свой эфир идёт дальше.
                if (!broadcasts.find(t.m_watch_a) && live->state() == client::live_state_t::live && elapsed > 500) {
                    next("stream A ended, its tile closed, own stream continues");
                }
            } else if (elapsed > k_wait_ms) {
                fail("stream A did not end");
            }
            break;
        case 7:
            if (a) {
                // Своя трансляция завершена — эфир Б, открытый у себя, играет дальше.
                if (live->state() == client::live_state_t::idle && !room.stream(live->stream_id()) && elapsed > 1000) {
                    if (!playing(t.m_watch_a) || !m_detached.contains(t.m_watch_a)) {
                        fail("watching B in its window stopped when own stream ended");
                        break;
                    }
                    next("own stream ended, still watching B in its window; " + window_text(t.m_watch_a));
                } else if (elapsed > 15'000) {
                    fail("own stream did not stop");
                }
            } else if (marker("multi-a-left")) {
                // Б завершает эфир, когда А вышел из комнаты с открытым окном этого эфира.
                log_sender("before ending");
                live->stop();
                next("author A left, stopping; " + room_state());
            } else if (elapsed > k_wait_ms) {
                fail("viewer did not finish");
            }
            break;
        case 8:
            if (a ? marker("multi-done") : live->state() == client::live_state_t::idle) {
                room.leave_room();
                next("leaving");
            } else if (elapsed > k_wait_ms) {
                fail(a ? "viewer did not finish" : "stream B did not stop");
            }
            break;
        case 9:
            // Выход из комнаты закрывает отдельное окно эфира и освобождает его текстуру.
            if (!room.in_room() && !m_app->watching_broadcasts() && m_detached.empty() && m_tile_targets.empty()) {
                if (a) {
                    put_marker("multi-a-left");
                    log::info("selftest", "live multi-a: left the room, separate window and its texture released");
                }
                t.m_step = 100;
            } else if (elapsed > 10'000) {
                fail(std::format("did not leave the room or release windows ({} windows, {} textures)", m_detached.size(),
                                 m_tile_targets.size()));
            }
            break;
        default: finish(); break;
        }
        return;
    }

    // multi-watch: оба эфира сразу.
    switch (t.m_step) {
    case 0:
        m_app->connect_server(t.m_server);
        m_app->settings().m_show_diagnostics = false;
        next();
        break;
    case 1: join_room(); break;
    case 2: {
        const auto& streams = room.streams();
        const auto find = [&](std::string_view name) -> const protocol::stream_info_t* {
            const auto it = std::ranges::find_if(streams, [&](const auto& s) { return s.m_name == name; });
            return it == streams.end() ? nullptr : &*it;
        };
        const auto* sa = find("Эфир А");
        const auto* sb = find("Эфир Б");
        // С общим видео — когда оно уже идёт у этого клиента: ревизия шкалы дальше меняется только командами.
        const bool shared_ready = !with_shared || (room.current_item() && st.m_has_media && !st.m_paused &&
                                                   room.room().m_playback.m_hold == protocol::hold_t::none &&
                                                   m_app->playback().phase() == client::local_phase_t::ready);
        if (room.in_room() && sa && sb && shared_ready) {
            t.m_stream_a = sa->m_id;
            t.m_stream_b = sb->m_id;
            t.m_revision = room.room().m_playback.m_revision;
            m_main_state.m_section = ui::room_section_t::streams;
            if (!m_app->run_stream_action(client::stream_action_t::watch_here, t.m_stream_a) ||
                !m_app->run_stream_action(client::stream_action_t::watch_here, t.m_stream_b)) {
                fail("watch here is not available for both streams");
                break;
            }
            t.m_watch_a = broadcasts.find_stream(t.m_stream_a)->id();
            t.m_watch_b = broadcasts.find_stream(t.m_stream_b)->id();
            next(std::format("watching both: {} as watch {}, {} as watch {}", t.m_stream_a, t.m_watch_a, t.m_stream_b,
                             t.m_watch_b));
        } else if (elapsed > k_wait_ms) {
            fail("two streams did not appear");
        }
        break;
    }
    case 3:
        if (playing(t.m_watch_a) && playing(t.m_watch_b)) {
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            next("both tiles show a frame");
        } else if (elapsed > 40'000) {
            fail("both streams did not start playing");
        }
        break;
    case 4:
        if (elapsed > 4000) {
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            // Испытательный источник «test:idle» повторяет кадр не реже раза в 100 мс.
            if (fa < 24 || fb < 24 || !playing(t.m_watch_a) || !playing(t.m_watch_b)) {
                fail(std::format("simultaneous playback: {} and {} frames in 4 s", fa, fb));
                break;
            }
            // Комната продолжает без зрителя: он «отошёл», а плеер комнаты в фоне — с элементом комнаты
            // (если он есть), но без видео и звука.
            const bool background_ok = m_app->room_in_background() && !st.m_video_enabled && st.m_muted &&
                                       st.m_has_media == with_shared;
            if (!m_app->playback().away() || !background_ok || room.room().m_playback.m_revision != t.m_revision) {
                fail("room playback was not left alone while watching: " + room_state());
                break;
            }
            shot("42-two-broadcasts.png");
            next(std::format("simultaneous playback: {} and {} frames in 4 s; {}", fa, fb, room_state()));
        }
        break;
    case 5:
        // Звук у себя — та же функция, что у кнопки плитки.
        broadcasts.set_muted(t.m_watch_a, true);
        next("tile A muted");
        break;
    case 6:
        if (elapsed > 1500) {
            const auto& sa = broadcasts.find(t.m_watch_a)->player()->status();
            const auto& sb = broadcasts.find(t.m_watch_b)->player()->status();
            if (!sa.m_muted || sb.m_muted) {
                fail(std::format("mute is not per tile: A muted={}, B muted={}", sa.m_muted, sb.m_muted));
                break;
            }
            t.m_player_a = broadcasts.find(t.m_watch_a)->player();
            t.m_player_b = broadcasts.find(t.m_watch_b)->player();
            t.m_load_a = load_of(t.m_watch_a);
            t.m_load_b = load_of(t.m_watch_b);
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            // Главная плитка — та же функция, что у кнопки «Сделать главным».
            m_app->broadcast_layout().make_main(client::tile_id_t::broadcast(t.m_watch_b));
            next(std::format("A muted, B audible (mpv volume {:.0f}); B is the main tile", sb.m_volume));
        }
        break;
    case 7:
        if (elapsed > 2500) {
            const auto& layout = m_app->broadcast_layout();
            const bool same = broadcasts.find(t.m_watch_a) && broadcasts.find(t.m_watch_b) &&
                              broadcasts.find(t.m_watch_a)->player() == t.m_player_a &&
                              broadcasts.find(t.m_watch_b)->player() == t.m_player_b &&
                              load_of(t.m_watch_a) == t.m_load_a && load_of(t.m_watch_b) == t.m_load_b &&
                              live->watch_diagnostics().size() == 2;
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            if (layout.m_mode != client::broadcast_layout_mode_t::focus ||
                layout.m_order.front() != client::tile_id_t::broadcast(t.m_watch_b)) {
                fail("focus layout was not applied");
                break;
            }
            if (!same || fa < 12 || fb < 12 || !broadcasts.find(t.m_watch_a)->muted()) {
                fail(std::format("focus change touched the watches (same={}, frames {} and {})", same, fa, fb));
                break;
            }
            // Главный кадр — Б, эфир А — миниатюрой в полосе под ним.
            ImVec2 origin;
            ImVec2 stage;
            const auto tiles = selftest_stage_tiles(origin, stage);
            if (tiles.size() != 2 || tiles[0].m_id != client::tile_id_t::broadcast(t.m_watch_b) || !tiles[0].m_main ||
                tiles[1].m_id != client::tile_id_t::broadcast(t.m_watch_a) || !tiles[1].m_thumb ||
                tiles[1].m_y < tiles[0].m_y + tiles[0].m_h) {
                fail("focus layout does not show A as a thumbnail under B");
                break;
            }
            shot("43-focus.png");
            next(std::format("focus change kept both subscriptions: {} and {} frames; A is a {:.0f}x{:.0f} thumbnail", fa,
                             fb, tiles[1].m_w, tiles[1].m_h));
            // Дальше — щелчок по миниатюре и список «В эфире» (80–84), общее видео плиткой (30–38),
            // свободная раскладка (50), отдельные окна (70–75) и переподключение Б (8); без общего видео —
            // сразу отдельные окна.
            t.m_step = 80;
        }
        break;
    case 80: {
        // Щелчок указателем по миниатюре А — как пользователь. Базовая точка — устоявшиеся загрузки.
        if (!m_screenshot_main.empty() || !settled()) {
            break;
        }
        ImVec2 origin;
        ImVec2 stage;
        const auto tiles = selftest_stage_tiles(origin, stage);
        const auto thumb = std::ranges::find(tiles, client::tile_id_t::broadcast(t.m_watch_a), &client::broadcast_tile_t::m_id);
        if (thumb == tiles.end() || !thumb->m_thumb) {
            fail("A is not a thumbnail before the click");
            break;
        }
        t.m_gesture_from = ImVec2(origin.x + thumb->m_x + thumb->m_w * 0.5f, origin.y + thumb->m_y + thumb->m_h * 0.5f);
        t.m_gesture_to = t.m_gesture_from;
        t.m_thumb_requests = live->watch_requests();
        t.m_load_a = load_of(t.m_watch_a);
        t.m_load_b = load_of(t.m_watch_b);
        t.m_restarts_a = restarts_of(t.m_stream_a);
        t.m_restarts_b = restarts_of(t.m_stream_b);
        t.m_frames_a = frames_of(t.m_stream_a);
        t.m_frames_b = frames_of(t.m_stream_b);
        next("clicking A's thumbnail");
        break;
    }
    case 81:
        if (selftest_gesture(t.m_gesture_from, t.m_gesture_to)) {
            next();
        }
        break;
    case 82:
        if (elapsed > 1500) {
            const auto& layout = m_app->broadcast_layout();
            ImVec2 origin;
            ImVec2 stage;
            const auto tiles = selftest_stage_tiles(origin, stage);
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            const bool same = broadcasts.find(t.m_watch_a)->player() == t.m_player_a &&
                              broadcasts.find(t.m_watch_b)->player() == t.m_player_b &&
                              extra_loads(t.m_watch_a, t.m_stream_a, t.m_load_a, t.m_restarts_a) <= 0 &&
                              extra_loads(t.m_watch_b, t.m_stream_b, t.m_load_b, t.m_restarts_b) <= 0 &&
                              live->watch_requests() == t.m_thumb_requests;
            if (layout.main_tile() != client::tile_id_t::broadcast(t.m_watch_a) || tiles.size() != 2 ||
                tiles[1].m_id != client::tile_id_t::broadcast(t.m_watch_b) || !tiles[1].m_thumb) {
                fail("clicking A's thumbnail did not make it the main frame with B in the strip");
                break;
            }
            if (!same || fa < 12 || fb < 12 || !broadcasts.find(t.m_watch_a)->muted() || broadcasts.find(t.m_watch_b)->muted()) {
                fail(std::format("thumbnail switch touched the watches (same={}, frames {} and {}, A muted {}, B muted {})",
                                 same, fa, fb, broadcasts.find(t.m_watch_a)->muted(), broadcasts.find(t.m_watch_b)->muted()));
                break;
            }
            // Указатель над главным кадром — его управление видно на снимке.
            const ImVec2 c(origin.x + tiles[0].m_x + tiles[0].m_w * 0.5f, origin.y + tiles[0].m_y + tiles[0].m_h * 0.5f);
            m_selftest_pointer = selftest_pointer_t{ImVec2(c.x - 20, c.y), false};
            t.m_gesture_from = c;
            next(std::format("thumbnail switch: A is the main frame, B in the strip; same players and streams, {} and {} frames, "
                             "A still muted",
                             fa, fb));
        }
        break;
    case 83:
        if (elapsed > 150 && m_screenshot_main.empty()) {
            if (t.m_overlay_step == 0) {
                m_selftest_pointer = selftest_pointer_t{t.m_gesture_from, false};
                t.m_overlay_step = 1;
                t.m_step_at_ms = now_ms;
                m_main.m_dirty = true;
                break;
            }
            const auto it = m_main_state.m_tile_overlays.find(client::tile_id_t::broadcast(t.m_watch_a));
            if (it == m_main_state.m_tile_overlays.end() || it->second.m_alpha != 1.0f) {
                fail("main frame controls did not appear under the pointer");
                break;
            }
            shot("57-thumb-switched.png");
            t.m_overlay_step = 0;
            next("A is the main frame, its controls under the pointer");
        }
        break;
    case 84: {
        // Список «В эфире» поверх сцены: оба эфира открыты у себя; сцена не сдвигается.
        if (!m_screenshot_main.empty()) {
            break;
        }
        if (t.m_overlay_step == 0) {
            m_selftest_pointer = selftest_pointer_t{ImVec2(-FLT_MAX, -FLT_MAX), false};
            selftest_stage_tiles(t.m_overlay_origin, t.m_overlay_stage);
            m_main_state.m_streams_list_open = true;
            t.m_overlay_step = 1;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
            break;
        }
        if (t.m_overlay_step == 1 && elapsed > 600) {
            ImVec2 origin;
            ImVec2 stage;
            selftest_stage_tiles(origin, stage);
            if (!m_main_state.m_streams_list_visible || origin.x != t.m_overlay_origin.x || origin.y != t.m_overlay_origin.y ||
                stage.x != t.m_overlay_stage.x || stage.y != t.m_overlay_stage.y) {
                fail("the streams list did not open over an unchanged stage");
                break;
            }
            shot("59-streams-list.png");
            t.m_overlay_step = 2;
            break;
        }
        if (t.m_overlay_step == 2) {
            ImGui::SetCurrentContext(m_main.m_session.context());
            ImGui::ClosePopupToLevel(0, false);
            m_selftest_pointer.reset();
            t.m_overlay_step = 0;
            next("streams list shown over the stage, then closed");
            t.m_step = with_shared ? 30 : 70;
        }
        break;
    }
    case 8:
        // Переподключение только эфира Б: тот же просмотр заново получает поток.
        if (!settled()) {
            break;
        }
        t.m_load_a = load_of(t.m_watch_a);
        t.m_restarts_a = restarts_of(t.m_stream_a);
        t.m_frames_a = frames_of(t.m_stream_a);
        broadcasts.retry(t.m_watch_b);
        next("reconnecting B");
        break;
    case 9:
        if (playing(t.m_watch_b) && load_of(t.m_watch_b) != t.m_load_b && elapsed > 1500) {
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const bool a_short = fa < 12 || !playing(t.m_watch_a);
            if (a_short && extra_loads(t.m_watch_a, t.m_stream_a, t.m_load_a, t.m_restarts_a) <= 0 &&
                restarted(t.m_stream_a, t.m_restarts_a) && elapsed <= 30'000) {
                break;
            }
            if (extra_loads(t.m_watch_a, t.m_stream_a, t.m_load_a, t.m_restarts_a) > 0 || a_short) {
                fail(std::format("reconnecting B disturbed A (load {} -> {}, latency restarts {} -> {}, {} frames)",
                                 t.m_load_a, load_of(t.m_watch_a), t.m_restarts_a, restarts_of(t.m_stream_a), fa));
                break;
            }
            shot_window(t.m_watch_b, "44-b-reconnected.png"); // Б — в отдельном окне (шаги 70–75)
            next(std::format("B reconnected in its window after {} ms, A kept playing ({} frames)", elapsed, fa));
        } else if (elapsed > 30'000) {
            fail("B did not play again after reconnect");
        }
        break;
    case 10:
        if (!settled()) {
            break;
        }
        t.m_load_b = load_of(t.m_watch_b);
        t.m_restarts_b = restarts_of(t.m_stream_b);
        put_marker("multi-end-a");
        next("asked author A to end the stream");
        break;
    case 11:
        if (!room.stream(t.m_stream_a) && !broadcasts.find(t.m_watch_a)) {
            t.m_frames_b = frames_of(t.m_stream_b);
            next("stream A ended, its tile closed");
        } else if (elapsed > 30'000) {
            fail("stream A did not end");
        }
        break;
    case 12:
        if (elapsed > 2000) {
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            const bool b_short = !playing(t.m_watch_b) || fb < 12;
            if (b_short && extra_loads(t.m_watch_b, t.m_stream_b, t.m_load_b, t.m_restarts_b) <= 0 &&
                restarted(t.m_stream_b, t.m_restarts_b) && elapsed <= 20'000) {
                break;
            }
            if (b_short || extra_loads(t.m_watch_b, t.m_stream_b, t.m_load_b, t.m_restarts_b) > 0) {
                fail(std::format("B stopped after A ended ({} frames, latency restarts {} -> {})", fb, t.m_restarts_b,
                                 restarts_of(t.m_stream_b)));
                break;
            }
            // Общее видео тоже идёт дальше: тот же сеанс плеера комнаты, видео показывается.
            if (with_shared && (st.m_load_generation != t.m_room_load || st.m_paused || !st.m_video_enabled ||
                                m_app->playback().away() || !m_app->broadcast_layout().has_shared())) {
                fail("shared video was disturbed when A ended: " + room_state());
                break;
            }
            // Окно завершённого эфира А закрыто, его текстура освобождена; окно Б на месте.
            if (m_detached.contains(t.m_watch_a) || m_tile_targets.contains(t.m_watch_a) || !window_shown(t.m_watch_b)) {
                fail(std::format("ending A did not release its window or closed B's (A window {}, A texture {}, B {})",
                                 m_detached.contains(t.m_watch_a), m_tile_targets.contains(t.m_watch_a),
                                 window_text(t.m_watch_b)));
                break;
            }
            shot_window(t.m_watch_b, "45-a-ended.png");
            next(std::format("B kept playing in its window after A ended ({} frames in {} ms), A window released; {}", fb,
                             elapsed, room_state()));
        }
        break;
    case 13: {
        // Окно Б закрывают кнопкой окна ОС: настоящее событие SDL, как от системы.
        const auto it = m_detached.find(t.m_watch_b);
        if (it == m_detached.end()) {
            fail("B has no separate window to close");
            break;
        }
        SDL_Event e{};
        e.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
        e.window.windowID = SDL_GetWindowID(it->second.m_win.m_window);
        SDL_PushEvent(&e);
        next("closing B's window");
        break;
    }
    case 14:
        if (!m_app->watching_broadcasts() && !m_app->playback().away() && m_detached.empty() &&
            m_tile_targets.empty() && elapsed > 1500) {
            if (const auto* status = room.status_of(room.member_id()); status && status->m_away) {
                if (elapsed < 10'000) {
                    break; // сервер ещё не получил новое состояние
                }
                fail("still away for the room after closing all tiles");
                break;
            }
            shot("46-returned.png");
            next("B's window closed: stopped watching B, window and texture released, back to the room");
        } else if (elapsed > 10'000) {
            fail(std::format("did not return to the room ({} windows, {} textures)", m_detached.size(),
                             m_tile_targets.size()));
        }
        break;
    case 15:
        // Закрытие приложения с открытым окном эфира: снова открыть Б (новая подписка — ожидаемо одна) и
        // вынести его в окно; выход из процесса закрывает окно (shutdown) — см. журнал.
        if (elapsed > 1000 && m_screenshot_main.empty()) {
            t.m_watch_requests = live->watch_requests();
            if (!m_app->run_stream_action(client::stream_action_t::watch_here, t.m_stream_b)) {
                fail("watch here is not available for B again");
                break;
            }
            t.m_watch_b = broadcasts.find_stream(t.m_stream_b)->id();
            m_app->detach_broadcast(t.m_watch_b);
            next("watching B again, in a separate window");
        }
        break;
    case 16:
        if (playing(t.m_watch_b) && window_shown(t.m_watch_b) && elapsed > 1500) {
            if (live->watch_requests() != t.m_watch_requests + 1) {
                fail(std::format("re-opening B into a window sent {} watch requests instead of 1",
                                 live->watch_requests() - t.m_watch_requests));
                break;
            }
            // Выход в этом же кадре: после метки авторы выходят и завершают эфир Б, и окно закрылось бы
            // концом эфира, а не закрытием приложения.
            log::info("selftest", "live multi-watch: exiting with B in its window; {}", window_text(t.m_watch_b));
            put_marker("multi-done");
            t.m_step = 100;
            finish();
        } else if (elapsed > 30'000) {
            fail("B did not play again in a window");
        }
        break;

    // ---- Общее видео плиткой (только с PSHONHUB_SELFTEST_SHARED_URL) ----
    case 30:
        // Без плитки комната в фоне, но сеанс жив: элемент загружен и идёт по шкале комнаты.
        if (!m_app->room_in_background() || !st.m_has_media || st.m_video_enabled) {
            fail("room playback is not in the background before adding the tile: " + room_state());
            break;
        }
        t.m_room_load = st.m_load_generation;
        t.m_room_revision = room.room().m_playback.m_revision;
        m_app->add_shared_tile(); // та же функция, что у кнопки «Добавить общее видео»
        next("shared video tile added; " + room_state());
        break;
    case 31:
        if (!m_app->playback().away() && st.m_video_enabled && st.m_width > 0 && !st.m_muted && m_video.has_frame() &&
            m_app->playback().phase() == client::local_phase_t::ready && elapsed > 2000) {
            if (st.m_load_generation != t.m_room_load || room.room().m_playback.m_revision != t.m_room_revision) {
                fail("adding the shared tile reloaded room playback or sent a command: " + room_state());
                break;
            }
            if (std::abs(m_app->playback().diagnostics().m_drift) > 0.5 || !playing(t.m_watch_a) || !playing(t.m_watch_b)) {
                fail("shared tile is out of sync or the broadcasts stopped: " + room_state());
                break;
            }
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            shot("47-shared-tile.png");
            log_receivers("with the shared tile");
            next("two broadcasts and the shared video together; " + room_state());
        } else if (elapsed > 20'000) {
            fail("shared tile did not show the room video: " + room_state());
        }
        break;
    case 32:
        // Пауза комнаты — команда из «Смотреть вместе» (та же функция, что у кнопки и пробела).
        m_app->playback().toggle_pause();
        next("room pause requested");
        break;
    case 33:
        if (room.room().m_playback.m_timeline.m_paused && st.m_paused && elapsed > 1000) {
            const double duration = m_app->playback().duration();
            t.m_room_target = std::min(st.m_position + 30.0, duration > 60 ? duration - 30.0 : st.m_position + 30.0);
            m_app->playback().seek(t.m_room_target);
            next(std::format("room paused, shared tile paused; seeking to {:.1f}; {}", t.m_room_target, room_state()));
        } else if (elapsed > 10'000) {
            fail("shared tile did not follow the room pause: " + room_state());
        }
        break;
    case 34:
        if (!st.m_seeking && std::abs(st.m_position - t.m_room_target) < 1.0 &&
            std::abs(room.room().m_playback.m_timeline.m_position - t.m_room_target) < 1.0 && elapsed > 1500) {
            for (const auto& m : room.room().m_members) {
                if (const auto* other = room.status_of(m.m_id); other && m.m_id != room.member_id()) {
                    log::info("selftest", "live multi-watch: member {} away={} pos {:.2f}", m.m_name, other->m_away,
                              other->m_position);
                }
            }
            m_app->playback().toggle_pause();
            next(std::format("shared tile followed the room seek to {:.1f}; resuming", t.m_room_target));
        } else if (elapsed > 15'000) {
            fail("shared tile did not follow the room seek: " + room_state());
        }
        break;
    case 35:
        if (!room.room().m_playback.m_timeline.m_paused && !st.m_paused && st.m_position > t.m_room_target &&
            elapsed > 1500) {
            if (st.m_load_generation != t.m_room_load) {
                fail("room commands reloaded the shared player: " + room_state());
                break;
            }
            t.m_room_revision = room.room().m_playback.m_revision;
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            m_app->remove_shared_tile(); // та же функция, что у кнопки «Убрать» на плитке
            next("room playing again; shared tile removed; " + room_state());
        } else if (elapsed > 10'000) {
            fail("room did not resume: " + room_state());
        }
        break;
    case 36:
        if (elapsed > 2500) {
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            // Плитка убрана только у себя: сеанс комнаты тот же, команд комнате не было, эфиры идут.
            if (!m_app->room_in_background() || !st.m_has_media || st.m_load_generation != t.m_room_load ||
                room.room().m_playback.m_revision != t.m_room_revision || room.room().m_playback.m_timeline.m_paused) {
                fail("removing the shared tile changed room playback: " + room_state());
                break;
            }
            if (fa < 12 || fb < 12 || !playing(t.m_watch_a) || !playing(t.m_watch_b)) {
                fail(std::format("removing the shared tile disturbed the broadcasts ({} and {} frames)", fa, fb));
                break;
            }
            shot("48-shared-removed.png");
            next(std::format("tile removed: same session, broadcasts {} and {} frames; {}", fa, fb, room_state()));
            t.m_step = 38; // вернуть плитку — после кадра со снимком: снимок делается при отрисовке
        }
        break;
    case 38:
        if (m_screenshot_main.empty()) {
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            // Вернуть плитку и сделать её главной — только место плиток.
            m_app->add_shared_tile();
            m_app->broadcast_layout().make_main(client::tile_id_t::shared_video());
            log::info("selftest", "live multi-watch step 38: shared tile re-added as main; {}", room_state());
            t.m_step = 37;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        }
        break;
    case 37:
        if (!m_app->playback().away() && st.m_video_enabled && m_video.has_frame() && elapsed > 2500) {
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            const auto& layout = m_app->broadcast_layout();
            if (st.m_load_generation != t.m_room_load || room.room().m_playback.m_revision != t.m_room_revision ||
                layout.main_tile() != client::tile_id_t::shared_video() ||
                std::abs(m_app->playback().diagnostics().m_drift) > 0.5) {
                fail("re-adding or focusing the shared tile replaced room playback: " + room_state());
                break;
            }
            if (fa < 12 || fb < 12) {
                fail(std::format("focusing the shared tile disturbed the broadcasts ({} and {} frames)", fa, fb));
                break;
            }
            shot("49-shared-main.png");
            log_receivers("after the shared tile came back as main");
            log::info("selftest", "live multi-watch step 37: shared tile re-added and main, same session; {}", room_state());
            t.m_step = 50; // свободная раскладка трёх плиток, затем — переподключение Б (шаг 8)
            t.m_free_step = 0;
            t.m_free_at_ms = now_ms;
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        } else if (elapsed > 15'000) {
            fail("shared tile did not come back: " + room_state());
        }
        break;
    case 50: {
        // Свободная раскладка трёх плиток: настоящие жесты мышью. Сдвиг и размер одной плитки не трогают
        // ни просмотры (те же плееры и загрузки, кадры идут), ни плеер комнаты (то же поколение, не «отошёл»).
        const auto media_ok = [&]() -> std::string {
            const auto fa = frames_of(t.m_stream_a);
            const auto fb = frames_of(t.m_stream_b);
            const bool same = broadcasts.find(t.m_watch_a) && broadcasts.find(t.m_watch_b) &&
                              broadcasts.find(t.m_watch_a)->player() == t.m_player_a &&
                              broadcasts.find(t.m_watch_b)->player() == t.m_player_b &&
                              load_of(t.m_watch_a) == t.m_load_a && load_of(t.m_watch_b) == t.m_load_b;
            if (!same || fa < t.m_frames_a + 3 || fb < t.m_frames_b + 3 || !playing(t.m_watch_a) || !playing(t.m_watch_b)) {
                return std::format("broadcasts disturbed (same={}, +{} and +{} frames)", same, fa - t.m_frames_a,
                                   fb - t.m_frames_b);
            }
            t.m_frames_a = fa;
            t.m_frames_b = fb;
            if (st.m_load_generation != t.m_room_load || room.room().m_playback.m_revision != t.m_room_revision ||
                m_app->playback().away() || !st.m_video_enabled || !m_app->broadcast_layout().has_shared()) {
                return "room playback changed: " + room_state();
            }
            return {};
        };
        const std::string result = selftest_free_layout(now_ms, media_ok);
        if (result == "ok") {
            log_receivers("after the free layout gestures");
            log::info("selftest", "live multi-watch step 50: free layout moved, resized, restored; same watches; {}",
                      room_state());
            t.m_step = 70; // отдельные окна, затем — переподключение Б (шаг 8)
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        } else if (!result.empty()) {
            m_selftest_pointer.reset();
            fail("free layout: " + result);
        } else if (elapsed > 60'000) {
            m_selftest_pointer.reset();
            fail("free layout check timed out at its step " + std::to_string(t.m_free_step));
        }
        break;
    }

    // ---- Отдельные окна эфиров ----
    case 70: {
        // Оба эфира — в отдельные окна (та же функция, что у кнопки поверх кадра плитки). Запоминается
        // место А в раскладке, чтобы проверить возврат.
        if (!settled()) {
            break;
        }
        auto& layout = m_app->broadcast_layout();
        const auto tile_a = client::tile_id_t::broadcast(t.m_watch_a);
        t.m_detach_mode = layout.m_mode;
        t.m_detach_index = static_cast<size_t>(std::ranges::find(layout.m_order, tile_a) - layout.m_order.begin());
        if (const auto* place = layout.free_place(tile_a)) {
            t.m_detach_rect = place->m_rect;
        }
        t.m_watch_requests = live->watch_requests();
        t.m_player_a = broadcasts.find(t.m_watch_a)->player();
        t.m_player_b = broadcasts.find(t.m_watch_b)->player();
        t.m_load_a = load_of(t.m_watch_a);
        t.m_load_b = load_of(t.m_watch_b);
        t.m_restarts_a = restarts_of(t.m_stream_a);
        t.m_restarts_b = restarts_of(t.m_stream_b);
        t.m_room_load = st.m_load_generation;
        if (!m_app->detach_broadcast(t.m_watch_a) || !m_app->detach_broadcast(t.m_watch_b)) {
            fail("could not move both broadcasts to separate windows");
            break;
        }
        t.m_frames_a = frames_of(t.m_stream_a);
        t.m_frames_b = frames_of(t.m_stream_b);
        next(std::format("both broadcasts moved to separate windows (A was #{} in the {} layout), {} watch requests so far",
                         t.m_detach_index, t.m_detach_mode == client::broadcast_layout_mode_t::free    ? "free"
                                                   : t.m_detach_mode == client::broadcast_layout_mode_t::focus ? "focus"
                                                                                                               : "grid",
                         t.m_watch_requests));
        break;
    }
    case 71:
        if (window_shown(t.m_watch_a) && window_shown(t.m_watch_b) && elapsed > 2500) {
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            const bool same = broadcasts.find(t.m_watch_a)->player() == t.m_player_a &&
                              broadcasts.find(t.m_watch_b)->player() == t.m_player_b &&
                              extra_loads(t.m_watch_a, t.m_stream_a, t.m_load_a, t.m_restarts_a) <= 0 &&
                              extra_loads(t.m_watch_b, t.m_stream_b, t.m_load_b, t.m_restarts_b) <= 0;
            if (!same || live->watch_requests() != t.m_watch_requests || live->watch_diagnostics().size() != 2) {
                fail(std::format("moving to windows changed the watches (same players and loads {}, watch requests {} -> {})",
                                 same, t.m_watch_requests, live->watch_requests()));
                break;
            }
            if (fa < 12 || fb < 12 || !playing(t.m_watch_a) || !playing(t.m_watch_b)) {
                fail(std::format("broadcasts in windows: {} and {} frames in 2.5 s", fa, fb));
                break;
            }
            // Эфиры только в окнах: комната не в фоне (с общим видео — тот же сеанс и кадр).
            if (m_app->room_in_background() || m_app->broadcast_layout().has_broadcast_tiles() ||
                (with_shared && (st.m_load_generation != t.m_room_load || m_app->playback().away()))) {
                fail("room playback is wrong with broadcasts in windows: " + room_state());
                break;
            }
            shot_window(t.m_watch_a, "53-detached-a.png");
            shot_window(t.m_watch_b, "54-detached-b.png");
            // «Смотреть вместе» в главном окне — окна эфиров остаются.
            m_main_state.m_section = ui::room_section_t::watch;
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            next(std::format("two separate windows, same watches and no new watch request; {} and {} frames; A: {}; B: {}; {}",
                             fa, fb, window_text(t.m_watch_a), window_text(t.m_watch_b), room_state()));
        } else if (elapsed > 20'000) {
            fail("separate windows did not show both broadcasts: A " + window_text(t.m_watch_a) + ", B " +
                 window_text(t.m_watch_b));
        }
        break;
    case 72:
        if (!m_detached.contains(t.m_watch_a) || !m_detached.contains(t.m_watch_b)) {
            fail("a separate window closed unexpectedly");
            break;
        }
        if (elapsed > 2000 && m_detached.at(t.m_watch_a).m_screenshot.empty() &&
            m_detached.at(t.m_watch_b).m_screenshot.empty()) {
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            if (fa < 12 || fb < 12 || !window_shown(t.m_watch_a) || !window_shown(t.m_watch_b)) {
                fail(std::format("windows stopped after switching to «Смотреть вместе» ({} and {} frames)", fa, fb));
                break;
            }
            if (with_shared && (m_app->playback().away() || !st.m_video_enabled || !m_video.has_frame())) {
                fail("room video is not shown in «Смотреть вместе» next to the windows: " + room_state());
                break;
            }
            shot("55-detached-watch.png");
            // Окно Б — на другой экран, если он есть; иначе — в другое место этого экрана.
            int count = 0;
            SDL_DisplayID* displays = SDL_GetDisplays(&count);
            SDL_Window* wb = m_detached.at(t.m_watch_b).m_win.m_window;
            const SDL_DisplayID current = SDL_GetDisplayForWindow(wb);
            t.m_move_display = current;
            for (int i = 0; displays && i < count; ++i) {
                if (displays[i] != current) {
                    t.m_move_display = displays[i];
                    break;
                }
            }
            SDL_free(displays);
            SDL_Rect usable{};
            if (platform::window_caps().m_positioning && SDL_GetDisplayUsableBounds(t.m_move_display, &usable)) {
                t.m_move_to = {usable.x + usable.w / 16, usable.y + usable.h / 12};
                SDL_SetWindowPosition(wb, t.m_move_to.x, t.m_move_to.y);
            }
            // «Поверх остальных» — только у окна А.
            set_detached_on_top(m_detached.at(t.m_watch_a), true);
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            next(std::format("{} display(s); moving B to display {} at {},{}; A on top requested", count, t.m_move_display,
                             t.m_move_to.x, t.m_move_to.y));
        }
        break;
    case 73:
        if (!m_detached.contains(t.m_watch_a) || !m_detached.contains(t.m_watch_b)) {
            fail("a separate window closed unexpectedly");
            break;
        }
        if (elapsed > 2000 && m_screenshot_main.empty()) {
            SDL_Window* wa = m_detached.at(t.m_watch_a).m_win.m_window;
            SDL_Window* wb = m_detached.at(t.m_watch_b).m_win.m_window;
            const auto caps = platform::window_caps();
            if (caps.m_always_on_top && (!platform::window_on_top(wa) || platform::window_on_top(wb))) {
                fail("always on top is not per window: " + window_text(t.m_watch_a) + "; " + window_text(t.m_watch_b));
                break;
            }
            if (caps.m_positioning && SDL_GetDisplayForWindow(wb) != t.m_move_display) {
                fail("B's window is not on the target display: " + window_text(t.m_watch_b));
                break;
            }
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            if (fa < 12 || fb < 12 || !window_shown(t.m_watch_a) || !window_shown(t.m_watch_b) ||
                live->watch_requests() != t.m_watch_requests) {
                fail(std::format("moving the window disturbed the broadcasts ({} and {} frames, watch requests {} -> {})",
                                 fa, fb, t.m_watch_requests, live->watch_requests()));
                break;
            }
            // Вернуть А в раскладку комнаты (кнопка «Вернуть в комнату» его окна).
            m_main_state.m_section = ui::room_section_t::streams;
            m_app->return_broadcast(t.m_watch_a);
            t.m_frames_a = frames_of(t.m_stream_a);
            t.m_frames_b = frames_of(t.m_stream_b);
            next(std::format("A on top, B moved ({}); returning A to the room", window_text(t.m_watch_b)));
        }
        break;
    case 74:
        if (!m_detached.contains(t.m_watch_a) && m_tile_requests.contains(t.m_watch_a) && elapsed > 2500) {
            const auto& layout = m_app->broadcast_layout();
            const auto tile_a = client::tile_id_t::broadcast(t.m_watch_a);
            const auto index = static_cast<size_t>(std::ranges::find(layout.m_order, tile_a) - layout.m_order.begin());
            if (layout.m_mode != t.m_detach_mode) {
                fail("returning A changed the layout mode");
                break;
            }
            if (t.m_detach_mode == client::broadcast_layout_mode_t::free) {
                // Прежние место и размер в пределах текущей сцены: А сверху, его прямоугольник — сохранённый.
                ImVec2 origin;
                ImVec2 stage;
                const auto tiles = selftest_stage_tiles(origin, stage);
                const auto* place = layout.free_place(tile_a);
                const auto shown = std::ranges::find(tiles, tile_a, &client::broadcast_tile_t::m_id);
                const auto close_px = [](float a, float b) { return std::abs(a - b) <= 2.0f; };
                if (!place || place->m_rect != t.m_detach_rect || shown == tiles.end() || tiles.back().m_id != tile_a ||
                    !close_px(shown->m_x, t.m_detach_rect.m_x * stage.x) || !close_px(shown->m_y, t.m_detach_rect.m_y * stage.y) ||
                    !close_px(shown->m_w, t.m_detach_rect.m_w * stage.x) || !close_px(shown->m_h, t.m_detach_rect.m_h * stage.y)) {
                    fail("A did not come back to its free place");
                    break;
                }
            } else if (index != std::min(t.m_detach_index, layout.m_order.size() - 1)) {
                fail(std::format("A came back at #{} instead of #{}", index, t.m_detach_index));
                break;
            }
            const auto fa = frames_of(t.m_stream_a) - t.m_frames_a;
            const auto fb = frames_of(t.m_stream_b) - t.m_frames_b;
            if (broadcasts.find(t.m_watch_a)->player() != t.m_player_a ||
                extra_loads(t.m_watch_a, t.m_stream_a, t.m_load_a, t.m_restarts_a) > 0 ||
                live->watch_requests() != t.m_watch_requests || fa < 12 || fb < 12) {
                fail(std::format("returning A disturbed the watches (same player {}, load {} -> {}, latency restarts {} -> "
                                 "{}, {} and {} frames, watch requests {} -> {})",
                                 broadcasts.find(t.m_watch_a)->player() == t.m_player_a, t.m_load_a, load_of(t.m_watch_a),
                                 t.m_restarts_a, restarts_of(t.m_stream_a), fa, fb, t.m_watch_requests,
                                 live->watch_requests()));
                break;
            }
            log::info("selftest", "live multi-watch step 74: loads A {} -> {}, B {} -> {}; latency restarts A {} -> {}, B {} -> {}",
                      t.m_load_a, load_of(t.m_watch_a), t.m_load_b, load_of(t.m_watch_b), t.m_restarts_a,
                      restarts_of(t.m_stream_a), t.m_restarts_b, restarts_of(t.m_stream_b));
            if (!window_shown(t.m_watch_b)) {
                const auto it = m_detached.find(t.m_watch_b);
                fail(std::format("B's window is not showing after A returned: {}, flags {:#x}, request {}, frame {}",
                                 window_text(t.m_watch_b),
                                 it == m_detached.end() ? 0 : SDL_GetWindowFlags(it->second.m_win.m_window),
                                 it != m_detached.end() && it->second.m_request.has_value(),
                                 it != m_detached.end() && it->second.m_state.m_frame.m_valid));
                break;
            }
            // Плитка эфира в комнате без общего видео — комната снова в фоне, с ним — нет.
            if (m_app->room_in_background() == with_shared) {
                fail("room background is wrong after A returned: " + room_state());
                break;
            }
            shot("56-a-returned.png");
            next(std::format("A back at its place (#{}), same watch, no new watch request; B still in its window; {}", index,
                             room_state()));
        } else if (elapsed > 15'000) {
            fail("A did not return to the room layout");
        }
        break;
    case 75:
        // А снова в окне — на прежнем месте окна; так А и завершится (шаги 10–12).
        if (m_screenshot_main.empty() && !m_app->broadcast_layout().detached(client::tile_id_t::broadcast(t.m_watch_a))) {
            m_app->detach_broadcast(t.m_watch_a);
            t.m_step_at_ms = now_ms;
            break;
        }
        if (window_shown(t.m_watch_a) && elapsed > 1500) {
            if (live->watch_requests() != t.m_watch_requests) {
                fail("detaching A again sent a watch request");
                break;
            }
            log::info("selftest", "live multi-watch step 75: A in a window again: {}", window_text(t.m_watch_a));
            t.m_step = 8;
            t.m_step_at_ms = now_ms;
            m_main.m_dirty = true;
        } else if (elapsed > 15'000) {
            fail("A did not open in a window again");
        }
        break;
    default: finish(); break;
    }
#endif
}

void application_t::shutdown() {
    log::info(k_log, "shutting down");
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
            m_app->settings().m_broadcast_layout = m_selftest->m_saved_broadcast_layout;
            m_app->settings().m_broadcast_places = m_selftest->m_saved_broadcast_places;
            m_app->settings().m_rejoin_last_room = m_selftest->m_saved_rejoin_last_room;
        }
        save_geometry();
        m_app->save_settings();
        m_app->install_update_on_exit();
        m_app->prepare_shutdown();
    }
    if (m_hotkeys) {
        m_hotkeys->disable();
    }
    if (!m_detached.empty()) {
        // Закрытие приложения закрывает окна эфиров до освобождения плееров и GL-контекста.
        log::info(k_log, "closing {} separate broadcast window(s) on exit", m_detached.size());
        std::vector<uint64_t> watches;
        for (const auto& [watch, dw] : m_detached) {
            watches.push_back(watch);
        }
        for (const uint64_t watch : watches) {
            close_detached_window(watch, "application exit");
        }
    }
    if (m_gl) {
        SDL_GL_MakeCurrent(m_main.m_window, m_gl);
        m_video.release();
        m_own_preview.release();
        release_tiles();
    }
    if (m_app) {
        m_app->thumbnails().clear();
        m_app->backdrop().release();
        m_app->player().shutdown();
    }
    m_pip.m_session.stop();
    m_main.m_session.stop();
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
    log::info(k_log, "shutdown complete");
}

} // namespace

int main(int argc, char** argv) {
    application_t app;
    return app.run(argc, argv);
}
