#include "core/strings.hpp"
#include "core/time.hpp"
#include "ui/theme.hpp"
#include "ui/views.hpp"

#include <pshon/updater/version.hpp>

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <string>

namespace ph::ui {

using namespace protocol;

void draw_settings(app_t& app, main_ui_state_t& state, window_requests_t& requests);

namespace {

constexpr int64_t k_controls_hide_ms = 2500;

template <size_t n>
void copy_to(std::array<char, n>& buffer, std::string_view text) {
    const size_t len = std::min(text.size(), n - 1);
    std::memcpy(buffer.data(), text.data(), len);
    buffer[len] = '\0';
}

ImU32 state_color(member_state_t state) {
    const palette_t& p = palette();
    switch (state) {
    case member_state_t::playing: return color(p.m_success);
    case member_state_t::ready:
    case member_state_t::paused: return color(p.m_accent);
    case member_state_t::loading:
    case member_state_t::buffering: return color(p.m_warning);
    case member_state_t::error: return color(p.m_danger);
    default: return color(p.m_text_dim);
    }
}

const char* state_label(member_state_t state) {
    switch (state) {
    case member_state_t::idle: return "ожидание";
    case member_state_t::loading: return "загрузка";
    case member_state_t::ready: return "готов";
    case member_state_t::playing: return "смотрит";
    case member_state_t::paused: return "пауза";
    case member_state_t::buffering: return "буферизация";
    case member_state_t::ended: return "досмотрел";
    case member_state_t::error: return "ошибка";
    }
    return "";
}

// Рассинхрон, который участнику стоит показать словами («отстаёт на 2 с»), а не миллисекундами.
constexpr double k_lag_visible_s = 1.0;

struct client_version_t {
    std::string m_label;   // «0.4.1»; пусто — сервер не сообщает версию
    bool m_outdated = false;
};

// «pshonhub/0.4.1» из hello участника. До 0.4.1 клиент отправлял постоянное «pshonhub/0.2».
client_version_t client_version(std::string_view client) {
    constexpr std::string_view k_prefix = "pshonhub/";
    if (!client.starts_with(k_prefix)) {
        return {std::string(client), false};
    }
    const std::string_view text = client.substr(k_prefix.size());
    if (text == "0.2") {
        return {"0.4.0 или раньше", true};
    }
    const auto version = pshon::updater::parse_semver(text);
    const auto own = pshon::updater::parse_semver(PH_APP_VERSION);
    return {std::string(text), version && own && *version < *own};
}

void begin_panel(const char* id, ImVec2 size, float padding = 12.0f) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(padding), scaled(padding)));
    // Нулевая высота — панель подстраивается под содержимое.
    const ImGuiChildFlags flags =
        ImGuiChildFlags_AlwaysUseWindowPadding | (size.y == 0 ? ImGuiChildFlags_AutoResizeY : ImGuiChildFlags_None);
    ImGui::BeginChild(id, size, flags, ImGuiWindowFlags_None);
    ImGui::PopStyleVar();
}

void thumbnail_image(app_t& app, const std::string& url, ImVec2 size, bool live) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(size);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float rounding = scaled(tok::space_sm);
    if (const thumbnail_t* thumb = app.thumbnails().get(url)) {
        // Обрезка под 16:9 без искажения пропорций.
        const float src_ar = static_cast<float>(thumb->m_width) / static_cast<float>(std::max(1, thumb->m_height));
        const float dst_ar = size.x / size.y;
        ImVec2 uv0(0, 0);
        ImVec2 uv1(1, 1);
        if (src_ar > dst_ar) {
            const float cut = (1.0f - dst_ar / src_ar) * 0.5f;
            uv0.x = cut;
            uv1.x = 1.0f - cut;
        } else {
            const float cut = (1.0f - src_ar / dst_ar) * 0.5f;
            uv0.y = cut;
            uv1.y = 1.0f - cut;
        }
        dl->AddImageRounded(ImTextureRef(thumb->m_texture), pos, ImVec2(pos.x + size.x, pos.y + size.y), uv0, uv1,
                            IM_COL32_WHITE, rounding);
    } else {
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), color(palette().m_elevated), rounding);
        draw_icon(dl, icon_t::play, ImVec2(pos.x + size.x * 0.5f - size.y * 0.2f, pos.y + size.y * 0.3f), size.y * 0.4f,
                  color(palette().m_text_dim, 0.5f));
    }
    if (live) {
        const char* label = "LIVE";
        const ImVec2 ts = ImGui::CalcTextSize(label);
        const ImVec2 a(pos.x + scaled(tok::space_xs), pos.y + scaled(tok::space_xs));
        dl->AddRectFilled(a, ImVec2(a.x + ts.x * 0.8f + scaled(tok::space_md), a.y + ts.y * 0.8f + scaled(tok::space_2xs)),
                          color(palette().m_danger), scaled(tok::space_xs));
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.8f, ImVec2(a.x + scaled(tok::space_xs), a.y + scaled(tok::badge_pad)),
                    IM_COL32_WHITE, label);
    }
}

// ---- лобби ------------------------------------------------------------------------

void draw_lobby(app_t& app, main_ui_state_t& state) {
    auto& settings = app.settings();
    if (!state.m_lobby_initialized) {
        copy_to(state.m_name, settings.m_display_name);
        copy_to(state.m_server, settings.m_server_url);
        state.m_lobby_initialized = true;
    }
    const palette_t& p = palette();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float card_w = std::min(avail.x - scaled(tok::space_6xl), scaled(tok::lobby_w));
    ImGui::SetCursorPosX((avail.x - card_w) * 0.5f);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(tok::space_5xl));
    ImGui::BeginGroup();

    ImGui::PushFont(fonts().m_semibold, tok::font_hero);
    ImGui::TextUnformatted("Смотрите вместе");
    ImGui::PopFont();
    text_dim("Синхронный просмотр YouTube, Twitch и любых видео по ссылке. Без регистрации.");
    ImGui::Dummy(ImVec2(0, scaled(tok::space_md)));

    // Профиль и сервер
    begin_panel("##profile", ImVec2(card_w, scaled(tok::lobby_profile_h)));
    ImGui::BeginTable("##profile_table", 2, ImGuiTableFlags_SizingStretchSame);
    ImGui::TableNextColumn();
    text_dim("Ваше имя");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputText("##name", state.m_name.data(), state.m_name.size())) {
        settings.m_display_name = state.m_name.data();
    }
    if (ImGui::IsItemDeactivatedAfterEdit() && app.room().state() != client::connection_state_t::offline) {
        app.room().set_name(settings.m_display_name);
        app.save_settings();
    }
    ImGui::TableNextColumn();
    text_dim("Сервер комнат");
    const auto conn = app.room().state();
    const bool online = conn != client::connection_state_t::offline;
    ImGui::SetNextItemWidth(-scaled(tok::button_md));
    ImGui::InputTextWithHint("##server", "ws://host:8787/ws", state.m_server.data(), state.m_server.size(),
                             online ? ImGuiInputTextFlags_ReadOnly : 0);
    ImGui::SameLine();
    if (!online) {
        if (accent_button("Подключиться", ImVec2(-1, 0))) {
            app.connect_server(state.m_server.data());
            app.save_settings();
        }
    } else if (ImGui::Button("Отключиться", ImVec2(-1, 0))) {
        app.disconnect();
    }
    ImGui::EndTable();
    status_dot(conn == client::connection_state_t::connected ? color(p.m_success)
               : online                                     ? color(p.m_warning)
                                                            : color(p.m_text_dim));
    ImGui::SameLine();
    if (conn == client::connection_state_t::reconnecting || conn == client::connection_state_t::connecting) {
        if (conn == client::connection_state_t::reconnecting) {
            text_dim(std::format("{} (через {} с){}", client::to_string(conn),
                                 app.room().reconnect_in_ms(time::steady_us()) / 1000 + 1,
                                 app.room().last_error().empty() ? "" : " — " + app.room().last_error()));
        } else {
            text_dim(client::to_string(conn));
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Переподключиться")) {
            app.room().reconnect_now();
        }
    } else {
        text_dim(client::to_string(conn));
    }
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - scaled(tok::button_xl) + ImGui::GetCursorPosX());
    if (ImGui::Button("Смотреть без сервера", ImVec2(scaled(tok::button_xl), 0))) {
        app.connect_local();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Локальная комната внутри приложения: очередь, поиск и PiP без сети.");
    }
    ImGui::EndChild();
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));

    // Создание и вход
    const float col_w = (card_w - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    begin_panel("##create", ImVec2(col_w, scaled(tok::lobby_card_h)));
    section_title("Новая комната");
    text_dim("Название");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##room_name", "Вечер кино", state.m_room_name.data(), state.m_room_name.size());
    text_dim("Пароль (необязательно)");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##room_password", state.m_room_password.data(), state.m_room_password.size(),
                     ImGuiInputTextFlags_Password);
    toggle("##public", &state.m_create_public);
    ImGui::SameLine();
    ImGui::TextUnformatted(state.m_create_public ? "Публичная (видна в списке)" : "Приватная (по ссылке)");
    toggle("##pause_all", &state.m_create_pause_all);
    ImGui::SameLine();
    ImGui::TextUnformatted(state.m_create_pause_all ? "Ждать отстающих при буферизации" : "Не ждать отстающих");
    toggle("##everyone", &state.m_create_everyone_controls);
    ImGui::SameLine();
    ImGui::TextUnformatted(state.m_create_everyone_controls ? "Управлять могут все" : "Управляет только владелец");
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetFrameHeight() - scaled(tok::space_xl));
    if (accent_button("Создать комнату", ImVec2(-1, 0))) {
        client::create_room_options_t options;
        options.m_name = state.m_room_name.data();
        options.m_password = state.m_room_password.data();
        options.m_visibility = state.m_create_public ? visibility_t::public_room : visibility_t::private_room;
        options.m_buffering =
            state.m_create_pause_all ? buffering_policy_t::pause_all : buffering_policy_t::continue_playback;
        options.m_everyone_controls = state.m_create_everyone_controls;
        if (!online) {
            app.connect_server(state.m_server.data());
        }
        app.create_room(options);
    }
    ImGui::EndChild();
    ImGui::SameLine();
    begin_panel("##join", ImVec2(col_w, scaled(tok::lobby_card_h)));
    section_title("Войти по ссылке");
    text_dim("Ссылка-приглашение или идентификатор");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##join_target", "pshonhub://join?… или a1b2c3d4e5f6", state.m_join_target.data(),
                             state.m_join_target.size());
    text_dim("Пароль, если установлен");
    ImGui::SetNextItemWidth(-1);
    const bool enter = ImGui::InputText("##join_password", state.m_join_password.data(), state.m_join_password.size(),
                                        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    const auto& recent = app.settings().m_recent_rooms;
    if (!recent.empty()) {
        text_dim("Недавние");
        for (size_t i = 0; i < std::min<size_t>(recent.size(), 3); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const auto& r = recent[i];
            if (ImGui::Selectable(std::format("{}  ·  {}", r.m_name.empty() ? r.m_room : r.m_name, r.m_room).c_str())) {
                app.resume_recent(r);
            }
            ImGui::PopID();
        }
    }
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetFrameHeight() - scaled(tok::space_xl));
    if (accent_button("Войти", ImVec2(-1, 0)) || enter) {
        app.join(state.m_join_target.data(), state.m_join_password.data());
    }
    ImGui::EndChild();

    // Публичные комнаты
    if (online && !app.room().is_local()) {
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        begin_panel("##public_rooms", ImVec2(card_w, scaled(tok::lobby_rooms_h)));
        section_title("Публичные комнаты");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - scaled(tok::space_5xl) + ImGui::GetCursorPosX());
        if (icon_button("##refresh_rooms", icon_t::refresh, {.m_size = tok::icon_sm, .m_tooltip = "Обновить"})) {
            app.room().list_rooms();
        }
        if (app.public_rooms().empty()) {
            text_dim("Пока никого. Создайте свою комнату!");
        }
        for (const auto& room : app.public_rooms()) {
            ImGui::PushID(room.m_id.c_str());
            const std::string label = std::format("{}{}", room.m_has_password ? "[пароль] " : "", room.m_name);
            if (ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick)) {
                copy_to(state.m_join_target, room.m_id);
                if (!room.m_has_password) {
                    app.join(room.m_id, {});
                }
            }
            ImGui::SameLine(card_w * 0.55f);
            text_dim(std::format("{} чел.  {}", room.m_members, room.m_now_playing));
            ImGui::PopID();
        }
        ImGui::EndChild();
    }
    ImGui::EndGroup();
}

