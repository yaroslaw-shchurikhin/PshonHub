#include "ui/theme.hpp"
#include "ui/views.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdlib>
#include <format>
#include <span>

namespace ph::ui {

namespace {

#if PH_HAVE_LIVE

constexpr const char* k_dialog = "Трансляция";
constexpr const char* k_p2p_notice =
    "Трансляции идут напрямую между участниками (P2P): автор и зрители узнают IP-адреса друг друга. "
    "Сервер комнат видео не получает. Ничего не записывается.";

std::string format_bps(int64_t bps) {
    if (bps >= 1'000'000) {
        return std::format("{:.1f} Мбит/с", static_cast<double>(bps) / 1e6);
    }
    return std::format("{} кбит/с", bps / 1000);
}

std::string stream_meta(const protocol::stream_info_t& s) {
    std::string meta;
    if (s.m_width > 0 && s.m_height > 0) {
        meta = std::format("{}×{}", s.m_width, s.m_height);
    }
    if (s.m_fps > 0) {
        meta += std::format("{}{:g} к/с", meta.empty() ? "" : " · ", s.m_fps);
    }
    if (!s.m_codec.empty()) {
        std::string codec = s.m_codec;
        std::ranges::transform(codec, codec.begin(), [](char c) { return static_cast<char>(std::toupper(c)); });
        meta += (meta.empty() ? "" : " · ") + codec;
    }
    if (s.m_hdr) {
        meta += " · HDR";
    }
    if (!s.m_audio) {
        meta += " · без звука";
    }
    return meta;
}

std::string viewers_text(size_t n) {
    const size_t mod10 = n % 10;
    const size_t mod100 = n % 100;
    const char* word = (mod10 == 1 && mod100 != 11)                               ? "зритель"
                       : (mod10 >= 2 && mod10 <= 4 && (mod100 < 12 || mod100 > 14)) ? "зрителя"
                                                                                    : "зрителей";
    return std::format("{} {}", n, word);
}

std::string member_name(app_t& app, const std::string& id) {
    const auto* m = app.room().member(id);
    return m ? m->m_name : std::string("участник");
}

const char* codec_label(live::codec_preference_t c) {
    switch (c) {
    case live::codec_preference_t::automatic: return "Автоматически";
    case live::codec_preference_t::av1: return "AV1";
    case live::codec_preference_t::hevc: return "HEVC (H.265)";
    case live::codec_preference_t::h264: return "H.264";
    }
    return "";
}

const char* mode_label(live::quality_mode_t m) {
    switch (m) {
    case live::quality_mode_t::low_latency: return "Минимальная задержка";
    case live::quality_mode_t::balanced: return "Баланс";
    case live::quality_mode_t::quality: return "Качество";
    }
    return "";
}

const char* kind_group(capture::source_kind_t kind) {
    switch (kind) {
    case capture::source_kind_t::display: return "Экраны";
    case capture::source_kind_t::window: return "Окна";
    case capture::source_kind_t::application: return "Приложения";
    case capture::source_kind_t::portal: return "Выбор системы";
    }
    return "";
}

std::string source_label(const capture::source_t& s) {
    std::string label = s.m_title.empty() ? s.m_app : s.m_title;
    if (s.m_kind == capture::source_kind_t::window && !s.m_app.empty() && s.m_app != s.m_title) {
        label = s.m_app + " — " + label;
    }
    if (s.m_width > 0) {
        label += std::format("  ({}×{}{})", s.m_width, s.m_height,
                             s.m_refresh > 0 ? std::format(", {:g} Гц", s.m_refresh) : std::string());
    }
    return label;
}

bool test_source_enabled() {
    return std::getenv("PSHONHUB_LIVE_TEST") != nullptr;
}

// Источники, которые умеет выбранный способ захвата (окна — только если ОС это позволяет и т. д.).
std::vector<capture::source_t> usable_sources(const client::live_caps_t& caps) {
    std::vector<capture::source_t> out;
    for (const auto& s : caps.m_sources) {
        const bool ok = (s.m_kind == capture::source_kind_t::display && caps.m_backend.m_displays) ||
                        (s.m_kind == capture::source_kind_t::window && caps.m_backend.m_windows) ||
                        (s.m_kind == capture::source_kind_t::application && caps.m_backend.m_applications) ||
                        s.m_kind == capture::source_kind_t::portal;
        if (ok) {
            out.push_back(s);
        }
    }
    if (test_source_enabled()) {
        static const auto test_sources = capture::make_test_backend()->list_sources();
        if (test_sources) {
            out.insert(out.end(), test_sources->begin(), test_sources->end());
        }
    }
    return out;
}

const capture::source_t* find_source(const std::vector<capture::source_t>& sources, const std::string& id) {
    const auto it = std::ranges::find_if(sources, [&](const auto& s) { return s.m_id == id; });
    return it == sources.end() ? nullptr : &*it;
}

// Строка расширенных параметров: подпись в колонке слева, элемент — до правого края.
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

client::live_start_options_t options_from_settings(app_t& app, const main_ui_state_t& state, const capture::source_t* source) {
    const auto& s = app.settings();
    client::live_start_options_t o;
    o.m_source_id = state.m_live_source;
    o.m_name = state.m_live_name.data();
    o.m_fps = s.m_live_fps;
    if (s.m_live_height > 0 && source && source->m_height > s.m_live_height) {
        o.m_height = s.m_live_height & ~1;
        o.m_width = static_cast<int>(std::lround(static_cast<double>(source->m_width) * o.m_height / source->m_height)) & ~1;
    }
    o.m_bitrate = static_cast<int64_t>(s.m_live_bitrate_kbps) * 1000;
    o.m_codec = live::parse_codec_preference(s.m_live_codec).value_or(live::codec_preference_t::automatic);
    o.m_encoder = s.m_live_encoder;
    o.m_hardware = s.m_live_hardware;
    o.m_mode = live::parse_quality_mode(s.m_live_mode).value_or(live::quality_mode_t::balanced);
    o.m_hdr = s.m_live_hdr && source && source->m_hdr;
    o.m_audio = s.m_live_audio == "none"          ? capture::audio_mode_t::none
                : s.m_live_audio == "application" ? capture::audio_mode_t::application
                                                  : capture::audio_mode_t::system;
    o.m_audio_app = state.m_live_audio_app;
    o.m_include_own_audio = state.m_live_include_own_audio;
    o.m_audio_bitrate = s.m_live_audio_kbps * 1000;
    o.m_cursor = s.m_live_cursor;
    o.m_relay_only = s.m_live_relay_only;
    return o;
}

void draw_sender_diagnostics(client::live_service_t& live) {
    const auto& st = live.sender_stats();
    const auto& options = live.options();
    const char* audio = options.m_audio == capture::audio_mode_t::none ? "Без звука"
                        : options.m_audio == capture::audio_mode_t::application ? "Звук выбранного приложения"
                        : options.m_include_own_audio ? "Звук системы, включая PshonHub"
                                                      : "Звук системы без PshonHub";
    text_dim(audio);
    text_dim(std::format("Захват: {:.0f} к/с (без изменений {:.0f}), {}×{} · исходящий поток {} (измерено) · звук {}",
                         st.m_capture_fps, st.m_unchanged_fps, st.m_capture_width, st.m_capture_height,
                         format_bps(st.m_outgoing_bps), format_bps(st.m_audio_bps)));
    if (!st.m_active) {
        text_dim("Кодирование приостановлено: нет зрителей с видео");
    }
    for (const auto& g : st.m_groups) {
        // «Потолок» — качество с ограничением битрейта: цель здесь верхняя граница, а не ожидаемый поток.
        text_dim(std::format("{} · {} {}{} · {}×{} · {:.0f} к/с · кадр {:.1f} мс · {} {} / факт {} · {}",
                             live::display_name(g.m_codec), g.m_encoder_label, g.m_hardware ? "(аппаратно)" : "(процессор)",
                             g.m_zero_copy ? ", без копирования" : "", g.m_width, g.m_height, g.m_encoded_fps,
                             g.m_encode_ms, g.m_capped ? "потолок" : "цель", format_bps(g.m_target_bps),
                             format_bps(g.m_actual_bps),
                             viewers_text(static_cast<size_t>(g.m_viewers))));
        if (g.m_dropped_frames > 0) {
            text_dim(std::format("  кадров пропущено (кодировщик занят): {}", g.m_dropped_frames));
        }
        if (!g.m_error.empty()) {
            ImGui::TextColored(palette().m_danger, "%s", g.m_error.c_str());
        }
    }
    for (const auto& v : st.m_viewers) {
        std::string line = std::format("{} · {} · {}", v.m_id, live::to_string(v.m_peer.m_state),
                                       v.m_peer.m_route == live::route_t::relay ? "через TURN" : "напрямую");
        if (v.m_peer.m_ipv6) {
            line += " · IPv6";
        }
        if (v.m_peer.m_rtt_ms >= 0) {
            line += std::format(" · RTT {} мс", v.m_peer.m_rtt_ms);
        }
        line += std::format(" · {} · {}", v.m_video ? v.m_codec : std::string("только звук"),
                            v.m_estimate_bps > 0 ? "канал ≈" + format_bps(v.m_estimate_bps) + " (оценка)" : "канал —");
        if (v.m_loss > 0) {
            line += std::format(" · потери {:.1f}%", v.m_loss * 100);
        }
        if (v.m_latency_ms >= 0) {
            line += std::format(" · задержка ≈{:.0f} мс (оценка)", v.m_latency_ms);
        }
        text_dim(line);
    }
}

#endif

} // namespace

#if PH_HAVE_LIVE
client::live_start_options_t live_options_from_settings(app_t& app, const main_ui_state_t& state,
                                                        const capture::source_t* source) {
    return options_from_settings(app, state, source);
}
#endif

bool streams_section_available(app_t& app) {
    return app.room().in_room() && app.room().server_supports("live");
}

namespace {

constexpr const char* k_streams_list = "Эфиры комнаты###streams_list";

#if PH_HAVE_LIVE
// Единая карточка эфира для хаба на пустой сцене и оверлей-панели «Все эфиры».
void draw_stream_card(app_t& app, const protocol::stream_info_t& s, const std::optional<std::string>& room_stream,
                      float width, bool in_drawer) {
    auto& room = app.room();
    const palette_t& p = palette();
    auto* live = app.live();
    if (!live) {
        return;
    }
    using client::stream_action_t;
    const bool own = s.m_owner == room.member_id();
    const auto* watch = app.broadcasts().find_stream(s.m_id);
    const bool on_stage = (own && app.broadcast_layout().has_own_stream()) ||
                          (watch && !app.broadcast_layout().detached(client::tile_id_t::broadcast(watch->id())));
    const bool detached = watch && app.broadcast_layout().detached(client::tile_id_t::broadcast(watch->id()));
    const bool shown_all = room_stream && *room_stream == s.m_id;

    const float pad = scaled(tok::space_md);
    const float gap = scaled(tok::space_sm);
    const float btn_h = scaled(tok::stream_card_btn_h);
    const float menu_sz = scaled(tok::stream_card_btn_h);
    const ImVec4 card_bg = in_drawer ? p.m_elevated : panel_color();
    const ImVec4 card_border = (on_stage || detached) ? p.m_accent : p.m_border;

    ImGui::PushID(s.m_id.c_str());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, card_bg);
    ImGui::PushStyleColor(ImGuiCol_Border, card_border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, scaled(tok::radius_lg));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, scaled(tok::line));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));

    const ImGuiChildFlags cflags = ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened;
    if (ImGui::BeginChild("##stream_card", ImVec2(width, 0), cflags, ImGuiWindowFlags_NoScrollbar)) {
        const float inner_w = ImGui::GetContentRegionAvail().x;
        const auto show_all_st = app.stream_action_state(stream_action_t::show_to_all, s.m_id);
        const auto stop_st = app.stream_action_state(stream_action_t::stop, s.m_id);
        const bool has_menu = show_all_st.m_visible || stop_st.m_visible;

        // Шапка: красная точка, название и меню вторичных действий «⋯».
        const float title_max = std::max(scaled(tok::row_text_min_w),
                                         inner_w - scaled(tok::dot_r) * 2 - gap - (has_menu ? menu_sz + gap : 0.0f));
        push_role(text_role_t::body_strong);
        status_dot(color(p.m_danger));
        ImGui::SameLine(0, gap);
        text_ellipsis(s.m_name, title_max);
        ImGui::PopFont();

        if (has_menu) {
            ImGui::SameLine(0, gap);
            ImGui::SetCursorPosX(pad + inner_w - menu_sz);
            if (menu_button("##card_menu", "Ещё действия",
                            {.m_size = tok::stream_card_btn_h, .m_icon = tok::icon_sm})) {
                if (show_all_st.m_visible) {
                    if (ImGui::MenuItem("Показать всем", nullptr, shown_all, show_all_st.m_enabled)) {
                        app.run_stream_action(stream_action_t::show_to_all, s.m_id);
                    }
                    if (show_all_st.m_reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("%s", show_all_st.m_reason);
                    }
                }
                if (stop_st.m_visible) {
                    if (ImGui::MenuItem("Остановить эфир", nullptr, false, stop_st.m_enabled)) {
                        app.run_stream_action(stream_action_t::stop, s.m_id);
                    }
                    if (stop_st.m_reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("%s", stop_st.m_reason);
                    }
                }
                ImGui::EndPopup();
            }
        }

        // Метаданные: автор, зрители и параметры потока.
        std::string info = std::format("{} · {}", own ? std::string("ваш эфир") : member_name(app, s.m_owner),
                                       viewers_text(s.m_viewers.size()));
        if (const std::string meta = stream_meta(s); !meta.empty()) {
            info += " · " + meta;
        }
        push_role(text_role_t::meta);
        ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
        text_ellipsis(info, inner_w);
        ImGui::PopStyleColor();
        ImGui::PopFont();

        // Компактные бейджи состояния.
        std::vector<std::pair<std::string, bool>> badges;
        if (on_stage) {
            badges.emplace_back(own ? "Предпросмотр на сцене" : "На сцене", true);
        } else if (detached) {
            badges.emplace_back("В отдельном окне", true);
        }
        if (shown_all) {
            badges.emplace_back("Показывается всем", false);
        }
        if (!badges.empty()) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            push_role(text_role_t::tab);
            const float bh = ImGui::GetTextLineHeight() + scaled(tok::space_xs);
            for (size_t i = 0; i < badges.size(); ++i) {
                if (i > 0) {
                    ImGui::SameLine(0, scaled(tok::space_xs));
                }
                const auto& [label, is_accent] = badges[i];
                const float bw = ImGui::CalcTextSize(label.c_str()).x + scaled(tok::space_sm) * 2;
                const ImVec2 bmin = ImGui::GetCursorScreenPos();
                const ImVec2 bmax(bmin.x + bw, bmin.y + bh);
                dl->AddRectFilled(bmin, bmax, color(is_accent ? p.m_accent : p.m_border, is_accent ? 0.16f : 0.45f),
                                  scaled(tok::radius_sm));
                dl->AddText(ImVec2(bmin.x + scaled(tok::space_sm), bmin.y + scaled(tok::space_hair)),
                            color(is_accent ? p.m_accent : p.m_text_dim), label.c_str());
                ImGui::Dummy(ImVec2(bw, bh));
            }
            ImGui::PopFont();
        }

        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));

        // Нижний ряд основных действий.
        if (own && live->state() != client::live_state_t::idle) {
            const bool shown = app.broadcast_layout().has_own_stream();
            const float primary_w = inner_w;
            if (ImGui::Button(shown ? "Скрыть предпросмотр" : "Показать предпросмотр", ImVec2(primary_w, btn_h))) {
                shown ? app.remove_own_stream_tile() : app.add_own_stream_tile();
            }
        } else if (on_stage && watch) {
            const float detach_w = btn_h;
            const float main_w = std::max(scaled(tok::button_w), inner_w - detach_w - gap);
            if (ImGui::Button("Не смотреть", ImVec2(main_w, btn_h))) {
                app.run_stream_action(stream_action_t::stop_watching, s.m_id);
            }
            ImGui::SameLine(0, gap);
            if (icon_button("##detach", icon_t::detach,
                            {.m_size = tok::stream_card_btn_h, .m_icon = tok::icon_sm,
                             .m_tooltip = "Вынести в отдельное окно"})) {
                app.detach_broadcast(watch->id());
            }
        } else if (detached && watch) {
            const float close_w = ImGui::CalcTextSize("Закрыть").x + scaled(tok::space_md) * 2;
            const float main_w = std::max(scaled(tok::button_w), inner_w - close_w - gap);
            if (accent_button("Вернуть на сцену", ImVec2(main_w, btn_h))) {
                app.return_broadcast(watch->id());
            }
            ImGui::SameLine(0, gap);
            if (ImGui::Button("Закрыть", ImVec2(close_w, btn_h))) {
                app.run_stream_action(stream_action_t::stop_watching, s.m_id);
            }
        } else {
            const auto watch_st = app.stream_action_state(stream_action_t::watch_here, s.m_id);
            if (watch_st.m_visible) {
                const float detach_w = btn_h;
                const float main_w = std::max(scaled(tok::button_w), inner_w - detach_w - gap);
                if (accent_button("Смотреть", ImVec2(main_w, btn_h), watch_st.m_enabled)) {
                    app.run_stream_action(stream_action_t::watch_here, s.m_id);
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("%s", watch_st.m_reason
                                                ? watch_st.m_reason
                                                : "Открыть на сцене (до двух эфиров). Комната продолжает без вас");
                }
                ImGui::SameLine(0, gap);
                if (icon_button("##open_detached", icon_t::detach,
                                {.m_size = tok::stream_card_btn_h, .m_icon = tok::icon_sm,
                                 .m_tooltip = "Открыть в отдельном окне",
                                 .m_disabled_tooltip = watch_st.m_reason,
                                 .m_disabled = !watch_st.m_enabled})) {
                    app.open_stream_detached(s.m_id);
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    ImGui::PopID();
}

// Оверлей-панель «Все эфиры» поверх сцены справа: не меняет размер плиток и текстур плееров (ADR 0029).
void draw_streams_list(app_t& app) {
    auto& room = app.room();
    const palette_t& p = palette();
    auto* live = app.live();
    if (!live) {
        return;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    const auto& streams = room.streams();

    // Шапка панели с кнопкой закрытия (заголовок выровнен по вертикальному центру кнопки).
    const float close_sz = scaled(tok::stream_card_btn_h);
    const float header_y = ImGui::GetCursorPosY();
    const float title_off = std::floor((close_sz - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::SetCursorPosY(header_y + title_off);
    push_role(text_role_t::body_strong);
    ImGui::TextUnformatted("Все эфиры комнаты");
    ImGui::PopFont();
    ImGui::SameLine(0, scaled(tok::space_sm));
    ImGui::SetCursorPosY(header_y + title_off);
    text_meta(std::format("{}", streams.size()));
    ImGui::SameLine(0, 0);
    ImGui::SetCursorPos(ImVec2(ImGui::GetStyle().WindowPadding.x + width - close_sz, header_y));
    if (icon_button("##close_streams_drawer", icon_t::close,
                    {.m_size = tok::stream_card_btn_h, .m_icon = tok::icon_sm, .m_tooltip = "Закрыть (Esc)"})) {
        ImGui::CloseCurrentPopup();
    }

    const ImVec2 sep = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(sep, ImVec2(sep.x + width, sep.y + scaled(tok::line)), color(p.m_border));
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));

    ImGui::PushTextWrapPos(0);
    if (streams.empty()) {
        text_meta("Сейчас никто не транслирует");
    } else {
        const auto* current = room.current_item();
        const auto room_stream = current ? protocol::parse_live_locator(current->m_locator) : std::nullopt;
        for (const auto& s : streams) {
            draw_stream_card(app, s, room_stream, width, true);
            ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        }
    }

    if (live->state() == client::live_state_t::live && app.settings().m_show_diagnostics &&
        disclosure("##send_diag", "Диагностика отправки")) {
        draw_sender_diagnostics(*live);
    }
    const auto diags = live->watch_diagnostics();
    if (!diags.empty() && app.settings().m_show_diagnostics && disclosure("##watch_diag", "Диагностика просмотра")) {
        for (const auto& d : diags) {
            const auto* info = room.stream(d.m_stream);
            ImGui::TextUnformatted(info ? info->m_name.c_str() : d.m_stream.c_str());
            if (!d.m_state.empty()) {
                text_meta(d.m_state);
                continue;
            }
            const auto& st = d.m_stats;
            text_meta(std::format("{} · {} {}{} · {} · {}", live::to_string(st.m_peer.m_state), st.m_remote.m_codec,
                                  st.m_remote.m_encoder, st.m_remote.m_hardware ? " (аппаратно)" : "",
                                  st.m_peer.m_route == live::route_t::relay ? "через TURN" : "напрямую",
                                  st.m_peer.m_ipv6 ? "IPv6" : "IPv4"));
            text_meta(std::format("принято {} · {:.0f} к/с · потери {:.1f}% · восстановлено {} из {} · джиттер {:.0f} мс",
                                  format_bps(st.m_receive_bps), st.m_received_fps, st.m_loss * 100, st.m_video.m_recovered,
                                  st.m_video.m_lost + st.m_video.m_recovered, st.m_video.m_jitter_ms));
            text_meta(std::format("RTT {} мс · канал ≈{} (оценка) · задержка ≈{:.0f} мс (оценка) · скорость {:.2f}",
                                  st.m_peer.m_rtt_ms, format_bps(st.m_estimate_bps), d.m_latency_ms, d.m_speed));
        }
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    notice_block(k_p2p_notice, p.m_border);
    ImGui::PopTextWrapPos();
}
#endif

// Сколько помещается в ряд над сценой: при нехватке места сначала пропадают подписи раскладки, потом
// строка состояния своего эфира, подпись общего видео, длинные подписи своего эфира и счётчика.
struct toolbar_fit_t {
    bool m_layout_labels = true;
    bool m_status = true;
    bool m_shared_label = true;
    int m_own_label = 2; // 2 — полная подпись, 1 — короткая, 0 — только иконка
    bool m_streams_label = true;
};

constexpr toolbar_fit_t k_toolbar_fits[] = {
    {true, true, true, 2, true},    {false, true, true, 2, true},    {false, false, true, 2, true},
    {false, false, false, 2, true}, {false, false, false, 1, true}, {false, false, false, 0, true},
    {false, false, false, 0, false},
};

} // namespace

void draw_streams_toolbar(app_t& app, main_ui_state_t& state, float width) {
    auto& room = app.room();
    auto& layout = app.broadcast_layout();
    const float gap = scaled(tok::space_xs);
    const float group_gap = scaled(tok::space_md);
    const float btn = scaled(tok::control_h);
    const ImVec2 origin = ImGui::GetCursorPos();
    const ImVec2 origin_screen = ImGui::GetCursorScreenPos();

    // Свой эфир: что с ним сейчас и что сделает его кнопка.
    enum class own_t { unavailable, not_allowed, idle, starting, live };
    own_t own = own_t::unavailable;
    std::string status;
#if PH_HAVE_LIVE
    auto* live = app.live();
    if (live) {
        switch (live->state()) {
        case client::live_state_t::idle: own = room.can_stream() ? own_t::idle : own_t::not_allowed; break;
        case client::live_state_t::live: {
            own = own_t::live;
            const auto* info = room.stream(live->stream_id());
            const int64_t elapsed_s = (time::steady_us() - live->started_us()) / 1'000'000;
            status = std::format("В эфире · {} · {}", viewers_text(info ? info->m_viewers.size() : 0),
                                 str::format_duration(static_cast<double>(elapsed_s)));
            break;
        }
        case client::live_state_t::preparing:
        case client::live_state_t::starting: own = own_t::starting; break;
        }
    }
#endif
    const bool running = own == own_t::live || own == own_t::starting;
    const auto own_label = [&](int level) -> std::string {
        if (level == 0) {
            return {};
        }
        switch (own) {
        case own_t::live: return level == 2 ? "Завершить эфир" : "Завершить";
        case own_t::starting: return level == 2 ? "Запуск эфира…" : "Запуск…";
        default: return level == 2 ? "Начать эфир" : "Начать";
        }
    };
    const auto own_options = [&] {
        icon_text_button_options_t o;
        o.m_icon = own == own_t::live ? std::optional<icon_t>{} : std::optional(icon_t::live);
        o.m_dot = own == own_t::live;
        o.m_live = running;
        o.m_primary = !running;
        o.m_disabled = own == own_t::unavailable || own == own_t::not_allowed;
        o.m_tooltip = own == own_t::live       ? "Завершить свой эфир"
                      : own == own_t::starting ? "Отменить запуск своего эфира"
                                               : "Начать свой эфир: выбрать экран или окно";
        o.m_disabled_tooltip = own == own_t::unavailable ? "Эта сборка PshonHub собрана без трансляций"
                                                         : "Владелец комнаты не разрешил вам трансляции";
        return o;
    };
    const size_t count = room.streams().size();
    const auto streams_options = [&] {
        icon_text_button_options_t o;
        o.m_dot = count > 0;
        o.m_chevron = true;
        o.m_active = ImGui::IsPopupOpen(k_streams_list);
        o.m_tooltip = "Эфиры комнаты: смотреть у себя, показать всем";
        return o;
    };
    const auto streams_label = [&](bool full) { return full ? std::format("Все эфиры · {}", count) : std::format("{}", count); };
    const bool shared = layout.has_shared();
    icon_text_button_options_t shared_opts{.m_icon = icon_t::film,
                                           .m_tooltip = shared ? "Убрать общее видео со своей сцены. Комната продолжает"
                                                               : "Показать видео комнаты на своей сцене рядом с эфирами"};
    shared_opts.m_active = shared;
    struct layout_button_t {
        const char* m_id;
        const char* m_label;
        icon_t m_icon;
        client::broadcast_layout_mode_t m_mode;
        const char* m_tooltip;
    };
    // Раскладка меняет только место кадров: просмотры, подписки и комната не затрагиваются.
    static constexpr layout_button_t k_layouts[] = {
        {"Главный кадр###layout_focus", "Главный кадр", icon_t::layout_focus, client::broadcast_layout_mode_t::focus,
         "Главный кадр: выбранное видео крупно, остальные — миниатюрами под ним"},
        {"Сетка###layout_grid", "Сетка", icon_t::layout_grid, client::broadcast_layout_mode_t::grid,
         "Сетка: видео рядом, одинакового размера"},
        {"Свободно###layout_free", "Свободно", icon_t::move, client::broadcast_layout_mode_t::free,
         "Свободно: двигайте кадр за верх, размер — за уголок"},
    };

    push_role(text_role_t::body);
    const auto widths = [&](const toolbar_fit_t& fit) {
        float left = 0;
        for (const auto& l : k_layouts) {
            left += icon_text_button_width(fit.m_layout_labels ? l.m_label : "", {.m_icon = l.m_icon}) + gap;
        }
        left -= gap;
        float right = icon_text_button_width(streams_label(fit.m_streams_label), streams_options()) + gap;
        right += icon_text_button_width(fit.m_shared_label ? "Общее видео" : "", shared_opts) + gap;
        if (fit.m_status && !status.empty()) {
            push_role(text_role_t::meta);
            right += ImGui::CalcTextSize(status.c_str()).x + scaled(tok::space_sm);
            ImGui::PopFont();
        }
        if (running) {
            right += btn + gap; // параметры своего эфира
            if (own == own_t::live) {
                right += btn + gap; // предпросмотр своего эфира на сцене
            }
        }
        right += icon_text_button_width(own_label(fit.m_own_label), own_options());
        return std::pair(left, right);
    };
    toolbar_fit_t fit = k_toolbar_fits[std::size(k_toolbar_fits) - 1];
    for (const auto& candidate : k_toolbar_fits) {
        const auto [left, right] = widths(candidate);
        if (left + group_gap + right <= width) {
            fit = candidate;
            break;
        }
    }
    const auto [left_w, right_w] = widths(fit);

    ImGui::SetCursorPos(origin);
    for (const auto& l : k_layouts) {
        icon_text_button_options_t o{.m_icon = l.m_icon, .m_tooltip = l.m_tooltip};
        o.m_active = layout.m_mode == l.m_mode;
        if (icon_text_button(l.m_id, fit.m_layout_labels ? l.m_label : "", o)) {
            app.set_broadcast_layout_mode(l.m_mode);
        }
        ImGui::SameLine(0, gap);
    }

    ImGui::SetCursorPos(ImVec2(origin.x + std::max(left_w + group_gap, width - right_w), origin.y));
    if (icon_text_button("В эфире###streams_button", streams_label(fit.m_streams_label), streams_options())) {
        ImGui::OpenPopup(k_streams_list);
    }
    const float list_top = ImGui::GetItemRectMax().y + gap;
    if (state.m_streams_list_open) {
        state.m_streams_list_open = false;
        ImGui::OpenPopup(k_streams_list);
    }
    ImGui::SameLine(0, gap);
    // Общее видео на своей сцене — тот же плеер комнаты, команды комнате отсюда не уходят.
    if (icon_text_button(shared ? "Убрать общее видео###shared_tile" : "Добавить общее видео###shared_tile",
                         fit.m_shared_label ? "Общее видео" : "", shared_opts)) {
        shared ? app.remove_shared_tile() : app.add_shared_tile();
    }
    ImGui::SameLine(0, gap);
    if (fit.m_status && !status.empty()) {
        push_role(text_role_t::meta);
        ImGui::SetCursorPosY(origin.y + std::floor((btn - ImGui::GetTextLineHeight()) * 0.5f));
        text_dim(status);
        ImGui::PopFont();
        ImGui::SameLine(0, scaled(tok::space_sm));
        ImGui::SetCursorPosY(origin.y);
    }
#if PH_HAVE_LIVE
    if (own == own_t::live) {
        const bool own_shown = layout.has_own_stream();
        icon_button_options_t eye_opts{
            .m_tooltip = own_shown ? "Скрыть предпросмотр своего эфира со сцены"
                                   : "Показать предпросмотр своего эфира на сцене",
            .m_active = own_shown};
        if (icon_button(own_shown ? "Скрыть предпросмотр своего эфира###own_stream_preview"
                                  : "Показать предпросмотр своего эфира###own_stream_preview",
                        own_shown ? icon_t::eye : icon_t::eye_off, eye_opts)) {
            own_shown ? app.remove_own_stream_tile() : app.add_own_stream_tile();
        }
        ImGui::SameLine(0, gap);
    }
    if (running) {
        if (icon_button("Параметры своего эфира###own_stream_params", icon_t::sliders,
                        {.m_tooltip = "Параметры своего эфира"})) {
            state.m_live_open = true;
        }
        ImGui::SameLine(0, gap);
    }
#endif
    auto own_opts = own_options();
    const std::string own_tip = status.empty() ? std::string() : status + "\nЗавершить свой эфир";
    if (!own_tip.empty() && !fit.m_status) {
        own_opts.m_tooltip = own_tip.c_str();
    }
    if (icon_text_button(running ? "Завершить свой эфир###own_stream" : "Начать свой эфир###own_stream",
                         own_label(fit.m_own_label), own_opts)) {
#if PH_HAVE_LIVE
        if (running) {
            live->stop();
        } else {
            state.m_live_open = true;
        }
#endif
    }
    ImGui::PopFont();

    // Оверлей-панель «Все эфиры» — справа поверх сцены на всю её высоту: плитки и текстуры не сдвигаются.
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float margin = scaled(tok::space_sm);
    const float list_w = std::min(scaled(tok::streams_list_w), viewport->WorkSize.x - margin * 2);
    const float list_h = std::max(btn * 4, viewport->WorkPos.y + viewport->WorkSize.y - list_top - margin);
    ImGui::SetNextWindowPos(ImVec2(origin_screen.x + width, list_top), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(list_w, std::min(list_h, btn * 5)), ImVec2(list_w, list_h));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, palette().m_panel);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(tok::space_md), scaled(tok::space_md)));
    const bool list_open = ImGui::BeginPopup(k_streams_list);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    state.m_streams_list_visible = list_open;
    if (list_open) {
#if PH_HAVE_LIVE
        draw_streams_list(app);
#else
        ImGui::PushTextWrapPos(0);
        text_dim("Эта сборка PshonHub собрана без трансляций.");
        ImGui::PopTextWrapPos();
#endif
        ImGui::EndPopup();
    }
    ImGui::SetCursorPos(ImVec2(origin.x, origin.y + btn));
    ImGui::Dummy(ImVec2(0, 0));
}

