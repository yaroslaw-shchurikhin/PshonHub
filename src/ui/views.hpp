#pragma once

#include "client/broadcast_layout.hpp"
#include "ui/app.hpp"
#include "ui/widgets.hpp"

#include <imgui.h>
#include <pshon/updater/imgui_panel.hpp>

#include <array>
#include <cfloat>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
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
    bool m_exit_fullscreen = false;
    bool m_close_pip = false;
    bool m_focus_main = false;
    bool m_theme_changed = false;
    bool m_apply_pip_window = false; // прозрачность/«поверх всех» изменены
    bool m_open_background_file = false; // системный диалог выбора изображения фона
    ImVec2 m_video_size_px{0, 0};    // нужный размер текстуры видео
    // Плитки эфиров, открытых у себя, по id просмотра: место кадра в окне и нужный размер текстуры
    // (пиксели кадрового буфера). Пусто — плиток не видно.
    struct tile_t {
        ImVec2 m_pos_px{0, 0};
        ImVec2 m_size_px{0, 0};
    };
    std::map<uint64_t, tile_t> m_tiles;
    // Отдельное окно эфира: поставить поверх остальных или снять (только это окно).
    std::optional<bool> m_set_on_top;
    // Когда окну понадобится кадр без событий ввода (0 — не понадобится): скрыть управление кадром после
    // покоя указателя. Перерисовки до этого момента не нужны — отрисовка остаётся по событиям.
    int64_t m_redraw_at_ms = 0;
};

// Управление поверх кадра «Эфиров» (плитка или отдельное окно): видно при движении указателя над
// кадром, пока указатель над кнопками или в них клавиатурный фокус; после покоя гаснет. Только
// состояние интерфейса этого клиента.
struct video_overlay_state_t {
    int64_t m_awake_until_ms = 0; // видно до этого момента (последнее движение указателя или фокус)
    int64_t m_fade_from_ms = 0;   // начало угасания; 0 — не гаснет
    ImVec2 m_last_mouse{-FLT_MAX, -FLT_MAX};
    float m_alpha = 0;            // непрозрачность в последнем кадре: 0 — скрыто
    bool m_focused = false;       // в последнем кадре клавиатурный фокус был на кнопке управления
};

enum class sidebar_tab_t { queue, search, history, members, chat };
enum class queue_view_t { queue, deferred };
// Разделы комнаты в верхней панели. Переключение раздела — только навигация: эфир не открывается
// и команды воспроизведения комнате не отправляются (действия эфиров — app_t::run_stream_action).
enum class room_section_t { watch, streams, streamers };
// Раскладка раздела «Смотреть вместе». Хранится только у этого клиента: не уходит на сервер и не
// влияет на раздел «Эфиры», плеер и воспроизведение комнаты.
struct watch_layout_t {
    bool m_wide = false;       // широкий режим: плеер на всю ширину, очередь под ним
    bool m_queue_open = false; // в широком режиме панель очереди раскрыта
};

enum class settings_tab_t { general, playback, network, sync, pip, dependencies, updates, diagnostics };
enum class room_switcher_action_t { none, join_id, create };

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
    std::array<char, 256> m_history_search{};
    std::array<char, 512> m_streamer_input{};
    std::string m_streamer_filter;
    std::string m_streamer_error;
    room_section_t m_section = room_section_t::watch;
    watch_layout_t m_watch;
    // Кадры плиток эфиров по id просмотра (заполняет цикл отрисовки перед кадром окна).
    std::map<uint64_t, video_frame_t> m_tile_frames;
    // Кадр локального предпросмотра своего эфира (до старта в диалоге или на плитке сцены).
    video_frame_t m_own_preview_frame;
    // Управление поверх кадров сцены «Эфиров» по id плитки (у миниатюр его нет).
    std::map<client::tile_id_t, video_overlay_state_t> m_tile_overlays;
    bool m_streams_list_open = false;    // запрос открыть список «В эфире» (подсказка пустой сцены, самотест)
    bool m_streams_list_visible = false; // список «В эфире» показан в последнем кадре
    // Миниатюру выбрали клавиатурой: фокус — на первую кнопку управления нового главного кадра.
    std::optional<client::tile_id_t> m_focus_overlay;
    // Плитку «Эфиров» тащат в свободной раскладке: за верхнюю полосу (сдвиг) или за ручку (размер).
    // Только жест интерфейса: место плитки хранит client::broadcast_layout_t.
    struct tile_drag_t {
        client::tile_id_t m_tile;
        bool m_resize = false;
        bool m_moved = false;
        ImVec2 m_mouse{0, 0};    // курсор в начале жеста
        ImVec2 m_pos{0, 0};      // плитка в начале жеста, пиксели сцены
        ImVec2 m_size{0, 0};
    };
    std::optional<tile_drag_t> m_tile_drag;
    sidebar_tab_t m_tab = sidebar_tab_t::queue;
    queue_view_t m_queue_view = queue_view_t::queue;
    std::array<char, 256> m_deferred_filter{};
    std::set<std::string> m_expanded_deferred;
    seek_bar_state_t m_seek;
    int64_t m_controls_until_ms = 0;
    ImVec2 m_last_mouse{0, 0};
    bool m_fullscreen = false;
    std::optional<uint64_t> m_fullscreen_watch; // id просмотра эфира во весь экран (nullopt — общее видео)
    std::optional<uint64_t> m_hovered_watch;    // плитка эфира под указателем на сцене «Эфиров»
    bool m_in_pip = false;
    std::string m_drag_item;
    // Предпросмотр места вставки при перетаскивании видео или блока в очереди.
    struct queue_drop_preview_t {
        size_t m_insert_before = 0;
        bool m_in_group = false;
        std::string m_target_group_key;
        std::string m_target_group_title;
        std::string m_caption;
    };
    std::optional<queue_drop_preview_t> m_queue_drop;
    std::set<std::string> m_expanded_groups; // раскрытые блоки плейлистов и сериалов в очереди
    std::map<std::string, std::array<char, 128>> m_group_filters; // быстрый фильтр внутри больших блоков очереди
    int64_t m_click_pause_at_ms = 0; // отложенная пауза по одиночному щелчку на видео
    bool m_chat_follow = true;
    uint64_t m_chat_seen_revision = 0;
    size_t m_chat_seen_visible = 0;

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
    bool m_live_dialog_visible = false; // диалог «Трансляция» открыт в последнем кадре
    bool m_live_dialog_preview = true;  // показывать предпросмотр внутри диалога
    bool m_live_initialized = false;   // поля диалога заполнены из настроек
    std::string m_live_source;
    std::string m_live_audio_app;
    bool m_live_include_own_audio = false;
    std::array<char, 80> m_live_name{};
    bool m_live_advanced = false;      // раскрыты «Расширенные параметры»
    float m_live_bitrate_mbps = 8.0f;

    // Быстрое переключение комнат (поповер в шапке)
    std::string m_ui_room_id;
    bool m_room_switcher_request_open = false;
    bool m_room_switcher_focus_filter = false;
    bool m_room_switcher_visible = false;
    ImVec2 m_switcher_anchor{0, 0};
    std::array<char, 128> m_switcher_filter{};
    std::string m_switcher_pw_room;
    std::array<char, 128> m_switcher_pw{};
    bool m_switcher_pw_focus = false;
    room_switcher_action_t m_switcher_action = room_switcher_action_t::none;
    std::array<char, 256> m_switcher_join_target{};
    std::array<char, 128> m_switcher_join_pw{};
    std::array<char, 80> m_switcher_create_name{};
    std::array<char, 128> m_switcher_create_pw{};
    bool m_switcher_create_public = true;
    bool m_switcher_create_persistent = true;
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