// ---- верхняя панель ----------------------------------------------------------------

// Сколько людей в комнате — видно сразу, без вкладки «Участники»; щелчок открывает её.
// Считаются только подключённые: отключившийся участник ещё числится в комнате, пока его ждут.
// text_mid_y — середина строки с кодом комнаты (экранная): число стоит на одной линии с ним.
void draw_members_chip(app_t& app, main_ui_state_t& state, float text_mid_y) {
    const palette_t& p = palette();
    const auto& members = app.room().room().m_members;
    const auto online = std::ranges::count_if(members, [](const auto& m) { return m.m_connected; });
    const std::string label = std::to_string(online);
    const float pad = scaled(tok::space_sm);
    const float icon = scaled(tok::icon_inline);
    const float gap = scaled(tok::space_xs);
    const ImVec2 size(pad + icon + gap + ImGui::CalcTextSize(label.c_str()).x + pad, ImGui::GetFrameHeight());

    ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, text_mid_y - size.y * 0.5f));
    const ImVec2 min = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##members_chip", size)) {
        state.m_tab = sidebar_tab_t::members;
    }
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(min, ImVec2(min.x + size.x, min.y + size.y), ImGui::GetColorU32(ImGuiCol_ButtonHovered),
                          scaled(tok::radius_md));
    }
    const ImU32 fg = color(hovered ? p.m_text : p.m_text_dim);
    draw_icon(dl, icon_t::users, ImVec2(min.x + pad, min.y + (size.y - icon) * 0.5f), icon, fg);
    const float text_h = ImGui::GetTextLineHeight();
    dl->AddText(ImVec2(min.x + pad + icon + gap, min.y + (size.y - text_h) * 0.5f), fg, label.c_str());

    if (hovered && ImGui::BeginTooltip()) {
        for (const auto& m : members) {
            if (m.m_connected) {
                ImGui::TextUnformatted(m.m_name.c_str());
            }
        }
        const auto companions = std::ranges::count_if(members, [](const auto& m) { return m.m_companion; });
        if (const auto away = static_cast<std::ptrdiff_t>(members.size()) - online - companions; away > 0) {
            text_dim(std::format("нет связи: {}", away));
        }
        ImGui::EndTooltip();
    }
}

void draw_top_bar(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    const palette_t& p = palette();
    auto& room = app.room();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(tok::space_2xl), scaled(tok::space_lg)));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panel_color());
    ImGui::BeginChild("##topbar", ImVec2(0, scaled(tok::topbar_h)), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    const float center_y = (scaled(tok::topbar_h) - ImGui::GetFrameHeight()) * 0.5f;
    ImGui::SetCursorPosY(center_y);
    ImGui::AlignTextToFramePadding();
    ImGui::SetCursorPosY(center_y + (ImGui::GetFrameHeight() - scaled(tok::font_logo)) * 0.5f);
    draw_logo(tok::font_logo);

    if (room.in_room()) {
        ImGui::SameLine(0, scaled(tok::space_5xl));
        ImGui::AlignTextToFramePadding();
        ImGui::PushFont(fonts().m_semibold, 0);
        ImGui::TextUnformatted(room.room().m_settings.m_name.c_str());
        ImGui::PopFont();
        if (room.room().m_settings.m_has_password) {
            ImGui::SameLine();
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(scaled(tok::icon_inline), ImGui::GetFrameHeight()));
            draw_icon(ImGui::GetWindowDrawList(), icon_t::lock, ImVec2(pos.x, pos.y + scaled(tok::icon_inline_offset)), scaled(tok::icon_inline),
                      color(p.m_text_dim));
        }
        if (!room.is_local()) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            const float id_mid_y = ImGui::GetCursorScreenPos().y + ImGui::GetStyle().FramePadding.y +
                                   ImGui::GetTextLineHeight() * 0.5f;
            text_dim(room.room().m_room_id);
            ImGui::SameLine();
            ImGui::SetCursorPosY(center_y);
            if (icon_button("##copy_invite", icon_t::copy, {.m_size = tok::icon_md, .m_tooltip = "Скопировать приглашение"})) {
                ImGui::SetClipboardText(app.invite_link().c_str());
                app.notify("Ссылка-приглашение скопирована", toast_level_t::success);
            }
            ImGui::SameLine(0, scaled(tok::space_md));
            draw_members_chip(app, state, id_mid_y);
            draw_live_indicator(app, state);
        } else {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            text_dim("локальный режим");
        }
    }

    // Правая часть
    const bool show_reconnect =
        room.in_room() && !room.is_local() && room.state() != client::connection_state_t::connected;
    const float right_w = scaled(room.in_room() ? tok::topbar_actions_w + (show_reconnect ? tok::topbar_reconnect_w : 0.0f)
                                                : tok::button_sm);
    ImGui::SameLine(ImGui::GetWindowWidth() - right_w);
    ImGui::SetCursorPosY(center_y);
    if (room.in_room()) {
        const auto conn = room.state();
        ImGui::AlignTextToFramePadding();
        status_dot(conn == client::connection_state_t::connected ? color(p.m_success) : color(p.m_warning), tok::dot_md);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        if (room.is_local()) {
            text_dim("локально");
        } else if (conn == client::connection_state_t::connected) {
            text_dim(std::format("{} мс", room.clock().rtt_us() / 1000));
        } else {
            text_dim(client::to_string(conn));
        }
        if (show_reconnect) {
            ImGui::SameLine();
            ImGui::SetCursorPosY(center_y);
            if (icon_button("##reconnect", icon_t::refresh, {.m_size = tok::icon_xl, .m_tooltip = "Переподключиться сейчас"})) {
                room.reconnect_now();
            }
        }
        ImGui::SameLine(0, scaled(tok::space_2xl));
        ImGui::SetCursorPosY(center_y);
        if (room.is_owner()) {
            if (ImGui::Button("Комната")) {
                state.m_room_settings_open = true;
            }
            ImGui::SameLine();
            ImGui::SetCursorPosY(center_y);
        }
        if (icon_button("##pip", icon_t::pip, {.m_size = tok::icon_xl, .m_tooltip = "Картинка в картинке (P)", .m_active = state.m_in_pip})) {
            requests.m_toggle_pip = true;
        }
        ImGui::SameLine();
        ImGui::SetCursorPosY(center_y);
        if (ImGui::Button("Выйти")) {
            room.leave_room();
            if (room.is_local()) {
                app.disconnect();
            }
        }
        ImGui::SameLine();
        ImGui::SetCursorPosY(center_y);
    }
    const bool update_pending = app.update_pending();
    if (icon_button("##settings", icon_t::settings,
                    {.m_size = tok::icon_xl,
                     .m_tooltip = update_pending ? "Настройки · доступно обновление PshonHub" : "Настройки"})) {
        state.m_settings_open = true;
        if (update_pending) {
            state.m_settings_tab = settings_tab_t::updates;
        }
    }
    if (update_pending) {
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddCircleFilled(
            ImVec2(max.x - scaled(tok::dot_lg), min.y + scaled(tok::dot_lg)), scaled(tok::dot_md), color(p.m_success));
    }
    ImGui::EndChild();
}

// ---- видео и управление ------------------------------------------------------------