void draw_streams_stage_empty(app_t& app, main_ui_state_t& state, ImVec2 min, ImVec2 max) {
    auto& room = app.room();
    const palette_t& p = palette();
    const float pad = scaled(tok::space_lg);
    const float gap = scaled(tok::space_md);
    const float stage_w = std::max(1.0f, max.x - min.x);
    const float stage_h = std::max(1.0f, max.y - min.y);

    ImGui::SetCursorScreenPos(min);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    if (ImGui::BeginChild("##streams_hub", ImVec2(stage_w, stage_h),
                          ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
                          ImGuiWindowFlags_NoBackground)) {
        const float avail_w = ImGui::GetContentRegionAvail().x;
        const auto* current = room.current_item();
        const auto room_stream = current ? protocol::parse_live_locator(current->m_locator) : std::nullopt;

        // Верхняя плашка текущего видео комнаты (если что-то выбрано в «Смотреть вместе»).
        if (current) {
            const bool playing = !room.room().m_playback.m_timeline.m_paused;
            const std::string title = current->m_title.empty() ? current->m_locator : current->m_title;
            const float btn_h = scaled(tok::stream_card_btn_h);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, panel_color());
            ImGui::PushStyleColor(ImGuiCol_Border, p.m_border);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, scaled(tok::radius_lg));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, scaled(tok::line));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(scaled(tok::space_md), scaled(tok::space_sm) + scaled(tok::space_hair)));
            if (ImGui::BeginChild("##hub_room_banner", ImVec2(avail_w, 0),
                                  ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened,
                                  ImGuiWindowFlags_NoScrollbar)) {
                const float bw = ImGui::GetContentRegionAvail().x;
                const float go_w = ImGui::CalcTextSize("Перейти").x + scaled(tok::space_md) * 2;
                const float add_w = ImGui::CalcTextSize("На сцену").x + scaled(tok::space_md) * 2;
                const float actions_w = go_w + scaled(tok::space_sm) + add_w;
                const float icon_box = scaled(tok::stream_card_btn_h);
                const float text_max = std::max(scaled(tok::row_text_min_w), bw - icon_box - actions_w - gap * 2);

                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 ib_min = ImGui::GetCursorScreenPos();
                const ImVec2 ib_max(ib_min.x + icon_box, ib_min.y + icon_box);
                dl->AddRectFilled(ib_min, ib_max, color(playing ? p.m_accent : p.m_border, playing ? 0.16f : 0.4f),
                                  scaled(tok::radius_md));
                const float isz = scaled(tok::icon_sm);
                draw_icon(dl, playing ? icon_t::play : icon_t::pause,
                          ImVec2(ib_min.x + (icon_box - isz) * 0.5f, ib_min.y + (icon_box - isz) * 0.5f), isz,
                          color(playing ? p.m_accent : p.m_text_dim));
                ImGui::Dummy(ImVec2(icon_box, icon_box));

                ImGui::SameLine(0, scaled(tok::space_md));
                ImGui::BeginGroup();
                text_meta(playing ? "Сейчас в «Смотреть вместе» · играет" : "Сейчас в «Смотреть вместе» · на паузе");
                push_role(text_role_t::body_strong);
                text_ellipsis(title, text_max);
                ImGui::PopFont();
                ImGui::EndGroup();

                ImGui::SameLine(0, gap);
                ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x + bw - actions_w);
                if (ImGui::Button("Перейти", ImVec2(go_w, btn_h))) {
                    state.m_section = room_section_t::watch;
                }
                ImGui::SameLine(0, scaled(tok::space_sm));
                if (ImGui::Button("На сцену", ImVec2(add_w, btn_h))) {
                    app.add_shared_tile();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);
            ImGui::Dummy(ImVec2(0, scaled(tok::space_md)));
        }

        const auto& streams = room.streams();
        if (!streams.empty()) {
            push_role(text_role_t::section);
            ImGui::TextUnformatted("Сейчас в эфире");
            ImGui::PopFont();
            ImGui::SameLine(0, scaled(tok::space_sm));
            text_meta(std::format("{} · выберите эфир, чтобы открыть на сцене", streams.size()));
            ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));

            // Адаптивная сетка карточек (1–3 колонки по ширине сцены).
            const int cols = std::clamp(static_cast<int>((avail_w + gap) / (scaled(tok::stream_card_min_w) + gap)), 1, 3);
            const float card_w = std::floor((avail_w - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols));
