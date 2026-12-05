#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/strings.hpp"
#include "platform/platform.hpp"
#include "sources/local/local_source.hpp"
#include "ui/theme.hpp"
#include "ui/views.hpp"

#include <algorithm>
#include <cstring>
#include <format>

namespace ph::ui {

namespace {

template <size_t n>
void copy_to(std::array<char, n>& buffer, std::string_view text) {
    const size_t len = std::min(text.size(), n - 1);
    std::memcpy(buffer.data(), text.data(), len);
    buffer[len] = '\0';
}

bool setting_toggle(const char* id, const char* label, bool* value, const char* hint = nullptr) {
    const bool changed = toggle(id, value);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (hint) {
        ImGui::Indent(ImGui::GetFrameHeight() * 1.8f + ImGui::GetStyle().ItemSpacing.x);
        ImGui::PushTextWrapPos(0);
        text_dim(hint);
        ImGui::PopTextWrapPos();
        ImGui::Unindent(ImGui::GetFrameHeight() * 1.8f + ImGui::GetStyle().ItemSpacing.x);
    }
    return changed;
}

void tool_status(const tools::tool_status_t& status, const char* title) {
    const palette_t& p = palette();
    status_dot(status.m_working ? color(p.m_success) : color(p.m_danger), tok::dot_lg);
    ImGui::SameLine();
    ImGui::PushFont(fonts().m_semibold, 0);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::SameLine();
    if (status.m_working) {
        text_dim(std::format("{} · {}", status.m_version, tools::to_string(status.m_origin)));
        ImGui::PushTextWrapPos(0);
        text_dim(path_to_utf8(status.m_path));
        ImGui::PopTextWrapPos();
    } else {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(p.m_danger, "%s", status.m_problem.c_str());
        ImGui::PopTextWrapPos();
    }
}

void tab_general(app_t& app, window_requests_t& requests) {
    auto& s = app.settings();
    section_title("Внешний вид");
    bool light = s.m_theme == config::theme_t::light;
    if (setting_toggle("##light", "Светлая тема", &light)) {
        s.m_theme = light ? config::theme_t::light : config::theme_t::dark;
        requests.m_theme_changed = true;
    }
    text_dim("Масштаб интерфейса (0 — как у системы)");
    ImGui::SetNextItemWidth(scaled(tok::field_md));
    if (ImGui::SliderFloat("##ui_scale", &s.m_ui_scale, 0.0f, 2.5f, s.m_ui_scale <= 0 ? "авто" : "%.2f×")) {
        requests.m_theme_changed = true;
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Профиль");
    text_dim("Имя, которое видят участники");
    static std::array<char, 64> name{};
    if (ImGui::IsWindowAppearing() || name[0] == '\0') {
        copy_to(name, s.m_display_name);
    }
    ImGui::SetNextItemWidth(scaled(tok::field_xl));
    if (ImGui::InputText("##display_name", name.data(), name.size())) {
        s.m_display_name = name.data();
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        app.room().set_name(s.m_display_name);
    }
}

void tab_playback(app_t& app, main_ui_state_t& state) {
    auto& s = app.settings();
    section_title("Качество");
    text_dim("Максимальное разрешение по умолчанию");
    static constexpr std::pair<int, const char*> k_heights[] = {
        {0, "Без ограничения"}, {2160, "2160p (4K)"}, {1440, "1440p"}, {1080, "1080p"}, {720, "720p"}, {480, "480p"}};
    ImGui::SetNextItemWidth(scaled(tok::field_md));
    const char* current = "1080p";
    for (const auto& [h, label] : k_heights) {
        if (h == s.m_max_height) {
            current = label;
        }
    }
    if (ImGui::BeginCombo("##max_height", current)) {
        for (const auto& [h, label] : k_heights) {
            if (ImGui::Selectable(label, h == s.m_max_height)) {
                s.m_max_height = h;
            }
        }
        ImGui::EndCombo();
    }
    setting_toggle("##av1", "Предпочитать AV1", &s.m_prefer_av1,
                   "AV1 экономнее по трафику, но аппаратно декодируется только на новых GPU "
                   "(Apple M3+, NVIDIA RTX 30+, Intel Arc/11 gen+, AMD RX 6000+). Иначе выбирается VP9/H.264.");
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Вход YouTube (видео 18+)");
    ImGui::PushTextWrapPos(0);
    text_dim("Для видео с возрастным ограничением YouTube требует вход. PshonHub может использовать вход из "
             "браузера, где вы уже вошли в YouTube: данные входа читает yt-dlp на этом компьютере, на сервер "
             "комнат и другим участникам они не передаются. Вход используется только для видео, которые без "
             "него не открываются. Google иногда временно ограничивает аккаунты, используемые с yt-dlp, — "
             "надёжнее войти в браузере второстепенным аккаунтом.");
    ImGui::PopTextWrapPos();
    static constexpr std::pair<const char*, const char*> k_browsers[] = {
        {"", "Не использовать"}, {"safari", "Safari"}, {"chrome", "Google Chrome"}, {"firefox", "Firefox"},
        {"zen", "Zen Browser"}, {"edge", "Microsoft Edge"}, {"brave", "Brave"}, {"chromium", "Chromium"}, {"opera", "Opera"},
        {"vivaldi", "Vivaldi"}};
    const char* browser_label = "Не использовать";
    for (const auto& [id, label] : k_browsers) {
        if (s.m_youtube_auth_browser == id) {
            browser_label = label;
        }
    }
    ImGui::SetNextItemWidth(scaled(tok::field_md));
    if (ImGui::BeginCombo("##auth_browser", browser_label)) {
        for (const auto& [id, label] : k_browsers) {
            if (ImGui::Selectable(label, s.m_youtube_auth_browser == id)) {
                s.m_youtube_auth_browser = id;
                app.save_settings();
            }
        }
        ImGui::EndCombo();
    }
    if (!s.m_youtube_auth_browser.empty()) {
        ImGui::PushTextWrapPos(0);
        if (const std::string hint = platform::browser_data_access_hint(); !hint.empty()) {
            text_dim(hint);
            if (ImGui::Button("Открыть «Полный доступ к диску»")) {
                platform::open_browser_data_access_settings();
            }
        }
        const bool chromium = s.m_youtube_auth_browser != "safari" && s.m_youtube_auth_browser != "firefox" &&
                              s.m_youtube_auth_browser != "zen";
        if (const std::string hint = platform::chromium_cookies_hint(); chromium && !hint.empty()) {
            text_dim(hint);
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Декодирование");
    static constexpr std::pair<const char*, const char*> k_hwdec[] = {
        {"auto-safe", "Аппаратное (рекомендуется)"},
        {"auto-copy-safe", "Аппаратное с копированием (совместимость)"},
        {"no", "Программное"},
    };
    const char* hw_label = s.m_hwdec.c_str();
    for (const auto& [id, label] : k_hwdec) {
        if (s.m_hwdec == id) {
            hw_label = label;
        }
    }
    ImGui::SetNextItemWidth(scaled(tok::field_xl));
    if (ImGui::BeginCombo("##hwdec", hw_label)) {
        for (const auto& [id, label] : k_hwdec) {
            if (ImGui::Selectable(label, s.m_hwdec == id)) {
                s.m_hwdec = id;
                app.notify("Режим декодирования применится после перезапуска приложения");
            }
        }
        ImGui::EndCombo();
    }
    const auto& st = app.player().status();
    text_dim(std::format("Сейчас: {}", st.m_hwdec.empty() ? "нет видео" : st.m_hwdec == "no" ? "программное" : st.m_hwdec));
    if (setting_toggle("##video_off_hidden", "Не декодировать видео в свёрнутом окне", &s.m_video_off_when_hidden,
                       "Пока окно свёрнуто (и PiP закрыт), видео не загружается и не декодируется — звук идёт "
                       "дальше. Экономит батарею и трафик; при разворачивании видео возвращается за доли секунды.")) {
        app.save_settings();
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Локальные файлы");
    ImGui::PushTextWrapPos(0);
    text_dim("Для синхронного просмотра локального файла он должен быть у каждого участника. "
             "Приложение ищет файл с тем же именем и размером в этих папках.");
    ImGui::PopTextWrapPos();
    bool changed = false;
    for (size_t i = 0; i < s.m_library_folders.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        ImGui::TextUnformatted(s.m_library_folders[i].c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Убрать")) {
            s.m_library_folders.erase(s.m_library_folders.begin() + static_cast<std::ptrdiff_t>(i));
            changed = true;
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
    ImGui::SetNextItemWidth(-scaled(tok::field_sm));
    ImGui::InputTextWithHint("##library", "/путь/к/папке", state.m_library_folder.data(), state.m_library_folder.size());
    ImGui::SameLine();
    if (ImGui::Button("Добавить", ImVec2(-1, 0)) && state.m_library_folder[0]) {
        s.m_library_folders.emplace_back(state.m_library_folder.data());
        state.m_library_folder[0] = '\0';
        changed = true;
    }
    if (changed) {
        if (auto* local = dynamic_cast<sources::local_source_t*>(app.media().registry().find("local"))) {
            std::vector<std::filesystem::path> folders;
            for (const auto& f : s.m_library_folders) {
                folders.push_back(utf8_to_path(f));
            }
            local->set_library_folders(std::move(folders));
        }
    }
}

void tab_network(app_t& app, main_ui_state_t& state) {
    auto& s = app.settings();
    section_title("SOCKS5-прокси");
    ImGui::PushTextWrapPos(0);
    text_dim("Используется для доступа к YouTube и другим сервисам. Имена разрешаются на стороне прокси "
             "(socks5h). Для плеера приложение поднимает локальный мост HTTP→SOCKS5 на 127.0.0.1, "
             "так как FFmpeg не поддерживает SOCKS напрямую.");
    ImGui::PopTextWrapPos();
    bool apply = setting_toggle("##proxy_enabled", "Использовать прокси", &s.m_proxy_enabled);
    text_dim("Адрес (host:port, socks5h://user:pass@host:port)");
    ImGui::SetNextItemWidth(scaled(tok::field_2xl));
    if (ImGui::InputText("##proxy_url", state.m_proxy_url.data(), state.m_proxy_url.size())) {
        s.m_proxy_url = state.m_proxy_url.data();
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        apply = true;
    }
    if (!net::socks_proxy_t::parse(s.m_proxy_url)) {
        ImGui::TextColored(palette().m_danger, "Некорректный адрес прокси");
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    text_dim("Через прокси идут:");
    for (auto* source : app.media().registry().with(media::capability_t::network)) {
        const auto& id = source->info().m_id;
        bool on = !s.m_proxy_for_source.contains(id) || s.m_proxy_for_source[id];
        if (setting_toggle(("##proxy_src_" + id).c_str(), source->info().m_display_name.c_str(), &on)) {
            s.m_proxy_for_source[id] = on;
        }
    }
    setting_toggle("##proxy_downloads", "Миниатюры, загрузка yt-dlp и обновлений", &s.m_proxy_for_downloads);
    setting_toggle("##proxy_server", "Подключение к серверу комнат", &s.m_proxy_for_server,
                   "Применяется при следующем подключении.");
    if (apply) {
        app.apply_network_settings();
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_xs)));
    text_dim(app.bridge_running() ? "Мост прокси запущен" : "Прокси не используется");
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Сервер комнат");
    text_dim(std::format("Текущий: {}", s.m_server_url));
}

void tab_sync(app_t& app) {
    auto& s = app.settings();
    section_title("Коррекция рассинхронизации");
    ImGui::PushTextWrapPos(0);
    text_dim("Небольшие отклонения устраняются плавным изменением скорости (незаметно на слух), "
             "крупные — перемоткой. Значения ниже подходят большинству сетей.");
    ImGui::PopTextWrapPos();
    bool changed = false;
    float dead = static_cast<float>(s.m_sync_dead_zone * 1000.0);
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    changed |= ImGui::SliderFloat("Допуск, мс", &dead, 10.0f, 300.0f, "%.0f");
    float seek = static_cast<float>(s.m_sync_seek_threshold);
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    changed |= ImGui::SliderFloat("Порог перемотки, с", &seek, 0.5f, 10.0f, "%.1f");
    float rate = static_cast<float>(s.m_sync_max_rate_adjust * 100.0);
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    changed |= ImGui::SliderFloat("Макс. изменение скорости, %", &rate, 0.0f, 10.0f, "%.1f");
    if (changed) {
        s.m_sync_dead_zone = dead / 1000.0;
        s.m_sync_seek_threshold = seek;
        s.m_sync_max_rate_adjust = rate / 100.0;
        sync::drift_config_t config;
        config.m_dead_zone = s.m_sync_dead_zone;
        config.m_settle_zone = std::min(config.m_settle_zone, s.m_sync_dead_zone * 0.5);
        config.m_seek_threshold = s.m_sync_seek_threshold;
        config.m_max_rate_adjust = s.m_sync_max_rate_adjust;
        app.playback().set_sync_config(config);
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    setting_toggle("##diag", "Показывать диагностику поверх видео", &s.m_show_diagnostics,
                   "Задержка, смещение часов, отклонение позиции, буферизация и применяемая коррекция.");
}

void tab_pip(app_t& app, window_requests_t& requests) {
    auto& s = app.settings();
    const auto caps = platform::window_caps();
    section_title("Картинка в картинке");
    if (!caps.m_notes.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(palette().m_warning, "%s", caps.m_notes.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::BeginDisabled(!caps.m_always_on_top);
    if (setting_toggle("##pip_top", "Поверх всех окон", &s.m_pip_always_on_top)) {
        requests.m_apply_pip_window = true;
    }
    ImGui::EndDisabled();
    setting_toggle("##pip_hide_main", "Скрывать основное окно в режиме PiP", &s.m_pip_hide_main);
    text_dim("Непрозрачность окна");
    ImGui::SetNextItemWidth(scaled(tok::field_lg));
    if (ImGui::SliderFloat("##pip_opacity", &s.m_pip_opacity, 0.2f, 1.0f, "%.2f")) {
        requests.m_apply_pip_window = true;
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Глобальные горячие клавиши");
    ImGui::BeginDisabled(!caps.m_global_hotkeys);
    if (setting_toggle("##hotkeys", "Включены", &s.m_global_hotkeys, "Работают, даже когда приложение не в фокусе.")) {
        requests.m_apply_pip_window = true;
    }
    ImGui::EndDisabled();
    for (auto key : {platform::hotkey_t::play_pause, platform::hotkey_t::toggle_pip, platform::hotkey_t::seek_back,
                     platform::hotkey_t::seek_forward, platform::hotkey_t::next}) {
        text_dim(platform::hotkey_label(key));
    }
}

void tab_dependencies(app_t& app, main_ui_state_t& state) {
    auto& s = app.settings();
    auto& deps = app.deps();
    if (!deps.m_checked && !deps.m_checking) {
        app.check_dependencies();
    }
    section_title("Внешние инструменты");
    if (deps.m_checking) {
        spinner("##deps_spin", tok::spinner, color(palette().m_accent));
        ImGui::SameLine();
        text_dim("Проверка…");
    } else {
        tool_status(deps.m_ytdlp, "yt-dlp");
        tool_status(deps.m_js, deps.m_js.m_name.empty() ? "JS-рантайм" : deps.m_js.m_name.c_str());
    }
    ImGui::BeginDisabled(deps.m_installing || deps.m_checking);
    const bool managed = deps.m_ytdlp.m_origin == tools::tool_origin_t::managed;
    if (accent_button(managed ? "Обновить yt-dlp" : "Установить yt-dlp", ImVec2(scaled(tok::button_lg), 0))) {
        app.install_ytdlp();
    }
    ImGui::SameLine();
    if (ImGui::Button("Проверить снова", ImVec2(scaled(tok::button_lg), 0))) {
        app.check_dependencies();
    }
    ImGui::EndDisabled();
    if (deps.m_installing) {
        ImGui::SameLine();
        spinner("##install_spin", tok::spinner, color(palette().m_accent));
    }
    ImGui::PushTextWrapPos(0);
    text_dim("Установка скачивает официальный релиз с GitHub в каталог данных приложения и проверяет "
             "его контрольную сумму SHA-256. Обновляется независимо от приложения.");
    if (!deps.m_message.empty()) {
        text_dim(deps.m_message);
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Пути вручную");
    text_dim("yt-dlp (пусто — автоматически)");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputText("##ytdlp_path", state.m_ytdlp_path.data(), state.m_ytdlp_path.size())) {
        s.m_ytdlp_path = state.m_ytdlp_path.data();
    }
    const bool p1 = ImGui::IsItemDeactivatedAfterEdit();
    text_dim("deno / node / bun (пусто — автоматически)");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputText("##js_path", state.m_js_path.data(), state.m_js_path.size())) {
        s.m_js_runtime_path = state.m_js_path.data();
    }
    const bool p2 = ImGui::IsItemDeactivatedAfterEdit();
    const bool p3 = setting_toggle("##remote_components", "Разрешить yt-dlp загружать компоненты EJS с GitHub",
                                   &s.m_ytdlp_remote_components,
                                   "Нужно, только если yt-dlp установлен без пакета yt-dlp-ejs (например, из pip).");
    if (p1 || p2 || p3) {
        app.apply_dependency_settings();
        app.check_dependencies();
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    section_title("Плеер");
    text_dim(std::format("libmpv API {} · {}", app.mpv_version(), platform::platform_name()));
}

pshon::updater::panel_texts_t updates_panel_texts() {
    pshon::updater::panel_texts_t t;
    t.m_current_version = "Текущая версия";
    t.m_latest_version = "Последняя версия";
    t.m_last_checked = "Проверено";
    t.m_never = "ещё не проверялось";
    t.m_unknown = "неизвестно";
    t.m_no_releases_short = "выпусков пока нет";
    t.m_check = "Проверить обновления";
    t.m_checking = "Проверка...";
    t.m_up_to_date = "Установлена последняя версия";
    t.m_no_releases = "Стабильные выпуски ещё не опубликованы";
    t.m_last_install = "Последняя установка:";
    t.m_update_ready = "Обновление готово к установке";
    t.m_update_available = "Доступно обновление";
    t.m_current = "Текущая:";
    t.m_latest = "Новая:";
    t.m_published = "Опубликована:";
    t.m_release_notes = "Что нового";
    t.m_cancel = "Отмена";
    t.m_later = "Позже";
    t.m_view_on = "Открыть на";
    t.m_download_install = "Загрузить и установить";
    t.m_open_release = "Открыть выпуск";
    return t;
}

void tab_updates(app_t& app, main_ui_state_t& state) {
    auto& s = app.settings();
    const palette_t& p = palette();
    app.sync_update_proxy();
    section_title("Обновления");
    ImGui::PushTextWrapPos(0);
    text_dim(std::format("Новые версии публикуются в выпусках GitHub ({}). Пакет устанавливается только после "
                         "проверки контрольной суммы SHA-256; настройки и данные приложения не меняются.",
                         PH_UPDATE_REPO));
    ImGui::PopTextWrapPos();
    bool changed = setting_toggle("##update_check", "Проверять обновления автоматически",
                                  &s.m_update_check_automatically, "Не чаще одного раза в сутки.");
    ImGui::BeginDisabled(!s.m_update_check_automatically);
    changed |= setting_toggle("##update_download", "Загружать обновления автоматически",
                              &s.m_update_download_automatically,
                              "Загруженное обновление устанавливается при выходе из приложения.");
    ImGui::EndDisabled();
    if (changed) {
        app.save_settings();
        app.apply_update_settings();
    }
    ImGui::Dummy(ImVec2(0, scaled(tok::space_sm)));
    pshon::updater::panel_style_t style;
    style.m_ok = p.m_success;
    style.m_warn = p.m_warning;
    style.m_err = p.m_danger;
    style.m_muted = p.m_text_dim;
    style.m_accent = p.m_accent;
    style.m_kv_width = scaled(tok::updates_label_w);
    style.m_dpi = scaled(1.0f);
    pshon::updater::panel_host_t host;
    host.m_open_url = [&app](const std::string& url) {
        if (!platform::open_url(url)) {
            app.notify("Не удалось открыть ссылку в браузере", toast_level_t::warning);
        }
    };
    host.m_blocked_reason = [&app]() -> std::string {
        if (app.playback().room_playing()) {
            return "Идёт воспроизведение в комнате — обновление можно установить после просмотра или при выходе "
                   "из приложения.";
        }
        return {};
    };
    host.m_install_now = [&app] { return app.install_update_now(); };
    host.m_set_install_on_exit = [&app](bool install) { app.set_update_install_on_exit(install); };
    host.m_install_on_exit = [&app] { return app.update_install_on_exit(); };
    host.m_texts = updates_panel_texts();
    host.m_install_mode_text = [](pshon::updater::install_mode_t mode) -> std::string {
        switch (mode) {
        case pshon::updater::install_mode_t::portable:
            return "Папка приложения доступна для записи — обновление устанавливается на месте.";
        case pshon::updater::install_mode_t::needs_elevation:
            return "Папка защищена — Windows запросит права администратора только для установщика обновления.";
        case pshon::updater::install_mode_t::development:
            return "Сборка для разработки — автоматическая установка отключена, установите выпуск вручную.";
        case pshon::updater::install_mode_t::unsupported:
            return "Установщик обновлений не найден рядом с приложением — установите выпуск вручную.";
        case pshon::updater::install_mode_t::read_only:
            return "Папка приложения доступна только для чтения — переместите PshonHub в папку с правом записи "
                   "или установите выпуск вручную.";
        }
        return {};
    };
    host.m_install_now_label = "Перезапустить и установить";
    host.m_install_on_exit_text = "Обновление установится при выходе из PshonHub.";
    state.m_updates_panel.draw(app.updater(), style, host);
}

void tab_diagnostics(app_t& app) {
    section_title("Журнал");
    if (ImGui::Button("Скопировать журнал")) {
        std::string text;
        for (const auto& r : log::recent(500)) {
            text += std::format("[{}] {}: {}\n", log::level_name(r.m_level), r.m_channel, r.m_text);
        }
        ImGui::SetClipboardText(text.c_str());
        app.notify("Журнал скопирован", toast_level_t::success);
    }
    ImGui::BeginChild("##log", ImVec2(0, 0), ImGuiChildFlags_Borders);
    for (const auto& r : log::recent(300)) {
        const ImVec4 col = r.m_level >= log::level_t::error ? palette().m_danger
                         : r.m_level >= log::level_t::warn  ? palette().m_warning
                                                            : palette().m_text_dim;
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextWrapped("%s: %s", r.m_channel.c_str(), r.m_text.c_str());
        ImGui::PopStyleColor();
    }
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
}

} // namespace

void draw_settings(app_t& app, main_ui_state_t& state, window_requests_t& requests) {
    if (state.m_settings_open) {
        ImGui::OpenPopup("Настройки");
        auto& s = app.settings();
        copy_to(state.m_proxy_url, s.m_proxy_url);
        copy_to(state.m_ytdlp_path, s.m_ytdlp_path);
        copy_to(state.m_js_path, s.m_js_runtime_path);
        state.m_settings_open = false;
    }
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::min(display.x - scaled(tok::space_6xl), scaled(tok::settings_w)), std::min(display.y - scaled(tok::space_6xl), scaled(tok::settings_h))));
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    bool open = true;
    if (!ImGui::BeginPopupModal("Настройки", &open, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
        return;
    }
    static constexpr std::pair<settings_tab_t, const char*> k_tabs[] = {
        {settings_tab_t::general, "Общие"},       {settings_tab_t::playback, "Воспроизведение"},
        {settings_tab_t::network, "Сеть и прокси"}, {settings_tab_t::sync, "Синхронизация"},
        {settings_tab_t::pip, "PiP и клавиши"},     {settings_tab_t::dependencies, "Зависимости"},
        {settings_tab_t::updates, "Обновления"},    {settings_tab_t::diagnostics, "Диагностика"},
    };
    ImGui::BeginChild("##settings_nav", ImVec2(scaled(tok::settings_nav_w), 0), ImGuiChildFlags_None);
    for (const auto& [tab, label] : k_tabs) {
        if (ImGui::Selectable(label, state.m_settings_tab == tab, 0, ImVec2(0, scaled(tok::settings_nav_row_h)))) {
            state.m_settings_tab = tab;
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##settings_body", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
    switch (state.m_settings_tab) {
    case settings_tab_t::general: tab_general(app, requests); break;
    case settings_tab_t::playback: tab_playback(app, state); break;
    case settings_tab_t::network: tab_network(app, state); break;
    case settings_tab_t::sync: tab_sync(app); break;
    case settings_tab_t::pip: tab_pip(app, requests); break;
    case settings_tab_t::dependencies: tab_dependencies(app, state); break;
    case settings_tab_t::updates: tab_updates(app, state); break;
    case settings_tab_t::diagnostics: tab_diagnostics(app); break;
    }
    ImGui::EndChild();
    if (!open || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        app.save_settings();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace ph::ui
