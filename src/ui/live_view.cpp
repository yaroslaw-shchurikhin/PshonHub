#include "ui/theme.hpp"
#include "ui/views.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdlib>
#include <format>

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

void draw_streams_toolbar(app_t& app, main_ui_state_t& state, float width) {
    const palette_t& p = palette();
    auto& room = app.room();
    const float btn = scaled(tok::control_h);
    const float gap = scaled(tok::space_xs);
    const float y = ImGui::GetCursorPosY();
    const float x0 = ImGui::GetCursorPosX();
    const auto center_text = [&] { ImGui::SetCursorPosY(y + std::floor((btn - ImGui::GetTextLineHeight()) * 0.5f)); };
#if !PH_HAVE_LIVE
    (void)state;
    (void)p;
    (void)room;
    push_role(text_role_t::meta);
    center_text();
    text_dim("Эта сборка PshonHub собрана без трансляций");
    ImGui::PopFont();
    ImGui::SetCursorPos(ImVec2(x0 + width - btn, y));
    icon_button("##own_stream", icon_t::live,
                {.m_tooltip = "Начать свой эфир", .m_disabled_tooltip = "Эта сборка PshonHub собрана без трансляций",
                 .m_disabled = true});
#else
    auto* live = app.live();
    const auto live_state = live ? live->state() : client::live_state_t::idle;
    const bool running = live_state != client::live_state_t::idle;
    // Слева — состояние своего эфира; справа — его параметры и «начать или завершить».
    const float right_w = running ? btn * 2 + gap : btn;
    if (running) {
        push_role(text_role_t::body_strong);
        center_text();
        status_dot(color(p.m_danger));
        ImGui::SameLine(0, scaled(tok::space_sm));
        center_text();
        const int64_t elapsed_s = (time::steady_us() - live->started_us()) / 1'000'000;
        std::string text = "Запуск трансляции…";
        if (live_state == client::live_state_t::live) {
            const auto* own = room.stream(live->stream_id());
            text = std::format("Вы в эфире · {} · {}", viewers_text(own ? own->m_viewers.size() : 0),
                               str::format_duration(static_cast<double>(elapsed_s)));
        }
        text_ellipsis(text, std::max(0.0f, width - right_w - scaled(tok::space_md) - (ImGui::GetCursorPosX() - x0)));
        ImGui::PopFont();
    } else {
        push_role(text_role_t::meta);
        center_text();
        text_ellipsis(room.can_stream() ? "Свой эфир не запущен" : "Владелец комнаты не разрешил вам трансляции",
                      std::max(0.0f, width - right_w - scaled(tok::space_md)));
        ImGui::PopFont();
    }
    ImGui::SetCursorPos(ImVec2(x0 + width - right_w, y));
    if (running) {
        if (icon_button("##own_stream_params", icon_t::sliders, {.m_tooltip = "Параметры своего эфира"})) {
            state.m_live_open = true;
        }
        ImGui::SameLine(0, gap);
    }
    icon_button_options_t toggle{.m_tooltip = running ? "Завершить свой эфир" : "Начать свой эфир"};
    toggle.m_active = running;
    toggle.m_disabled = !running && (!live || !room.can_stream());
    toggle.m_disabled_tooltip = "Владелец комнаты не разрешил вам трансляции";
    if (icon_button("##own_stream", icon_t::live, toggle)) {
        if (running) {
            live->stop();
        } else {
            state.m_live_open = true;
        }
    }
#endif
    ImGui::SetCursorPos(ImVec2(x0, y + btn));
    ImGui::Dummy(ImVec2(0, 0));
}

