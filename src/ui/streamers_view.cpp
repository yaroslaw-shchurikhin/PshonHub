#include "core/strings.hpp"
#include "core/time.hpp"
#include "ui/theme.hpp"
#include "ui/views.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace ph::ui {

namespace {

std::string format_viewers(int64_t viewers) {
    if (viewers <= 0) {
        return {};
    }
    if (viewers >= 10000) {
        const double k = static_cast<double>(viewers) / 1000.0;
        std::string s = std::format("{:.1f} тыс.", k);
        std::ranges::replace(s, '.', ',');
        return s;
    }
    const std::string digits = std::to_string(viewers);
    if (digits.size() <= 3) {
        return digits;
    }
    std::string out;
    out.reserve(digits.size() + 2);
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) {
            out.push_back(' ');
        }
        out.push_back(digits[i]);
    }
    return out;
}

std::string checked_ago_label(const client::streamer_service_t& service, int64_t now_ms) {
    if (service.checking()) {
        return "Проверяем статусы…";
    }
    const int64_t last = service.last_checked_ms();
    if (last <= 0) {
        return {};
    }
    const int64_t sec = std::max<int64_t>(0, (now_ms - last) / 1000);
    if (sec < 30) {
        return "Проверено только что";
    }
    if (sec < 60) {
        return std::format("Проверено {} с назад", sec);
    }
    const int64_t min = sec / 60;
    return std::format("Проверено {} мин назад", min);
}

enum class queue_match_t { none, queued, playing };

queue_match_t queue_match_for(app_t& app, const protocol::streamer_t& streamer) {
    const auto* current = app.room().current_item();
    for (const auto& item : app.room().room().m_queue.m_items) {
        if (app.streamers().matches_queue_item(streamer, item)) {
            if (current && current->m_id == item.m_id) {
                return queue_match_t::playing;
            }
            return queue_match_t::queued;
        }
    }
    return queue_match_t::none;
}

float text_w(std::string_view text) {
    return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
}

void draw_platform_badge(ImDrawList* dl, ImVec2 pos, float size, std::string_view code, ImVec4 fg_color, bool dimmed) {
    const palette_t& p = palette();
    dl->AddRectFilled(pos, ImVec2(pos.x + size, pos.y + size), color(p.m_elevated), scaled(tok::radius_md));
    push_role(text_role_t::tab_strong);
    const ImVec2 ts = ImGui::CalcTextSize(code.data(), code.data() + code.size());
    const ImVec2 tp(std::floor(pos.x + (size - ts.x) * 0.5f), std::floor(pos.y + (size - ts.y) * 0.5f));
    dl->AddText(tp, color(dimmed ? p.m_text_dim : fg_color), code.data(), code.data() + code.size());
    ImGui::PopFont();
}

void draw_pill_badge(ImDrawList* dl, ImVec2 pos, float h, std::string_view label, const ImVec4& bg, const ImVec4& fg,
                     std::optional<icon_t> icon = std::nullopt) {
    const float pad_x = scaled(tok::space_sm) + scaled(tok::space_xs);
    const float icon_sz = icon ? scaled(tok::icon_xs) : 0.0f;
    const float gap = icon ? scaled(tok::space_xs) : 0.0f;
    push_role(text_role_t::tab_strong);
    const ImVec2 ts = ImGui::CalcTextSize(label.data(), label.data() + label.size());
    const float w = pad_x * 2 + icon_sz + gap + ts.x;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), color(bg), scaled(tok::radius_md));
    float x = pos.x + pad_x;
    if (icon) {
        draw_icon(dl, *icon, ImVec2(x, std::floor(pos.y + (h - icon_sz) * 0.5f)), icon_sz, color(fg));
        x += icon_sz + gap;
    }
    dl->AddText(ImVec2(x, std::floor(pos.y + (h - ts.y) * 0.5f)), color(fg), label.data(), label.data() + label.size());
    ImGui::PopFont();
}

float pill_badge_width(std::string_view label, bool has_icon) {
    const float pad_x = scaled(tok::space_sm) + scaled(tok::space_xs);
    const float icon_sz = has_icon ? scaled(tok::icon_xs) + scaled(tok::space_xs) : 0.0f;
    push_role(text_role_t::tab_strong);
    const float w = pad_x * 2 + icon_sz + text_w(label);
    ImGui::PopFont();
    return std::ceil(w);
}

