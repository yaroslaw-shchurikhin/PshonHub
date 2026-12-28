#pragma once

#include "media/source.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ph::ui {

// Иконки — геометрия Lucide (сетка 24, штрих 2, круглые концы и стыки), см. LICENSES.md.
enum class icon_t {
    play, pause, next, back10, forward10, volume, mute, pip, fullscreen, exit_fullscreen, settings, queue, search,
    users, link, plus, close, trash, copy, refresh, live, lock, crown, chevron_down, expand_main, drag, play_next,
    info, warning, repeat, repeat_one, shuffle, history, sliders, ellipsis, log_out, alert, chevron_right, wide,
    layout_grid, layout_focus, make_main, film, move, resize, detach, pin, return_to_room, eye, eye_off,
    chat, shield, star, clock, check, bookmark, bookmark_plus, list_plus, arrow_up, globe,
    count_
};

// Иконка в квадрате size×size (min — левый верхний угол). Цвет должен быть непрозрачным:
// штрихи и круглые стыки перекрываются.
void draw_icon(ImDrawList* dl, icon_t icon, ImVec2 min, float size, ImU32 col);

struct icon_button_options_t {
    float m_size = tok::control_h;    // сторона кнопки до масштабирования
    float m_icon = tok::icon;         // видимый контур иконки до масштабирования
    const char* m_tooltip = nullptr;  // название действия и клавиша
    const char* m_disabled_tooltip = nullptr; // причина недоступности (иначе — m_tooltip)
    bool m_active = false;            // выбранное состояние: акцентная иконка и подложка
    bool m_filled = false;            // залитый акцентный круг (главная кнопка)
    bool m_disabled = false;
    bool m_on_overlay = false;        // поверх видео: светлая иконка независимо от темы
};

bool icon_button(const char* id, icon_t icon, const icon_button_options_t& options = {});

// Кнопка с иконкой и подписью (панели инструментов). Без подписи — квадратная, как icon_button.
struct icon_text_button_options_t {
    std::optional<icon_t> m_icon;     // иконка слева (контур tok::icon_sm)
    const char* m_tooltip = nullptr;
    const char* m_disabled_tooltip = nullptr;
    bool m_active = false;            // выбранное состояние: подложка с оттенком акцента и акцентная иконка
    bool m_primary = false;           // основное действие: акцентная заливка
    bool m_secondary = false;         // второстепенное действие: нейтральная серая подложка
    bool m_live = false;              // идёт свой эфир: подложка с оттенком m_danger
    bool m_dot = false;               // точка эфира перед подписью
    bool m_chevron = false;           // стрелка вниз после подписи: кнопка открывает список
    bool m_disabled = false;
};
float icon_text_button_width(std::string_view label, const icon_text_button_options_t& options);
bool icon_text_button(const char* id, std::string_view label, const icon_text_button_options_t& options);

// У последнего элемента клавиатурный фокус и его рамка видна (фокус получен клавиатурой, а не щелчком).
bool item_keyboard_focused();

// Кнопка «⋯», открывающая меню. true — меню открыто, вызывающий заполняет его и вызывает EndPopup().
bool menu_button(const char* id, const char* tooltip, const icon_button_options_t& options = {});

// Клавиатурный фокус последнего элемента (для собственных виджетов на InvisibleButton).
void focus_ring(ImVec2 min, ImVec2 max, float rounding, bool on_overlay = false);

// Полоса перемотки. Возвращает позицию, если пользователь отпустил ползунок или кликнул.
struct seek_bar_state_t {
    bool m_dragging = false;
    double m_drag_value = 0;
};
// Разметка полосы: главы (разрывы и название в подсказке) и отрезки, которые комната пропускает.
struct seek_marks_t {
    std::span<const media::chapter_t> m_chapters;
    std::span<const media::skip_segment_t> m_segments;
    bool m_behind_end = false; // полоса — окно эфира: подсказка показывает отставание от края («−2:00»)
};
std::optional<double> seek_bar(const char* id, seek_bar_state_t& state, double position, double duration,
                               double buffered_until, bool enabled, bool on_overlay, const seek_marks_t& marks = {});