#if PH_HAVE_LIVE
            for (size_t i = 0; i < streams.size(); ++i) {
                if (i % static_cast<size_t>(cols) != 0) {
                    ImGui::SameLine(0, gap);
                } else if (i > 0) {
                    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
                }
                draw_stream_card(app, streams[i], room_stream, card_w, false);
            }
#else
            text_dim("Эта сборка PshonHub собрана без трансляций.");
#endif
        } else {
            // Эфиров нет — аккуратная заглушка по центру оставшегося места.
            const float rest_h = ImGui::GetContentRegionAvail().y;
            const std::string text = "Сейчас никто не транслирует";
            const bool can_start =
#if PH_HAVE_LIVE
                room.can_stream() && app.live() && app.live()->state() == client::live_state_t::idle;
#else
                false;
#endif
            const float button_h = can_start ? ImGui::GetFrameHeight() + scaled(tok::space_md) : 0.0f;
            const float block_h = ImGui::GetTextLineHeight() + button_h;
            if (rest_h > block_h) {
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (rest_h - block_h) * 0.45f);
            }
            const float tw = ImGui::CalcTextSize(text.c_str()).x;
            ImGui::SetCursorPosX(pad + std::max(0.0f, (avail_w - tw) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Text, p.m_text_dim);
            ImGui::TextUnformatted(text.c_str());
            ImGui::PopStyleColor();
            if (can_start) {
                ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
                const char* label = "Начать свой эфир";
                const float bw = std::max(scaled(tok::button_w),
                                          ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2);
                ImGui::SetCursorPosX(pad + std::max(0.0f, (avail_w - bw) * 0.5f));
                if (accent_button(label, ImVec2(bw, 0))) {
                    state.m_live_open = true;
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

namespace {

enum class tile_action_t { none, toggle_main, remove, detach, fullscreen, toggle_pip, hide_own, toggle_on_top, return_to_room };

struct rect_t {
    ImVec2 m_min;
    ImVec2 m_max;
    float w() const { return m_max.x - m_min.x; }
    float h() const { return m_max.y - m_min.y; }
};

// Кадр с исходными пропорциями (неизвестны — 16:9), вписанный в box целиком и по центру.
rect_t fit_picture(rect_t box, int video_w, int video_h) {
    const float ar = video_w > 0 && video_h > 0 ? static_cast<float>(video_w) / static_cast<float>(video_h) : 16.0f / 9.0f;
    float w = box.w();
    float h = w / ar;
    if (h > box.h()) {
        h = box.h();
        w = h * ar;
    }
    w = std::max(1.0f, std::floor(w));
    h = std::max(1.0f, std::floor(h));
    const ImVec2 min(std::floor(box.m_min.x + (box.w() - w) * 0.5f), std::floor(box.m_min.y + (box.h() - h) * 0.5f));
    return {min, ImVec2(min.x + w, min.y + h)};
}

// Подпись в кадре: имя, точка эфира или иконка без звука. Видна всегда, мышь не перехватывает.
void draw_video_label(rect_t frame, std::string_view text, bool muted, bool compact, const std::string& tooltip,
                      bool live_dot = false) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    push_role(compact ? text_role_t::tab : text_role_t::meta);
    const float inset = scaled(compact ? tok::space_xs : tok::space_sm);
    const float pad_x = scaled(compact ? tok::space_xs : tok::space_sm);
    const float pad_y = scaled(compact ? tok::space_hair : tok::space_xs);
    const float line = ImGui::GetTextLineHeight();
    const float dot_r = live_dot ? scaled(tok::dot_r) : 0.0f;
    const float glyph = muted ? std::min(scaled(tok::icon_sm), line) : (live_dot ? dot_r * 2.0f : 0.0f);
    const float glyph_gap = (muted || live_dot) ? scaled(tok::space_xs) : 0.0f;
    const float text_w = ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
    const float max_w = frame.w() - inset * 2;
    const float w = std::min(max_w, pad_x * 2 + glyph + glyph_gap + text_w);
    const float h = line + pad_y * 2;
    if (w <= pad_x * 2 + glyph || h > frame.h() - inset * 2) {
        ImGui::PopFont();
        return;
    }
    const ImVec2 min(frame.m_min.x + inset, frame.m_max.y - inset - h);
    const ImVec2 max(min.x + w, min.y + h);
    dl->AddRectFilled(min, max, color(p.m_overlay), scaled(tok::radius_sm));
    float x = min.x + pad_x;
    if (muted) {
        draw_icon(dl, icon_t::mute, ImVec2(x, min.y + (h - glyph) * 0.5f), glyph, color(p.m_on_video));
        x += glyph + glyph_gap;
    } else if (live_dot) {
        dl->AddCircleFilled(ImVec2(x + dot_r, min.y + h * 0.5f), dot_r, color(p.m_danger), 12);
        x += glyph + glyph_gap;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_on_video);
    ImGui::RenderTextEllipsis(dl, ImVec2(x, min.y + pad_y), ImVec2(max.x - pad_x, max.y - pad_y), max.x - pad_x,
                              text.data(), text.data() + text.size(), nullptr);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (!tooltip.empty() && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
        ImGui::IsMouseHoveringRect(min, max) && !ImGui::IsAnyItemActive()) {
        ImGui::SetTooltip("%s", tooltip.c_str());
    }
}

// Управление поверх кадра: появляется при движении указателя над кадром, остаётся, пока указатель над
// кнопками или на них клавиатурный фокус, и гаснет после покоя. Всё, что нарисовано между созданием и
// finish(), гаснет вместе (непрозрачность вершин этого отрезка списка отрисовки). Кнопки есть и скрытыми:
// до них доходит Tab. Щелчок по скрытому управлению только показывает его.
class video_overlay_t {
public:
    video_overlay_t(video_overlay_state_t& state, rect_t frame, int64_t now_ms) : m_state(state), m_now_ms(now_ms) {
        const ImGuiIO& io = ImGui::GetIO();
        m_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                    ImGui::IsMouseHoveringRect(frame.m_min, frame.m_max, false);
        const bool moved = io.MousePos.x != state.m_last_mouse.x || io.MousePos.y != state.m_last_mouse.y;
        const bool clicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right);
        if (m_hovered && (moved || clicked || io.MouseWheel != 0)) {
            state.m_awake_until_ms = now_ms + idle_ms();
        }
        state.m_last_mouse = io.MousePos;
        m_interactive = state.m_alpha > 0 || state.m_focused || !(m_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left));
        m_dl = ImGui::GetWindowDrawList();
        m_vtx_start = m_dl->VtxBuffer.Size;
    }

    // false — кадр «щелчка-пробуждения»: кнопки в этом кадре не выводятся.
    bool interactive() const { return m_interactive; }
    bool controls_hovered() const { return m_controls_hovered || m_held; }
    void wake() { m_state.m_awake_until_ms = std::max(m_state.m_awake_until_ms, m_now_ms + idle_ms()); }
    // После каждого элемента управления: наведение, нажатие и клавиатурный фокус держат управление видимым.
    void track_item() {
        m_controls_hovered = m_controls_hovered || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        m_held = m_held || ImGui::IsItemActive();
        m_focused = m_focused || item_keyboard_focused();
    }
    void hold() { m_held = true; }

    void finish(window_requests_t& requests) {
        auto& st = m_state;
        if (m_focused) {
            st.m_awake_until_ms = std::max(st.m_awake_until_ms, m_now_ms + idle_ms());
        }
        const bool pinned = m_controls_hovered || m_held || m_focused;
        const bool visible = pinned || m_now_ms < st.m_awake_until_ms;
        float alpha = 1.0f;
        if (visible) {
            st.m_fade_from_ms = 0;
        } else if (st.m_alpha <= 0) {
            alpha = 0.0f;
        } else {
            if (st.m_fade_from_ms == 0) {
                st.m_fade_from_ms = m_now_ms;
            }
            const float hide_ms = tok::overlay_hide_seconds * 1000.0f;
            alpha = std::clamp(1.0f - static_cast<float>(m_now_ms - st.m_fade_from_ms) / hide_ms, 0.0f, 1.0f);
        }
        if (alpha < 1.0f) {
            for (int i = m_vtx_start; i < m_dl->VtxBuffer.Size; ++i) {
                ImU32& c = m_dl->VtxBuffer[i].col;
                const float a = static_cast<float>((c >> IM_COL32_A_SHIFT) & 0xFF) * alpha;
                c = (c & ~IM_COL32_A_MASK) | (static_cast<ImU32>(a + 0.5f) << IM_COL32_A_SHIFT);
            }
        }
        // Отрисовка по событиям: следующий кадр нужен только к моменту скрытия и на время угасания.
        int64_t wake = 0;
        if (visible && !pinned) {
            wake = st.m_awake_until_ms;
        } else if (!visible && alpha > 0) {
            wake = m_now_ms + 16;
        }
        if (wake > 0) {
            requests.m_redraw_at_ms = requests.m_redraw_at_ms == 0 ? wake : std::min(requests.m_redraw_at_ms, wake);
        }
        st.m_alpha = alpha;
        st.m_focused = m_focused;
    }

private:
    static int64_t idle_ms() { return static_cast<int64_t>(tok::overlay_idle_seconds * 1000.0f); }

    video_overlay_state_t& m_state;
    int64_t m_now_ms = 0;
    ImDrawList* m_dl = nullptr;
    int m_vtx_start = 0;
    bool m_hovered = false;
    bool m_interactive = true;
    bool m_controls_hovered = false;
    bool m_held = false;
    bool m_focused = false;
};

struct overlay_button_t {
    const char* m_id;          // подпись до ### — имя кнопки для навигации, не рисуется
    icon_t m_icon;
    std::string m_tooltip;
    tile_action_t m_action;
    bool m_active = false;
    const char* m_disabled = nullptr; // почему недоступно; nullptr — доступно
};

struct overlay_volume_t {
    double m_volume = 100.0;
    bool m_muted = false;
    const char* m_subject = "";
};

struct overlay_result_t {
    tile_action_t m_action = tile_action_t::none;
    bool m_grabbed = false; // свободная раскладка: взяли за полосу вне кнопок — начать перетаскивание
    bool m_toggle_sound = false;
    std::optional<double> m_volume;
};

// Полоса управления у верхнего края кадра: тёмная растушёвка, звук с ползунком (если есть) и кнопки
// справа на тёмной подложке. В свободной раскладке полоса вне кнопок — ручка перетаскивания.
overlay_result_t draw_overlay_controls(video_overlay_t& overlay, rect_t frame, std::span<const overlay_button_t> buttons,
                                       bool movable, bool focus_first,
                                       const std::optional<overlay_volume_t>& volume = std::nullopt) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float band = std::min(scaled(tok::tile_overlay_h), frame.h());
    const float btn = scaled(tok::control_h);
    const float inset = scaled(tok::space_xs);
    const float gap = scaled(tok::space_xs);
    overlay_result_t result;
    const float shade_h = std::min(frame.h(), band * tok::overlay_fade);
    dl->AddRectFilledMultiColor(frame.m_min, ImVec2(frame.m_max.x, frame.m_min.y + shade_h), color(p.m_overlay),
                                color(p.m_overlay), color(p.m_overlay, 0.0f), color(p.m_overlay, 0.0f));
    const bool has_vol = volume.has_value();
    const bool show_slider = has_vol && frame.w() >= scaled(tok::tile_volume_min_w);
    const float slider_w = show_slider ? scaled(tok::tile_volume_w) : 0.0f;
    const float vol_w = has_vol ? btn + (show_slider ? slider_w + gap : 0.0f) : 0.0f;
    const float n = static_cast<float>(buttons.size());
    const float buttons_w = n > 0 ? btn * n + gap * std::max(0.0f, n - 1) : 0.0f;
    const float group_w = vol_w + (has_vol && !buttons.empty() ? gap : 0.0f) + buttons_w;
    const ImVec2 group(std::max(frame.m_min.x + inset, frame.m_max.x - inset - group_w), frame.m_min.y + inset);
    if (movable) {
        // Ручка не участвует в навигации клавиатурой: место плитки меняется мышью.
        ImGui::SetCursorScreenPos(frame.m_min);
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        ImGui::InvisibleButton("Переместить плитку###tile_move", ImVec2(std::max(1.0f, group.x - gap - frame.m_min.x), band));
        ImGui::PopItemFlag();
        result.m_grabbed = ImGui::IsItemActivated();
        if (ImGui::IsItemActive()) {
            overlay.hold();
        }
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        }
        if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) {
            ImGui::SetTooltip("Перетащите, чтобы переместить плитку");
        }
    }
    if (!has_vol && buttons.empty()) {
        return result;
    }
    const float pill_pad = scaled(tok::space_hair);
    dl->AddRectFilled(ImVec2(group.x - pill_pad, group.y - pill_pad),
                      ImVec2(group.x + group_w + pill_pad, group.y + btn + pill_pad), color(p.m_overlay),
                      scaled(tok::radius_md));
    if (!overlay.interactive()) {
        return result;
    }
    float x = group.x;
    bool focused_done = false;
    if (has_vol) {
        constexpr double k_max_vol = 130.0;
        constexpr double k_wheel_step = 5.0;
        const bool silent = volume->m_muted || volume->m_volume <= 0.0;
        const std::string tip = std::format("{} звук {} у себя (колесо — громкость)",
                                            silent ? "Включить" : "Выключить", volume->m_subject);
        ImGui::SetCursorScreenPos(ImVec2(x, group.y));
        if (focus_first) {
            ImGui::SetKeyboardFocusHere();
            focused_done = true;
        }
        icon_button_options_t so{.m_tooltip = tip.c_str()};
        so.m_active = silent;
        so.m_on_overlay = true;
        if (icon_button(silent ? "Включить звук у себя###tile_sound" : "Выключить звук у себя###tile_sound",
                        silent ? icon_t::mute : icon_t::volume, so)) {
            result.m_toggle_sound = true;
        }
        overlay.track_item();
        const bool btn_hovered = ImGui::IsItemHovered();
        x += btn;

        bool slider_hovered = false;
        bool slider_active = false;
        if (show_slider) {
            const ImVec2 spos(x, group.y);
            ImGui::SetCursorScreenPos(spos);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGui::InvisibleButton("##tile_vol_slider", ImVec2(slider_w, btn));
            ImGui::PopItemFlag();
            slider_hovered = ImGui::IsItemHovered();
            slider_active = ImGui::IsItemActive();
            overlay.track_item();
            const float pad = scaled(tok::volume_knob_active);
            const float x0 = spos.x + pad;
            const float track_w = std::max(slider_w - pad * 2, 1.0f);
            if (slider_active) {
                const float t = std::clamp((ImGui::GetIO().MousePos.x - x0) / track_w, 0.0f, 1.0f);
                const double val = std::round(t * k_max_vol);
                if (val != volume->m_volume || (volume->m_muted && val > 0.0)) {
                    result.m_volume = val;
                }
            }
            const double shown = result.m_volume.value_or(volume->m_volume);
            const float track_h = scaled(tok::volume_track);
            const float cy = spos.y + btn * 0.5f;
            const float frac =
                (volume->m_muted && !result.m_volume) ? 0.0f : static_cast<float>(std::clamp(shown / k_max_vol, 0.0, 1.0));
            const float kx = x0 + track_w * frac;
            dl->AddRectFilled(ImVec2(x0, cy - track_h * 0.5f), ImVec2(x0 + track_w, cy + track_h * 0.5f),
                              color(p.m_on_video, 0.3f), track_h);
            dl->AddRectFilled(ImVec2(x0, cy - track_h * 0.5f), ImVec2(kx, cy + track_h * 0.5f), color(p.m_on_video), track_h);
            dl->AddCircleFilled(ImVec2(kx, cy), scaled(slider_hovered || slider_active ? tok::volume_knob_active : tok::volume_knob),
                                color(p.m_on_video), 20);
            if (slider_hovered || slider_active) {
                ImGui::SetTooltip("%s", (volume->m_muted && !result.m_volume) ? "Без звука"
                                                                               : std::format("{:.0f}%", shown).c_str());
            }
            x += slider_w + gap;
        }
        if ((btn_hovered || slider_hovered) && !slider_active && ImGui::GetIO().MouseWheel != 0.0f) {
            const double step = ImGui::GetIO().MouseWheel > 0 ? k_wheel_step : -k_wheel_step;
            result.m_volume = std::clamp(volume->m_volume + step, 0.0, k_max_vol);
        }
        if (!buttons.empty()) {
            x += gap;
        }
    }
    for (size_t i = 0; i < buttons.size(); ++i) {
        const auto& b = buttons[i];
        ImGui::SetCursorScreenPos(ImVec2(x + static_cast<float>(i) * (btn + gap), group.y));
        if (focus_first && !focused_done && i == 0) {
            ImGui::SetKeyboardFocusHere();
        }
        icon_button_options_t o{.m_tooltip = b.m_tooltip.c_str(), .m_disabled_tooltip = b.m_disabled};
        o.m_active = b.m_active;
        o.m_disabled = b.m_disabled != nullptr;
        o.m_on_overlay = true;
        if (icon_button(b.m_id, b.m_icon, o)) {
            result.m_action = b.m_action;
        }
        overlay.track_item();
    }
    return result;
}

