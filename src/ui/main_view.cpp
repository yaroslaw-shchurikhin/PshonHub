#include "sources/queue_groups.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "ui/theme.hpp"
#include "ui/views.hpp"

#include <pshon/updater/version.hpp>

#include <imgui_internal.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <vector>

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

float text_w(std::string_view text) {
    return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
}

// Ширина кнопки с подписью при текущем шрифте.
float button_w(std::string_view label) {
    return text_w(label) + ImGui::GetStyle().FramePadding.x * 2;
}

// Карточка: подложка рисуется после содержимого (в нижнем слое), поэтому высота — по содержимому.
class card_t {
public:
    void begin(float width) {
        m_dl = ImGui::GetWindowDrawList();
        m_split.Split(m_dl, 2);
        m_split.SetCurrentChannel(m_dl, 1);
        m_origin = ImGui::GetCursorScreenPos();
        m_width = width;
        m_pad = scaled(tok::space_lg);
        ImGui::SetCursorScreenPos(ImVec2(m_origin.x + m_pad, m_origin.y + m_pad));
        ImGui::BeginGroup();
        ImGui::PushItemWidth(inner());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner());
    }
    float inner() const { return m_width - m_pad * 2; }
    void end() {
        ImGui::PopTextWrapPos();
        ImGui::PopItemWidth();
        ImGui::EndGroup();
        const ImVec2 max(m_origin.x + m_width, ImGui::GetItemRectMax().y + m_pad);
        m_split.SetCurrentChannel(m_dl, 0);
        m_dl->AddRectFilled(m_origin, max, color(panel_color()), scaled(tok::radius_lg));
        m_split.Merge(m_dl);
        ImGui::SetCursorScreenPos(ImVec2(m_origin.x, max.y));
        ImGui::Dummy(ImVec2(m_width, 0));
    }

private:
    ImDrawList* m_dl = nullptr;
    ImDrawListSplitter m_split;
    ImVec2 m_origin{0, 0};
    float m_width = 0;
    float m_pad = 0;
};

void thumbnail_image(app_t& app, const std::string& url, ImVec2 pos, ImVec2 size, bool live) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const palette_t& p = palette();
    const float rounding = scaled(tok::radius_sm);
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
                            color(palette().m_on_video), rounding);
    } else {
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), color(p.m_elevated), rounding);
        const float icon = scaled(tok::icon_sm);
        draw_icon(dl, icon_t::play, ImVec2(std::floor(pos.x + (size.x - icon) * 0.5f), std::floor(pos.y + (size.y - icon) * 0.5f)),
                  icon, color(p.m_text_dim));
    }
    if (live) {
        push_role(text_role_t::tab_strong);
        const char* label = "ЭФИР";
        const ImVec2 ts = ImGui::CalcTextSize(label);
        const float pad = scaled(tok::space_hair);
        const ImVec2 a(pos.x + pad, pos.y + size.y - ts.y - pad * 2);
        dl->AddRectFilled(a, ImVec2(a.x + ts.x + pad * 2, a.y + ts.y), color(p.m_danger), scaled(tok::radius_sm));
        dl->AddText(ImVec2(a.x + pad, a.y), color(palette().m_on_video), label);
        ImGui::PopFont();
    }
}

// ---- лобби ------------------------------------------------------------------------

void draw_connection_card(app_t& app, main_ui_state_t& state, float width) {
    auto& settings = app.settings();
    const palette_t& p = palette();
    const auto conn = app.room().state();
    const bool online = conn != client::connection_state_t::offline;
    card_t card;
    card.begin(width);
    const float inner = card.inner();
    const float x0 = ImGui::GetCursorPosX();
    const float gap = scaled(tok::space_sm);
    const char* action = online ? "Отключиться" : "Подключиться";
    const float action_w = std::max(button_w("Подключиться"), button_w("Отключиться"));
    // Поля на одной линии с кнопкой; в узкой карточке сервер с кнопкой — второй строкой.
    const bool one_row = inner >= scaled(tok::field_md) * 2;
    const float fields_w = one_row ? inner - action_w - gap * 2 : inner;
    const float name_w = one_row ? std::floor(fields_w / (1.0f + tok::lobby_server_ratio)) : inner;
    const float server_w = one_row ? fields_w - name_w : inner - action_w - gap;

    const float y0 = ImGui::GetCursorPosY();
    ImGui::BeginGroup();
    field_label("Ваше имя");
    ImGui::SetNextItemWidth(name_w);
    if (ImGui::InputText("##name", state.m_name.data(), state.m_name.size())) {
        settings.m_display_name = state.m_name.data();
    }
    if (ImGui::IsItemDeactivatedAfterEdit() && online) {
        app.room().set_name(settings.m_display_name);
        app.save_settings();
    }
    ImGui::EndGroup();
    if (one_row) {
        // SetCursorPos вместо SameLine: SameLine унаследовал бы смещение базовой линии поля,
        // и подпись второго поля съехала бы вниз.
        ImGui::SetCursorPos(ImVec2(x0 + name_w + gap, y0));
    }
    ImGui::BeginGroup();
    field_label("Сервер комнат");
    const float field_y = ImGui::GetCursorPosY();
    ImGui::SetNextItemWidth(server_w);
    ImGui::InputTextWithHint("##server", "ws://host:8787/ws", state.m_server.data(), state.m_server.size(),
                             online ? ImGuiInputTextFlags_ReadOnly : 0);
    ImGui::EndGroup();
    ImGui::SameLine(0, gap);
    ImGui::SetCursorPosY(field_y);
    if (ImGui::Button(action, ImVec2(action_w, 0))) {
        if (online) {
            app.disconnect();
        } else {
            app.connect_server(state.m_server.data());
            app.save_settings();
        }
    }

    // Состояние соединения и локальный просмотр.
    const float row_y = ImGui::GetCursorPosY();
    const float local_w = button_w("Смотреть без сервера");
    {
        // Точка по центру строки высотой с кнопку — на одной оси с текстом состояния.
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float r = scaled(tok::dot_r);
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + r, pos.y + ImGui::GetFrameHeight() * 0.5f), r,
                                                    conn == client::connection_state_t::connected ? color(p.m_success)
                                                    : online                                     ? color(p.m_warning)
                                                                                                 : color(p.m_text_dim),
                                                    12);
        ImGui::Dummy(ImVec2(r * 2, ImGui::GetFrameHeight()));
    }
    ImGui::SameLine(0, scaled(tok::space_sm));
    std::string status = client::to_string(conn);
    if (conn == client::connection_state_t::reconnecting) {
        status = std::format("переподключение через {} с", app.room().reconnect_in_ms(time::steady_us()) / 1000 + 1);
    }
    push_role(text_role_t::meta);
    ImGui::SetCursorPosY(row_y + (ImGui::GetFrameHeight() - ImGui::GetTextLineHeight()) * 0.5f);
    const float status_max = inner - local_w - gap * 2 - scaled(tok::dot_r) * 2 -
                             (online && conn != client::connection_state_t::connected ? button_w("Переподключиться") + gap : 0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
    text_ellipsis(status, std::min(text_w(status), std::max(1.0f, status_max)));
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (!app.room().last_error().empty() && online) {
        ImGui::SetItemTooltip("%s", app.room().last_error().c_str());
    }
    if (conn == client::connection_state_t::reconnecting || conn == client::connection_state_t::connecting) {
        ImGui::SameLine(0, gap);
        ImGui::SetCursorPosY(row_y);
        if (ImGui::Button("Переподключиться")) {
            app.room().reconnect_now();
        }
    }
    ImGui::SameLine();
    ImGui::SetCursorPos(ImVec2(x0 + inner - local_w, row_y));
    if (ImGui::Button("Смотреть без сервера", ImVec2(local_w, 0))) {
        app.connect_local();
    }
    ImGui::SetItemTooltip("Локальная комната внутри приложения: очередь, поиск и PiP без сети.");
    card.end();
}

void draw_create_form(main_ui_state_t& state, float inner) {
    section_title("Новая комната");
    field_label("Название");
    ImGui::SetNextItemWidth(inner);
    ImGui::InputTextWithHint("##room_name", "Вечер кино", state.m_room_name.data(), state.m_room_name.size());
    field_label("Пароль (необязательно)");
    ImGui::SetNextItemWidth(inner);
    ImGui::InputText("##room_password", state.m_room_password.data(), state.m_room_password.size(), ImGuiInputTextFlags_Password);
    toggle_row("##public", "Публичная (видна в списке комнат)", &state.m_create_public);
    toggle_row("##pause_all", "Ждать отстающих при буферизации", &state.m_create_pause_all);
    toggle_row("##everyone", "Управлять могут все", &state.m_create_everyone_controls);
}

bool draw_join_form(app_t& app, main_ui_state_t& state, float inner) {
    section_title("Войти по ссылке");
    field_label("Ссылка-приглашение или идентификатор");
    ImGui::SetNextItemWidth(inner);
    ImGui::InputTextWithHint("##join_target", "pshonhub://join?… или a1b2c3d4e5f6", state.m_join_target.data(),
                             state.m_join_target.size());
    field_label("Пароль, если установлен");
    ImGui::SetNextItemWidth(inner);
    const bool enter = ImGui::InputText("##join_password", state.m_join_password.data(), state.m_join_password.size(),
                                        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    const auto& recent = app.settings().m_recent_rooms;
    if (!recent.empty()) {
        field_label("Недавние");
        for (size_t i = 0; i < std::min<size_t>(recent.size(), 3); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const auto& r = recent[i];
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##recent", false, 0, ImVec2(inner, 0))) {
                app.resume_recent(r);
            }
            const std::string name = r.m_name.empty() ? r.m_room : r.m_name;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float id_w = text_w(r.m_room);
            const float name_max = std::max(1.0f, inner - id_w - scaled(tok::space_md));
            ImGui::RenderTextEllipsis(dl, pos, ImVec2(pos.x + name_max, pos.y + ImGui::GetTextLineHeight()), pos.x + name_max,
                                      name.c_str(), nullptr, nullptr);
            dl->AddText(ImVec2(pos.x + inner - id_w, pos.y), color(palette().m_text_dim), r.m_room.c_str());
            ImGui::PopID();
        }
    }
    return enter;
}

std::string format_room_streams_label(const room_summary_t& room) {
    if (room.m_streams.empty()) {
        return {};
    }
    if (room.m_streams.size() == 1) {
        const auto& s = room.m_streams.front();
        return s.m_name.empty() ? std::format("Эфир: {}", s.m_owner) : std::format("Эфир: {} — {}", s.m_owner, s.m_name);
    }
    std::string owners;
    const size_t shown = std::min<size_t>(room.m_streams.size(), 3);
    for (size_t i = 0; i < shown; ++i) {
        if (i > 0) {
            owners += ", ";
        }
        owners += room.m_streams[i].m_owner;
    }
    if (room.m_streams.size() > shown) {
        owners += std::format(" +{}", room.m_streams.size() - shown);
    }
    return std::format("Эфиров {}: {}", room.m_streams.size(), owners);
}

std::string format_room_status_line(const room_summary_t& room) {
    std::string line;
    switch (room.m_playback_state) {
    case room_playback_state_t::playing:
        line = room.m_now_playing.empty() ? std::string("Смотрят видео") : room.m_now_playing;
        break;
    case room_playback_state_t::live:
        line = room.m_now_playing.empty() ? std::string("LIVE") : std::format("LIVE · {}", room.m_now_playing);
        break;
    case room_playback_state_t::paused:
        line = room.m_now_playing.empty() ? std::string("На паузе") : std::format("Пауза · {}", room.m_now_playing);
        break;
    case room_playback_state_t::idle:
        if (!room.m_now_playing.empty()) {
            line = room.m_now_playing;
        }
        break;
    }
    const std::string streams = format_room_streams_label(room);
    if (!streams.empty()) {
        if (!line.empty()) {
            line += " · ";
        }
        line += streams;
    }
    if (!line.empty()) {
        return line;
    }
    if (room.m_queue_size > 0) {
        return std::format("Не играет · в очереди {}", room.m_queue_size);
    }
    return room.m_members > 0 ? std::string("В комнате, пока пусто") : std::string("Пустая комната");
}

void draw_public_rooms(app_t& app, main_ui_state_t& state, float width) {
    card_t card;
    card.begin(width);
    const float inner = card.inner();
    const float btn = scaled(tok::control_h);
    const float x0 = ImGui::GetCursorPosX();
    const float y = ImGui::GetCursorPosY();
    push_role(text_role_t::section);
    ImGui::SetCursorPosY(y + (btn - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::TextUnformatted("Публичные комнаты");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetCursorPos(ImVec2(x0 + inner - btn, y));
    if (icon_button("##refresh_rooms", icon_t::refresh, {.m_tooltip = "Обновить список"})) {
        app.room().list_rooms();
    }
    if (app.public_rooms().empty()) {
        text_dim(app.public_rooms_loaded() ? "Пока никого. Создайте свою комнату!" : "Загрузка…");
    }
    const palette_t& p = palette();
    for (const auto& room : app.public_rooms()) {
        ImGui::PushID(room.m_id.c_str());
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##room", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(inner, 0))) {
            copy_to(state.m_join_target, room.m_id);
            if (!room.m_has_password) {
                app.join(room.m_id, {});
            }
        }
        if (room.m_has_password) {
            ImGui::SetItemTooltip("Нужен пароль — введите его в форме «Войти по ссылке»");
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float line_h = ImGui::GetTextLineHeight();
        float x = pos.x;
        if (room.m_has_password) {
            const float icon = scaled(tok::icon_sm);
            draw_icon(dl, icon_t::lock, ImVec2(x, std::floor(pos.y + (line_h - icon) * 0.5f)), icon, color(p.m_text_dim));
            x += icon + scaled(tok::space_xs);
        }
        const std::string status = format_room_status_line(room);
        const std::string meta = std::format("{} чел. · {}", room.m_members, status);
        const float meta_max = inner * 0.5f;
        const float name_max = std::max(1.0f, pos.x + inner - meta_max - scaled(tok::space_md) - x);
        ImGui::RenderTextEllipsis(dl, ImVec2(x, pos.y), ImVec2(x + name_max, pos.y + line_h), x + name_max, room.m_name.c_str(),
                                  nullptr, nullptr);
        push_role(text_role_t::meta);
        const float meta_x = pos.x + inner - meta_max;
        const float meta_y = pos.y + (line_h - ImGui::GetTextLineHeight()) * 0.5f;
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        ImGui::RenderTextEllipsis(dl, ImVec2(meta_x, meta_y), ImVec2(meta_x + meta_max, meta_y + line_h), meta_x + meta_max,
                                  meta.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::PopID();
    }
    card.end();
}

void draw_lobby(app_t& app, main_ui_state_t& state) {
    auto& settings = app.settings();
    if (!state.m_lobby_initialized) {
        copy_to(state.m_name, settings.m_display_name);
        copy_to(state.m_server, settings.m_server_url);
        state.m_lobby_initialized = true;
    }
    const palette_t& p = palette();
    const float pad = scaled(tok::space_lg);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float width = std::min(avail - pad * 2, scaled(tok::lobby_w));
    const float x0 = std::floor((avail - width) * 0.5f);
    ImGui::SetCursorPos(ImVec2(x0, ImGui::GetCursorPosY() + scaled(tok::space_xl)));
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(x0 + width);
    screen_title("Смотрите вместе");
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_xs));
    text_dim("Синхронный просмотр YouTube, Twitch и любых видео по ссылке. Создайте комнату или войдите по приглашению.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));

    draw_connection_card(app, state, width);
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));

    // Две формы одинаковой ширины с общей линией кнопок; в узком окне — друг под другом.
    const float gap = scaled(tok::space_lg);
    const bool two_columns = width >= scaled(tok::lobby_two_columns_min);
    const float col_w = two_columns ? std::floor((width - gap) * 0.5f) : width;
    const float card_pad = scaled(tok::space_lg);
    const float inner = col_w - card_pad * 2;
    const float btn_h = ImGui::GetFrameHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);
    const ImVec2 origin = ImGui::GetCursorScreenPos();

    const auto form = [&](ImVec2 at, auto&& content) {
        ImGui::SetCursorScreenPos(ImVec2(at.x + card_pad, at.y + card_pad));
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
        content();
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        return ImGui::GetItemRectMax().y - (at.y + card_pad);
    };
    bool join_enter = false;
    const ImVec2 a_at = origin;
    const float a_h = form(a_at, [&] { draw_create_form(state, inner); });
    const float button_gap = scaled(tok::space_lg);
    const ImVec2 b_at = two_columns ? ImVec2(origin.x + col_w + gap, origin.y)
                                    : ImVec2(origin.x, origin.y + card_pad * 2 + a_h + button_gap + btn_h + gap);
    const float b_h = form(b_at, [&] { join_enter = draw_join_form(app, state, inner); });
    const float a_content = two_columns ? std::max(a_h, b_h) : a_h;
    const float b_content = two_columns ? std::max(a_h, b_h) : b_h;
    const auto button_y = [&](ImVec2 at, float content_h) { return at.y + card_pad + content_h + button_gap; };

    ImGui::SetCursorScreenPos(ImVec2(a_at.x + card_pad, button_y(a_at, a_content)));
    const bool online = app.room().state() != client::connection_state_t::offline;
    const auto submit_create = [&](bool persistent) {
        client::create_room_options_t options;
        options.m_name = state.m_room_name.data();
        options.m_password = state.m_room_password.data();
        options.m_visibility = state.m_create_public ? visibility_t::public_room : visibility_t::private_room;
        options.m_buffering = state.m_create_pause_all ? buffering_policy_t::pause_all : buffering_policy_t::continue_playback;
        options.m_everyone_controls = state.m_create_everyone_controls;
        options.m_persistent = persistent;
        if (!online) {
            app.connect_server(state.m_server.data());
        }
        app.create_room(options);
    };
    const icon_text_button_options_t temp_opts{
        .m_icon = icon_t::clock,
        .m_tooltip = "Создать временную комнату (удалится через 10 мин после выхода всех)",
        .m_secondary = true,
    };
    const float btn_gap = scaled(tok::space_sm);
    const float temp_w = icon_text_button_width("Временная", temp_opts);
    if (icon_text_button("##lobby_create_temp", "Временная", temp_opts)) {
        submit_create(false);
    }
    ImGui::SameLine(0, btn_gap);
    if (accent_button("Создать комнату", ImVec2(std::max(1.0f, inner - temp_w - btn_gap), 0))) {
        submit_create(true);
    }
    ImGui::SetItemTooltip("Создать постоянную комнату (сохраняется на сервере)");
    ImGui::SetCursorScreenPos(ImVec2(b_at.x + card_pad, button_y(b_at, b_content)));
    if (accent_button("Войти", ImVec2(inner, 0)) || join_enter) {
        app.join(state.m_join_target.data(), state.m_join_password.data());
    }

    split.SetCurrentChannel(dl, 0);
    const auto card_bg = [&](ImVec2 at, float content_h) {
        const ImVec2 max(at.x + col_w, button_y(at, content_h) + btn_h + card_pad);
        dl->AddRectFilled(at, max, color(panel_color()), scaled(tok::radius_lg));
        return max.y;
    };
    const float bottom = std::max(card_bg(a_at, a_content), card_bg(b_at, b_content));
    split.Merge(dl);
    ImGui::SetCursorScreenPos(ImVec2(origin.x, bottom));
    ImGui::Dummy(ImVec2(width, 0));

    // Публичные комнаты
    if (online && !app.room().is_local()) {
        ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
        draw_public_rooms(app, state, width);
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xl)));
    ImGui::EndGroup();
    (void)p;
}

// ---- верхняя панель ----------------------------------------------------------------

// Сколько людей в комнате — видно сразу; щелчок открывает «Участников».
// Считаются только подключённые: отключившийся участник ещё числится в комнате, пока его ждут.
float members_chip_w(app_t& app) {
    const auto& members = app.room().room().m_members;
    const auto online = std::ranges::count_if(members, [](const auto& m) { return m.m_connected; });
    push_role(text_role_t::meta);
    const float w = scaled(tok::space_sm) * 2 + scaled(tok::icon_sm) + scaled(tok::space_xs) + text_w(std::to_string(online));
    ImGui::PopFont();
    return w;
}

void draw_members_chip(app_t& app, main_ui_state_t& state, float height) {
    const palette_t& p = palette();
    const auto& members = app.room().room().m_members;
    const auto online = std::ranges::count_if(members, [](const auto& m) { return m.m_connected; });
    const std::string label = std::to_string(online);
    const float pad = scaled(tok::space_sm);
    const float icon = scaled(tok::icon_sm);
    const float gap = scaled(tok::space_xs);
    const ImVec2 size(members_chip_w(app), height);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton("##members_chip", size)) {
        state.m_section = room_section_t::watch;
        state.m_tab = sidebar_tab_t::members;
    }
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(min, ImVec2(min.x + size.x, min.y + size.y), color(p.m_elevated), scaled(tok::radius_md));
    }
    focus_ring(min, ImVec2(min.x + size.x, min.y + size.y), scaled(tok::radius_md));
    const ImU32 fg = color(hovered ? p.m_text : p.m_text_dim);
    draw_icon(dl, icon_t::users, ImVec2(min.x + pad, std::floor(min.y + (size.y - icon) * 0.5f)), icon, fg);
    push_role(text_role_t::meta);
    dl->AddText(ImVec2(min.x + pad + icon + gap, min.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f), fg, label.c_str());
    ImGui::PopFont();
    if (hovered && ImGui::BeginTooltip()) {
        text_meta("Участники — открыть список");
        for (const auto& m : members) {
            if (m.m_connected) {
                ImGui::TextUnformatted(m.m_name.c_str());
            }
        }
        const auto companions = std::ranges::count_if(members, [](const auto& m) { return m.m_companion; });
        if (const auto away = static_cast<std::ptrdiff_t>(members.size()) - online - companions; away > 0) {
            text_meta(std::format("нет связи: {}", away));
        }
        ImGui::EndTooltip();
    }
}

struct connection_status_t {
    std::string m_text;
    std::string m_tooltip;
    ImU32 m_dot = 0;
    bool m_reconnect = false; // показать кнопку «Переподключиться сейчас»
};

connection_status_t connection_status(app_t& app) {
    const palette_t& p = palette();
    auto& room = app.room();
    connection_status_t s;
    if (room.is_local()) {
        s.m_text = "Без сервера";
        s.m_tooltip = "Комната внутри приложения, без сервера";
        s.m_dot = color(p.m_text_dim);
        return s;
    }
    switch (room.state()) {
    case client::connection_state_t::connected:
        s.m_text = "В комнате";
        s.m_tooltip = std::format("Сервер {} · задержка {} мс", room.server_label(), room.clock().rtt_us() / 1000);
        s.m_dot = color(p.m_success);
        break;
    case client::connection_state_t::reconnecting:
        s.m_text = std::format("Переподключение через {} с", room.reconnect_in_ms(time::steady_us()) / 1000 + 1);
        s.m_tooltip = room.last_error().empty() ? std::string("Связь с сервером потеряна") : room.last_error();
        s.m_dot = color(p.m_warning);
        s.m_reconnect = true;
        break;
    case client::connection_state_t::connecting:
        s.m_text = "Подключение…";
        s.m_dot = color(p.m_warning);
        s.m_reconnect = true;
        break;
    case client::connection_state_t::offline:
        s.m_text = "Нет связи";
        s.m_tooltip = room.last_error();
        s.m_dot = color(p.m_danger);
        break;
    }
    return s;
}

// ---- разделы комнаты ----------------------------------------------------------------

struct section_tab_t {
    room_section_t m_section;
    std::string m_label;
    std::string m_tooltip;
    bool m_live_dot = false; // кто-то в эфире
    std::optional<icon_t> m_icon;
    ImVec4 m_icon_color{};
    bool m_unseen = false;
    ImVec4 m_unseen_color{};
};

std::vector<section_tab_t> section_tabs(app_t& app) {
    const palette_t& p = palette();
    const auto& room = app.room();
    const auto& streams = room.streams();
    const size_t n = streams.size();
    const auto& act = app.activity();

    // Вкладка «Смотреть вместе»: показывает, играет ли сейчас общее видео и есть ли непросмотренный старт.
    section_tab_t watch_tab;
    watch_tab.m_section = room_section_t::watch;
    watch_tab.m_label = "Смотреть вместе";
    watch_tab.m_unseen = act.unseen_watch();
    watch_tab.m_unseen_color = p.m_accent;
    if (const auto* item = room.current_item()) {
        const bool playing = !room.room().m_playback.m_timeline.m_paused;
        watch_tab.m_icon = playing ? icon_t::play : icon_t::pause;
        watch_tab.m_icon_color = watch_tab.m_unseen ? p.m_accent : (playing ? p.m_success : p.m_text_dim);
        const std::string title = item->m_title.empty() ? item->m_locator : item->m_title;
        watch_tab.m_tooltip = std::format("{}: «{}»", playing ? "Сейчас играет" : "На паузе", title);
    } else {
        watch_tab.m_tooltip = "Общий плеер, очередь и участники";
    }

    std::vector<section_tab_t> out;
    out.push_back(std::move(watch_tab));

    if (streams_section_available(app)) {
        // Вкладка «Эфиры»: красная точка, счётчик и список активных авторов в подсказке.
        section_tab_t streams_tab;
        streams_tab.m_section = room_section_t::streams;
        streams_tab.m_label = n > 0 ? std::format("Эфиры {}", n) : std::string("Эфиры");
        streams_tab.m_live_dot = n > 0;
        streams_tab.m_unseen = act.unseen_streams() && n > 0;
        streams_tab.m_unseen_color = p.m_danger;
        if (n > 0) {
            std::string tip = std::format("В эфире {}:", n);
            const size_t shown = std::min<size_t>(n, 3);
            for (size_t i = 0; i < shown; ++i) {
                const auto& s = streams[i];
                const auto* m = room.member(s.m_owner);
                const std::string author = m && !m->m_name.empty() ? m->m_name : std::string("Участник");
                tip += std::format("\n• {} — {}", author, s.m_name);
            }
            if (n > shown) {
                tip += std::format("\nи ещё {}", n - shown);
            }
            streams_tab.m_tooltip = std::move(tip);
        } else {
            streams_tab.m_tooltip = "Эфиры участников";
        }
        out.push_back(std::move(streams_tab));
    }

    if (streamers_section_available(app)) {
        const auto& streamers = room.streamers();
        const auto& service = app.streamers();
        const size_t live_n = service.live_count();
        section_tab_t streamers_tab;
        streamers_tab.m_section = room_section_t::streamers;
        streamers_tab.m_label = live_n > 0 ? std::format("Стримеры {}", live_n) : std::string("Стримеры");
        streamers_tab.m_live_dot = live_n > 0;
        if (live_n > 0) {
            std::string tip = std::format("Сейчас в эфире {}:", live_n);
            size_t shown = 0;
            for (const auto& s : streamers) {
                const auto* st = service.status(s.m_id);
                if (!st || st->m_state != media::streamer_check_state_t::live) {
                    continue;
                }
                if (shown < 5) {
                    const std::string name = st->m_display_name.empty() ? s.m_name : st->m_display_name;
                    tip += std::format("\n• {}", name);
                }
                ++shown;
            }
            if (live_n > 5) {
                tip += std::format("\nи ещё {}", live_n - 5);
            }
            streamers_tab.m_tooltip = std::move(tip);
        } else {
            streamers_tab.m_tooltip = "Постоянный список стримеров комнаты";
        }
        out.push_back(std::move(streamers_tab));
    }

    return out;
}

float section_tab_w(const section_tab_t& tab) {
    // Ширина по полужирной подписи: вкладка не меняет размер при выборе.
    push_role(text_role_t::body_strong);
    float w = scaled(tok::space_md) * 2 + text_w(tab.m_label);
    ImGui::PopFont();
    if (tab.m_live_dot) {
        w += scaled(tok::dot_r) * 2 + scaled(tok::space_sm);
    }
    if (tab.m_icon) {
        w += scaled(tok::icon_xs) + scaled(tok::space_xs);
    }
    if (tab.m_unseen && !tab.m_live_dot) {
        w += scaled(tok::dot_badge_r) * 2 + scaled(tok::space_xs);
    }
    return std::floor(w);
}

float section_tabs_w(const std::vector<section_tab_t>& tabs) {
    float w = 0;
    for (const auto& t : tabs) {
        w += section_tab_w(t);
    }
    return w + scaled(tok::space_xs) * static_cast<float>(tabs.size() - 1);
}

// Разделы во всю высоту шапки; выбранный — подпись основным цветом и акцентная полоса снизу.
// Щелчок меняет только раздел: эфир не открывается, команды комнате не уходят.
void draw_section_tabs(main_ui_state_t& state, const std::vector<section_tab_t>& tabs, float height) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = scaled(tok::dot_r);
    const float br = scaled(tok::dot_badge_r);
    const float icon_sz = scaled(tok::icon_xs);
    for (size_t i = 0; i < tabs.size(); ++i) {
        const auto& t = tabs[i];
        if (i > 0) {
            ImGui::SameLine(0, scaled(tok::space_xs));
        }
        ImGui::PushID(static_cast<int>(i));
        const float w = section_tab_w(t);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const ImVec2 max(min.x + w, min.y + height);
        if (ImGui::InvisibleButton("##section", ImVec2(w, height))) {
            state.m_section = t.m_section;
        }
        ImGui::SetItemTooltip("%s", t.m_tooltip.c_str());
        const bool selected = state.m_section == t.m_section;
        const bool hovered = ImGui::IsItemHovered();
        const bool show_unseen = t.m_unseen && !selected;
        if (show_unseen) {
            const float inset = scaled(tok::space_xs);
            dl->AddRectFilled(ImVec2(min.x, min.y + inset), ImVec2(max.x, max.y - inset), color(t.m_unseen_color, 0.14f),
                              scaled(tok::radius_md));
        }
        const ImU32 fg = color(selected || hovered || show_unseen ? p.m_text : p.m_text_dim);
        push_role(selected ? text_role_t::body_strong : text_role_t::body);
        const float dot_w = t.m_live_dot ? r * 2 + scaled(tok::space_sm) : 0.0f;
        const float ic_w = t.m_icon ? icon_sz + scaled(tok::space_xs) : 0.0f;
        const float badge_w = (show_unseen && !t.m_live_dot) ? br * 2 + scaled(tok::space_xs) : 0.0f;
        const float tw = text_w(t.m_label);
        float x = std::floor(min.x + (w - dot_w - ic_w - tw - badge_w) * 0.5f);
        if (t.m_live_dot) {
            dl->AddCircleFilled(ImVec2(x + r, min.y + height * 0.5f), r, color(p.m_danger), 12);
            x += dot_w;
        }
        if (t.m_icon) {
            draw_icon(dl, *t.m_icon, ImVec2(x, std::floor(min.y + (height - icon_sz) * 0.5f)), icon_sz,
                      color(t.m_icon_color));
            x += ic_w;
        }
        dl->AddText(ImVec2(x, std::floor(min.y + (height - ImGui::GetTextLineHeight()) * 0.5f)), fg, t.m_label.c_str());
        x += tw;
        if (show_unseen && !t.m_live_dot) {
            x += scaled(tok::space_xs);
            dl->AddCircleFilled(ImVec2(x + br, min.y + height * 0.5f), br, color(t.m_unseen_color), 12);
        }
        ImGui::PopFont();
        if (selected) {
            dl->AddRectFilled(ImVec2(min.x, max.y - scaled(tok::marker)), max, color(p.m_accent), scaled(tok::marker) * 0.5f);
        }
        focus_ring(min, max, scaled(tok::radius_sm));
        ImGui::PopID();
    }
}

