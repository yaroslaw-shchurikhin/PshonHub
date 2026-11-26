#include "ui/style.hpp"

#include "core/log.hpp"
#include "core/paths.hpp"

#include <array>
#include <fstream>
#include <iterator>
#include <map>
#include <vector>

namespace ph::ui {

namespace {

constexpr ImVec4 rgb(int r, int g, int b, float a = 1.0f) {
    return ImVec4(static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, a);
}

const palette_t k_dark = {
    rgb(14, 16, 21),      // bg
    rgb(22, 25, 32),      // panel
    rgb(31, 35, 44),      // elevated
    rgb(44, 49, 61),      // border
    rgb(230, 232, 238),   // text
    rgb(138, 145, 160),   // text dim
    rgb(124, 92, 255),    // accent
    rgb(146, 120, 255),   // accent hover
    rgb(255, 255, 255),   // accent text
    rgb(63, 185, 80),     // success
    rgb(210, 153, 34),    // warning
    rgb(248, 81, 73),     // danger
    rgb(0, 0, 0),         // video
    rgb(10, 11, 15, 0.72f),
};

const palette_t k_light = {
    rgb(242, 243, 246),
    rgb(255, 255, 255),
    rgb(236, 238, 242),
    rgb(222, 225, 231),
    rgb(26, 29, 36),
    rgb(100, 107, 120),
    rgb(106, 76, 240),
    rgb(126, 98, 250),
    rgb(255, 255, 255),
    rgb(26, 127, 55),
    rgb(154, 103, 0),
    rgb(207, 34, 46),
    rgb(0, 0, 0),
    rgb(10, 11, 15, 0.66f),
};

const palette_t* g_palette = &k_dark; // выбирается при смене темы, читается при отрисовке (GUI-поток)
// У каждого контекста ImGui (основное окно, PiP) собственный атлас и шрифты.
std::map<ImGuiContext*, fonts_t> g_fonts;

ImVec4 mix(const ImVec4& a, const ImVec4& b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

} // namespace

const palette_t& palette() {
    return *g_palette;
}

const fonts_t& fonts() {
    return g_fonts[ImGui::GetCurrentContext()];
}

ImU32 color(const ImVec4& c, float alpha) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * alpha));
}

void apply_theme(config::theme_t theme, float scale) {
    g_palette = theme == config::theme_t::light ? &k_light : &k_dark;
    const palette_t& p = *g_palette;
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.WindowRounding = 10.0f;
    style.ChildRounding = 10.0f;
    style.FrameRounding = 8.0f;
    style.PopupRounding = 10.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding = 8.0f;
    style.TabRounding = 8.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 0.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.WindowPadding = ImVec2(14, 14);
    style.FramePadding = ImVec2(10, 7);
    style.ItemSpacing = ImVec2(8, 8);
    style.ItemInnerSpacing = ImVec2(6, 6);
    style.CellPadding = ImVec2(6, 5);
    style.ScrollbarSize = 10.0f;
    style.GrabMinSize = 12.0f;
    style.IndentSpacing = 16.0f;
    style.SeparatorTextBorderSize = 1.0f;
    style.WindowTitleAlign = ImVec2(0.5f, 0.5f);

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = p.m_text;
    c[ImGuiCol_TextDisabled] = p.m_text_dim;
    c[ImGuiCol_WindowBg] = p.m_bg;
    c[ImGuiCol_ChildBg] = p.m_panel;
    c[ImGuiCol_PopupBg] = p.m_panel;
    c[ImGuiCol_Border] = p.m_border;
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = p.m_elevated;
    c[ImGuiCol_FrameBgHovered] = mix(p.m_elevated, p.m_border, 0.6f);
    c[ImGuiCol_FrameBgActive] = p.m_border;
    c[ImGuiCol_TitleBg] = p.m_panel;
    c[ImGuiCol_TitleBgActive] = p.m_panel;
    c[ImGuiCol_TitleBgCollapsed] = p.m_panel;
    c[ImGuiCol_MenuBarBg] = p.m_panel;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = p.m_border;
    c[ImGuiCol_ScrollbarGrabHovered] = mix(p.m_border, p.m_text_dim, 0.4f);
    c[ImGuiCol_ScrollbarGrabActive] = p.m_text_dim;
    c[ImGuiCol_CheckMark] = p.m_accent;
    c[ImGuiCol_SliderGrab] = p.m_accent;
    c[ImGuiCol_SliderGrabActive] = p.m_accent_hover;
    c[ImGuiCol_Button] = p.m_elevated;
    c[ImGuiCol_ButtonHovered] = mix(p.m_elevated, p.m_border, 0.7f);
    c[ImGuiCol_ButtonActive] = p.m_border;
    c[ImGuiCol_Header] = mix(p.m_elevated, p.m_accent, 0.18f);
    c[ImGuiCol_HeaderHovered] = mix(p.m_elevated, p.m_accent, 0.28f);
    c[ImGuiCol_HeaderActive] = mix(p.m_elevated, p.m_accent, 0.4f);
    c[ImGuiCol_Separator] = p.m_border;
    c[ImGuiCol_SeparatorHovered] = p.m_accent;
    c[ImGuiCol_SeparatorActive] = p.m_accent;
    c[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ResizeGripHovered] = p.m_accent;
    c[ImGuiCol_ResizeGripActive] = p.m_accent;
    c[ImGuiCol_Tab] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabHovered] = p.m_elevated;
    c[ImGuiCol_TabSelected] = p.m_elevated;
    c[ImGuiCol_TabSelectedOverline] = p.m_accent;
    c[ImGuiCol_TabDimmed] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabDimmedSelected] = p.m_elevated;
    c[ImGuiCol_TableHeaderBg] = p.m_elevated;
    c[ImGuiCol_TableBorderLight] = p.m_border;
    c[ImGuiCol_TableBorderStrong] = p.m_border;
    c[ImGuiCol_TextSelectedBg] = mix(p.m_panel, p.m_accent, 0.45f);
    c[ImGuiCol_NavCursor] = p.m_accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, theme == config::theme_t::light ? 0.25f : 0.55f);
    c[ImGuiCol_PlotHistogram] = p.m_accent;

    style.FontSizeBase = size::k_body;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    ImGui::GetStyle() = style;
}