// Ручка размера в правом нижнем углу кадра плитки (свободная раскладка). true — её нажали.
bool draw_resize_handle(video_overlay_t& overlay, ImVec2 tile_size, bool active) {
    const float size = scaled(tok::tile_resize_handle);
    const float inset = scaled(tok::space_sm);
    const ImVec2 local(tile_size.x - inset - size, tile_size.y - inset - size);
    ImGui::SetCursorPos(local);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(min, ImVec2(min.x + size, min.y + size), color(palette().m_overlay),
                                              scaled(tok::radius_sm));
    icon_button_options_t o{.m_size = tok::tile_resize_handle, .m_icon = tok::icon_sm, .m_tooltip = "Изменить размер плитки"};
    o.m_active = active;
    o.m_on_overlay = true;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    icon_button("Изменить размер плитки###tile_resize", icon_t::resize, o);
    ImGui::PopItemFlag();
    const bool grabbed = ImGui::IsItemActivated();
    overlay.track_item();
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
    }
    return grabbed;
}

// Подпись в кадре, когда кадра нет: индикатор загрузки, текст и, при сбое, «Повторить».
bool draw_tile_message(rect_t box, const std::string& text, bool loading, bool failed, bool compact) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 size(box.w(), box.h());
    const ImVec2 center((box.m_min.x + box.m_max.x) * 0.5f, (box.m_min.y + box.m_max.y) * 0.5f);
    if (loading) {
        const float r = scaled(tok::spinner);
        const float t = static_cast<float>(ImGui::GetTime()) * 6.0f;
        const float dy = compact ? 0.0f : scaled(tok::space_lg);
        dl->PathArcTo(ImVec2(center.x, center.y - dy), r, t, t + 4.4f, 24);
        dl->PathStroke(color(p.m_accent), scaled(tok::stroke_bold));
        if (compact) {
            return false;
        }
    }
    push_role(compact ? text_role_t::tab : text_role_t::meta);
    const float wrap = std::max(1.0f, size.x - scaled(tok::space_xl));
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap);
    ImGui::SetCursorScreenPos(ImVec2(center.x - ts.x * 0.5f, failed && !compact ? center.y - ts.y : center.y - (loading ? 0 : ts.y * 0.5f)));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::PushStyleColor(ImGuiCol_Text, failed ? p.m_danger : ImVec4(p.m_on_video.x, p.m_on_video.y, p.m_on_video.z, 0.78f));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    bool retry = false;
    if (failed && !compact && size.y > ts.y + ImGui::GetFrameHeight() * 2) {
        const float w = scaled(tok::button_w);
        ImGui::SetCursorScreenPos(ImVec2(center.x - w * 0.5f, center.y + scaled(tok::space_sm)));
        retry = ImGui::Button("Повторить", ImVec2(w, 0));
    }
    return retry;
}

