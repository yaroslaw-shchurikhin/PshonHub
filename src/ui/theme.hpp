#pragma once

#include "config/settings.hpp"

#include <imgui.h>

#include <filesystem>

// Централизованная система оформления: палитры тем, дизайн-токены (типографика, отступы,
// скругления, размеры элементов и раскладки) и общие элементы фирменного стиля.
// Представления не должны содержать собственных констант оформления.
namespace ph::ui {

struct palette_t {
    ImVec4 m_bg;            // основной фон окна
    ImVec4 m_panel;         // фон панелей
    ImVec4 m_elevated;      // фон элементов управления
    ImVec4 m_border;        // границы элементов
    ImVec4 m_text;          // основной текст
    ImVec4 m_text_dim;      // вторичный текст
    ImVec4 m_accent;        // активные элементы, основные кнопки, прогресс
    ImVec4 m_accent_hover;
    ImVec4 m_accent_text;   // текст на акцентном фоне
    ImVec4 m_success;
    ImVec4 m_warning;
    ImVec4 m_danger;
    ImVec4 m_video_bg;
    ImVec4 m_overlay;       // подложка элементов поверх видео
    ImVec4 m_logo_text;     // «Pshon»
};

// Дизайн-токены в логических пикселях (масштабируются через scaled()).
namespace tok {

// Типографика
inline constexpr float font_body = 15.0f;
inline constexpr float font_small = 13.0f;
inline constexpr float font_title = 19.0f;
inline constexpr float font_hero = 26.0f;
inline constexpr float font_logo = 21.0f;

// Отступы (шкала)
inline constexpr float space_2xs = 2.0f;
inline constexpr float space_xs = 4.0f;
inline constexpr float space_sm = 6.0f;
inline constexpr float space_md = 8.0f;
inline constexpr float space_lg = 10.0f;
inline constexpr float space_xl = 12.0f;
inline constexpr float space_2xl = 14.0f;
inline constexpr float space_3xl = 16.0f;
inline constexpr float space_4xl = 18.0f;
inline constexpr float space_5xl = 24.0f;
inline constexpr float space_6xl = 40.0f;

// Мелкие смещения
inline constexpr float icon_inline_offset = 5.0f;
inline constexpr float toast_pad_x = 18.0f;
inline constexpr float toast_pad_y = 9.0f;
inline constexpr float selection_bar = 3.0f;
inline constexpr float shadow_offset = 3.0f;
inline constexpr float badge_pad = 1.0f;
inline constexpr float toggle_inset = 2.5f;

// Скругления: фирменный стиль — сдержанные, почти прямые углы
inline constexpr float radius_sm = 3.0f;
inline constexpr float radius_md = 4.0f;
inline constexpr float radius_lg = 6.0f;
inline constexpr float radius_logo = 4.0f;

// Обводки
inline constexpr float stroke_bold = 3.0f;
inline constexpr float dot_sm = 4.0f;
inline constexpr float dot_md = 4.5f;
inline constexpr float dot_lg = 5.0f;

// Иконки и кнопки-иконки
inline constexpr float icon_inline = 16.0f;
inline constexpr float icon_sm = 26.0f;
inline constexpr float icon_md = 30.0f;
inline constexpr float icon_lg = 32.0f;
inline constexpr float icon_xl = 34.0f;
inline constexpr float icon_control = 36.0f;
inline constexpr float icon_primary = 40.0f;
inline constexpr float spinner = 12.0f;
inline constexpr float spinner_large = 18.0f;

// Поля и кнопки
inline constexpr float field_2xs = 80.0f;
inline constexpr float field_xs = 100.0f;
inline constexpr float field_sm = 110.0f;
inline constexpr float field_md = 240.0f;
inline constexpr float field_lg = 260.0f;
inline constexpr float field_xl = 320.0f;
inline constexpr float field_2xl = 360.0f;
inline constexpr float button_sm = 120.0f;
inline constexpr float button_md = 130.0f;
inline constexpr float button_lg = 200.0f;
inline constexpr float button_xl = 220.0f;

// Раскладка основного окна
inline constexpr float topbar_h = 52.0f;
inline constexpr float topbar_actions_w = 390.0f;
inline constexpr float topbar_reconnect_w = 120.0f; // добавка к правому блоку: «переподключение» и кнопка
inline constexpr float sidebar_w = 380.0f;
inline constexpr float sidebar_max_ratio = 0.45f;
inline constexpr float controls_h = 110.0f;
inline constexpr float statusbar_h = 28.0f;
inline constexpr float video_min_h = 120.0f;
inline constexpr float fullscreen_controls_h = 104.0f;
inline constexpr float placeholder_wrap = 520.0f;
inline constexpr float thumb_h = 54.0f;
inline constexpr float row_actions_w = 76.0f;
inline constexpr float row_text_reserve = 80.0f;
inline constexpr float input_action_w = 44.0f;

// Лобби
inline constexpr float lobby_w = 880.0f;
inline constexpr float lobby_profile_h = 150.0f;
inline constexpr float lobby_card_h = 300.0f;
inline constexpr float lobby_rooms_h = 200.0f;

// Диалоги
inline constexpr float dialog_room_w = 560.0f;
inline constexpr float dialog_live_w = 640.0f;
inline constexpr float dialog_live_label_w = 190.0f;
inline constexpr float settings_w = 820.0f;
inline constexpr float settings_h = 580.0f;
inline constexpr float settings_nav_w = 190.0f;
inline constexpr float settings_nav_row_h = 30.0f;
inline constexpr float preview_h = 150.0f;
inline constexpr float updates_label_w = 150.0f;

// Уведомления
inline constexpr float toast_w = 360.0f;
inline constexpr float toast_margin = 16.0f;
inline constexpr float toast_bottom = 48.0f;

// Полоса перемотки
inline constexpr float seek_h = 16.0f;
inline constexpr float seek_h_compact = 14.0f;
inline constexpr float seek_track = 4.0f;
inline constexpr float seek_track_active = 6.0f;
inline constexpr float seek_knob = 7.0f;
inline constexpr float seek_chapter_gap = 2.0f; // разрыв полосы между главами

// Громкость
inline constexpr float volume_w = 76.0f;
inline constexpr float volume_track = 3.0f;
inline constexpr float volume_knob = 5.0f;
inline constexpr float volume_knob_active = 6.5f;
inline constexpr float volume_expand_seconds = 0.15f;

// PiP
inline constexpr float pip_bar_h = 78.0f;
inline constexpr float pip_top_h = 44.0f;
inline constexpr float pip_top_actions_w = 72.0f;
inline constexpr float pip_title_min_w = 260.0f;
inline constexpr float pip_seek_buttons_min_w = 300.0f;
inline constexpr float pip_volume_min_w = 360.0f;
inline constexpr float pip_time_min_w = 440.0f;
inline constexpr float pip_volume_w = 80.0f;

// Прозрачность и анимация
inline constexpr float backdrop_panel_alpha = 0.78f; // панели поверх фона комнаты
inline constexpr float backdrop_fade_seconds = 0.35f;
inline constexpr float overlay_gradient_alpha = 0.82f;

} // namespace tok

struct fonts_t {
    ImFont* m_regular = nullptr;
    ImFont* m_semibold = nullptr;
};

const palette_t& palette();
config::theme_t current_theme();
void apply_theme(config::theme_t theme, float scale);
// Загружает шрифты в атлас текущего контекста ImGui.
fonts_t load_fonts(ImFontAtlas* atlas, const std::filesystem::path& resource_dir);
const fonts_t& fonts();

ImU32 color(const ImVec4& c, float alpha = 1.0f);
float scaled(float value);

// Фон комнаты активен: панели становятся полупрозрачными (только для текущего кадра окна).
void set_backdrop_active(bool active);
bool backdrop_active();
ImVec4 panel_color();    // m_panel с учётом полупрозрачности
ImVec4 window_color();   // m_bg с учётом полупрозрачности

// Текстовый логотип: «Pshon» обычным цветом и «Hub» на акцентной плашке.
void draw_logo(float font_size);

} // namespace ph::ui