bool filter_chip(const char* id, std::string_view label, size_t count, bool selected) {
    const palette_t& p = palette();
    const std::string full = std::format("{}  {}", label, count);
    push_role(text_role_t::meta);
    const float h = scaled(tok::streamer_chip_h);
    const float pad_x = scaled(tok::space_md);
    const float w = std::ceil(pad_x * 2 + text_w(full));
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 max(pos.x + w, pos.y + h);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 bg = selected ? mix(panel_color(), p.m_accent, 0.16f)
                               : (hovered ? p.m_elevated : panel_color());
    const ImVec4 border = selected ? p.m_accent : p.m_border;
    const ImVec4 fg = selected ? p.m_accent : (hovered ? p.m_text : p.m_text_dim);
    dl->AddRectFilled(pos, max, color(bg), scaled(tok::radius_md));
    dl->AddRect(pos, max, color(border), scaled(tok::radius_md), scaled(tok::line));
    const ImVec2 ts = ImGui::CalcTextSize(full.c_str());
    dl->AddText(ImVec2(std::floor(pos.x + (w - ts.x) * 0.5f), std::floor(pos.y + (h - ts.y) * 0.5f)), color(fg),
                full.c_str());
    focus_ring(pos, max, scaled(tok::radius_md));
    ImGui::PopFont();
    return pressed;
}

void draw_streamer_context_menu(app_t& app, main_ui_state_t& state, const protocol::streamer_t& s,
                                const media::streamer_status_t* st, queue_match_t match) {
    const bool is_live = st && st->m_state == media::streamer_check_state_t::live;
    const bool is_error = st && st->m_state == media::streamer_check_state_t::error;
    const bool can_edit = app.room().can_edit_queue();

    if (is_live) {
        if (match != queue_match_t::none) {
            if (ImGui::MenuItem("Перейти к просмотру")) {
                state.m_section = room_section_t::watch;
            }
        } else {
            if (ImGui::MenuItem("Добавить в плейлист", nullptr, false, can_edit)) {
                app.queue_streamer(s, false);
            }
        }
        if (ImGui::MenuItem("Смотреть сейчас", nullptr, false,
                            app.room().can_control() && (match != queue_match_t::none || can_edit))) {
            app.queue_streamer(s, true);
        }
        ImGui::Separator();
    } else if (is_error) {
        if (ImGui::MenuItem("Проверить ещё раз")) {
            app.streamers().refresh_now(true);
        }
        ImGui::Separator();
    }
    if (ImGui::MenuItem("Копировать ссылку")) {
        ImGui::SetClipboardText(s.m_locator.c_str());
        app.notify("Ссылка скопирована", toast_level_t::success);
    }
    if (can_edit) {
        ImGui::Separator();
        if (ImGui::MenuItem("Удалить из комнаты")) {
            app.remove_room_streamer(s.m_id);
        }
    }
}

} // namespace

bool streamers_section_available(app_t& app) {
    return app.room().in_room() && app.room().server_supports("streamers");
}