void draw_top_bar(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    (void)requests;
    const palette_t& p = palette();
    auto& room = app.room();
    const float bar_h = scaled(tok::topbar_h);
    const float pad = scaled(tok::space_lg);
    const float btn = scaled(tok::control_h);
    const float gap = scaled(tok::space_xs);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panel_color());
    ImGui::BeginChild("##topbar", ImVec2(0, bar_h), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wpos = ImGui::GetWindowPos();
    const float ww = ImGui::GetWindowWidth();
    dl->AddRectFilled(ImVec2(wpos.x, wpos.y + bar_h - scaled(tok::line)), ImVec2(wpos.x + ww, wpos.y + bar_h), color(p.m_border));
    const float btn_y = std::floor((bar_h - btn) * 0.5f);
    const bool in_room = room.in_room();
    const bool local = room.is_local();
    const bool owner = in_room && room.is_owner();

    // Справа: приглашение, веб-приглашение, настройки комнаты, выход и общие настройки.
    const std::string web_link = in_room && !local ? app.web_invite_link() : std::string();
    const bool has_web_invite = !web_link.empty();
    const float room_w = button_w("Комната");
    float right_w = btn;
    if (in_room) {
        right_w += gap + btn;
        if (owner) {
            right_w += gap + room_w;
        }
        if (!local) {
            right_w += gap + btn;
            if (has_web_invite) {
                right_w += gap + btn;
            }
        }
    }
    const float right_x = ww - pad - right_w;
    ImGui::SetCursorPos(ImVec2(right_x, btn_y));
    if (in_room && !local) {
        const std::string tip = std::format("Скопировать приглашение · {}", room.room().m_room_id);
        if (icon_button("##copy_invite", icon_t::link, {.m_tooltip = tip.c_str()})) {
            ImGui::SetClipboardText(app.invite_link().c_str());
            app.notify("Ссылка-приглашение скопирована", toast_level_t::success);
        }
        ImGui::SameLine(0, gap);
        if (has_web_invite) {
            const std::string web_tip = std::format("Скопировать веб-ссылку · {}", web_link);
            if (icon_button("##copy_web_invite", icon_t::globe, {.m_tooltip = web_tip.c_str()})) {
                ImGui::SetClipboardText(web_link.c_str());
                app.notify("Веб-ссылка скопирована", toast_level_t::success);
            }
            ImGui::SameLine(0, gap);
        }
    }
    if (owner) {
        if (ImGui::Button("Комната", ImVec2(room_w, btn))) {
            state.m_room_settings_open = true;
        }
        ImGui::SetItemTooltip("Настройки комнаты");
        ImGui::SameLine(0, gap);
    }
    if (in_room) {
        if (icon_button("##leave", icon_t::log_out, {.m_tooltip = "Выйти из комнаты"})) {
            room.leave_room();
            if (room.is_local()) {
                app.disconnect();
            }
        }
        ImGui::SameLine(0, gap);
    }
    const bool update_pending = app.update_pending();
    if (icon_button("##settings", icon_t::settings,
                    {.m_tooltip = update_pending ? "Настройки · доступно обновление PshonHub" : "Настройки"})) {
        state.m_settings_open = true;
        if (update_pending) {
            state.m_settings_tab = settings_tab_t::updates;
        }
    }
    if (update_pending) {
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        dl->AddCircleFilled(ImVec2(max.x - scaled(tok::space_sm), min.y + scaled(tok::space_sm)), scaled(tok::dot_badge_r),
                            color(p.m_success));
    }

    // Разделы комнаты — только если доступно больше одного раздела (иначе вкладки не нужны).
    std::vector<section_tab_t> tabs = in_room ? section_tabs(app) : std::vector<section_tab_t>{};
    const bool sections = tabs.size() > 1;
    if (!sections) {
        tabs.clear();
        state.m_section = room_section_t::watch;
    } else if (std::ranges::none_of(tabs, [&](const section_tab_t& t) { return t.m_section == state.m_section; })) {
        state.m_section = room_section_t::watch;
    }
    const float tabs_w = sections ? section_tabs_w(tabs) : 0.0f;

    // Слева: логотип, название комнаты и одно состояние соединения.
    ImGui::SetCursorPos(ImVec2(pad, std::floor((bar_h - scaled(tok::font_logo)) * 0.5f)));
    draw_logo(tok::font_logo);
    float left_end = pad;
    if (in_room) {
        const connection_status_t status = connection_status(app);
        push_role(text_role_t::meta);
        const float status_full_w = scaled(tok::dot_r) * 2 + scaled(tok::space_sm) + text_w(status.m_text);
        ImGui::PopFont();
        const float chip_w = local ? 0.0f : members_chip_w(app) + scaled(tok::space_sm);
        const float live_full_w = live_indicator_width(app);
        const float reconnect_w = status.m_reconnect ? gap + btn : 0.0f;
        const bool locked = room.room().m_settings.m_has_password;
        const float lock_w = locked ? scaled(tok::icon_sm) + scaled(tok::space_xs) : 0.0f;
        const bool can_switch = !local;
        const size_t rooms_count = app.public_rooms().size();
        const std::string badge_text = rooms_count > 1 ? std::to_string(rooms_count) : std::string();
        push_role(text_role_t::meta);
        const float badge_pad_x = scaled(tok::space_xs) + scaled(tok::space_hair);
        const float badge_w = !badge_text.empty() ? text_w(badge_text) + badge_pad_x * 2 : 0.0f;
        const float badge_h = ImGui::GetTextLineHeight() + scaled(tok::space_hair) * 2;
        ImGui::PopFont();
        const float sw_pad_x = can_switch ? scaled(tok::space_sm) : 0.0f;
        const float chevron_w = can_switch ? scaled(tok::icon_sm) + scaled(tok::space_xs) : 0.0f;
        const float badge_part = (can_switch && badge_w > 0) ? scaled(tok::space_xs) + badge_w : 0.0f;
        const float switcher_chrome_w = sw_pad_x * 2 + lock_w + badge_part + chevron_w;

        ImGui::SameLine(0, scaled(tok::space_md));
        const float name_x = ImGui::GetCursorPosX();
        const std::string& name = room.room().m_settings.m_name;
        // Место под название; если его мало, сначала подпись состояния сворачивается в точку
        // (текст — в подсказке), затем прячется индикатор своего эфира (он есть и во вкладке «Эфиры»).
        const float tabs_part = tabs_w > 0 ? tabs_w + scaled(tok::space_md) * 2 : 0.0f;
        const auto name_room_for = [&](float status_w, float live_w) {
            return right_x - scaled(tok::space_md) - name_x - switcher_chrome_w - scaled(tok::space_md) - status_w - reconnect_w - chip_w -
                   (live_w > 0 ? live_w + scaled(tok::space_sm) : 0.0f) - tabs_part;
        };
        float status_w = status_full_w;
        float live_w = live_full_w;
        if (name_room_for(status_w, live_w) < scaled(tok::room_title_min_w)) {
            status_w = scaled(tok::dot_r) * 2 + scaled(tok::space_sm);
        }
        if (name_room_for(status_w, live_w) < scaled(tok::room_title_min_w)) {
            live_w = 0.0f;
        }
        const bool status_compact = status_w < status_full_w;
        const float name_room = name_room_for(status_w, live_w);
        push_role(text_role_t::body_strong);
        const float name_w = std::max(0.0f, std::min({text_w(name), scaled(tok::room_title_max_w), name_room}));
        const float name_line_h = ImGui::GetTextLineHeight();
        if (can_switch) {
            const float btn_w = std::max(btn, switcher_chrome_w + name_w);
            ImGui::SetCursorPos(ImVec2(name_x, btn_y));
            const ImVec2 sw_min = ImGui::GetCursorScreenPos();
            const ImVec2 sw_max(sw_min.x + btn_w, sw_min.y + btn);
            // Якорь поповера обновляем каждый кадр, чтобы Ctrl+K открывался прямо под кнопкой комнаты.
            state.m_switcher_anchor = ImVec2(sw_min.x, sw_max.y + scaled(tok::space_xs));
            if (ImGui::InvisibleButton("##room_switcher_btn", ImVec2(btn_w, btn), ImGuiButtonFlags_EnableNav)) {
                state.m_room_switcher_request_open = true;
            }
            const bool hovered = ImGui::IsItemHovered();
            if (hovered || state.m_room_switcher_visible) {
                dl->AddRectFilled(sw_min, sw_max, color(p.m_elevated), scaled(tok::radius_md));
            }
            focus_ring(sw_min, sw_max, scaled(tok::radius_md));
#ifdef __APPLE__
            ImGui::SetItemTooltip("Переключить комнату (Cmd+K)");
#else
            ImGui::SetItemTooltip("Переключить комнату (Ctrl+K)");
#endif
            float sx = sw_min.x + sw_pad_x;
            if (locked) {
                const float icon = scaled(tok::icon_sm);
                draw_icon(dl, icon_t::lock, ImVec2(sx, std::floor(sw_min.y + (btn - icon) * 0.5f)), icon, color(p.m_text_dim));
                sx += lock_w;
            }
            if (name_w > 0) {
                const float ty = std::floor(sw_min.y + (btn - name_line_h) * 0.5f);
                ImGui::RenderTextEllipsis(dl, ImVec2(sx, ty), ImVec2(sx + name_w, ty + name_line_h), sx + name_w,
                                          name.c_str(), nullptr, nullptr);
                sx += name_w;
            }
            ImGui::PopFont();
            if (badge_w > 0) {
                sx += scaled(tok::space_xs);
                const float by = std::floor(sw_min.y + (btn - badge_h) * 0.5f);
                const ImVec2 bmin(sx, by);
                const ImVec2 bmax(sx + badge_w, by + badge_h);
                dl->AddRectFilled(bmin, bmax, color(p.m_elevated), scaled(tok::radius_sm));
                dl->AddRect(bmin, bmax, color(p.m_border), scaled(tok::radius_sm));
                push_role(text_role_t::meta);
                dl->AddText(ImVec2(sx + badge_pad_x, std::floor(by + (badge_h - ImGui::GetTextLineHeight()) * 0.5f)),
                            color(p.m_text_dim), badge_text.c_str());
                ImGui::PopFont();
                sx += badge_w;
            }
            const float chev = scaled(tok::icon_sm);
            sx += scaled(tok::space_xs);
            draw_icon(dl, icon_t::chevron_down, ImVec2(sx, std::floor(sw_min.y + (btn - chev) * 0.5f)), chev,
                      color(hovered || state.m_room_switcher_visible ? p.m_text : p.m_text_dim));
        } else {
            ImGui::SetCursorPosY(std::floor((bar_h - name_line_h) * 0.5f));
            if (name_w > 0) {
                text_ellipsis(name, name_w);
            }
            ImGui::PopFont();
            if (locked) {
                const float icon = scaled(tok::icon_sm);
                draw_icon(dl, icon_t::lock,
                          ImVec2(wpos.x + name_x + name_w + scaled(tok::space_xs), wpos.y + std::floor((bar_h - icon) * 0.5f)),
                          icon, color(p.m_text_dim));
            }
        }
        float x = name_x + (can_switch ? std::max(btn, switcher_chrome_w + name_w) : name_w + lock_w);
        // Состояние: точка и подпись; подробности — в подсказке.
        x += scaled(tok::space_md);
        ImGui::SetCursorPos(ImVec2(x, btn_y));
        ImGui::InvisibleButton("##conn_status", ImVec2(status_w, btn));
        const std::string status_tip = status_compact ? (status.m_tooltip.empty() ? status.m_text : status.m_text + "\n" + status.m_tooltip)
                                                      : status.m_tooltip;
        if (!status_tip.empty()) {
            ImGui::SetItemTooltip("%s", status_tip.c_str());
        }
        const float r = scaled(tok::dot_r);
        dl->AddCircleFilled(ImVec2(wpos.x + x + r, wpos.y + bar_h * 0.5f), r, status.m_dot, 12);
        if (!status_compact) {
            push_role(text_role_t::meta);
            dl->AddText(ImVec2(wpos.x + x + r * 2 + scaled(tok::space_sm), wpos.y + std::floor((bar_h - ImGui::GetTextLineHeight()) * 0.5f)),
                        color(p.m_text_dim), status.m_text.c_str());
            ImGui::PopFont();
        }
        x += status_w;
        if (status.m_reconnect) {
            ImGui::SetCursorPos(ImVec2(x + gap, btn_y));
            if (icon_button("##reconnect", icon_t::refresh, {.m_tooltip = "Переподключиться сейчас"})) {
                room.reconnect_now();
            }
            x += reconnect_w;
        }
        if (!local) {
            ImGui::SetCursorPos(ImVec2(x + scaled(tok::space_sm), btn_y));
            draw_members_chip(app, state, btn);
            x += chip_w;
        }
        if (live_w > 0) {
            ImGui::SetCursorPos(ImVec2(x + scaled(tok::space_sm), btn_y));
            draw_live_indicator(app, state);
            x += live_w + scaled(tok::space_sm);
        }
        left_end = x;
    }
    // По центру окна, если не задевает левую и правую части; иначе — между ними.
    if (sections) {
        const float lo = left_end + scaled(tok::space_md);
        const float hi = right_x - scaled(tok::space_md) - tabs_w;
        const float tx = std::max(lo, std::min(std::floor((ww - tabs_w) * 0.5f), hi));
        ImGui::SetCursorPos(ImVec2(tx, 0));
        draw_section_tabs(state, tabs, bar_h);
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
    const bool has_item = app.room().current_item() != nullptr;
    const std::string live_text = live_placeholder_text(app);
    // Комната в фоне (эфиры у себя без плитки общего видео) или её эфир уже открыт плиткой.
    const bool away = pb.away();
    if (pb.background()) {
        // Плеер комнаты остаётся на её шкале без видео и звука: возврат — сразу к текущей позиции.
        text = "Вы смотрите эфиры у себя. Комната продолжает без вас";
    } else if (away) {
        text = "Комната показывает эфир, который открыт у вас плиткой в «Эфирах»";
    } else if (state.m_in_pip) {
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
    const bool loading = !state.m_in_pip && !away && has_item &&
                         (pb.phase() == client::local_phase_t::resolving || pb.phase() == client::local_phase_t::loading);
    if (loading) {
        const float r = scaled(tok::spinner_lg);
        const float t = static_cast<float>(ImGui::GetTime()) * 6.0f;
        dl->PathArcTo(ImVec2(center.x, center.y - scaled(tok::space_xl)), r, t, t + 4.4f, 32);
        dl->PathStroke(color(p.m_accent), scaled(tok::stroke_bold));
    }
    const float wrap = std::min(max.x - min.x - scaled(tok::space_3xl), scaled(tok::placeholder_wrap));
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap);
    ImGui::SetCursorScreenPos(ImVec2(center.x - ts.x * 0.5f, center.y + (loading ? scaled(tok::space_xs) : -ts.y * 0.5f)));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    // Кадр видео всегда тёмный: текст светлый в обеих темах.
    ImGui::PushStyleColor(ImGuiCol_Text, pb.phase() == client::local_phase_t::error ? p.m_danger : ImVec4(p.m_on_video.x, p.m_on_video.y, p.m_on_video.z, 0.78f));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    if (away && !state.m_fullscreen) {
        // Две кнопки рядом: вернуться к комнате (эфиры у себя закрываются) или перейти к ним.
        const float w = scaled(tok::button_w_lg);
        const float gap = scaled(tok::space_sm);
        ImGui::SetCursorScreenPos(ImVec2(center.x - w - gap * 0.5f, center.y + ts.y * 0.5f + scaled(tok::space_md)));
        if (ImGui::Button("Вернуться к комнате", ImVec2(w, 0))) {
            app.return_to_room();
        }
        ImGui::SetItemTooltip("Закрыть эфиры у себя и продолжить с комнатой с её текущего места");
        ImGui::SameLine(0, gap);
        if (ImGui::Button("Открыть эфиры", ImVec2(w, 0))) {
            state.m_section = room_section_t::streams;
        }
    } else if (pb.phase() == client::local_phase_t::error && !state.m_in_pip) {
        ImGui::SetCursorScreenPos(ImVec2(center.x - scaled(tok::button_w) * 0.5f, center.y + ts.y + scaled(tok::space_md)));
        if (ImGui::Button("Повторить", ImVec2(scaled(tok::button_w), 0))) {
            pb.retry();
        }
    }
}

void draw_stream_popup(app_t& app) {
    auto& pb = app.playback();
    auto& room = app.room();
    const bool control = room.can_control();
    const auto* request = pb.request();
    if (!pb.is_live()) {
        text_meta("Скорость (для всех)");
        static constexpr float k_rates[] = {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f};
        const double room_rate = room.room().m_playback.m_timeline.m_rate;
        ImGui::BeginDisabled(!control);
        for (size_t i = 0; i < std::size(k_rates); ++i) {
            const float r = k_rates[i];
            if (i > 0) {
                ImGui::SameLine(0, scaled(tok::space_xs));
            }
            const bool selected = std::abs(room_rate - r) < 0.01;
            if (ImGui::Selectable(std::format("{:g}×", r).c_str(), selected, 0, ImGui::CalcTextSize("0.75×"))) {
                pb.set_rate(r);
            }
        }
        ImGui::EndDisabled();
        if (!control) {
            text_meta("Скорость меняет владелец комнаты");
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
        if (toggle_row("##audio_only", "Только звук", &audio_only)) {
            pb.set_audio_only(audio_only, time::steady_us());
        }
        ImGui::SetItemTooltip("Видео не декодируется, автор трансляции перестаёт его вам присылать");
    }
    if (!request) {
        text_meta("Поток ещё не загружен");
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
}

// Перемотка и ряд управления: слева транспорт, звук и время; справа параметры видео, широкий режим
// (wide_toggle — только общий плеер раздела «Смотреть вместе»), PiP и полный экран.
void draw_controls(app_t& app, main_ui_state_t& state, window_requests_t& requests, bool overlay, bool wide_toggle = false) {
    auto& pb = app.playback();
    auto& room = app.room();
    const auto& st = app.player().status();
    const palette_t& p = palette();
    const bool control = room.can_control();
    const bool away = app.playback().away(); // комната в фоне или её эфир открыт плиткой: команды не уходят
    const bool has_item = room.current_item() != nullptr && !away;
    const int64_t now_us = time::steady_us();
    const double position = pb.display_position(now_us);
    const double duration = pb.duration();
    const bool live = pb.is_live();
    // Эфир с окном перемотки (ADR 0031): полоса — окно в метках потока, правый край — живой край.
    const auto live_window = pb.live_window();
    const bool live_shifted = pb.live_shifted();
    const char* no_control = "Управляет владелец комнаты";

    const double buffered = st.m_has_media ? st.m_position + st.m_cache_seconds : 0.0;
    if (!live) {
        if (auto target = seek_bar("##seek", state.m_seek, position, duration, buffered, control && pb.can_seek() && has_item,
                                   overlay, {pb.chapters(), pb.skip_segments()})) {
            pb.seek(*target);
        }
    } else if (live_window) {
        const double start = live_window->m_start;
        if (auto target = seek_bar("##seek", state.m_seek, position - start, live_window->m_end - start, buffered - start,
                                   control && has_item, overlay, {.m_behind_end = true})) {
            pb.seek(*target + start);
        }
    } else {
        ImGui::Dummy(ImVec2(0, scaled(tok::seek_h)));
    }
    const bool can_rewind = live ? live_window.has_value() : true;
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_xs));

    const float row_y = ImGui::GetCursorPosY();
    const float row_h = scaled(tok::control_primary);
    const float btn = scaled(tok::control_h);
    const float btn_y = row_y + std::floor((row_h - btn) * 0.5f);
    const float content_w = ImGui::GetContentRegionAvail().x;
    const float right_n = wide_toggle ? 4.0f : 3.0f;
    const float right_w = btn * right_n + scaled(tok::space_xs) * (right_n - 1);
    // Вторичные промежутки сжимаются, если ряд не помещается.
    float time_w = 0.0f;
    {
        const std::string pattern = duration > 0 ? str::format_duration(duration) : std::string("--:--");
        time_w = text_w(pattern) * 2 + text_w(" / ");
    }
    const float wide_need = row_h + scaled(tok::space_sm) + btn * 4 + scaled(tok::space_xs) * 3 + scaled(tok::time_gap) + time_w +
                            scaled(tok::space_md) + right_w;
    const bool tight = wide_need > content_w;
    // Совсем узко (крупный масштаб в маленьком окне): сначала убираются ±10 с (остаются ← и →),
    // затем время, затем «Следующее» (остаётся клавиша N и меню очереди). Широкий режим, PiP и
    // полноэкранный режим остаются всегда.
    const float tight_need = row_h + scaled(tok::space_xs) * 2 + btn * 4 + time_w + scaled(tok::space_md) + right_w;
    const bool hide_seek = tight_need > content_w;
    const bool hide_time = hide_seek && tight_need - btn * 2 > content_w;
    const bool hide_next = hide_time && tight_need - btn * 2 - time_w > content_w;
    const float step = tight ? 0.0f : scaled(tok::space_xs);

    const auto opts = [&](const char* tip, bool disabled, const char* reason = nullptr) {
        icon_button_options_t o{.m_on_overlay = overlay};
        o.m_tooltip = tip;
        o.m_disabled = disabled;
        o.m_disabled_tooltip = reason;
        return o;
    };
    const bool playing = pb.room_playing();
    icon_button_options_t main_btn = opts(playing ? "Пауза (пробел)" : "Воспроизвести (пробел)", !control || !has_item,
                                          !control ? no_control : "Нет видео");
    main_btn.m_filled = true;
    main_btn.m_size = tok::control_primary;
    ImGui::SetCursorPosY(row_y);
    if (icon_button("##playpause", playing ? icon_t::pause : icon_t::play, main_btn)) {
        app.note_local_watch_action();
        pb.toggle_pause();
    }
    const auto next_button = [&](float spacing) {
        ImGui::SameLine(0, spacing);
        ImGui::SetCursorPosY(btn_y);
    };
    const char* seek_reason = !control ? no_control : !can_rewind ? "Этот эфир нельзя перематывать" : "Нет видео";
    next_button(tight ? scaled(tok::space_xs) : scaled(tok::space_sm));
    if (!hide_seek) {
        if (icon_button("##back10", icon_t::back10, opts("Назад на 10 с", !control || !can_rewind || !has_item, seek_reason))) {
            pb.seek_relative(-10);
        }
        next_button(step);
        if (icon_button("##fwd10", icon_t::forward10, opts("Вперёд на 10 с", !control || !can_rewind || !has_item, seek_reason))) {
            pb.seek_relative(10);
        }
        next_button(step);
    }
    if (!hide_next) {
        if (icon_button("##next", icon_t::next, opts("Следующее (N)", !control || !has_item, !control ? no_control : "Нет видео"))) {
            pb.next();
        }
        next_button(step);
    }
    // Громкость: ползунок выдвигается при наведении и сдвигает время вправо, не задевая правый блок.
    auto& settings = app.settings();
    const auto vol = volume_control("##volume", settings.m_volume,
                                    {.m_max = 130.0, .m_muted = app.room_muted(), .m_on_overlay = overlay,
                                     .m_tooltip = "Звук (M), колесо — громкость"});
    if (vol.m_toggle_mute) {
        app.toggle_mute();
    }
    if (vol.m_volume) {
        app.set_volume(*vol.m_volume);
    }
    ImGui::SameLine(0, tight ? scaled(tok::space_xs) : scaled(tok::time_gap));
    const ImVec4 text_col = overlay ? p.m_on_video : p.m_text;
    push_role(text_role_t::meta);
    if (live) {
        ImGui::SetCursorPosY(row_y);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        // Отмотанный эфир — отставание от живого края; точка эфира — только на краю.
        const std::string label =
            live_shifted && live_window ? "−" + str::format_duration(std::max(0.0, live_window->m_end - position)) : "В эфире";
        const float r = live_shifted ? 0.0f : scaled(tok::dot_r);
        const float dot_w = live_shifted ? 0.0f : r * 2 + scaled(tok::space_sm);
        ImGui::Dummy(ImVec2(dot_w + text_w(label), row_h));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (!live_shifted) {
            dl->AddCircleFilled(ImVec2(pos.x + r, pos.y + row_h * 0.5f), r, color(p.m_danger), 12);
        }
        dl->AddText(ImVec2(pos.x + dot_w, pos.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f), color(text_col),
                    label.c_str());
        ImGui::PopFont();
        ImGui::SameLine(0, scaled(tok::space_sm));
        ImGui::SetCursorPosY(btn_y);
        // Отмотанный эфир общий: вернуть к краю всех может тот, кто управляет; «в эфире» — догнать у себя.
        ImGui::BeginDisabled(live_shifted && !control);
        if (ImGui::Button("К эфиру")) {
            pb.return_to_live();
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", live_shifted ? (control ? "Вернуть всех к прямому эфиру" : no_control)
                                                 : "Догнать прямой эфир");
    } else if (!hide_time) {
        ImGui::SetCursorPosY(row_y);
        time_readout(position, duration, color(text_col), row_h);
        ImGui::PopFont();
    } else {
        ImGui::PopFont();
    }

    // Правый блок прижат к краю, но не наезжает на время при узком окне.
    const float after = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + scaled(tok::space_md);
    ImGui::SameLine(std::max(after, ImGui::GetCursorStartPos().x + content_w - right_w));
    ImGui::SetCursorPosY(btn_y);
    const bool stream_disabled = !has_item;
    if (icon_button("##stream_menu", icon_t::sliders,
                    opts("Параметры видео: качество, скорость, субтитры", stream_disabled, "Нет видео"))) {
        ImGui::OpenPopup("##stream_popup");
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetItemRectMax().x, ImGui::GetItemRectMin().y - scaled(tok::space_xs)),
                                ImGuiCond_Appearing, ImVec2(1.0f, 1.0f));
    }
    if (ImGui::BeginPopup("##stream_popup")) {
        draw_stream_popup(app);
        ImGui::EndPopup();
    }
    if (wide_toggle) {
        // Только раскладка этого окна: плеер, поток и воспроизведение комнаты не меняются.
        ImGui::SameLine(0, scaled(tok::space_xs));
        ImGui::SetCursorPosY(btn_y);
        icon_button_options_t wide = opts(state.m_watch.m_wide ? "Выйти из широкого режима (T)" : "Широкий режим (T)", false);
        wide.m_active = state.m_watch.m_wide;
        if (icon_button("##wide", icon_t::wide, wide)) {
            state.m_watch.m_wide = !state.m_watch.m_wide;
        }
    }
    ImGui::SameLine(0, scaled(tok::space_xs));
    ImGui::SetCursorPosY(btn_y);
    icon_button_options_t pip = opts("Картинка в картинке (P)", false);
    pip.m_active = state.m_in_pip;
    if (icon_button("##pip_ctrl", icon_t::pip, pip)) {
        requests.m_toggle_pip = true;
    }
    ImGui::SameLine(0, scaled(tok::space_xs));
    ImGui::SetCursorPosY(btn_y);
    if (icon_button("##fullscreen", state.m_fullscreen ? icon_t::exit_fullscreen : icon_t::fullscreen,
                    opts(state.m_fullscreen ? "Выйти из полноэкранного режима (F, Esc)" : "Во весь экран (F)", false))) {
        if (!state.m_fullscreen) {
            state.m_fullscreen_watch.reset();
        }
        requests.m_toggle_fullscreen = true;
    }
    ImGui::SetCursorPosY(row_y + row_h);
    ImGui::Dummy(ImVec2(0, 0));
}

// Высота ряда управления под видео: перемотка и кнопки.
float controls_height() {
    return scaled(tok::seek_h) + scaled(tok::space_xs) + scaled(tok::control_primary);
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
    push_role(text_role_t::meta);
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    const ImVec2 a(min.x + scaled(tok::space_md), min.y + scaled(tok::space_md));
    dl->AddRectFilled(a, ImVec2(a.x + ts.x + scaled(tok::space_lg), a.y + ts.y + scaled(tok::space_md)), color(palette().m_overlay),
                      scaled(tok::radius_md));
    dl->AddText(ImVec2(a.x + scaled(tok::space_sm), a.y + scaled(tok::space_sm) * 0.75f), color(palette().m_on_video, 0.9f), text.c_str());
    ImGui::PopFont();
}

