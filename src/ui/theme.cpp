#include "ui/theme.hpp"
#include <pshon/ui/ui.hpp>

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

// Фирменная тёмная палитра PshonHub: чёрный фон, оранжевый акцент.
const palette_t k_dark = {
    rgb(0x00, 0x00, 0x00),        // основной фон
    rgb(0x15, 0x15, 0x15),        // панели
    rgb(0x22, 0x22, 0x22),        // элементы управления
    rgb(0x33, 0x33, 0x33),        // границы
    rgb(0xFF, 0xFF, 0xFF),        // основной текст
    rgb(0xAA, 0xAA, 0xAA),        // вторичный текст
    rgb(0xFF, 0x99, 0x00),        // акцент
    rgb(0xFF, 0xAD, 0x33),        // акцент при наведении
    rgb(0x00, 0x00, 0x00),        // текст на акценте
    rgb(0x3F, 0xB9, 0x50),        // успех
    rgb(0xFF, 0xC1, 0x07),        // предупреждение
    rgb(0xF0, 0x47, 0x47),        // ошибка
    rgb(0x00, 0x00, 0x00),        // видео
    rgb(0x00, 0x00, 0x00, 0.72f), // подложка поверх видео
    rgb(0xFF, 0xFF, 0xFF),        // поверх видео
    rgb(0xFF, 0xFF, 0xFF),        // «Pshon»
};

// Светлый вариант с тем же акцентом.
const palette_t k_light = {
    rgb(0xF2, 0xF2, 0xF2),
    rgb(0xFF, 0xFF, 0xFF),
    rgb(0xE8, 0xE8, 0xE8),
    rgb(0xD6, 0xD6, 0xD6),
    rgb(0x11, 0x11, 0x11),
    rgb(0x66, 0x66, 0x66),
    rgb(0xF2, 0x8C, 0x00),
    rgb(0xFF, 0x99, 0x00),
    rgb(0x00, 0x00, 0x00),
    rgb(0x1A, 0x7F, 0x37),
    rgb(0x9A, 0x67, 0x00),
    rgb(0xCF, 0x22, 0x2E),
    rgb(0x00, 0x00, 0x00),
    rgb(0x00, 0x00, 0x00, 0.66f),
    rgb(0xFF, 0xFF, 0xFF),
    rgb(0x11, 0x11, 0x11),
};

const palette_t* g_palette = &k_dark; // выбирается при смене темы, читается при отрисовке (GUI-поток)
config::theme_t g_theme = config::theme_t::dark;
bool g_backdrop = false;
// У каждого контекста ImGui (основное окно, PiP) собственный атлас и шрифты.
std::map<ImGuiContext*, fonts_t> g_fonts;

ImVec4 blend(const ImVec4& a, const ImVec4& b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

} // namespace

const palette_t& palette() {
    return *g_palette;
}

const fonts_t& fonts() {
    return g_fonts[ImGui::GetCurrentContext()];
}

config::theme_t current_theme() {
    return g_theme;
}

float scaled(float value) {
    return value * ImGui::GetStyle().FontScaleDpi;
}

void set_backdrop_active(bool active) {
    g_backdrop = active;
}

bool backdrop_active() {
    return g_backdrop;
}

ImVec4 panel_color() {
    ImVec4 c = g_palette->m_panel;
    if (g_backdrop) {
        c.w *= tok::backdrop_panel_alpha;
    }
    return c;
}

ImVec4 window_color() {
    ImVec4 c = g_palette->m_bg;
    if (g_backdrop) {
        c.w = 0.0f; // окно прозрачно — виден фон комнаты
    }
    return c;
}

void draw_logo(float font_size) {
    const palette_t& p = *g_palette;
    ImGui::PushFont(fonts().m_semibold, font_size);
    const char* first = "Pshon";
    const char* second = "Hub";
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 first_size = ImGui::CalcTextSize(first);
    const ImVec2 second_size = ImGui::CalcTextSize(second);
    const float pad_x = scaled(tok::space_xs);
    const float pad_y = scaled(tok::space_hair) * 0.5f;
    const float gap = scaled(tok::space_hair);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddText(pos, color(p.m_logo_text), first);
    const ImVec2 badge_min(pos.x + first_size.x + gap, pos.y - pad_y);
    const ImVec2 badge_max(badge_min.x + second_size.x + pad_x * 2, pos.y + second_size.y + pad_y);
    dl->AddRectFilled(badge_min, badge_max, color(p.m_accent), scaled(tok::radius_sm));
    dl->AddText(ImVec2(badge_min.x + pad_x, pos.y), color(p.m_accent_text), second);
    ImGui::Dummy(ImVec2(badge_max.x - pos.x, first_size.y));
    ImGui::PopFont();
}