// Как показать кадр в прямоугольнике box: fill — подложка видео на весь box (свободная плитка,
// миниатюра, отдельное окно), иначе — только под кадром (сетка, главный кадр: поля прозрачны).
struct picture_options_t {
    bool m_fill = false;
    bool m_compact = false; // миниатюра: без «Повторить» и длинного текста
    float m_rounding = 0;
};

// Кадр просмотра эфира с исходными пропорциями (frame — кадр просмотра, nullptr — его ещё нет) или
// причина, почему кадра нет. Возвращает прямоугольник кадра. Щелчок по кадру ничего не делает.
rect_t draw_watch_picture(app_t& app, const video_frame_t* frame, const client::broadcast_watch_t& watch, rect_t box,
                          const picture_options_t& o, window_requests_t& requests) {
    const palette_t& p = palette();
    int vw = frame ? frame->m_video_width : 0;
    int vh = frame ? frame->m_video_height : 0;
    const rect_t picture = fit_picture(box, vw, vh);
    const rect_t back = o.m_fill ? box : picture;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(back.m_min, back.m_max, color(p.m_video_bg), o.m_rounding);
    // Текстура — ровно под кадр: mpv рисует видео без полей, пропорции сохраняются.
    const float fb_scale = ImGui::GetIO().DisplayFramebufferScale.x;
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    requests.m_tiles[watch.id()] = {
        ImVec2(std::round((picture.m_min.x - origin.x) * fb_scale), std::round((picture.m_min.y - origin.y) * fb_scale)),
        ImVec2(std::round(picture.w() * fb_scale), std::round(picture.h() * fb_scale))};
    const bool playing = watch.phase() == client::broadcast_phase_t::playing;
    if (playing && frame && frame->m_valid) {
        dl->AddImageRounded(ImTextureRef(frame->m_texture), picture.m_min, picture.m_max, ImVec2(0, 0), ImVec2(1, 1),
                            color(p.m_on_video), o.m_rounding);
    } else {
        const bool failed = watch.phase() == client::broadcast_phase_t::failed;
        const std::string text = watch.state_text().empty() ? std::string("Подключение…") : watch.state_text();
        if (draw_tile_message(back, text, !failed, failed, o.m_compact)) {
            app.broadcasts().retry(watch.id());
        }
    }
    return picture;
}

// Кадр общего видео — кадр того же плеера комнаты, что и в «Смотреть вместе» (тот же вывод и та же
// текстура, размер задаёт сцена). Щелчок по кадру ничего не делает: пауза, перемотка и очередь
// комнаты — только в «Смотреть вместе».
rect_t draw_shared_picture(app_t& app, const main_ui_state_t& state, const video_frame_t& frame, rect_t box,
                           const picture_options_t& o, window_requests_t& requests) {
    const palette_t& p = palette();
    auto& pb = app.playback();
    const rect_t picture = fit_picture(box, frame.m_video_width, frame.m_video_height);
    const rect_t back = o.m_fill ? box : picture;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(back.m_min, back.m_max, color(p.m_video_bg), o.m_rounding);
    const float fb_scale = ImGui::GetIO().DisplayFramebufferScale.x;
    requests.m_video_size_px = ImVec2(std::round(picture.w() * fb_scale), std::round(picture.h() * fb_scale));

    const bool has_item = app.room().current_item() != nullptr;
    const bool showing = frame.m_valid && !state.m_in_pip && has_item && !pb.away() &&
                         app.player().status().m_has_media && pb.phase() == client::local_phase_t::ready;
    if (showing) {
        dl->AddImageRounded(ImTextureRef(frame.m_texture), picture.m_min, picture.m_max, ImVec2(0, 0), ImVec2(1, 1),
                            color(p.m_on_video), o.m_rounding);
    } else {
        std::string text = "Загрузка…";
        bool loading = false;
        bool failed = false;
        if (state.m_in_pip) {
            draw_tile_message(back, "Общее видео — в окне «картинка в картинке»", false, false, o.m_compact);
            if (!o.m_compact && back.h() > ImGui::GetFrameHeight() * 4) {
                const float w = scaled(tok::button_w);
                const ImVec2 center((back.m_min.x + back.m_max.x) * 0.5f, (back.m_min.y + back.m_max.y) * 0.5f);
                ImGui::SetCursorScreenPos(ImVec2(center.x - w * 0.5f, center.y + scaled(tok::space_lg)));
                if (ImGui::Button("Вернуть сюда", ImVec2(w, 0))) {
                    requests.m_toggle_pip = true;
                }
            }
        } else {
            if (!has_item) {
                text = "В комнате сейчас нет видео. Его добавляют в «Смотреть вместе»";
            } else if (pb.yielded()) {
                text = "Комната показывает эфир, который уже открыт у вас на сцене";
            } else if (pb.phase() == client::local_phase_t::error) {
                text = pb.error();
                failed = true;
            } else {
                loading = true;
            }
            if (draw_tile_message(back, text, loading, failed, o.m_compact)) {
                pb.retry();
            }
        }
    }
    return picture;
}

// Кадр локального предпросмотра своего эфира (напрямую из захвата, без кодирования и звука).
rect_t draw_own_picture(const video_frame_t& frame, rect_t box, const picture_options_t& o) {
    const palette_t& p = palette();
    const rect_t picture = fit_picture(box, frame.m_video_width, frame.m_video_height);
    const rect_t back = o.m_fill ? box : picture;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(back.m_min, back.m_max, color(p.m_video_bg), o.m_rounding);
    if (frame.m_valid) {
        dl->AddImageRounded(ImTextureRef(frame.m_texture), picture.m_min, picture.m_max, ImVec2(0, 0), ImVec2(1, 1),
                            color(p.m_on_video), o.m_rounding);
    } else {
        draw_tile_message(back, "Запуск предпросмотра…", true, false, o.m_compact);
    }
    return picture;
}

// Что подписано на кадре и в подсказках его кнопок.
struct tile_info_t {
    std::string m_title;
    std::string m_tooltip;       // при наведении на подпись; пусто — нет
    const char* m_subject = "";  // «этого эфира», «общего видео» — для подсказок кнопок
    bool m_muted = false;        // звук выключен у себя
    bool m_live_dot = false;     // красная точка эфира (предпросмотр своего эфира)
};

// Эфир: имя автора (или название эфира), подсказка «эфир · автор».
tile_info_t broadcast_info(app_t& app, const client::broadcast_watch_t& watch) {
    tile_info_t info;
    const auto* stream = app.room().stream(watch.stream_id());
    const auto* owner = stream ? app.room().member(stream->m_owner) : nullptr;
    info.m_title = owner ? owner->m_name : watch.title();
    if (stream && owner) {
        info.m_tooltip = std::format("{} · {}", stream->m_name, owner->m_name);
    }
    info.m_subject = "этого эфира";
    info.m_muted = app.settings().m_muted || watch.muted() || watch.volume() <= 0.0;
    return info;
}

tile_info_t shared_info(app_t& app) {
    tile_info_t info;
    const auto* item = app.room().current_item();
    info.m_title = "Общее видео";
    info.m_tooltip = item ? std::format("{} · управление — в «Смотреть вместе»", item->m_title)
                          : std::string("Видео комнаты. Управление — в «Смотреть вместе»");
    info.m_subject = "общего видео";
    info.m_muted = app.room_muted() || app.settings().m_volume <= 0.0;
    return info;
}

tile_info_t own_stream_info(app_t& app) {
    tile_info_t info;
    info.m_title = "Ваш эфир · предпросмотр";
    info.m_live_dot = true;
#if PH_HAVE_LIVE
    if (const auto* live = app.live()) {
        if (const auto* stream = app.room().stream(live->stream_id())) {
            info.m_tooltip = std::format("{} · локальный предпросмотр (без звука и кодирования)", stream->m_name);
        }
    }
#endif
    if (info.m_tooltip.empty()) {
        info.m_tooltip = "Локальный предпросмотр вашего эфира (без звука и кодирования)";
    }
    return info;
}

// Место плитки: смена главной меняет только порядок и режим раскладки, не просмотры и не комнату.
void toggle_main(app_t& app, client::tile_id_t id, bool is_main) {
    if (is_main) {
        app.set_broadcast_layout_mode(client::broadcast_layout_mode_t::grid);
    } else {
        app.broadcast_layout().make_main(id);
        app.save_broadcast_layout();
    }
}

void toggle_watch_sound(app_t& app, const client::broadcast_watch_t& watch) {
    if (watch.muted()) {
        app.broadcasts().set_muted(watch.id(), false);
    } else if (app.settings().m_muted) {
        app.toggle_mute();
    } else {
        app.broadcasts().set_muted(watch.id(), true);
    }
}

void adjust_watch_volume(app_t& app, const client::broadcast_watch_t& watch, double delta) {
    constexpr double k_max_vol = 130.0;
    app.broadcasts().set_watch_volume(watch.id(), std::clamp(watch.volume() + delta, 0.0, k_max_vol));
}

void handle_broadcast_shortcuts(app_t& app, const client::broadcast_watch_t& watch, bool fullscreen,
                                video_overlay_t& overlay, window_requests_t& requests) {
    if (ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) {
        requests.m_toggle_fullscreen = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && fullscreen) {
        requests.m_toggle_fullscreen = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_M, false)) {
        toggle_watch_sound(app, watch);
        overlay.wake();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        adjust_watch_volume(app, watch, 5.0);
        overlay.wake();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        adjust_watch_volume(app, watch, -5.0);
        overlay.wake();
    }
}

} // namespace

client::tile_metrics_t broadcast_tile_metrics() {
    const float band = scaled(tok::tile_overlay_h);
    return {.m_gap = scaled(tok::space_sm),
            .m_header = band,
            .m_min_w = scaled(tok::tile_free_min_w),
            .m_min_h = band + scaled(tok::tile_free_min_video_h),
            .m_grab = scaled(tok::tile_grab_min),
            .m_thumb_w = scaled(tok::thumb_strip_w)};
}