void draw_video_area(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests,
                     ImVec2 size) {
    const palette_t& p = palette();
    const float rounding = state.m_fullscreen ? 0.0f : scaled(tok::radius_lg);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.m_video_bg);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##video", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    const ImVec2 min = ImGui::GetWindowPos();
    const ImVec2 max(min.x + size.x, min.y + size.y);
    const float fb_scale = ImGui::GetIO().DisplayFramebufferScale.x;
    requests.m_video_size_px = ImVec2(std::round(size.x * fb_scale), std::round(size.y * fb_scale));

    // В фоне видео комнаты не декодируется: последний кадр в текстуре был бы стоп-кадром.
    const bool showing_video = frame.m_valid && !state.m_in_pip && app.player().status().m_has_media &&
                               app.playback().phase() == client::local_phase_t::ready && !app.playback().away();
    if (showing_video) {
        // mpv рендерит в FBO с FLIP_Y=0, что уже совпадает с порядком строк ImGui.
        ImGui::GetWindowDrawList()->AddImageRounded(ImTextureRef(frame.m_texture), min, max, ImVec2(0, 0), ImVec2(1, 1),
                                                    color(palette().m_on_video), rounding);
    } else {
        draw_placeholder(app, state, min, max);
    }
    if (app.settings().m_show_diagnostics && app.room().current_item() && !app.playback().away()) {
        draw_diagnostics(app, min);
    }

    // Двойной щелчок — полноэкранный режим, одиночный — пауза. Пауза ждёт, не станет ли щелчок
    // двойным: иначе двойной щелчок дважды переключал бы паузу у всей комнаты.
    const float fs_controls = scaled(tok::fullscreen_controls_h);
    const int64_t now_ms = time::steady_ms();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    if (mouse.x != state.m_last_mouse.x || mouse.y != state.m_last_mouse.y) {
        state.m_last_mouse = mouse;
        state.m_controls_until_ms = now_ms + k_controls_hide_ms;
    }
    const bool fs_controls_shown = state.m_fullscreen && now_ms < state.m_controls_until_ms;

    ImGui::SetCursorScreenPos(min);
    ImGui::InvisibleButton("##video_click", ImVec2(size.x, std::max(1.0f, size.y - (state.m_fullscreen ? fs_controls : 0))),
                           ImGuiButtonFlags_AllowOverlap);
    const bool video_hovered = ImGui::IsItemHovered();
    const bool video_double_clicked = video_hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    const bool video_single_clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

    // В полноэкранном режиме панель управления поверх видео и скрывается сама.
    if (fs_controls_shown) {
        // Подложка поверх кадра: растушёвка и сплошная полоса под элементами — читается и на светлом кадре.
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 solid = color(p.m_overlay);
        const ImU32 clear = color(p.m_overlay, 0.0f);
        const float fade = fs_controls * (tok::overlay_fade - 1.0f);
        dl->AddRectFilledMultiColor(ImVec2(min.x, max.y - fs_controls - fade), ImVec2(max.x, max.y - fs_controls), clear, clear,
                                    solid, solid);
        dl->AddRectFilled(ImVec2(min.x, max.y - fs_controls), max, solid);
        const float pad = scaled(tok::space_xl);
        ImGui::SetCursorScreenPos(ImVec2(min.x + pad, max.y - fs_controls + scaled(tok::space_md)));
        ImGui::BeginChild("##overlay_controls", ImVec2(size.x - pad * 2, fs_controls - scaled(tok::space_md)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        if (const auto* item = app.room().current_item()) {
            push_role(text_role_t::section);
            ImGui::PushStyleColor(ImGuiCol_Text, palette().m_on_video);
            text_ellipsis(item->m_title, ImGui::GetContentRegionAvail().x);
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        draw_controls(app, state, requests, true);
        ImGui::EndChild();
    }

    // Всплывающая кнопка пропуска опенинга и эндинга поверх правого нижнего угла кадра:
    // остаётся доступной даже тогда, когда нижняя панель полного экрана скрылась.
    bool skip_hovered = false;
    bool skip_shown = false;
    if (showing_video && !app.playback().is_live()) {
        auto& pb = app.playback();
        const double pos_sec = pb.display_position(time::steady_us());
        if (const auto skip = active_skip_chapter(pb.chapters(), pos_sec)) {
            skip_shown = true;
            const bool can_skip = app.room().can_control() && pb.can_seek();
            const double dur = pb.duration();
            const double target_sec = (dur > 1.0 && skip->m_end >= dur - 0.5) ? std::max(pos_sec, dur - 0.5) : skip->m_end;
            const std::string tip = can_skip ? std::format("Перемотать к {}", str::format_duration(target_sec))
                                             : std::string("Управляет владелец комнаты");
            const float pad_x = scaled(state.m_fullscreen ? tok::space_xl : tok::space_lg);
            const float bottom_y = fs_controls_shown ? (max.y - fs_controls - scaled(tok::space_md))
                                                     : (max.y - scaled(state.m_fullscreen ? tok::space_xl : tok::space_lg));
            if (skip_chapter_overlay_button("##skip_chapter", skip->m_label, ImVec2(max.x - pad_x, bottom_y),
                                            std::max(1.0f, size.x - pad_x * 2), false, can_skip, tip.c_str(),
                                            &skip_hovered)) {
                state.m_click_pause_at_ms = 0;
                app.note_local_watch_action();
                pb.seek(target_sec);
            }
        }
    }

    if (!skip_hovered) {
        if (video_double_clicked) {
            if (!state.m_fullscreen) {
                state.m_fullscreen_watch.reset();
            }
            requests.m_toggle_fullscreen = true;
            state.m_click_pause_at_ms = 0;
        } else if (video_single_clicked) {
            state.m_click_pause_at_ms = now_ms + static_cast<int64_t>(ImGui::GetIO().MouseDoubleClickTime * 1000.0f);
        }
    } else {
        state.m_click_pause_at_ms = 0;
    }
    if (state.m_click_pause_at_ms != 0 && now_ms >= state.m_click_pause_at_ms) {
        state.m_click_pause_at_ms = 0;
        app.note_local_watch_action();
        app.playback().toggle_pause();
    }
    if (state.m_fullscreen && !fs_controls_shown && !skip_shown) {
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
    const auto url = source->item_url(item);
    if (!url.starts_with("https://") && !url.starts_with("http://")) {
        return std::nullopt;
    }
    return url;
}

void copy_item_link(app_t& app, const media_item_t& item) {
    if (const auto link = item_link(app, item)) {
        ImGui::SetClipboardText(link->c_str());
        app.notify("Ссылка скопирована", toast_level_t::success);
    }
}

std::string media_meta(app_t& app, const media_item_t& item, bool current) {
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
    if (current) {
        meta = (item.m_is_live ? "В эфире" : "Сейчас играет") + (meta.empty() ? "" : " · " + meta);
    }
    return meta;
}

void draw_thumb_progress(ImDrawList* dl, ImVec2 tpos, ImVec2 thumb, double pos, double duration) {
    if (pos <= 0.0 || duration <= 0.0) {
        return;
    }
    const palette_t& p = palette();
    const float ratio = std::clamp(static_cast<float>(pos / duration), 0.0f, 1.0f);
    const float ph = scaled(tok::thumb_progress_h);
    dl->AddRectFilled(ImVec2(tpos.x, tpos.y + thumb.y - ph), ImVec2(tpos.x + thumb.x, tpos.y + thumb.y),
                      color(p.m_overlay));
    dl->AddRectFilled(ImVec2(tpos.x, tpos.y + thumb.y - ph),
                      ImVec2(tpos.x + thumb.x * ratio, tpos.y + thumb.y), color(p.m_accent));
}

float draw_resume_badge(ImDrawList* dl, float x, float y, float max_x, float line_h, double pos) {
    if (pos <= 0.0) {
        return x;
    }
    const palette_t& p = palette();
    const std::string badge = "с " + str::format_duration(pos);
    push_role(text_role_t::tab_strong);
    const ImVec2 ps = ImGui::CalcTextSize(badge.c_str());
    const float px_pad = scaled(tok::space_xs);
    const ImVec2 bmin(x, y);
    const ImVec2 bmax(x + ps.x + px_pad * 2, y + line_h);
    float next_x = x;
    if (bmax.x <= max_x) {
        dl->AddRectFilled(bmin, bmax, color(p.m_accent, 0.22f), scaled(tok::radius_sm));
        dl->AddText(ImVec2(bmin.x + px_pad, std::floor(bmin.y + (line_h - ps.y) * 0.5f)), color(p.m_text),
                    badge.c_str());
        next_x = bmax.x + scaled(tok::space_xs);
    }
    ImGui::PopFont();
    return next_x;
}

// Строка медиа: миниатюра, название и метаданные. Справа остаётся actions_w под кнопки строки.
// Текущая строка — нейтральная подложка и тонкий оранжевый край.
void draw_media_row(app_t& app, const media_item_t& item, ImVec2 pos, float width, float actions_w, bool current, bool hovered) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float row_h = scaled(tok::media_row_h);
    const ImVec2 max(pos.x + width, pos.y + row_h);
    if (current || hovered) {
        dl->AddRectFilled(pos, max, color(p.m_elevated), scaled(tok::radius_sm));
    }
    if (current) {
        dl->AddRectFilled(pos, ImVec2(pos.x + scaled(tok::marker), max.y), color(p.m_accent));
    }
    const auto prog = (!current && !item.m_is_live) ? app.watch_progress(item) : std::nullopt;
    const float pad = scaled(tok::space_sm);
    const ImVec2 thumb(scaled(tok::thumb_w), scaled(tok::thumb_h));
    // В узкой панели название важнее миниатюры: без неё строка остаётся читаемой.
    const bool show_thumb = width - actions_w - pad * 2 - thumb.x >= scaled(tok::row_text_min_w);
    if (show_thumb) {
        const ImVec2 tpos(pos.x + pad, std::floor(pos.y + (row_h - thumb.y) * 0.5f));
        thumbnail_image(app, app.effective_thumbnail(item), tpos, thumb, item.m_is_live);
        if (prog) {
            const double dur = item.m_duration > 0.0 ? item.m_duration : prog->m_duration;
            draw_thumb_progress(dl, tpos, thumb, prog->m_position, dur);
        }
    }
    const float text_x = pos.x + pad + (show_thumb ? thumb.x + scaled(tok::space_sm) : 0.0f);
    const float text_max = std::max(1.0f, max.x - actions_w - scaled(tok::space_xs) - text_x);
    push_role(text_role_t::body_strong);
    const float title_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    push_role(text_role_t::meta);
    const float meta_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    const float gap = scaled(tok::space_xs);
    const float y = std::floor(pos.y + (row_h - title_h - gap - meta_h) * 0.5f);
    const std::string& title = item.m_title.empty() ? item.m_locator : item.m_title;
    push_role(text_role_t::body_strong);
    ImGui::RenderTextEllipsis(dl, ImVec2(text_x, y), ImVec2(text_x + text_max, y + title_h), text_x + text_max, title.c_str(),
                              nullptr, nullptr);
    const bool title_cut = text_w(title) > text_max;
    ImGui::PopFont();
    float meta_x = text_x;
    if (prog) {
        meta_x = draw_resume_badge(dl, meta_x, y + title_h + gap, text_x + text_max, meta_h, prog->m_position);
    }
    const std::string meta = media_meta(app, item, current);
    if (!meta.empty() && meta_x < text_x + text_max) {
        push_role(text_role_t::meta);
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        ImGui::RenderTextEllipsis(dl, ImVec2(meta_x, y + title_h + gap),
                                  ImVec2(text_x + text_max, y + title_h + gap + meta_h), text_x + text_max,
                                  meta.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    if (hovered && title_cut && ImGui::IsMouseHoveringRect(ImVec2(text_x, y), ImVec2(text_x + text_max, y + title_h))) {
        ImGui::SetTooltip("%s", title.c_str());
    }
}

std::string effective_group_id(app_t& app, const media_item_t& item) {
    if (!item.m_group_id.empty() || app.room().server_supports("queue_groups")) {
        return item.m_group_id;
    }
    return sources::legacy_group_id(item);
}

std::string effective_group_title(std::span<const media_item_t> group_items) {
    for (const auto& item : group_items) {
        if (!item.m_group_title.empty()) {
            return item.m_group_title;
        }
    }
    return sources::fallback_group_title(group_items);
}

// Короткая подпись элемента внутри раскрытого блока: убираем повторяющееся название сериала,
// а для видео из плейлиста добавляем порядковый номер в группе.
std::string group_child_title(const media_item_t& item, const std::string& group_title, size_t offset) {
    const std::string& raw = item.m_title.empty() ? item.m_locator : item.m_title;
    if (!group_title.empty()) {
        const std::string suffix = " — " + group_title;
        if (raw.size() > suffix.size() && raw.ends_with(suffix)) {
            return raw.substr(0, raw.size() - suffix.size());
        }
        const std::string prefix = group_title + " — ";
        if (raw.size() > prefix.size() && raw.starts_with(prefix)) {
            return raw.substr(prefix.size());
        }
    }
    return std::format("{}. {}", offset + 1, raw);
}

// Заголовок сворачиваемого блока плейлиста или сериала в очереди.
void draw_queue_group_header(app_t& app, const media_item_t& first, const std::string& group_title, size_t count,
                             std::optional<size_t> active_offset, std::optional<std::pair<size_t, double>> resumed_ep,
                             bool expanded, ImVec2 pos, float width, float actions_w, bool hovered) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float row_h = scaled(tok::media_row_h);
    const ImVec2 max(pos.x + width, pos.y + row_h);
    if (hovered || active_offset.has_value()) {
        dl->AddRectFilled(pos, max, color(p.m_elevated), scaled(tok::radius_sm));
    }
    if (active_offset.has_value() && !expanded) {
        dl->AddRectFilled(pos, ImVec2(pos.x + scaled(tok::marker), max.y), color(p.m_accent));
    }
    const float pad = scaled(tok::space_sm);
    const float chev = scaled(tok::icon_sm);
    const ImVec2 chev_pos(pos.x + pad, std::floor(pos.y + (row_h - chev) * 0.5f));
    draw_icon(dl, expanded ? icon_t::chevron_down : icon_t::chevron_right, chev_pos, chev,
              color(active_offset.has_value() ? p.m_accent : p.m_text_dim));

    float cursor_x = chev_pos.x + chev + scaled(tok::space_xs);
    const ImVec2 thumb(scaled(tok::thumb_w), scaled(tok::thumb_h));
    const bool show_thumb = max.x - actions_w - scaled(tok::space_xs) - (cursor_x + thumb.x + scaled(tok::space_sm)) >=
                            scaled(tok::row_text_min_w);
    if (show_thumb) {
        const std::string& hdr_thumb = first.m_thumbnail.empty() ? app.effective_thumbnail(first) : first.m_thumbnail;
        thumbnail_image(app, hdr_thumb, ImVec2(cursor_x, std::floor(pos.y + (row_h - thumb.y) * 0.5f)), thumb,
                        false);
        cursor_x += thumb.x + scaled(tok::space_sm);
    }
    const float text_max = std::max(1.0f, max.x - actions_w - scaled(tok::space_xs) - cursor_x);
    push_role(text_role_t::body_strong);
    const float title_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    push_role(text_role_t::meta);
    const float meta_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    const float gap = scaled(tok::space_xs);
    const float y = std::floor(pos.y + (row_h - title_h - gap - meta_h) * 0.5f);
    const std::string& title = group_title.empty() ? first.m_title : group_title;
    push_role(text_role_t::body_strong);
    ImGui::RenderTextEllipsis(dl, ImVec2(cursor_x, y), ImVec2(cursor_x + text_max, y + title_h), cursor_x + text_max,
                              title.c_str(), nullptr, nullptr);
    const bool title_cut = text_w(title) > text_max;
    ImGui::PopFont();

    std::string meta = active_offset.has_value()
                           ? std::format("Сейчас играет ({}/{})", *active_offset + 1, count)
                           : std::format("{} видео", count);
    if (!active_offset.has_value() && resumed_ep.has_value()) {
        meta += std::format(" · серия {} с {}", resumed_ep->first + 1, str::format_duration(resumed_ep->second));
    }
    if (const auto* m = app.room().member(first.m_added_by)) {
        meta += " · " + m->m_name;
    }
    push_role(text_role_t::meta);
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
    ImGui::RenderTextEllipsis(dl, ImVec2(cursor_x, y + title_h + gap),
                              ImVec2(cursor_x + text_max, y + title_h + gap + meta_h), cursor_x + text_max, meta.c_str(),
                              nullptr, nullptr);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (hovered && title_cut && ImGui::IsMouseHoveringRect(ImVec2(cursor_x, y), ImVec2(cursor_x + text_max, y + title_h))) {
        ImGui::SetTooltip("%s", title.c_str());
    }
}

// Вложенная строка элемента внутри раскрытого блока очереди.
void draw_queue_subrow(app_t& app, const media_item_t& item, const std::string& label, bool distinct_thumbs, ImVec2 pos,
                       float width, float actions_w, bool current, bool hovered) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float row_h = scaled(tok::media_subrow_h);
    const float indent = scaled(tok::group_indent);
    // Вертикальная направляющая слева связывает подэлементы с заголовком блока.
    const float guide_x = std::floor(pos.x + indent * 0.5f);
    dl->AddRectFilled(ImVec2(guide_x, pos.y), ImVec2(guide_x + scaled(tok::line), pos.y + row_h), color(p.m_border));

    const ImVec2 box_min(pos.x + indent, pos.y);
    const ImVec2 box_max(pos.x + width, pos.y + row_h);
    if (current || hovered) {
        dl->AddRectFilled(box_min, box_max, color(p.m_elevated), scaled(tok::radius_sm));
    }
    if (current) {
        dl->AddRectFilled(box_min, ImVec2(box_min.x + scaled(tok::marker), box_max.y), color(p.m_accent));
    }
    const auto prog = (!current && !item.m_is_live) ? app.watch_progress(item) : std::nullopt;
    const float pad = scaled(tok::space_sm);
    float text_x = box_min.x + pad;
    const ImVec2 thumb(scaled(tok::subthumb_w), scaled(tok::subthumb_h));
    const bool show_thumb =
        distinct_thumbs && (box_max.x - actions_w - scaled(tok::space_xs) - (text_x + thumb.x + scaled(tok::space_sm)) >=
                            scaled(tok::row_text_min_w));
    if (show_thumb) {
        const ImVec2 tpos(text_x, std::floor(pos.y + (row_h - thumb.y) * 0.5f));
        thumbnail_image(app, app.effective_thumbnail(item), tpos, thumb, item.m_is_live);
        if (prog) {
            const double dur = item.m_duration > 0.0 ? item.m_duration : prog->m_duration;
            draw_thumb_progress(dl, tpos, thumb, prog->m_position, dur);
        }
        text_x += thumb.x + scaled(tok::space_sm);
    }
    const float text_max = std::max(1.0f, box_max.x - actions_w - scaled(tok::space_xs) - text_x);
    push_role(text_role_t::body_strong);
    const float title_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    push_role(text_role_t::meta);
    const float meta_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    const float gap = scaled(tok::space_xs) * 0.5f;
    const float y = std::floor(pos.y + (row_h - title_h - gap - meta_h) * 0.5f);
    push_role(text_role_t::body_strong);
    ImGui::RenderTextEllipsis(dl, ImVec2(text_x, y), ImVec2(text_x + text_max, y + title_h), text_x + text_max,
                              label.c_str(), nullptr, nullptr);
    const bool title_cut = text_w(label) > text_max;
    ImGui::PopFont();
    float meta_x = text_x;
    if (prog) {
        meta_x = draw_resume_badge(dl, meta_x, y + title_h + gap, text_x + text_max, meta_h, prog->m_position);
    }
    const std::string meta = media_meta(app, item, current);
    if (!meta.empty() && meta_x < text_x + text_max) {
        push_role(text_role_t::meta);
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        ImGui::RenderTextEllipsis(dl, ImVec2(meta_x, y + title_h + gap),
                                  ImVec2(text_x + text_max, y + title_h + gap + meta_h), text_x + text_max,
                                  meta.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    if (hovered && title_cut && ImGui::IsMouseHoveringRect(ImVec2(text_x, y), ImVec2(text_x + text_max, y + title_h))) {
        ImGui::SetTooltip("%s", item.m_title.empty() ? label.c_str() : item.m_title.c_str());
    }
}

// Граница между строками списка.
void row_divider(ImVec2 pos, float width) {
    ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + scaled(tok::line)), color(palette().m_border));
}

// Пунктирная рамка зоны переноса: нейтральный контур показывает будущее место карточки без кричащей заливки.
void draw_dashed_rect(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float thickness, float dash, float gap) {
    const float step = std::max(2.0f, dash + gap);
    for (float x = min.x; x < max.x; x += step) {
        const float x2 = std::min(x + dash, max.x);
        dl->AddRectFilled(ImVec2(x, min.y), ImVec2(x2, min.y + thickness), col);
        dl->AddRectFilled(ImVec2(x, max.y - thickness), ImVec2(x2, max.y), col);
    }
    for (float y = min.y; y < max.y; y += step) {
        const float y2 = std::min(y + dash, max.y);
        dl->AddRectFilled(ImVec2(min.x, y), ImVec2(min.x + thickness, y2), col);
        dl->AddRectFilled(ImVec2(max.x - thickness, y), ImVec2(max.x, y2), col);
    }
}

// Строка «счётчик слева — действия справа» (36 px).
float header_row_start(std::string_view label) {
    const float y = ImGui::GetCursorPosY();
    push_role(text_role_t::meta);
    ImGui::SetCursorPosY(y + (scaled(tok::control_h) - ImGui::GetTextLineHeight()) * 0.5f);
    text_dim(label);
    ImGui::PopFont();
    return y;
}

struct group_drag_payload_t {
    size_t m_begin = 0;
    size_t m_end = 0;
};

struct deferred_drag_payload_t {
    char m_entry[65]{};
    char m_item[65]{};
};

std::string plural_record(size_t n) {
    const size_t m = n % 10;
    const size_t h = n % 100;
    const char* word = (m == 1 && h != 11) ? "запись"
                     : (m >= 2 && m <= 4 && (h < 10 || h >= 20)) ? "записи"
                                                                  : "записей";
    return std::format("{} {}", n, word);
}

std::string format_long_duration(double total_seconds) {
    if (total_seconds <= 0.0) {
        return {};
    }
    const int64_t mins = std::max<int64_t>(1, static_cast<int64_t>(std::llround(total_seconds / 60.0)));
    const int64_t hours = mins / 60;
    const int64_t rem = mins % 60;
    if (hours > 0) {
        return rem > 0 ? std::format("{} ч {} мин", hours, rem) : std::format("{} ч", hours);
    }
    return std::format("{} мин", mins);
}

std::string format_relative_ago(int64_t added_at_sec) {
    if (added_at_sec <= 0) {
        return {};
    }
    const int64_t now_sec = time::system_ms() / 1000;
    const int64_t diff = std::max<int64_t>(0, now_sec - added_at_sec);
    if (diff < 60) {
        return "только что";
    }
    if (diff < 3600) {
        return std::format("{} мин назад", diff / 60);
    }
    if (diff < 86400) {
        return std::format("{} ч назад", diff / 3600);
    }
    return std::format("{} дн. назад", diff / 86400);
}

double deferred_entry_duration(const protocol::deferred_entry_t& entry) {
    double sum = 0.0;
    for (const auto& item : entry.m_items) {
        sum += std::max(0.0, item.m_duration);
    }
    return sum;
}

void draw_queue_segment_bar(app_t& app, main_ui_state_t& state, float width, bool can_edit) {
    const palette_t& p = palette();
    const float h = scaled(tok::segment_h);
    const float inset = scaled(tok::segment_inset);
    const float gap = inset;
    const float cell_w = std::max(1.0f, std::floor((width - inset * 2 - gap) * 0.5f));
    const float cell_h = std::max(1.0f, h - inset * 2);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 bar_max(pos.x + width, pos.y + h);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, bar_max, color(p.m_elevated), scaled(tok::radius_lg));

    const ImGuiPayload* payload = can_edit ? ImGui::GetDragDropPayload() : nullptr;
    const bool dragging_queue =
        payload && (payload->IsDataType("PH_QUEUE_ITEM") || payload->IsDataType("PH_QUEUE_GROUP"));
    const bool dragging_deferred =
        payload && (payload->IsDataType("PH_DEFERRED_ENTRY") || payload->IsDataType("PH_DEFERRED_SUBITEM"));

    const auto draw_seg = [&](int idx, const char* id, bool active, std::optional<icon_t> icon, const char* label,
                              size_t count, bool drop_hint) {
        const ImVec2 smin(pos.x + inset + static_cast<float>(idx) * (cell_w + gap), pos.y + inset);
        const ImVec2 smax(smin.x + cell_w, smin.y + cell_h);
        ImGui::SetCursorScreenPos(smin);
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(cell_w, cell_h));
        const bool hovered = ImGui::IsItemHovered();
        bool drop_hovered = false;
        if (can_edit && ((idx == 0 && dragging_deferred) || (idx == 1 && dragging_queue))) {
            if (ImGui::BeginDragDropTarget()) {
                drop_hovered = true;
                constexpr ImGuiDragDropFlags k_flags = ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
                if (idx == 1) {
                    if (const ImGuiPayload* dp = ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_flags);
                        dp && dp->Data) {
                        app.defer_queue_item(std::string(static_cast<const char*>(dp->Data)));
                    } else if (const ImGuiPayload* gp = ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_flags);
                               gp && gp->Data && gp->DataSize == static_cast<int>(sizeof(group_drag_payload_t))) {
                        const auto* g = static_cast<const group_drag_payload_t*>(gp->Data);
                        app.defer_queue_group(g->m_begin, g->m_end, false);
                    }
                } else {
                    if (const ImGuiPayload* dp = ImGui::AcceptDragDropPayload("PH_DEFERRED_ENTRY", k_flags);
                        dp && dp->Data && dp->DataSize == static_cast<int>(sizeof(deferred_drag_payload_t))) {
                        const auto* d = static_cast<const deferred_drag_payload_t*>(dp->Data);
                        app.take_deferred(d->m_entry, {}, "end");
                    } else if (const ImGuiPayload* sp = ImGui::AcceptDragDropPayload("PH_DEFERRED_SUBITEM", k_flags);
                               sp && sp->Data && sp->DataSize == static_cast<int>(sizeof(deferred_drag_payload_t))) {
                        const auto* d = static_cast<const deferred_drag_payload_t*>(sp->Data);
                        app.take_deferred(d->m_entry, d->m_item, "end");
                    }
                }
                ImGui::EndDragDropTarget();
            }
        }
        if (drop_hovered) {
            dl->AddRectFilled(smin, smax, color(p.m_accent, 0.22f), scaled(tok::radius_md));
        } else if (active) {
            dl->AddRectFilled(smin, smax, color(p.m_panel), scaled(tok::radius_md));
            dl->AddRect(smin, smax, color(p.m_border), scaled(tok::radius_md), scaled(tok::line));
        } else if (hovered) {
            dl->AddRectFilled(smin, smax, color(p.m_border, 0.45f), scaled(tok::radius_md));
        }
        if (drop_hint) {
            draw_dashed_rect(dl, smin, smax, color(p.m_accent, drop_hovered ? 1.0f : 0.75f), scaled(tok::line),
                             scaled(tok::drop_dash), scaled(tok::drop_gap));
        }
        focus_ring(smin, smax, scaled(tok::radius_md));

        const std::string count_str = std::to_string(count);
        const float ic_sz = icon ? scaled(tok::icon_sm) : 0.0f;
        const float ic_gap = icon ? scaled(tok::space_xs) : 0.0f;
        const float cnt_gap = scaled(tok::space_xs) + scaled(tok::space_hair);
        push_role(active ? text_role_t::body_strong : text_role_t::meta);
        const float lbl_w = text_w(label);
        const float lbl_h = ImGui::GetTextLineHeight();
        ImGui::PopFont();
        push_role(text_role_t::tab);
        const float cnt_w = text_w(count_str);
        const float cnt_h = ImGui::GetTextLineHeight();
        ImGui::PopFont();

        const float total_w = ic_sz + ic_gap + lbl_w + cnt_gap + cnt_w;
        float cx = std::max(smin.x + scaled(tok::space_xs), std::floor(smin.x + (cell_w - total_w) * 0.5f));
        const ImU32 fg = color(active || hovered || drop_hovered ? p.m_text : p.m_text_dim);
        if (icon) {
            draw_icon(dl, *icon, ImVec2(cx, std::floor(smin.y + (cell_h - ic_sz) * 0.5f)), ic_sz, fg);
            cx += ic_sz + ic_gap;
        }
        push_role(active ? text_role_t::body_strong : text_role_t::meta);
        dl->AddText(ImVec2(cx, std::floor(smin.y + (cell_h - lbl_h) * 0.5f)), fg, label);
        ImGui::PopFont();
        cx += lbl_w + cnt_gap;
        push_role(text_role_t::tab);
        dl->AddText(ImVec2(cx, std::floor(smin.y + (cell_h - cnt_h) * 0.5f)), color(p.m_text_dim), count_str.c_str());
        ImGui::PopFont();
        return clicked;
    };

    const size_t q_count = app.room().room().m_queue.m_items.size();
    const size_t d_count = app.room().deferred().m_entries.size();
    if (draw_seg(0, "##seg_queue", state.m_queue_view == queue_view_t::queue, std::nullopt, "Очередь", q_count,
                 dragging_deferred)) {
        state.m_queue_view = queue_view_t::queue;
    }
    if (draw_seg(1, "##seg_deferred", state.m_queue_view == queue_view_t::deferred, icon_t::bookmark, "На потом",
                 d_count, dragging_queue)) {
        state.m_queue_view = queue_view_t::deferred;
    }
    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + h));
    ImGui::Dummy(ImVec2(0, 0));
}

void draw_add_link_row(app_t& app, main_ui_state_t& state, bool is_deferred_view, float width, bool can_edit,
                       bool can_control) {
    const palette_t& p = palette();
    const float btn = scaled(tok::control_h);
    const bool has_deferred = app.room().server_supports("deferred");
    const float split_w = has_deferred ? scaled(tok::split_chevron_w) + scaled(tok::space_hair) : 0.0f;
    const float field_w = std::max(1.0f, width - btn - split_w - scaled(tok::space_sm));

    ImGui::SetNextItemWidth(field_w);
    const char* hint = is_deferred_view ? "Ссылка — отложить на потом" : "Вставьте ссылку на видео";
    const bool enter = ImGui::InputTextWithHint("##add_link", hint, state.m_add_link.data(),
                                                state.m_add_link.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SetItemTooltip(
        "YouTube (видео и плейлисты), Twitch, Kodik/AnimeGO, X, VK, прямые ссылки .mp4 и .m3u8. Enter — добавить");
    ImGui::SameLine(0, scaled(tok::space_sm));
    const char* edit_reason = "Владелец комнаты не разрешил вам менять очередь";
    if (app.adding()) {
        if (icon_button("##cancel_add", icon_t::close, {.m_tooltip = "Отменить добавление"})) {
            app.cancel_adding();
        }
    } else {
        const bool primary_clicked = icon_button(
            "##add", is_deferred_view ? icon_t::bookmark_plus : icon_t::plus,
            {.m_tooltip = is_deferred_view ? "Отложить на потом (Enter)" : "Добавить в очередь (Enter)",
             .m_disabled_tooltip = edit_reason,
             .m_disabled = !can_edit});
        if (primary_clicked || (enter && can_edit)) {
            if (is_deferred_view) {
                app.add_input_deferred(state.m_add_link.data());
            } else {
                app.add_input(state.m_add_link.data(), "end");
            }
            state.m_add_link[0] = '\0';
        }
        if (has_deferred) {
            ImGui::SameLine(0, scaled(tok::space_hair));
            const float chevw = scaled(tok::split_chevron_w);
            const ImVec2 cpos = ImGui::GetCursorScreenPos();
            ImGui::BeginDisabled(!can_edit);
            const bool open_menu = ImGui::Button("##add_mode_btn", ImVec2(chevw, btn));
            ImGui::EndDisabled();
            const float ic = scaled(tok::icon_sm);
            draw_icon(ImGui::GetWindowDrawList(), icon_t::chevron_down,
                      ImVec2(std::floor(cpos.x + (chevw - ic) * 0.5f), std::floor(cpos.y + (btn - ic) * 0.5f)), ic,
                      color(can_edit ? p.m_text : p.m_text_dim));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s", can_edit ? "Куда добавить" : edit_reason);
            }
            if (open_menu) {
                ImGui::OpenPopup("##add_mode_menu");
            }
            if (ImGui::BeginPopup("##add_mode_menu")) {
                const auto submit = [&](std::string_view mode) {
                    if (mode == "defer") {
                        app.add_input_deferred(state.m_add_link.data());
                    } else {
                        app.add_input(state.m_add_link.data(), mode);
                    }
                    state.m_add_link[0] = '\0';
                };
                if (ImGui::MenuItem("В конец очереди", nullptr, false, can_edit)) {
                    submit("end");
                }
                if (ImGui::MenuItem("Следующим", nullptr, false, can_edit)) {
                    submit("next");
                }
                if (ImGui::MenuItem("Включить сейчас", nullptr, false, can_edit && can_control)) {
                    submit("play");
                }
                ImGui::Separator();
                if (ImGui::MenuItem("На потом", nullptr, false, can_edit)) {
                    submit("defer");
                }
                ImGui::EndPopup();
            }
        }
    }
    if (app.adding()) {
        spinner("##adding", tok::spinner, color(p.m_accent));
        ImGui::SameLine();
        text_meta(std::format("Получение сведений о видео… {} с", app.adding_elapsed_ms() / 1000));
    } else if (!can_edit && !is_deferred_view) {
        ImGui::PushTextWrapPos(0);
        text_meta(edit_reason);
        ImGui::PopTextWrapPos();
    }
}

