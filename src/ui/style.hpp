#pragma once

#include "config/settings.hpp"

#include <imgui.h>

#include <filesystem>

namespace ph::ui {

struct palette_t {
    ImVec4 m_bg;
    ImVec4 m_panel;
    ImVec4 m_elevated;
    ImVec4 m_border;
    ImVec4 m_text;
    ImVec4 m_text_dim;
    ImVec4 m_accent;
    ImVec4 m_accent_hover;
    ImVec4 m_accent_text;
    ImVec4 m_success;
    ImVec4 m_warning;
    ImVec4 m_danger;
    ImVec4 m_video_bg;
    ImVec4 m_overlay; // подложка элементов поверх видео
};

struct fonts_t {
    ImFont* m_regular = nullptr;
    ImFont* m_semibold = nullptr;
};

namespace size {
inline constexpr float k_body = 15.0f;
inline constexpr float k_small = 13.0f;
inline constexpr float k_title = 19.0f;
inline constexpr float k_hero = 26.0f;
} // namespace size

const palette_t& palette();
void apply_theme(config::theme_t theme, float scale);
// Загружает шрифты в атлас текущего контекста ImGui.
fonts_t load_fonts(ImFontAtlas* atlas, const std::filesystem::path& resource_dir);
const fonts_t& fonts();

ImU32 color(const ImVec4& c, float alpha = 1.0f);

} // namespace ph::ui