void draw_streams_stage_empty(app_t& app, main_ui_state_t& state, ImVec2 min, ImVec2 max) {
    auto& room = app.room();
    const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
    std::string text;
    const char* button = nullptr;
    bool accent = false;
    room_section_t go_to = state.m_section;
    bool open_live = false;
    const auto* current = room.current_item();
    const auto room_stream = current ? protocol::parse_live_locator(current->m_locator) : std::nullopt;
    const bool any_foreign = std::ranges::any_of(room.streams(), [&](const auto& s) { return s.m_owner != room.member_id(); });
    if (room_stream && room.stream(*room_stream)) {
        text = std::format("Комната смотрит эфир «{}»", current->m_title);
        button = "Смотреть вместе";
        go_to = room_section_t::watch;
    } else if (any_foreign) {
        text = "Выберите эфир в списке, чтобы смотреть его у себя. Комната продолжит без вас";
    } else if (!room.streams().empty()) {
        text = "Ваш эфир идёт. Его видят те, кто открыл его у себя, или все, если показать его комнате";
    } else {
        text = "Сейчас никто не транслирует";
#if PH_HAVE_LIVE
        if (room.can_stream() && app.live() && app.live()->state() == client::live_state_t::idle) {
            button = "Начать свой эфир";
            accent = true;
            open_live = true;
        }
#endif
    }
    const float wrap = std::min(max.x - min.x - scaled(tok::space_3xl), scaled(tok::placeholder_wrap));
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap);
    const float button_h = button ? ImGui::GetFrameHeight() + scaled(tok::space_md) : 0.0f;
    const float top = center.y - (ts.y + button_h) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(center.x - ts.x * 0.5f, top));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::PushStyleColor(ImGuiCol_Text, palette().m_text_dim);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    if (button) {
        const float w = std::max(scaled(tok::button_w), ImGui::CalcTextSize(button).x + ImGui::GetStyle().FramePadding.x * 2);
        ImGui::SetCursorScreenPos(ImVec2(center.x - w * 0.5f, top + ts.y + scaled(tok::space_md)));
        const bool clicked = accent ? accent_button(button, ImVec2(w, 0)) : ImGui::Button(button, ImVec2(w, 0));
        if (clicked) {
            // Только навигация или открытие диалога: эфир и воспроизведение комнаты не меняются.
            state.m_section = go_to;
            state.m_live_open = open_live;
        }
    }
}

void draw_streams_panel(app_t& app, main_ui_state_t& state) {
    auto& room = app.room();
    const palette_t& p = palette();
    if (!room.server_supports("live")) {
        ImGui::PushTextWrapPos(0);
        text_dim("Сервер этой комнаты не поддерживает трансляции. Нужен сервер PshonHub 0.6 или новее.");
        ImGui::PopTextWrapPos();
        return;
    }
#if !PH_HAVE_LIVE
    (void)state;
    (void)p;
    ImGui::PushTextWrapPos(0);
    text_dim("Эта сборка PshonHub собрана без трансляций.");
    ImGui::PopTextWrapPos();
#else
    (void)state;
    auto* live = app.live();
    if (!live) {
        return;
    }
    using client::stream_action_t;
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = scaled(tok::space_sm);
    ImGui::PushTextWrapPos(0);
    if (live->state() == client::live_state_t::live && app.settings().m_show_diagnostics &&
        disclosure("##send_diag", "Диагностика отправки")) {
        draw_sender_diagnostics(*live);
    }

    const auto& streams = room.streams();
    if (streams.empty()) {
        text_meta("Сейчас никто не транслирует");
    } else {
        push_role(text_role_t::body_strong);
        ImGui::TextUnformatted(std::format("В эфире · {}", streams.size()).c_str());
        ImGui::PopFont();
    }
    const auto* current = room.current_item();
    const auto room_stream = current ? protocol::parse_live_locator(current->m_locator) : std::nullopt;
    for (const auto& s : streams) {
        ImGui::PushID(s.m_id.c_str());
        const ImVec2 row = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(row, ImVec2(row.x + width, row.y + scaled(tok::line)), color(p.m_border));
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        const bool own = s.m_owner == room.member_id();
        push_role(text_role_t::body_strong);
        status_dot(color(p.m_danger));
        ImGui::SameLine(0, gap);
        text_ellipsis(s.m_name, ImGui::GetContentRegionAvail().x);
        ImGui::PopFont();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_hair));
        std::string status = std::format("В эфире · {} · {}", own ? std::string("вы") : member_name(app, s.m_owner),
                                         viewers_text(s.m_viewers.size()));
        if (app.stream_action_state(stream_action_t::return_to_room, s.m_id).m_visible) {
            status += " · у вас";
        }
        if (room_stream == s.m_id) {
            status += " · показывается всем";
        }
        text_meta(status);
        if (const std::string meta = stream_meta(s); !meta.empty()) {
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_hair));
            text_meta(meta);
        }
        // Кнопки в ряд, перенос — если ряд не помещается. Каждое действие — по id этого эфира.
        float x = 0;
        const auto action_button = [&](stream_action_t action, const char* label, const char* tooltip) {
            const auto st = app.stream_action_state(action, s.m_id);
            if (!st.m_visible) {
                return;
            }
            const float w = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2;
            if (x > 0 && x + gap + w <= width) {
                ImGui::SameLine(0, gap);
                x += gap + w;
            } else {
                x = w;
            }
            ImGui::BeginDisabled(!st.m_enabled);
            if (ImGui::Button(label)) {
                app.run_stream_action(action, s.m_id);
            }
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("%s", st.m_reason ? st.m_reason : tooltip);
        };
        action_button(stream_action_t::watch_here, "Смотреть у себя", "Только у вас: комната продолжает своё, вы её не задерживаете");
        action_button(stream_action_t::return_to_room, "Вернуться к комнате", "Закрыть эфир у себя и продолжить с комнатой");
        action_button(stream_action_t::show_to_all, "Показать всем", "Добавить в очередь комнаты и включить у всех");
        action_button(stream_action_t::stop, "Остановить", "Остановить чужую трансляцию (владелец комнаты)");
        ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
        ImGui::PopID();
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

    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    notice_block(k_p2p_notice, p.m_border);
    ImGui::PopTextWrapPos();