void draw_deferred_view(app_t& app, main_ui_state_t& state) {
    const palette_t& p = palette();
    auto& room = app.room();
    const bool can_edit = room.can_edit_queue();
    const bool can_control = room.can_control();
    const char* edit_reason = "Владелец комнаты не разрешил вам менять очередь";
    const float width = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);
    const auto& entries = room.deferred().m_entries;

    size_t total_videos = 0;
    double total_dur = 0.0;
    for (const auto& entry : entries) {
        total_videos += entry.m_items.size();
        total_dur += deferred_entry_duration(entry);
    }
    const std::string dur_label = format_long_duration(total_dur);
    const std::string hdr_label =
        entries.empty() ? std::string("Пусто")
                        : (dur_label.empty() ? std::format("{} видео", total_videos)
                                             : std::format("{} видео · {}", total_videos, dur_label));
    const float row_y = header_row_start(hdr_label);
    ImGui::SameLine(ImGui::GetCursorStartPos().x + width - btn);
    ImGui::SetCursorPosY(row_y);
    if (menu_button("##deferred_list_menu", "Действия со списком")) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
        if (ImGui::MenuItem("Очистить «На потом»", nullptr, false, can_edit && !entries.empty())) {
            app.clear_deferred();
        }
        ImGui::PopStyleColor();
        ImGui::EndPopup();
    }

    if (!can_edit) {
        notice_block("Только просмотр: менять список могут участники с правом «Очередь».", p.m_border);
    }

    if (entries.size() > 4 || state.m_deferred_filter[0] != '\0') {
        const bool has_query = state.m_deferred_filter[0] != '\0';
        ImGui::SetNextItemWidth(has_query ? std::max(1.0f, width - btn - scaled(tok::space_sm)) : width);
        ImGui::InputTextWithHint("##deferred_filter", "Найти в «На потом»", state.m_deferred_filter.data(),
                                 state.m_deferred_filter.size(), ImGuiInputTextFlags_EscapeClearsAll);
        if (has_query) {
            ImGui::SameLine(0, scaled(tok::space_sm));
            if (icon_button("##deferred_filter_clear", icon_t::close, {.m_tooltip = "Очистить поиск"})) {
                state.m_deferred_filter[0] = '\0';
            }
        }
    }

    if (entries.empty()) {
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float pad = scaled(tok::empty_card_pad);
        ImGui::BeginGroup();
        ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, pos.y + pad));
        push_role(text_role_t::body_strong);
        ImGui::TextUnformatted("Здесь пока пусто");
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, ImGui::GetCursorScreenPos().y));
        ImGui::PushTextWrapPos(pos.x + width - pad);
        text_meta("Отложите видео или плейлист из очереди, поиска или истории — оно не будет мешать в очереди и дождётся своего вечера.");
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const ImVec2 end_pos(pos.x + width, ImGui::GetItemRectMax().y + pad);
        draw_dashed_rect(ImGui::GetWindowDrawList(), pos, end_pos, color(p.m_border), scaled(tok::line),
                         scaled(tok::drop_dash), scaled(tok::drop_gap));
        return;
    }

    const std::string needle = str::to_lower_utf8(str::trim(state.m_deferred_filter.data()));
    std::vector<const protocol::deferred_entry_t*> shown;
    shown.reserve(entries.size());
    for (const auto& entry : entries) {
        if (needle.empty()) {
            shown.push_back(&entry);
            continue;
        }
        const std::string hay = str::to_lower_utf8(std::format("{} {} {}", entry.m_title, entry.m_author, entry.m_added_by));
        bool match = hay.find(needle) != std::string::npos;
        if (!match) {
            for (const auto& sub : entry.m_items) {
                if (str::to_lower_utf8(sub.m_title).find(needle) != std::string::npos) {
                    match = true;
                    break;
                }
            }
        }
        if (match) {
            shown.push_back(&entry);
        }
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##deferred_list", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    const float list_w = ImGui::GetContentRegionAvail().x;
    if (shown.empty()) {
        ImGui::PushTextWrapPos(0);
        text_dim("Ничего не найдено");
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        return;
    }

    const float row_h = scaled(tok::deferred_row_h);
    const float subrow_h = scaled(tok::media_subrow_h);
    const float gap = scaled(tok::space_xs);
    const bool show_quick = list_w >= scaled(tok::sidebar_min) - scaled(tok::space_md) * 2;
    const std::string my_name = room.me() ? room.me()->m_name : std::string();

    for (size_t idx = 0; idx < shown.size(); ++idx) {
        const protocol::deferred_entry_t entry = *shown[idx];
        const bool is_pl = entry.m_kind == protocol::deferred_kind_t::playlist;
        const bool expanded = is_pl && (state.m_expanded_deferred.contains(entry.m_id) || !needle.empty());
        const bool is_first = !entries.empty() && entries.front().m_id == entry.m_id;

        const int right_btns = 1 + (show_quick ? 1 : 0) + (is_pl ? 1 : 0);
        const float actions_w = btn * static_cast<float>(right_btns) + gap * static_cast<float>(right_btns - 1);

        ImGui::PushID(entry.m_id.c_str());
        const ImVec2 row = ImGui::GetCursorScreenPos();
        if (idx > 0) {
            row_divider(row, list_w);
        }
        const ImVec2 row_max(row.x + list_w, row.y + row_h);
        const bool released = ImGui::InvisibleButton("##def_hit", ImVec2(std::max(1.0f, list_w - actions_w), row_h));
        const bool hovered = ImGui::IsItemHovered();
        const float drag_threshold = ImGui::GetIO().MouseDragThreshold;
        const bool dragged =
            ImGui::GetIO().MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= drag_threshold * drag_threshold;
        if (released && !dragged && is_pl && needle.empty()) {
            if (expanded) {
                state.m_expanded_deferred.erase(entry.m_id);
            } else {
                state.m_expanded_deferred.insert(entry.m_id);
            }
        }
        if (hovered && is_pl && needle.empty()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        focus_ring(row, ImVec2(row.x + list_w - actions_w, row_max.y), scaled(tok::radius_sm));
        ImGui::OpenPopupOnItemClick("##def_menu", ImGuiPopupFlags_MouseButtonRight);

        if (can_edit && ImGui::BeginDragDropSource()) {
            deferred_drag_payload_t payload{};
            std::snprintf(payload.m_entry, sizeof(payload.m_entry), "%s", entry.m_id.c_str());
            ImGui::SetDragDropPayload("PH_DEFERRED_ENTRY", &payload, sizeof(payload));
            push_role(text_role_t::body_strong);
            ImGui::TextUnformatted(entry.m_title.c_str());
            ImGui::PopFont();
            text_meta("Перетащите на «Очередь», чтобы добавить в конец");
            ImGui::EndDragDropSource();
        }

        const auto vid_prog = (!is_pl && !entry.m_items.empty()) ? app.watch_progress(entry.m_items.front()) : std::nullopt;
        const double eff_pos = !is_pl ? (vid_prog ? vid_prog->m_position : entry.m_position) : 0.0;
        const double eff_dur = (!is_pl && !entry.m_items.empty())
                                   ? (entry.m_items.front().m_duration > 0.0
                                          ? entry.m_items.front().m_duration
                                          : (vid_prog ? vid_prog->m_duration : 0.0))
                                   : 0.0;

        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (hovered) {
            dl->AddRectFilled(row, row_max, color(p.m_elevated), scaled(tok::radius_sm));
        }
        const float pad = scaled(tok::space_sm);
        const ImVec2 thumb(scaled(tok::thumb_w), scaled(tok::thumb_h));
        const bool show_thumb = list_w - actions_w - pad * 2 - thumb.x >= scaled(tok::row_text_min_w);
        if (show_thumb) {
            const ImVec2 tpos(row.x + pad, std::floor(row.y + (row_h - thumb.y) * 0.5f));
            if (is_pl) {
                const float stack_h = scaled(tok::thumb_stack_h);
                const float inset1 = scaled(tok::space_xs);
                const float inset2 = scaled(tok::space_sm);
                dl->AddRectFilled(ImVec2(tpos.x + inset2, tpos.y - stack_h * 2),
                                  ImVec2(tpos.x + thumb.x - inset2, tpos.y - stack_h), color(p.m_border, 0.7f),
                                  scaled(tok::radius_sm), ImDrawFlags_RoundTop);
                dl->AddRectFilled(ImVec2(tpos.x + inset1, tpos.y - stack_h),
                                  ImVec2(tpos.x + thumb.x - inset1, tpos.y), color(p.m_border),
                                  scaled(tok::radius_sm), ImDrawFlags_RoundTop);
            }
            const std::string& thumb_url =
                !entry.m_thumbnail.empty() ? entry.m_thumbnail
                                           : (entry.m_items.empty() ? std::string() : app.effective_thumbnail(entry.m_items.front()));
            thumbnail_image(app, thumb_url, tpos, thumb, false);
            if (is_pl) {
                const std::string cnt = std::to_string(entry.m_items.size());
                push_role(text_role_t::tab_strong);
                const ImVec2 cs = ImGui::CalcTextSize(cnt.c_str());
                const float bpad = scaled(tok::space_xs);
                const ImVec2 bmax(tpos.x + thumb.x - scaled(tok::space_hair), tpos.y + thumb.y - scaled(tok::space_hair));
                const ImVec2 bmin(bmax.x - cs.x - bpad * 2, bmax.y - cs.y - scaled(tok::space_hair));
                dl->AddRectFilled(bmin, bmax, color(p.m_overlay), scaled(tok::radius_sm));
                dl->AddText(ImVec2(bmin.x + bpad, bmin.y + scaled(tok::space_hair) * 0.5f), color(p.m_on_video),
                            cnt.c_str());
                ImGui::PopFont();
            } else {
                draw_thumb_progress(dl, tpos, thumb, eff_pos, eff_dur);
            }
        }

        const float text_x = row.x + pad + (show_thumb ? thumb.x + scaled(tok::space_sm) : 0.0f);
        const float text_max = std::max(1.0f, row_max.x - actions_w - scaled(tok::space_xs) - text_x);
        push_role(text_role_t::body_strong);
        const float title_h = ImGui::GetTextLineHeight();
        ImGui::PopFont();
        push_role(text_role_t::meta);
        const float meta_h = ImGui::GetTextLineHeight();
        ImGui::PopFont();
        const float line_gap = scaled(tok::space_hair);
        const float text_y = std::floor(row.y + (row_h - title_h - meta_h * 2 - line_gap * 2) * 0.5f);

        push_role(text_role_t::body_strong);
        ImGui::RenderTextEllipsis(dl, ImVec2(text_x, text_y), ImVec2(text_x + text_max, text_y + title_h),
                                  text_x + text_max, entry.m_title.c_str(), nullptr, nullptr);
        const bool title_cut = text_w(entry.m_title) > text_max;
        ImGui::PopFont();

        std::string sub_line;
        if (is_pl) {
            const std::string count_part =
                entry.m_items.size() < entry.m_total_items
                    ? std::format("осталось {} из {}", entry.m_items.size(), entry.m_total_items)
                    : std::format("{} видео", entry.m_items.size());
            const std::string dur_part = format_long_duration(deferred_entry_duration(entry));
            sub_line = dur_part.empty() ? std::format("Плейлист · {}", count_part)
                                        : std::format("Плейлист · {} · {}", count_part, dur_part);
        } else {
            sub_line = entry.m_author;
            const double dur = entry.m_items.empty() ? 0.0 : entry.m_items.front().m_duration;
            if (dur > 0.0) {
                sub_line += (sub_line.empty() ? "" : " · ") + str::format_duration(dur);
            }
        }
        push_role(text_role_t::meta);
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        ImGui::RenderTextEllipsis(dl, ImVec2(text_x, text_y + title_h + line_gap),
                                  ImVec2(text_x + text_max, text_y + title_h + line_gap + meta_h),
                                  text_x + text_max, sub_line.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();

        float meta_x = text_x;
        const float line3_y = text_y + title_h + line_gap * 2 + meta_h;
        std::optional<std::pair<size_t, double>> pl_resume;
        if (is_pl) {
            const size_t pl_offset =
                entry.m_total_items > entry.m_items.size() ? entry.m_total_items - entry.m_items.size() : 0;
            for (size_t j = 0; j < entry.m_items.size(); ++j) {
                if (const auto sp = app.watch_progress(entry.m_items[j])) {
                    pl_resume = {pl_offset + j + 1, sp->m_position};
                    break;
                }
            }
        }
        if (!is_pl && eff_pos > 0.0) {
            meta_x = draw_resume_badge(dl, meta_x, line3_y, text_x + text_max, meta_h, eff_pos);
        }
        std::string who = (!my_name.empty() && entry.m_added_by == my_name) ? std::string("вы") : entry.m_added_by;
        const std::string ago = format_relative_ago(entry.m_added_at);
        if (!ago.empty()) {
            who += (who.empty() ? "" : " · ") + ago;
        }
        if (pl_resume) {
            meta_x = draw_resume_badge(dl, meta_x, line3_y, text_x + text_max, meta_h, pl_resume->second);
            const std::string ep_hint = std::format("серия {}", pl_resume->first);
            who = who.empty() ? ep_hint : (ep_hint + " · " + who);
        }
        if (!who.empty() && meta_x < text_x + text_max) {
            push_role(text_role_t::meta);
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
            ImGui::RenderTextEllipsis(dl, ImVec2(meta_x, line3_y),
                                      ImVec2(text_x + text_max, line3_y + meta_h), text_x + text_max, who.c_str(),
                                      nullptr, nullptr);
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        if (hovered && title_cut &&
            ImGui::IsMouseHoveringRect(ImVec2(text_x, text_y), ImVec2(text_x + text_max, text_y + title_h))) {
            ImGui::SetTooltip("%s", entry.m_title.c_str());
        }

        ImGui::SetCursorScreenPos(ImVec2(row.x + list_w - actions_w, std::floor(row.y + (row_h - btn) * 0.5f)));
        if (is_pl) {
            if (icon_button("##def_expand", expanded ? icon_t::chevron_down : icon_t::chevron_right,
                            {.m_tooltip = expanded ? "Свернуть" : "Показать видео"})) {
                if (expanded) {
                    state.m_expanded_deferred.erase(entry.m_id);
                } else {
                    state.m_expanded_deferred.insert(entry.m_id);
                }
            }
            ImGui::SameLine(0, gap);
        }
        if (show_quick) {
            if (icon_button("##def_take", icon_t::list_plus,
                            {.m_tooltip = is_pl ? "Весь плейлист в конец очереди" : "В конец очереди",
                             .m_disabled_tooltip = edit_reason,
                             .m_disabled = !can_edit})) {
                app.take_deferred(entry.m_id, {}, "end");
            }
            ImGui::SameLine(0, gap);
        }
        if (menu_button("##def_menu", "Действия с записью")) {
            if (!is_pl && eff_pos > 0.0) {
                const std::string cont_lbl = std::format("Продолжить с {}", str::format_duration(eff_pos));
                if (ImGui::MenuItem(cont_lbl.c_str(), nullptr, false, can_edit && can_control)) {
                    app.take_deferred(entry.m_id, {}, "play", false);
                }
                if (room.server_supports("watch_progress") &&
                    ImGui::MenuItem("Включить с начала", nullptr, false, can_edit && can_control)) {
                    app.take_deferred(entry.m_id, {}, "play", true);
                }
            } else {
                if (ImGui::MenuItem("Включить сейчас", nullptr, false, can_edit && can_control)) {
                    app.take_deferred(entry.m_id, {}, "play");
                }
            }
            if (ImGui::MenuItem("Следующим", nullptr, false, can_edit)) {
                app.take_deferred(entry.m_id, {}, "next");
            }
            if (ImGui::MenuItem("В конец очереди", nullptr, false, can_edit)) {
                app.take_deferred(entry.m_id, {}, "end");
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Поднять наверх", nullptr, false, can_edit && !is_first)) {
                app.move_deferred_top(entry.m_id);
            }
            if (!is_pl && eff_pos > 0.0) {
                const std::string forget_lbl = std::format("Забыть позицию {}", str::format_duration(eff_pos));
                if (ImGui::MenuItem(forget_lbl.c_str(), nullptr, false, can_edit)) {
                    if (entry.m_position > 0.0) {
                        app.forget_deferred_position(entry.m_id);
                    } else if (!entry.m_items.empty()) {
                        app.forget_watch_progress(entry.m_items.front());
                    }
                }
            }
            if (!is_pl && !entry.m_items.empty()) {
                if (ImGui::MenuItem("Копировать ссылку", nullptr, false,
                                    item_link(app, entry.m_items.front()).has_value())) {
                    copy_item_link(app, entry.m_items.front());
                }
            }
            ImGui::Separator();
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            if (ImGui::MenuItem("Удалить из «На потом»", nullptr, false, can_edit)) {
                app.remove_deferred(entry.m_id);
            }
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }

        ImGui::SetCursorScreenPos(ImVec2(row.x, row_max.y));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::SetCursorScreenPos(ImVec2(row.x, row_max.y));

        if (is_pl && expanded) {
            const size_t offset =
                entry.m_total_items > entry.m_items.size() ? entry.m_total_items - entry.m_items.size() : 0;
            const bool parent_match =
                needle.empty() ||
                str::to_lower_utf8(std::format("{} {} {}", entry.m_title, entry.m_author, entry.m_added_by))
                        .find(needle) != std::string::npos;
            const float indent = scaled(tok::group_indent);
            const int sub_btns = 1 + (show_quick ? 1 : 0);
            const float sub_actions_w = btn * static_cast<float>(sub_btns) + gap * static_cast<float>(sub_btns - 1);
            bool first_sub = true;
            for (size_t j = 0; j < entry.m_items.size(); ++j) {
                const auto& sub = entry.m_items[j];
                if (!parent_match && str::to_lower_utf8(sub.m_title).find(needle) == std::string::npos) {
                    continue;
                }
                ImGui::PushID(sub.m_id.c_str());
                const ImVec2 srow = ImGui::GetCursorScreenPos();
                if (!first_sub) {
                    row_divider(ImVec2(srow.x + indent, srow.y), list_w - indent);
                }
                first_sub = false;
                const float guide_x = std::floor(srow.x + indent * 0.5f);
                dl->AddRectFilled(ImVec2(guide_x, srow.y), ImVec2(guide_x + scaled(tok::line), srow.y + subrow_h),
                                  color(p.m_border));
                const ImVec2 box_min(srow.x + indent, srow.y);
                const ImVec2 box_max(srow.x + list_w, srow.y + subrow_h);
                ImGui::InvisibleButton("##sub_hit", ImVec2(std::max(1.0f, list_w - sub_actions_w), subrow_h));
                const bool shovered = ImGui::IsItemHovered();
                if (shovered) {
                    dl->AddRectFilled(box_min, box_max, color(p.m_elevated), scaled(tok::radius_sm));
                }
                focus_ring(box_min, ImVec2(box_max.x - sub_actions_w, box_max.y), scaled(tok::radius_sm));
                ImGui::OpenPopupOnItemClick("##sub_menu", ImGuiPopupFlags_MouseButtonRight);

                if (can_edit && ImGui::BeginDragDropSource()) {
                    deferred_drag_payload_t payload{};
                    std::snprintf(payload.m_entry, sizeof(payload.m_entry), "%s", entry.m_id.c_str());
                    std::snprintf(payload.m_item, sizeof(payload.m_item), "%s", sub.m_id.c_str());
                    ImGui::SetDragDropPayload("PH_DEFERRED_SUBITEM", &payload, sizeof(payload));
                    push_role(text_role_t::body_strong);
                    ImGui::TextUnformatted(sub.m_title.c_str());
                    ImGui::PopFont();
                    text_meta("Перетащите на «Очередь», чтобы взять только это видео");
                    ImGui::EndDragDropSource();
                }

                const std::string idx_str = std::to_string(offset + j + 1);
                push_role(text_role_t::meta);
                const float idx_w = std::max(scaled(tok::icon_sm), text_w(idx_str));
                const float sx = box_min.x + scaled(tok::space_sm);
                dl->AddText(ImVec2(sx, std::floor(srow.y + (subrow_h - ImGui::GetTextLineHeight()) * 0.5f)),
                            color(p.m_text_dim), idx_str.c_str());
                ImGui::PopFont();

                const float stext_x = sx + idx_w + scaled(tok::space_sm);
                const float stext_max = std::max(1.0f, box_max.x - sub_actions_w - scaled(tok::space_xs) - stext_x);
                const std::string sub_label = group_child_title(sub, entry.m_title, offset + j);
                const auto sub_prog = app.watch_progress(sub);
                push_role(text_role_t::body);
                const float stitle_h = ImGui::GetTextLineHeight();
                ImGui::PopFont();
                push_role(text_role_t::meta);
                const float smeta_h = ImGui::GetTextLineHeight();
                ImGui::PopFont();
                const float sgap = scaled(tok::space_xs) * 0.5f;
                const bool has_dur = sub.m_duration > 0.0;
                const bool has_meta = has_dur || sub_prog.has_value();
                const float sy = std::floor(srow.y + (subrow_h - stitle_h - (has_meta ? sgap + smeta_h : 0.0f)) * 0.5f);
                push_role(text_role_t::body);
                ImGui::RenderTextEllipsis(dl, ImVec2(stext_x, sy), ImVec2(stext_x + stext_max, sy + stitle_h),
                                          stext_x + stext_max, sub_label.c_str(), nullptr, nullptr);
                const bool scut = text_w(sub_label) > stext_max;
                ImGui::PopFont();
                if (has_meta) {
                    float smx = stext_x;
                    const float smy = sy + stitle_h + sgap;
                    if (sub_prog) {
                        smx = draw_resume_badge(dl, smx, smy, stext_x + stext_max, smeta_h, sub_prog->m_position);
                    }
                    if (has_dur && smx < stext_x + stext_max) {
                        const std::string sdur = str::format_duration(sub.m_duration);
                        push_role(text_role_t::meta);
                        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
                        ImGui::RenderTextEllipsis(dl, ImVec2(smx, smy), ImVec2(stext_x + stext_max, smy + smeta_h),
                                                  stext_x + stext_max, sdur.c_str(), nullptr, nullptr);
                        ImGui::PopStyleColor();
                        ImGui::PopFont();
                    }
                }
                if (shovered && scut &&
                    ImGui::IsMouseHoveringRect(ImVec2(stext_x, sy), ImVec2(stext_x + stext_max, sy + stitle_h))) {
                    ImGui::SetTooltip("%s", sub.m_title.c_str());
                }

                ImGui::SetCursorScreenPos(ImVec2(box_max.x - sub_actions_w, std::floor(srow.y + (subrow_h - btn) * 0.5f)));
                if (show_quick) {
                    if (icon_button("##sub_take", icon_t::list_plus,
                                    {.m_tooltip = "Только это видео — в конец очереди",
                                     .m_disabled_tooltip = edit_reason,
                                     .m_disabled = !can_edit})) {
                        app.take_deferred(entry.m_id, sub.m_id, "end");
                    }
                    ImGui::SameLine(0, gap);
                }
                if (menu_button("##sub_menu", "Действия с видео")) {
                    if (sub_prog) {
                        const std::string cont_lbl =
                            std::format("Продолжить с {}", str::format_duration(sub_prog->m_position));
                        if (ImGui::MenuItem(cont_lbl.c_str(), nullptr, false, can_edit && can_control)) {
                            app.take_deferred(entry.m_id, sub.m_id, "play", false);
                        }
                        if (room.server_supports("watch_progress") &&
                            ImGui::MenuItem("Включить с начала", nullptr, false, can_edit && can_control)) {
                            app.take_deferred(entry.m_id, sub.m_id, "play", true);
                        }
                    } else {
                        if (ImGui::MenuItem("Включить сейчас", nullptr, false, can_edit && can_control)) {
                            app.take_deferred(entry.m_id, sub.m_id, "play");
                        }
                    }
                    if (ImGui::MenuItem("Следующим", nullptr, false, can_edit)) {
                        app.take_deferred(entry.m_id, sub.m_id, "next");
                    }
                    if (ImGui::MenuItem("В конец очереди", nullptr, false, can_edit)) {
                        app.take_deferred(entry.m_id, sub.m_id, "end");
                    }
                    if (sub_prog && room.server_supports("watch_progress")) {
                        const std::string forget_lbl =
                            std::format("Забыть позицию {}", str::format_duration(sub_prog->m_position));
                        if (ImGui::MenuItem(forget_lbl.c_str(), nullptr, false, can_edit)) {
                            app.forget_watch_progress(sub);
                        }
                    }
                    if (ImGui::MenuItem("Копировать ссылку", nullptr, false, item_link(app, sub).has_value())) {
                        copy_item_link(app, sub);
                    }
                    ImGui::Separator();
                    ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
                    if (ImGui::MenuItem("Удалить из плейлиста", nullptr, false, can_edit)) {
                        app.remove_deferred(entry.m_id, sub.m_id);
                    }
                    ImGui::PopStyleColor();
                    ImGui::EndPopup();
                }
                ImGui::SetCursorScreenPos(ImVec2(srow.x, srow.y + subrow_h));
                ImGui::Dummy(ImVec2(0, 0));
                ImGui::SetCursorScreenPos(ImVec2(srow.x, srow.y + subrow_h));
                ImGui::PopID();
            }
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void draw_queue_tab(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    const palette_t& p = palette();
    auto& room = app.room();
    const bool can_edit = room.can_edit_queue();
    const bool can_control = room.can_control();
    const bool has_deferred = room.server_supports("deferred");
    const float width = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);
    const float gap = scaled(tok::space_xs);

    if (has_deferred) {
        draw_queue_segment_bar(app, state, width, can_edit);
        ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    } else {
        state.m_queue_view = queue_view_t::queue;
    }

    const bool is_deferred = has_deferred && state.m_queue_view == queue_view_t::deferred;
    draw_add_link_row(app, state, is_deferred, width, can_edit, can_control);
    if (is_deferred) {
        draw_deferred_view(app, state);
        return;
    }

    const char* edit_reason = "Владелец комнаты не разрешил вам менять очередь";
    // Режимы очереди: перемешать, повтор, меню. Во время перетаскивания эта же полоса без сдвига списка
    // превращается в быструю зону переноса в самое начало очереди (особенно удобно из глубины большого плейлиста).
    const auto& items = room.room().m_queue.m_items;
    const std::string& current = room.room().m_playback.m_timeline.m_item_id;

    struct active_drag_t {
        bool m_is_group = false;
        bool m_in_block = false;
        size_t m_begin = 0;
        size_t m_end = 0;
        std::string m_item_id;
        std::string m_group_key;
        std::string m_title;
        std::string m_thumbnail;
        bool m_is_live = false;
        size_t m_count = 1;
    };

    std::optional<active_drag_t> drag;
    if (const ImGuiPayload* active_payload = can_edit ? ImGui::GetDragDropPayload() : nullptr;
        active_payload && active_payload->Data) {
        if (active_payload->IsDataType("PH_QUEUE_ITEM")) {
            const std::string drag_id(static_cast<const char*>(active_payload->Data));
            if (const auto it = std::ranges::find(items, drag_id, &media_item_t::m_id); it != items.end()) {
                const size_t idx = static_cast<size_t>(it - items.begin());
                const std::string gk = effective_group_id(app, *it);
                const bool in_block =
                    !gk.empty() && ((idx > 0 && effective_group_id(app, items[idx - 1]) == gk) ||
                                    (idx + 1 < items.size() && effective_group_id(app, items[idx + 1]) == gk));
                drag = active_drag_t{
                    .m_is_group = false,
                    .m_in_block = in_block,
                    .m_begin = idx,
                    .m_end = idx + 1,
                    .m_item_id = drag_id,
                    .m_group_key = gk,
                    .m_title = it->m_title.empty() ? it->m_locator : it->m_title,
                    .m_thumbnail = app.effective_thumbnail(*it),
                    .m_is_live = it->m_is_live,
                    .m_count = 1,
                };
            }
        } else if (active_payload->IsDataType("PH_QUEUE_GROUP") &&
                   active_payload->DataSize == static_cast<int>(sizeof(group_drag_payload_t))) {
            const auto* gp = static_cast<const group_drag_payload_t*>(active_payload->Data);
            if (gp->m_begin < gp->m_end && gp->m_end <= items.size()) {
                const std::string gk = effective_group_id(app, items[gp->m_begin]);
                const std::span<const media_item_t> gspan(items.data() + gp->m_begin, gp->m_end - gp->m_begin);
                drag = active_drag_t{
                    .m_is_group = true,
                    .m_in_block = false,
                    .m_begin = gp->m_begin,
                    .m_end = gp->m_end,
                    .m_group_key = gk,
                    .m_title = effective_group_title(gspan),
                    .m_thumbnail = items[gp->m_begin].m_thumbnail,
                    .m_is_live = false,
                    .m_count = gp->m_end - gp->m_begin,
                };
            }
        }
    }
    if (!drag) {
        state.m_queue_drop.reset();
    }

    const auto is_noop_drop = [&](size_t insert_before, bool in_group, std::string_view target_group_key) {
        if (!drag) {
            return true;
        }
        if (drag->m_is_group) {
            return insert_before >= drag->m_begin && insert_before <= drag->m_end;
        }
        const std::string_view cur_gk = drag->m_in_block ? std::string_view(drag->m_group_key) : std::string_view{};
        const std::string_view want_gk = in_group ? target_group_key : std::string_view{};
        if (cur_gk != want_gk) {
            return !room.server_supports("queue_groups");
        }
        return insert_before == drag->m_begin || insert_before == drag->m_end;
    };

    const auto move_single_to = [&](const std::string& drag_id, size_t insert_before,
                                    std::string_view group_id) {
        const auto it = std::ranges::find(items, drag_id, &media_item_t::m_id);
        if (it == items.end()) {
            return;
        }
        const size_t src = static_cast<size_t>(it - items.begin());
        const size_t target = insert_before > src ? insert_before - 1 : insert_before;
        if (target != src || it->m_group_id != group_id) {
            room.queue_move(drag_id, target, group_id);
        }
    };

    bool list_mutated = false;
    const auto apply_drop = [&](const main_ui_state_t::queue_drop_preview_t& target) {
        if (!drag || is_noop_drop(target.m_insert_before, target.m_in_group, target.m_target_group_key)) {
            state.m_queue_drop.reset();
            return;
        }
        if (drag->m_is_group) {
            app.move_queue_group(drag->m_begin, drag->m_end, target.m_insert_before);
        } else {
            move_single_to(drag->m_item_id, target.m_insert_before,
                           target.m_in_group ? std::string_view(target.m_target_group_key) : std::string_view{});
        }
        state.m_queue_drop.reset();
        list_mutated = true;
    };

    constexpr ImGuiDragDropFlags k_accept_flags = ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
    std::optional<main_ui_state_t::queue_drop_preview_t> next_drop = state.m_queue_drop;
    bool drop_zone_hovered = false;
    const ImVec2 queue_area_min = ImGui::GetCursorScreenPos();

    if (drag && !is_noop_drop(0, false, {})) {
        const ImVec2 tmin = ImGui::GetCursorScreenPos();
        const ImVec2 tmax(tmin.x + width, tmin.y + btn);
        ImGui::InvisibleButton("##drop_top_bar", ImVec2(width, btn));
        bool top_active = false;
        if (ImGui::BeginDragDropTarget()) {
            drop_zone_hovered = true;
            top_active = true;
            const main_ui_state_t::queue_drop_preview_t top_target{
                .m_insert_before = 0,
                .m_in_group = false,
                .m_target_group_key = {},
                .m_target_group_title = {},
                .m_caption = drag->m_in_block ? "Вынесется из плейлиста — в самое начало очереди"
                                              : "Встанет первым — в самое начало очереди",
            };
            next_drop = top_target;
            if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags) ||
                ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                apply_drop(top_target);
            }
            ImGui::EndDragDropTarget();
        }
        ImDrawList* tdl = ImGui::GetWindowDrawList();
        tdl->AddRectFilled(tmin, tmax, color(p.m_elevated, top_active ? 0.95f : 0.55f), scaled(tok::radius_md));
        draw_dashed_rect(tdl, tmin, tmax, color(top_active ? p.m_text : p.m_text_dim, top_active ? 0.85f : 0.45f),
                         scaled(tok::line), scaled(tok::drop_dash), scaled(tok::drop_gap));
        const float ic = scaled(tok::icon_sm);
        const char* label = drag->m_in_block ? "Вынести из блока в начало очереди" : "Поставить в самое начало очереди";
        push_role(text_role_t::meta);
        const float tw = text_w(label);
        const float total_w = ic + scaled(tok::space_xs) + tw;
        const float lx = std::max(tmin.x + scaled(tok::space_sm), std::floor(tmin.x + (width - total_w) * 0.5f));
        draw_icon(tdl, drag->m_in_block ? icon_t::detach : icon_t::move,
                  ImVec2(lx, std::floor(tmin.y + (btn - ic) * 0.5f)), ic, color(top_active ? p.m_text : p.m_text_dim));
        tdl->AddText(ImVec2(lx + ic + scaled(tok::space_xs), std::floor(tmin.y + (btn - ImGui::GetTextLineHeight()) * 0.5f)),
                     color(top_active ? p.m_text : p.m_text_dim), label);
        ImGui::PopFont();
    } else {
        const float row_y = header_row_start(items.empty() ? std::string("Очередь пуста") : std::format("{} видео", items.size()));
        const bool repeat_supported = room.server_supports("repeat");
        const bool shuffle_supported = room.server_supports("queue_shuffle");
        const float actions_w = btn * (1 + (repeat_supported ? 1 : 0) + (shuffle_supported ? 1 : 0)) +
                                gap * ((repeat_supported ? 1 : 0) + (shuffle_supported ? 1 : 0));
        ImGui::SameLine(ImGui::GetCursorStartPos().x + width - actions_w);
        ImGui::SetCursorPosY(row_y);
        if (shuffle_supported) {
            if (icon_button("##shuffle", icon_t::shuffle,
                            {.m_tooltip = "Перемешать: текущее видео — первым, остальные вразнобой",
                             .m_disabled_tooltip = !can_edit ? edit_reason : "Перемешивать нечего: нужно хотя бы три видео",
                             .m_disabled = !can_edit || items.size() < 3})) {
                room.queue_shuffle();
            }
            ImGui::SameLine(0, gap);
            ImGui::SetCursorPosY(row_y);
        }
        if (repeat_supported) {
            const auto repeat = room.room().m_settings.m_repeat;
            const char* tip = repeat == repeat_t::off ? "Повтор: выключен"
                            : repeat == repeat_t::all ? "Повтор: вся очередь"
                                                      : "Повтор: это видео";
            if (icon_button("##repeat", repeat == repeat_t::one ? icon_t::repeat_one : icon_t::repeat,
                            {.m_tooltip = tip, .m_disabled_tooltip = "Режим повтора меняет владелец комнаты",
                             .m_active = repeat != repeat_t::off, .m_disabled = !can_control})) {
                room.set_repeat(repeat == repeat_t::off ? repeat_t::all : repeat == repeat_t::all ? repeat_t::one : repeat_t::off);
            }
            ImGui::SameLine(0, gap);
            ImGui::SetCursorPosY(row_y);
        }
        if (menu_button("##queue_menu", "Действия с очередью")) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            if (ImGui::MenuItem("Очистить очередь", nullptr, false, can_edit && !items.empty())) {
                room.queue_clear();
            }
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##queue_list", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    const ImVec2 list_min = ImGui::GetWindowPos();
    const ImVec2 list_size = ImGui::GetWindowSize();
    const ImVec2 list_max(list_min.x + list_size.x, list_min.y + list_size.y);
    if (drag && ImGui::IsMouseHoveringRect(list_min, list_max, false)) {
        const float edge = std::min(scaled(tok::autoscroll_zone), list_size.y * 0.25f);
        const float my = ImGui::GetIO().MousePos.y;
        float scroll_delta = 0.0f;
        if (edge > 1.0f && my < list_min.y + edge) {
            const float t = (list_min.y + edge - my) / edge;
            scroll_delta = -scaled(tok::autoscroll_speed) * t * ImGui::GetIO().DeltaTime;
        } else if (edge > 1.0f && my > list_max.y - edge) {
            const float t = (my - (list_max.y - edge)) / edge;
            scroll_delta = scaled(tok::autoscroll_speed) * t * ImGui::GetIO().DeltaTime;
        }
        if (scroll_delta != 0.0f) {
            const float cur_scroll = ImGui::GetScrollY();
            const float next_scroll = std::clamp(cur_scroll + scroll_delta, 0.0f, ImGui::GetScrollMaxY());
            if (next_scroll != cur_scroll) {
                ImGui::SetScrollY(next_scroll);
                requests.m_redraw_at_ms = 1;
            }
        }
    }

    const float list_w = ImGui::GetContentRegionAvail().x;
    if (items.empty()) {
        const auto& def_entries = room.deferred().m_entries;
        if (has_deferred && !def_entries.empty()) {
            const auto& first = def_entries.front();
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            const float pad = scaled(tok::empty_card_pad);
            ImGui::BeginGroup();
            ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, pos.y + pad));
            push_role(text_role_t::body_strong);
            ImGui::TextUnformatted("Очередь пуста");
            ImGui::PopFont();
            ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, ImGui::GetCursorScreenPos().y));
            ImGui::PushTextWrapPos(pos.x + list_w - pad);
            const std::string hint = std::format("В «На потом» {}. Следующей будет «{}».",
                                                 plural_record(def_entries.size()), first.m_title);
            text_meta(hint);
            ImGui::PopTextWrapPos();
            ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, ImGui::GetCursorScreenPos().y + scaled(tok::space_xs)));
            if (accent_button("Включить её", ImVec2(0, 0), can_edit && can_control)) {
                app.take_deferred(first.m_id, {}, "play");
            }
            ImGui::SameLine(0, scaled(tok::space_sm));
            if (ImGui::Button("Открыть «На потом»")) {
                state.m_queue_view = queue_view_t::deferred;
            }
            ImGui::EndGroup();
            const ImVec2 end_pos(pos.x + list_w, ImGui::GetItemRectMax().y + pad);
            draw_dashed_rect(ImGui::GetWindowDrawList(), pos, end_pos, color(p.m_border), scaled(tok::line),
                             scaled(tok::drop_dash), scaled(tok::drop_gap));
        } else {
            ImGui::PushTextWrapPos(0);
            text_dim("Вставьте ссылку выше или найдите видео во вкладке «Поиск».");
            ImGui::PopTextWrapPos();
        }
    }
    const float row_h = scaled(tok::media_row_h);
    const float subrow_h = scaled(tok::media_subrow_h);
    // Быстрое удаление рядом с меню — если ширина списка оставляет место названию (как «+» в поиске).
    const bool show_remove = list_w >= scaled(tok::sidebar_min) - scaled(tok::space_md) * 2;
    const float menu_w = (btn + scaled(tok::space_xs)) * (show_remove ? 2 : 1);

    // Наглядная зона будущего места карточки: внутри раскрытого плейлиста она сдвинута вправо и связана
    // с веткой дерева плейлиста, а снаружи рисуется во всю ширину очереди — перепутать невозможно.
    const auto draw_drop_preview_zone = [&](const main_ui_state_t::queue_drop_preview_t& preview, bool distinct_thumbs) {
        if (!drag) {
            return;
        }
        const float slot_h = preview.m_in_group ? subrow_h : row_h;
        const float indent = preview.m_in_group ? scaled(tok::group_indent) : 0.0f;
        ImGui::PushID("##queue_drop_slot");
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float inset_y = scaled(tok::space_hair);
        const ImVec2 box_min(pos.x + indent, pos.y + inset_y);
        const ImVec2 box_max(pos.x + list_w - (preview.m_in_group ? scaled(tok::space_xs) : 0.0f), pos.y + slot_h - inset_y);
        if (preview.m_in_group) {
            // Явная ветка дерева ├─ показывает, что карточка попадёт именно ВНУТРЬ этого плейлиста.
            const float guide_x = std::floor(pos.x + indent * 0.5f);
            const float mid_y = std::floor(pos.y + slot_h * 0.5f);
            dl->AddRectFilled(ImVec2(guide_x, pos.y), ImVec2(guide_x + scaled(tok::line), pos.y + slot_h), color(p.m_accent, 0.75f));
            dl->AddRectFilled(ImVec2(guide_x, mid_y), ImVec2(box_min.x, mid_y + scaled(tok::line)), color(p.m_accent, 0.75f));
        }
        ImGui::InvisibleButton("##slot_hit", ImVec2(list_w, slot_h));
        if (ImGui::BeginDragDropTarget()) {
            drop_zone_hovered = true;
            next_drop = preview;
            if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags) ||
                ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                apply_drop(preview);
            }
            ImGui::EndDragDropTarget();
        }
        dl->AddRectFilled(box_min, box_max, color(p.m_elevated, 0.85f), scaled(tok::radius_md));
        draw_dashed_rect(dl, box_min, box_max, color(p.m_text_dim, 0.72f), scaled(tok::line), scaled(tok::drop_dash),
                         scaled(tok::drop_gap));

        float cx = box_min.x + scaled(tok::space_sm);
        const float ic = scaled(tok::icon_sm);
        const bool leaving_block = !preview.m_in_group && !drag->m_is_group && drag->m_in_block;
        if (drag->m_is_group || preview.m_in_group || leaving_block) {
            const icon_t slot_icon = drag->m_is_group ? icon_t::chevron_right
                                   : preview.m_in_group ? icon_t::queue
                                                        : icon_t::detach;
            draw_icon(dl, slot_icon, ImVec2(cx, std::floor(pos.y + (slot_h - ic) * 0.5f)), ic, color(p.m_text_dim));
            cx += ic + scaled(tok::space_xs);
        }
        const ImVec2 thumb = preview.m_in_group ? ImVec2(scaled(tok::subthumb_w), scaled(tok::subthumb_h))
                                                : ImVec2(scaled(tok::thumb_w), scaled(tok::thumb_h));
        const bool show_thumb = (!preview.m_in_group || distinct_thumbs) &&
                                (box_max.x - scaled(tok::space_sm) - (cx + thumb.x + scaled(tok::space_sm)) >=
                                 scaled(tok::row_text_min_w));
        if (show_thumb) {
            thumbnail_image(app, drag->m_thumbnail, ImVec2(cx, std::floor(pos.y + (slot_h - thumb.y) * 0.5f)), thumb,
                            drag->m_is_live);
            cx += thumb.x + scaled(tok::space_sm);
        }
        const float text_max = std::max(1.0f, box_max.x - scaled(tok::space_sm) - cx);
        push_role(text_role_t::body_strong);
        const float title_h = ImGui::GetTextLineHeight();
        ImGui::PopFont();
        push_role(text_role_t::meta);
        const float meta_h = ImGui::GetTextLineHeight();
        ImGui::PopFont();
        const float vgap = preview.m_in_group ? scaled(tok::space_xs) * 0.5f : scaled(tok::space_xs);
        const float ty = std::floor(pos.y + (slot_h - title_h - vgap - meta_h) * 0.5f);
        const std::string preview_title =
            drag->m_is_group ? std::format("{} ({} видео)", drag->m_title, drag->m_count) : drag->m_title;
        push_role(text_role_t::body_strong);
        ImGui::PushStyleColor(ImGuiCol_Text, color(p.m_text, 0.92f));
        ImGui::RenderTextEllipsis(dl, ImVec2(cx, ty), ImVec2(cx + text_max, ty + title_h), cx + text_max,
                                  preview_title.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        push_role(text_role_t::meta);
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        ImGui::RenderTextEllipsis(dl, ImVec2(cx, ty + title_h + vgap),
                                  ImVec2(cx + text_max, ty + title_h + vgap + meta_h), cx + text_max,
                                  preview.m_caption.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();

        ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + slot_h));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + slot_h));
        ImGui::PopID();
    };

    const auto draw_drag_tooltip = [&](std::string_view title) {
        push_role(text_role_t::body_strong);
        ImGui::TextUnformatted(title.data(), title.data() + title.size());
        ImGui::PopFont();
        text_meta(state.m_queue_drop ? state.m_queue_drop->m_caption : std::string_view("Перетащите выше или ниже нужной строки"));
    };

    const auto draw_queue_item = [&](size_t idx, bool in_group, const std::string& group_key_cur,
                                     const std::string& group_title, size_t group_offset, bool distinct_thumbs,
                                     bool show_divider) {
        const auto& item = items[idx];
        const float h = in_group ? subrow_h : row_h;
        ImGui::PushID(item.m_id.c_str());
        const ImVec2 row = ImGui::GetCursorScreenPos();
        const bool is_current = item.m_id == current;
        const bool can_start = can_control && !is_current;
        if (show_divider) {
            row_divider(in_group ? ImVec2(row.x + scaled(tok::group_indent), row.y) : row,
                        in_group ? list_w - scaled(tok::group_indent) : list_w);
        }
        // Во время перетаскивания зона сброса покрывает всю ширину строки без мёртвой зоны над кнопками справа.
        const float hit_w = drag.has_value() ? list_w : (list_w - menu_w);
        const bool released = ImGui::InvisibleButton("##row_hit", ImVec2(hit_w, h));
        const bool hovered = !drag.has_value() && ImGui::IsItemHovered() && can_start;
        // Отпускание после перетаскивания — не щелчок.
        const float drag_threshold = ImGui::GetIO().MouseDragThreshold;
        const bool dragged = ImGui::GetIO().MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= drag_threshold * drag_threshold;
        if (released && !dragged && can_start) {
            app.note_local_watch_action();
            room.queue_play(item.m_id);
        }
        if (hovered) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        focus_ring(row, ImVec2(row.x + list_w - menu_w, row.y + h), scaled(tok::radius_sm));
        ImGui::OpenPopupOnItemClick("##row_menu", ImGuiPopupFlags_MouseButtonRight);
        const std::string child_label = in_group ? group_child_title(item, group_title, group_offset) : std::string();
        if (can_edit && ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("PH_QUEUE_ITEM", item.m_id.c_str(), item.m_id.size() + 1);
            const std::string& src_title = in_group ? child_label : (item.m_title.empty() ? item.m_locator : item.m_title);
            draw_drag_tooltip(src_title);
            ImGui::EndDragDropSource();
        }
        if (in_group) {
            draw_queue_subrow(app, item, child_label, distinct_thumbs, row, list_w, menu_w, is_current, hovered);
        } else {
            draw_media_row(app, item, row, list_w, menu_w, is_current, hovered);
        }
        // Исходная строка, которую сейчас несут, приглушается, чтобы акцент был на новой зоне вставки.
        if (drag && !drag->m_is_group && drag->m_begin == idx) {
            const float lx = in_group ? row.x + scaled(tok::group_indent) : row.x;
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(lx, row.y), ImVec2(row.x + list_w, row.y + h),
                                                      color(p.m_panel, 0.58f), scaled(tok::radius_sm));
        }
        if (can_edit && drag && ImGui::BeginDragDropTarget()) {
            drop_zone_hovered = true;
            const bool top_half = ImGui::GetIO().MousePos.y < row.y + h * 0.5f;
            if (!in_group) {
                const size_t insert_before = top_half ? idx : idx + 1;
                const bool leaving = !drag->m_is_group && drag->m_in_block;
                const std::string& ntitle = item.m_title.empty() ? item.m_locator : item.m_title;
                const main_ui_state_t::queue_drop_preview_t row_target{
                    .m_insert_before = insert_before,
                    .m_in_group = false,
                    .m_target_group_key = {},
                    .m_target_group_title = {},
                    .m_caption = leaving
                                     ? std::format("Вынесется из плейлиста — {} «{}»", top_half ? "сверху" : "снизу", ntitle)
                                     : std::format("Встанет {} «{}»", top_half ? "сверху — перед" : "снизу — после", ntitle),
                };
                if (is_noop_drop(insert_before, false, {})) {
                    next_drop.reset();
                } else {
                    next_drop = row_target;
                }
                if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags) ||
                    ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                    apply_drop(row_target);
                }
            } else if (!drag->m_is_group) {
                // Раскрытый плейлист — это просто группировка: любое перетаскиваемое видео (как внутри него,
                // так и снаружи) можно вставить ровно в начало, между любыми сериями или в конец открытого блока.
                const size_t insert_before = top_half ? idx : idx + 1;
                const size_t pos_num = (top_half ? group_offset : group_offset + 1) + 1;
                const std::string caption =
                    (top_half && group_offset == 0)
                        ? std::format("В начало плейлиста «{}» — перед «{}»", group_title, child_label)
                        : std::format("В плейлист «{}» (#{}) — {} «{}»", group_title, pos_num,
                                      top_half ? "сверху" : "снизу", child_label);
                const main_ui_state_t::queue_drop_preview_t sub_target{
                    .m_insert_before = insert_before,
                    .m_in_group = true,
                    .m_target_group_key = group_key_cur,
                    .m_target_group_title = group_title,
                    .m_caption = caption,
                };
                if (is_noop_drop(insert_before, true, group_key_cur)) {
                    next_drop.reset();
                } else {
                    next_drop = sub_target;
                }
                if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags)) {
                    apply_drop(sub_target);
                }
            } else {
                // Целый блок плейлиста внутрь другого раскрытого плейлиста не вкладывается — он встаёт после него.
                size_t group_end = idx + 1;
                while (group_end < items.size() && effective_group_id(app, items[group_end]) == group_key_cur) {
                    ++group_end;
                }
                const main_ui_state_t::queue_drop_preview_t after_group_target{
                    .m_insert_before = group_end,
                    .m_in_group = false,
                    .m_target_group_key = {},
                    .m_target_group_title = {},
                    .m_caption = std::format("Встанет снизу — после плейлиста «{}»", group_title),
                };
                if (is_noop_drop(group_end, false, {})) {
                    next_drop.reset();
                } else {
                    next_drop = after_group_target;
                }
                if (ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                    apply_drop(after_group_target);
                }
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::SetCursorScreenPos(ImVec2(row.x + list_w - menu_w, std::floor(row.y + (h - btn) * 0.5f)));
        if (show_remove) {
            if (icon_button("##remove", icon_t::trash,
                            {.m_tooltip = "Удалить из очереди", .m_disabled_tooltip = edit_reason, .m_disabled = !can_edit})) {
                room.queue_remove(item.m_id);
                list_mutated = true;
            }
            ImGui::SameLine(0, scaled(tok::space_xs));
        }
        if (menu_button("##row_menu", "Действия с видео")) {
            const auto prog = (!is_current && !item.m_is_live) ? app.watch_progress(item) : std::nullopt;
            if (prog) {
                const std::string cont_lbl = std::format("Продолжить с {}", str::format_duration(prog->m_position));
                if (ImGui::MenuItem(cont_lbl.c_str(), nullptr, false, can_start)) {
                    app.note_local_watch_action();
                    room.queue_play(item.m_id, false);
                }
                if (room.server_supports("watch_progress") &&
                    ImGui::MenuItem("Смотреть с начала", nullptr, false, can_start)) {
                    app.note_local_watch_action();
                    room.queue_play(item.m_id, true);
                }
            } else {
                if (ImGui::MenuItem("Смотреть сейчас", nullptr, false, can_start)) {
                    app.note_local_watch_action();
                    room.queue_play(item.m_id);
                }
            }
            // «Следующим» — сразу после текущего: индекс считается уже без перемещаемого элемента.
            const auto current_it = std::ranges::find(items, current, &media_item_t::m_id);
            const size_t current_index = static_cast<size_t>(current_it - items.begin());
            const bool has_current = current_it != items.end();
            const size_t next_index = !has_current ? 0 : (idx < current_index ? current_index : current_index + 1);
            const bool already_next = has_current ? idx == current_index + 1 : idx == 0;
            if (ImGui::MenuItem("Следующим", nullptr, false, can_edit && !is_current && !already_next)) {
                room.queue_move(item.m_id, next_index, "");
                list_mutated = true;
            }
            if (in_group && room.server_supports("queue_groups") && ImGui::MenuItem("Вынести из блока наверх", nullptr, false, can_edit)) {
                room.queue_move(item.m_id, 0, "");
                list_mutated = true;
            }
            if (can_edit && room.server_supports("queue_groups")) {
                struct block_entry_t {
                    std::string m_key;
                    std::string m_title;
                    size_t m_begin = 0;
                    size_t m_end = 0;
                };
                std::vector<block_entry_t> blocks;
                for (size_t bi = 0; bi < items.size();) {
                    const std::string bk = effective_group_id(app, items[bi]);
                    size_t be = bi + 1;
                    if (!bk.empty()) {
                        while (be < items.size() && effective_group_id(app, items[be]) == bk) {
                            ++be;
                        }
                    }
                    if (be - bi >= 2) {
                        const std::span<const media_item_t> bspan(items.data() + bi, be - bi);
                        blocks.push_back({bk, effective_group_title(bspan), bi, be});
                    }
                    bi = be;
                }
                if (!blocks.empty() && ImGui::BeginMenu("В плейлист")) {
                    for (size_t bi = 0; bi < blocks.size(); ++bi) {
                        const auto& b = blocks[bi];
                        ImGui::PushID(static_cast<int>(bi));
                        const bool same = in_group && b.m_key == group_key_cur;
                        if (ImGui::MenuItem(std::format("«{}» — в начало", b.m_title).c_str(), nullptr, false,
                                            !same || idx > b.m_begin)) {
                            move_single_to(item.m_id, b.m_begin, b.m_key);
                            list_mutated = true;
                        }
                        if (ImGui::MenuItem(std::format("«{}» — в самое дно", b.m_title).c_str(), nullptr, false,
                                            !same || idx + 1 < b.m_end)) {
                            move_single_to(item.m_id, b.m_end, b.m_key);
                            list_mutated = true;
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndMenu();
                }
            }
            if (ImGui::MenuItem("Копировать ссылку", nullptr, false, item_link(app, item).has_value())) {
                copy_item_link(app, item);
            }
            if (has_deferred) {
                std::string defer_lbl = "На потом";
                if (is_current && !item.m_is_live) {
                    const double cur_pos = app.playback().display_position(time::steady_us());
                    const double margin = item.m_duration > 0.0 ? std::clamp(item.m_duration * 0.05, 15.0, 120.0) : 0.0;
                    if (cur_pos >= 15.0 && (item.m_duration <= 0.0 || cur_pos < item.m_duration - margin)) {
                        defer_lbl = std::format("На потом с {}", str::format_duration(cur_pos));
                    }
                } else if (prog) {
                    defer_lbl = std::format("На потом с {}", str::format_duration(prog->m_position));
                }
                if (ImGui::MenuItem(defer_lbl.c_str(), nullptr, false, can_edit && !item.m_is_live)) {
                    app.defer_queue_item(item.m_id);
                    list_mutated = true;
                }
            }
            if (prog && room.server_supports("watch_progress")) {
                const std::string forget_lbl = std::format("Забыть позицию {}", str::format_duration(prog->m_position));
                if (ImGui::MenuItem(forget_lbl.c_str(), nullptr, false, can_edit)) {
                    app.forget_watch_progress(item);
                }
            }
            ImGui::Separator();
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            if (ImGui::MenuItem("Удалить", nullptr, false, can_edit)) {
                room.queue_remove(item.m_id);
                list_mutated = true;
            }
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }
        ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + h));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + h));
        ImGui::PopID();
    };

    const auto active_preview = state.m_queue_drop;
    bool top_slot_drawn = false;
    size_t visual_top_rows = 0;

    for (size_t i = 0; i < items.size() && !list_mutated;) {
        if (active_preview && !active_preview->m_in_group && !top_slot_drawn && i >= active_preview->m_insert_before) {
            draw_drop_preview_zone(*active_preview, true);
            top_slot_drawn = true;
            ++visual_top_rows;
            if (list_mutated) {
                break;
            }
        }
        const std::string group_key = effective_group_id(app, items[i]);
        size_t end = i + 1;
        if (!group_key.empty()) {
            while (end < items.size() && effective_group_id(app, items[end]) == group_key) {
                ++end;
            }
        }
        if (end - i >= 2) {
            const std::span<const media_item_t> group_span(items.data() + i, end - i);
            const std::string group_title = effective_group_title(group_span);
            const size_t count = end - i;
            std::optional<size_t> active_offset;
            std::optional<std::pair<size_t, double>> resumed_ep;
            bool distinct_thumbs = false;
            const std::string& first_thumb = items[i].m_thumbnail;
            for (size_t j = i; j < end; ++j) {
                if (items[j].m_id == current) {
                    active_offset = j - i;
                } else if (!resumed_ep) {
                    if (const auto p = app.watch_progress(items[j])) {
                        resumed_ep = {j - i, p->m_position};
                    }
                }
                if (!items[j].m_thumbnail.empty() && items[j].m_thumbnail != first_thumb) {
                    distinct_thumbs = true;
                }
                if (!distinct_thumbs) {
                    if (const auto* src = app.media().registry().find(items[j].m_source);
                        src && src->info().m_caps.has(media::capability_t::lazy_thumbnail)) {
                        distinct_thumbs = true;
                    }
                }
            }
            if (active_offset.has_value()) {
                resumed_ep.reset();
            }
            const bool expanded = state.m_expanded_groups.contains(group_key);

            ImGui::PushID(static_cast<int>(i));
            ImGui::PushID(group_key.c_str());
            const ImVec2 row = ImGui::GetCursorScreenPos();
            if (visual_top_rows > 0 && !expanded) {
                row_divider(row, list_w);
            }
            const float hit_w = drag.has_value() ? list_w : (list_w - menu_w);
            const bool released = ImGui::InvisibleButton("##group_hit", ImVec2(hit_w, row_h));
            const bool hovered = !drag.has_value() && ImGui::IsItemHovered();
            const float drag_threshold = ImGui::GetIO().MouseDragThreshold;
            const bool dragged = ImGui::GetIO().MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] >= drag_threshold * drag_threshold;
            if (released && !dragged) {
                if (expanded) {
                    state.m_expanded_groups.erase(group_key);
                } else {
                    state.m_expanded_groups.insert(group_key);
                }
            }
            if (hovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            focus_ring(row, ImVec2(row.x + list_w - menu_w, row.y + row_h), scaled(tok::radius_sm));
            ImGui::OpenPopupOnItemClick("##group_menu", ImGuiPopupFlags_MouseButtonRight);
            if (can_edit && ImGui::BeginDragDropSource()) {
                const group_drag_payload_t gp{i, end};
                ImGui::SetDragDropPayload("PH_QUEUE_GROUP", &gp, sizeof(gp));
                draw_drag_tooltip(std::format("{} ({} видео)", group_title, count));
                ImGui::EndDragDropSource();
            }
            draw_queue_group_header(app, items[i], group_title, count, active_offset, resumed_ep, expanded, row, list_w,
                                    menu_w, hovered);
            if (drag && drag->m_is_group && drag->m_begin == i) {
                ImGui::GetWindowDrawList()->AddRectFilled(row, ImVec2(row.x + list_w, row.y + row_h),
                                                          color(p.m_panel, 0.58f), scaled(tok::radius_sm));
            }
            if (can_edit && drag && ImGui::BeginDragDropTarget()) {
                drop_zone_hovered = true;
                const bool top_half = ImGui::GetIO().MousePos.y < row.y + row_h * 0.5f;
                main_ui_state_t::queue_drop_preview_t hdr_target;
                if (!expanded || drag->m_is_group) {
                    // Закрытый плейлист никогда не затягивает видео внутрь: верхняя половина ставит видео/блок
                    // ПЕРЕД плейлистом, нижняя половина — строго ПОСЛЕ плейлиста (отдельно вне блока).
                    const size_t insert_before = top_half ? i : end;
                    const bool leaving = !drag->m_is_group && drag->m_in_block;
                    hdr_target = main_ui_state_t::queue_drop_preview_t{
                        .m_insert_before = insert_before,
                        .m_in_group = false,
                        .m_target_group_key = {},
                        .m_target_group_title = {},
                        .m_caption = leaving
                                         ? std::format("Вынесется из плейлиста — {} «{}» (вне блока)",
                                                       top_half ? "сверху перед" : "снизу после", group_title)
                                         : std::format("Отдельно (вне блока) — {} «{}»",
                                                       top_half ? "сверху перед" : "снизу после", group_title),
                    };
                } else if (top_half) {
                    // Верхняя половина шапки открытого плейлиста — ПЕРЕД плейлистом (снаружи рамки блока).
                    const bool leaving = drag->m_in_block;
                    hdr_target = main_ui_state_t::queue_drop_preview_t{
                        .m_insert_before = i,
                        .m_in_group = false,
                        .m_target_group_key = {},
                        .m_target_group_title = {},
                        .m_caption = leaving
                                         ? std::format("Вынесется из плейлиста — сверху перед «{}»", group_title)
                                         : std::format("Отдельно (вне блока) — сверху перед «{}»", group_title),
                    };
                } else {
                    // Нижняя половина шапки открытого плейлиста — сразу 1-м номером В НАЧАЛО плейлиста.
                    hdr_target = main_ui_state_t::queue_drop_preview_t{
                        .m_insert_before = i,
                        .m_in_group = true,
                        .m_target_group_key = group_key,
                        .m_target_group_title = group_title,
                        .m_caption = std::format("В начало плейлиста «{}» (1-м внутрь блока)", group_title),
                    };
                }
                if (is_noop_drop(hdr_target.m_insert_before, hdr_target.m_in_group, hdr_target.m_target_group_key)) {
                    next_drop.reset();
                } else {
                    next_drop = hdr_target;
                }
                if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags) ||
                    ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                    apply_drop(hdr_target);
                }
                ImGui::EndDragDropTarget();
            }

            const auto remove_group = [&]() {
                std::vector<std::string> ids;
                ids.reserve(count);
                for (size_t j = i; j < end; ++j) {
                    ids.push_back(items[j].m_id);
                }
                app.remove_queue_items(ids);
                state.m_expanded_groups.erase(group_key);
                state.m_group_filters.erase(group_key);
                list_mutated = true;
            };

            ImGui::SetCursorScreenPos(ImVec2(row.x + list_w - menu_w, std::floor(row.y + (row_h - btn) * 0.5f)));
            if (show_remove) {
                if (icon_button("##remove_group", icon_t::trash,
                                {.m_tooltip = "Удалить весь блок из очереди",
                                 .m_disabled_tooltip = edit_reason,
                                 .m_disabled = !can_edit})) {
                    remove_group();
                }
                ImGui::SameLine(0, scaled(tok::space_xs));
            }
            if (menu_button("##group_menu", "Действия с блоком")) {
                if (ImGui::MenuItem(expanded ? "Свернуть список" : "Развернуть список")) {
                    if (expanded) {
                        state.m_expanded_groups.erase(group_key);
                    } else {
                        state.m_expanded_groups.insert(group_key);
                    }
                }
                const bool can_play_first = can_control && items[i].m_id != current;
                if (ImGui::MenuItem("Смотреть с начала", nullptr, false, can_play_first)) {
                    app.note_local_watch_action();
                    room.queue_play(items[i].m_id, true);
                }
                if (ImGui::MenuItem("Переместить в начало", nullptr, false, can_edit && i > 0)) {
                    app.move_queue_group(i, end, 0);
                    list_mutated = true;
                }
                if (has_deferred) {
                    const size_t rest = active_offset.has_value() ? (end - (i + *active_offset)) : count;
                    const std::string g_defer_lbl = (active_offset.has_value() && *active_offset > 0)
                                                        ? std::format("Отложить с текущей ({})", rest)
                                                        : std::string("Отложить весь плейлист");
                    if (ImGui::MenuItem(g_defer_lbl.c_str(), nullptr, false, can_edit && rest > 0)) {
                        app.defer_queue_group(i, end, active_offset.has_value());
                        list_mutated = true;
                    }
                }
                ImGui::Separator();
                ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
                if (ImGui::MenuItem("Удалить весь блок", nullptr, false, can_edit)) {
                    remove_group();
                }
                ImGui::PopStyleColor();
                ImGui::EndPopup();
            }
            ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + row_h));
            ImGui::Dummy(ImVec2(0, 0));
            ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + row_h));
            ImGui::PopID();
            ImGui::PopID();
            ++visual_top_rows;

            if (list_mutated) {
                break;
            }
            if (expanded) {
                std::string needle;
                if (count > 12) {
                    auto& filter_buf = state.m_group_filters[group_key];
                    const float indent = scaled(tok::group_indent);
                    const ImVec2 fpos = ImGui::GetCursorScreenPos();
                    const float guide_x = std::floor(fpos.x + indent * 0.5f);
                    const float bar_h = btn + scaled(tok::space_xs) * 2;
                    ImGui::GetWindowDrawList()->AddRectFilled(
                        ImVec2(guide_x, fpos.y), ImVec2(guide_x + scaled(tok::line), fpos.y + bar_h), color(p.m_border));
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::PushID(group_key.c_str());
                    if (drag && !drag->m_is_group) {
                        ImGui::InvisibleButton("##filter_drop", ImVec2(list_w, bar_h));
                        if (ImGui::BeginDragDropTarget()) {
                            drop_zone_hovered = true;
                            const main_ui_state_t::queue_drop_preview_t start_target{
                                .m_insert_before = i,
                                .m_in_group = true,
                                .m_target_group_key = group_key,
                                .m_target_group_title = group_title,
                                .m_caption = std::format("В начало плейлиста «{}» (1-м внутрь блока)", group_title),
                            };
                            if (is_noop_drop(i, true, group_key)) {
                                next_drop.reset();
                            } else {
                                next_drop = start_target;
                            }
                            if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags)) {
                                apply_drop(start_target);
                            }
                            ImGui::EndDragDropTarget();
                        }
                    }
                    ImGui::SetCursorScreenPos(ImVec2(fpos.x + indent, fpos.y + scaled(tok::space_xs)));
                    ImGui::SetNextItemWidth(std::max(1.0f, list_w - indent - scaled(tok::space_sm)));
                    ImGui::InputTextWithHint("##group_filter", "Поиск в блоке…", filter_buf.data(), filter_buf.size());
                    ImGui::PopID();
                    ImGui::PopID();
                    ImGui::SetCursorScreenPos(ImVec2(fpos.x, fpos.y + bar_h));
                    ImGui::Dummy(ImVec2(0, 0));
                    ImGui::SetCursorScreenPos(ImVec2(fpos.x, fpos.y + bar_h));
                    needle = str::to_lower_utf8(str::trim(filter_buf.data()));
                }
                const bool group_has_slot =
                    active_preview && active_preview->m_in_group && active_preview->m_target_group_key == group_key;
                bool sub_slot_drawn = false;
                size_t shown = 0;
                for (size_t j = i; j < end && !list_mutated; ++j) {
                    if (!needle.empty()) {
                        const std::string hay = str::to_lower_utf8(
                            std::format("{} {} {}", j - i + 1, items[j].m_title, items[j].m_author));
                        if (hay.find(needle) == std::string::npos) {
                            continue;
                        }
                    }
                    if (group_has_slot && !sub_slot_drawn && j >= active_preview->m_insert_before) {
                        draw_drop_preview_zone(*active_preview, distinct_thumbs);
                        sub_slot_drawn = true;
                        ++shown;
                        if (list_mutated) {
                            break;
                        }
                    }
                    draw_queue_item(j, true, group_key, group_title, j - i, distinct_thumbs, shown > 0);
                    ++shown;
                }
                if (group_has_slot && !sub_slot_drawn && !list_mutated) {
                    draw_drop_preview_zone(*active_preview, distinct_thumbs);
                    sub_slot_drawn = true;
                }
                if (!needle.empty() && shown == 0 && !list_mutated) {
                    const float indent = scaled(tok::group_indent);
                    const ImVec2 epos = ImGui::GetCursorScreenPos();
                    ImGui::SetCursorScreenPos(ImVec2(epos.x + indent + scaled(tok::space_sm), epos.y + scaled(tok::space_xs)));
                    text_meta("В этом блоке ничего не найдено");
                }

                // Явное «дно плейлиста» ВНУТРИ рамки раскрытого блока: вставка последним номером именно в плейлист.
                if (!list_mutated && drag && !drag->m_is_group && !is_noop_drop(end, true, group_key)) {
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::PushID("##group_bottom_inside");
                    const float indent = scaled(tok::group_indent);
                    const ImVec2 ipos = ImGui::GetCursorScreenPos();
                    const float strip_h = btn;
                    ImGui::InvisibleButton("##inside_end_hit", ImVec2(list_w, strip_h));
                    bool inside_active = false;
                    if (ImGui::BeginDragDropTarget()) {
                        drop_zone_hovered = true;
                        inside_active = true;
                        const main_ui_state_t::queue_drop_preview_t end_inside_target{
                            .m_insert_before = end,
                            .m_in_group = true,
                            .m_target_group_key = group_key,
                            .m_target_group_title = group_title,
                            .m_caption = std::format("В конец плейлиста «{}» (внутрь блока)", group_title),
                        };
                        next_drop = end_inside_target;
                        if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags)) {
                            apply_drop(end_inside_target);
                        }
                        ImGui::EndDragDropTarget();
                    }
                    ImDrawList* gdl = ImGui::GetWindowDrawList();
                    const float guide_x = std::floor(ipos.x + indent * 0.5f);
                    const float mid_y = std::floor(ipos.y + strip_h * 0.5f);
                    gdl->AddRectFilled(ImVec2(guide_x, ipos.y), ImVec2(guide_x + scaled(tok::line), mid_y + scaled(tok::line)),
                                       color(p.m_border));
                    gdl->AddRectFilled(ImVec2(guide_x, mid_y), ImVec2(ipos.x + indent, mid_y + scaled(tok::line)),
                                       color(p.m_border));
                    const ImVec2 bmin(ipos.x + indent, ipos.y + scaled(tok::space_hair));
                    const ImVec2 bmax(ipos.x + list_w - scaled(tok::space_xs), ipos.y + strip_h - scaled(tok::space_hair));
                    gdl->AddRectFilled(bmin, bmax, color(p.m_elevated, inside_active ? 0.90f : 0.45f), scaled(tok::radius_sm));
                    draw_dashed_rect(gdl, bmin, bmax,
                                     color(inside_active ? p.m_text : p.m_text_dim, inside_active ? 0.80f : 0.40f),
                                     scaled(tok::line), scaled(tok::drop_dash), scaled(tok::drop_gap));
                    const std::string ilabel = std::format("+ В конец плейлиста «{}» (внутрь)", group_title);
                    push_role(text_role_t::meta);
                    ImGui::PushStyleColor(ImGuiCol_Text, inside_active ? p.m_text : p.m_text_dim);
                    const float text_y = std::floor(ipos.y + (strip_h - ImGui::GetTextLineHeight()) * 0.5f);
                    ImGui::RenderTextEllipsis(gdl, ImVec2(bmin.x + scaled(tok::space_sm), text_y),
                                              ImVec2(bmax.x - scaled(tok::space_sm), text_y + ImGui::GetTextLineHeight()),
                                              bmax.x - scaled(tok::space_sm), ilabel.c_str(), nullptr, nullptr);
                    ImGui::PopStyleColor();
                    ImGui::PopFont();
                    ImGui::SetCursorScreenPos(ImVec2(ipos.x, ipos.y + strip_h));
                    ImGui::Dummy(ImVec2(0, 0));
                    ImGui::SetCursorScreenPos(ImVec2(ipos.x, ipos.y + strip_h));
                    ImGui::PopID();
                    ImGui::PopID();
                }

                // Общая рамка вокруг всего раскрытого плейлиста наглядно отделяет «внутри блока» от «после блока».
                if (!list_mutated) {
                    const float pad_bottom = scaled(tok::space_xs);
                    const ImVec2 end_pos = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddRect(row, ImVec2(row.x + list_w, end_pos.y + pad_bottom * 0.5f),
                                                        color(p.m_border), scaled(tok::radius_md));
                    ImGui::SetCursorScreenPos(ImVec2(end_pos.x, end_pos.y + pad_bottom));
                    ImGui::Dummy(ImVec2(0, 0));
                    ImGui::SetCursorScreenPos(ImVec2(end_pos.x, end_pos.y + pad_bottom));
                }

                // Отдельная зона СНАРУЖИ под рамкой раскрытого плейлиста: ставит видео/блок строго ПОСЛЕ плейлиста.
                if (!list_mutated && drag && !is_noop_drop(end, false, {})) {
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::PushID("##group_after_outside");
                    const ImVec2 opos = ImGui::GetCursorScreenPos();
                    const float strip_h = btn;
                    ImGui::InvisibleButton("##outside_after_hit", ImVec2(list_w, strip_h));
                    bool outside_active = false;
                    if (ImGui::BeginDragDropTarget()) {
                        drop_zone_hovered = true;
                        outside_active = true;
                        const bool leaving = !drag->m_is_group && drag->m_in_block;
                        const main_ui_state_t::queue_drop_preview_t after_outside_target{
                            .m_insert_before = end,
                            .m_in_group = false,
                            .m_target_group_key = {},
                            .m_target_group_title = {},
                            .m_caption = leaving
                                             ? std::format("Вынесется после плейлиста «{}» (отдельным видео)", group_title)
                                             : std::format("Отдельно (вне блока) — после плейлиста «{}»", group_title),
                        };
                        next_drop = after_outside_target;
                        if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags) ||
                            ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                            apply_drop(after_outside_target);
                        }
                        ImGui::EndDragDropTarget();
                    }
                    ImDrawList* odl = ImGui::GetWindowDrawList();
                    const ImVec2 omin(opos.x, opos.y + scaled(tok::space_hair));
                    const ImVec2 omax(opos.x + list_w, opos.y + strip_h - scaled(tok::space_hair));
                    odl->AddRectFilled(omin, omax, color(p.m_elevated, outside_active ? 0.90f : 0.38f), scaled(tok::radius_sm));
                    draw_dashed_rect(odl, omin, omax,
                                     color(outside_active ? p.m_text : p.m_text_dim, outside_active ? 0.80f : 0.38f),
                                     scaled(tok::line), scaled(tok::drop_dash), scaled(tok::drop_gap));
                    const std::string olabel = (!drag->m_is_group && drag->m_group_key == group_key)
                                                   ? std::format("Вынести после плейлиста «{}» (отдельно)", group_title)
                                                   : std::format("После плейлиста «{}» — отдельным видео вне блока", group_title);
                    push_role(text_role_t::meta);
                    ImGui::PushStyleColor(ImGuiCol_Text, outside_active ? p.m_text : p.m_text_dim);
                    const float text_y = std::floor(opos.y + (strip_h - ImGui::GetTextLineHeight()) * 0.5f);
                    ImGui::RenderTextEllipsis(odl, ImVec2(omin.x + scaled(tok::space_sm), text_y),
                                              ImVec2(omax.x - scaled(tok::space_sm), text_y + ImGui::GetTextLineHeight()),
                                              omax.x - scaled(tok::space_sm), olabel.c_str(), nullptr, nullptr);
                    ImGui::PopStyleColor();
                    ImGui::PopFont();
                    ImGui::SetCursorScreenPos(ImVec2(opos.x, opos.y + strip_h));
                    ImGui::Dummy(ImVec2(0, 0));
                    ImGui::SetCursorScreenPos(ImVec2(opos.x, opos.y + strip_h));
                    ImGui::PopID();
                    ImGui::PopID();
                }
            }
            i = end;
        } else {
            draw_queue_item(i, false, {}, {}, 0, true, visual_top_rows > 0);
            ++visual_top_rows;
            ++i;
        }
    }

    if (!list_mutated && active_preview && !active_preview->m_in_group && !top_slot_drawn) {
        draw_drop_preview_zone(*active_preview, true);
        top_slot_drawn = true;
    }

    // Свободное место под списком (в самом конце очереди — всегда вне любого плейлиста).
    if (!list_mutated && drag && !items.empty()) {
        const bool detach_end = !drag->m_is_group && drag->m_in_block;
        if (!is_noop_drop(items.size(), false, {})) {
            const float tail_h = std::max(row_h, ImGui::GetContentRegionAvail().y);
            const ImVec2 bpos = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##bottom_drop_tail", ImVec2(list_w, tail_h));
            if (ImGui::BeginDragDropTarget()) {
                drop_zone_hovered = true;
                const main_ui_state_t::queue_drop_preview_t tail_target{
                    .m_insert_before = items.size(),
                    .m_in_group = false,
                    .m_target_group_key = {},
                    .m_target_group_title = {},
                    .m_caption = detach_end ? "Вынесется из плейлиста — в самый конец очереди (отдельно)"
                                            : "Встанет последним — в конец очереди",
                };
                next_drop = tail_target;
                if (ImGui::AcceptDragDropPayload("PH_QUEUE_ITEM", k_accept_flags) ||
                    ImGui::AcceptDragDropPayload("PH_QUEUE_GROUP", k_accept_flags)) {
                    apply_drop(tail_target);
                }
                ImGui::EndDragDropTarget();
            }
            if (!top_slot_drawn) {
                const float hint_h = std::min(tail_h, subrow_h);
                const float inset_y = scaled(tok::space_hair);
                const ImVec2 hmin(bpos.x, bpos.y + inset_y);
                const ImVec2 hmax(bpos.x + list_w, bpos.y + hint_h - inset_y);
                ImDrawList* bdl = ImGui::GetWindowDrawList();
                bdl->AddRectFilled(hmin, hmax, color(p.m_elevated, 0.35f), scaled(tok::radius_md));
                draw_dashed_rect(bdl, hmin, hmax, color(p.m_text_dim, 0.35f), scaled(tok::line),
                                 scaled(tok::drop_dash), scaled(tok::drop_gap));
                const char* blabel = detach_end ? "Вынести из плейлиста в конец очереди (отдельно)" : "Поставить в конец очереди";
                push_role(text_role_t::meta);
                const float btw = text_w(blabel);
                bdl->AddText(ImVec2(std::max(hmin.x + scaled(tok::space_sm), std::floor(hmin.x + (list_w - btw) * 0.5f)),
                                    std::floor(bpos.y + (hint_h - ImGui::GetTextLineHeight()) * 0.5f)),
                             color(p.m_text_dim), blabel);
                ImGui::PopFont();
            }
        }
    }

    ImGui::EndChild();

    if (!drag || list_mutated) {
        state.m_queue_drop.reset();
    } else if (drop_zone_hovered) {
        state.m_queue_drop = std::move(next_drop);
    } else if (!ImGui::IsMouseHoveringRect(queue_area_min, list_max, false)) {
        state.m_queue_drop.reset();
    }
}