void draw_streamers_section(app_t& app, main_ui_state_t& state, ImVec2 size) {
    const palette_t& p = palette();
    auto& room = app.room();
    auto& service = app.streamers();
    const int64_t now_ms = time::steady_ms();

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##streamers_scroll", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();

    const float col_w = std::max(1.0f, std::min(size.x, scaled(tok::streamers_max_w)));
    const float start_x = std::floor((size.x - col_w) * 0.5f);
    ImGui::SetCursorPos(ImVec2(start_x, 0.0f));
    ImGui::BeginGroup();

    const float gap_sm = scaled(tok::space_sm);
    const float gap_md = scaled(tok::space_md);
    const float gap_lg = scaled(tok::space_lg);

    // Компактная плашка «Сейчас в комнате», если сейчас выбрано общее видео.
    if (const auto* item = room.current_item()) {
        const bool playing = !room.room().m_playback.m_timeline.m_paused;
        const float bar_h = scaled(tok::streamer_now_playing_h);
        const ImVec2 bmin = ImGui::GetCursorScreenPos();
        const ImVec2 bmax(bmin.x + col_w, bmin.y + bar_h);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(bmin, bmax, color(panel_color()), scaled(tok::radius_lg));
        dl->AddRect(bmin, bmax, color(p.m_border), scaled(tok::radius_lg), scaled(tok::line));

        const float pad_x = scaled(tok::space_md);
        const float r = scaled(tok::dot_r);
        dl->AddCircleFilled(ImVec2(bmin.x + pad_x + r, bmin.y + bar_h * 0.5f), r,
                            color(playing ? p.m_success : p.m_accent), 12);

        const float btn_w = icon_text_button_width("Перейти", {.m_secondary = true});
        const float go_h = scaled(tok::control_h);
        const float go_y = std::floor(bmin.y + (bar_h - go_h) * 0.5f);

        float tx = bmin.x + pad_x + r * 2 + gap_sm;
        push_role(text_role_t::meta);
        const char* prefix = "Сейчас в комнате:";
        const float pw = text_w(prefix);
        const float ty_meta = std::floor(bmin.y + (bar_h - ImGui::GetTextLineHeight()) * 0.5f);
        dl->AddText(ImVec2(tx, ty_meta), color(p.m_text_dim), prefix);
        tx += pw + gap_sm;
        ImGui::PopFont();

        const std::string title = item->m_title.empty() ? item->m_locator : item->m_title;
        const float title_max = std::max(1.0f, bmax.x - pad_x - btn_w - gap_sm - tx);
        push_role(text_role_t::body_strong);
        const float ty_title = std::floor(bmin.y + (bar_h - ImGui::GetTextLineHeight()) * 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(tx, ty_title));
        text_ellipsis(title, title_max);
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(bmax.x - scaled(tok::space_xs) - btn_w, go_y));
        if (icon_text_button("##streamers_go_watch", "Перейти", {.m_secondary = true})) {
            state.m_section = room_section_t::watch;
        }
        ImGui::SetCursorScreenPos(ImVec2(bmin.x, bmax.y + gap_md));
    }

    // Заголовок раздела + время последней проверки.
    const float header_y = ImGui::GetCursorPosY();
    screen_title("Стримеры комнаты");
    const std::string ago = checked_ago_label(service, now_ms);
    if (!ago.empty()) {
        push_role(text_role_t::meta);
        const float aw = text_w(ago);
        ImGui::SameLine();
        ImGui::SetCursorPos(ImVec2(start_x + col_w - aw, header_y + scaled(tok::space_xs)));
        text_dim(ago);
        ImGui::PopFont();
    }
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(tok::space_xs));

    // Поле добавления канала.
    if (room.can_edit_queue()) {
        const float btn_w = std::ceil(std::max(scaled(tok::button_w),
                                               icon_text_button_width("Добавить", {.m_icon = icon_t::plus, .m_primary = true})));
        const float input_w = std::max(1.0f, col_w - btn_w - gap_sm);
        ImGui::SetNextItemWidth(input_w);
        const bool enter = ImGui::InputTextWithHint(
            "##add_streamer", "Ссылка на канал Twitch, YouTube или Kick…", state.m_streamer_input.data(),
            state.m_streamer_input.size(), ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::IsItemEdited()) {
            state.m_streamer_error.clear();
        }
        ImGui::SameLine(0, gap_sm);
        const bool clicked = icon_text_button("##add_streamer_btn", "Добавить",
                                              {.m_icon = icon_t::plus, .m_primary = true});
        if (enter || clicked) {
            std::string err;
            if (app.add_room_streamer(state.m_streamer_input.data(), err)) {
                state.m_streamer_input[0] = '\0';
                state.m_streamer_error.clear();
            } else {
                state.m_streamer_error = std::move(err);
            }
        }
        if (!state.m_streamer_error.empty()) {
            push_role(text_role_t::meta);
            ImGui::PushTextWrapPos(start_x + col_w);
            ImGui::TextColored(p.m_danger, "%s", state.m_streamer_error.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopFont();
        }
    } else {
        push_role(text_role_t::meta);
        ImGui::PushTextWrapPos(start_x + col_w);
        text_dim("Добавлять и удалять стримеров могут участники с правом изменения очереди.");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }

    const auto& all_streamers = room.streamers();
    ImGui::Dummy(ImVec2(0, gap_sm));

    if (all_streamers.empty()) {
        const float card_pad = scaled(tok::space_xl);
        const float card_h = scaled(tok::space_3xl) * 3.0f;
        const ImVec2 cmin = ImGui::GetCursorScreenPos();
        const ImVec2 cmax(cmin.x + col_w, cmin.y + card_h);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(cmin, cmax, color(panel_color()), scaled(tok::radius_lg));
        dl->AddRect(cmin, cmax, color(p.m_border), scaled(tok::radius_lg), scaled(tok::line));

        const float icon_sz = scaled(tok::icon) * 1.4f;
        draw_icon(dl, icon_t::live, ImVec2(std::floor(cmin.x + (col_w - icon_sz) * 0.5f), cmin.y + card_pad),
                  icon_sz, color(p.m_text_dim));

        push_role(text_role_t::section);
        const char* empty_title = "Стримеров пока нет";
        const float etw = text_w(empty_title);
        dl->AddText(ImVec2(std::floor(cmin.x + (col_w - etw) * 0.5f), cmin.y + card_pad + icon_sz + gap_md),
                    color(p.m_text), empty_title);
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(cmin.x + card_pad,
                                         cmin.y + card_pad + icon_sz + gap_md + scaled(tok::font_section) +
                                             scaled(tok::space_xs)));
        push_role(text_role_t::meta);
        ImGui::PushTextWrapPos(cmax.x - card_pad);
        const char* hint =
            "Добавьте ссылки на каналы Twitch, YouTube или Kick — список сохранится в комнате навсегда. Когда кто-то выйдет в эфир, его можно будет добавить в плейлист одним кликом.";
        const float wrap_w = std::max(1.0f, col_w - card_pad * 2);
        const ImVec2 hsz = ImGui::CalcTextSize(hint, nullptr, false, wrap_w);
        ImGui::SetCursorScreenPos(ImVec2(std::floor(cmin.x + (col_w - hsz.x) * 0.5f), ImGui::GetCursorScreenPos().y));
        text_dim(hint);
        ImGui::PopTextWrapPos();
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(cmin.x, cmax.y));
        ImGui::Dummy(ImVec2(col_w, gap_md));
        ImGui::EndGroup();
        ImGui::EndChild();
        return;
    }

    // Фильтры площадок и кнопка «Обновить».
    const auto& providers = app.streamer_registry().providers();
    if (!state.m_streamer_filter.empty() && !app.streamer_registry().find(state.m_streamer_filter)) {
        state.m_streamer_filter.clear();
    }

    const auto count_platform = [&](std::string_view plat) {
        if (plat.empty()) {
            return all_streamers.size();
        }
        return static_cast<size_t>(std::ranges::count_if(
            all_streamers, [&](const protocol::streamer_t& s) { return s.m_platform == plat; }));
    };

    const float chips_y = ImGui::GetCursorPosY();
    ImGui::SetCursorPosX(start_x);
    if (filter_chip("##filter_all", "Все", count_platform(""), state.m_streamer_filter.empty())) {
        state.m_streamer_filter.clear();
    }
    for (const auto& prov : providers) {
        ImGui::SameLine(0, scaled(tok::space_xs));
        const std::string cid = std::format("##filter_{}", prov->id());
        if (filter_chip(cid.c_str(), prov->display_name(), count_platform(prov->id()),
                        state.m_streamer_filter == prov->id())) {
            state.m_streamer_filter = std::string(prov->id());
        }
    }

    std::vector<const protocol::streamer_t*> filtered;
    filtered.reserve(all_streamers.size());
    for (const auto& s : all_streamers) {
        if (state.m_streamer_filter.empty() || s.m_platform == state.m_streamer_filter) {
            filtered.push_back(&s);
        }
    }

    std::vector<const protocol::streamer_t*> live_list;
    std::vector<const protocol::streamer_t*> offline_list;
    for (const protocol::streamer_t* s : filtered) {
        const auto* st = service.status(s->m_id);
        if (st && st->m_state == media::streamer_check_state_t::live) {
            live_list.push_back(s);
        } else {
            offline_list.push_back(s);
        }
    }

    const icon_text_button_options_t refresh_opts = {
        .m_icon = icon_t::refresh,
        .m_tooltip = "Проверить статусы сейчас",
        .m_disabled_tooltip = "Идёт проверка статусов",
        .m_secondary = true,
        .m_disabled = service.checking(),
    };
    const float refresh_w = icon_text_button_width("Обновить", refresh_opts);
    const std::string summary = service.checking()
                                    ? std::format("Проверяем {}…", filtered.size())
                                    : std::format("В эфире {} из {}", live_list.size(), filtered.size());
    push_role(text_role_t::meta);
    const float summary_w = text_w(summary);
    const float summary_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();

    const float right_block_w = summary_w + gap_sm + refresh_w;
    const float chips_end_x = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    if (chips_end_x + gap_md + right_block_w <= start_x + col_w) {
        ImGui::SetCursorPos(ImVec2(start_x + col_w - right_block_w,
                                   chips_y + std::floor((scaled(tok::streamer_chip_h) - summary_h) * 0.5f)));
    } else {
        ImGui::SetCursorPosX(start_x);
    }
    const float right_y = ImGui::GetCursorPosY();
    push_role(text_role_t::meta);
    text_dim(summary);
    ImGui::PopFont();
    ImGui::SameLine(0, gap_sm);
    ImGui::SetCursorPosY(right_y - std::floor((scaled(tok::control_h) - summary_h) * 0.5f));
    if (icon_text_button("##streamers_refresh", "Обновить", refresh_opts)) {
        service.refresh_now(true);
    }

    ImGui::Dummy(ImVec2(0, gap_sm));

    const ImU32 divider_col = color(mix(panel_color(), p.m_border, 0.55f));
    const float btn_sz = scaled(tok::control_h);
    const float badge_sz = scaled(tok::streamer_badge_size);
    const float pad_x = scaled(tok::space_md);

    // Секция «В ЭФИРЕ».
    if (!live_list.empty()) {
        const float r_hdr = scaled(tok::dot_r);
        status_dot(color(p.m_danger), tok::dot_r);
        ImGui::SameLine(0, gap_sm);
        push_role(text_role_t::tab_strong);
        const std::string hdr = std::format("В ЭФИРЕ · {}", live_list.size());
        text_dim(hdr);
        const char* click_hint = "Нажмите на строку, чтобы добавить в плейлист";
        const float chw = text_w(click_hint);
        if (text_w(hdr) + r_hdr * 2 + gap_lg + chw <= col_w) {
            ImGui::SameLine();
            ImGui::SetCursorPosX(start_x + col_w - chw);
            text_dim(click_hint);
        }
        ImGui::PopFont();

        const float row_h = scaled(tok::streamer_row_h);
        const ImVec2 box_min = ImGui::GetCursorScreenPos();
        const ImVec2 box_max(box_min.x + col_w, box_min.y + row_h * static_cast<float>(live_list.size()));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImDrawListSplitter split;
        split.Split(dl, 2);
        split.SetCurrentChannel(dl, 0);
        dl->AddRectFilled(box_min, box_max, color(panel_color()), scaled(tok::radius_lg));
        split.SetCurrentChannel(dl, 1);

        for (size_t i = 0; i < live_list.size(); ++i) {
            const protocol::streamer_t& s = *live_list[i];
            const media::streamer_status_t* st = service.status(s.m_id);
            const auto* provider = app.streamer_registry().find(s.m_platform);
            const queue_match_t match = queue_match_for(app, s);

            const ImVec2 rmin(box_min.x, box_min.y + row_h * static_cast<float>(i));
            const ImVec2 rmax(box_max.x, rmin.y + row_h);
            if (i > 0) {
                dl->AddLine(ImVec2(rmin.x, rmin.y), ImVec2(rmax.x, rmin.y), divider_col, scaled(tok::line));
            }

            ImGui::PushID(s.m_id.c_str());
            const float click_w = std::max(1.0f, col_w - pad_x - btn_sz - scaled(tok::space_xs));
            ImGui::SetCursorScreenPos(rmin);
            const bool row_clicked =
                ImGui::InvisibleButton("##streamer_row", ImVec2(click_w, row_h), ImGuiButtonFlags_EnableNav);
            const bool row_hovered = ImGui::IsItemHovered();
            const bool row_focused = item_keyboard_focused();
            if (row_hovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("Нажмите, чтобы добавить эфир в плейлист совместного просмотра");
            }
            if (row_hovered) {
                split.SetCurrentChannel(dl, 0);
                const ImDrawFlags corners = (live_list.size() == 1) ? ImDrawFlags_RoundAll
                                            : (i == 0)              ? ImDrawFlags_RoundTop
                                            : (i + 1 == live_list.size()) ? ImDrawFlags_RoundBottom
                                                                          : ImDrawFlags_RoundNone;
                dl->AddRectFilled(rmin, rmax, color(p.m_elevated), scaled(tok::radius_lg), corners);
                split.SetCurrentChannel(dl, 1);
            }
            focus_ring(rmin, ImVec2(rmin.x + click_w, rmax.y), scaled(tok::radius_md));

            // Содержимое строки.
            float x = rmin.x + pad_x;
            const float r = scaled(tok::dot_r);
            dl->AddCircleFilled(ImVec2(x + r, rmin.y + row_h * 0.5f), r, color(p.m_danger), 12);
            x += r * 2 + gap_md;

            const std::string_view code = provider ? provider->badge_code() : std::string_view("??");
            const ImVec4 plat_col = provider ? readable_name_color(provider->accent_rgb(), p) : p.m_text_dim;
            draw_platform_badge(dl, ImVec2(x, std::floor(rmin.y + (row_h - badge_sz) * 0.5f)), badge_sz, code,
                                plat_col, false);
            x += badge_sz + gap_md;

            // Правый бейдж статуса в плейлисте + место под кнопку «⋯».
            std::string pill_label = "+ В плейлист";
            ImVec4 pill_bg = p.m_elevated;
            ImVec4 pill_fg = p.m_text;
            std::optional<icon_t> pill_icon;
            if (match == queue_match_t::playing) {
                pill_label = "Сейчас играет";
                pill_bg = mix(panel_color(), p.m_accent, 0.18f);
                pill_fg = p.m_accent;
                pill_icon = icon_t::play;
            } else if (match == queue_match_t::queued) {
                pill_label = "В плейлисте";
                pill_bg = mix(panel_color(), p.m_success, 0.18f);
                pill_fg = p.m_success;
                pill_icon = icon_t::check;
            }
            const float pill_w = pill_badge_width(pill_label, pill_icon.has_value());
            const float pill_h = scaled(tok::streamer_chip_h) - scaled(tok::space_xs);
            const float menu_x = rmax.x - pad_x - btn_sz;
            const bool show_pill = col_w >= scaled(tok::placeholder_wrap);
            const float pill_x = show_pill ? menu_x - gap_sm - pill_w : menu_x;
            if (show_pill) {
                draw_pill_badge(dl, ImVec2(pill_x, std::floor(rmin.y + (row_h - pill_h) * 0.5f)), pill_h, pill_label,
                                pill_bg, pill_fg, pill_icon);
            }

            const float text_max = std::max(1.0f, pill_x - gap_md - x);
            const std::string name = (st && !st->m_display_name.empty()) ? st->m_display_name : s.m_name;
            const std::string plat_name = provider ? std::string(provider->display_name()) : s.m_platform;
            const std::string viewers = st ? format_viewers(st->m_viewers) : std::string();
            const std::string meta_suffix =
                viewers.empty() ? plat_name : std::format("{} · {} зрит.", plat_name, viewers);

            const float line1_y = std::floor(rmin.y + scaled(tok::space_md) - scaled(tok::space_hair));
            push_role(text_role_t::body_strong);
            const float nw = text_w(name);
            ImGui::PopFont();
            push_role(text_role_t::meta);
            const float mw = text_w(meta_suffix);
            ImGui::PopFont();

            const float name_max = std::max(1.0f, text_max - mw - gap_sm);
            const float shown_name_w = std::min(nw, name_max);
            push_role(text_role_t::body_strong);
            ImGui::RenderTextEllipsis(dl, ImVec2(x, line1_y), ImVec2(x + shown_name_w, line1_y + 40.0f),
                                      x + shown_name_w, name.c_str(), nullptr, nullptr);
            ImGui::PopFont();

            if (shown_name_w + gap_sm + mw <= text_max) {
                push_role(text_role_t::meta);
                dl->AddText(ImVec2(x + shown_name_w + gap_sm, line1_y + scaled(tok::space_hair)), color(p.m_text_dim),
                            meta_suffix.c_str());
                ImGui::PopFont();
            }

            const std::string stream_title = (st && !st->m_title.empty()) ? st->m_title : "Прямой эфир";
            const float line2_y = std::floor(rmin.y + row_h * 0.5f + scaled(tok::space_xs));
            push_role(text_role_t::meta);
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
            ImGui::RenderTextEllipsis(dl, ImVec2(x, line2_y), ImVec2(x + text_max, line2_y + 40.0f), x + text_max,
                                      stream_title.c_str(), nullptr, nullptr);
            ImGui::PopStyleColor();
            ImGui::PopFont();

            // Кнопка меню «⋯».
            ImGui::SetCursorScreenPos(ImVec2(menu_x, std::floor(rmin.y + (row_h - btn_sz) * 0.5f)));
            if (menu_button("##streamer_menu", "Действия")) {
                draw_streamer_context_menu(app, state, s, st, match);
                ImGui::EndPopup();
            }

            if (row_clicked || (row_focused && ImGui::IsKeyPressed(ImGuiKey_Enter, false))) {
                if (match != queue_match_t::none) {
                    state.m_section = room_section_t::watch;
                } else {
                    app.queue_streamer(s, false);
                }
            }
            ImGui::PopID();
        }

        split.Merge(dl);
        dl->AddRect(box_min, box_max, color(p.m_border), scaled(tok::radius_lg), scaled(tok::line));
        ImGui::SetCursorScreenPos(ImVec2(box_min.x, box_max.y));
        ImGui::Dummy(ImVec2(col_w, gap_md));
    } else {
        const float box_h = scaled(tok::streamer_offline_row_h);
        const ImVec2 bmin = ImGui::GetCursorScreenPos();
        const ImVec2 bmax(bmin.x + col_w, bmin.y + box_h);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(bmin, bmax, color(panel_color()), scaled(tok::radius_lg));
        dl->AddRect(bmin, bmax, color(p.m_border), scaled(tok::radius_lg), scaled(tok::line));
        const float r = scaled(tok::dot_r);
        dl->AddCircleFilled(ImVec2(bmin.x + pad_x + r, bmin.y + box_h * 0.5f), r, color(p.m_text_dim), 12);
        push_role(text_role_t::meta);
        const char* none_live = "Сейчас никто из выбранных стримеров не в эфире.";
        dl->AddText(ImVec2(bmin.x + pad_x + r * 2 + gap_sm, std::floor(bmin.y + (box_h - ImGui::GetTextLineHeight()) * 0.5f)),
                    color(p.m_text_dim), none_live);
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(bmin.x, bmax.y));
        ImGui::Dummy(ImVec2(col_w, gap_md));
    }

    // Секция «НЕ В СЕТИ».
    if (!offline_list.empty()) {
        push_role(text_role_t::tab_strong);
        text_dim(std::format("НЕ В СЕТИ · {}", offline_list.size()));
        ImGui::PopFont();

        const float row_h = scaled(tok::streamer_offline_row_h);
        const ImVec2 box_min = ImGui::GetCursorScreenPos();
        const ImVec2 box_max(box_min.x + col_w, box_min.y + row_h * static_cast<float>(offline_list.size()));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(box_min, box_max, color(panel_color()), scaled(tok::radius_lg));

        for (size_t i = 0; i < offline_list.size(); ++i) {
            const protocol::streamer_t& s = *offline_list[i];
            const media::streamer_status_t* st = service.status(s.m_id);
            const auto* provider = app.streamer_registry().find(s.m_platform);
            const bool is_checking = !st || st->m_state == media::streamer_check_state_t::unknown ||
                                     st->m_state == media::streamer_check_state_t::checking;
            const bool is_error = st && st->m_state == media::streamer_check_state_t::error;

            const ImVec2 rmin(box_min.x, box_min.y + row_h * static_cast<float>(i));
            const ImVec2 rmax(box_max.x, rmin.y + row_h);
            if (i > 0) {
                dl->AddLine(ImVec2(rmin.x, rmin.y), ImVec2(rmax.x, rmin.y), divider_col, scaled(tok::line));
            }

            ImGui::PushID(s.m_id.c_str());
            float x = rmin.x + pad_x;
            const float r = scaled(tok::dot_r);
            if (is_checking) {
                ImGui::SetCursorScreenPos(ImVec2(x, std::floor(rmin.y + (row_h - r * 2) * 0.5f)));
                spinner("##st_spin", tok::dot_r, color(p.m_warning));
            } else {
                const ImVec4 dot_col = is_error ? p.m_warning : mix(p.m_text_dim, p.m_panel, 0.4f);
                dl->AddCircleFilled(ImVec2(x + r, rmin.y + row_h * 0.5f), r, color(dot_col), 12);
            }
            x += r * 2 + gap_md;

            const std::string_view code = provider ? provider->badge_code() : std::string_view("??");
            draw_platform_badge(dl, ImVec2(x, std::floor(rmin.y + (row_h - badge_sz) * 0.5f)), badge_sz, code,
                                p.m_text_dim, true);
            x += badge_sz + gap_md;

            const char* right_label = is_checking ? "Проверяем…" : is_error ? "Ошибка" : "Не в сети";
            const ImVec4 right_col = is_error ? p.m_warning : p.m_text_dim;
            push_role(text_role_t::meta);
            const float rlw = text_w(right_label);
            const float rlh = ImGui::GetTextLineHeight();
            ImGui::PopFont();

            const float menu_x = rmax.x - pad_x - btn_sz;
            const float right_x = menu_x - gap_sm - rlw;
            push_role(text_role_t::meta);
            dl->AddText(ImVec2(right_x, std::floor(rmin.y + (row_h - rlh) * 0.5f)), color(right_col), right_label);
            ImGui::PopFont();

            const float text_max = std::max(1.0f, right_x - gap_md - x);
            const std::string name = (st && !st->m_display_name.empty()) ? st->m_display_name : s.m_name;
            const std::string plat_name = provider ? std::string(provider->display_name()) : s.m_platform;
            const bool has_err_detail = is_error && st && !st->m_error.empty();

            if (has_err_detail) {
                const float line1_y = std::floor(rmin.y + scaled(tok::space_sm));
                push_role(text_role_t::body);
                const float nw = text_w(name);
                const float nmax = std::max(1.0f, text_max - gap_sm);
                const float shown_nw = std::min(nw, nmax);
                ImGui::RenderTextEllipsis(dl, ImVec2(x, line1_y), ImVec2(x + shown_nw, line1_y + 40.0f),
                                          x + shown_nw, name.c_str(), nullptr, nullptr);
                ImGui::PopFont();

                push_role(text_role_t::meta);
                if (shown_nw + gap_sm + text_w(plat_name) <= text_max) {
                    dl->AddText(ImVec2(x + shown_nw + gap_sm, line1_y + scaled(tok::space_hair)), color(p.m_text_dim),
                                plat_name.c_str());
                }
                const float line2_y = std::floor(rmin.y + row_h * 0.5f + scaled(tok::space_hair));
                ImGui::PushStyleColor(ImGuiCol_Text, p.m_warning);
                ImGui::RenderTextEllipsis(dl, ImVec2(x, line2_y), ImVec2(x + text_max, line2_y + 40.0f), x + text_max,
                                          st->m_error.c_str(), nullptr, nullptr);
                ImGui::PopStyleColor();
                ImGui::PopFont();
            } else {
                push_role(text_role_t::body);
                const float line_h = ImGui::GetTextLineHeight();
                const float nw = text_w(name);
                const float ty = std::floor(rmin.y + (row_h - line_h) * 0.5f);
                push_role(text_role_t::meta);
                const float pw = text_w(plat_name);
                ImGui::PopFont();
                const float shown_nw = std::min(nw, std::max(1.0f, text_max - pw - gap_sm));
                ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
                ImGui::RenderTextEllipsis(dl, ImVec2(x, ty), ImVec2(x + shown_nw, ty + line_h), x + shown_nw,
                                          name.c_str(), nullptr, nullptr);
                ImGui::PopStyleColor();
                ImGui::PopFont();

                if (shown_nw + gap_sm + pw <= text_max) {
                    push_role(text_role_t::meta);
                    dl->AddText(ImVec2(x + shown_nw + gap_sm, ty + scaled(tok::space_hair)), color(p.m_text_dim),
                                plat_name.c_str());
                    ImGui::PopFont();
                }
            }

            ImGui::SetCursorScreenPos(ImVec2(menu_x, std::floor(rmin.y + (row_h - btn_sz) * 0.5f)));
            if (menu_button("##streamer_menu", "Действия")) {
                draw_streamer_context_menu(app, state, s, st, queue_match_t::none);
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }

        dl->AddRect(box_min, box_max, color(p.m_border), scaled(tok::radius_lg), scaled(tok::line));
        ImGui::SetCursorScreenPos(ImVec2(box_min.x, box_max.y));
        ImGui::Dummy(ImVec2(col_w, gap_md));
    }

    ImGui::EndGroup();
    ImGui::EndChild();
}

} // namespace ph::ui