void draw_broadcast_stage(app_t& app, main_ui_state_t& state, const video_frame_t& frame, ImVec2 size,
                          window_requests_t& requests) {
    const palette_t& p = palette();
    auto& layout = app.broadcast_layout();
    state.m_hovered_watch.reset();
    const client::tile_metrics_t metrics = broadcast_tile_metrics();
    const bool free = layout.m_mode == client::broadcast_layout_mode_t::free;
    const int64_t now_ms = time::steady_ms();
    auto& drag = state.m_tile_drag;
    if (drag && (!free || !layout.contains(drag->m_tile))) {
        drag.reset();
    }
    if (free) {
        // Плитки без места встают на место своего слота или в клетку сетки (переход из сетки ничего не сдвигает).
        layout.ensure_free_places(size.x, size.y, metrics);
    }
    std::erase_if(state.m_tile_overlays, [&](const auto& e) { return !layout.contains(e.first); });
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    // В свободной раскладке плитки — в порядке наложения: последняя рисуется сверху и первой получает мышь.
    const auto tiles = client::broadcast_tiles(layout, size.x, size.y, metrics,
                                               drag ? std::optional(drag->m_tile) : std::nullopt);
    std::optional<client::tile_id_t> raise;
    std::optional<client::tile_id_t> new_main;
    for (const auto& tile : tiles) {
        const auto* watch = tile.m_id.is_broadcast() ? app.broadcasts().find(tile.m_id.m_watch) : nullptr;
        if (tile.m_id.is_broadcast() && !watch) {
            continue;
        }
        const bool is_shared = tile.m_id.is_shared();
        const bool is_own = tile.m_id.is_own();
        // Id окна — id плитки: место плитки меняется, а её состояние ImGui и кадр следуют за ней.
        if (is_shared) {
            ImGui::PushID("shared_video");
        } else if (is_own) {
            ImGui::PushID("own_stream");
        } else {
            ImGui::PushID(static_cast<int>(watch->id()));
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x + tile.m_x, origin.y + tile.m_y));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##tile", ImVec2(tile.m_w, tile.m_h), ImGuiChildFlags_NavFlattened,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        // Щелчок в любом месте плитки поднимает её: так достаётся и плитка, почти закрытая другими.
        if (free && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
            raise = tile.m_id;
        }
        const tile_info_t info = watch ? broadcast_info(app, *watch) : is_own ? own_stream_info(app) : shared_info(app);
        const rect_t box{ImGui::GetCursorScreenPos(), ImVec2(ImGui::GetCursorScreenPos().x + tile.m_w,
                                                             ImGui::GetCursorScreenPos().y + tile.m_h)};
        const auto draw_picture = [&](const picture_options_t& o) {
            if (watch) {
                const auto it = state.m_tile_frames.find(watch->id());
                return draw_watch_picture(app, it == state.m_tile_frames.end() ? nullptr : &it->second, *watch, box, o,
                                          requests);
            }
            if (is_own) {
                return draw_own_picture(state.m_own_preview_frame, box, o);
            }
            return draw_shared_picture(app, state, frame, box, o, requests);
        };

        if (tile.m_thumb) {
            // Миниатюра под главным кадром: целиком кнопка «сделать главным», без своего управления.
            draw_picture({.m_fill = true, .m_compact = true, .m_rounding = scaled(tok::radius_sm)});
            draw_video_label(box, info.m_title, info.m_muted, true, {}, info.m_live_dot);
            ImGui::SetCursorScreenPos(box.m_min);
            const std::string label = std::format("Главный кадр: {}###thumb", info.m_title);
            const bool pressed = ImGui::InvisibleButton(label.c_str(), ImVec2(tile.m_w, tile.m_h), ImGuiButtonFlags_EnableNav);
            const bool keyboard = item_keyboard_focused();
            if (ImGui::IsItemHovered()) {
                ImGui::GetWindowDrawList()->AddRect(box.m_min, box.m_max, color(p.m_accent), scaled(tok::radius_sm),
                                                    scaled(tok::line) * 2);
                ImGui::SetTooltip("%s", std::format("Сделать главным кадром: {}{}", info.m_title,
                                                    info.m_muted ? " (звук выключен у себя)" : "").c_str());
            }
            focus_ring(box.m_min, box.m_max, scaled(tok::radius_sm), true);
            if (pressed) {
                new_main = tile.m_id;
                // С клавиатуры фокус переходит на управление нового главного кадра, а не теряется.
                state.m_focus_overlay = keyboard ? std::optional(tile.m_id) : std::nullopt;
            }
            ImGui::EndChild();
            ImGui::PopID();
            continue;
        }

        const bool is_main = tile.m_main && layout.m_mode == client::broadcast_layout_mode_t::focus;
        if (watch && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
            state.m_hovered_watch = watch->id();
        }
        const float rounding = scaled(tok::radius_md);
        const rect_t picture = draw_picture({.m_fill = free, .m_rounding = rounding});
        if (free) {
            ImGui::GetWindowDrawList()->AddRect(box.m_min, box.m_max, color(p.m_border), rounding, scaled(tok::line));
        }
        draw_video_label(picture, info.m_title, info.m_muted, false, info.m_tooltip, info.m_live_dot);

        // Управление — поверх верха кадра (в свободной раскладке — верха плитки: за него её и берут).
        const rect_t controls = free ? box : picture;
        video_overlay_t overlay(state.m_tile_overlays[tile.m_id], controls, now_ms);
        std::optional<overlay_volume_t> vol;
        if (watch) {
            vol = overlay_volume_t{watch->volume(), app.settings().m_muted || watch->muted(), info.m_subject};
        } else if (is_shared) {
            vol = overlay_volume_t{app.settings().m_volume, app.room_muted(), info.m_subject};
        }
        std::vector<overlay_button_t> buttons;
        if (!free) {
            overlay_button_t main{is_main ? "Показать сеткой###tile_main" : "Сделать главным кадром###tile_main",
                                  icon_t::make_main,
                                  is_main ? "Главный кадр. Нажмите, чтобы показать видео сеткой" : "Сделать главным кадром",
                                  tile_action_t::toggle_main};
            main.m_active = is_main;
            buttons.push_back(main);
        }
        if (watch) {
            buttons.push_back({"Открыть в отдельном окне###tile_detach", icon_t::detach,
                               "Открыть эфир в отдельном окне. Просмотр продолжается без переподключения",
                               tile_action_t::detach});
            buttons.push_back({"Во весь экран###tile_fullscreen", icon_t::fullscreen,
                               "Во весь экран (двойной щелчок или F)", tile_action_t::fullscreen});
        } else if (is_own) {
            buttons.push_back({"Скрыть предпросмотр###tile_hide_own", icon_t::close,
                               "Скрыть предпросмотр своего эфира со сцены. Эфир продолжится", tile_action_t::hide_own});
        } else {
            overlay_button_t pip{state.m_in_pip ? "Вернуть из «картинки в картинке»###tile_pip"
                                                : "Картинка в картинке###tile_pip",
                                 icon_t::pip,
                                 state.m_in_pip ? "Закрыть окно «картинка в картинке» (P)"
                                                : "Открыть общее видео в окне «картинка в картинке» (P)",
                                 tile_action_t::toggle_pip};
            pip.m_active = state.m_in_pip;
            buttons.push_back(pip);
            buttons.push_back({"Убрать со своей сцены###tile_remove", icon_t::close,
                               "Убрать общее видео со своей сцены. Комната продолжает", tile_action_t::remove});
        }
        const bool focus_first = state.m_focus_overlay == tile.m_id && is_main;
        if (focus_first) {
            state.m_focus_overlay.reset();
        }
        const auto result = draw_overlay_controls(overlay, controls, buttons, free, focus_first, vol);
        bool resize_grabbed = false;
        if (free) {
            resize_grabbed = draw_resize_handle(overlay, ImVec2(tile.m_w, tile.m_h),
                                                drag && drag->m_tile == tile.m_id && drag->m_resize);
            if (drag && drag->m_tile == tile.m_id) {
                overlay.hold();
            }
        }
        overlay.finish(requests);
        const bool dbl_fullscreen =
            watch && !state.m_tile_drag &&
            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
            ImGui::IsMouseHoveringRect(picture.m_min, picture.m_max, false) &&
            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
            !overlay.controls_hovered() && !ImGui::IsAnyItemHovered() && !ImGui::IsAnyItemActive();
        if (result.m_toggle_sound) {
            if (watch) {
                toggle_watch_sound(app, *watch);
            } else if (is_shared) {
                if (app.room_muted()) {
                    app.toggle_mute();
                } else {
                    app.set_shared_tile_muted(true);
                }
            }
        }
        if (result.m_volume) {
            if (watch) {
                app.broadcasts().set_watch_volume(watch->id(), *result.m_volume);
            } else if (is_shared) {
                app.set_volume(*result.m_volume);
            }
        }
        switch (result.m_action) {
        case tile_action_t::toggle_main: toggle_main(app, tile.m_id, is_main); break;
        case tile_action_t::remove: app.remove_shared_tile(); break;
        case tile_action_t::hide_own: app.remove_own_stream_tile(); break;
        case tile_action_t::toggle_pip: requests.m_toggle_pip = true; break;
        case tile_action_t::detach:
            if (watch) {
                app.detach_broadcast(watch->id());
            }
            break;
        case tile_action_t::fullscreen:
            if (watch) {
                state.m_fullscreen_watch = watch->id();
                requests.m_toggle_fullscreen = true;
            }
            break;
        case tile_action_t::toggle_on_top:
        case tile_action_t::return_to_room:
        case tile_action_t::none: break;
        }
        if (dbl_fullscreen && result.m_action != tile_action_t::fullscreen) {
            state.m_fullscreen_watch = watch->id();
            requests.m_toggle_fullscreen = true;
        }
        if (result.m_grabbed || resize_grabbed) {
            drag = main_ui_state_t::tile_drag_t{.m_tile = tile.m_id,
                                                .m_resize = resize_grabbed,
                                                .m_mouse = ImGui::GetMousePos(),
                                                .m_pos = ImVec2(tile.m_x, tile.m_y),
                                                .m_size = ImVec2(tile.m_w, tile.m_h)};
            raise = tile.m_id;
        }
        ImGui::SetCursorScreenPos(box.m_min);
        ImGui::Dummy(ImVec2(tile.m_w, tile.m_h));
        ImGui::EndChild();
        ImGui::PopID();
    }
    if (new_main) {
        // Миниатюра — главный кадр, прежний главный — первым в полосе. Просмотры, их звук и комната те же.
        layout.make_main(*new_main);
        app.save_broadcast_layout();
    }

    // Жест свободной раскладки: меняется только место плитки (доли сцены) — просмотр, его поток, звук и
    // плеер комнаты те же. Сохраняется, когда кнопку мыши отпустили.
    if (drag) {
        const ImVec2 mouse = ImGui::GetMousePos();
        const ImVec2 delta(mouse.x - drag->m_mouse.x, mouse.y - drag->m_mouse.y);
        drag->m_moved = drag->m_moved || delta.x != 0 || delta.y != 0;
        if (drag->m_moved && size.x > 0 && size.y > 0) {
            ImVec2 pos = drag->m_pos;
            ImVec2 sz = drag->m_size;
            const float min_w = std::min(metrics.m_min_w, size.x);
            const float min_h = std::min(metrics.m_min_h, size.y);
            if (drag->m_resize) {
                sz.x = std::clamp(drag->m_size.x + delta.x, min_w, std::max(min_w, size.x - pos.x));
                sz.y = std::clamp(drag->m_size.y + delta.y, min_h, std::max(min_h, size.y - pos.y));
            } else {
                pos.x = std::clamp(drag->m_pos.x + delta.x, 0.0f, std::max(0.0f, size.x - sz.x));
                pos.y = std::clamp(drag->m_pos.y + delta.y, 0.0f, std::max(0.0f, size.y - sz.y));
            }
            layout.place(drag->m_tile, {pos.x / size.x, pos.y / size.y, sz.x / size.x, sz.y / size.y});
        }
        ImGui::SetMouseCursor(drag->m_resize ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeAll);
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (drag->m_moved) {
                app.save_broadcast_layout();
            }
            drag.reset();
        }
    }
    if (raise && layout.raise(*raise)) {
        app.save_broadcast_layout();
    }
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(size);
}

void draw_broadcast_fullscreen(app_t& app, main_ui_state_t& state, uint64_t watch_id, window_requests_t& requests) {
    const ImVec2 size = ImGui::GetContentRegionAvail();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, palette().m_video_bg);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##broadcast_fullscreen", size, ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (const auto* watch = app.broadcasts().find(watch_id)) {
        const ImVec2 min = ImGui::GetWindowPos();
        const rect_t box{min, ImVec2(min.x + size.x, min.y + size.y)};
        const auto it = state.m_tile_frames.find(watch_id);
        draw_watch_picture(app, it == state.m_tile_frames.end() ? nullptr : &it->second, *watch, box,
                           {.m_fill = true, .m_rounding = 0.0f}, requests);
        const tile_info_t info = broadcast_info(app, *watch);
        auto& overlay_state = state.m_tile_overlays[client::tile_id_t::broadcast(watch_id)];
        ImGui::PushID(static_cast<int>(watch->id()));
        video_overlay_t overlay(overlay_state, box, time::steady_ms());
        draw_video_label(box, info.m_title, info.m_muted, false,
                         overlay_state.m_alpha > 0.0f ? info.m_tooltip : std::string{});
        const overlay_volume_t vol{watch->volume(), app.settings().m_muted || watch->muted(), info.m_subject};
        const overlay_button_t buttons[] = {
            {"Выйти из полноэкранного режима###tile_fullscreen", icon_t::exit_fullscreen,
             "Выйти из полноэкранного режима (F, Esc)", tile_action_t::fullscreen},
        };
        const auto result = draw_overlay_controls(overlay, box, buttons, false, false, vol);
        handle_broadcast_shortcuts(app, *watch, true, overlay, requests);
        overlay.finish(requests);
        const bool dbl_exit =
            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
            ImGui::IsMouseHoveringRect(box.m_min, box.m_max, false) &&
            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
            !overlay.controls_hovered() && !ImGui::IsAnyItemHovered() && !ImGui::IsAnyItemActive();
        if (overlay_state.m_alpha <= 0.0f && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        }
        if (result.m_toggle_sound) {
            toggle_watch_sound(app, *watch);
        }
        if (result.m_volume) {
            app.broadcasts().set_watch_volume(watch->id(), *result.m_volume);
        }
        if (result.m_action == tile_action_t::fullscreen || dbl_exit) {
            requests.m_toggle_fullscreen = true;
        }
        ImGui::SetCursorScreenPos(box.m_min);
        ImGui::Dummy(size);
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void draw_detached_window(app_t& app, detached_ui_state_t& state, window_requests_t& requests) {
    set_backdrop_active(false); // признак общий для окон: главное окно выставляет его заново в своём кадре
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    // Фон комнаты в отдельное окно не попадает: поля вокруг кадра — подложка видео.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().m_video_bg);
    ImGui::Begin("##detached", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    // Просмотр закрыт (эфир завершён, выход из комнаты) — окно закроется до следующего кадра.
    if (const auto* watch = app.broadcasts().find(state.m_watch)) {
        const tile_info_t info = broadcast_info(app, *watch);
        ImGui::PushID(static_cast<int>(watch->id()));
        const rect_t box{viewport->Pos, ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y)};
        const rect_t picture = draw_watch_picture(app, &state.m_frame, *watch, box, {.m_fill = true}, requests);
        if (!state.m_fullscreen) {
            draw_video_label(picture, info.m_title, info.m_muted, false, info.m_tooltip);
        }
        video_overlay_t overlay(state.m_overlay, box, time::steady_ms());
        if (state.m_fullscreen) {
            draw_video_label(box, info.m_title, info.m_muted, false,
                             state.m_overlay.m_alpha > 0.0f ? info.m_tooltip : std::string{});
        }
        overlay_button_t pin{state.m_on_top ? "Не держать поверх остальных###tile_on_top" : "Поверх остальных###tile_on_top",
                             icon_t::pin,
                             state.m_on_top ? "Окно поверх остальных. Нажмите, чтобы снять" : "Показать это окно поверх остальных",
                             tile_action_t::toggle_on_top};
        pin.m_active = state.m_on_top;
        pin.m_disabled = !state.m_on_top_unsupported.empty() ? state.m_on_top_unsupported.c_str()
                         : state.m_fullscreen               ? "Недоступно в полноэкранном режиме"
                                                            : nullptr;
        const overlay_volume_t vol{watch->volume(), app.settings().m_muted || watch->muted(), info.m_subject};
        const overlay_button_t buttons[] = {
            pin,
            {"Вернуть в комнату###tile_return", icon_t::return_to_room, "Вернуть эфир на сцену «Эфиров», на прежнее место",
             tile_action_t::return_to_room},
            {state.m_fullscreen ? "Выйти из полноэкранного режима###tile_fullscreen" : "Во весь экран###tile_fullscreen",
             state.m_fullscreen ? icon_t::exit_fullscreen : icon_t::fullscreen,
             state.m_fullscreen ? "Выйти из полноэкранного режима (F, Esc)" : "Во весь экран (двойной щелчок или F)",
             tile_action_t::fullscreen},
        };
        const auto result = draw_overlay_controls(overlay, box, buttons, false, false, vol);
        handle_broadcast_shortcuts(app, *watch, state.m_fullscreen, overlay, requests);
        overlay.finish(requests);
        const bool dbl_fullscreen =
            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
            ImGui::IsMouseHoveringRect(box.m_min, box.m_max, false) &&
            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
            !overlay.controls_hovered() && !ImGui::IsAnyItemHovered() && !ImGui::IsAnyItemActive();
        if (state.m_fullscreen && state.m_overlay.m_alpha <= 0.0f && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        }
        ImGui::SetCursorScreenPos(box.m_min);
        ImGui::Dummy(viewport->Size);
        ImGui::PopID();
        // Действия — после кадра: возврат меняет только раскладку, окно закрывает оконный слой.
        if (result.m_toggle_sound) {
            toggle_watch_sound(app, *watch);
        }
        if (result.m_volume) {
            app.broadcasts().set_watch_volume(watch->id(), *result.m_volume);
        }
        switch (result.m_action) {
        case tile_action_t::toggle_on_top: requests.m_set_on_top = !state.m_on_top; break;
        case tile_action_t::return_to_room: app.return_broadcast(state.m_watch); break;
        case tile_action_t::fullscreen: requests.m_toggle_fullscreen = true; break;
        default: break;
        }
        if (dbl_fullscreen && result.m_action != tile_action_t::fullscreen) {
            requests.m_toggle_fullscreen = true;
        }
    }
    ImGui::End();
}

