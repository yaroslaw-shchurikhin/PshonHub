#include "ui/widgets.hpp"

#include "core/strings.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>

namespace ph::ui {

namespace {

constexpr float k_pi = std::numbers::pi_v<float>;

ImVec2 at(ImVec2 min, float size, float x, float y) {
    return ImVec2(min.x + x * size, min.y + y * size);
}

void speaker(ImDrawList* dl, ImVec2 m, float s, ImU32 col) {
    const ImVec2 pts[] = {at(m, s, 0.18f, 0.40f), at(m, s, 0.34f, 0.40f), at(m, s, 0.52f, 0.24f),
                          at(m, s, 0.52f, 0.76f), at(m, s, 0.34f, 0.60f), at(m, s, 0.18f, 0.60f)};
    dl->AddConvexPolyFilled(pts, 6, col);
}

// Наконечник стрелки в точке tip, направленный по (dx, dy) — единичному вектору.
void arrow_head(ImDrawList* dl, ImVec2 tip, float dx, float dy, float size, ImU32 col) {
    const ImVec2 back(tip.x - dx * size, tip.y - dy * size);
    dl->AddTriangleFilled(tip, ImVec2(back.x - dy * size * 0.7f, back.y + dx * size * 0.7f),
                          ImVec2(back.x + dy * size * 0.7f, back.y - dx * size * 0.7f), col);
}

// Круговая стрелка перемотки: дуга почти во весь круг заканчивается наверху наконечником,
// который смотрит по ходу движения (вперёд — по часовой стрелке, назад — против), а разрыв
// дуги остаётся перед ним. Так направление читается сразу и обе иконки зеркальны.
void circular_arrow(ImDrawList* dl, ImVec2 m, float s, ImU32 col, bool forward, float thickness) {
    const ImVec2 c = at(m, s, 0.5f, 0.54f);
    const float r = s * 0.31f;
    const float top = -k_pi * 0.5f;
    const float sweep = k_pi * 1.62f;
    const float dir = forward ? 1.0f : -1.0f;
    // В экранных координатах угол растёт по часовой стрелке.
    dl->PathArcTo(c, r, top - dir * sweep, top, 32);
    dl->PathStroke(col, thickness);
    const float head = s * 0.17f;
    arrow_head(dl, ImVec2(c.x + dir * head, c.y - r), dir, 0.0f, head, col);
}

void repeat_loop(ImDrawList* dl, ImVec2 m, float s, ImU32 col, float t) {
    const ImVec2 top[] = {at(m, s, 0.20f, 0.58f), at(m, s, 0.20f, 0.34f), at(m, s, 0.70f, 0.34f)};
    dl->AddPolyline(top, 3, col, t);
    arrow_head(dl, at(m, s, 0.84f, 0.34f), 1.0f, 0.0f, s * 0.15f, col);
    const ImVec2 bottom[] = {at(m, s, 0.80f, 0.42f), at(m, s, 0.80f, 0.66f), at(m, s, 0.30f, 0.66f)};
    dl->AddPolyline(bottom, 3, col, t);
    arrow_head(dl, at(m, s, 0.16f, 0.66f), -1.0f, 0.0f, s * 0.15f, col);
}

} // namespace


void draw_icon(ImDrawList* dl, icon_t icon, ImVec2 m, float s, ImU32 col) {
    const float t = std::max(1.5f, s * 0.085f); // толщина линий
    switch (icon) {
    case icon_t::play:
        dl->AddTriangleFilled(at(m, s, 0.32f, 0.22f), at(m, s, 0.32f, 0.78f), at(m, s, 0.80f, 0.50f), col);
        break;
    case icon_t::pause:
        dl->AddRectFilled(at(m, s, 0.28f, 0.22f), at(m, s, 0.43f, 0.78f), col, s * 0.03f);
        dl->AddRectFilled(at(m, s, 0.57f, 0.22f), at(m, s, 0.72f, 0.78f), col, s * 0.03f);
        break;
    case icon_t::next:
        dl->AddTriangleFilled(at(m, s, 0.24f, 0.24f), at(m, s, 0.24f, 0.76f), at(m, s, 0.64f, 0.50f), col);
        dl->AddRectFilled(at(m, s, 0.66f, 0.24f), at(m, s, 0.76f, 0.76f), col, 1.0f);
        break;
    case icon_t::play_next:
        dl->AddTriangleFilled(at(m, s, 0.16f, 0.20f), at(m, s, 0.16f, 0.56f), at(m, s, 0.46f, 0.38f), col);
        dl->AddLine(at(m, s, 0.22f, 0.72f), at(m, s, 0.84f, 0.72f), col, t);
        dl->AddLine(at(m, s, 0.56f, 0.40f), at(m, s, 0.84f, 0.40f), col, t);
        dl->AddLine(at(m, s, 0.56f, 0.56f), at(m, s, 0.84f, 0.56f), col, t);
        break;
    case icon_t::back10:
    case icon_t::forward10: {
        circular_arrow(dl, m, s, col, icon == icon_t::forward10, t);
        const char* label = "10";
        // Полужирный — чтобы цифры не терялись рядом с толстой дугой.
        ImFont* font = fonts().m_semibold ? fonts().m_semibold : ImGui::GetFont();
        const float fs = s * 0.30f;
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
        dl->AddText(font, fs, ImVec2(m.x + (s - ts.x) * 0.5f, m.y + (s - ts.y) * 0.54f), col, label);
        break;
    }
    case icon_t::volume:
        speaker(dl, m, s, col);
        dl->PathArcTo(at(m, s, 0.52f, 0.50f), s * 0.16f, -k_pi * 0.3f, k_pi * 0.3f, 12);
        dl->PathStroke(col, t);
        dl->PathArcTo(at(m, s, 0.52f, 0.50f), s * 0.28f, -k_pi * 0.3f, k_pi * 0.3f, 16);
        dl->PathStroke(col, t);
        break;
    case icon_t::mute:
        speaker(dl, m, s, col);
        dl->AddLine(at(m, s, 0.62f, 0.38f), at(m, s, 0.84f, 0.62f), col, t);
        dl->AddLine(at(m, s, 0.84f, 0.38f), at(m, s, 0.62f, 0.62f), col, t);
        break;
    case icon_t::pip:
        dl->AddRect(at(m, s, 0.14f, 0.22f), at(m, s, 0.86f, 0.78f), col, s * 0.06f, t);
        dl->AddRectFilled(at(m, s, 0.50f, 0.48f), at(m, s, 0.80f, 0.72f), col, s * 0.03f);
        break;
    case icon_t::expand_main:
        dl->AddRect(at(m, s, 0.14f, 0.22f), at(m, s, 0.86f, 0.78f), col, s * 0.06f, t);
        dl->AddLine(at(m, s, 0.36f, 0.62f), at(m, s, 0.62f, 0.38f), col, t);
        dl->AddTriangleFilled(at(m, s, 0.66f, 0.34f), at(m, s, 0.48f, 0.36f), at(m, s, 0.64f, 0.52f), col);
        break;
    case icon_t::fullscreen:
    case icon_t::exit_fullscreen: {
        const bool exit = icon == icon_t::exit_fullscreen;
        const float a = 0.20f;
        const float b = 0.40f;
        const auto corner = [&](float cx, float cy, float dx, float dy) {
            const ImVec2 c0 = at(m, s, cx, cy);
            const float sx = exit ? -dx : dx;
            const float sy = exit ? -dy : dy;
            const ImVec2 base = exit ? ImVec2(c0.x + dx * s * (b - a), c0.y + dy * s * (b - a)) : c0;
            dl->AddLine(base, ImVec2(base.x + sx * s * (b - a), base.y), col, t);
            dl->AddLine(base, ImVec2(base.x, base.y + sy * s * (b - a)), col, t);
        };
        corner(a, a, 1, 1);
        corner(1 - a, a, -1, 1);
        corner(a, 1 - a, 1, -1);
        corner(1 - a, 1 - a, -1, -1);
        break;
    }
    case icon_t::settings: {
        const ImVec2 c = at(m, s, 0.5f, 0.5f);
        for (int i = 0; i < 8; ++i) {
            const float a = static_cast<float>(i) * k_pi / 4.0f;
            dl->AddLine(ImVec2(c.x + std::cos(a) * s * 0.22f, c.y + std::sin(a) * s * 0.22f),
                        ImVec2(c.x + std::cos(a) * s * 0.36f, c.y + std::sin(a) * s * 0.36f), col, t * 1.6f);
        }
        dl->AddCircle(c, s * 0.24f, col, 24, t * 1.2f);
        dl->AddCircleFilled(c, s * 0.08f, col, 12);
        break;
    }
    case icon_t::queue:
        for (int i = 0; i < 3; ++i) {
            const float y = 0.30f + static_cast<float>(i) * 0.20f;
            dl->AddCircleFilled(at(m, s, 0.22f, y), s * 0.045f, col);
            dl->AddLine(at(m, s, 0.34f, y), at(m, s, 0.80f, y), col, t);
        }
        break;
    case icon_t::search:
        dl->AddCircle(at(m, s, 0.44f, 0.44f), s * 0.22f, col, 24, t);
        dl->AddLine(at(m, s, 0.60f, 0.60f), at(m, s, 0.80f, 0.80f), col, t * 1.3f);
        break;
    case icon_t::users:
        dl->AddCircleFilled(at(m, s, 0.40f, 0.36f), s * 0.13f, col);
        dl->PathArcTo(at(m, s, 0.40f, 0.82f), s * 0.25f, k_pi, 2 * k_pi, 16);
        dl->PathFillConvex(col);
        dl->AddCircle(at(m, s, 0.68f, 0.38f), s * 0.10f, col, 16, t * 0.8f);
        dl->PathArcTo(at(m, s, 0.70f, 0.80f), s * 0.18f, k_pi * 1.15f, 2 * k_pi, 12);
        dl->PathStroke(col, t * 0.8f);
        break;
    case icon_t::link:
        dl->AddRect(at(m, s, 0.14f, 0.38f), at(m, s, 0.52f, 0.62f), col, s * 0.12f, t);
        dl->AddRect(at(m, s, 0.48f, 0.38f), at(m, s, 0.86f, 0.62f), col, s * 0.12f, t);
        break;
    case icon_t::plus:
        dl->AddLine(at(m, s, 0.5f, 0.24f), at(m, s, 0.5f, 0.76f), col, t * 1.2f);
        dl->AddLine(at(m, s, 0.24f, 0.5f), at(m, s, 0.76f, 0.5f), col, t * 1.2f);
        break;
    case icon_t::close:
        dl->AddLine(at(m, s, 0.28f, 0.28f), at(m, s, 0.72f, 0.72f), col, t * 1.1f);
        dl->AddLine(at(m, s, 0.72f, 0.28f), at(m, s, 0.28f, 0.72f), col, t * 1.1f);
        break;
    case icon_t::trash:
        dl->AddLine(at(m, s, 0.22f, 0.30f), at(m, s, 0.78f, 0.30f), col, t);
        dl->AddRect(at(m, s, 0.40f, 0.18f), at(m, s, 0.60f, 0.30f), col, 1.0f, t * 0.8f);
        dl->AddRect(at(m, s, 0.30f, 0.34f), at(m, s, 0.70f, 0.82f), col, s * 0.05f, t);
        break;
    case icon_t::copy:
        dl->AddRect(at(m, s, 0.34f, 0.34f), at(m, s, 0.80f, 0.80f), col, s * 0.06f, t);
        dl->AddRect(at(m, s, 0.20f, 0.20f), at(m, s, 0.62f, 0.62f), col, s * 0.06f, t * 0.8f);
        break;
    case icon_t::refresh:
        circular_arrow(dl, m, s, col, true, t);
        break;
    case icon_t::live:
        dl->AddCircleFilled(at(m, s, 0.5f, 0.5f), s * 0.18f, col, 16);
        dl->AddCircle(at(m, s, 0.5f, 0.5f), s * 0.32f, col, 24, t * 0.8f);
        break;
    case icon_t::lock:
        dl->AddRectFilled(at(m, s, 0.26f, 0.46f), at(m, s, 0.74f, 0.82f), col, s * 0.06f);
        dl->PathArcTo(at(m, s, 0.5f, 0.46f), s * 0.16f, k_pi, 2 * k_pi, 12);
        dl->PathStroke(col, t);
        dl->AddLine(at(m, s, 0.34f, 0.46f), at(m, s, 0.34f, 0.40f), col, t);
        dl->AddLine(at(m, s, 0.66f, 0.46f), at(m, s, 0.66f, 0.40f), col, t);
        break;
    case icon_t::crown: {
        const ImVec2 pts[] = {at(m, s, 0.18f, 0.72f), at(m, s, 0.18f, 0.34f), at(m, s, 0.36f, 0.52f),
                              at(m, s, 0.50f, 0.26f), at(m, s, 0.64f, 0.52f), at(m, s, 0.82f, 0.34f),
                              at(m, s, 0.82f, 0.72f)};
        dl->AddConcavePolyFilled(pts, 7, col);
        break;
    }
    case icon_t::chevron_down:
        dl->AddLine(at(m, s, 0.28f, 0.40f), at(m, s, 0.50f, 0.62f), col, t);
        dl->AddLine(at(m, s, 0.50f, 0.62f), at(m, s, 0.72f, 0.40f), col, t);
        break;
    case icon_t::drag:
        for (int i = 0; i < 3; ++i) {
            const float y = 0.32f + static_cast<float>(i) * 0.18f;
            dl->AddCircleFilled(at(m, s, 0.40f, y), s * 0.045f, col);
            dl->AddCircleFilled(at(m, s, 0.60f, y), s * 0.045f, col);
        }
        break;
    case icon_t::info:
        dl->AddCircle(at(m, s, 0.5f, 0.5f), s * 0.34f, col, 24, t);
        dl->AddLine(at(m, s, 0.5f, 0.46f), at(m, s, 0.5f, 0.68f), col, t * 1.2f);
        dl->AddCircleFilled(at(m, s, 0.5f, 0.34f), s * 0.05f, col);
        break;
    case icon_t::warning: {
        dl->AddTriangle(at(m, s, 0.5f, 0.16f), at(m, s, 0.86f, 0.80f), at(m, s, 0.14f, 0.80f), col, t);
        dl->AddLine(at(m, s, 0.5f, 0.40f), at(m, s, 0.5f, 0.60f), col, t * 1.2f);
        dl->AddCircleFilled(at(m, s, 0.5f, 0.70f), s * 0.045f, col);
        break;
    }
    case icon_t::repeat:
        repeat_loop(dl, m, s, col, t);
        break;
    case icon_t::repeat_one: {
        repeat_loop(dl, m, s, col, t);
        const char* label = "1";
        ImFont* font = ImGui::GetFont();
        const float fs = s * 0.34f;
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
        dl->AddText(font, fs, ImVec2(m.x + (s - ts.x) * 0.5f, m.y + (s - ts.y) * 0.5f), col, label);
        break;
    }
    case icon_t::shuffle: {
        const ImVec2 a[] = {at(m, s, 0.16f, 0.32f), at(m, s, 0.36f, 0.32f), at(m, s, 0.62f, 0.68f), at(m, s, 0.72f, 0.68f)};
        dl->AddPolyline(a, 4, col, t);
        arrow_head(dl, at(m, s, 0.86f, 0.68f), 1.0f, 0.0f, s * 0.15f, col);
        const ImVec2 b[] = {at(m, s, 0.16f, 0.68f), at(m, s, 0.36f, 0.68f), at(m, s, 0.62f, 0.32f), at(m, s, 0.72f, 0.32f)};
        dl->AddPolyline(b, 4, col, t);
        arrow_head(dl, at(m, s, 0.86f, 0.32f), 1.0f, 0.0f, s * 0.15f, col);
        break;
    }
    case icon_t::history: {
        const ImVec2 c = at(m, s, 0.52f, 0.52f);
        const float r = s * 0.32f;
        const float a0 = k_pi * 0.95f;
        dl->PathArcTo(c, r, a0, a0 + k_pi * 1.75f, 28);
        dl->PathStroke(col, t);
        const ImVec2 tip(c.x + std::cos(a0) * r, c.y + std::sin(a0) * r);
        arrow_head(dl, ImVec2(tip.x, tip.y + s * 0.06f), 0.0f, 1.0f, s * 0.13f, col);
        dl->AddLine(c, at(m, s, 0.52f, 0.32f), col, t);
        dl->AddLine(c, at(m, s, 0.66f, 0.60f), col, t);
        break;
    }
    }
}

bool icon_button(const char* id, icon_t icon, const icon_button_options_t& o) {
    const float size = scaled(o.m_size);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(o.m_disabled);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !o.m_disabled;
    const bool held = ImGui::IsItemActive();
    ImGui::EndDisabled();
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 center(pos.x + size * 0.5f, pos.y + size * 0.5f);
    if (o.m_filled) {
        dl->AddCircleFilled(center, size * 0.5f, color(hovered ? p.m_accent_hover : p.m_accent), 32);
    } else if (hovered || held || o.m_active) {
        const ImVec4 bg = o.m_on_overlay ? ImVec4(1, 1, 1, held ? 0.25f : 0.15f)
                        : o.m_active    ? ImVec4(p.m_accent.x, p.m_accent.y, p.m_accent.z, 0.22f)
                                         : (held ? p.m_border : p.m_elevated);
        dl->AddRectFilled(pos, ImVec2(pos.x + size, pos.y + size), color(bg), size * 0.25f);
    }
    ImVec4 fg = o.m_filled ? p.m_accent_text : (o.m_on_overlay ? ImVec4(1, 1, 1, 0.95f) : p.m_text);
    if (o.m_active && !o.m_filled && !o.m_on_overlay) {
        fg = p.m_accent;
    }
    if (o.m_disabled) {
        fg.w *= 0.35f;
    }
    const float inset = size * 0.18f;
    draw_icon(dl, icon, ImVec2(pos.x + inset, pos.y + inset), size - inset * 2, color(fg));
    if (o.m_tooltip && hovered) {
        ImGui::SetTooltip("%s", o.m_tooltip);
    }
    return pressed && !o.m_disabled;
}

std::optional<double> seek_bar(const char* id, seek_bar_state_t& state, double position, double duration,
                               double buffered_until, bool enabled, float height, const seek_marks_t& marks) {
    const float h = scaled(height);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::InvisibleButton(id, ImVec2(width, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float track_h = (hovered || state.m_dragging) && enabled ? scaled(tok::seek_track_active) : scaled(tok::seek_track);
    const float cy = pos.y + h * 0.5f;
    const ImVec2 a(pos.x, cy - track_h * 0.5f);
    const ImVec2 b(pos.x + width, cy + track_h * 0.5f);
    dl->AddRectFilled(a, b, color(ImVec4(1, 1, 1, 0.22f)), track_h);
    std::optional<double> result;
    if (duration > 0) {
        const auto frac = [&](double v) { return static_cast<float>(std::clamp(v / duration, 0.0, 1.0)); };
        const double mouse_value = std::clamp((ImGui::GetIO().MousePos.x - pos.x) / width, 0.0f, 1.0f) * duration;
        if (enabled && active) {
            state.m_dragging = true;
            state.m_drag_value = mouse_value;
        }
        if (state.m_dragging && !active) {
            state.m_dragging = false;
            result = state.m_drag_value;
        }
        const double shown = state.m_dragging ? state.m_drag_value : position;
        if (buffered_until > position) {
            dl->AddRectFilled(a, ImVec2(pos.x + width * frac(buffered_until), b.y), color(ImVec4(1, 1, 1, 0.38f)), track_h);
        }
        for (const auto& segment : marks.m_segments) {
            dl->AddRectFilled(ImVec2(pos.x + width * frac(segment.m_start), a.y), ImVec2(pos.x + width * frac(segment.m_end), b.y),
                              color(p.m_success, 0.85f));
        }
        const float x = pos.x + width * frac(shown);
        dl->AddRectFilled(a, ImVec2(x, b.y), color(p.m_accent), track_h);
        // Разрывы между главами — поверх заливки, как на YouTube.
        for (size_t i = 1; i < marks.m_chapters.size(); ++i) {
            const float cx = pos.x + width * frac(marks.m_chapters[i].m_start);
            const float half = scaled(tok::seek_chapter_gap) * 0.5f;
            dl->AddRectFilled(ImVec2(cx - half, a.y - 1.0f), ImVec2(cx + half, b.y + 1.0f), color(p.m_bg));
        }
        if ((hovered || state.m_dragging) && (enabled || !marks.m_chapters.empty())) {
            const double at_value = state.m_dragging ? state.m_drag_value : mouse_value;
            if (enabled) {
                dl->AddCircleFilled(ImVec2(x, cy), scaled(tok::seek_knob), color(ImVec4(1, 1, 1, 1)), 20);
            }
            std::string label = str::format_duration(at_value);
            for (auto it = marks.m_chapters.rbegin(); it != marks.m_chapters.rend(); ++it) {
                if (at_value >= it->m_start) {
                    label += " · " + it->m_title;
                    break;
                }
            }
            ImGui::SetTooltip("%s", label.c_str());
        }
    }
    return result;
}

volume_control_result_t volume_control(const char* id, double volume, const volume_control_options_t& o) {
    volume_control_result_t result;
    ImGui::PushID(id);
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID expand_id = ImGui::GetID("##expand");
    float expand = storage->GetFloat(expand_id, 0.0f);

    const bool silent = o.m_muted || volume <= 0;
    ImGui::BeginGroup();
    icon_button_options_t button{.m_size = o.m_button_size, .m_tooltip = o.m_tooltip, .m_on_overlay = o.m_on_overlay};
    if (icon_button("##mute", silent ? icon_t::mute : icon_t::volume, button)) {
        result.m_toggle_mute = true;
    }
    const float h = scaled(o.m_button_size);
    const float full_w = scaled(o.m_slider_width);
    // Плавное выдвижение: ширина элемента растёт, а сам ползунок проявляется слева направо.
    const float shown_w = std::round(full_w * expand);
    bool slider_active = false;
    if (shown_w >= 1.0f) {
        ImGui::SameLine(0, 0);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##slider", ImVec2(shown_w, h));
        const bool hovered = ImGui::IsItemHovered();
        slider_active = ImGui::IsItemActive();
        // Кружок не должен вылезать за область элемента: дорожка короче на радиус с каждой стороны.
        const float pad = scaled(tok::volume_knob_active);
        const float x0 = pos.x + pad;
        const float track_w = std::max(full_w - pad * 2, 1.0f);
        if (slider_active) {
            const float t = std::clamp((ImGui::GetIO().MousePos.x - x0) / track_w, 0.0f, 1.0f);
            const double value = std::round(t * o.m_max);
            if (value != volume) {
                result.m_volume = value;
            }
        }
        const double shown_value = result.m_volume.value_or(volume);
        const palette_t& p = palette();
        const ImVec4 fg = o.m_on_overlay ? ImVec4(1, 1, 1, 1) : p.m_text;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(pos, ImVec2(pos.x + shown_w, pos.y + h), true);
        const float track_h = scaled(tok::volume_track);
        const float cy = pos.y + h * 0.5f;
        const float frac = o.m_muted ? 0.0f : static_cast<float>(std::clamp(shown_value / o.m_max, 0.0, 1.0));
        const float x = x0 + track_w * frac;
        dl->AddRectFilled(ImVec2(x0, cy - track_h * 0.5f), ImVec2(x0 + track_w, cy + track_h * 0.5f), color(fg, 0.25f), track_h);
        dl->AddRectFilled(ImVec2(x0, cy - track_h * 0.5f), ImVec2(x, cy + track_h * 0.5f), color(fg), track_h);
        dl->AddCircleFilled(ImVec2(x, cy), scaled(hovered || slider_active ? tok::volume_knob_active : tok::volume_knob),
                            color(fg), 20);
        dl->PopClipRect();
        if (hovered || slider_active) {
            ImGui::SetTooltip("%s", o.m_muted ? "Без звука" : std::format("{:.0f}%", shown_value).c_str());
        }
    }
    ImGui::EndGroup();

    const bool group_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                               ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    if (group_hovered && !slider_active && ImGui::GetIO().MouseWheel != 0.0f) {
        const double step = ImGui::GetIO().MouseWheel > 0 ? o.m_wheel_step : -o.m_wheel_step;
        result.m_volume = std::clamp(volume + step, 0.0, o.m_max);
    }
    const float target = group_hovered || slider_active ? 1.0f : 0.0f;
    const float step = ImGui::GetIO().DeltaTime / tok::volume_expand_seconds;
    expand = target > expand ? std::min(target, expand + step) : std::max(target, expand - step);
    storage->SetFloat(expand_id, expand);
    ImGui::PopID();
    return result;
}

bool toggle(const char* id, bool* value) {
    const float h = ImGui::GetFrameHeight() * 0.8f;
    const float w = h * 1.8f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (pressed) {
        *value = !*value;
    }
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), color(*value ? p.m_accent : p.m_border), h);
    const float r = h * 0.5f - scaled(tok::toggle_inset);
    const float cx = *value ? pos.x + w - h * 0.5f : pos.x + h * 0.5f;
    dl->AddCircleFilled(ImVec2(cx, pos.y + h * 0.5f), r, color(ImVec4(1, 1, 1, 1)), 20);
    return pressed;
}

void spinner(const char* id, float radius, ImU32 col) {
    const float r = scaled(radius);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(r * 2, r * 2));
    (void)id;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float t = static_cast<float>(ImGui::GetTime());
    const float start = t * 6.0f;
    dl->PathArcTo(ImVec2(pos.x + r, pos.y + r), r * 0.8f, start, start + k_pi * 1.4f, 24);
    dl->PathStroke(col, std::max(2.0f, r * 0.22f));
}

bool accent_button(const char* label, ImVec2 size, bool enabled) {
    const palette_t& p = palette();
    ImGui::PushStyleColor(ImGuiCol_Button, p.m_accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.m_accent_hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.m_accent);
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_accent_text);
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(label, size);
    ImGui::EndDisabled();
    ImGui::PopStyleColor(4);
    return pressed;
}

void text_dim(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().m_text_dim);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopStyleColor();
}

void text_ellipsis(std::string_view text, float max_width) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    ImGui::Dummy(ImVec2(max_width, h));
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), pos, ImVec2(pos.x + max_width, pos.y + h), pos.x + max_width,
                              text.data(), text.data() + text.size(), nullptr);
}

void section_title(std::string_view text) {
    ImGui::PushFont(fonts().m_semibold, tok::font_title);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopFont();
}

void status_dot(ImU32 col, float radius) {
    const float r = scaled(radius);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    ImGui::Dummy(ImVec2(r * 2, h));
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + r, pos.y + h * 0.5f), r, col, 12);
}

} // namespace ph::ui
