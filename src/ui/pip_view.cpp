#include "core/strings.hpp"
#include "core/time.hpp"
#include "ui/theme.hpp"
#include "ui/views.hpp"

#include <format>

namespace ph::ui {

namespace {

constexpr int64_t k_hide_after_ms = 1800;

} // namespace

void draw_pip_window(app_t& app, pip_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));
    ImGui::Begin("##pip", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    const ImVec2 min = viewport->Pos;
    const ImVec2 size = viewport->Size;
    const ImVec2 max(min.x + size.x, min.y + size.y);
    const float fb_scale = ImGui::GetIO().DisplayFramebufferScale.x;
    requests.m_video_size_px = ImVec2(size.x * fb_scale, size.y * fb_scale);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    auto& pb = app.playback();
    if (frame.m_valid && app.player().status().m_has_media) {
        dl->AddImage(ImTextureRef(frame.m_texture), min, max);
    } else {
        const char* text = pb.phase() == client::local_phase_t::error ? "Ошибка воспроизведения" : "Загрузка…";
        const ImVec2 ts = ImGui::CalcTextSize(text);
        dl->AddText(ImVec2(min.x + (size.x - ts.x) * 0.5f, min.y + (size.y - ts.y) * 0.5f), IM_COL32(200, 200, 210, 255), text);
    }

    // Показ элементов управления при движении мыши внутри окна.
    const ImGuiIO& io = ImGui::GetIO();
    const int64_t now_ms = time::steady_ms();
    // ChildWindows обязателен: над нижней панелью (дочернее окно) родитель иначе «не под мышью»,
    // и панель пряталась бы и появлялась через кадр.
    const bool inside = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                        io.MousePos.x >= min.x && io.MousePos.y >= min.y && io.MousePos.x < max.x && io.MousePos.y < max.y;
    if (inside && (io.MousePos.x != state.m_last_mouse.x || io.MousePos.y != state.m_last_mouse.y)) {
        state.m_controls_until_ms = now_ms + k_hide_after_ms;
    }
    state.m_last_mouse = io.MousePos;
    const bool show = inside && (now_ms < state.m_controls_until_ms || ImGui::IsAnyItemActive());
    state.m_controls_visible = show;
    state.m_hovered = inside;

    if (inside && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        requests.m_toggle_pip = true; // двойной щелчок — вернуться в основное окно
    }

    if (show) {
        const float bar_h = std::min(scaled(tok::pip_bar_h), size.y * 0.5f);
        dl->AddRectFilledMultiColor(ImVec2(min.x, max.y - bar_h * 1.5f), max, IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0),
                                    IM_COL32(0, 0, 0, 210), IM_COL32(0, 0, 0, 210));
        dl->AddRectFilledMultiColor(min, ImVec2(max.x, min.y + scaled(tok::pip_top_h)), IM_COL32(0, 0, 0, 150),
                                    IM_COL32(0, 0, 0, 150), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0));
        // Верхний ряд: вернуться и закрыть.
        ImGui::SetCursorScreenPos(ImVec2(max.x - scaled(tok::pip_top_actions_w), min.y + scaled(tok::space_sm)));
        if (icon_button("##pip_back", icon_t::expand_main, {.m_size = tok::icon_md, .m_tooltip = "В основное окно", .m_on_overlay = true})) {
            requests.m_toggle_pip = true;
        }
        ImGui::SameLine(0, scaled(tok::space_xs));
        if (icon_button("##pip_close", icon_t::close, {.m_size = tok::icon_md, .m_tooltip = "Закрыть PiP", .m_on_overlay = true})) {
            requests.m_close_pip = true;
        }
        if (const auto* item = app.room().current_item(); item && size.x > scaled(tok::pip_title_min_w)) {
            ImGui::SetCursorScreenPos(ImVec2(min.x + scaled(tok::space_lg), min.y + scaled(tok::space_xl)));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 0.92f));
            text_ellipsis(item->m_title, size.x - scaled(tok::field_xs));
            ImGui::PopStyleColor();
        }

        // Нижняя панель.
        const float pad = scaled(tok::space_lg);
        ImGui::SetCursorScreenPos(ImVec2(min.x + pad, max.y - bar_h));
        ImGui::BeginChild("##pip_controls", ImVec2(size.x - pad * 2, bar_h - scaled(tok::space_xs)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        const bool control = app.room().can_control();
        const bool live = pb.is_live();
        const int64_t now_us = time::steady_us();
        if (!live) {
            const auto& st = app.player().status();
            if (auto target = seek_bar("##pip_seek", state.m_seek, pb.display_position(now_us), pb.duration(),
                                       st.m_position + st.m_cache_seconds, control && pb.can_seek(), 14,
                                       {pb.chapters(), pb.skip_segments()})) {
                pb.seek(*target);
            }
        }
        icon_button_options_t o{.m_size = tok::icon_lg, .m_on_overlay = true};
        o.m_disabled = !control;
        icon_button_options_t main = o;
        main.m_filled = true;
        if (icon_button("##pip_play", pb.room_playing() ? icon_t::pause : icon_t::play, main)) {
            pb.toggle_pause();
        }
        ImGui::SameLine();
        if (size.x > scaled(tok::pip_seek_buttons_min_w)) {
            o.m_disabled = !control || live;
            if (icon_button("##pip_back10", icon_t::back10, o)) {
                pb.seek_relative(-10);
            }
            ImGui::SameLine();
            if (icon_button("##pip_fwd10", icon_t::forward10, o)) {
                pb.seek_relative(10);
            }
            ImGui::SameLine();
        }
        o.m_disabled = !control;
        if (icon_button("##pip_next", icon_t::next, o)) {
            pb.next();
        }
        ImGui::SameLine();
        o.m_disabled = false;
        auto& settings = app.settings();
        // В узком окне — только кнопка динамика, ползунок не выдвигается.
        const auto vol = volume_control("##pip_volume", settings.m_volume,
                                        {.m_max = 130.0, .m_muted = settings.m_muted, .m_on_overlay = true,
                                         .m_button_size = tok::icon_lg,
                                         .m_slider_width = size.x > scaled(tok::pip_volume_min_w) ? tok::pip_volume_w : 0.0f});
        if (vol.m_toggle_mute) {
            app.toggle_mute();
        }
        if (vol.m_volume) {
            app.set_volume(*vol.m_volume);
        }
        if (!live && size.x > scaled(tok::pip_time_min_w)) {
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (scaled(tok::icon_lg) - ImGui::GetTextLineHeight()) * 0.5f);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 0.85f));
            ImGui::TextUnformatted(std::format("{} / {}", str::format_duration(pb.display_position(now_us)),
                                               str::format_duration(pb.duration()))
                                       .c_str());
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        // Области элементов управления не должны перетаскивать окно (hit-test).
        state.m_controls_rect = {min.x, max.y - bar_h, size.x, bar_h};
    } else {
        if (inside) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        }
        state.m_controls_rect = {0, 0, 0, 0};
    }
    ImGui::End();
}

} // namespace ph::ui