bool detached_needs_animation(app_t& app, const detached_ui_state_t& state) {
    const auto* watch = app.broadcasts().find(state.m_watch);
    return watch && (watch->phase() == client::broadcast_phase_t::starting ||
                     watch->phase() == client::broadcast_phase_t::connecting);
}

namespace {

std::string live_indicator_text(app_t& app) {
#if PH_HAVE_LIVE
    auto* live = app.live();
    if (!live || live->state() == client::live_state_t::idle) {
        return {};
    }
    const auto* own = app.room().stream(live->stream_id());
    return live->state() == client::live_state_t::live ? std::format("В эфире · {}", viewers_text(own ? own->m_viewers.size() : 0))
                                                       : std::string("Запуск трансляции…");
#else
    (void)app;
    return {};
#endif
}

} // namespace

float live_indicator_width(app_t& app) {
    const std::string text = live_indicator_text(app);
    if (text.empty()) {
        return 0.0f;
    }
    push_role(text_role_t::meta);
    const float w = scaled(tok::space_sm) * 3 + scaled(tok::dot_r) * 2 + ImGui::CalcTextSize(text.c_str()).x;
    ImGui::PopFont();
    return w;
}

void draw_live_indicator(app_t& app, main_ui_state_t& state) {
    const std::string text = live_indicator_text(app);
    if (text.empty()) {
        return;
    }
    const palette_t& p = palette();
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const ImVec2 size(live_indicator_width(app), scaled(tok::control_h));
    if (ImGui::InvisibleButton("##live_indicator", size)) {
        state.m_section = room_section_t::streams;
    }
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        dl->AddRectFilled(min, ImVec2(min.x + size.x, min.y + size.y), color(p.m_elevated), scaled(tok::radius_md));
    }
    focus_ring(min, ImVec2(min.x + size.x, min.y + size.y), scaled(tok::radius_md));
    const float r = scaled(tok::dot_r);
    const float pad = scaled(tok::space_sm);
    dl->AddCircleFilled(ImVec2(min.x + pad + r, min.y + size.y * 0.5f), r, color(p.m_danger), 12);
    push_role(text_role_t::meta);
    dl->AddText(ImVec2(min.x + pad + r * 2 + pad, min.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f), color(p.m_text), text.c_str());
    ImGui::PopFont();
    ImGui::SetItemTooltip("Идёт захват экрана для трансляции. Открыть раздел «Эфиры»");
}