// Список результатов поиска или истории: кнопка «В конец очереди» (если хватает места) и меню.
template <typename extra_menu_t>
void draw_media_list(app_t& app, const char* list_id, const std::vector<media_item_t>& items, bool show_defer_btn,
                     extra_menu_t&& extra_menu) {
    const bool can_edit = app.room().can_edit_queue();
    const bool has_deferred = app.room().server_supports("deferred");
    const char* edit_reason = "Владелец комнаты не разрешил вам менять очередь";
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild(list_id, ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    const float width = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);
    const float row_h = scaled(tok::media_row_h);
    const bool show_add = width >= scaled(tok::sidebar_min) - scaled(tok::space_md) * 2;
    const int btn_count = 1 + (show_add ? (1 + (show_defer_btn && has_deferred ? 1 : 0)) : 0);
    const float actions_w = btn * static_cast<float>(btn_count) + scaled(tok::space_xs) * static_cast<float>(btn_count);
    const auto add_end = [&](const media_item_t& item) {
        app.add_items({item}, "end");
        app.notify("Добавлено в очередь", toast_level_t::success);
    };
    const auto add_next = [&](const media_item_t& item) {
        app.add_items({item}, "next");
        app.notify("Будет следующим", toast_level_t::success);
    };
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 row = ImGui::GetCursorScreenPos();
        if (i > 0) {
            row_divider(row, width);
        }
        ImGui::InvisibleButton("##row_hit", ImVec2(width - actions_w, row_h));
        const bool hovered = ImGui::IsItemHovered();
        ImGui::OpenPopupOnItemClick("##row_menu", ImGuiPopupFlags_MouseButtonRight);
        draw_media_row(app, item, row, width, actions_w, false, hovered);
        ImGui::SetCursorScreenPos(ImVec2(row.x + width - actions_w, std::floor(row.y + (row_h - btn) * 0.5f)));
        if (show_add) {
            if (icon_button("##add", icon_t::plus,
                            {.m_tooltip = "В конец очереди", .m_disabled_tooltip = edit_reason, .m_disabled = !can_edit})) {
                add_end(item);
            }
            ImGui::SameLine(0, scaled(tok::space_xs));
            if (show_defer_btn && has_deferred) {
                if (icon_button("##defer", icon_t::bookmark_plus,
                                {.m_tooltip = "На потом",
                                 .m_disabled_tooltip = edit_reason,
                                 .m_disabled = !can_edit || item.m_is_live})) {
                    app.defer_media_items({item});
                }
                ImGui::SameLine(0, scaled(tok::space_xs));
            }
        }
        if (menu_button("##row_menu", "Действия с видео")) {
            if (ImGui::MenuItem("В конец очереди", nullptr, false, can_edit)) {
                add_end(item);
            }
            if (ImGui::MenuItem("Следующим", nullptr, false, can_edit)) {
                add_next(item);
            }
            if (has_deferred && ImGui::MenuItem("На потом", nullptr, false, can_edit && !item.m_is_live)) {
                app.defer_media_items({item});
            }
            if (ImGui::MenuItem("Копировать ссылку", nullptr, false, item_link(app, item).has_value())) {
                copy_item_link(app, item);
            }
            if (const auto prog = app.watch_progress(item); prog && app.room().server_supports("watch_progress")) {
                const std::string forget_lbl = std::format("Забыть позицию {}", str::format_duration(prog->m_position));
                if (ImGui::MenuItem(forget_lbl.c_str(), nullptr, false, can_edit)) {
                    app.forget_watch_progress(item);
                }
            }
            extra_menu(item);
            ImGui::EndPopup();
        }
        ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + row_h));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::SetCursorScreenPos(ImVec2(row.x, row.y + row_h));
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
    const float width = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);
    float field_w = width - btn - scaled(tok::space_sm);
    if (searchable.size() > 1) {
        const float combo_w = scaled(tok::field_sm);
        field_w -= combo_w + scaled(tok::space_sm);
        ImGui::SetNextItemWidth(combo_w);
        if (begin_combo("##search_source", search.m_source.c_str())) {
            for (auto* source : searchable) {
                if (ImGui::Selectable(source->info().m_display_name.c_str(), source->info().m_id == search.m_source)) {
                    search.m_source = source->info().m_id;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0, scaled(tok::space_sm));
    } else {
        search.m_source = searchable.front()->info().m_id;
    }
    ImGui::SetNextItemWidth(field_w);
    const bool enter = ImGui::InputTextWithHint("##search", "Название или автор", state.m_search.data(), state.m_search.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine(0, scaled(tok::space_sm));
    if (search.m_busy) {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (btn - scaled(tok::spinner) * 2) * 0.5f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (btn - scaled(tok::spinner) * 2) * 0.5f);
        spinner("##searching", tok::spinner, color(palette().m_accent));
    } else if (icon_button("##do_search", icon_t::search, {.m_tooltip = "Искать (Enter)"}) || enter) {
        search.m_query = state.m_search.data();
        app.run_search();
    }
    if (!search.m_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().m_danger);
        ImGui::TextWrapped("%s", search.m_error.c_str());
        ImGui::PopStyleColor();
    } else if (!search.m_busy && search.m_results.empty() && !search.m_last_query.empty()) {
        text_dim("Ничего не найдено");
    } else if (search.m_last_query.empty() && search.m_results.empty()) {
        ImGui::PushTextWrapPos(0);
        text_meta("Найденное видео можно добавить в конец очереди или поставить следующим.");
        ImGui::PopTextWrapPos();
    }
    draw_media_list(app, "##search_list", search.m_results, true, [](const media_item_t&) {});
}

