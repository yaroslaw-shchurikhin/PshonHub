#pragma once

#include "core/cancel.hpp"
#include "core/result.hpp"
#include "net/proxy.hpp"
#include "tools/ytdlp.hpp"

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace ph::net {
class http_client_t;
}

namespace ph::tools {

enum class tool_origin_t { none, custom, managed, bundled, system };

struct tool_status_t {
    std::string m_name;
    bool m_found = false;
    bool m_working = false;
    std::filesystem::path m_path;
    std::string m_version;
    tool_origin_t m_origin = tool_origin_t::none;
    std::string m_problem;
};

const char* to_string(tool_origin_t origin);

// Поиск, проверка и обновление внешних инструментов (yt-dlp и JS-рантайм для него).
// Порядок поиска: пользовательский путь -> управляемая копия в каталоге данных
// приложения -> копия, поставляемая вместе с приложением -> PATH.
// yt-dlp используется в виде сборки-каталога (<каталог>/ytdlp/<исполняемый файл> + _internal):
// однофайловая сборка распаковывает себя при каждом запуске, что стоит секунды на каждый
// запрос. Однофайловая копия (<каталог>/yt-dlp) остаётся запасным вариантом.
class dependency_manager_t {
public:
    dependency_manager_t(std::filesystem::path managed_dir, std::filesystem::path bundled_dir);

    void set_custom_ytdlp(std::filesystem::path path);
    void set_custom_js_runtime(std::filesystem::path path);
    void set_allow_remote_components(bool allow);

    // Блокирующие проверки (запускают процессы) — только из рабочих потоков.
    tool_status_t check_ytdlp(const cancel_token_t& cancel);
    tool_status_t check_js_runtime(const cancel_token_t& cancel);

    // Скачивает официальный релиз yt-dlp в управляемый каталог и проверяет SHA-256
    // по SHA2-256SUMS того же релиза. Возвращает установленную версию.
    result_t<std::string> install_ytdlp(net::http_client_t& http, const std::optional<net::socks_proxy_t>& proxy,
                                        const cancel_token_t& cancel);
    // Обновление уже установленной управляемой копии (то же, что install, если новее).
    result_t<std::string> update_ytdlp(net::http_client_t& http, const std::optional<net::socks_proxy_t>& proxy,
                                       const cancel_token_t& cancel);

    // Потокобезопасный снимок текущей конфигурации для запуска yt-dlp.
    ytdlp_config_t ytdlp_config() const;

    // Каталог управляемой сборки yt-dlp и путь к её исполняемому файлу.
    std::filesystem::path managed_ytdlp_dir() const;
    // Имя zip-архива сборки-каталога в релизах yt-dlp и имя исполняемого файла в нём.
    static const char* release_asset_name();
    static const char* onedir_executable_name();

private:
    std::optional<std::pair<std::filesystem::path, tool_origin_t>> locate_ytdlp() const;
    std::optional<std::pair<std::filesystem::path, std::string>> locate_js_runtime() const;

    std::filesystem::path m_managed_dir;
    std::filesystem::path m_bundled_dir;
    mutable std::mutex m_mutex;
    std::filesystem::path m_custom_ytdlp;
    std::filesystem::path m_custom_js;
    bool m_allow_remote_components = false;
    mutable ytdlp_config_t m_cached;
    mutable bool m_cache_valid = false;
};

} // namespace ph::tools