fonts_t load_fonts(ImFontAtlas* atlas, const std::filesystem::path& resource_dir) {
    const auto load = [&](const std::filesystem::path& file) -> ImFont* {
        std::error_code ec;
        if (!std::filesystem::exists(file, ec)) {
            return nullptr;
        }
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        return atlas->AddFontFromFileTTF(path_to_utf8(file).c_str(), size::k_body, &cfg);
    };
    // Запасные шрифты для иероглифов и прочих письменностей. Глифы растеризуются по
    // требованию (ImGui 1.92), поэтому крупный файл не раздувает атлас.
    static constexpr std::array k_fallbacks = {
#if defined(__APPLE__)
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        "/System/Library/Fonts/AppleSDGothicNeo.ttc",
#elif defined(_WIN32)
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\malgun.ttf",
        "C:\\Windows\\Fonts\\YuGothR.ttc",
#else
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
#endif
    };
    // Файлы запасных шрифтов читаются один раз и разделяются между начертаниями.
    static std::vector<std::vector<char>> fallback_data;
    if (fallback_data.empty()) {
        for (const char* path : k_fallbacks) {
            std::ifstream in(path, std::ios::binary);
            if (in) {
                fallback_data.emplace_back(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
        }
    }
    const auto merge_fallbacks = [&] {
        for (auto& data : fallback_data) {
            ImFontConfig cfg;
            cfg.MergeMode = true;
            cfg.FontDataOwnedByAtlas = false;
            atlas->AddFontFromMemoryTTF(data.data(), static_cast<int>(data.size()), size::k_body, &cfg);
        }
    };

    fonts_t out;
    out.m_regular = load(resource_dir / "fonts" / "Inter-Regular.ttf");
    if (!out.m_regular) {
        log::warn("ui", "bundled font not found in {}, using ImGui default font", path_to_utf8(resource_dir));
        out.m_regular = atlas->AddFontDefault();
    }
    merge_fallbacks();
    out.m_semibold = load(resource_dir / "fonts" / "Inter-SemiBold.ttf");
    if (out.m_semibold) {
        merge_fallbacks();
    } else {
        out.m_semibold = out.m_regular;
    }
    g_fonts[ImGui::GetCurrentContext()] = out;
    return out;
}

} // namespace ph::ui