void draw_history_tab(app_t& app, main_ui_state_t& state) {
    const auto& entries = app.history();
    if (entries.empty()) {
        state.m_history_search[0] = '\0';
        ImGui::PushTextWrapPos(0);
        text_dim("Здесь появятся видео, которые включались в этой комнате при вас.");
        ImGui::PopTextWrapPos();
        return;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);
    const bool has_query = state.m_history_search[0] != '\0';
    ImGui::SetNextItemWidth(has_query ? width - btn - scaled(tok::space_sm) : width);
    ImGui::InputTextWithHint("##history_search", "Поиск по истории", state.m_history_search.data(),
                             state.m_history_search.size(), ImGuiInputTextFlags_EscapeClearsAll);
    if (has_query) {
        ImGui::SameLine(0, scaled(tok::space_sm));
        if (icon_button("##history_search_clear", icon_t::close, {.m_tooltip = "Очистить поиск"})) {
            state.m_history_search[0] = '\0';
        }
    }
    const std::string_view query = str::trim(state.m_history_search.data());
    const bool filtering = !query.empty();
    const std::vector<client::history_entry_t> filtered =
        filtering ? app.search_history(query) : std::vector<client::history_entry_t>{};
    const auto& shown = filtering ? filtered : entries;

    const std::string count_label =
        filtering ? std::format("{} из {} видео", shown.size(), entries.size()) : std::format("{} видео", entries.size());
    const float row_y = header_row_start(count_label);
    ImGui::SameLine(ImGui::GetCursorStartPos().x + width - btn);
    ImGui::SetCursorPosY(row_y);
    bool cleared = false;
    if (menu_button("##history_menu", "Действия с историей")) {
        if (ImGui::MenuItem("Очистить историю")) {
            cleared = true;
        }
        ImGui::EndPopup();
    }
    if (cleared) {
        state.m_history_search[0] = '\0';
        app.clear_history();
        return;
    }
    if (shown.empty()) {
        ImGui::PushTextWrapPos(0);
        text_dim("Ничего не найдено");
        ImGui::PopTextWrapPos();
        return;
    }
    // Копия: действия меняют историю во время обхода.
    std::vector<media_item_t> snapshot;
    snapshot.reserve(shown.size());
    for (const auto& e : shown) {
        snapshot.push_back(e.m_item);
    }
    draw_media_list(app, "##history_list", snapshot, false, [&app](const media_item_t& item) {
        ImGui::Separator();
        if (ImGui::MenuItem("Убрать из истории")) {
            app.forget_history_item(item);
        }
    });
}

void draw_claim_dialog(main_ui_state_t& state, client::room_client_t& room) {
    if (state.m_claim_open) {
        ImGui::OpenPopup("Стать владельцем");
        state.m_claim_open = false;
    }
    if (!begin_dialog("Стать владельцем", tok::dialog_small_w)) {
        return;
    }
    if (dialog_header("Стать владельцем")) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::PushTextWrapPos(0);
    text_dim("Введите ключ владельца, который задал владелец комнаты.");
    ImGui::PopTextWrapPos();
    ImGui::SetNextItemWidth(-1);
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
    }
    const bool enter = ImGui::InputText("##claim_key", state.m_claim_key.data(), state.m_claim_key.size(),
                                        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    const float bw = scaled(tok::button_w);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - bw * 2 - scaled(tok::space_sm));
    if (ImGui::Button("Отмена", ImVec2(bw, 0))) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine(0, scaled(tok::space_sm));
    if (accent_button("Подтвердить", ImVec2(bw, 0), state.m_claim_key[0] != '\0') || (enter && state.m_claim_key[0] != '\0')) {
        room.claim_owner(state.m_claim_key.data());
        state.m_claim_key[0] = '\0';
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void draw_companion_dialog(app_t& app, main_ui_state_t& state) {
    auto& room = app.room();
    if (state.m_companion_open) {
        ImGui::OpenPopup("Расширение браузера");
        state.m_companion_open = false;
    }
    if (!begin_dialog("Расширение браузера", tok::dialog_small_w)) {
        return;
    }
    if (dialog_header("Расширение браузера")) {
        ImGui::CloseCurrentPopup();
    }
    const auto& code = room.companion_code();
    ImGui::PushTextWrapPos(0);
    text_dim("В настройках PshonHub Companion вставьте ссылку или введите адрес сервера и код. Расширение "
             "получит ваши права в этой комнате и будет работать без запущенного приложения.");
    ImGui::PopTextWrapPos();
    if (code.m_code.empty()) {
        text_meta("Получение кода…");
    } else if (code.m_expires_us <= time::steady_us()) {
        text_meta("Срок действия кода истёк — получите новый.");
    } else {
        ImGui::PushFont(fonts().m_semibold, tok::font_code);
        ImGui::TextUnformatted(code.m_code.c_str());
        ImGui::PopFont();
        text_meta(std::format("Сервер: {}", room.server_label()));
        text_meta("Код действует 5 минут и только один раз.");
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    const float gap = scaled(tok::space_sm);
    const float avail = ImGui::GetContentRegionAvail().x;
    const bool has_code = !code.m_code.empty() && code.m_expires_us > time::steady_us();
    const float new_w = button_w("Новый код");
    const float code_w = button_w("Скопировать код");
    const float link_w = button_w("Скопировать ссылку");
    // В один ряд, если помещаются; иначе вспомогательные действия парой, главное — во всю ширину под ними.
    const bool one_row = new_w + code_w + link_w + gap * 2 <= avail;
    const float half = std::floor((avail - gap) * 0.5f);
    if (ImGui::Button("Новый код", ImVec2(one_row ? new_w : half, 0))) {
        room.request_companion_code();
    }
    ImGui::SameLine(one_row ? ImGui::GetCursorStartPos().x + avail - code_w - link_w - gap : 0.0f, one_row ? -1.0f : gap);
    ImGui::BeginDisabled(!has_code);
    if (ImGui::Button("Скопировать код", ImVec2(one_row ? code_w : avail - half - gap, 0))) {
        ImGui::SetClipboardText(code.m_code.c_str());
        app.notify("Код скопирован", toast_level_t::success);
    }
    ImGui::EndDisabled();
    if (one_row) {
        ImGui::SameLine(0, gap);
    }
    if (accent_button("Скопировать ссылку", ImVec2(one_row ? link_w : avail, 0), has_code)) {
        ImGui::SetClipboardText(client::make_companion_link(room.server_label(), code.m_code).c_str());
        app.notify("Ссылка скопирована", toast_level_t::success);
    }
    ImGui::EndPopup();
}

void draw_members_tab(app_t& app, main_ui_state_t& state) {
    auto& room = app.room();
    const palette_t& p = palette();
    const bool owner = room.is_owner();
    const auto& settings = room.room().m_settings;
    const float width = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);

    // Сводка и действия комнаты.
    const float row_y = header_row_start(std::format("Участники · {}", room.room().m_members.size()));
    ImGui::SameLine(ImGui::GetCursorStartPos().x + width - btn);
    ImGui::SetCursorPosY(row_y);
    if (menu_button("##room_menu", "Действия комнаты")) {
        if (owner && ImGui::MenuItem("Настройки комнаты…")) {
            state.m_room_settings_open = true;
        }
        if (!owner && settings.m_has_owner_key && ImGui::MenuItem("Стать владельцем…")) {
            state.m_claim_open = true;
            state.m_claim_key[0] = '\0';
        }
        if (room.server_supports("reload")) {
            if (ImGui::MenuItem("Перезагрузить видео у всех", nullptr, false, room.can_control() && room.current_item())) {
                room.reload_all();
            }
            ImGui::SetItemTooltip("Если у кого-то пропал звук или видео: все участники заново получают поток и "
                                  "продолжают вместе с этого места");
        }
        if (room.server_supports("companion") && !room.is_local() && ImGui::MenuItem("Подключить расширение браузера…")) {
            room.request_companion_code();
            state.m_companion_open = true;
        }
        if (!owner && !settings.m_has_owner_key && !room.server_supports("reload") &&
            (!room.server_supports("companion") || room.is_local())) {
            ImGui::TextDisabled("Действий нет");
        }
        ImGui::EndPopup();
    }
    ImGui::PushTextWrapPos(0);
    text_meta(std::format("{} · {} · {}", settings.m_visibility == visibility_t::public_room ? "Публичная" : "Приватная",
                          settings.m_buffering_policy == buffering_policy_t::pause_all ? "ждать отстающих" : "не ждать",
                          settings.m_default_perms.m_control ? "управляют все" : "управляет владелец"));
    ImGui::PopTextWrapPos();
    draw_claim_dialog(state, room);
    draw_companion_dialog(app, state);

    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    const float dot = scaled(tok::dot_r) * 2;
    const float text_x = dot + scaled(tok::space_sm);
    bool first = true;
    for (const auto& member : room.room().m_members) {
        ImGui::PushID(member.m_id.c_str());
        const ImVec2 row = ImGui::GetCursorScreenPos();
        if (!first) {
            row_divider(row, width);
            ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        }
        first = false;
        const float top = ImGui::GetCursorPosY();
        const float x0 = ImGui::GetCursorPosX();
        const auto* status = room.status_of(member.m_id);
        const member_state_t ms = status ? status->m_state : member_state_t::idle;
        const bool menu = owner && member.m_id != room.member_id();
        const float text_max = width - text_x - (menu ? btn + scaled(tok::space_xs) : 0.0f);
        // Имя: точка состояния, корона владельца, полужирное «вы».
        push_role(member.m_id == room.member_id() ? text_role_t::body_strong : text_role_t::body);
        const float line_h = ImGui::GetTextLineHeight();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 line = ImGui::GetCursorScreenPos();
        dl->AddCircleFilled(ImVec2(line.x + dot * 0.5f, line.y + line_h * 0.5f), scaled(tok::dot_r),
                            member.m_connected ? state_color(ms) : color(p.m_text_dim), 12);
        ImGui::SetCursorPosX(x0 + text_x);
        float name_max = text_max;
        if (member.m_role == role_t::owner) {
            const float icon = scaled(tok::icon_sm);
            draw_icon(dl, icon_t::crown, ImVec2(line.x + text_x, std::floor(line.y + (line_h - icon) * 0.5f)), icon, color(p.m_warning));
            ImGui::SetCursorPosX(x0 + text_x + icon + scaled(tok::space_xs));
            name_max -= icon + scaled(tok::space_xs);
        }
        text_ellipsis(member.m_id == room.member_id() ? member.m_name + " (вы)" : member.m_name, name_max);
        if (member.m_role == role_t::owner) {
            ImGui::SetItemTooltip("Владелец комнаты");
        }
        ImGui::PopFont();

        std::string meta = member.m_companion ? "расширение браузера"
                           : !member.m_connected      ? "нет связи"
                           : status && status->m_away ? "смотрит эфиры у себя"
                                                      : state_label(ms);
        if (status && member.m_connected && status->m_rtt_ms > 0) {
            meta += std::format(" · {} мс", status->m_rtt_ms);
        }
        const bool on_current = status && status->m_item_id == room.room().m_playback.m_timeline.m_item_id;
        const bool lagging = member.m_connected && on_current && std::abs(status->m_drift) >= k_lag_visible_s &&
                             (ms == member_state_t::playing || ms == member_state_t::buffering);
        if (!lagging && status && member.m_connected && ms == member_state_t::playing && std::abs(status->m_drift) > 0.0005) {
            meta += std::format(" · Δ{:+.0f} мс", status->m_drift * 1000);
        }
        ImGui::SetCursorPosX(x0 + text_x);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_hair));
        push_role(text_role_t::meta);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_max);
        // Строки метаданных одного участника — плотной группой.
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, scaled(tok::space_hair)));
        text_dim(meta);
        if (lagging) {
            ImGui::SameLine(0, 0);
            ImGui::TextColored(p.m_warning, "%s",
                               std::format(" · {} на {:.1f} с", status->m_drift < 0 ? "отстаёт" : "впереди", std::abs(status->m_drift))
                                   .c_str());
        }
        // Версия программы и причина ошибки — чтобы владелец сразу видел, у кого проблема.
        const client_version_t version = client_version(member.m_client);
        if (version.m_outdated) {
            ImGui::SetCursorPosX(x0 + text_x);
            ImGui::TextColored(p.m_warning, "%s", std::format("версия {} — нужно обновить", version.m_label).c_str());
            ImGui::SetItemTooltip("Старые версии хуже работают с YouTube (например, пропадает звук). "
                                  "Обновление: Настройки → Обновления.");
        } else if (!version.m_label.empty()) {
            ImGui::SetCursorPosX(x0 + text_x);
            text_dim("версия " + version.m_label);
        }
        if (member.m_connected && ms == member_state_t::error && status && !status->m_error.empty()) {
            ImGui::SetCursorPosX(x0 + text_x);
            ImGui::TextColored(p.m_danger, "%s", status->m_error.c_str());
        }
        ImGui::PopStyleVar();
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        const float bottom = ImGui::GetCursorPosY();
        if (menu) {
            ImGui::SetCursorPos(ImVec2(x0 + width - btn, top + std::max(0.0f, (bottom - top - ImGui::GetStyle().ItemSpacing.y - btn) * 0.5f)));
            if (menu_button("##member_menu", "Права и действия")) {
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
            ImGui::SetCursorPosY(std::max(bottom, ImGui::GetCursorPosY()));
        }
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), bottom) + scaled(tok::space_xs));
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0, 0)); // фиксирует границу содержимого после SetCursorPosY
}

// Строка формы: подпись в колонке слева, элемент управления — до правого края.
void label_cell(const char* text) {
    const float y = ImGui::GetCursorPosY();
    push_role(text_role_t::meta);
    ImGui::SetCursorPosY(y + (ImGui::GetFrameHeight() - ImGui::GetTextLineHeight()) * 0.5f);
    text_dim(text);
    ImGui::PopFont();
    ImGui::SameLine(ImGui::GetCursorStartPos().x + scaled(tok::label_w));
    ImGui::SetCursorPosY(y);
    ImGui::SetNextItemWidth(-1);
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

    section_title("Фон комнаты");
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
        text_meta(std::format("{} · {}×{}", draft.m_origin.empty() ? std::string("изображение") : draft.m_origin, draft.m_width,
                              draft.m_height));
    }

    // Источник изображения.
    ImGui::BeginDisabled(upload.m_busy);
    const float file_w = button_w("Выбрать файл…");
    const float url_btn_w = button_w("По ссылке");
    if (ImGui::Button("Выбрать файл…", ImVec2(file_w, 0))) {
        requests.m_open_background_file = true;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - url_btn_w - ImGui::GetStyle().ItemSpacing.x);
    const bool url_enter = ImGui::InputTextWithHint("##bg_url", "https://…/image.jpg", state.m_bg_url.data(), state.m_bg_url.size(),
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("По ссылке", ImVec2(url_btn_w, 0)) || url_enter) {
        app.upload_background_url(state.m_bg_url.data());
    }
    ImGui::EndDisabled();
    if (upload.m_busy) {
        spinner("##bg_spin", tok::spinner, color(p.m_accent));
        ImGui::SameLine();
        text_meta("Загрузка и проверка изображения…");
    } else if (!upload.m_error.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(p.m_danger, "%s", upload.m_error.c_str());
        ImGui::PopTextWrapPos();
    }
    text_meta("PNG, JPEG или WebP, до 10 МБ и 8192 px по стороне");

    // Параметры отображения — меняют только предпросмотр до применения.
    const bool has_image = draft.m_kind == background_kind_t::image;
    ImGui::BeginDisabled(!has_image);
    float dim = static_cast<float>(draft.m_dim * 100.0);
    label_cell("Затемнение");
    if (ImGui::SliderFloat("##bg_dim", &dim, 0.0f, static_cast<float>(limits::k_max_dim * 100.0), "%.0f%%")) {
        draft.m_dim = dim / 100.0;
    }
    float blur = static_cast<float>(draft.m_blur * 100.0);
    label_cell("Размытие");
    if (ImGui::SliderFloat("##bg_blur", &blur, 0.0f, 100.0f, "%.0f%%")) {
        draft.m_blur = blur / 100.0;
    }
    static constexpr std::pair<background_fit_t, const char*> k_fits[] = {
        {background_fit_t::cover, "Заполнить"}, {background_fit_t::contain, "Вписать"}, {background_fit_t::stretch, "Растянуть"}};
    label_cell("Размещение");
    {
        // Переключатели компактнее поля (круг 22 вместо 36) и по центру строки высотой с поле;
        // y задаётся явно, иначе SameLine сдвигает следующие по базовой линии подписи.
        const float row_y = ImGui::GetCursorPosY();
        const float frame_h = ImGui::GetFrameHeight();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, scaled(tok::space_xs)));
        const float radio_y = row_y + (frame_h - ImGui::GetFrameHeight()) * 0.5f;
        for (const auto& [fit, label] : k_fits) {
            ImGui::SetCursorPosY(radio_y);
            if (ImGui::RadioButton(label, draft.m_fit == fit)) {
                draft.m_fit = fit;
            }
            ImGui::SameLine(0, scaled(tok::space_lg));
        }
        ImGui::PopStyleVar();
        ImGui::NewLine();
        ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), row_y + frame_h + ImGui::GetStyle().ItemSpacing.y));
    }
    ImGui::BeginDisabled(draft.m_fit == background_fit_t::stretch);
    float pos_x = static_cast<float>(draft.m_pos_x * 100.0);
    float pos_y = static_cast<float>(draft.m_pos_y * 100.0);
    label_cell("По горизонтали");
    if (ImGui::SliderFloat("##bg_pos_x", &pos_x, 0.0f, 100.0f, "%.0f%%")) {
        draft.m_pos_x = pos_x / 100.0;
    }
    label_cell("По вертикали");
    if (ImGui::SliderFloat("##bg_pos_y", &pos_y, 0.0f, 100.0f, "%.0f%%")) {
        draft.m_pos_y = pos_y / 100.0;
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    const bool changed = draft != app.room().room().m_settings.m_background;
    const float apply_w = button_w("Применить фон");
    const float remove_w = button_w("Убрать фон");
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - apply_w - remove_w - ImGui::GetStyle().ItemSpacing.x);
    ImGui::BeginDisabled(!has_image);
    if (ImGui::Button("Убрать фон", ImVec2(remove_w, 0))) {
        draft = background_t{};
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (accent_button("Применить фон", ImVec2(apply_w, 0), changed && !upload.m_busy)) {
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
    if (!begin_dialog("Настройки комнаты", tok::dialog_room_w)) {
        state.m_bg_draft.reset(); // диалог закрыт — предпросмотр сбрасывается к фону комнаты
        return;
    }
    if (!state.m_bg_draft) {
        state.m_bg_draft = s.m_background;
    }
    const bool close = dialog_header("Настройки комнаты");
    // Содержимое прокручивается, заголовок остаётся на месте.
    {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const float max_h = vp->WorkSize.y - scaled(tok::dialog_margin) * 2 - ImGui::GetCursorPosY() - ImGui::GetStyle().WindowPadding.y;
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, std::max(ImGui::GetFrameHeight() * 3, max_h)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##rs_body", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_None);
        ImGui::PopStyleVar();
    }
    const bool local = room.is_local();
    section_title("Комната");
    if (!local) {
        field_label("Название");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##rs_name", state.m_room_settings_name.data(), state.m_room_settings_name.size());
        bool is_public = s.m_visibility == visibility_t::public_room;
        if (toggle_row("##rs_public", "Публичная комната (видна в списке)", &is_public)) {
            room.update_settings({{"visibility", is_public ? "public" : "private"}});
        }
        bool pause_all = s.m_buffering_policy == buffering_policy_t::pause_all;
        if (toggle_row("##rs_pause_all", "Ставить всех на паузу при буферизации участника", &pause_all)) {
            room.update_settings({{"buffering", pause_all ? "pause_all" : "continue"}});
        }
    }
    bool auto_advance = s.m_auto_advance;
    if (toggle_row("##rs_auto", "Автоматически включать следующее", &auto_advance)) {
        room.update_settings({{"auto_advance", auto_advance}});
    }
    if (room.server_supports("skip_sponsors")) {
        bool skip = s.m_skip_sponsors;
        if (toggle_row("##rs_skip", "Пропускать рекламные вставки (SponsorBlock)", &skip)) {
            room.update_settings({{"skip_sponsors", skip}});
        }
        ImGui::SetItemTooltip("Для YouTube: рекламу, самопиар и просьбы подписаться, отмеченные зрителями на sponsor.ajay.app.\n"
                              "Сервису уходят только 4 символа хеша id видео. Перематывает один участник с правом управления.");
    }
    if (!local) {
        bool everyone = s.m_default_perms.m_control;
        if (toggle_row("##rs_everyone", "Новые участники могут управлять", &everyone)) {
            room.update_settings({{"default_perms", {{"control", everyone}, {"queue", everyone}}}});
        }
        field_label(s.m_has_password ? "Новый пароль (пусто — снять пароль)" : "Пароль (пусто — без пароля)");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##rs_password", state.m_room_settings_password.data(), state.m_room_settings_password.size(),
                         ImGuiInputTextFlags_Password);
        const float save_w = button_w("Сохранить название и пароль");
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - save_w);
        if (ImGui::Button("Сохранить название и пароль", ImVec2(save_w, 0))) {
            room.update_settings({{"name", std::string(state.m_room_settings_name.data())},
                                  {"password", std::string(state.m_room_settings_password.data())}});
        }
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Ключ владельца");
    ImGui::PushTextWrapPos(0);
    text_meta(s.m_has_owner_key ? "Ключ задан. Введя его на любом компьютере (участники → «Стать владельцем»), вы "
                                  "снова станете владельцем. Новый ключ заменит прежний."
                                : "Позволяет стать владельцем этой комнаты с любого компьютера. На сервере хранится "
                                  "только хеш ключа.");
    ImGui::PopTextWrapPos();
    const float key_save_w = button_w("Сохранить ключ");
    const float key_remove_w = s.m_has_owner_key ? button_w("Убрать ключ") + ImGui::GetStyle().ItemSpacing.x : 0.0f;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - key_save_w - key_remove_w - ImGui::GetStyle().ItemSpacing.x);
    ImGui::InputTextWithHint("##owner_key", "новый ключ", state.m_owner_key.data(), state.m_owner_key.size(),
                             ImGuiInputTextFlags_Password);
    ImGui::SameLine();
    ImGui::BeginDisabled(state.m_owner_key[0] == '\0');
    if (ImGui::Button("Сохранить ключ", ImVec2(key_save_w, 0))) {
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
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    draw_background_section(app, state, requests);
    ImGui::EndChild();
    if (close) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// Вкладка «Чат»: лента сообщений прямого эфира (только чтение).
void draw_chat_tab(app_t& app, main_ui_state_t& state) {
    const palette_t& p = palette();
    const auto& chat = app.chat();
    const float width = ImGui::GetContentRegionAvail().x;
    const auto chat_state = chat.state();

    if (chat_state == client::chat_view_state_t::connecting) {
        ImGui::PushTextWrapPos(0);
        text_meta(chat.state_text().empty() ? "Подключение к чату…" : chat.state_text());
        ImGui::PopTextWrapPos();
    } else if (chat_state == client::chat_view_state_t::failed) {
        ImGui::PushTextWrapPos(0);
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_warning);
        ImGui::TextUnformatted(chat.state_text().empty() ? "Чат недоступен" : chat.state_text().c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
    } else if (chat_state == client::chat_view_state_t::ended) {
        text_meta(chat.state_text().empty() ? "Эфир завершён" : chat.state_text());
    }

    push_role(text_role_t::meta);
    const float footer_text_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    const float footer_h = footer_text_h + scaled(tok::space_sm);

    const uint64_t rev = chat.revision();
    const int64_t now_ms = time::steady_ms();
    const size_t vis = chat.visible_count(now_ms);
    const bool has_unread =
        !state.m_chat_follow && (rev != state.m_chat_seen_revision || vis != state.m_chat_seen_visible);
    const float unread_h = has_unread ? scaled(tok::control_h) + scaled(tok::space_sm) : 0.0f;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const float list_h = std::max(1.0f, ImGui::GetContentRegionAvail().y - footer_h - unread_h);
    ImGui::BeginChild("##chat_list", ImVec2(0, list_h), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();

    if (ImGui::GetScrollMaxY() > 0.0f) {
        if (ImGui::GetScrollY() < ImGui::GetScrollMaxY() - 2.0f) {
            state.m_chat_follow = false;
        } else {
            state.m_chat_follow = true;
        }
    }

    const auto& entries = chat.entries();
    const size_t clamped_vis = std::min(vis, entries.size());
    constexpr size_t k_max_visible_rows = 300;
    const size_t start = clamped_vis > k_max_visible_rows ? clamped_vis - k_max_visible_rows : 0;

    if (clamped_vis == 0 && chat_state == client::chat_view_state_t::connected) {
        const std::string_view empty_label = "Сообщений пока нет";
        push_role(text_role_t::meta);
        const ImVec2 sz = ImGui::CalcTextSize(empty_label.data(), empty_label.data() + empty_label.size());
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        ImGui::SetCursorPos(ImVec2(std::max(0.0f, (avail.x - sz.x) * 0.5f), std::max(0.0f, (avail.y - sz.y) * 0.5f)));
        text_dim(empty_label);
        ImGui::PopFont();
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float list_w = ImGui::GetContentRegionAvail().x;
    const float badge_sz = scaled(tok::chat_badge);
    const float msg_gap = scaled(tok::space_xs);

    for (size_t i = start; i < clamped_vis; ++i) {
        const auto& entry = entries[i];
        ImGui::PushID(static_cast<int>(entry.m_seq));
        if (entry.m_deleted) {
            text_meta("сообщение удалено");
            ImGui::Dummy(ImVec2(0, msg_gap));
            ImGui::PopID();
            continue;
        }
        const auto& msg = entry.m_message;
        const bool hl = msg.m_highlight;
        const float pad = hl ? scaled(tok::space_sm) : 0.0f;
        ImDrawListSplitter split;
        ImVec2 card_min{};
        if (hl) {
            split.Split(dl, 2);
            split.SetCurrentChannel(dl, 1);
            card_min = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(card_min.x + pad, card_min.y + pad));
            ImGui::BeginGroup();
        }

        const float inner_w = std::max(1.0f, list_w - pad * 2.0f);
        const float wrap_local_x = ImGui::GetCursorPosX() + inner_w;
        const float wrap_right = ImGui::GetCursorScreenPos().x + inner_w;

        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        if (hl && !msg.m_highlight_label.empty()) {
            ImGui::PushTextWrapPos(wrap_local_x);
            text_meta(msg.m_highlight_label);
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, scaled(tok::space_hair)));
        }

        const float line_h = ImGui::GetTextLineHeight();
        int shown_badges = 0;
        for (const auto b : msg.m_badges) {
            if (shown_badges >= 2) {
                break;
            }
            std::optional<icon_t> icon;
            ImU32 col = 0;
            switch (b) {
            case media::chat_badge_t::broadcaster:
                icon = icon_t::live;
                col = color(p.m_danger);
                break;
            case media::chat_badge_t::moderator:
                icon = icon_t::shield;
                col = color(p.m_success);
                break;
            case media::chat_badge_t::vip:
            case media::chat_badge_t::founder:
                icon = icon_t::star;
                col = color(p.m_warning);
                break;
            case media::chat_badge_t::subscriber:
            case media::chat_badge_t::member:
                icon = icon_t::star;
                col = color(p.m_text_dim);
                break;
            case media::chat_badge_t::verified: break;
            }
            if (!icon) {
                continue;
            }
            const ImVec2 ipos = ImGui::GetCursorScreenPos();
            draw_icon(dl, *icon, ImVec2(ipos.x, ipos.y + (line_h - badge_sz) * 0.5f), badge_sz, col);
            ImGui::Dummy(ImVec2(badge_sz, line_h));
            ImGui::SameLine(0, scaled(tok::space_xs));
            ++shown_badges;
        }

        push_role(text_role_t::body_strong);
        const ImVec4 author_col = msg.m_color ? readable_name_color(*msg.m_color, p) : p.m_text;
        ImGui::PushStyleColor(ImGuiCol_Text, author_col);
        const std::string prefix = msg.m_text.empty() ? msg.m_author : msg.m_author + ": ";
        ImGui::TextUnformatted(prefix.c_str(), prefix.c_str() + prefix.size());
        ImGui::PopStyleColor();
        ImGui::PopFont();

        if (!msg.m_text.empty()) {
            const float after_author_x = ImGui::GetItemRectMax().x;
            const float first_line_w = std::max(0.0f, wrap_right - after_author_x);
            const char* begin = msg.m_text.data();
            const char* end = begin + msg.m_text.size();
            const char* cut =
                first_line_w > 0.0f
                    ? ImGui::GetFont()->CalcWordWrapPosition(ImGui::GetFontSize(), begin, end, first_line_w)
                    : begin;
            if (cut > begin) {
                ImGui::SameLine(0, 0);
                ImGui::TextUnformatted(begin, cut);
                while (cut < end && *cut == ' ') {
                    ++cut;
                }
            }
            if (cut < end) {
                ImGui::PushTextWrapPos(wrap_local_x);
                ImGui::TextUnformatted(cut, end);
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::PopStyleVar();

        if (hl) {
            ImGui::EndGroup();
            const ImVec2 card_max(card_min.x + list_w, ImGui::GetItemRectMax().y + pad);
            split.SetCurrentChannel(dl, 0);
            dl->AddRectFilled(card_min, card_max, color(p.m_elevated), scaled(tok::radius_sm));
            split.Merge(dl);
            ImGui::SetCursorScreenPos(ImVec2(card_min.x, card_max.y));
        }
        ImGui::Dummy(ImVec2(0, msg_gap));
        ImGui::PopID();
    }

    if (state.m_chat_follow &&
        (ImGui::IsWindowAppearing() || rev != state.m_chat_seen_revision || vis != state.m_chat_seen_visible)) {
        ImGui::SetScrollHereY(1.0f);
        state.m_chat_seen_revision = rev;
        state.m_chat_seen_visible = vis;
    }
    ImGui::EndChild();

    if (has_unread) {
        const icon_text_button_options_t btn_opts{.m_icon = icon_t::chevron_down};
        const float bw = icon_text_button_width("Новые сообщения", btn_opts);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (width - bw) * 0.5f));
        if (icon_text_button("##chat_new", "Новые сообщения", btn_opts)) {
            state.m_chat_follow = true;
            state.m_chat_seen_revision = 0;
        }
    }

    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    const std::string_view provider = chat.provider_name();
    text_meta(provider.empty() ? std::string("Только чтение") : std::format("Только чтение · {}", provider));
}

