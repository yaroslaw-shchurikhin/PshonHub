#include "tools/ytdlp.hpp"

#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/strings.hpp"
#include "tools/process.hpp"

#include <filesystem>
#include <format>
#include <system_error>

namespace ph::tools {

namespace {

constexpr std::string_view k_log = "yt-dlp";

std::string last_error_line(std::string_view text) {
    std::string_view found;
    for (const auto line : str::split(text, '\n')) {
        if (line.starts_with("ERROR:")) {
            found = line;
        }
    }
    if (found.empty()) {
        // Последняя непустая строка.
        for (const auto line : str::split(text, '\n')) {
            if (!str::trim(line).empty()) {
                found = line;
            }
        }
    }
    return str::truncate_utf8(str::trim(found), 400);
}

// Каталог из сообщения yt-dlp «could not find <браузер> cookies database in "<путь>"».
std::string quoted_path_after(std::string_view text, std::string_view marker) {
    const size_t at = text.find(marker);
    if (at == std::string_view::npos) {
        return {};
    }
    const size_t open = text.find_first_of("\"'", at + marker.size());
    if (open == std::string_view::npos) {
        return {};
    }
    const size_t close = text.find(text[open], open + 1);
    return close == std::string_view::npos ? std::string() : std::string(text.substr(open + 1, close - open - 1));
}

// Каталог браузера есть, но система не даёт его прочитать (на macOS — защита данных приложений):
// yt-dlp в этом случае видит пустоту и сообщает, что базы cookies нет.
bool access_denied(const std::string& dir) {
    if (dir.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::directory_iterator it(utf8_to_path(dir), ec);
    return ec == std::errc::operation_not_permitted || ec == std::errc::permission_denied;
}

} // namespace

bool ytdlp_needs_sign_in(std::string_view text) {
    const std::string lower = str::to_lower(text);
    for (std::string_view needle : {"confirm your age", "age-restricted", "inappropriate for some users", "sign in to confirm",
                                    "not a bot", "members-only", "join this channel", "private video", "subscriber-only",
                                    "--cookies"}) {
        if (lower.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool ytdlp_cookies_error(std::string_view text) {
    const std::string lower = str::to_lower(text);
    const auto has = [&](std::string_view needle) { return lower.find(needle) != std::string::npos; };
    return (has("cookies") && has("operation not permitted")) ||
           (has("could not find") && has("cookies database")) ||
           (has("could not copy") && has("cookie database")) ||
           has("failed to decrypt") || (has("cookies") && has("keyring")) ||
           has("unsupported browser") || has("http error 401");
}

std::string explain_ytdlp_error(std::string_view text) {
    const std::string lower = str::to_lower(text);
    const auto has = [&](std::string_view needle) { return lower.find(needle) != std::string::npos; };
    const std::string detail = last_error_line(text);
    // Вход из браузера: нет доступа к cookies или браузер не использовался.
    constexpr std::string_view k_full_disk_access =
        "Система не даёт прочитать данные браузера. На macOS выдайте PshonHub «Полный доступ к диску» "
        "(Системные настройки → Конфиденциальность и безопасность → Полный доступ к диску) и перезапустите "
        "приложение. Если доступ уже выдавали версии 0.3.1 или более ранней — удалите PshonHub из списка "
        "кнопкой «−» и добавьте заново.";
    if (has("cookies") && has("operation not permitted")) {
        return std::string(k_full_disk_access);
    }
    if (has("could not find") && has("cookies database")) {
        if (access_denied(quoted_path_after(text, "cookies database in "))) {
            return std::string(k_full_disk_access);
        }
        return "Не найден профиль выбранного браузера — откройте его или выберите другой "
               "(Настройки → Воспроизведение → Вход из браузера).";
    }
    // Windows: Chromium держит базу cookies открытой, пока браузер запущен (yt-dlp issue 7271).
    if (has("could not copy") && has("cookie database")) {
        return "Браузер не даёт прочитать вход, пока он открыт. Полностью закройте его (и значок в трее) и "
               "нажмите «Повторить» — или выберите Firefox либо Zen (Настройки → Воспроизведение → Вход из браузера): "
               "новые версии Chrome, Edge и Brave на Windows шифруют вход так, что yt-dlp часто не может его "
               "прочитать даже у закрытого браузера.";
    }
    if (has("failed to decrypt") || (has("cookies") && has("keyring"))) {
        return "Не удалось расшифровать вход браузера. На macOS и Linux разрешите доступ к связке ключей; на "
               "Windows новые Chrome, Edge и Brave так не читаются — выберите Firefox или Zen.";
    }
    if (has("confirm your age") || has("age-restricted") || has("inappropriate for some users")) {
        return "Видео 18+: нужен вход в YouTube. Выберите браузер в разделе «Вход из браузера» "
               "(Настройки → Воспроизведение).";
    }
    if (has("subscriber-only")) {
        if (has("your account does not have")) {
            return "Запись доступна только подписчикам канала: у выбранного аккаунта нет подписки.";
        }
        return "Запись доступна только подписчикам канала. Выберите браузер со входом в Twitch "
               "(Настройки → Воспроизведение → Вход из браузера).";
    }
    if (has("sign in to confirm") || has("not a bot")) {
        return "YouTube требует подтверждения, что вы не бот. Попробуйте включить прокси, сменить его адрес "
               "или обновить yt-dlp. (" + detail + ")";
    }
    if (has("no supported javascript runtime") || has("js runtime") || has("javascript runtime")) {
        return "yt-dlp нужен JavaScript-рантайм (deno) для YouTube. Установите deno или укажите путь в "
               "настройках зависимостей. (" + detail + ")";
    }
    if (has("ejs") && (has("challenge") || has("solver"))) {
        return "yt-dlp не смог решить JS-задачу YouTube: обновите yt-dlp или разрешите загрузку компонентов EJS. (" +
               detail + ")";
    }
    if (has("signature extraction failed") || has("nsig extraction failed") || has("unable to extract")) {
        return "yt-dlp устарел для текущей версии сайта — обновите его в настройках зависимостей. (" + detail + ")";
    }
    if (has("private video")) {
        return "Видео приватное.";
    }
    if (has("video unavailable") || has("this video is not available")) {
        return "Видео недоступно (удалено или ограничено в вашем регионе).";
    }
    if (has("live event will begin") || has("premieres in")) {
        return "Трансляция ещё не началась.";
    }
    if (has("is not currently live") || has("is offline")) {
        return "Канал сейчас не в эфире.";
    }
    if (has("requested format is not available")) {
        return "Выбранное качество недоступно для этого видео.";
    }
    if (has("unable to download") || has("timed out") || has("connection") || has("proxy")) {
        return "Сетевая ошибка yt-dlp — проверьте подключение и настройки прокси. (" + detail + ")";
    }
    return detail.empty() ? std::string("yt-dlp завершился с ошибкой") : detail;
}

result_t<nlohmann::json> ytdlp_t::dump_json(const std::string& url, const std::vector<std::string>& extra_args,
                                            const std::optional<net::socks_proxy_t>& proxy,
                                            const cancel_token_t& cancel,
                                            bool* cookies_failed) const {
    if (cookies_failed) {
        *cookies_failed = false;
    }
    const ytdlp_config_t config = m_config();
    if (config.m_executable.empty()) {
        return make_error(errc_t::not_found, "yt-dlp не найден. Установите его в настройках зависимостей.");
    }
    std::vector<std::string> args = {
        "--dump-single-json", "--no-warnings", "--no-progress", "--ignore-config", "--no-cache-dir",
        // Короткий сетевой таймаут и без повторов извлечения: если сайт недоступен (блокировка,
        // нерабочий прокси), пользователь узнаёт об этом за секунды, а не через минуту.
        "--encoding", "utf-8", "--socket-timeout", "8", "--extractor-retries", "0",
    };
    if (!config.m_js_runtime.empty()) {
        args.push_back("--js-runtimes");
        args.push_back(std::format("{}:{}", config.m_js_runtime_name, config.m_js_runtime.string()));
    }
    if (config.m_allow_remote_components) {
        args.push_back("--remote-components");
        args.push_back("ejs:github");
    }
    if (proxy) {
        args.push_back("--proxy");
        args.push_back(proxy->url());
    }
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    // "--" отделяет URL от опций: строка из сети не может быть интерпретирована как флаг.
    args.push_back("--");
    args.push_back(url);

    process_options_t options;
    options.m_timeout = config.m_timeout;
    options.m_cancel = cancel;
    log::debug(k_log, "resolving {}", url);
    auto result = run_process(config.m_executable, args, options);
    if (!result) {
        if (result.error().m_code == errc_t::timeout) {
            return make_error(errc_t::timeout, "Сервис не ответил вовремя — проверьте подключение к интернету и прокси "
                                               "(Настройки → Сеть и прокси).");
        }
        return result.error();
    }
    if (result->m_exit_code != 0) {
        log::warn(k_log, "exit {}: {}", result->m_exit_code, last_error_line(result->m_stderr));
        if (cookies_failed) {
            *cookies_failed = ytdlp_cookies_error(result->m_stderr);
        }
        return make_error(ytdlp_needs_sign_in(result->m_stderr) ? errc_t::permission_denied : errc_t::external_tool,
                          explain_ytdlp_error(result->m_stderr));
    }
    auto json = nlohmann::json::parse(result->m_stdout, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
        return make_error(errc_t::parse, "yt-dlp вернул некорректный JSON");
    }
    return json;
}

} // namespace ph::tools
