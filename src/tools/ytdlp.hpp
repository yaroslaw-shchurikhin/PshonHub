#pragma once

#include "core/cancel.hpp"
#include "core/result.hpp"
#include "net/proxy.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ph::tools {

struct ytdlp_config_t {
    std::filesystem::path m_executable;      // пусто — yt-dlp не найден
    std::filesystem::path m_js_runtime;      // путь к deno/node/bun (пусто — не найден)
    std::string m_js_runtime_name;           // "deno", "node", "bun"
    bool m_allow_remote_components = false;  // --remote-components ejs:github
    std::chrono::seconds m_timeout{45};
};

// Обёртка над yt-dlp: формирует аргументы, запускает процесс, разбирает JSON и
// переводит типичные ошибки в понятные сообщения. Конфигурация запрашивается при
// каждом вызове, поэтому смена пути/обновление применяются без перезапуска.
class ytdlp_t {
public:
    explicit ytdlp_t(std::function<ytdlp_config_t()> config) : m_config(std::move(config)) {}

    result_t<nlohmann::json> dump_json(const std::string& url, const std::vector<std::string>& extra_args,
                                       const std::optional<net::socks_proxy_t>& proxy,
                                       const cancel_token_t& cancel,
                                       bool* cookies_failed = nullptr) const;

    bool available() const { return !m_config().m_executable.empty(); }

private:
    std::function<ytdlp_config_t()> m_config;
};

// Превращает stderr yt-dlp в понятное пользователю описание проблемы.
std::string explain_ytdlp_error(std::string_view stderr_text);

// Сайт требует вход (возрастное ограничение, проверка «не бот», видео для подписчиков, приватное).
// dump_json возвращает такие ошибки с кодом errc_t::permission_denied.
bool ytdlp_needs_sign_in(std::string_view stderr_text);

// Ошибка чтения cookies браузера или отклонения сессии (HTTP 401): локальная проблема входа,
// при которой публичные потоки можно открыть без --cookies-from-browser.
bool ytdlp_cookies_error(std::string_view stderr_text);

} // namespace ph::tools