#endif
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
    if (!begin_dialog(k_dialog, tok::dialog_live_w)) {
        return;
    }
    const auto& caps = live->caps();
    const bool running = live->state() != client::live_state_t::idle;
    const palette_t& p = palette();
    const ImGuiStyle& style = ImGui::GetStyle();
    bool changed = false;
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
    ImGui::PushTextWrapPos(0);
    const float gap = scaled(tok::space_sm);
    const float half = std::floor((ImGui::GetContentRegionAvail().x - scaled(tok::space_md)) * 0.5f);

    // Источник и его ошибка — наверху.
    ImGui::BeginDisabled(running);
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
    ImGui::EndDisabled();
    if (!caps.m_encoders_ready || caps.m_probing) {
        spinner("##live_probe", tok::spinner, color(p.m_accent));
        ImGui::SameLine();
        text_meta("Проверка кодировщиков видео…");
    }
    const bool capture_blocked = !caps.m_backend_ok && !caps.m_probing && caps.m_decoders_ready && !test_source_enabled();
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

    ImGui::BeginDisabled(running);
    field_label("Название");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##live_name", state.m_live_name.data(), state.m_live_name.size());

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
    const auto& bc = caps.m_backend;
    const bool test = state.m_live_source == "test";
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
    ImGui::EndDisabled();

    // Расширенные параметры — по запросу.
    disclosure("##live_advanced", "Расширенные параметры", &state.m_live_advanced);
    if (state.m_live_advanced) {
        const auto& encoders = caps.m_media.m_encoders;
        ImGui::BeginDisabled(running);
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
        ImGui::EndDisabled();
        // Битрейт видео меняется и во время трансляции.
        bool automatic = settings.m_live_bitrate_kbps == 0;
        if (toggle_row("##live_bitrate_auto", "Битрейт видео автоматически", &automatic)) {
            settings.m_live_bitrate_kbps = automatic ? 0 : static_cast<int>(state.m_live_bitrate_mbps * 1000);
            changed = true;
        }
        ImGui::SetItemTooltip("Поток подстраивается под канал каждого зрителя");
        if (!automatic) {
            label_cell("Битрейт видео");
            if (ImGui::SliderFloat("##live_bitrate", &state.m_live_bitrate_mbps, 0.5f, 100.0f, "%.1f Мбит/с",
                                   ImGuiSliderFlags_Logarithmic)) {
                settings.m_live_bitrate_kbps = static_cast<int>(state.m_live_bitrate_mbps * 1000);
                changed = true;
            }
        }
    }
    ImGui::PopTextWrapPos();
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
    if (!running) {
        const char* reason = capture_blocked                                ? "Нет доступа к захвату экрана"
                             : !app.room().can_stream()                      ? "Владелец комнаты не разрешил вам трансляции"
                             : audio_scope_unavailable                       ? "Разрешите включать звук PshonHub"
                             : source == nullptr                             ? "Выберите, что транслировать"
                             : !caps.m_encoders_ready || caps.m_probing      ? "Идёт проверка кодировщиков"
                             : settings.m_live_audio == "application" && state.m_live_audio_app.empty() ? "Выберите приложение для звука"
                                                                                                         : nullptr;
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
        if (accent_button(restart, ImVec2(restart_w, 0), !audio_scope_unavailable)) {
            const auto restart_options = options_from_settings(app, state, source);
            live->stop();
            live->start(restart_options);
            close = true;
        }
        ImGui::SetItemTooltip("Разрешение, кодек и звук меняются только перезапуском: зрители переподключатся сами");
    }
    if (close) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (running && changed) {
        live->set_bitrate(static_cast<int64_t>(settings.m_live_bitrate_kbps) * 1000);
    }
#endif
}

std::string live_placeholder_text(app_t& app) {
    const auto* request = app.playback().request();
    if (!request) {
        const auto& over = app.playback().override_item();
        return over ? std::string("Подключение к трансляции…") : std::string();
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
    const auto& over = app.playback().override_item();
    const media_item_t* item = over ? &*over : app.room().current_item();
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
                          app.live()->state() == client::live_state_t::starting || app.live()->caps().m_probing);
#else
    (void)app;
    return false;
#endif
}

} // namespace ph::ui
