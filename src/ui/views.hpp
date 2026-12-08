#pragma once

#include "ui/app.hpp"
#include "ui/widgets.hpp"

#include <imgui.h>
#include <pshon/updater/imgui_panel.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace ph::ui {

struct video_frame_t {
    uint64_t m_texture = 0;
    int m_width = 0;  // размер текстуры в пикселях
    int m_height = 0;
    int m_video_width = 0; // исходное разрешение видео (для соотношения сторон)
    int m_video_height = 0;
    bool m_valid = false;
};

// Запросы отрисовки к оконному менеджеру.
struct window_requests_t {
    bool m_toggle_pip = false;
    bool m_toggle_fullscreen = false;
    bool m_close_pip = false;
    bool m_focus_main = false;
    bool m_theme_changed = false;
    bool m_apply_pip_window = false; // прозрачность/«поверх всех» изменены
    bool m_open_background_file = false; // системный диалог выбора изображения фона
    ImVec2 m_video_size_px{0, 0};    // нужный размер текстуры видео
};

enum class sidebar_tab_t { queue, search, history, members };
// Разделы комнаты в верхней панели. Переключение раздела — только навигация: эфир не открывается
// и команды воспроизведения комнате не отправляются (действия эфиров — app_t::run_stream_action).
enum class room_section_t { watch, streams };
// Раскладка раздела «Смотреть вместе». Хранится только у этого клиента: не уходит на сервер и не
// влияет на раздел «Эфиры», плеер и воспроизведение комнаты.
struct watch_layout_t {
    bool m_wide = false;       // широкий режим: плеер на всю ширину, очередь под ним
    bool m_queue_open = false; // в широком режиме панель очереди раскрыта
};

enum class settings_tab_t { general, playback, network, sync, pip, dependencies, updates, diagnostics };

struct main_ui_state_t {
    // Лобби
    std::array<char, 64> m_name{};
    std::array<char, 512> m_server{};
    std::array<char, 80> m_room_name{};
    std::array<char, 128> m_room_password{};
    std::array<char, 600> m_join_target{};
    std::array<char, 128> m_join_password{};
    bool m_create_public = false;
    bool m_create_pause_all = true;
    bool m_create_everyone_controls = true;
    bool m_lobby_initialized = false;

    // Комната
    std::array<char, 2048> m_add_link{};
    std::array<char, 256> m_search{};
    room_section_t m_section = room_section_t::watch;
    watch_layout_t m_watch;
    sidebar_tab_t m_tab = sidebar_tab_t::queue;
    seek_bar_state_t m_seek;
    int64_t m_controls_until_ms = 0;
    ImVec2 m_last_mouse{0, 0};
    bool m_fullscreen = false;
    bool m_in_pip = false;
    std::string m_drag_item;
    int64_t m_click_pause_at_ms = 0; // отложенная пауза по одиночному щелчку на видео

    // Настройки
    bool m_settings_open = false;
    settings_tab_t m_settings_tab = settings_tab_t::general;
    std::array<char, 512> m_proxy_url{};
    std::array<char, 1024> m_ytdlp_path{};
    std::array<char, 1024> m_js_path{};
    std::array<char, 1024> m_library_folder{};
    std::array<char, 80> m_room_settings_name{};
    std::array<char, 128> m_room_settings_password{};
    bool m_settings_initialized = false;
    bool m_room_settings_open = false;
    pshon::updater::updates_panel_t m_updates_panel;

    // Черновик фона комнаты: показывается как предпросмотр, пока открыт диалог настроек комнаты.
    std::optional<protocol::background_t> m_bg_draft;
    std::array<char, 128> m_owner_key{};
    std::array<char, 128> m_claim_key{};
    bool m_claim_open = false;
    bool m_companion_open = false;
    std::array<char, 2048> m_bg_url{};

    // Трансляция
    bool m_live_open = false;          // открыть диалог «Трансляция»
    bool m_live_initialized = false;   // поля диалога заполнены из настроек
    std::string m_live_source;
    std::string m_live_audio_app;
    bool m_live_include_own_audio = false;
    std::array<char, 80> m_live_name{};
    bool m_live_advanced = false;      // раскрыты «Расширенные параметры»
    float m_live_bitrate_mbps = 8.0f;
};

struct pip_ui_state_t {
    int64_t m_controls_until_ms = 0;
    ImVec2 m_last_mouse{-1, -1};
    seek_bar_state_t m_seek;
    bool m_hovered = false;
    // Прямоугольники элементов управления (в координатах окна) для hit-test перетаскивания.
    std::array<float, 4> m_controls_rect{0, 0, 0, 0};
    std::array<float, 4> m_top_rect{0, 0, 0, 0}; // кнопки «вернуться» и «закрыть»
    bool m_controls_visible = false;
    bool m_force_controls = false; // самотест: показать элементы управления без курсора
};

void draw_main_window(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests);

// Раздел «Эфиры» (live_view.cpp). Есть, только если сервер комнаты поддерживает трансляции.
bool streams_section_available(app_t& app);
// Панель раздела: свой эфир (запуск, остановка), список эфиров и их действия.
void draw_streams_panel(app_t& app, main_ui_state_t& state);
// Ряд над сценой раздела: состояние своего эфира и кнопка «начать или завершить свой эфир».
void draw_streams_toolbar(app_t& app, main_ui_state_t& state, float width);
// Сцена без открытого у себя эфира: что сейчас происходит и что можно сделать.
void draw_streams_stage_empty(app_t& app, main_ui_state_t& state, ImVec2 min, ImVec2 max);
void draw_live_dialog(app_t& app, main_ui_state_t& state);
// Индикатор своей трансляции в верхней панели (ничего, если трансляции нет).
void draw_live_indicator(app_t& app, main_ui_state_t& state);
// Ширина индикатора своей трансляции; 0 — трансляции нет.
float live_indicator_width(app_t& app);
// Текст поверх видео: почему трансляции не видно; пусто — показывать обычный текст.
std::string live_placeholder_text(app_t& app);
// Строки диагностики трансляции, которую сейчас показывает плеер (пусто — это не трансляция).
std::string live_diagnostics_text(app_t& app);
bool live_needs_animation(app_t& app);
#if PH_HAVE_LIVE
// Параметры трансляции из настроек (как в диалоге «Трансляция»).
client::live_start_options_t live_options_from_settings(app_t& app, const main_ui_state_t& state,
                                                        const capture::source_t* source);
#endif
void draw_pip_window(app_t& app, pip_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests);

// Нужна ли анимация (перерисовка без событий) — например, крутится индикатор загрузки.
bool main_needs_animation(app_t& app, const main_ui_state_t& state);

} // namespace ph::ui