void push_role(text_role_t role) {
    const fonts_t& f = fonts();
    switch (role) {
    case text_role_t::screen: ImGui::PushFont(f.m_semibold, tok::font_screen); return;
    case text_role_t::section: ImGui::PushFont(f.m_semibold, tok::font_section); return;
    case text_role_t::body: ImGui::PushFont(f.m_regular, tok::font_body); return;
    case text_role_t::body_strong: ImGui::PushFont(f.m_semibold, tok::font_body); return;
    case text_role_t::meta: ImGui::PushFont(f.m_regular, tok::font_meta); return;
    case text_role_t::tab: ImGui::PushFont(f.m_regular, tok::font_tab); return;
    case text_role_t::tab_strong: ImGui::PushFont(f.m_semibold, tok::font_tab); return;
    }
}

ImVec4 mix(const ImVec4& a, const ImVec4& b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1.0f);
}

ImVec4 readable_name_color(uint32_t value, const palette_t& p) {
    const ImVec4 c(static_cast<float>((value >> 16) & 0xFF) / 255.0f,
                   static_cast<float>((value >> 8) & 0xFF) / 255.0f,
                   static_cast<float>(value & 0xFF) / 255.0f, 1.0f);
    const auto lum = [](const ImVec4& v) { return 0.2126f * v.x + 0.7152f * v.y + 0.0722f * v.z; };
    const float l = lum(c);
    const float bg_l = lum(p.m_bg);
    const float text_l = lum(p.m_text);
    if (bg_l < 0.5f) {
        constexpr float k_min_dark_l = 0.35f;
        if (l < k_min_dark_l && text_l > l) {
            const float t = std::clamp((k_min_dark_l - l) / (text_l - l), 0.0f, 1.0f);
            return mix(c, p.m_text, t);
        }
    } else {
        constexpr float k_max_light_l = 0.45f;
        if (l > k_max_light_l && l > text_l) {
            const float t = std::clamp((l - k_max_light_l) / (l - text_l), 0.0f, 1.0f);
            return mix(c, p.m_text, t);
        }
    }
    return c;
}

ImU32 color(const ImVec4& c, float alpha) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * alpha));
}