// Активная заставка или титры по разметке глав (опенинг / эндинг) и кнопка быстрого пропуска поверх видео.
struct skip_chapter_t {
    const char* m_label = "";
    const char* m_short_label = "";
    double m_end = 0;
};
std::optional<skip_chapter_t> active_skip_chapter(std::span<const media::chapter_t> chapters, double position);
bool skip_chapter_overlay_button(const char* id, const char* label, ImVec2 max_corner, float max_width, bool compact,
                                 bool enabled, const char* tooltip, bool* out_hovered = nullptr);

// Громкость в духе YouTube: кнопка динамика, справа от неё при наведении выдвигается тонкий
// ползунок (значение — в подсказке). Колесо мыши над элементом меняет громкость на шаг.
struct volume_control_options_t {
    double m_max = 100.0;
    double m_wheel_step = 5.0;
    bool m_muted = false;
    bool m_on_overlay = false;           // поверх видео: светлые иконка и ползунок независимо от темы
    float m_button_size = tok::control_h; // до масштабирования
    float m_slider_width = tok::volume_w;
    const char* m_tooltip = nullptr;     // подсказка кнопки динамика
};
struct volume_control_result_t {
    bool m_toggle_mute = false;
    std::optional<double> m_volume;      // новое значение, если пользователь его изменил
};
volume_control_result_t volume_control(const char* id, double volume, const volume_control_options_t& options = {});

// Время «позиция / длительность» в блоке стабильной ширины: цифры в ячейках одной ширины
// (табличные цифры), позиция выровнена по правому краю своей ячейки. Ширина рассчитана на
// формат длительности, поэтому 0:59 → 1:00 не сдвигает соседние элементы.
void time_readout(double position, double duration, ImU32 col, float height);

// Выпадающий список со стрелкой chevron-down вместо треугольника ImGui; длинное значение обрезается
// многоточием. Пара — ImGui::EndCombo().
bool begin_combo(const char* id, std::string_view preview, ImGuiComboFlags flags = 0);

// Раскрывающийся раздел: chevron и полужирная подпись во всю ширину, без заливки. open == nullptr —
// состояние хранится в ImGui. Возвращает, раскрыт ли раздел.
bool disclosure(const char* id, std::string_view label, bool* open = nullptr);

bool toggle(const char* id, bool* value);
// Переключатель с подписью: вся строка — одна цель щелчка. hint — пояснение мелким текстом ниже.
bool toggle_row(const char* id, const char* label, bool* value, const char* hint = nullptr);
void spinner(const char* id, float radius, ImU32 col);
bool accent_button(const char* label, ImVec2 size = ImVec2(0, 0), bool enabled = true);
void text_dim(std::string_view text);
void text_meta(std::string_view text);              // 13 px, вторичный цвет
void field_label(std::string_view text);            // подпись над полем
// Строка с многоточием; при обрезке подсказка показывает текст целиком.
void text_ellipsis(std::string_view text, float max_width);
void screen_title(std::string_view text);           // 20 px
void section_title(std::string_view text);          // 16 px
void status_dot(ImU32 col, float radius = tok::dot_r);
// Ошибка с коротким заголовком и пояснением (иконка circle-alert).
void error_block(std::string_view title, std::string_view detail);
// Предупреждение с тонкой полосой слева.
void notice_block(std::string_view text, const ImVec4& edge);

// Модальный диалог без системного заголовка: по центру окна, не шире и не выше рабочей области.
bool begin_dialog(const char* name, float width);
// Заголовок диалога 20 px и кнопка закрытия. true — пользователь закрыл диалог (кнопка или Esc).
bool dialog_header(std::string_view title);
// Горизонтальная граница между зонами во всю ширину окна.
void zone_divider();

} // namespace ph::ui