void draw_placeholder(app_t& app, main_ui_state_t& state, ImVec2 min, ImVec2 max) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const palette_t& p = palette();
    const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
    auto& pb = app.playback();
    std::string text;
    const bool has_item = app.room().current_item() || pb.override_item();
    const std::string live_text = live_placeholder_text(app);
    if (state.m_in_pip) {
        text = "Видео воспроизводится в окне «картинка в картинке»";
    } else if (!live_text.empty() && pb.phase() != client::local_phase_t::error) {
        text = live_text;
    } else if (!has_item) {
        text = "Очередь пуста — добавьте видео по ссылке или найдите его";
    } else if (pb.phase() == client::local_phase_t::error) {
        text = pb.error();
    } else if (pb.phase() == client::local_phase_t::resolving) {
        text = std::format("Получение потока… {} с", pb.resolving_ms() / 1000);
    } else {
        text = "Загрузка…";
    }
    const bool loading = !state.m_in_pip && has_item &&
                         (pb.phase() == client::local_phase_t::resolving || pb.phase() == client::local_phase_t::loading);
    if (loading) {
        const float r = scaled(tok::spinner_large);
        const float t = static_cast<float>(ImGui::GetTime()) * 6.0f;
        dl->PathArcTo(ImVec2(center.x, center.y - scaled(tok::icon_sm)), r, t, t + 4.4f, 32);
        dl->PathStroke(color(p.m_accent), scaled(tok::stroke_bold));
    }
    const float wrap = std::min(max.x - min.x - scaled(tok::space_6xl), scaled(tok::placeholder_wrap));
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap);
    ImGui::SetCursorScreenPos(ImVec2(center.x - ts.x * 0.5f, center.y + (loading ? scaled(tok::space_xs) : -ts.y * 0.5f)));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::PushStyleColor(ImGuiCol_Text, pb.phase() == client::local_phase_t::error ? p.m_danger : ImVec4(0.75f, 0.77f, 0.82f, 1));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    if (pb.phase() == client::local_phase_t::error && !state.m_in_pip) {
        ImGui::SetCursorScreenPos(ImVec2(center.x - scaled(tok::button_sm) * 0.5f, center.y + ts.y + scaled(tok::space_lg)));
        if (ImGui::Button("Повторить", ImVec2(scaled(tok::button_sm), 0))) {
            pb.retry();
        }
    }
}

void draw_controls(app_t& app, main_ui_state_t& state, window_requests_t& requests, bool overlay) {
    auto& pb = app.playback();
    auto& room = app.room();
    const auto& st = app.player().status();
    const palette_t& p = palette();
    const bool control = room.can_control();
    const bool away = pb.override_item().has_value(); // смотрим трансляцию у себя, не комнату
    const bool has_item = room.current_item() != nullptr && !away;
    const int64_t now_us = time::steady_us();
    const double position = pb.display_position(now_us);
    const double duration = pb.duration();
    const bool live = pb.is_live();

    // Перемотка
    if (!live) {
        const double buffered = st.m_has_media ? st.m_position + st.m_cache_seconds : 0.0;
        if (auto target = seek_bar("##seek", state.m_seek, position, duration, buffered,
                                   control && pb.can_seek() && has_item, 16, {pb.chapters(), pb.skip_segments()})) {
            pb.seek(*target);
        }
    } else {
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    }

    const icon_button_options_t base{.m_size = tok::icon_control, .m_on_overlay = overlay};
    const auto opts = [&](const char* tip, bool disabled = false, bool active = false) {
        icon_button_options_t o = base;
        o.m_tooltip = tip;
        o.m_disabled = disabled;
        o.m_active = active;
        return o;
    };
    const bool playing = pb.room_playing();
    icon_button_options_t main_btn = opts(control ? (playing ? "Пауза (пробел)" : "Воспроизвести (пробел)")
                                                  : "Управляет владелец комнаты",
                                          !control || !has_item);
    main_btn.m_filled = true;
    main_btn.m_size = tok::icon_primary;
    if (icon_button("##playpause", playing ? icon_t::pause : icon_t::play, main_btn)) {
        pb.toggle_pause();
    }
    ImGui::SameLine();
    if (icon_button("##back10", icon_t::back10, opts("Назад 10 с (←)", !control || live || !has_item))) {
        pb.seek_relative(-10);
    }
    ImGui::SameLine();
    if (icon_button("##fwd10", icon_t::forward10, opts("Вперёд 10 с (→)", !control || live || !has_item))) {
        pb.seek_relative(10);
    }
    ImGui::SameLine();
    if (icon_button("##next", icon_t::next, opts("Следующее (N)", !control || !has_item))) {
        pb.next();
    }
    ImGui::SameLine();
    // Громкость — рядом с остальными кнопками, как на YouTube: ползунок выдвигается при наведении
    // и сдвигает время вправо, не задевая правый блок.
    auto& settings = app.settings();
    const auto vol = volume_control("##volume", settings.m_volume,
                                    {.m_max = 130.0, .m_muted = settings.m_muted, .m_on_overlay = overlay,
                                     .m_button_size = tok::icon_control, .m_tooltip = "Звук (M)"});
    if (vol.m_toggle_mute) {
        app.toggle_mute();
    }
    if (vol.m_volume) {
        app.set_volume(*vol.m_volume);
    }
    ImGui::SameLine(0, ImGui::GetStyle().ItemSpacing.x + scaled(tok::space_xs));
    const float text_y = ImGui::GetCursorPosY() + (scaled(tok::icon_control) - ImGui::GetTextLineHeight()) * 0.5f;
    ImGui::SetCursorPosY(text_y);
    if (live) {
        status_dot(color(p.m_danger), tok::dot_md);
        ImGui::SameLine();
        ImGui::TextUnformatted(away ? "ТРАНСЛЯЦИЯ У ВАС" : "ПРЯМОЙ ЭФИР");
        ImGui::SameLine();
        if (ImGui::SmallButton("К эфиру")) {
            pb.return_to_live();
        }
        if (away) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Вернуться к комнате")) {
                app.stop_watching_here();
            }
        }
    } else {
        ImGui::TextUnformatted(std::format("{} / {}", str::format_duration(position),
                                           duration > 0 ? str::format_duration(duration) : std::string("--:--"))
                                   .c_str());
    }

    // Правый блок
    const float right_w = scaled(tok::icon_control) * 3 + ImGui::GetStyle().ItemSpacing.x * 2;
    // Правый блок прижат к краю, но не наезжает на время при узком окне.
    const float after_time = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + scaled(tok::space_xl);
    ImGui::SameLine(std::max(after_time, ImGui::GetWindowWidth() - right_w - ImGui::GetStyle().WindowPadding.x));

    // Настройки потока: скорость, качество, аудио, субтитры.
    if (icon_button("##stream_menu", icon_t::chevron_down, opts("Качество, скорость, субтитры", !has_item && !away))) {
        ImGui::OpenPopup("##stream_popup");
    }
    if (ImGui::BeginPopup("##stream_popup")) {
        const auto* request = pb.request();
        if (!live) {
            text_dim("Скорость (для всех)");
            static constexpr float k_rates[] = {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f};
            const double room_rate = room.room().m_playback.m_timeline.m_rate;
            for (const float r : k_rates) {
                ImGui::SameLine();
                const bool selected = std::abs(room_rate - r) < 0.01;
                ImGui::BeginDisabled(!control);
                if (ImGui::Selectable(std::format("{:g}×", r).c_str(), selected, 0, ImGui::CalcTextSize("0.75×"))) {
                    pb.set_rate(r);
                }
                ImGui::EndDisabled();
            }
        }
        if (request && !request->m_qualities.empty()) {
            ImGui::SeparatorText("Качество (только у вас)");
            for (const auto& q : request->m_qualities) {
                if (ImGui::Selectable(q.m_label.c_str(), q.m_id == request->m_selected_quality)) {
                    pb.select_quality(q.m_id);
                }
            }
        }
        if (request && !request->m_audio_tracks.empty()) {
            ImGui::SeparatorText("Аудиодорожка");
            for (const auto& a : request->m_audio_tracks) {
                if (ImGui::Selectable(a.m_label.c_str(), a.m_id == request->m_selected_audio)) {
                    pb.select_audio(a.m_id);
                }
            }
        }
        if (request && !request->m_subtitles.empty()) {
            ImGui::SeparatorText("Субтитры");
            if (ImGui::Selectable("Выключены", pb.current_subtitle().empty())) {
                pb.select_subtitle({});
            }
            for (const auto& s : request->m_subtitles) {
                if (ImGui::Selectable(s.m_label.c_str(), s.m_id == pb.current_subtitle())) {
                    pb.select_subtitle(s.m_id);
                }
            }
        }
        if (request && request->m_feed) {
            bool audio_only = pb.audio_only();
            if (ImGui::Checkbox("Только звук", &audio_only)) {
                pb.set_audio_only(audio_only, time::steady_us());
            }
            ImGui::SetItemTooltip("Видео не декодируется, автор трансляции перестаёт его вам присылать");
        }
        if (!request) {
            text_dim("Поток ещё не загружен");
        }
        ImGui::Separator();
        if (ImGui::Selectable("Перезагрузить у себя")) {
            pb.retry();
        }
        ImGui::SetItemTooltip("Заново получить поток и продолжить с этого места — только у вас");
        if (room.server_supports("reload")) {
            ImGui::BeginDisabled(!control);
            if (ImGui::Selectable("Перезагрузить у всех")) {
                room.reload_all();
            }
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Если у кого-то пропал звук или видео: все участники заново получают поток и "
                                  "продолжают вместе с этого места");
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (icon_button("##pip_ctrl", icon_t::pip, opts("Картинка в картинке (P)", false, state.m_in_pip))) {
        requests.m_toggle_pip = true;
    }
    ImGui::SameLine();
    if (icon_button("##fullscreen", state.m_fullscreen ? icon_t::exit_fullscreen : icon_t::fullscreen,
                    opts("Во весь экран (F)"))) {
        requests.m_toggle_fullscreen = true;
    }
}