void draw_live_dialog(app_t& app, main_ui_state_t& state) {
    state.m_live_dialog_visible = false;
#if !PH_HAVE_LIVE
    (void)app;
    state.m_live_open = false;
#else
    auto* live = app.live();
    if (!live) {
        return;
    }
    auto& settings = app.settings();
    if (state.m_live_open) {
        state.m_live_open = false;
        live->probe(true);
        live->list_sources();
        if (!state.m_live_initialized) {
            state.m_live_initialized = true;
            const std::string name = settings.m_display_name.empty() ? std::string("Трансляция")
                                                                       : "Трансляция " + settings.m_display_name;
            const size_t n = std::min(name.size(), state.m_live_name.size() - 1);
            std::copy_n(name.data(), n, state.m_live_name.data());
            state.m_live_name[n] = '\0';
            state.m_live_bitrate_mbps =
                settings.m_live_bitrate_kbps > 0 ? static_cast<float>(settings.m_live_bitrate_kbps) / 1000.0f : 8.0f;
        }
        ImGui::OpenPopup(k_dialog);
    }
    if (!begin_dialog(k_dialog, tok::dialog_live_wide_w)) {
        return;
    }
    state.m_live_dialog_visible = true;
    const auto& caps = live->caps();
    const bool running = live->state() != client::live_state_t::idle;
    const palette_t& p = palette();
    const ImGuiStyle& style = ImGui::GetStyle();
    bool changed = false;
    bool bitrate_changed = false;
    bool close = dialog_header(running ? "Трансляция" : "Начать трансляцию");

    const auto sources = usable_sources(caps);
    if (state.m_live_source.empty() || !find_source(sources, state.m_live_source)) {
        state.m_live_source = sources.empty() ? std::string() : sources.front().m_id;
    }
    const capture::source_t* source = find_source(sources, state.m_live_source);
    const auto options = options_from_settings(app, state, source);
    const int64_t video_bps = live->planned_video_bitrate(options, source ? source->m_width : 1920, source ? source->m_height : 1080);
    const int audio_bps = options.m_audio == capture::audio_mode_t::none ? 0 : options.m_audio_bitrate;
    const std::string estimate =
        std::format("Исходящий поток (оценка): ≈{} для одного зрителя · ≈{} для трёх · ≈{} для восьми",
                    format_bps(live::sender_t::estimate_outgoing(video_bps, audio_bps, 1)),
                    format_bps(live::sender_t::estimate_outgoing(video_bps, audio_bps, 3)),
                    format_bps(live::sender_t::estimate_outgoing(video_bps, audio_bps, 8)));
    const char* caveat = "При потерях пакетов повторы увеличивают трафик. Медленное соединение зрителя может снизить "
                         "качество у всех зрителей с тем же кодеком.";

    // Подвал закреплён: оценка трафика, P2P-предупреждение и кнопки видны даже в низком окне.
    const float content_w = ImGui::GetContentRegionAvail().x;
    float footer_h = scaled(tok::space_md) * 3 + scaled(tok::line) + ImGui::GetFrameHeight() + style.ItemSpacing.y * 3;
    footer_h += ImGui::CalcTextSize(estimate.c_str(), nullptr, false, content_w).y;
    push_role(text_role_t::meta);
    footer_h += ImGui::CalcTextSize(caveat, nullptr, false, content_w).y;
    footer_h += ImGui::CalcTextSize(k_p2p_notice, nullptr, false, content_w - scaled(tok::marker) - scaled(tok::space_sm)).y;
    ImGui::PopFont();
    {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const float max_h = std::max(ImGui::GetFrameHeightWithSpacing() * 3,
                                     viewport->WorkSize.y - scaled(tok::dialog_margin) * 2 - ImGui::GetCursorPosY() - footer_h -
                                         style.WindowPadding.y);
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, max_h));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##live_fields", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_None);
        ImGui::PopStyleVar();
    }

    const float gap = scaled(tok::space_sm);
    const float col_gap = scaled(tok::space_lg);
    const float fields_w = ImGui::GetContentRegionAvail().x;
    const bool two_columns = fields_w >= scaled(tok::dialog_live_two_col_min);
    const bool capture_blocked = !caps.m_backend_ok && !caps.m_probing && caps.m_decoders_ready && !test_source_enabled();
    const auto& bc = caps.m_backend;
    const bool test = state.m_live_source.starts_with("test");

    const auto draw_preview_box = [&](float width) {
        const float header_y = ImGui::GetCursorPosY();
        const float toggle_h = ImGui::GetFrameHeight();
        push_role(text_role_t::meta);
        ImGui::SetCursorPosY(header_y + (toggle_h - ImGui::GetTextLineHeight()) * 0.5f);
        text_dim(running ? "Текущий эфир" : "Предпросмотр");
        ImGui::PopFont();
        const char* toggle_lbl = state.m_live_dialog_preview ? "Скрыть" : "Показать";
        const float toggle_w = ImGui::CalcTextSize(toggle_lbl).x + style.FramePadding.x * 2;
        ImGui::SameLine();
        ImGui::SetCursorPos(ImVec2(ImGui::GetCursorStartPos().x + width - toggle_w, header_y));
        if (ImGui::Button(toggle_lbl, ImVec2(toggle_w, 0))) {
            state.m_live_dialog_preview = !state.m_live_dialog_preview;
        }
        ImGui::SetItemTooltip("%s", state.m_live_dialog_preview
                                        ? "Скрыть предпросмотр (удобно, если транслируете этот же экран)"
                                        : "Показать живой предпросмотр источника");
        if (!state.m_live_dialog_preview) {
            return;
        }
        const float max_preview_h = two_columns ? std::floor(width * 9.0f / 16.0f) : scaled(tok::live_preview_max_h);
        const float preview_h = std::max(scaled(tok::video_min_h), std::min(std::floor(width * 9.0f / 16.0f), max_preview_h));
        const ImVec2 pmin = ImGui::GetCursorScreenPos();
        const rect_t box{pmin, ImVec2(pmin.x + width, pmin.y + preview_h)};
        const float rounding = scaled(tok::radius_md);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(box.m_min, box.m_max, color(p.m_video_bg), rounding);
        dl->AddRect(box.m_min, box.m_max, color(p.m_border), rounding, scaled(tok::line));

        const bool portal_pre = !running && !test && bc.m_system_picker;
        if (portal_pre) {
            draw_tile_message(box, "На этой системе источник выбирается в окне ОС после нажатия «Начать»", false, false, false);
        } else if (capture_blocked) {
            draw_tile_message(box, "Нет доступа к захвату экрана", false, true, false);
        } else if (!source) {
            draw_tile_message(box, caps.m_listing ? "Загрузка списка источников…" : "Выберите, что транслировать", caps.m_listing,
                              false, false);
        } else if (state.m_own_preview_frame.m_valid) {
            const rect_t pic = fit_picture(box, state.m_own_preview_frame.m_video_width, state.m_own_preview_frame.m_video_height);
            dl->AddImageRounded(ImTextureRef(state.m_own_preview_frame.m_texture), pic.m_min, pic.m_max, ImVec2(0, 0),
                                ImVec2(1, 1), color(p.m_on_video), rounding);
            const bool source_changed = running && state.m_live_source != live->options().m_source_id;
            std::string badge;
            if (running) {
                const auto* info = app.room().stream(live->stream_id());
                badge = source_changed ? std::string("В эфире · новый источник после перезапуска")
                                       : std::format("В эфире · {}", viewers_text(info ? info->m_viewers.size() : 0));
            } else if (state.m_own_preview_frame.m_video_width > 0) {
                badge = std::format("Предпросмотр · {}×{}", state.m_own_preview_frame.m_video_width,
                                    state.m_own_preview_frame.m_video_height);
            } else {
                badge = "Предпросмотр";
            }
            draw_video_label(box, badge, false, false, {}, running);
        } else if (!running && !live->preview_error().empty()) {
            draw_tile_message(box, live->preview_error(), false, true, false);
        } else {
            draw_tile_message(box, running ? "Подготовка захвата…" : "Запуск предпросмотра…", true, false, false);
        }
        ImGui::SetCursorScreenPos(pmin);
        ImGui::Dummy(ImVec2(width, preview_h));
    };

    const auto draw_source_column = [&] {
        ImGui::PushTextWrapPos(0);
        const float avail_w = ImGui::GetContentRegionAvail().x;
        draw_preview_box(avail_w);
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));

        field_label("Что транслировать");
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - scaled(tok::control_h) - gap);
        if (begin_combo("##live_source", source ? source_label(*source).c_str()
                                                : (caps.m_listing ? "Загрузка списка…" : "Нет доступных источников"))) {
            const char* group = nullptr;
            for (const auto& s : sources) {
                if (!group || std::string_view(group) != kind_group(s.m_kind)) {
                    group = kind_group(s.m_kind);
                    ImGui::SeparatorText(group);
                }
                ImGui::PushID(s.m_id.c_str());
                if (ImGui::Selectable(source_label(s).c_str(), s.m_id == state.m_live_source)) {
                    state.m_live_source = s.m_id;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0, gap);
        if (icon_button("##live_refresh", icon_t::refresh, {.m_tooltip = "Обновить список источников"})) {
            live->list_sources();
        }
        if (!caps.m_encoders_ready || caps.m_probing) {
            spinner("##live_probe", tok::spinner, color(p.m_accent));
            ImGui::SameLine();
            text_meta("Проверка кодировщиков видео…");
        }
        if (capture_blocked) {
            error_block("Нет доступа к захвату экрана",
                        caps.m_backend_error.empty() ? std::string_view("Захват экрана недоступен на этом компьютере.")
                                                     : std::string_view(caps.m_backend_error));
            if (ImGui::Button("Проверить снова")) {
                live->probe(true);
                live->list_sources();
            }
            ImGui::SetItemTooltip("После изменения разрешений в системе может понадобиться перезапуск PshonHub");
        }
        if (!caps.m_sources_error.empty()) {
            error_block("Не удалось получить список источников", caps.m_sources_error);
        }

        field_label("Название");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##live_name", state.m_live_name.data(), state.m_live_name.size());
        ImGui::PopTextWrapPos();
    };

    const auto draw_params_column = [&] {
        ImGui::PushTextWrapPos(0);
        const float half = std::floor((ImGui::GetContentRegionAvail().x - scaled(tok::space_md)) * 0.5f);

        // Разрешение и частота кадров — в две колонки.
        {
            const int src_h = source ? source->m_height : 0;
            const int src_w = source ? source->m_width : 0;
            static constexpr int k_heights[] = {2160, 1440, 1080, 900, 720, 540, 480};
            const std::string native = src_w > 0 ? std::format("Исходное ({}×{})", src_w, src_h) : std::string("Исходное");
            const auto height_label = [&](int h) {
                if (h == 0 || src_h == 0) {
                    return h == 0 ? native : std::format("{}p", h);
                }
                const int w = static_cast<int>(std::lround(static_cast<double>(src_w) * h / src_h)) & ~1;
                return std::format("{}×{}", w, h);
            };
            int current = settings.m_live_height;
            if (current > 0 && src_h > 0 && current >= src_h) {
                current = 0;
            }
            ImGui::BeginGroup();
            field_label("Разрешение");
            ImGui::SetNextItemWidth(half);
            if (begin_combo("##live_res", height_label(current).c_str())) {
                if (ImGui::Selectable(native.c_str(), current == 0)) {
                    settings.m_live_height = 0;
                    changed = true;
                }
                for (const int h : k_heights) {
                    if (src_h > 0 && h >= src_h) {
                        continue;
                    }
                    if (ImGui::Selectable(height_label(h).c_str(), current == h)) {
                        settings.m_live_height = h;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndGroup();
            ImGui::SameLine(0, scaled(tok::space_md));
            static constexpr double k_fps[] = {15, 24, 30, 60, 90, 120, 144, 165, 240};
            const double max_fps = source && source->m_refresh > 0 ? source->m_refresh + 0.5 : 240;
            ImGui::BeginGroup();
            field_label("Частота кадров");
            ImGui::SetNextItemWidth(half);
            if (begin_combo("##live_fps", std::format("{:g} к/с", settings.m_live_fps).c_str())) {
                for (const double f : k_fps) {
                    if (f > max_fps) {
                        continue;
                    }
                    if (ImGui::Selectable(std::format("{:g} к/с", f).c_str(), settings.m_live_fps == f)) {
                        settings.m_live_fps = f;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndGroup();
        }

        // Звук
        {
            const char* audio_label = settings.m_live_audio == "none"          ? "Без звука"
                                      : settings.m_live_audio == "application" ? "Звук приложения"
                                                                               : "Звук системы";
            field_label("Звук");
            ImGui::SetNextItemWidth(-1);
            if (begin_combo("##live_audio", audio_label)) {
                if (ImGui::Selectable("Без звука", settings.m_live_audio == "none")) {
                    settings.m_live_audio = "none";
                    changed = true;
                }
                if ((bc.m_system_audio || test) && ImGui::Selectable("Звук системы", settings.m_live_audio == "system")) {
                    settings.m_live_audio = "system";
                    changed = true;
                }
                if (bc.m_application_audio && ImGui::Selectable("Звук приложения", settings.m_live_audio == "application")) {
                    settings.m_live_audio = "application";
                    changed = true;
                }
                ImGui::EndCombo();
            }
            if (settings.m_live_audio == "application") {
                std::vector<const capture::source_t*> apps;
                for (const auto& s : caps.m_sources) {
                    if (s.m_kind == capture::source_kind_t::application) {
                        apps.push_back(&s);
                    }
                }
                if (state.m_live_audio_app.empty() && source && source->m_kind == capture::source_kind_t::application) {
                    state.m_live_audio_app = source->m_id;
                }
                const auto it = std::ranges::find_if(apps, [&](const auto* a) { return a->m_id == state.m_live_audio_app; });
                field_label("Приложение");
                ImGui::SetNextItemWidth(-1);
                if (begin_combo("##live_audio_app", it != apps.end() ? (*it)->m_title.c_str() : "Выберите приложение")) {
                    for (const auto* a : apps) {
                        ImGui::PushID(a->m_id.c_str());
                        if (ImGui::Selectable(a->m_title.c_str(), a->m_id == state.m_live_audio_app)) {
                            state.m_live_audio_app = a->m_id;
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndCombo();
                }
            }
            if (settings.m_live_audio == "system" && !test) {
                toggle_row("##live_own_audio", "Включать звук PshonHub", &state.m_live_include_own_audio);
                if (!bc.m_exclude_own_audio) {
                    text_meta("На этой системе захват общего звука требует включить звук PshonHub");
                }
            }
        }
        changed |= toggle_row("##live_cursor", "Показывать курсор", &settings.m_live_cursor);
        changed |= toggle_row("##live_relay", "Только через TURN (скрыть IP-адрес)", &settings.m_live_relay_only);
        ImGui::SetItemTooltip("Зрители не узнают ваш IP-адрес. Работает, только если на сервере настроен TURN");

        // Расширенные параметры — по запросу. Во время эфира также доступны для перезапуска с новыми.
        disclosure("##live_advanced", "Расширенные параметры", &state.m_live_advanced);
        if (state.m_live_advanced) {
            const auto& encoders = caps.m_media.m_encoders;
            const auto pref = live::parse_codec_preference(settings.m_live_codec).value_or(live::codec_preference_t::automatic);
            label_cell("Кодек");
            if (begin_combo("##live_codec", codec_label(pref))) {
                if (ImGui::Selectable(codec_label(live::codec_preference_t::automatic), pref == live::codec_preference_t::automatic)) {
                    settings.m_live_codec = "auto";
                    settings.m_live_encoder.clear();
                    changed = true;
                }
                ImGui::SetItemTooltip("Для каждого зрителя — лучший кодек, который он декодирует аппаратно: AV1, затем HEVC, затем H.264");
                for (const auto c : {live::codec_preference_t::av1, live::codec_preference_t::hevc, live::codec_preference_t::h264}) {
                    const auto codec = live::parse_codec(live::to_string(c));
                    const bool available = codec && std::ranges::any_of(encoders, [&](const auto& e) { return e.m_codec == *codec; });
                    if (available && ImGui::Selectable(codec_label(c), pref == c)) {
                        settings.m_live_codec = std::string(live::to_string(c));
                        settings.m_live_encoder.clear();
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            const auto codec = live::parse_codec(settings.m_live_codec);
            if (codec) {
                const auto* selected = [&]() -> const live::encoder_desc_t* {
                    for (const auto& e : encoders) {
                        if (e.m_name == settings.m_live_encoder) {
                            return &e;
                        }
                    }
                    return nullptr;
                }();
                label_cell("Кодировщик");
                if (begin_combo("##live_encoder", selected ? selected->m_label.c_str() : "Автоматически")) {
                    if (ImGui::Selectable("Автоматически", !selected)) {
                        settings.m_live_encoder.clear();
                        changed = true;
                    }
                    for (const auto& e : encoders) {
                        if (e.m_codec != *codec) {
                            continue;
                        }
                        const std::string label = e.m_label + (e.m_hardware ? "  · аппаратный" : "  · процессор");
                        if (ImGui::Selectable(label.c_str(), selected == &e)) {
                            settings.m_live_encoder = e.m_name;
                            changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            const bool any_hw = std::ranges::any_of(encoders, [](const auto& e) { return e.m_hardware; });
            if (any_hw && settings.m_live_encoder.empty()) {
                changed |= toggle_row("##live_hw", "Аппаратное кодирование", &settings.m_live_hardware,
                                      settings.m_live_hardware ? nullptr : "Процессор нагружен сильнее");
            }
            const auto mode = live::parse_quality_mode(settings.m_live_mode).value_or(live::quality_mode_t::balanced);
            label_cell("Режим");
            if (begin_combo("##live_mode", mode_label(mode))) {
                for (const auto m : {live::quality_mode_t::low_latency, live::quality_mode_t::balanced, live::quality_mode_t::quality}) {
                    if (ImGui::Selectable(mode_label(m), mode == m)) {
                        settings.m_live_mode = std::string(live::to_string(m));
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            const bool ten_bit = std::ranges::any_of(encoders, [](const auto& e) { return e.m_ten_bit; });
            if (caps.m_backend.m_hdr && ten_bit && source && source->m_hdr) {
                changed |= toggle_row("##live_hdr", "HDR (10 бит)", &settings.m_live_hdr);
                ImGui::SetItemTooltip("BT.2020 PQ, 10 бит. Зрителям без HDR-экрана картинка может казаться тусклее");
            }
            if (settings.m_live_audio != "none") {
                static constexpr int k_audio[] = {64, 96, 128, 160, 192, 256, 320};
                label_cell("Битрейт звука");
                if (begin_combo("##live_abr", std::format("Opus {} кбит/с", settings.m_live_audio_kbps).c_str())) {
                    for (const int k : k_audio) {
                        if (ImGui::Selectable(std::format("Opus {} кбит/с", k).c_str(), settings.m_live_audio_kbps == k)) {
                            settings.m_live_audio_kbps = k;
                            changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            // Битрейт видео меняется и на лету во время трансляции.
            bool automatic = settings.m_live_bitrate_kbps == 0;
            if (toggle_row("##live_bitrate_auto", "Битрейт видео автоматически", &automatic)) {
                settings.m_live_bitrate_kbps = automatic ? 0 : static_cast<int>(state.m_live_bitrate_mbps * 1000);
                changed = true;
                bitrate_changed = true;
            }
            ImGui::SetItemTooltip("Поток подстраивается под канал каждого зрителя");
            if (!automatic) {
                label_cell("Битрейт видео");
                if (ImGui::SliderFloat("##live_bitrate", &state.m_live_bitrate_mbps, 0.5f, 100.0f, "%.1f Мбит/с",
                                       ImGuiSliderFlags_Logarithmic)) {
                    settings.m_live_bitrate_kbps = static_cast<int>(state.m_live_bitrate_mbps * 1000);
                    changed = true;
                    bitrate_changed = true;
                }
            }
        }
        ImGui::PopTextWrapPos();
    };

    if (two_columns) {
        const float left_w = std::floor((fields_w - col_gap) * 0.5f);
        const float right_w = fields_w - left_w - col_gap;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##live_left", ImVec2(left_w, 0), ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        draw_source_column();
        ImGui::EndChild();
        ImGui::SameLine(0, col_gap);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##live_right", ImVec2(right_w, 0), ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        draw_params_column();
        ImGui::EndChild();
    } else {
        draw_source_column();
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        draw_params_column();
    }
    ImGui::EndChild();

    // Подвал
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    zone_divider();
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(estimate.c_str());
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - style.ItemSpacing.y + scaled(tok::space_xs));
    text_meta(caveat);
    notice_block(k_p2p_notice, p.m_warning);
    ImGui::PopTextWrapPos();
    if (changed) {
        app.save_settings();
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    const float close_w = scaled(tok::button_w);
    const bool audio_scope_unavailable = !test && settings.m_live_audio == "system" &&
                                         !bc.m_exclude_own_audio && !state.m_live_include_own_audio;
    const char* reason = capture_blocked                                ? "Нет доступа к захвату экрана"
                         : !app.room().can_stream()                      ? "Владелец комнаты не разрешил вам трансляции"
                         : audio_scope_unavailable                       ? "Разрешите включать звук PshonHub"
                         : source == nullptr                             ? "Выберите, что транслировать"
                         : !caps.m_encoders_ready || caps.m_probing      ? "Идёт проверка кодировщиков"
                         : settings.m_live_audio == "application" && state.m_live_audio_app.empty() ? "Выберите приложение для звука"
                                                                                                     : nullptr;
    if (!running) {
        const float start_w = scaled(tok::button_w);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - close_w - start_w - gap);
        if (ImGui::Button("Отмена", ImVec2(close_w, 0))) {
            close = true;
        }
        ImGui::SameLine(0, gap);
        if (accent_button("Начать", ImVec2(start_w, 0), reason == nullptr)) {
            live->start(options_from_settings(app, state, source));
            close = true;
        }
        if (reason) {
            ImGui::SetItemTooltip("%s", reason);
        }
    } else {
        const char* restart = "Перезапустить с этими параметрами";
        const float restart_w = ImGui::CalcTextSize(restart).x + style.FramePadding.x * 2;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - close_w - restart_w - gap));
        if (ImGui::Button("Закрыть", ImVec2(close_w, 0))) {
            close = true;
        }
        ImGui::SameLine(0, gap);
        if (accent_button(restart, ImVec2(restart_w, 0), reason == nullptr)) {
            live->restart(options_from_settings(app, state, source));
            close = true;
        }
        ImGui::SetItemTooltip("%s", reason ? reason
                                           : "Источник, разрешение, кодек и звук применяются перезапуском: зрители переподключатся сами");
    }
    if (close) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (running && bitrate_changed) {
        live->set_bitrate(static_cast<int64_t>(settings.m_live_bitrate_kbps) * 1000);
    }
#endif
}

std::string live_placeholder_text(app_t& app) {
    const auto* request = app.playback().request();
    if (!request) {
        return {};
    }
    if (!request->m_placeholder.empty()) {
        return request->m_placeholder;
    }
    if (request->m_feed) {
        const std::string text = request->m_feed->state_text();
        return text.empty() ? std::string("Ожидание первого кадра…") : text;
    }
    return {};
}

std::string live_diagnostics_text(app_t& app) {
#if PH_HAVE_LIVE
    const auto* request = app.playback().request();
    const media_item_t* item = app.room().current_item();
    if (!request || !request->m_feed || !item || !app.live()) {
        return {};
    }
    const auto id = protocol::parse_live_locator(item->m_locator);
    for (const auto& d : app.live()->watch_diagnostics()) {
        if (!id || d.m_stream != *id) {
            continue;
        }
        if (!d.m_state.empty()) {
            return "трансляция: " + d.m_state;
        }
        const auto& st = d.m_stats;
        return std::format("трансляция: {} {}{} · {}×{} · {} · {}\n"
                           "принято {} · {:.0f} к/с · потери {:.1f}% · RTT {} мс · задержка ≈{:.0f} мс (оценка)",
                           st.m_remote.m_codec, st.m_remote.m_encoder, st.m_remote.m_hardware ? " (аппаратно)" : "",
                           st.m_remote.m_width, st.m_remote.m_height,
                           st.m_peer.m_route == live::route_t::relay ? "через TURN" : "напрямую",
                           st.m_peer.m_ipv6 ? "IPv6" : "IPv4", format_bps(st.m_receive_bps), st.m_received_fps,
                           st.m_loss * 100, st.m_peer.m_rtt_ms, d.m_latency_ms);
    }
#else
    (void)app;
#endif
    return {};
}

bool live_needs_animation(app_t& app) {
#if PH_HAVE_LIVE
    return app.live() && (app.live()->state() == client::live_state_t::preparing ||
                          app.live()->state() == client::live_state_t::starting || app.live()->caps().m_probing ||
                          app.live()->preview_loading());
#else
    (void)app;
    return false;
#endif
}

} // namespace ph::ui
