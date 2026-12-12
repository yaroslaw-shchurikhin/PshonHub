#include "core/strings.hpp"
#include "core/time.hpp"
#include "ui/theme.hpp"
#include "ui/views.hpp"

#include <algorithm>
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
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().m_video_bg);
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
        dl->AddText(ImVec2(min.x + (size.x - ts.x) * 0.5f, min.y + (size.y - ts.y) * 0.5f), color(palette().m_on_video, 0.7f), text);
    }

    // Показ элементов управления при движении мыши внутри окна.
    const ImGuiIO& io = ImGui::GetIO();
    const int64_t now_ms = time::steady_ms();
    // Положение курсора проверяется напрямую по границам окна: IsWindowHovered() может вернуть false
    // в первом кадре после изменения размера, при «чужом» зажатии кнопки или несинхронизированном hover.
    const bool inside = state.m_force_controls ||
                        (ImGui::IsMousePosValid(&io.MousePos) && io.MousePos.x >= min.x && io.MousePos.y >= min.y &&
                         io.MousePos.x < max.x && io.MousePos.y < max.y);
    const bool moved = io.MousePos.x != state.m_last_mouse.x || io.MousePos.y != state.m_last_mouse.y;
    if (inside && (!state.m_hovered || moved)) {
        state.m_controls_until_ms = now_ms + k_hide_after_ms;
    }
    state.m_last_mouse = io.MousePos;
    const bool has_skip = !pb.is_live() && active_skip_chapter(pb.chapters(), pb.display_position(time::steady_us())).has_value();
    const bool show = state.m_force_controls || has_skip || ImGui::IsAnyItemActive() || (inside && now_ms < state.m_controls_until_ms);
    state.m_controls_visible = show;
    state.m_hovered = inside;

    if (inside && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        requests.m_toggle_pip = true; // двойной щелчок — вернуться в основное окно
    }

    if (show) {
        const palette_t& p = palette();
        const float btn = scaled(tok::pip_button);
        const float pad = scaled(tok::space_sm);
        const float bar_h = std::min(scaled(tok::pip_bar_h), size.y * 0.6f);
        const float top_h = std::min(scaled(tok::pip_top_h), size.y - bar_h);
        // Подложка поверх кадра: сплошная под элементами и растушёвка к центру — читается и на светлом кадре.
        const ImU32 solid = color(p.m_overlay);
        const ImU32 clear = color(p.m_overlay, 0.0f);
        const float fade = bar_h * (tok::overlay_fade - 1.0f);
        dl->AddRectFilledMultiColor(ImVec2(min.x, max.y - bar_h - fade), ImVec2(max.x, max.y - bar_h), clear, clear, solid, solid);
        dl->AddRectFilled(ImVec2(min.x, max.y - bar_h), max, solid);
        dl->AddRectFilledMultiColor(min, ImVec2(max.x, min.y + top_h), solid, solid, clear, clear);

        // Верхний ряд: название, вернуться в главное окно и закрыть.
        const float top_y = min.y + pad;
        const float top_x = max.x - pad - btn * 2 - scaled(tok::space_xs);
        state.m_top_rect = {top_x - min.x, top_y - min.y, max.x - top_x, btn + pad};
        ImGui::SetCursorScreenPos(ImVec2(top_x, top_y));
        const icon_button_options_t top{.m_size = tok::pip_button, .m_on_overlay = true};
        icon_button_options_t back = top;
        back.m_tooltip = "Вернуться в главное окно (двойной щелчок)";
        if (icon_button("##pip_back", icon_t::expand_main, back)) {
            requests.m_toggle_pip = true;
        }
        ImGui::SameLine(0, scaled(tok::space_xs));
        icon_button_options_t close = top;
        close.m_tooltip = "Закрыть PiP";
        if (icon_button("##pip_close", icon_t::close, close)) {
            requests.m_close_pip = true;
        }
        if (const auto* item = app.room().current_item(); item && size.x > scaled(tok::pip_title_min_w)) {
            push_role(text_role_t::body_strong);
            ImGui::SetCursorScreenPos(ImVec2(min.x + scaled(tok::space_md), top_y + (btn - ImGui::GetTextLineHeight()) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_on_video);
            text_ellipsis(item->m_title, size.x - scaled(tok::space_md) - pad * 2 - btn * 2 - scaled(tok::space_xs));
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }

        // Нижняя панель: перемотка и базовые действия в том же порядке, что в главном окне.
        ImGui::SetCursorScreenPos(ImVec2(min.x + pad, max.y - bar_h));
        ImGui::BeginChild("##pip_controls", ImVec2(size.x - pad * 2, bar_h - scaled(tok::space_xs)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        const bool control = app.room().can_control();
        const bool live = pb.is_live();
        const auto live_window = pb.live_window(); // эфир с окном перемотки (ADR 0031)
        const int64_t now_us = time::steady_us();
        const auto& st = app.player().status();
        if (!live) {
            if (auto target = seek_bar("##pip_seek", state.m_seek, pb.display_position(now_us), pb.duration(),
                                       st.m_position + st.m_cache_seconds, control && pb.can_seek(), true,
                                       {pb.chapters(), pb.skip_segments()})) {
                pb.seek(*target);
            }
        } else if (live_window) {
            const double start = live_window->m_start;
            if (auto target = seek_bar("##pip_seek", state.m_seek, pb.display_position(now_us) - start,
                                       live_window->m_end - start, st.m_position + st.m_cache_seconds - start, control,
                                       true, {.m_behind_end = true})) {
                pb.seek(*target + start);
            }
        } else {
            ImGui::Dummy(ImVec2(0, scaled(tok::seek_h)));
        }
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y);
        const char* no_control = "Управляет владелец комнаты";
        icon_button_options_t o{.m_size = tok::pip_button, .m_disabled_tooltip = no_control, .m_on_overlay = true};
        o.m_disabled = !control;
        icon_button_options_t main = o;
        main.m_filled = true;
        main.m_tooltip = pb.room_playing() ? "Пауза (пробел)" : "Воспроизвести (пробел)";
        if (icon_button("##pip_play", pb.room_playing() ? icon_t::pause : icon_t::play, main)) {
            pb.toggle_pause();
        }
        const float step = scaled(tok::space_xs);
        ImGui::SameLine(0, step);
        if (size.x > scaled(tok::pip_seek_buttons_min_w)) {
            o.m_disabled = !control || (live && !live_window);
            o.m_disabled_tooltip = !control ? no_control : "Этот эфир нельзя перематывать";
            o.m_tooltip = "Назад на 10 с";
            if (icon_button("##pip_back10", icon_t::back10, o)) {
                pb.seek_relative(-10);
            }
            ImGui::SameLine(0, step);
            o.m_tooltip = "Вперёд на 10 с";
            if (icon_button("##pip_fwd10", icon_t::forward10, o)) {
                pb.seek_relative(10);
            }
            ImGui::SameLine(0, step);
        }
        o.m_disabled = !control;
        o.m_disabled_tooltip = no_control;
        o.m_tooltip = "Следующее (N)";
        if (icon_button("##pip_next", icon_t::next, o)) {
            pb.next();
        }
        ImGui::SameLine(0, step);
        auto& settings = app.settings();
        // В узком окне — только кнопка динамика, ползунок не выдвигается.
        const auto vol = volume_control("##pip_volume", settings.m_volume,
                                        {.m_max = 130.0, .m_muted = app.room_muted(), .m_on_overlay = true,
                                         .m_button_size = tok::pip_button,
                                         .m_slider_width = size.x > scaled(tok::pip_volume_min_w) ? tok::pip_volume_w : 0.0f,
                                         .m_tooltip = "Звук (M)"});
        if (vol.m_toggle_mute) {
            app.toggle_mute();
        }
        if (vol.m_volume) {
            app.set_volume(*vol.m_volume);
        }
        if (!live && size.x > scaled(tok::pip_time_min_w)) {
            ImGui::SameLine(0, scaled(tok::space_sm));
            push_role(text_role_t::meta);
            time_readout(pb.display_position(now_us), pb.duration(), color(p.m_on_video), btn);
            ImGui::PopFont();
        }
        if (!live && size.x > scaled(tok::pip_title_min_w)) {
            const double pos_sec = pb.display_position(now_us);
            if (const auto skip = active_skip_chapter(pb.chapters(), pos_sec)) {
                const float after_x = ImGui::GetItemRectMax().x;
                const float avail_right = (max.x - pad) - (after_x + scaled(tok::space_sm));
                if (avail_right >= scaled(tok::button_w)) {
                    const bool can_skip = control && pb.can_seek();
                    const double dur = pb.duration();
                    const double target_sec =
                        (dur > 1.0 && skip->m_end >= dur - 0.5) ? std::max(pos_sec, dur - 0.5) : skip->m_end;
                    const std::string tip =
                        can_skip ? std::format("{} ({})", skip->m_label, str::format_duration(target_sec))
                                 : std::string(no_control);
                    const ImVec2 btn_max(max.x - pad, ImGui::GetItemRectMax().y);
                    if (skip_chapter_overlay_button("##pip_skip_chapter", skip->m_short_label, btn_max, avail_right, true,
                                                    can_skip, tip.c_str())) {
                        app.note_local_watch_action();
                        pb.seek(target_sec);
                    }
                }
            }
        }
        ImGui::EndChild();
        // Области элементов управления не должны перетаскивать окно (hit-test).
        state.m_controls_rect = {0, size.y - bar_h, size.x, bar_h};
    } else {
        if (inside) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        }
        state.m_controls_rect = {0, 0, 0, 0};
        state.m_top_rect = {0, 0, 0, 0};
    }
    ImGui::End();
}

} // namespace ph::ui