void draw_diagnostics(app_t& app, ImVec2 min) {
    const auto& d = app.playback().diagnostics();
    const auto& st = app.player().status();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string text = std::format(
        "RTT {:.0f} мс (джиттер {:.0f}) · смещение часов {:+.0f} мс{}\n"
        "ожидается {:.2f} · локально {:.2f} · Δ {:+.0f} мс\n"
        "скорость {:.3f}{} · перемоток {} · упреждение {:.0f} мс\n"
        "кэш {:.1f} с · декодер {} · {}×{}{} · пропущено {}\n"
        "состояние: {}{}{}",
        d.m_rtt_ms, d.m_jitter_ms, d.m_clock_offset_ms, d.m_clock_synced ? "" : " (нет синхронизации)", d.m_expected,
        d.m_local, d.m_drift * 1000.0, d.m_rate, d.m_correcting ? " (коррекция)" : "", d.m_correction_seeks,
        d.m_seek_compensation * 1000.0, d.m_cache_seconds, st.m_hwdec.empty() ? "—" : st.m_hwdec, st.m_width,
        // У прямой трансляции в контейнере нет частоты кадров: фактическая — в строке трансляции.
        st.m_height, st.m_fps > 0 ? std::format(" {:.0f} к/с", st.m_fps) : std::string(), st.m_dropped_frames, to_string(d.m_reported), d.m_live ? " · эфир" : "",
        [&] {
            const std::string live = live_diagnostics_text(app);
            return live.empty() ? live : "\n" + live;
        }());
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    const ImVec2 a(min.x + scaled(tok::space_lg), min.y + scaled(tok::space_lg));
    dl->AddRectFilled(a, ImVec2(a.x + ts.x + scaled(tok::space_3xl), a.y + ts.y + scaled(tok::space_xl)), color(palette().m_overlay), scaled(tok::space_md));
    dl->AddText(ImVec2(a.x + scaled(tok::space_md), a.y + scaled(tok::space_sm)), IM_COL32(230, 232, 238, 255), text.c_str());
}

void draw_video_area(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests,
                     ImVec2 size) {
    const palette_t& p = palette();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.m_video_bg);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, state.m_fullscreen ? 0.0f : scaled(tok::space_lg));
    ImGui::BeginChild("##video", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    const ImVec2 min = ImGui::GetWindowPos();
    const ImVec2 max(min.x + size.x, min.y + size.y);
    const float fb_scale = ImGui::GetIO().DisplayFramebufferScale.x;
    requests.m_video_size_px = ImVec2(std::round(size.x * fb_scale), std::round(size.y * fb_scale));

    const bool showing_video = frame.m_valid && !state.m_in_pip && app.player().status().m_has_media &&
                               app.playback().phase() == client::local_phase_t::ready;
    if (showing_video) {
        // mpv рендерит в FBO с FLIP_Y=0, что уже совпадает с порядком строк ImGui.
        ImGui::GetWindowDrawList()->AddImageRounded(ImTextureRef(frame.m_texture), min, max, ImVec2(0, 0),
                                                    ImVec2(1, 1), IM_COL32_WHITE,
                                                    state.m_fullscreen ? 0.0f : scaled(tok::space_lg));
    } else {
        draw_placeholder(app, state, min, max);
    }
    if (app.settings().m_show_diagnostics && (app.room().current_item() || app.playback().override_item())) {
        draw_diagnostics(app, min);
    }

    // Двойной щелчок — полноэкранный режим, одиночный — пауза. Пауза ждёт, не станет ли щелчок
    // двойным: иначе двойной щелчок дважды переключал бы паузу у всей комнаты.
    ImGui::SetCursorScreenPos(min);
    ImGui::InvisibleButton("##video_click", ImVec2(size.x, size.y - (state.m_fullscreen ? scaled(tok::field_sm) : 0)));
    const int64_t click_ms = time::steady_ms();
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        requests.m_toggle_fullscreen = true;
        state.m_click_pause_at_ms = 0;
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        state.m_click_pause_at_ms = click_ms + static_cast<int64_t>(ImGui::GetIO().MouseDoubleClickTime * 1000.0f);
    }
    if (state.m_click_pause_at_ms != 0 && click_ms >= state.m_click_pause_at_ms) {
        state.m_click_pause_at_ms = 0;
        app.playback().toggle_pause();
    }

    // В полноэкранном режиме панель управления поверх видео и скрывается сама.
    const int64_t now_ms = time::steady_ms();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    if (mouse.x != state.m_last_mouse.x || mouse.y != state.m_last_mouse.y) {
        state.m_last_mouse = mouse;
        state.m_controls_until_ms = now_ms + k_controls_hide_ms;
    }
    if (state.m_fullscreen && now_ms < state.m_controls_until_ms) {
        const float h = scaled(tok::fullscreen_controls_h);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilledMultiColor(ImVec2(min.x, max.y - h * 1.6f), max, IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0),
                                    IM_COL32(0, 0, 0, 200), IM_COL32(0, 0, 0, 200));
        ImGui::SetCursorScreenPos(ImVec2(min.x + scaled(tok::space_4xl), max.y - h));
        ImGui::BeginChild("##overlay_controls", ImVec2(size.x - scaled(tok::space_6xl), h - scaled(tok::space_lg)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        if (const auto* item = app.room().current_item()) {
            ImGui::PushFont(fonts().m_semibold, 0);
            ImGui::TextUnformatted(item->m_title.c_str());
            ImGui::PopFont();
        }
        draw_controls(app, state, requests, true);
        ImGui::EndChild();
    } else if (state.m_fullscreen) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    }
    ImGui::EndChild();
}

// ---- боковая панель ------------------------------------------------------------------

// Ссылка на страницу видео, которой можно поделиться. У сетевых источников локатор —
// канонический адрес страницы; у локальных файлов ссылки нет.
std::optional<std::string> item_link(app_t& app, const media_item_t& item) {
    const auto* source = app.media().registry().find(item.m_source);
    if (!source || !source->info().m_caps.has(media::capability_t::network)) {
        return std::nullopt;
    }
    if (!item.m_locator.starts_with("https://") && !item.m_locator.starts_with("http://")) {
        return std::nullopt;
    }
    return item.m_locator;
}

void copy_item_link(app_t& app, const media_item_t& item) {
    if (const auto link = item_link(app, item)) {
        ImGui::SetClipboardText(link->c_str());
        app.notify("Ссылка скопирована", toast_level_t::success);
    }
}

void draw_media_row(app_t& app, const media_item_t& item, bool current, float width, const char* id) {
    const palette_t& p = palette();
    const float thumb_h = scaled(tok::thumb_h);
    const float thumb_w = thumb_h * 16.0f / 9.0f;
    const ImVec2 start = ImGui::GetCursorScreenPos();
    if (current) {
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(start.x - scaled(tok::space_sm), start.y - scaled(tok::space_xs)),
                                                  ImVec2(start.x + width, start.y + thumb_h + scaled(tok::space_xs)),
                                                  color(p.m_accent, 0.14f), scaled(tok::space_md));
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(start.x - scaled(tok::space_sm), start.y - scaled(tok::space_xs)),
                                                  ImVec2(start.x - scaled(tok::selection_bar), start.y + thumb_h + scaled(tok::space_xs)),
                                                  color(p.m_accent), scaled(tok::space_2xs));
    }
    ImGui::PushID(id);
    thumbnail_image(app, item.m_thumbnail, ImVec2(thumb_w, thumb_h), item.m_is_live);
    ImGui::SameLine();
    ImGui::BeginGroup();
    const float text_w = width - thumb_w - scaled(tok::row_text_reserve);
    ImGui::PushFont(current ? fonts().m_semibold : nullptr, 0);
    text_ellipsis(item.m_title.empty() ? item.m_locator : item.m_title, text_w);
    ImGui::PopFont();
    std::string meta = item.m_author;
    // Заготовка мгновенного добавления: сведения о видео ещё в пути.
    if (item.m_title == item.m_locator && item.m_author.empty() && item.m_duration <= 0) {
        meta = "получение сведений…";
    }
    if (item.m_duration > 0) {
        meta += (meta.empty() ? "" : " · ") + str::format_duration(item.m_duration);
    }
    if (const auto* m = app.room().member(item.m_added_by)) {
        meta += (meta.empty() ? "" : " · ") + m->m_name;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
    text_ellipsis(meta, text_w);
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    ImGui::PopID();
}