// Отдельное окно ОС с одним эфиром (просмотр m_watch из app.broadcasts()). Состояние окна — у оконного
// слоя: кадр, «поверх остальных» и почему это недоступно.
struct detached_ui_state_t {
    uint64_t m_watch = 0;
    video_frame_t m_frame;
    video_overlay_state_t m_overlay;
    bool m_fullscreen = false;
    bool m_on_top = false;
    std::string m_on_top_unsupported; // пусто — «поверх остальных» доступно
};
// Окно эфира: кадр с исходными пропорциями, подпись с именем автора и управление поверх кадра (звук у
// себя, поверх остальных, вернуть в комнату). Действия меняют только место показа и звук этого эфира у
// себя: тот же просмотр и поток.
void draw_detached_window(app_t& app, detached_ui_state_t& state, window_requests_t& requests);
bool detached_needs_animation(app_t& app, const detached_ui_state_t& state);

// Раздел «Стримеры» (streamers_view.cpp). Есть, если сервер поддерживает расширение "streamers".
bool streamers_section_available(app_t& app);
void draw_streamers_section(app_t& app, main_ui_state_t& state, ImVec2 size);

// Раздел «Эфиры» (live_view.cpp). Есть, только если сервер комнаты поддерживает трансляции.
bool streams_section_available(app_t& app);
// Ряд над сценой раздела: раскладка, «В эфире · N» (список эфиров комнаты поверх сцены и их действия),
// общее видео и свой эфир (начать, параметры, завершить). Сцену список не сдвигает.
void draw_streams_toolbar(app_t& app, main_ui_state_t& state, float width);
// Сцена без открытого у себя эфира: что сейчас происходит и что можно сделать.
void draw_streams_stage_empty(app_t& app, main_ui_state_t& state, ImVec2 min, ImVec2 max);
// Сцена с плитками по раскладке app.broadcast_layout(): эфиры, открытые у себя, и общее видео (кадр
// плеера комнаты — frame). Кадр — с исходными пропорциями, без заголовка: подпись с именем внизу и
// управление поверх верха кадра. Плитка не управляет комнатой: у неё звук у себя, «сделать главным»
// (кроме свободной раскладки), у эфира — «в отдельное окно», у общего видео — «убрать из своей
// раскладки». В главном кадре остальные — миниатюрами под ним, выбор миниатюры делает её главной. В
// свободной раскладке плитку двигают за верхнюю полосу и меняют размер ручкой в углу; меняется только
// её место в раскладке.
void draw_broadcast_stage(app_t& app, main_ui_state_t& state, const video_frame_t& frame, ImVec2 size,
                          window_requests_t& requests);
// Полноэкранный просмотр чужого эфира в главном окне: кадр на весь экран, подпись, звук и выход.
void draw_broadcast_fullscreen(app_t& app, main_ui_state_t& state, uint64_t watch_id, window_requests_t& requests);
// Размеры плиток сцены при текущем масштабе: промежуток, верхняя полоса, минимум свободной плитки,
// видимая часть полосы, ширина миниатюры (по ним же самотест находит плитки и их ручки).
client::tile_metrics_t broadcast_tile_metrics();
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