void apply_theme(config::theme_t theme, float scale) {
    g_palette = theme == config::theme_t::light ? &k_light : &k_dark;
    g_theme = theme;
    const palette_t& p = *g_palette;
    ImGuiStyle style = pshon::ui::make_style({
        .m_dark = true,
        .m_window_radius = tok::radius_lg,
        .m_frame_radius = tok::radius_md,
        .m_popup_radius = tok::radius_md,
        .m_scrollbar_radius = tok::radius_sm,
        .m_grab_radius = tok::radius_sm,
        .m_tab_radius = tok::radius_sm,
        .m_window_padding = ImVec2(tok::space_lg, tok::space_lg),
        .m_frame_padding = ImVec2(tok::space_md, (tok::control_h - tok::font_body) * 0.5f),
        .m_item_spacing = ImVec2(tok::space_sm, tok::space_sm),
        .m_cell_padding = ImVec2(tok::space_sm, tok::space_xs),
    });
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 0.0f;
    style.PopupBorderSize = tok::line;
    style.FrameBorderSize = 0.0f;
    // Высота полей и кнопок — tok::control_h при основном шрифте.
    style.ItemInnerSpacing = ImVec2(tok::space_sm, tok::space_xs);
    style.ScrollbarSize = tok::space_sm;
    style.GrabMinSize = tok::space_xs; // узкий ползунок меньше перекрывает значение в поле
    style.IndentSpacing = tok::space_lg;
    style.SeparatorTextBorderSize = tok::line;
    style.SeparatorTextPadding = ImVec2(0.0f, tok::space_xs);
    style.DisabledAlpha = 0.45f;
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
    c[ImGuiCol_FrameBgHovered] = blend(p.m_elevated, p.m_border, 0.6f);
    c[ImGuiCol_FrameBgActive] = p.m_border;
    c[ImGuiCol_TitleBg] = p.m_panel;
    c[ImGuiCol_TitleBgActive] = p.m_panel;
    c[ImGuiCol_TitleBgCollapsed] = p.m_panel;
    c[ImGuiCol_MenuBarBg] = p.m_panel;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = p.m_border;
    c[ImGuiCol_ScrollbarGrabHovered] = blend(p.m_border, p.m_text_dim, 0.4f);
    c[ImGuiCol_ScrollbarGrabActive] = p.m_text_dim;
    c[ImGuiCol_CheckMark] = p.m_accent;
    c[ImGuiCol_SliderGrab] = p.m_accent;
    c[ImGuiCol_SliderGrabActive] = p.m_accent_hover;
    c[ImGuiCol_Button] = p.m_elevated;
    c[ImGuiCol_ButtonHovered] = blend(p.m_elevated, p.m_border, 0.7f);
    c[ImGuiCol_ButtonActive] = p.m_border;
    // Выбранный пункт — с оттенком акцента, наведение — нейтральное.
    c[ImGuiCol_Header] = blend(p.m_elevated, p.m_accent, 0.18f);
    c[ImGuiCol_HeaderHovered] = p.m_elevated;
    c[ImGuiCol_HeaderActive] = p.m_border;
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
    c[ImGuiCol_TextSelectedBg] = blend(p.m_panel, p.m_accent, 0.45f);
    c[ImGuiCol_NavCursor] = p.m_text; // фокус — нейтральный, оранжевый остаётся за активными элементами
    c[ImGuiCol_DragDropTarget] = ImVec4(0, 0, 0, 0); // зоны сброса рисуют собственный предпросмотр без жёлтой рамки ImGui
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, theme == config::theme_t::light ? 0.25f : 0.55f);
    c[ImGuiCol_PlotHistogram] = p.m_accent;

    style.FontSizeBase = tok::font_body;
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
        return atlas->AddFontFromFileTTF(path_to_utf8(file).c_str(), tok::font_body, &cfg);
    };
    // Запасные шрифты: иероглифы, хангыль, символы и «стилизованные» буквы
    // (Mathematical Alphanumeric Symbols — ими оформляют названия видео: 𝗕𝗼𝗹𝗱, 𝘐𝘵𝘢𝘭𝘪𝘤).
    // Глифы растеризуются по требованию (ImGui 1.92), поэтому крупные файлы не раздувают атлас.
    // Цветные эмодзи (sbix/COLR) растеризатор stb не рисует.
    struct fallback_t {
        const char* m_path;
        int m_font_no; // номер начертания в коллекции .ttc
    };
    static constexpr std::array k_fallbacks = {
#if defined(__APPLE__)
        fallback_t{"/System/Library/Fonts/Hiragino Sans GB.ttc", 0},
        fallback_t{"/System/Library/Fonts/AppleSDGothicNeo.ttc", 0},
        fallback_t{"/System/Library/Fonts/Apple Symbols.ttf", 0},
        fallback_t{"/System/Library/Fonts/Supplemental/STIXTwoMath.otf", 0},
#elif defined(_WIN32)
        fallback_t{"C:\\Windows\\Fonts\\msyh.ttc", 0},
        fallback_t{"C:\\Windows\\Fonts\\malgun.ttf", 0},
        fallback_t{"C:\\Windows\\Fonts\\YuGothR.ttc", 0},
        fallback_t{"C:\\Windows\\Fonts\\seguisym.ttf", 0},
        fallback_t{"C:\\Windows\\Fonts\\cambria.ttc", 1}, // Cambria Math
#else
        fallback_t{"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 0},
        fallback_t{"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", 0},
        fallback_t{"/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc", 0},
        fallback_t{"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0},
        fallback_t{"/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", 0},
        fallback_t{"/usr/share/fonts/truetype/noto/NotoSansMath-Regular.ttf", 0},
        fallback_t{"/usr/share/fonts/noto/NotoSansMath-Regular.ttf", 0},
#endif
    };
    // Файлы запасных шрифтов читаются один раз и разделяются между начертаниями.
    struct fallback_data_t {
        std::vector<char> m_bytes;
        int m_font_no = 0;
    };
    static std::vector<fallback_data_t> fallback_data;
    if (fallback_data.empty()) {
        for (const auto& fallback : k_fallbacks) {
            std::ifstream in(fallback.m_path, std::ios::binary);
            if (in) {
                fallback_data.push_back({{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}, fallback.m_font_no});
            }
        }
    }
    const auto merge_fallbacks = [&] {
        for (auto& data : fallback_data) {
            ImFontConfig cfg;
            cfg.MergeMode = true;
            cfg.FontDataOwnedByAtlas = false;
            cfg.FontNo = data.m_font_no;
            atlas->AddFontFromMemoryTTF(data.m_bytes.data(), static_cast<int>(data.m_bytes.size()), tok::font_body, &cfg);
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