struct tab_def_t {
    sidebar_tab_t m_tab;
    icon_t m_icon;
    const char* m_label;
    std::string m_tooltip;
};

// Вкладки панели: иконка 20 и подпись 12. На широкой панели подписаны все вкладки, на узкой —
// только активная (если её подпись не помещается в ячейку — строкой под рядом); остальные — по
// подсказкам.
void draw_tab_strip(app_t& app, main_ui_state_t& state, float width) {
    const palette_t& p = palette();
    std::vector<tab_def_t> tabs = {
        {sidebar_tab_t::queue, icon_t::queue, "Очередь", "Очередь"},
        {sidebar_tab_t::search, icon_t::search, "Поиск", "Поиск видео"},
        {sidebar_tab_t::history, icon_t::history, "История", "История просмотра"},
        {sidebar_tab_t::members, icon_t::users, "Участники", std::format("Участники · {}", app.room().room().m_members.size())},
    };
    if (app.chat().active()) {
        const auto cst = app.chat().state();
        std::string tip = "Чат эфира";
        if (cst == client::chat_view_state_t::failed) {
            tip = "Чат эфира · недоступен";
        } else if (cst == client::chat_view_state_t::ended) {
            tip = "Чат эфира · эфир завершён";
        }
        tabs.push_back({sidebar_tab_t::chat, icon_t::chat, "Чат", std::move(tip)});
    }
    const float pad_x = scaled(tok::space_sm);
    const float pad_y = scaled(tok::space_sm);
    const float gap = scaled(tok::space_hair);
    const float n = static_cast<float>(tabs.size());
    const float avail = width - pad_x * 2 - gap * (n - 1);
    const float tab_h = scaled(tok::tab_h);
    const float icon = scaled(tok::icon);
    const float inner = scaled(tok::space_xs) * 2;
    // Ширина подписи: активная полужирная, остальные обычные (как в макете).
    std::vector<float> label_w(tabs.size());
    float needed = 0;
    for (size_t i = 0; i < tabs.size(); ++i) {
        push_role(tabs[i].m_tab == state.m_tab ? text_role_t::tab_strong : text_role_t::tab);
        label_w[i] = text_w(tabs[i].m_label);
        ImGui::PopFont();
        needed += std::max(label_w[i], icon) + inner;
    }
    push_role(text_role_t::tab_strong);
    const float label_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    // Широкая раскладка: ячейки по содержимому плюс поровну свободного места, подписаны все.
    // Иначе ячейки равные, подписана только активная (если помещается).
    const bool all_labels = needed <= avail;
    const float uniform = std::floor(avail / n);
    std::vector<float> cells(tabs.size(), uniform);
    bool active_in_cell = true;
    for (size_t i = 0; i < tabs.size(); ++i) {
        if (all_labels) {
            cells[i] = std::floor(std::max(label_w[i], icon) + inner + (avail - needed) / n);
        } else if (tabs[i].m_tab == state.m_tab) {
            active_in_cell = label_w[i] + inner <= uniform;
        }
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    float x = origin.x + pad_x;
    for (size_t i = 0; i < tabs.size(); ++i) {
        const auto& t = tabs[i];
        ImGui::PushID(static_cast<int>(i));
        const bool selected = state.m_tab == t.m_tab;
        const bool labeled = all_labels || (selected && active_in_cell);
        const float cell = cells[i];
        const ImVec2 min(x, origin.y + pad_y);
        const ImVec2 max(min.x + cell, min.y + tab_h);
        x += cell + gap;
        ImGui::SetCursorScreenPos(min);
        if (ImGui::InvisibleButton("##tab", ImVec2(cell, tab_h))) {
            state.m_tab = t.m_tab;
        }
        const bool hovered = ImGui::IsItemHovered();
        if (hovered && !selected) {
            dl->AddRectFilled(min, max, color(p.m_elevated), scaled(tok::radius_sm));
        }
        const ImU32 fg = color(selected || hovered ? p.m_text : p.m_text_dim);
        const float content_h = labeled ? icon + gap + label_h : icon;
        const float y = std::floor(min.y + (tab_h - content_h) * 0.5f);
        draw_icon(dl, t.m_icon, ImVec2(std::floor(min.x + (cell - icon) * 0.5f), y), icon, fg);
        if (labeled) {
            push_role(selected ? text_role_t::tab_strong : text_role_t::tab);
            const float lw = text_w(t.m_label);
            dl->AddText(ImVec2(std::floor(min.x + (cell - lw) * 0.5f), y + icon + gap), fg, t.m_label);
            ImGui::PopFont();
        }
        if (selected) {
            const float inset = scaled(tok::space_xs);
            dl->AddRectFilled(ImVec2(min.x + inset, max.y - scaled(tok::marker)), ImVec2(max.x - inset, max.y), color(p.m_accent),
                              scaled(tok::marker) * 0.5f);
        }
        focus_ring(min, max, scaled(tok::radius_sm));
        if (hovered && (!labeled || !t.m_tooltip.empty())) {
            ImGui::SetTooltip("%s", t.m_tooltip.c_str());
        }
        ImGui::PopID();
    }
    float bottom = origin.y + pad_y + tab_h + pad_y;
    // Подпись активной вкладки, которая не поместилась в ячейку, — целиком под рядом.
    if (!all_labels && !active_in_cell) {
        for (const auto& t : tabs) {
            if (t.m_tab == state.m_tab) {
                push_role(text_role_t::tab_strong);
                dl->AddText(ImVec2(origin.x + pad_x, bottom - scaled(tok::space_xs)), color(p.m_text), t.m_label);
                bottom += ImGui::GetTextLineHeight() + scaled(tok::space_xs);
                ImGui::PopFont();
            }
        }
    }
    dl->AddRectFilled(ImVec2(origin.x, bottom), ImVec2(origin.x + width, bottom + scaled(tok::line)), color(p.m_border));
    ImGui::SetCursorScreenPos(ImVec2(origin.x, bottom + scaled(tok::line)));
}

void draw_sidebar(app_t& app, main_ui_state_t& state, window_requests_t& requests, ImVec2 size) {
    if (state.m_tab == sidebar_tab_t::chat && !app.chat().active()) {
        state.m_tab = sidebar_tab_t::queue;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##sidebar", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    draw_tab_strip(app, state, size.x);
    const float pad = scaled(tok::space_md);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    // Очередь, поиск, история и чат прокручивают свои списки; участники — всю область.
    const bool own_list = state.m_tab == sidebar_tab_t::queue || state.m_tab == sidebar_tab_t::search ||
                          state.m_tab == sidebar_tab_t::history || state.m_tab == sidebar_tab_t::chat;
    ImGui::BeginChild("##sidebar_body", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoBackground | (own_list ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse : 0));
    ImGui::PopStyleVar();
    switch (state.m_tab) {
    case sidebar_tab_t::queue: draw_queue_tab(app, state, requests); break;
    case sidebar_tab_t::search: draw_search_tab(app, state); break;
    case sidebar_tab_t::history: draw_history_tab(app, state); break;
    case sidebar_tab_t::members: draw_members_tab(app, state); break;
    case sidebar_tab_t::chat: draw_chat_tab(app, state); break;
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

// Строка технических метрик — только в режиме диагностики.
void draw_status_bar(app_t& app) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 wpos = ImGui::GetWindowPos();
    const float h = scaled(tok::statusbar_h);
    if (backdrop_active()) {
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(wpos.x, pos.y), ImVec2(wpos.x + ImGui::GetWindowWidth(), pos.y + h),
                                                  color(panel_color()));
    }
    const auto& st = app.player().status();
    const auto& d = app.playback().diagnostics();
    std::string text;
    if (app.room().current_item() && st.m_has_media) {
        text = std::format("Синхронизация Δ {:+.0f} мс{} · кэш {:.0f} с · декодер {}", d.m_drift * 1000.0,
                           d.m_correcting ? std::format(" (скорость {:.3f})", d.m_rate) : std::string(), st.m_cache_seconds,
                           st.m_hwdec.empty() || st.m_hwdec == "no" ? "программный" : st.m_hwdec);
    } else {
        text = "Готово";
    }
    if (app.bridge_running()) {
        text += " · прокси SOCKS5";
    }
    push_role(text_role_t::meta);
    ImGui::SetCursorScreenPos(ImVec2(wpos.x + scaled(tok::space_lg), pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f));
    text_dim(text);
    ImGui::PopFont();
}

void run_toast_action(app_t& app, main_ui_state_t& state, window_requests_t& requests, const toast_action_t& action) {
    switch (action.m_kind) {
    case toast_action_kind_t::none: break;
    case toast_action_kind_t::watch_stream:
        if (app.run_stream_action(client::stream_action_t::watch_here, action.m_target)) {
            state.m_section = room_section_t::streams;
            if (state.m_fullscreen) {
                requests.m_exit_fullscreen = true;
            }
        }
        break;
    case toast_action_kind_t::detach_stream:
        app.open_stream_detached(action.m_target);
        break;
    case toast_action_kind_t::open_streams_list:
        state.m_section = room_section_t::streams;
        state.m_streams_list_open = true;
        if (state.m_fullscreen) {
            requests.m_exit_fullscreen = true;
        }
        break;
    case toast_action_kind_t::go_to_watch:
        state.m_section = room_section_t::watch;
        if (state.m_fullscreen) {
            requests.m_exit_fullscreen = true;
        }
        break;
    case toast_action_kind_t::add_shared_tile:
        state.m_section = room_section_t::streams;
        app.add_shared_tile();
        if (state.m_fullscreen) {
            requests.m_exit_fullscreen = true;
        }
        break;
    case toast_action_kind_t::undo_deferred: {
        uint64_t undo_id = 0;
        const auto [ptr, ec] =
            std::from_chars(action.m_target.data(), action.m_target.data() + action.m_target.size(), undo_id);
        if (ec == std::errc{} && ptr == action.m_target.data() + action.m_target.size()) {
            app.undo_deferred(undo_id);
        }
        break;
    }
    case toast_action_kind_t::open_deferred:
        state.m_section = room_section_t::watch;
        state.m_tab = sidebar_tab_t::queue;
        state.m_queue_view = queue_view_t::deferred;
        if (state.m_fullscreen) {
            requests.m_exit_fullscreen = true;
        }
        break;
    case toast_action_kind_t::restart_current:
        app.restart_current_item(action.m_target);
        break;
    }
}

void draw_toasts(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    if (app.toasts().empty()) {
        return;
    }
    const palette_t& p = palette();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin_x = scaled(tok::space_lg);
    float y = vp->Pos.y + vp->Size.y - scaled(tok::toast_bottom);
    const float pad_x = scaled(tok::space_md);
    const float pad_y = scaled(tok::space_sm) + scaled(tok::space_hair);
    const float gap = scaled(tok::space_sm);
    const float close_sz = scaled(tok::toast_close);
    const float btn_h = scaled(tok::toast_btn_h);

    std::vector<uint64_t> to_dismiss;
    std::optional<toast_action_t> pending_action;

    constexpr ImGuiWindowFlags k_toast_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                               ImGuiWindowFlags_AlwaysAutoResize;

    for (auto it = app.toasts().rbegin(); it != app.toasts().rend(); ++it) {
        toast_t& t = *it;
        if (state.m_fullscreen && t.m_activity && !app.settings().m_notify_in_fullscreen) {
            continue;
        }
        const ImVec4 accent = (t.m_level == toast_level_t::error || t.m_level == toast_level_t::live) ? p.m_danger
                            : t.m_level == toast_level_t::warning                                     ? p.m_warning
                            : t.m_level == toast_level_t::success                                     ? p.m_success
                                                                                                      : p.m_accent;

        const std::string win_id = std::format("##toast_{}", t.m_id);
        ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x - margin_x, y), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        const float max_w = std::min(scaled(state.m_fullscreen ? tok::toast_compact_max_w : tok::toast_w),
                                     vp->Size.x - margin_x * 2);
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(max_w, vp->Size.y * 0.4f));

        const ImVec4 bg = state.m_fullscreen ? p.m_overlay : p.m_elevated;
        const ImVec4 border = state.m_fullscreen ? ImVec4(1, 1, 1, 0.16f) : p.m_border;
        ImGui::PushStyleColor(ImGuiCol_WindowBg, bg);
        ImGui::PushStyleColor(ImGuiCol_Border, border);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, scaled(tok::radius_md));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, scaled(tok::line));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));

        if (ImGui::Begin(win_id.c_str(), nullptr, k_toast_flags)) {
            t.m_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
                                                 ImGuiHoveredFlags_ChildWindows);
            const ImVec2 wpos = ImGui::GetWindowPos();
            const ImVec2 wsize = ImGui::GetWindowSize();
            ImDrawList* dl = ImGui::GetWindowDrawList();

            if (state.m_fullscreen) {
                // Компактная одна строка поверх видео: точка, текст, главная кнопка действия и «×».
                const std::string& line = t.m_compact_text.empty() ? t.m_text : t.m_compact_text;
                const float r = scaled(tok::dot_r);
                const float row_h = std::max(btn_h, ImGui::GetTextLineHeight());
                const ImVec2 cur = ImGui::GetCursorScreenPos();
                dl->AddCircleFilled(ImVec2(cur.x + r, cur.y + row_h * 0.5f), r, color(accent), 12);
                ImGui::Dummy(ImVec2(r * 2, row_h));
                ImGui::SameLine(0, gap);

                float right_w = close_sz;
                const toast_action_t* main_act = t.m_actions.empty() ? nullptr : &t.m_actions.front();
                float act_w = 0;
                if (main_act) {
                    push_role(text_role_t::meta);
                    act_w = ImGui::CalcTextSize(main_act->m_label.c_str()).x + scaled(tok::space_md) * 2;
                    ImGui::PopFont();
                    right_w += act_w + gap;
                }
                const float text_max = std::max(scaled(tok::row_text_min_w),
                                                max_w - pad_x * 2 - r * 2 - gap * 2 - right_w);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (row_h - ImGui::GetTextLineHeight()) * 0.5f);
                ImGui::PushStyleColor(ImGuiCol_Text, p.m_on_video);
                text_ellipsis(line, text_max);
                ImGui::PopStyleColor();
                if (main_act) {
                    ImGui::SameLine(0, gap);
                    ImGui::SetCursorPosY(pad_y + (row_h - btn_h) * 0.5f);
                    push_role(text_role_t::meta);
                    if (accent_button(main_act->m_label.c_str(), ImVec2(act_w, btn_h))) {
                        pending_action = *main_act;
                        to_dismiss.push_back(t.m_id);
                    }
                    ImGui::PopFont();
                }
                ImGui::SameLine(0, gap);
                ImGui::SetCursorPosY(pad_y + (row_h - close_sz) * 0.5f);
                if (icon_button("##close", icon_t::close,
                                {.m_size = tok::toast_close, .m_icon = tok::icon_xs, .m_tooltip = "Закрыть",
                                 .m_on_overlay = true})) {
                    to_dismiss.push_back(t.m_id);
                }
            } else {
                // Цветная полоска слева.
                dl->AddRectFilled(wpos, ImVec2(wpos.x + scaled(tok::marker), wpos.y + wsize.y), color(accent),
                                  scaled(tok::radius_md), ImDrawFlags_RoundTopLeft | ImDrawFlags_RoundBottomLeft);

                const float inner_w = max_w - pad_x * 2 - scaled(tok::marker);
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + scaled(tok::marker));
                const float text_w_avail = std::max(scaled(tok::row_text_min_w), inner_w - close_sz - gap);
                ImGui::BeginGroup();
                if (!t.m_subtitle.empty() || !t.m_actions.empty()) {
                    push_role(text_role_t::body_strong);
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_w_avail);
                    ImGui::TextWrapped("%s", t.m_text.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::PopFont();
                } else {
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_w_avail);
                    ImGui::TextWrapped("%s", t.m_text.c_str());
                    ImGui::PopTextWrapPos();
                }
                if (!t.m_subtitle.empty()) {
                    push_role(text_role_t::meta);
                    ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
                    text_ellipsis(t.m_subtitle, text_w_avail);
                    ImGui::PopStyleColor();
                    ImGui::PopFont();
                }
                ImGui::EndGroup();

                ImGui::SameLine(0, gap);
                ImGui::SetCursorPosX(pad_x + scaled(tok::marker) + text_w_avail + gap);
                if (icon_button("##close", icon_t::close,
                                {.m_size = tok::toast_close, .m_icon = tok::icon_xs, .m_tooltip = "Закрыть"})) {
                    to_dismiss.push_back(t.m_id);
                }

                if (!t.m_actions.empty()) {
                    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
                    ImGui::SetCursorPosX(pad_x + scaled(tok::marker));
                    push_role(text_role_t::meta);
                    for (size_t i = 0; i < t.m_actions.size(); ++i) {
                        if (i > 0) {
                            ImGui::SameLine(0, gap);
                        }
                        const auto& act = t.m_actions[i];
                        const float bw = ImGui::CalcTextSize(act.m_label.c_str()).x + scaled(tok::space_md) * 2;
                        const bool clicked = act.m_primary ? accent_button(act.m_label.c_str(), ImVec2(bw, btn_h))
                                                           : ImGui::Button(act.m_label.c_str(), ImVec2(bw, btn_h));
                        if (clicked) {
                            pending_action = act;
                            to_dismiss.push_back(t.m_id);
                        }
                    }
                    ImGui::PopFont();
                }
            }
            y -= wsize.y + gap;
        }
        ImGui::End();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
    }

    for (uint64_t id : to_dismiss) {
        app.dismiss_toast(id);
    }
    if (pending_action) {
        run_toast_action(app, state, requests, *pending_action);
    }
}

void handle_shortcuts(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        return;
    }
    if (state.m_fullscreen && state.m_fullscreen_watch) {
        return;
    }
    auto& pb = app.playback();
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
        app.note_local_watch_action();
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
        if (!state.m_fullscreen) {
            if (state.m_section == room_section_t::streams) {
                const auto candidate = app.broadcast_layout().default_fullscreen_watch(state.m_hovered_watch);
                state.m_fullscreen_watch = (candidate && app.broadcasts().find(*candidate)) ? candidate : std::nullopt;
            } else {
                state.m_fullscreen_watch.reset();
            }
        }
        requests.m_toggle_fullscreen = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_P, false)) {
        requests.m_toggle_pip = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_M, false)) {
        app.toggle_mute();
    }
    // Широкий режим — только у общего плеера в окне (не в «Эфирах» и не во весь экран).
    if (ImGui::IsKeyPressed(ImGuiKey_T, false) && app.room().in_room() && state.m_section == room_section_t::watch &&
        !state.m_fullscreen) {
        state.m_watch.m_wide = !state.m_watch.m_wide;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_N, false)) {
        pb.next();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && state.m_fullscreen) {
        requests.m_toggle_fullscreen = true;
    }
    // Ctrl/⌘+K: быстрое переключение комнат.
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_K) && app.room().in_room() && !app.room().is_local() &&
        !state.m_fullscreen) {
        state.m_room_switcher_request_open = true;
        state.m_room_switcher_focus_filter = true;
    }
    // Ctrl/⌘+V вне полей ввода: ссылка из буфера обмена — сразу в очередь.
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V) && app.room().in_room()) {
        const char* clip = ImGui::GetClipboardText();
        if (clip && app.add_external_link(clip)) {
            state.m_section = room_section_t::watch;
            state.m_tab = sidebar_tab_t::queue;
            state.m_watch.m_queue_open = true;
        }
    }
}

// Ширина правой панели: на широкой раскладке 31% (288–360), на узкой — не больше 36% рабочей ширины.
float sidebar_width(float avail) {
    if (avail >= scaled(tok::wide_layout_min)) {
        return std::clamp(avail * tok::sidebar_ratio, scaled(tok::sidebar_min), scaled(tok::sidebar_max));
    }
    return std::min(std::max(avail * tok::sidebar_compact_ratio, std::min(scaled(tok::sidebar_compact_min), avail * 0.5f)),
                    scaled(tok::sidebar_min));
}

// Высота подложки ряда управления поверх фона комнаты.
float controls_pad() {
    return backdrop_active() ? scaled(tok::space_sm) : 0.0f;
}

// Ряд управления плеером под видео (существующий путь общего плеера), size — область под ним.
void begin_controls_block(float width, float height) {
    // Поверх фона комнаты блок управления получает подложку для читаемости.
    const float cp = controls_pad();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(cp, cp));
    ImGui::BeginChild("##controls", ImVec2(width, std::max(1.0f, height)), ImGuiChildFlags_AlwaysUseWindowPadding,
                      (backdrop_active() ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoBackground) | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
}

// Высота подписи под управлением общего плеера: отступ, название видео и автор.
float watch_meta_height() {
    push_role(text_role_t::section);
    const float title_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    push_role(text_role_t::meta);
    const float meta_h = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    return scaled(tok::space_md) + title_h + scaled(tok::space_xs) + meta_h;
}

// Блок под видео раздела «Смотреть вместе»: перемотка и кнопки, затем название видео и автор.
void draw_watch_controls(app_t& app, main_ui_state_t& state, window_requests_t& requests, float width, float height,
                         bool show_meta) {
    const media_item_t* item = app.room().current_item();
    begin_controls_block(width, height);
    draw_controls(app, state, requests, false, true);
    if (item && show_meta) {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_md));
        const float w = ImGui::GetContentRegionAvail().x;
        push_role(text_role_t::section);
        text_ellipsis(item->m_title, w);
        ImGui::PopFont();
        if (!item->m_author.empty()) {
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_xs));
            push_role(text_role_t::meta);
            ImGui::PushStyleColor(ImGuiCol_Text, palette().m_text_dim);
            text_ellipsis(item->m_author, w);
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
    }
    ImGui::EndChild();
}

// Очередь под плеером в широком режиме: заголовок «Очередь · N» сворачивает и раскрывает панель,
// раскрытая панель — та же вкладка очереди, что и в боковой панели (те же действия и права).
void draw_wide_queue(app_t& app, main_ui_state_t& state, window_requests_t& requests, ImVec2 size) {
    const palette_t& p = palette();
    auto& layout = state.m_watch;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##wide_queue", size, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const float header_h = scaled(tok::control_h);
    const float pad = scaled(tok::space_md);
    const ImVec2 max(min.x + size.x, min.y + header_h);
    if (ImGui::InvisibleButton("##queue_toggle", ImVec2(size.x, header_h))) {
        layout.m_queue_open = !layout.m_queue_open;
    }
    const bool hovered = ImGui::IsItemHovered();
    ImGui::SetItemTooltip(layout.m_queue_open ? "Свернуть очередь" : "Показать очередь");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(min, max, color(p.m_elevated), scaled(tok::radius_lg),
                          layout.m_queue_open ? ImDrawFlags_RoundTop : ImDrawFlags_RoundAll);
    }
    const float icon = scaled(tok::icon_sm);
    draw_icon(dl, layout.m_queue_open ? icon_t::chevron_down : icon_t::chevron_right,
              ImVec2(min.x + pad, std::floor(min.y + (header_h - icon) * 0.5f)), icon, color(p.m_text));
    push_role(text_role_t::body_strong);
    const size_t q_n = app.room().room().m_queue.m_items.size();
    const size_t d_n = app.room().server_supports("deferred") ? app.room().deferred().m_entries.size() : 0;
    const std::string label =
        d_n > 0 ? std::format("Очередь · {}  ·  На потом · {}", q_n, d_n) : std::format("Очередь · {}", q_n);
    dl->AddText(ImVec2(min.x + pad + icon + scaled(tok::space_sm), std::floor(min.y + (header_h - ImGui::GetTextLineHeight()) * 0.5f)),
                color(p.m_text), label.c_str());
    ImGui::PopFont();
    focus_ring(min, max, scaled(tok::radius_lg));
    if (layout.m_queue_open) {
        dl->AddRectFilled(ImVec2(min.x, max.y), ImVec2(max.x, max.y + scaled(tok::line)), color(p.m_border));
        ImGui::SetCursorScreenPos(ImVec2(min.x, max.y + scaled(tok::line)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
        ImGui::BeginChild("##wide_queue_body", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        draw_queue_tab(app, state, requests);
        ImGui::EndChild();
    }
    ImGui::EndChild();
}

// Широкий режим «Смотреть вместе»: плеер на всю ширину, под ним управление и сворачиваемая очередь.
// Плеер, поток и воспроизведение комнаты те же, что и в обычной раскладке: меняется только размер
// области видео (кадр вписывается в неё с сохранением пропорций).
void draw_watch_wide(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests,
                     ImVec2 body) {
    auto& layout = state.m_watch;
    // Если в маленьком окне раскрытая очередь не помещается, область прокручивается: заголовок
    // комнаты и ряд управления с переключателем режима остаются выше неё.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##watch_wide", body, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = scaled(tok::space_sm);
    const float header_h = scaled(tok::control_h);
    const float video_min = scaled(tok::video_min_h);
    const float controls_core = gap + controls_height() + controls_pad() * 2;
    const float meta_h = watch_meta_height();
    // В маленьком окне подпись под управлением уступает место заголовку очереди.
    const bool show_meta = video_min + controls_core + meta_h + gap + header_h <= body.y;
    const float controls_block = controls_core + (show_meta ? meta_h : 0.0f);
    const float queue_min = layout.m_queue_open ? scaled(tok::wide_queue_min_h) : header_h;
    // Высота области видео — по пропорциям кадра (пока кадра нет — 16:9), но не выше свободного места.
    const float aspect = frame.m_video_width > 0 && frame.m_video_height > 0
                             ? static_cast<float>(frame.m_video_height) / static_cast<float>(frame.m_video_width)
                             : 9.0f / 16.0f;
    const float video_room = body.y - controls_block - gap - queue_min;
    const float video_h = std::floor(std::max(video_min, std::min(width * aspect, video_room)));
    const float queue_h = layout.m_queue_open ? std::max(queue_min, body.y - video_h - controls_block - gap) : header_h;

    draw_video_area(app, state, frame, requests, ImVec2(width, video_h));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + gap);
    draw_watch_controls(app, state, requests, width, controls_block - gap, show_meta);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + gap);
    const bool was_open = layout.m_queue_open;
    draw_wide_queue(app, state, requests, ImVec2(width, queue_h));
    if (layout.m_queue_open && !was_open) {
        ImGui::SetScrollHereY(1.0f); // раскрытая очередь — в поле зрения, даже если область прокручивается
    }
    ImGui::EndChild();
}

// «Смотреть вместе»: общий плеер, его управление и боковая панель (очередь, поиск, история, участники).
// В широком режиме (state.m_watch) — плеер на всю ширину и очередь под ним, без боковой панели.
void draw_watch_section(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests,
                        ImVec2 body) {
    if (state.m_watch.m_wide) {
        draw_watch_wide(app, state, frame, requests, body);
        return;
    }
    const float gap = scaled(tok::space_lg);
    const float sidebar_w = sidebar_width(body.x);
    const float left_w = body.x - sidebar_w - gap;
    const float controls_block = scaled(tok::space_sm) + controls_height() + watch_meta_height() + controls_pad() * 2;
    const float video_h = std::max(scaled(tok::video_min_h), body.y - controls_block);

    ImGui::BeginGroup();
    draw_video_area(app, state, frame, requests, ImVec2(left_w, video_h));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_sm));
    draw_watch_controls(app, state, requests, left_w, body.y - video_h - scaled(tok::space_sm), true);
    ImGui::EndGroup();
    ImGui::SameLine(0, gap);
    draw_sidebar(app, state, requests, ImVec2(sidebar_w, body.y));
}

