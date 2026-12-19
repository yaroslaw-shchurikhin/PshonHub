#include "tools/ytdlp.hpp"

#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/strings.hpp"
#include "tools/process.hpp"

#include <filesystem>
#include <format>
#include <initializer_list>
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

std::string matching_line(std::string_view text, std::initializer_list<std::string_view> needles) {
    std::string_view prefixed;
    std::string_view any;
    for (const auto raw : str::split(text, '\n')) {
        const std::string_view line = str::trim(raw);
        if (line.empty()) {
            continue;
        }
        const std::string lower = str::to_lower(line);
        bool matched = false;
        for (const std::string_view needle : needles) {
            if (lower.find(needle) != std::string_view::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            continue;
        }
        if (line.starts_with("ERROR:") || line.starts_with("WARNING:")) {
            prefixed = line;
        } else {
            any = line;
        }
    }
    const std::string_view chosen = !prefixed.empty() ? prefixed : any;
    return chosen.empty() ? last_error_line(text) : str::truncate_utf8(chosen, 400);
}

// Для журнала объединяем последнюю ошибку с самым содержательным предупреждением (HTTP 403,
// таймаут API, сбой JS-задачи), не забивая строку общим следствием про «only images».
std::string stderr_summary(std::string_view text) {
    const std::string err = last_error_line(text);
    std::string_view useful_warning;
    std::string_view last_warning;
    for (const auto raw : str::split(text, '\n')) {
        const std::string_view line = str::trim(raw);
        if (!line.starts_with("WARNING:")) {
            continue;
        }
        last_warning = line;
        if (str::to_lower(line).find("only images are available") == std::string::npos) {
            useful_warning = line;
        }
    }
    const std::string_view warning = !useful_warning.empty() ? useful_warning : last_warning;
    if (warning.empty() || warning == err) {
        return err;
    }
    if (err.empty()) {
        return str::truncate_utf8(warning, 600);
    }
    return str::truncate_utf8(std::format("{} | {}", err, warning), 600);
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

// yt-dlp запускается во временном каталоге, поэтому относительные пути нужно разрешить заранее.
std::filesystem::path resolve_for_cwd(const std::filesystem::path& path) {
    if (path.empty() || !path.is_relative()) {
        return path;
    }
    std::error_code ec;
    const auto abs = std::filesystem::absolute(path, ec);
    return ec ? path : abs;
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
               "или обновить yt-dlp. (" +
               matching_line(text, {"sign in to confirm", "not a bot"}) + ")";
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
    if (has("no supported javascript runtime")) {
        return "yt-dlp нужен JavaScript-рантайм (deno) для YouTube. Установите deno или укажите путь в "
               "настройках зависимостей. (" +
               matching_line(text, {"no supported javascript runtime"}) + ")";
    }
    // Проверку сбоя JS-задачи держим раньше общей проверки js/javascript runtime: предупреждение
    // «n challenge solving failed» упоминает JavaScript runtime даже тогда, когда deno установлен.
    if (has("challenge solving failed") || (has("ejs") && (has("challenge") || has("solver")))) {
        return "yt-dlp не смог решить JS-задачу YouTube: обновите yt-dlp или разрешите загрузку компонентов EJS. (" +
               matching_line(text, {"challenge solving failed", "ejs"}) + ")";
    }
    if (has("js runtime") || has("javascript runtime")) {
        return "yt-dlp нужен JavaScript-рантайм (deno) для YouTube. Установите deno или укажите путь в "
               "настройках зависимостей. (" +
               matching_line(text, {"js runtime", "javascript runtime"}) + ")";
    }
    if (has("signature extraction failed") || has("nsig extraction failed")) {
        return "yt-dlp устарел для текущей версии сайта — обновите его в настройках зависимостей. (" +
               matching_line(text, {"signature extraction failed", "nsig extraction failed"}) + ")";
    }
    if (has("http error 429")) {
        return "Сайт временно ограничил запросы с этого IP-адреса (HTTP 429) — так бывает с общими адресами VPN "
               "и прокси. Смените сервер VPN/прокси или повторите чуть позже.";
    }
    if (has("http error 403")) {
        return "Сайт отклоняет запросы с этого IP-адреса (HTTP 403) — так бывает с общими адресами VPN и прокси. "
               "Смените сервер VPN/прокси и нажмите «Повторить».";
    }
    if (has("unable to download") || has("timed out") || has("connection") || has("proxy")) {
        return "Сетевая ошибка yt-dlp — проверьте подключение и настройки прокси. (" +
               matching_line(text, {"unable to download", "timed out", "connection", "proxy"}) + ")";
    }
    if (has("unable to extract")) {
        return "yt-dlp устарел для текущей версии сайта — обновите его в настройках зависимостей. (" +
               matching_line(text, {"unable to extract"}) + ")";
    }
    if (has("requested format is not available") || has("only images are available")) {
        return "Сайт не вернул доступных видеопотоков — попробуйте сменить сервер VPN/прокси или обновить yt-dlp "
               "в настройках зависимостей.";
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
    // Не передаём --no-warnings: предупреждения в stderr содержат первопричину (HTTP 403/429,
    // таймаут API, сбой JS-задачи), тогда как --dump-single-json оставляет stdout чистым JSON.
    std::vector<std::string> args = {
        "--dump-single-json", "--no-progress", "--ignore-config", "--no-cache-dir",
        // Приложение само выбирает потоки из formats и не использует requested_formats; без этого флага
        // yt-dlp проверяет форматы с пометкой __needs_testing, скачивая фрагменты во временный файл .tmp.
        "--no-check-formats",
        // Короткий сетевой таймаут и без повторов извлечения: если сайт недоступен (блокировка,
        // нерабочий прокси), пользователь узнаёт об этом за секунды, а не через минуту.
        "--encoding", "utf-8", "--socket-timeout", "8", "--extractor-retries", "0",
    };
    if (!config.m_js_runtime.empty()) {
        args.push_back("--js-runtimes");
        args.push_back(std::format("{}:{}", config.m_js_runtime_name, path_to_utf8(resolve_for_cwd(config.m_js_runtime))));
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
    // На Windows рабочий каталог процесса часто защищён от записи (C:\Windows\system32, Program Files),
    // а yt-dlp сводит пустой каталог временных файлов к «.». Запускаем его во временном каталоге.
    std::error_code temp_ec;
    if (const auto temp_dir = std::filesystem::temp_directory_path(temp_ec);
        !temp_ec && !temp_dir.empty() && std::filesystem::is_directory(temp_dir, temp_ec)) {
        options.m_working_dir = temp_dir;
    }
    const auto executable = resolve_for_cwd(config.m_executable);
    log::debug(k_log, "resolving {}", url);
    auto result = run_process(executable, args, options);
    if (!result) {
        if (result.error().m_code == errc_t::timeout) {
            return make_error(errc_t::timeout, "Сервис не ответил вовремя — проверьте подключение к интернету и прокси "
                                               "(Настройки → Сеть и прокси).");
        }
        return result.error();
    }
    if (result->m_exit_code != 0) {
        log::warn(k_log, "exit {}: {}", result->m_exit_code, stderr_summary(result->m_stderr));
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
