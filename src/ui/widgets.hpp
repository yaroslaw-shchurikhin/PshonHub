#pragma once

#include "media/source.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ph::ui {

enum class icon_t {
    play, pause, next, back10, forward10, volume, mute, pip, fullscreen, exit_fullscreen, settings, queue, search,
    users, link, plus, close, trash, copy, refresh, live, lock, crown, chevron_down, expand_main, drag, play_next,
    info, warning, repeat, repeat_one, shuffle, history
};

// Векторная иконка внутри квадрата (min — левый верхний угол).
void draw_icon(ImDrawList* dl, icon_t icon, ImVec2 min, float size, ImU32 col);

struct icon_button_options_t {
    float m_size = tok::icon_lg;   // сторона кнопки до масштабирования
    const char* m_tooltip = nullptr;
    bool m_active = false;         // подсветка акцентом (включённый режим)
    bool m_filled = false;         // залитый акцентный круг (главная кнопка)
    bool m_disabled = false;
    bool m_on_overlay = false;     // поверх видео: светлый цвет иконки
};

bool icon_button(const char* id, icon_t icon, const icon_button_options_t& options = {});

// Полоса перемотки. Возвращает позицию, если пользователь отпустил ползунок или кликнул.
struct seek_bar_state_t {
    bool m_dragging = false;
    double m_drag_value = 0;
};
// Разметка полосы: главы (разрывы и название в подсказке) и отрезки, которые комната пропускает.
struct seek_marks_t {
    std::span<const media::chapter_t> m_chapters;
    std::span<const media::skip_segment_t> m_segments;
};
std::optional<double> seek_bar(const char* id, seek_bar_state_t& state, double position, double duration,
                               double buffered_until, bool enabled, float height, const seek_marks_t& marks = {});

// Громкость в духе YouTube: кнопка динамика, справа от неё при наведении выдвигается тонкий
// ползунок (значение — в подсказке). Колесо мыши над элементом меняет громкость на шаг.
struct volume_control_options_t {
    double m_max = 100.0;
    double m_wheel_step = 5.0;
    bool m_muted = false;
    bool m_on_overlay = false;           // поверх видео: светлые иконка и ползунок независимо от темы
    float m_button_size = tok::icon_lg;  // до масштабирования
    float m_slider_width = tok::volume_w;
    const char* m_tooltip = nullptr;     // подсказка кнопки динамика
};
struct volume_control_result_t {
    bool m_toggle_mute = false;
    std::optional<double> m_volume;      // новое значение, если пользователь его изменил
};
volume_control_result_t volume_control(const char* id, double volume, const volume_control_options_t& options = {});

bool toggle(const char* id, bool* value);
void spinner(const char* id, float radius, ImU32 col);
bool accent_button(const char* label, ImVec2 size = ImVec2(0, 0), bool enabled = true);
void text_dim(std::string_view text);
void text_ellipsis(std::string_view text, float max_width);
void section_title(std::string_view text);
void status_dot(ImU32 col, float radius = tok::dot_sm);

} // namespace ph::ui