// «Эфиры»: ряд над сценой (раскладка, «В эфире · N» со списком эфиров поверх сцены, общее видео, свой
// эфир) и сцена на всю ширину. Сцена показывает видео, открытые у себя (кадры по раскладке), иначе —
// подсказку. Раздел ничего не запускает сам: эфир открывается только действием в списке.
void draw_streams_section(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests,
                          ImVec2 body) {
    const ImVec2 origin = ImGui::GetCursorPos();
    // Поверх фона комнаты ряд получает подложку, как блок управления плеером.
    const float cp = controls_pad();
    const float bar_h = scaled(tok::control_h) + cp * 2;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(cp, cp));
    ImGui::BeginChild("##streams_toolbar", ImVec2(body.x, bar_h),
                      ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
                      (backdrop_active() ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoBackground) | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    draw_streams_toolbar(app, state, ImGui::GetContentRegionAvail().x);
    ImGui::EndChild();
    const float toolbar_h = bar_h + scaled(tok::space_sm);
    const float rest_h = std::max(1.0f, body.y - toolbar_h);
    ImGui::SetCursorPos(ImVec2(origin.x, origin.y + toolbar_h));

    // Кадры — эфиры у себя и общее видео, если его добавили; без них — подсказка. Список «В эфире»
    // открывается поверх: размер сцены от него не зависит.
    const bool has_tiles = !app.broadcast_layout().m_order.empty();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    // У кадров своя подложка; подсказка без эфиров — на подложке сцены, как раньше.
    ImGui::BeginChild("##streams_stage", ImVec2(body.x, rest_h), ImGuiChildFlags_NavFlattened,
                      (has_tiles ? ImGuiWindowFlags_NoBackground : ImGuiWindowFlags_None) |
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (has_tiles) {
        draw_broadcast_stage(app, state, frame, ImVec2(body.x, rest_h), requests);
    } else {
        state.m_hovered_watch.reset();
        state.m_tile_overlays.clear();
        const ImVec2 min = ImGui::GetWindowPos();
        draw_streams_stage_empty(app, state, min, ImVec2(min.x + body.x, min.y + rest_h));
    }
    ImGui::EndChild();
}

void draw_room(app_t& app, main_ui_state_t& state, const video_frame_t& frame, window_requests_t& requests) {
    draw_top_bar(app, state, requests);
    const float pad = scaled(tok::space_lg);
    const bool diagnostics = app.settings().m_show_diagnostics;
    ImGui::SetCursorPos(ImVec2(pad, ImGui::GetCursorPosY() + pad));
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const ImVec2 body(avail.x - pad, avail.y - pad - (diagnostics ? scaled(tok::statusbar_h) : 0.0f));
    if (state.m_section == room_section_t::streams) {
        draw_streams_section(app, state, frame, requests, body);
    } else if (state.m_section == room_section_t::streamers) {
        state.m_hovered_watch.reset();
        draw_streamers_section(app, state, body);
    } else {
        state.m_hovered_watch.reset();
        draw_watch_section(app, state, frame, requests, body);
    }
    if (diagnostics) {
        ImGui::SetCursorPosY(ImGui::GetWindowHeight() - scaled(tok::statusbar_h));
        draw_status_bar(app);
    }
}

bool matches_room_filter(const room_summary_t& room, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    const auto contains = [&](std::string_view hay) {
        return !hay.empty() && str::to_lower_utf8(hay).find(needle) != std::string::npos;
    };
    if (contains(room.m_name) || contains(room.m_id) || contains(room.m_now_playing)) {
        return true;
    }
    for (const auto& name : room.m_member_names) {
        if (contains(name)) {
            return true;
        }
    }
    for (const auto& stream : room.m_streams) {
        if (contains(stream.m_owner) || contains(stream.m_name)) {
            return true;
        }
    }
    return false;
}

room_summary_t current_room_summary(app_t& app) {
    const auto& snap = app.room().room();
    room_summary_t s;
    s.m_id = snap.m_room_id;
    s.m_name = snap.m_settings.m_name;
    s.m_has_password = snap.m_settings.m_has_password;
    for (const auto& m : snap.m_members) {
        if (!m.m_connected || m.m_companion) {
            continue;
        }
        ++s.m_members;
        if (s.m_member_names.size() < limits::k_max_summary_members) {
            s.m_member_names.push_back(m.m_name);
        }
    }
    s.m_queue_size = snap.m_queue.m_items.size();
    if (const auto* item = app.room().current_item()) {
        s.m_now_playing = item->m_title;
        if (snap.m_playback.m_is_live && !snap.m_playback.m_timeline.m_paused) {
            s.m_playback_state = room_playback_state_t::live;
        } else if (!snap.m_playback.m_timeline.m_paused) {
            s.m_playback_state = room_playback_state_t::playing;
        } else {
            s.m_playback_state = room_playback_state_t::paused;
        }
    }
    for (const auto& stream : app.room().streams()) {
        if (s.m_streams.size() >= limits::k_max_summary_streams) {
            break;
        }
        const auto* owner = app.room().member(stream.m_owner);
        const std::string owner_name = owner && !owner->m_name.empty() ? owner->m_name : std::string("Участник");
        s.m_streams.push_back({owner_name, stream.m_name});
    }
    return s;
}

void draw_room_switcher_card(app_t& app, main_ui_state_t& state, const room_summary_t& room, bool is_current, float width,
                             bool& close_popup) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float pad = scaled(tok::room_card_pad);
    const float inner = std::max(1.0f, width - pad * 2);

    ImGui::PushID(room.m_id.c_str());
    const ImVec2 card_min = ImGui::GetCursorScreenPos();

    // Подложку рисуем позади содержимого (в канале 0), чтобы высота точно соответствовала карточке.
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);

    // Замер высоты содержимого до InvisibleButton невозможен заранее при переносе, поэтому сначала рисуем текст.
    ImGui::SetCursorScreenPos(ImVec2(card_min.x + pad, card_min.y + pad));
    ImGui::BeginGroup();

    // Строка 1: замок + название + [Вы здесь / pin] + справа счётчик людей.
    const std::string count_label = std::format("{} чел.", room.m_members);
    push_role(text_role_t::meta);
    const float count_w = scaled(tok::icon_sm) + scaled(tok::space_xs) + text_w(count_label);
    ImGui::PopFont();

    std::string here_label;
    float here_w = 0.0f;
    if (is_current) {
        here_label = "Вы здесь";
        push_role(text_role_t::tab_strong);
        here_w = text_w(here_label) + scaled(tok::space_xs) * 2 + scaled(tok::space_sm);
        ImGui::PopFont();
    }

    const float lock_w = room.m_has_password ? scaled(tok::icon_sm) + scaled(tok::space_xs) : 0.0f;
    const float pin_w = (room.m_persistent && !is_current) ? scaled(tok::icon_xs) + scaled(tok::space_xs) : 0.0f;
    const float title_max = std::max(1.0f, inner - count_w - scaled(tok::space_sm) - lock_w - here_w - pin_w);

    const float row1_y = ImGui::GetCursorScreenPos().y;
    float x = card_min.x + pad;
    if (room.m_has_password) {
        const float ic = scaled(tok::icon_sm);
        draw_icon(dl, icon_t::lock, ImVec2(x, std::floor(row1_y + (ImGui::GetTextLineHeight() - ic) * 0.5f)), ic,
                  color(p.m_text_dim));
        x += lock_w;
    }
    push_role(text_role_t::body_strong);
    const float title_h = ImGui::GetTextLineHeight();
    const float title_w = std::min(text_w(room.m_name), title_max);
    ImGui::RenderTextEllipsis(dl, ImVec2(x, row1_y), ImVec2(x + title_w, row1_y + title_h), x + title_w,
                              room.m_name.c_str(), nullptr, nullptr);
    ImGui::PopFont();
    x += title_w;

    if (is_current) {
        x += scaled(tok::space_sm);
        push_role(text_role_t::tab_strong);
        const float bh = ImGui::GetTextLineHeight() + scaled(tok::space_hair) * 2;
        const float bw = text_w(here_label) + scaled(tok::space_xs) * 2;
        const float by = std::floor(row1_y + (title_h - bh) * 0.5f);
        dl->AddRectFilled(ImVec2(x, by), ImVec2(x + bw, by + bh), color(p.m_accent), scaled(tok::radius_sm));
        dl->AddText(ImVec2(x + scaled(tok::space_xs), by + scaled(tok::space_hair)), color(p.m_accent_text), here_label.c_str());
        ImGui::PopFont();
    } else if (room.m_persistent) {
        x += scaled(tok::space_xs);
        const float ic = scaled(tok::icon_xs);
        draw_icon(dl, icon_t::pin, ImVec2(x, std::floor(row1_y + (title_h - ic) * 0.5f)), ic, color(p.m_text_dim));
    }

    push_role(text_role_t::meta);
    const float meta_h = ImGui::GetTextLineHeight();
    const float count_x = card_min.x + pad + inner - count_w;
    const float count_y = std::floor(row1_y + (title_h - meta_h) * 0.5f);
    const float uic = scaled(tok::icon_sm);
    draw_icon(dl, icon_t::users, ImVec2(count_x, std::floor(row1_y + (title_h - uic) * 0.5f)), uic, color(p.m_text_dim));
    dl->AddText(ImVec2(count_x + uic + scaled(tok::space_xs), count_y), color(p.m_text_dim), count_label.c_str());
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(ImVec2(card_min.x + pad, row1_y + title_h + scaled(tok::space_xs)));

    // Строка 2: что сейчас происходит в комнате.
    const auto draw_activity_row = [&](std::optional<icon_t> ic, ImVec4 ic_col, bool dot, bool dot_filled, ImVec4 dot_col,
                                       std::string_view label, ImVec4 text_col) {
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        push_role(text_role_t::meta);
        const float lh = ImGui::GetTextLineHeight();
        float ax = p0.x;
        const float badge_w = scaled(tok::icon_xs) + scaled(tok::space_xs);
        if (ic) {
            const float isz = scaled(tok::icon_xs);
            draw_icon(dl, *ic, ImVec2(ax, std::floor(p0.y + (lh - isz) * 0.5f)), isz, color(ic_col));
        } else if (dot) {
            const float r = scaled(tok::dot_r);
            const ImVec2 c(ax + scaled(tok::icon_xs) * 0.5f, p0.y + lh * 0.5f);
            if (dot_filled) {
                dl->AddCircleFilled(c, r, color(dot_col), 12);
            } else {
                dl->AddCircle(c, r, color(dot_col), 12);
            }
        }
        ax += badge_w;
        const float max_tx = std::max(1.0f, card_min.x + pad + inner - ax);
        ImGui::PushStyleColor(ImGuiCol_Text, text_col);
        ImGui::RenderTextEllipsis(dl, ImVec2(ax, p0.y), ImVec2(ax + max_tx, p0.y + lh), ax + max_tx, label.data(),
                                  label.data() + label.size(), nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(inner, lh));
    };

    const bool has_playback =
        room.m_playback_state != room_playback_state_t::idle || !room.m_now_playing.empty();
    if (has_playback) {
        if (room.m_playback_state == room_playback_state_t::live) {
            const std::string txt = room.m_now_playing.empty() ? std::string("LIVE") : std::format("LIVE · {}", room.m_now_playing);
            draw_activity_row(std::nullopt, {}, true, true, p.m_danger, txt, p.m_text);
        } else if (room.m_playback_state == room_playback_state_t::paused) {
            const std::string txt =
                room.m_now_playing.empty() ? std::string("На паузе") : std::format("Пауза · {}", room.m_now_playing);
            draw_activity_row(icon_t::pause, p.m_text_dim, false, false, {}, txt, p.m_text_dim);
        } else if (room.m_playback_state == room_playback_state_t::playing) {
            const std::string txt = room.m_now_playing.empty() ? std::string("Смотрят видео") : room.m_now_playing;
            draw_activity_row(icon_t::play, p.m_success, false, false, {}, txt, p.m_text);
        } else {
            // Совместимость со старым сервером: пришло только now_playing.
            draw_activity_row(icon_t::play, p.m_text_dim, false, false, {}, room.m_now_playing, p.m_text);
        }
    }
    if (!room.m_streams.empty()) {
        const std::string st_line = format_room_streams_label(room);
        draw_activity_row(std::nullopt, {}, true, true, p.m_danger, st_line, p.m_text);
    }
    if (!has_playback && room.m_streams.empty()) {
        const std::string idle_line = room.m_queue_size > 0
                                          ? std::format("Не играет · в очереди {}", room.m_queue_size)
                                          : (room.m_members > 0 ? std::string("В комнате, пока пусто") : std::string("Пустая комната"));
        draw_activity_row(std::nullopt, {}, true, false, p.m_border, idle_line, p.m_text_dim);
    }

    // Строка 3: имена участников (если сервер сообщил).
    if (!room.m_member_names.empty()) {
        std::string names;
        for (size_t i = 0; i < room.m_member_names.size(); ++i) {
            if (i > 0) {
                names += ", ";
            }
            names += room.m_member_names[i];
        }
        if (room.m_members > room.m_member_names.size()) {
            names += std::format(" и ещё {}", room.m_members - room.m_member_names.size());
        }
        const ImVec2 np = ImGui::GetCursorScreenPos();
        push_role(text_role_t::meta);
        const float lh = ImGui::GetTextLineHeight();
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        ImGui::RenderTextEllipsis(dl, np, ImVec2(np.x + inner, np.y + lh), np.x + inner, names.c_str(), nullptr, nullptr);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(inner, lh));
    }

    ImGui::EndGroup();

    const ImVec2 body_max(card_min.x + width, ImGui::GetItemRectMax().y + pad);
    const float click_h = body_max.y - card_min.y;
    ImGui::SetCursorScreenPos(card_min);
    const bool pressed = ImGui::InvisibleButton("##card", ImVec2(width, click_h), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    if (!room.m_member_names.empty() && hovered && ImGui::BeginTooltip()) {
        text_meta("Участники:");
        for (const auto& member_name : room.m_member_names) {
            ImGui::TextUnformatted(member_name.c_str());
        }
        if (room.m_members > room.m_member_names.size()) {
            text_meta(std::format("и ещё {}", room.m_members - room.m_member_names.size()));
        }
        ImGui::EndTooltip();
    }

    // Фон карточки — в нижний слой.
    split.SetCurrentChannel(dl, 0);
    if (is_current || hovered) {
        dl->AddRectFilled(card_min, body_max, color(p.m_elevated), scaled(tok::radius_md));
    }
    if (is_current) {
        const float bar = scaled(tok::marker);
        dl->AddRectFilled(card_min, ImVec2(card_min.x + bar, body_max.y), color(p.m_accent), scaled(tok::radius_sm));
    }
    split.Merge(dl);
    focus_ring(card_min, body_max, scaled(tok::radius_md));

    if (pressed) {
        app.clear_join_error();
        if (is_current) {
            close_popup = true;
        } else if (room.m_has_password) {
            if (state.m_switcher_pw_room == room.m_id) {
                state.m_switcher_pw_room.clear();
            } else {
                state.m_switcher_pw_room = room.m_id;
                state.m_switcher_pw[0] = '\0';
                state.m_switcher_pw_focus = true;
                state.m_switcher_action = room_switcher_action_t::none;
            }
        } else {
            state.m_switcher_pw_room.clear();
            app.join(room.m_id, {});
        }
    }

    // Inline-форма пароля прямо под карточкой защищённой комнаты.
    if (!is_current && state.m_switcher_pw_room == room.m_id) {
        const float gap = scaled(tok::space_xs);
        const float enter_w = std::max(scaled(tok::field_sm) * 0.65f, button_w("Войти") + scaled(tok::space_md));
        const float close_w = scaled(tok::control_h);
        const float input_w = std::max(1.0f, inner - enter_w - close_w - gap * 2);
        ImGui::SetCursorScreenPos(ImVec2(card_min.x + pad, body_max.y));
        ImGui::BeginGroup();
        if (state.m_switcher_pw_focus) {
            ImGui::SetKeyboardFocusHere();
            state.m_switcher_pw_focus = false;
        }
        ImGui::SetNextItemWidth(input_w);
        const bool submit_pw = ImGui::InputTextWithHint("##pw", "Пароль комнаты", state.m_switcher_pw.data(),
                                                        state.m_switcher_pw.size(),
                                                        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0, gap);
        if (accent_button("Войти", ImVec2(enter_w, 0)) || submit_pw) {
            app.clear_join_error();
            app.join(room.m_id, state.m_switcher_pw.data());
        }
        ImGui::SameLine(0, gap);
        if (icon_button("##pw_cancel", icon_t::close, {.m_tooltip = "Отмена"})) {
            state.m_switcher_pw_room.clear();
            state.m_switcher_pw[0] = '\0';
            app.clear_join_error();
        }
        if (!app.join_error().empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            push_role(text_role_t::meta);
            ImGui::PushTextWrapPos(card_min.x + pad + inner);
            ImGui::TextUnformatted(app.join_error().c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopFont();
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        ImGui::EndGroup();
    }

    ImGui::PopID();
}

void draw_room_switcher_popup(app_t& app, main_ui_state_t& state) {
    if (!app.room().in_room() || app.room().is_local()) {
        state.m_room_switcher_request_open = false;
        state.m_room_switcher_visible = false;
        app.set_room_switcher_open(false);
        return;
    }
    if (state.m_room_switcher_request_open) {
        state.m_room_switcher_request_open = false;
        if (ImGui::IsPopupOpen("##room_switcher")) {
            state.m_room_switcher_focus_filter = false;
        } else {
            ImGui::OpenPopup("##room_switcher");
        }
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = scaled(tok::space_sm);
    const float w = std::min(scaled(tok::room_switcher_w), vp->WorkSize.x - margin * 2);
    const float max_h = std::min(scaled(tok::room_switcher_max_h), vp->WorkSize.y - margin * 2);
    const float x = std::clamp(state.m_switcher_anchor.x, vp->WorkPos.x + margin,
                               std::max(vp->WorkPos.x + margin, vp->WorkPos.x + vp->WorkSize.x - w - margin));
    const float y = std::clamp(state.m_switcher_anchor.y, vp->WorkPos.y + margin,
                               std::max(vp->WorkPos.y + margin, vp->WorkPos.y + vp->WorkSize.y - scaled(tok::control_h) * 4 - margin));
    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, max_h));

    const palette_t& p = palette();
    const float pad = scaled(tok::space_md);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, p.m_panel);
    ImGui::PushStyleColor(ImGuiCol_Border, p.m_border);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, scaled(tok::radius_lg));
    const bool open = ImGui::BeginPopup("##room_switcher", ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    state.m_room_switcher_visible = open;
    app.set_room_switcher_open(open);
    if (!open) {
        state.m_switcher_pw_room.clear();
        state.m_switcher_pw[0] = '\0';
        return;
    }

    // Повторное нажатие Ctrl/Cmd+K закрывает открытый поповер.
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_K)) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    const float inner = ImGui::GetContentRegionAvail().x;
    const float btn = scaled(tok::control_h);
    const float gap = scaled(tok::space_xs);

    // Собираем список публичных комнат и добавляем текущую, если она приватная.
    std::vector<room_summary_t> rooms = app.public_rooms();
    const std::string& cur_id = app.room().room().m_room_id;
    bool found_current = false;
    size_t total_online = 0;
    for (auto& r : rooms) {
        if (r.m_id == cur_id) {
            r = current_room_summary(app);
            found_current = true;
        }
        total_online += r.m_members;
    }
    if (!found_current) {
        room_summary_t cur = current_room_summary(app);
        total_online += cur.m_members;
        rooms.push_back(std::move(cur));
    }

    std::ranges::stable_sort(rooms, [&](const room_summary_t& a, const room_summary_t& b) {
        const bool a_cur = a.m_id == cur_id;
        const bool b_cur = b.m_id == cur_id;
        if (a_cur != b_cur) {
            return a_cur;
        }
        if (a.m_members != b.m_members) {
            return a.m_members > b.m_members;
        }
        const bool a_act = !a.m_streams.empty() || a.m_playback_state != room_playback_state_t::idle;
        const bool b_act = !b.m_streams.empty() || b.m_playback_state != room_playback_state_t::idle;
        if (a_act != b_act) {
            return a_act;
        }
        return a.m_name < b.m_name;
    });

    bool close_popup = false;

    // Шапка поповера: заголовок, адрес сервера и кнопки обновить/закрыть.
    const float hdr_x = ImGui::GetCursorPosX();
    const float hdr_y = ImGui::GetCursorPosY();
    ImGui::BeginGroup();
    push_role(text_role_t::body_strong);
    ImGui::TextUnformatted(std::format("Комнаты сервера · {}", rooms.size()).c_str());
    ImGui::PopFont();
    push_role(text_role_t::meta);
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
    const std::string sub = std::format("{} · {} онлайн", app.room().server_label(), total_online);
    text_ellipsis(sub, std::max(1.0f, inner - btn * 2 - gap * 2));
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::EndGroup();

    ImGui::SetCursorPos(ImVec2(hdr_x + inner - btn * 2 - gap, hdr_y));
    if (icon_button("##sw_refresh", icon_t::refresh, {.m_tooltip = "Обновить список"})) {
        app.refresh_public_rooms();
    }
    ImGui::SameLine(0, gap);
    if (icon_button("##sw_close", icon_t::close, {.m_tooltip = "Закрыть (Esc)"})) {
        close_popup = true;
    }

    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));

    // Строка поиска по названию, видео, участникам и эфирам.
    if (state.m_room_switcher_focus_filter) {
        ImGui::SetKeyboardFocusHere();
        state.m_room_switcher_focus_filter = false;
    }
    ImGui::SetNextItemWidth(inner);
    ImGui::InputTextWithHint("##sw_filter", "Поиск по комнате, видео или участнику…", state.m_switcher_filter.data(),
                             state.m_switcher_filter.size());

    zone_divider();

    const std::string needle = str::to_lower_utf8(str::trim(state.m_switcher_filter.data()));
    std::vector<const room_summary_t*> visible_rooms;
    visible_rooms.reserve(rooms.size());
    for (const auto& r : rooms) {
        if (matches_room_filter(r, needle)) {
            visible_rooms.push_back(&r);
        }
    }

    // Недавние приватные комнаты этого же сервера, которых нет в публичном списке.
    std::vector<config::recent_room_t> recent_same_server;
    const std::string& server_label = app.room().server_label();
    for (const auto& rec : app.settings().m_recent_rooms) {
        if (rec.m_server != server_label) {
            continue;
        }
        const bool already_listed = std::ranges::any_of(rooms, [&](const auto& r) { return r.m_id == rec.m_room; });
        if (already_listed) {
            continue;
        }
        if (!needle.empty()) {
            const std::string lower_name = str::to_lower_utf8(rec.m_name);
            const std::string lower_id = str::to_lower_utf8(rec.m_room);
            if (lower_name.find(needle) == std::string::npos && lower_id.find(needle) == std::string::npos) {
                continue;
            }
        }
        recent_same_server.push_back(rec);
        if (recent_same_server.size() >= 3) {
            break;
        }
    }

    // Оцениваем высоту списка комнат, чтобы компактные списки не оставляли пустоту, а длинные прокручивались.
    const float list_max_h = std::min(scaled(tok::room_switcher_list_max_h), max_h * 0.55f);
    const float est_row = scaled(tok::media_row_h) + scaled(tok::space_md);
    const float est_h =
        std::max(btn * 2, static_cast<float>(visible_rooms.size()) * est_row +
                              (recent_same_server.empty() ? 0.0f : static_cast<float>(recent_same_server.size() + 1) * btn));
    const float list_h = std::min(list_max_h, est_h);

    ImGui::BeginChild("##sw_list", ImVec2(inner, list_h), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    const float list_inner = ImGui::GetContentRegionAvail().x;
    if (visible_rooms.empty() && recent_same_server.empty()) {
        text_dim(app.public_rooms_loaded() ? "Ничего не найдено" : "Загрузка списка комнат…");
    } else {
        for (size_t i = 0; i < visible_rooms.size(); ++i) {
            if (i > 0) {
                ImGui::Dummy(ImVec2(0, scaled(tok::space_hair)));
            }
            const auto& r = *visible_rooms[i];
            draw_room_switcher_card(app, state, r, r.m_id == cur_id, list_inner, close_popup);
        }
        if (!recent_same_server.empty()) {
            ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
            text_meta("Недавние на этом сервере");
            for (size_t i = 0; i < recent_same_server.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                const auto& rec = recent_same_server[i];
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                if (ImGui::Selectable("##sw_recent", false, 0, ImVec2(list_inner, 0))) {
                    app.clear_join_error();
                    app.resume_recent(rec);
                }
                const std::string title = rec.m_name.empty() ? rec.m_room : rec.m_name;
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float id_w = text_w(rec.m_room);
                const float name_max = std::max(1.0f, list_inner - id_w - scaled(tok::space_md));
                ImGui::RenderTextEllipsis(dl, pos, ImVec2(pos.x + name_max, pos.y + ImGui::GetTextLineHeight()),
                                          pos.x + name_max, title.c_str(), nullptr, nullptr);
                dl->AddText(ImVec2(pos.x + list_inner - id_w, pos.y), color(p.m_text_dim), rec.m_room.c_str());
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();

    zone_divider();

    // Нижние действия: быстрый вход по ID/ссылке и создание постоянной или временной комнаты.
    if (state.m_switcher_action == room_switcher_action_t::none) {
        if (icon_button("##sw_join_id", icon_t::link, {.m_tooltip = "Войти по ID или ссылке"})) {
            app.clear_join_error();
            state.m_switcher_pw_room.clear();
            state.m_switcher_action = room_switcher_action_t::join_id;
        }
        const icon_text_button_options_t temp_opts{
            .m_icon = icon_t::clock,
            .m_tooltip = "Создать временную комнату (удалится через 10 мин после выхода всех)",
            .m_secondary = true,
        };
        const icon_text_button_options_t create_opts{
            .m_icon = icon_t::plus,
            .m_tooltip = "Создать постоянную комнату (сохраняется на сервере)",
            .m_primary = true,
        };
        const float right_w =
            icon_text_button_width("Временная", temp_opts) + gap + icon_text_button_width("Создать комнату", create_opts);
        ImGui::SameLine(0, std::max(gap, inner - btn - right_w));
        if (icon_text_button("##sw_create_temp", "Временная", temp_opts)) {
            app.clear_join_error();
            state.m_switcher_pw_room.clear();
            state.m_switcher_create_persistent = false;
            state.m_switcher_action = room_switcher_action_t::create;
        }
        ImGui::SameLine(0, gap);
        if (icon_text_button("##sw_create_persistent", "Создать комнату", create_opts)) {
            app.clear_join_error();
            state.m_switcher_pw_room.clear();
            state.m_switcher_create_persistent = true;
            state.m_switcher_action = room_switcher_action_t::create;
        }
    } else if (state.m_switcher_action == room_switcher_action_t::join_id) {
        const float close_w = btn;
        const float header_y = ImGui::GetCursorPosY();
        push_role(text_role_t::body_strong);
        ImGui::SetCursorPosY(header_y + (btn - ImGui::GetTextLineHeight()) * 0.5f);
        ImGui::TextUnformatted("Войти по ID или ссылке");
        ImGui::PopFont();
        ImGui::SameLine(ImGui::GetCursorStartPos().x + inner - close_w);
        ImGui::SetCursorPosY(header_y);
        if (icon_button("##sw_join_back", icon_t::close, {.m_tooltip = "Назад"})) {
            state.m_switcher_action = room_switcher_action_t::none;
            app.clear_join_error();
        }
        ImGui::SetNextItemWidth(inner);
        ImGui::InputTextWithHint("##sw_join_target", "Идентификатор или pshonhub://join?…",
                                 state.m_switcher_join_target.data(), state.m_switcher_join_target.size());
        const float go_w = std::max(scaled(tok::field_sm) * 0.75f, button_w("Перейти") + scaled(tok::space_md));
        ImGui::SetNextItemWidth(std::max(1.0f, inner - go_w - gap));
        const bool enter = ImGui::InputTextWithHint("##sw_join_pw", "Пароль (если нужен)", state.m_switcher_join_pw.data(),
                                                    state.m_switcher_join_pw.size(),
                                                    ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0, gap);
        if (accent_button("Перейти", ImVec2(go_w, 0)) || enter) {
            app.clear_join_error();
            app.join(state.m_switcher_join_target.data(), state.m_switcher_join_pw.data());
        }
        if (!app.join_error().empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            push_role(text_role_t::meta);
            ImGui::PushTextWrapPos(0);
            ImGui::TextUnformatted(app.join_error().c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopFont();
            ImGui::PopStyleColor();
        }
    } else if (state.m_switcher_action == room_switcher_action_t::create) {
        const float close_w = btn;
        const float header_y = ImGui::GetCursorPosY();
        const bool persistent = state.m_switcher_create_persistent;
        push_role(text_role_t::body_strong);
        ImGui::SetCursorPosY(header_y + (btn - ImGui::GetTextLineHeight()) * 0.5f);
        ImGui::TextUnformatted(persistent ? "Новая постоянная комната" : "Новая временная комната");
        ImGui::PopFont();
        ImGui::SameLine(ImGui::GetCursorStartPos().x + inner - close_w);
        ImGui::SetCursorPosY(header_y);
        if (icon_button("##sw_create_back", icon_t::close, {.m_tooltip = "Назад"})) {
            state.m_switcher_action = room_switcher_action_t::none;
            app.clear_join_error();
        }
        ImGui::PushTextWrapPos(0);
        if (!persistent) {
            text_meta("Удалится через 10 мин после выхода всех");
        } else if (app.room().server_supports("persistent_rooms")) {
            text_meta("Сохраняется на сервере, даже когда внутри никого нет");
        } else {
            text_meta("Сервер не поддерживает постоянные комнаты — создастся временная");
        }
        ImGui::PopTextWrapPos();
        ImGui::SetNextItemWidth(inner);
        ImGui::InputTextWithHint("##sw_create_name", "Название комнаты", state.m_switcher_create_name.data(),
                                 state.m_switcher_create_name.size());
        const float create_w = std::max(scaled(tok::field_sm) * 0.75f, button_w("Создать") + scaled(tok::space_md));
        ImGui::SetNextItemWidth(std::max(1.0f, inner - create_w - gap));
        const bool enter = ImGui::InputTextWithHint("##sw_create_pw", "Пароль (необязательно)",
                                                    state.m_switcher_create_pw.data(), state.m_switcher_create_pw.size(),
                                                    ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0, gap);
        const bool clicked =
            persistent ? accent_button("Создать", ImVec2(create_w, 0)) : ImGui::Button("Создать", ImVec2(create_w, 0));
        if (clicked || enter) {
            client::create_room_options_t options;
            options.m_name = state.m_switcher_create_name.data();
            options.m_password = state.m_switcher_create_pw.data();
            options.m_visibility =
                state.m_switcher_create_public ? visibility_t::public_room : visibility_t::private_room;
            options.m_persistent = persistent;
            app.clear_join_error();
            app.create_room(options);
        }
        toggle_row("##sw_create_public", "Публичная (видна в списке комнат)", &state.m_switcher_create_public);
        if (!app.join_error().empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
            push_role(text_role_t::meta);
            ImGui::PushTextWrapPos(0);
            ImGui::TextUnformatted(app.join_error().c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopFont();
            ImGui::PopStyleColor();
        }
    }

    if (close_popup) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace

bool main_needs_animation(app_t& app, const main_ui_state_t& state) {
    const auto phase = app.playback().phase();
    const bool loading = app.room().current_item() &&
                         (phase == client::local_phase_t::resolving || phase == client::local_phase_t::loading);
    // Индикатор загрузки на плитке эфира или предпросмотра своего эфира, пока нет первого кадра.
    const auto loading_phase = [](const auto& w) {
        return w->phase() == client::broadcast_phase_t::starting ||
               w->phase() == client::broadcast_phase_t::connecting;
    };
    const bool fs_watch_loading = [&] {
        if (!state.m_fullscreen || !state.m_fullscreen_watch) {
            return false;
        }
        const auto* w = app.broadcasts().find(*state.m_fullscreen_watch);
        return w && loading_phase(w);
    }();
    const bool tile_loading = (state.m_section == room_section_t::streams && !state.m_fullscreen &&
                               (std::ranges::any_of(app.broadcasts().watches(), loading_phase) ||
                                (app.broadcast_layout().has_own_stream() && !state.m_own_preview_frame.m_valid))) ||
                              fs_watch_loading;
    return loading || tile_loading || live_needs_animation(app) || app.adding() || app.search().m_busy || app.deps().m_installing || app.deps().m_checking ||
           app.background_upload().m_busy || app.backdrop().animating(ImGui::GetTime()) ||
           (state.m_section == room_section_t::streamers && app.streamers().checking()) ||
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

    const auto active_fullscreen_watch = [&]() -> std::optional<uint64_t> {
        if (!state.m_fullscreen_watch) {
            return std::nullopt;
        }
        const uint64_t id = *state.m_fullscreen_watch;
        if (!app.broadcasts().find(id) || app.broadcast_layout().detached(client::tile_id_t::broadcast(id))) {
            return std::nullopt;
        }
        return id;
    };
    if (!app.room().in_room()) {
        state.m_ui_room_id.clear();
        state.m_hovered_watch.reset();
        if (state.m_fullscreen_watch) {
            state.m_fullscreen_watch.reset();
            if (state.m_fullscreen) {
                requests.m_exit_fullscreen = true;
            }
        }
        state.m_section = room_section_t::watch; // в следующую комнату — с общего просмотра
        state.m_queue_view = queue_view_t::queue;
        state.m_deferred_filter[0] = '\0';
        state.m_expanded_deferred.clear();
        state.m_history_search[0] = '\0';
        state.m_streamer_input[0] = '\0';
        state.m_streamer_filter.clear();
        state.m_streamer_error.clear();
        draw_top_bar(app, state, requests);
        ImGui::BeginChild("##lobby_scroll", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
        draw_lobby(app, state);
        ImGui::EndChild();
    } else {
        const std::string& room_id = app.room().room().m_room_id;
        if (state.m_ui_room_id != room_id) {
            if (!state.m_ui_room_id.empty()) {
                // Прямое переключение комнаты: сбрасываем диалоги и поиск прошлой комнаты.
                state.m_room_settings_open = false;
                state.m_bg_draft.reset();
                state.m_claim_open = false;
                state.m_companion_open = false;
                state.m_history_search[0] = '\0';
                state.m_streamer_input[0] = '\0';
                state.m_streamer_filter.clear();
                state.m_streamer_error.clear();
                state.m_fullscreen_watch.reset();
                state.m_hovered_watch.reset();
                state.m_section = room_section_t::watch;
                state.m_queue_view = queue_view_t::queue;
                state.m_deferred_filter[0] = '\0';
                state.m_expanded_deferred.clear();
                state.m_switcher_pw_room.clear();
                state.m_switcher_pw[0] = '\0';
                state.m_switcher_action = room_switcher_action_t::none;
                state.m_switcher_filter[0] = '\0';
                state.m_switcher_join_target[0] = '\0';
                state.m_switcher_join_pw[0] = '\0';
                state.m_switcher_create_name[0] = '\0';
                state.m_switcher_create_pw[0] = '\0';
                if (ImGui::IsPopupOpen("##room_switcher")) {
                    ImGui::ClosePopupToLevel(0, false);
                }
            }
            state.m_ui_room_id = room_id;
        }
        if (state.m_fullscreen && state.m_fullscreen_watch) {
            state.m_hovered_watch.reset();
            if (const auto id = active_fullscreen_watch()) {
                draw_broadcast_fullscreen(app, state, *id, requests);
            } else {
                requests.m_exit_fullscreen = true;
                draw_room(app, state, frame, requests);
            }
        } else if (state.m_fullscreen) {
            state.m_hovered_watch.reset();
            draw_video_area(app, state, frame, requests, ImGui::GetContentRegionAvail());
        } else {
            if (state.m_fullscreen_watch && !active_fullscreen_watch()) {
                state.m_fullscreen_watch.reset();
            }
            draw_room(app, state, frame, requests);
        }
    }
    if (app.room().in_room()) {
        const bool in_streams = state.m_section == room_section_t::streams && streams_section_available(app);
        const bool in_streamers = state.m_section == room_section_t::streamers && streamers_section_available(app);
        const bool empty_stage = app.broadcast_layout().m_order.empty();
        app.set_streamers_view_active(in_streamers);
        app.set_activity_context({
            .m_in_watch = !in_streams && !in_streamers,
            .m_shared_visible = app.broadcast_layout().has_shared() || state.m_in_pip,
            .m_streams_hub_visible = in_streams && (empty_stage || state.m_streams_list_visible),
            .m_fullscreen = state.m_fullscreen,
        });
    } else {
        app.set_streamers_view_active(false);
    }
    handle_shortcuts(app, state, requests);
    draw_room_switcher_popup(app, state);
    draw_room_settings(app, state, requests);
    draw_live_dialog(app, state);
    draw_settings(app, state, requests);
    draw_toasts(app, state, requests);
    ImGui::End();
    ImGui::PopStyleColor(2);
}

} // namespace ph::ui