void draw_queue_tab(app_t& app, main_ui_state_t& state) {
    const palette_t& p = palette();
    auto& room = app.room();
    const bool can_edit = room.can_edit_queue();
    const bool can_control = room.can_control();
    // Добавление по ссылке.
    ImGui::SetNextItemWidth(-scaled(tok::input_action_w));
    const bool enter = ImGui::InputTextWithHint("##add_link", "Ссылка: YouTube, Twitch, X, VK, .mp4, .m3u8…",
                                                state.m_add_link.data(), state.m_add_link.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (app.adding()) {
        if (icon_button("##cancel_add", icon_t::close, {.m_size = tok::icon_lg, .m_tooltip = "Отменить добавление"})) {
            app.cancel_adding();
        }
    } else if (icon_button("##add", icon_t::plus, {.m_size = tok::icon_lg, .m_tooltip = "Добавить в очередь", .m_disabled = !can_edit}) ||
               (enter && can_edit)) {
        app.add_input(state.m_add_link.data(), "end");
        state.m_add_link[0] = '\0';
    }
    if (app.adding()) {
        spinner("##adding", tok::spinner, color(palette().m_accent));
        ImGui::SameLine();
        text_dim(std::format("Получение сведений о видео… {} с", app.adding_elapsed_ms() / 1000));
    }
    const auto& items = room.room().m_queue.m_items;
    const std::string& current = room.room().m_playback.m_timeline.m_item_id;
    text_dim(items.empty() ? std::string("Очередь пуста") : std::format("В очереди: {}", items.size()));
    // Справа: перемешать, повтор, очистить. Кнопки режимов — только если сервер их поддерживает.
    const float clear_x = ImGui::GetContentRegionAvail().x - scaled(tok::row_actions_w - tok::space_sm) + ImGui::GetCursorPosX();
    float x = clear_x;
    if (room.server_supports("repeat")) {
        x -= scaled(tok::icon_sm + tok::space_xs);
        ImGui::SameLine(x);
        const auto repeat = room.room().m_settings.m_repeat;
        const char* tip = repeat == repeat_t::off ? "Повтор: выключен"
                        : repeat == repeat_t::all ? "Повтор: вся очередь"
                                                  : "Повтор: это видео";
        if (icon_button("##repeat", repeat == repeat_t::one ? icon_t::repeat_one : icon_t::repeat,
                        {.m_size = tok::icon_sm, .m_tooltip = tip, .m_active = repeat != repeat_t::off,
                         .m_disabled = !can_control})) {
            room.set_repeat(repeat == repeat_t::off ? repeat_t::all : repeat == repeat_t::all ? repeat_t::one : repeat_t::off);
        }
    }
    if (room.server_supports("queue_shuffle")) {
        x -= scaled(tok::icon_sm + tok::space_xs);
        ImGui::SameLine(x);
        if (icon_button("##shuffle", icon_t::shuffle,
                        {.m_size = tok::icon_sm, .m_tooltip = "Перемешать: текущее видео — первым, остальные вразнобой",
                         .m_disabled = !can_edit || items.size() < 3})) {
            room.queue_shuffle();
        }
    }
    if (!items.empty() && can_edit) {
        ImGui::SameLine(clear_x);
        if (ImGui::SmallButton("Очистить")) {
            room.queue_clear();
        }
    }
    ImGui::BeginChild("##queue_list", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    const float width = ImGui::GetContentRegionAvail().x;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        ImGui::PushID(item.m_id.c_str());
        const ImVec2 row_start = ImGui::GetCursorScreenPos();
        const bool is_current = item.m_id == current;
        const bool can_start = can_control && !is_current;
        const float hit_w = width - scaled(tok::row_actions_w);
        const float row_h = scaled(tok::thumb_h);
        // Подсветка под строкой рисуется до её содержимого, поэтому наведение проверяется по прямоугольнику.
        const bool row_hovered = can_start && ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive() &&
                                 ImGui::IsMouseHoveringRect(row_start, ImVec2(row_start.x + hit_w, row_start.y + row_h));
        if (row_hovered) {
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(row_start.x - scaled(tok::space_sm), row_start.y - scaled(tok::space_xs)),
                                                      ImVec2(row_start.x + width, row_start.y + row_h + scaled(tok::space_xs)),
                                                      color(p.m_elevated), scaled(tok::space_md));
        }
        draw_media_row(app, item, is_current, width, "row");
        const ImVec2 row_end(row_start.x + width, ImGui::GetItemRectMax().y);
        // Вся строка — область щелчка (запуск), перетаскивания и контекстного меню.
        ImGui::SetCursorScreenPos(row_start);
        const bool released = ImGui::InvisibleButton("##row_hit", ImVec2(hit_w, row_end.y - row_start.y));
        // Отпускание после перетаскивания — не щелчок.
        const float drag_threshold = ImGui::GetIO().MouseDragThreshold;
        const bool dragged = ImGui::GetIO().MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= drag_threshold * drag_threshold;
        if (released && !dragged && can_start) {
            room.queue_play(item.m_id);
        }
        if (can_start && ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        if (ImGui::BeginPopupContextItem("##row_menu")) {
            if (ImGui::MenuItem("Смотреть сейчас", nullptr, false, can_start)) {
                room.queue_play(item.m_id);
            }
            // «Следующим» — сразу после текущего: индекс считается уже без перемещаемого элемента.
            const auto current_it = std::ranges::find(items, current, &media_item_t::m_id);
            const size_t current_index = static_cast<size_t>(current_it - items.begin());
            const bool has_current = current_it != items.end();
            const size_t next_index = !has_current ? 0 : (i < current_index ? current_index : current_index + 1);
            const bool already_next = has_current ? i == current_index + 1 : i == 0;
            if (ImGui::MenuItem("Следующим", nullptr, false, can_edit && !is_current && !already_next)) {
                room.queue_move(item.m_id, next_index);
            }
            if (ImGui::MenuItem("Копировать ссылку", nullptr, false, item_link(app, item).has_value())) {
                copy_item_link(app, item);
            }
            ImGui::Separator();
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            if (ImGui::MenuItem("Удалить", nullptr, false, can_edit)) {
                room.queue_remove(item.m_id);
            }
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }
        if (can_edit && ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("PH_QUEUE_ITEM", item.m_id.c_str(), item.m_id.size() + 1);
            ImGui::TextUnformatted(item.m_title.c_str());
            ImGui::EndDragDropSource();
        }
        if (can_edit && ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM")) {
                room.queue_move(static_cast<const char*>(payload->Data), i);
            }
            ImGui::EndDragDropTarget();
        }
        // Кнопки справа.
        ImGui::SetCursorScreenPos(ImVec2(row_start.x + width - scaled(tok::row_actions_w - tok::space_sm), row_start.y + scaled(tok::space_xl)));
        if (icon_button("##play_now", icon_t::play, {.m_size = tok::icon_md, .m_tooltip = "Смотреть сейчас",
                                                      .m_disabled = !can_start})) {
            room.queue_play(item.m_id);
        }
        ImGui::SameLine(0, scaled(tok::space_xs));
        if (icon_button("##remove", icon_t::trash, {.m_size = tok::icon_md, .m_tooltip = "Удалить", .m_disabled = !can_edit})) {
            room.queue_remove(item.m_id);
        }
        ImGui::SetCursorScreenPos(ImVec2(row_start.x, row_end.y + scaled(tok::space_lg)));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void draw_search_tab(app_t& app, main_ui_state_t& state) {
    auto& search = app.search();
    const auto searchable = app.media().registry().with(media::capability_t::search);
    if (searchable.empty()) {
        text_dim("Ни один источник не поддерживает поиск.");
        return;
    }
    if (searchable.size() > 1) {
        ImGui::SetNextItemWidth(scaled(tok::field_sm));
        if (ImGui::BeginCombo("##search_source", search.m_source.c_str())) {
            for (auto* source : searchable) {
                if (ImGui::Selectable(source->info().m_display_name.c_str(), source->info().m_id == search.m_source)) {
                    search.m_source = source->info().m_id;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
    } else {
        search.m_source = searchable.front()->info().m_id;
    }
    ImGui::SetNextItemWidth(-scaled(tok::input_action_w));
    const bool enter = ImGui::InputTextWithHint("##search", "Поиск на YouTube", state.m_search.data(),
                                                state.m_search.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (search.m_busy) {
        spinner("##searching", tok::spinner, color(palette().m_accent));
    } else if (icon_button("##do_search", icon_t::search, {.m_size = tok::icon_lg, .m_tooltip = "Искать"}) || enter) {
        search.m_query = state.m_search.data();
        app.run_search();
    }
    if (!search.m_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().m_danger);
        ImGui::TextWrapped("%s", search.m_error.c_str());
        ImGui::PopStyleColor();
    } else if (!search.m_busy && search.m_results.empty() && !search.m_last_query.empty()) {
        text_dim("Ничего не найдено");
    }
    const bool can_edit = app.room().can_edit_queue();
    ImGui::BeginChild("##search_list", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    const float width = ImGui::GetContentRegionAvail().x;
    for (size_t i = 0; i < search.m_results.size(); ++i) {
        const auto& item = search.m_results[i];
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 row_start = ImGui::GetCursorScreenPos();
        draw_media_row(app, item, false, width, "result");
        const float row_bottom = ImGui::GetItemRectMax().y;
        ImGui::SetCursorScreenPos(row_start);
        ImGui::InvisibleButton("##result_hit", ImVec2(width - scaled(tok::row_actions_w), row_bottom - row_start.y));
        if (ImGui::BeginPopupContextItem("##result_menu")) {
            if (ImGui::MenuItem("В конец очереди", nullptr, false, can_edit)) {
                app.add_items({item}, "end");
                app.notify("Добавлено в очередь", toast_level_t::success);
            }
            if (ImGui::MenuItem("Следующим", nullptr, false, can_edit)) {
                app.add_items({item}, "next");
                app.notify("Будет следующим", toast_level_t::success);
            }
            if (ImGui::MenuItem("Копировать ссылку", nullptr, false, item_link(app, item).has_value())) {
                copy_item_link(app, item);
            }
            ImGui::EndPopup();
        }
        ImGui::SetCursorScreenPos(ImVec2(row_start.x + width - scaled(tok::row_actions_w - tok::space_sm), row_start.y + scaled(tok::space_xl)));
        if (icon_button("##add_result", icon_t::plus, {.m_size = tok::icon_md, .m_tooltip = "В конец очереди", .m_disabled = !can_edit})) {
            app.add_items({item}, "end");
            app.notify("Добавлено в очередь", toast_level_t::success);
        }
        ImGui::SameLine(0, scaled(tok::space_xs));
        if (icon_button("##next_result", icon_t::play_next, {.m_size = tok::icon_md, .m_tooltip = "Следующим", .m_disabled = !can_edit})) {
            app.add_items({item}, "next");
            app.notify("Будет следующим", toast_level_t::success);
        }
        ImGui::SetCursorScreenPos(ImVec2(row_start.x, row_bottom + scaled(tok::space_lg)));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void draw_history_tab(app_t& app) {
    const auto& entries = app.history();
    const bool can_edit = app.room().can_edit_queue();
    if (entries.empty()) {
        text_dim("Здесь появятся видео, которые включались в этой комнате при вас.");
        return;
    }
    text_dim(std::format("Видео: {}", entries.size()));
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - scaled(tok::row_actions_w - tok::space_sm) + ImGui::GetCursorPosX());
    if (ImGui::SmallButton("Очистить")) {
        app.clear_history();
        return;
    }
    ImGui::BeginChild("##history_list", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    const float width = ImGui::GetContentRegionAvail().x;
    // Копия: действия меняют историю во время обхода.
    const std::vector<client::history_entry_t> snapshot = entries;
    for (size_t i = 0; i < snapshot.size(); ++i) {
        const auto& item = snapshot[i].m_item;
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 row_start = ImGui::GetCursorScreenPos();
        draw_media_row(app, item, false, width, "past");
        const float row_bottom = ImGui::GetItemRectMax().y;
        ImGui::SetCursorScreenPos(row_start);
        ImGui::InvisibleButton("##past_hit", ImVec2(width - scaled(tok::row_actions_w), row_bottom - row_start.y));
        if (ImGui::BeginPopupContextItem("##past_menu")) {
            if (ImGui::MenuItem("В конец очереди", nullptr, false, can_edit)) {
                app.add_items({item}, "end");
                app.notify("Добавлено в очередь", toast_level_t::success);
            }
            if (ImGui::MenuItem("Следующим", nullptr, false, can_edit)) {
                app.add_items({item}, "next");
                app.notify("Будет следующим", toast_level_t::success);
            }
            if (ImGui::MenuItem("Копировать ссылку", nullptr, false, item_link(app, item).has_value())) {
                copy_item_link(app, item);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Убрать из истории")) {
                app.forget_history_item(item);
            }
            ImGui::EndPopup();
        }
        ImGui::SetCursorScreenPos(ImVec2(row_start.x + width - scaled(tok::row_actions_w - tok::space_sm), row_start.y + scaled(tok::space_xl)));
        if (icon_button("##add_past", icon_t::plus, {.m_size = tok::icon_md, .m_tooltip = "В конец очереди", .m_disabled = !can_edit})) {
            app.add_items({item}, "end");
            app.notify("Добавлено в очередь", toast_level_t::success);
        }
        ImGui::SameLine(0, scaled(tok::space_xs));
        if (icon_button("##next_past", icon_t::play_next, {.m_size = tok::icon_md, .m_tooltip = "Следующим", .m_disabled = !can_edit})) {
            app.add_items({item}, "next");
            app.notify("Будет следующим", toast_level_t::success);
        }
        ImGui::SetCursorScreenPos(ImVec2(row_start.x, row_bottom + scaled(tok::space_lg)));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void draw_members_tab(app_t& app, main_ui_state_t& state) {
    auto& room = app.room();
    const palette_t& p = palette();
    const bool owner = room.is_owner();
    if (owner) {
        if (ImGui::Button("Настройки комнаты", ImVec2(-1, 0))) {
            state.m_room_settings_open = true;
        }
    }
    const auto& settings = room.room().m_settings;
    if (!owner && settings.m_has_owner_key) {
        if (ImGui::Button("Стать владельцем…", ImVec2(-1, 0))) {
            state.m_claim_open = true;
            state.m_claim_key[0] = '\0';
        }
    }
    if (state.m_claim_open) {
        ImGui::OpenPopup("Стать владельцем");
        state.m_claim_open = false;
    }
    ImGui::SetNextWindowSize(ImVec2(scaled(tok::field_2xl) + scaled(tok::space_6xl), 0));
    if (ImGui::BeginPopupModal("Стать владельцем", nullptr, ImGuiWindowFlags_NoResize)) {
        ImGui::PushTextWrapPos(0);
        text_dim("Введите ключ владельца, который задал владелец комнаты.");
        ImGui::PopTextWrapPos();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::IsWindowAppearing()) {
            ImGui::SetKeyboardFocusHere();
        }
        const bool enter = ImGui::InputText("##claim_key", state.m_claim_key.data(), state.m_claim_key.size(),
                                            ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        if (accent_button("Подтвердить", ImVec2(scaled(tok::button_md), 0), state.m_claim_key[0] != '\0') ||
            (enter && state.m_claim_key[0] != '\0')) {
            room.claim_owner(state.m_claim_key.data());
            state.m_claim_key[0] = '\0';
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Отмена", ImVec2(scaled(tok::button_md), 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (room.server_supports("reload") && room.can_control() && room.current_item()) {
        if (ImGui::Button("Перезагрузить видео у всех", ImVec2(-1, 0))) {
            room.reload_all();
        }
        ImGui::SetItemTooltip("Если у кого-то пропал звук или видео: все участники заново получают поток и "
                              "продолжают вместе с этого места");
    }
    if (room.server_supports("companion") && !room.is_local()) {
        if (ImGui::Button("Подключить расширение браузера…", ImVec2(-1, 0))) {
            room.request_companion_code();
            state.m_companion_open = true;
        }
    }
    if (state.m_companion_open) {
        ImGui::OpenPopup("Расширение браузера");
        state.m_companion_open = false;
    }
    ImGui::SetNextWindowSize(ImVec2(scaled(tok::field_2xl) + scaled(tok::space_6xl), 0));
    if (ImGui::BeginPopupModal("Расширение браузера", nullptr, ImGuiWindowFlags_NoResize)) {
        const auto& code = room.companion_code();
        ImGui::PushTextWrapPos(0);
        text_dim("В настройках PshonHub Companion вставьте ссылку или введите адрес сервера и код. Расширение "
                 "получит ваши права в этой комнате и будет работать без запущенного приложения.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (code.m_code.empty()) {
            text_dim("Получение кода…");
        } else if (code.m_expires_us <= time::steady_us()) {
            text_dim("Срок действия кода истёк — получите новый.");
        } else {
            ImGui::PushFont(fonts().m_semibold, tok::font_hero);
            ImGui::TextUnformatted(code.m_code.c_str());
            ImGui::PopFont();
            text_dim(std::format("Сервер: {}", room.server_label()));
            text_dim("Код действует 5 минут и только один раз.");
            const float half_w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (accent_button("Скопировать ссылку", ImVec2(half_w, 0))) {
                ImGui::SetClipboardText(client::make_companion_link(room.server_label(), code.m_code).c_str());
                app.notify("Ссылка скопирована", toast_level_t::success);
            }
            ImGui::SameLine();
            if (ImGui::Button("Скопировать код", ImVec2(half_w, 0))) {
                ImGui::SetClipboardText(code.m_code.c_str());
                app.notify("Код скопирован", toast_level_t::success);
            }
        }
        ImGui::Spacing();
        if (ImGui::Button("Новый код", ImVec2(scaled(tok::button_md), 0))) {
            room.request_companion_code();
        }
        ImGui::SameLine();
        if (ImGui::Button("Закрыть", ImVec2(scaled(tok::button_md), 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    text_dim(std::format("{} · {} · {}", settings.m_visibility == visibility_t::public_room ? "публичная" : "приватная",
                         settings.m_buffering_policy == buffering_policy_t::pause_all ? "ждать отстающих" : "не ждать",
                         settings.m_default_perms.m_control ? "управляют все" : "управляет владелец"));
    ImGui::Separator();
    for (const auto& member : room.room().m_members) {
        ImGui::PushID(member.m_id.c_str());
        const auto* status = room.status_of(member.m_id);
        const member_state_t ms = status ? status->m_state : member_state_t::idle;
        ImGui::AlignTextToFramePadding();
        status_dot(member.m_connected ? state_color(ms) : color(p.m_text_dim), tok::dot_lg);
        ImGui::SameLine();
        if (member.m_role == role_t::owner) {
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(scaled(tok::icon_inline), ImGui::GetFrameHeight()));
            draw_icon(ImGui::GetWindowDrawList(), icon_t::crown, ImVec2(pos.x, pos.y + scaled(tok::icon_inline_offset)), scaled(tok::icon_inline),
                      color(p.m_warning));
            ImGui::SameLine();
        }
        ImGui::AlignTextToFramePadding();
        const float name_x = ImGui::GetCursorPosX();
        ImGui::PushFont(member.m_id == room.member_id() ? fonts().m_semibold : nullptr, 0);
        ImGui::TextUnformatted(member.m_id == room.member_id() ? (member.m_name + " (вы)").c_str() : member.m_name.c_str());
        ImGui::PopFont();
        ImGui::SameLine();
        std::string meta = member.m_companion ? "расширение браузера"
                           : !member.m_connected      ? "нет связи"
                           : status && status->m_away ? "смотрит трансляцию"
                                                      : state_label(ms);
        if (status && member.m_connected && status->m_rtt_ms > 0) {
            meta += std::format(" · {} мс", status->m_rtt_ms);
        }
        const bool on_current = status && status->m_item_id == room.room().m_playback.m_timeline.m_item_id;
        const bool lagging = member.m_connected && on_current && std::abs(status->m_drift) >= k_lag_visible_s &&
                             (ms == member_state_t::playing || ms == member_state_t::buffering);
        if (!lagging && status && member.m_connected && ms == member_state_t::playing &&
            std::abs(status->m_drift) > 0.0005) {
            meta += std::format(" · Δ{:+.0f} мс", status->m_drift * 1000);
        }
        text_dim(meta);
        if (lagging) {
            ImGui::SameLine(0, 0);
            ImGui::TextColored(p.m_warning, "%s",
                               std::format(" · {} на {:.1f} с", status->m_drift < 0 ? "отстаёт" : "впереди",
                                           std::abs(status->m_drift))
                                   .c_str());
        }
        // Вторая строка: версия программы и причина ошибки — чтобы владелец сразу видел, у кого проблема.
        const client_version_t version = client_version(member.m_client);
        const bool show_error = member.m_connected && ms == member_state_t::error && status && !status->m_error.empty();
        if (!version.m_label.empty() || show_error) {
            ImGui::SetCursorPosX(name_x);
            if (version.m_outdated) {
                ImGui::TextColored(p.m_warning, "%s", std::format("версия {} — нужно обновить", version.m_label).c_str());
                ImGui::SetItemTooltip("Старые версии хуже работают с YouTube (например, пропадает звук). "
                                      "Обновление: Настройки → Обновления.");
            } else if (!version.m_label.empty()) {
                text_dim("версия " + version.m_label);
            }
            if (show_error) {
                ImGui::SetCursorPosX(name_x);
                ImGui::PushTextWrapPos(0);
                ImGui::TextColored(p.m_danger, "%s", status->m_error.c_str());
                ImGui::PopTextWrapPos();
            }
        }
        if (owner && member.m_id != room.member_id()) {
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - scaled(tok::icon_sm) + ImGui::GetCursorPosX());
            if (icon_button("##member_menu", icon_t::chevron_down, {.m_size = tok::icon_sm})) {
                ImGui::OpenPopup("##member_popup");
            }
            if (ImGui::BeginPopup("##member_popup")) {
                permissions_t perms = member.m_perms;
                if (ImGui::Checkbox("Управление воспроизведением", &perms.m_control) ||
                    ImGui::Checkbox("Изменение очереди", &perms.m_queue)) {
                    room.set_permissions(member.m_id, perms);
                }
                if (!member.m_companion && room.server_supports("live") && ImGui::Checkbox("Трансляции", &perms.m_stream)) {
                    room.set_permissions(member.m_id, perms);
                }
                ImGui::Separator();
                if (!member.m_companion && ImGui::MenuItem("Сделать владельцем")) {
                    room.transfer_owner(member.m_id);
                }
                ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
                if (ImGui::MenuItem(member.m_companion ? "Отозвать доступ" : "Удалить из комнаты")) {
                    room.kick(member.m_id);
                }
                ImGui::PopStyleColor();
                ImGui::EndPopup();
            }
        }
        ImGui::PopID();
    }
}

void draw_background_section(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    const palette_t& p = palette();
    auto& draft = *state.m_bg_draft;
    auto& upload = app.background_upload();
    // Результат загрузки файла или ссылки становится изображением черновика.
    if (upload.m_result) {
        draft.m_kind = background_kind_t::image;
        draft.m_asset = upload.m_result->m_id;
        draft.m_width = upload.m_result->m_width;
        draft.m_height = upload.m_result->m_height;
        draft.m_origin = upload.m_origin;
        upload.m_result.reset();
    }

    ImGui::SeparatorText("Фон комнаты");
    // Предпросмотр: тот же рендерер, что и фон окна, в уменьшенной рамке.
    const float preview_w = ImGui::GetContentRegionAvail().x;
    const float preview_h = scaled(tok::preview_h);
    const ImVec2 pmin = ImGui::GetCursorScreenPos();
    const ImVec2 pmax(pmin.x + preview_w, pmin.y + preview_h);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pmin, pmax, color(p.m_bg), scaled(tok::radius_md));
    dl->PushClipRect(pmin, pmax, true);
    app.backdrop().draw(dl, pmin, pmax, ImGui::GetTime());
    dl->PopClipRect();
    dl->AddRect(pmin, pmax, color(p.m_border), scaled(tok::radius_md));
    std::string caption;
    if (app.backdrop().loading() || upload.m_busy) {
        caption = "Загрузка…";
    } else if (draft.m_kind == background_kind_t::none) {
        caption = "Стандартный фон";
    } else if (!app.backdrop().error().empty()) {
        caption = "Ошибка: " + app.backdrop().error();
    }
    if (!caption.empty()) {
        const ImVec2 ts = ImGui::CalcTextSize(caption.c_str());
        dl->AddText(ImVec2(pmin.x + (preview_w - ts.x) * 0.5f, pmin.y + (preview_h - ts.y) * 0.5f), color(p.m_text_dim),
                    caption.c_str());
    }
    ImGui::Dummy(ImVec2(preview_w, preview_h));
    if (draft.m_kind == background_kind_t::image) {
        text_dim(std::format("{} · {}×{}", draft.m_origin.empty() ? std::string("изображение") : draft.m_origin,
                             draft.m_width, draft.m_height));
    }

    // Источник изображения.
    ImGui::BeginDisabled(upload.m_busy);
    if (ImGui::Button("Выбрать файл…")) {
        requests.m_open_background_file = true;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-scaled(tok::button_sm) - ImGui::GetStyle().ItemSpacing.x);
    const bool url_enter = ImGui::InputTextWithHint("##bg_url", "https://…/image.jpg", state.m_bg_url.data(),
                                                    state.m_bg_url.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("По ссылке", ImVec2(scaled(tok::button_sm), 0)) || url_enter) {
        app.upload_background_url(state.m_bg_url.data());
    }
    ImGui::EndDisabled();
    if (upload.m_busy) {
        spinner("##bg_spin", tok::spinner, color(p.m_accent));
        ImGui::SameLine();
        text_dim("Загрузка и проверка изображения…");
    } else if (!upload.m_error.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(p.m_danger, "%s", upload.m_error.c_str());
        ImGui::PopTextWrapPos();
    }
    text_dim("PNG, JPEG или WebP, до 10 МБ и 8192 px по стороне");

    // Параметры отображения — меняют только предпросмотр до применения.
    const bool has_image = draft.m_kind == background_kind_t::image;
    ImGui::BeginDisabled(!has_image);
    float dim = static_cast<float>(draft.m_dim * 100.0);
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    if (ImGui::SliderFloat("Затемнение", &dim, 0.0f, static_cast<float>(limits::k_max_dim * 100.0), "%.0f%%")) {
        draft.m_dim = dim / 100.0;
    }
    float blur = static_cast<float>(draft.m_blur * 100.0);
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    if (ImGui::SliderFloat("Размытие", &blur, 0.0f, 100.0f, "%.0f%%")) {
        draft.m_blur = blur / 100.0;
    }
    static constexpr std::pair<background_fit_t, const char*> k_fits[] = {
        {background_fit_t::cover, "Заполнить"}, {background_fit_t::contain, "Вписать"}, {background_fit_t::stretch, "Растянуть"}};
    for (const auto& [fit, label] : k_fits) {
        if (ImGui::RadioButton(label, draft.m_fit == fit)) {
            draft.m_fit = fit;
        }
        ImGui::SameLine();
    }
    ImGui::NewLine();
    ImGui::BeginDisabled(draft.m_fit == background_fit_t::stretch);
    float pos_x = static_cast<float>(draft.m_pos_x * 100.0);
    float pos_y = static_cast<float>(draft.m_pos_y * 100.0);
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    if (ImGui::SliderFloat("По горизонтали", &pos_x, 0.0f, 100.0f, "%.0f%%")) {
        draft.m_pos_x = pos_x / 100.0;
    }
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    if (ImGui::SliderFloat("По вертикали", &pos_y, 0.0f, 100.0f, "%.0f%%")) {
        draft.m_pos_y = pos_y / 100.0;
    }
    ImGui::EndDisabled();
    if (ImGui::Button("Убрать фон")) {
        draft = background_t{};
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool changed = draft != app.room().room().m_settings.m_background;
    if (accent_button("Применить фон", ImVec2(0, 0), changed && !upload.m_busy)) {
        app.apply_background(draft);
    }
}

void draw_room_settings(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    auto& room = app.room();
    const auto& s = room.room().m_settings;
    if (state.m_room_settings_open) {
        ImGui::OpenPopup("Настройки комнаты");
        copy_to(state.m_room_settings_name, s.m_name);
        state.m_room_settings_password[0] = '\0';
        state.m_bg_draft = s.m_background;
        app.background_upload().m_error.clear();
        state.m_room_settings_open = false;
    }
    ImGui::SetNextWindowSize(ImVec2(scaled(tok::dialog_room_w), 0));
    if (!ImGui::BeginPopupModal("Настройки комнаты", nullptr, ImGuiWindowFlags_NoResize)) {
        state.m_bg_draft.reset(); // диалог закрыт — предпросмотр сбрасывается к фону комнаты
        return;
    }
    if (!state.m_bg_draft) {
        state.m_bg_draft = s.m_background;
    }
    const bool local = room.is_local();
    if (!local) {
        text_dim("Название");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##rs_name", state.m_room_settings_name.data(), state.m_room_settings_name.size());
        bool is_public = s.m_visibility == visibility_t::public_room;
        if (toggle("##rs_public", &is_public)) {
            room.update_settings({{"visibility", is_public ? "public" : "private"}});
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("Публичная комната");
        bool pause_all = s.m_buffering_policy == buffering_policy_t::pause_all;
        if (toggle("##rs_pause_all", &pause_all)) {
            room.update_settings({{"buffering", pause_all ? "pause_all" : "continue"}});
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("Ставить всех на паузу при буферизации участника");
    }
    bool auto_advance = s.m_auto_advance;
    if (toggle("##rs_auto", &auto_advance)) {
        room.update_settings({{"auto_advance", auto_advance}});
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("Автоматически включать следующее");
    if (room.server_supports("skip_sponsors")) {
        bool skip = s.m_skip_sponsors;
        if (toggle("##rs_skip", &skip)) {
            room.update_settings({{"skip_sponsors", skip}});
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("Пропускать рекламные вставки (SponsorBlock)");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Для YouTube: рекламу, самопиар и просьбы подписаться, отмеченные зрителями на sponsor.ajay.app.\n"
                              "Сервису уходят только 4 символа хеша id видео. Перематывает один участник с правом управления.");
        }
    }
    if (!local) {
        bool everyone = s.m_default_perms.m_control;
        if (toggle("##rs_everyone", &everyone)) {
            room.update_settings({{"default_perms", {{"control", everyone}, {"queue", everyone}}}});
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("Новые участники могут управлять");
        text_dim(s.m_has_password ? "Новый пароль (пусто — снять пароль)" : "Пароль (пусто — без пароля)");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##rs_password", state.m_room_settings_password.data(), state.m_room_settings_password.size(),
                         ImGuiInputTextFlags_Password);
        if (ImGui::Button("Сохранить название и пароль")) {
            room.update_settings({{"name", std::string(state.m_room_settings_name.data())},
                                  {"password", std::string(state.m_room_settings_password.data())}});
        }
    }
    ImGui::SeparatorText("Ключ владельца");
    ImGui::PushTextWrapPos(0);
    text_dim(s.m_has_owner_key ? "Ключ задан. Введя его на любом компьютере (участники → «Стать владельцем»), вы "
                                 "снова станете владельцем. Новый ключ заменит прежний."
                               : "Позволяет стать владельцем этой комнаты с любого компьютера. На сервере хранится "
                                 "только хеш ключа.");
    ImGui::PopTextWrapPos();
    ImGui::SetNextItemWidth(scaled(tok::field_xl));
    ImGui::InputTextWithHint("##owner_key", "новый ключ", state.m_owner_key.data(), state.m_owner_key.size(),
                             ImGuiInputTextFlags_Password);
    ImGui::SameLine();
    ImGui::BeginDisabled(state.m_owner_key[0] == '\0');
    if (ImGui::Button("Сохранить ключ")) {
        room.update_settings({{"owner_key", std::string(state.m_owner_key.data())}});
        state.m_owner_key[0] = '\0';
        app.notify("Ключ владельца сохранён", toast_level_t::success);
    }
    ImGui::EndDisabled();
    if (s.m_has_owner_key) {
        ImGui::SameLine();
        if (ImGui::Button("Убрать ключ")) {
            room.update_settings({{"owner_key", std::string()}});
        }
    }
    draw_background_section(app, state, requests);
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    ImGui::Separator();
    if (ImGui::Button("Закрыть", ImVec2(scaled(tok::button_md), 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void draw_sidebar(app_t& app, main_ui_state_t& state, ImVec2 size) {
    begin_panel("##sidebar", size, 12);
    const auto tab_button = [&](const char* label, icon_t icon, sidebar_tab_t tab, const char* tip) {
        if (icon_button(label, icon, {.m_size = tok::icon_xl, .m_tooltip = tip, .m_active = state.m_tab == tab})) {
            state.m_tab = tab;
        }
        ImGui::SameLine();
    };
    tab_button("##tab_queue", icon_t::queue, sidebar_tab_t::queue, "Очередь");
    tab_button("##tab_search", icon_t::search, sidebar_tab_t::search, "Поиск");
    tab_button("##tab_history", icon_t::history, sidebar_tab_t::history, "Уже смотрели");
    tab_button("##tab_members", icon_t::users, sidebar_tab_t::members, "Участники");
    if (app.room().server_supports("live")) {
        tab_button("##tab_streams", icon_t::live, sidebar_tab_t::streams, "Трансляции");
    }
    ImGui::AlignTextToFramePadding();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(tok::space_xs));
    ImGui::PushFont(fonts().m_semibold, 0);
    switch (state.m_tab) {
    case sidebar_tab_t::queue: ImGui::TextUnformatted("Очередь"); break;
    case sidebar_tab_t::search: ImGui::TextUnformatted("Поиск"); break;
    case sidebar_tab_t::history: ImGui::TextUnformatted("Уже смотрели"); break;
    case sidebar_tab_t::members:
        ImGui::TextUnformatted(std::format("Участники · {}", app.room().room().m_members.size()).c_str());
        break;
    case sidebar_tab_t::streams:
        ImGui::TextUnformatted(app.room().streams().empty()
                                   ? "Трансляции"
                                   : std::format("Трансляции · {}", app.room().streams().size()).c_str());
        break;
    }
    ImGui::PopFont();
    ImGui::Separator();
    switch (state.m_tab) {
    case sidebar_tab_t::queue: draw_queue_tab(app, state); break;
    case sidebar_tab_t::search: draw_search_tab(app, state); break;
    case sidebar_tab_t::history: draw_history_tab(app); break;
    case sidebar_tab_t::members: draw_members_tab(app, state); break;
    case sidebar_tab_t::streams: draw_streams_tab(app, state); break;
    }
    ImGui::EndChild();
}

void draw_status_bar(app_t& app) {
    if (backdrop_active()) {
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const ImVec2 size(ImGui::GetWindowWidth(), scaled(tok::statusbar_h));
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(ImGui::GetWindowPos().x, pos.y),
                                                  ImVec2(ImGui::GetWindowPos().x + size.x, pos.y + size.y),
                                                  color(panel_color()));
    }
    const auto& st = app.player().status();
    const auto& d = app.playback().diagnostics();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + scaled(tok::space_2xl));
    ImGui::AlignTextToFramePadding();
    std::string text;
    if (app.room().current_item() && st.m_has_media) {
        text = std::format("Синхронизация Δ {:+.0f} мс{} · кэш {:.0f} с · декодер {}", d.m_drift * 1000.0,
                           d.m_correcting ? std::format(" (скорость {:.3f})", d.m_rate) : std::string(),
                           st.m_cache_seconds, st.m_hwdec.empty() || st.m_hwdec == "no" ? "программный" : st.m_hwdec);
    } else {
        text = "Готово";
    }
    if (app.bridge_running()) {
        text += " · прокси SOCKS5";
    }
    text_dim(text);
}

void draw_toasts(app_t& app) {
    const palette_t& p = palette();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    float y = display.y - scaled(tok::toast_bottom);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    for (auto it = app.toasts().rbegin(); it != app.toasts().rend(); ++it) {
        const float wrap = scaled(tok::toast_w);
        const ImVec2 ts = ImGui::CalcTextSize(it->m_text.c_str(), nullptr, false, wrap);
        const ImVec2 size(ts.x + scaled(tok::icon_control), ts.y + scaled(tok::space_4xl));
        const ImVec2 a(display.x - size.x - scaled(tok::space_3xl), y - size.y);
        const ImVec4 accent = it->m_level == toast_level_t::error     ? p.m_danger
                            : it->m_level == toast_level_t::warning   ? p.m_warning
                            : it->m_level == toast_level_t::success   ? p.m_success
                                                                       : p.m_accent;
        dl->AddRectFilled(ImVec2(a.x + scaled(tok::space_2xs), a.y + scaled(tok::shadow_offset)), ImVec2(a.x + size.x + scaled(tok::space_2xs), a.y + size.y + scaled(tok::shadow_offset)),
                          IM_COL32(0, 0, 0, 60), scaled(tok::space_lg));
        dl->AddRectFilled(a, ImVec2(a.x + size.x, a.y + size.y), color(p.m_elevated), scaled(tok::space_lg));
        dl->AddRectFilled(a, ImVec2(a.x + scaled(tok::space_xs), a.y + size.y), color(accent), scaled(tok::space_lg), ImDrawFlags_RoundLeft);
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + scaled(tok::toast_pad_x), a.y + scaled(tok::toast_pad_y)), color(p.m_text),
                    it->m_text.c_str(), nullptr, wrap);
        y = a.y - scaled(tok::space_md);
    }
}

void handle_shortcuts(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        return;
    }
    auto& pb = app.playback();
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
        pb.toggle_pause();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
        pb.seek_relative(-5);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
        pb.seek_relative(5);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        app.set_volume(app.settings().m_volume + 5);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        app.set_volume(app.settings().m_volume - 5);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) {
        requests.m_toggle_fullscreen = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_P, false)) {
        requests.m_toggle_pip = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_M, false)) {
        app.toggle_mute();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_N, false)) {
        pb.next();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && state.m_fullscreen) {
        requests.m_toggle_fullscreen = true;
    }
    // Ctrl/⌘+V вне полей ввода: ссылка из буфера обмена — сразу в очередь.
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V) && app.room().in_room()) {
        const char* clip = ImGui::GetClipboardText();
        if (clip && app.add_external_link(clip)) {
            state.m_tab = sidebar_tab_t::queue;
        }
    }
}

} // namespace

bool main_needs_animation(app_t& app, const main_ui_state_t& state) {
    const auto phase = app.playback().phase();
    const bool loading = (app.room().current_item() || app.playback().override_item()) &&
                         (phase == client::local_phase_t::resolving || phase == client::local_phase_t::loading);
    return loading || live_needs_animation(app) || app.adding() || app.search().m_busy || app.deps().m_installing || app.deps().m_checking ||
           app.background_upload().m_busy || app.backdrop().animating(ImGui::GetTime()) ||
           (state.m_fullscreen && time::steady_ms() < state.m_controls_until_ms + 50) || state.m_click_pause_at_ms != 0 ||
           app.room().state() == client::connection_state_t::reconnecting;
}

void draw_main_window(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const double now = ImGui::GetTime();

    // Фон комнаты: черновик во время редактирования, иначе — настройка комнаты.
    auto& backdrop = app.backdrop();
    backdrop.set_target(!app.room().in_room() ? background_t{}
                        : state.m_bg_draft  ? *state.m_bg_draft
                                            : app.room().room().m_settings.m_background);
    const bool show_backdrop = app.room().in_room() && !state.m_fullscreen && backdrop.visible(now);
    set_backdrop_active(show_backdrop);
    if (show_backdrop) {
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        const ImVec2 vmin = viewport->Pos;
        const ImVec2 vmax(vmin.x + viewport->Size.x, vmin.y + viewport->Size.y);
        bg->AddRectFilled(vmin, vmax, color(palette().m_bg));
        backdrop.draw(bg, vmin, vmax, now);
    }

    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, window_color());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panel_color());
    ImGui::Begin("##main", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2);

    if (!app.room().in_room()) {
        draw_top_bar(app, state, requests);
        ImGui::BeginChild("##lobby_scroll", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
        draw_lobby(app, state);
        ImGui::EndChild();
    } else if (state.m_fullscreen) {
        draw_video_area(app, state, frame, requests, ImGui::GetContentRegionAvail());
    } else {
        draw_top_bar(app, state, requests);
        const float gap = scaled(tok::space_lg);
        ImGui::SetCursorPos(ImVec2(gap, ImGui::GetCursorPosY() + gap));
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float sidebar_w = std::min(scaled(tok::sidebar_w), avail.x * tok::sidebar_max_ratio);
        const float left_w = avail.x - sidebar_w - gap * 2;
        const float body_h = avail.y - scaled(tok::statusbar_h) - gap;
        ImGui::BeginGroup();
        const float controls_h = scaled(tok::controls_h);
        draw_video_area(app, state, frame, requests, ImVec2(left_w, std::max(scaled(tok::video_min_h), body_h - controls_h)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(tok::space_xs), scaled(tok::space_xs)));
        // Поверх фона комнаты панель управления получает полупрозрачную подложку для читаемости.
        ImGui::BeginChild("##controls", ImVec2(left_w, controls_h - ImGui::GetStyle().ItemSpacing.y),
                          ImGuiChildFlags_AlwaysUseWindowPadding,
                          (backdrop_active() ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoBackground) |
                              ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        draw_controls(app, state, requests, false);
        if (const auto* item = app.room().current_item()) {
            ImGui::PushFont(fonts().m_semibold, 0);
            text_ellipsis(item->m_title, left_w * 0.7f);
            ImGui::PopFont();
            if (!item->m_author.empty()) {
                ImGui::SameLine();
                text_dim(item->m_author);
            }
        }
        ImGui::EndChild();
        ImGui::EndGroup();
        ImGui::SameLine(0, gap);
        draw_sidebar(app, state, ImVec2(sidebar_w, body_h));
        draw_status_bar(app);
    }
    handle_shortcuts(app, state, requests);
    draw_room_settings(app, state, requests);
    draw_live_dialog(app, state);
    draw_settings(app, state, requests);
    draw_toasts(app);
    ImGui::End();
    ImGui::PopStyleColor(2);
}

} // namespace ph::ui
