#include "tools/dependencies.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/http_client.hpp"
#include "tools/process.hpp"

#include <openssl/evp.h>

#include <array>
#include <format>
#include <fstream>

namespace ph::tools {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view k_log = "deps";
constexpr std::string_view k_release_base = "https://github.com/yt-dlp/yt-dlp/releases/latest/download/";

#if defined(_WIN32)
constexpr std::string_view k_exe_suffix = ".exe";
#else
constexpr std::string_view k_exe_suffix = "";
#endif

std::string exe_name(std::string_view base) {
    return std::string(base) + std::string(k_exe_suffix);
}

bool is_executable_file(const fs::path& path) {
    std::error_code ec;
    if (path.empty() || !fs::is_regular_file(path, ec)) {
        return false;
    }
#if !defined(_WIN32)
    const auto perms = fs::status(path, ec).permissions();
    return (perms & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) != fs::perms::none;
#else
    return true;
#endif
}

std::string sha256_hex(std::string_view data) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    EVP_Digest(data.data(), data.size(), digest.data(), &size, EVP_sha256(), nullptr);
    static constexpr char k_digits[] = "0123456789abcdef";
    std::string out;
    for (unsigned i = 0; i < size; ++i) {
        out.push_back(k_digits[digest[i] >> 4]);
        out.push_back(k_digits[digest[i] & 0x0F]);
    }
    return out;
}

std::string first_line(std::string_view text) {
    return std::string(str::trim(text.substr(0, text.find('\n'))));
}

} // namespace

const char* to_string(tool_origin_t origin) {
    switch (origin) {
    case tool_origin_t::none: return "не найден";
    case tool_origin_t::custom: return "указан пользователем";
    case tool_origin_t::managed: return "управляется приложением";
    case tool_origin_t::bundled: return "поставляется с приложением";
    case tool_origin_t::system: return "системный (PATH)";
    }
    return "?";
}

const char* dependency_manager_t::release_asset_name() {
#if defined(_WIN32)
    return "yt-dlp.exe";
#elif defined(__APPLE__)
    return "yt-dlp_macos";
#elif defined(__aarch64__)
    return "yt-dlp_linux_aarch64";
#else
    return "yt-dlp_linux";
#endif
}

dependency_manager_t::dependency_manager_t(fs::path managed_dir, fs::path bundled_dir)
    : m_managed_dir(std::move(managed_dir)), m_bundled_dir(std::move(bundled_dir)) {}

void dependency_manager_t::set_custom_ytdlp(fs::path path) {
    std::lock_guard lock(m_mutex);
    m_custom_ytdlp = std::move(path);
    m_cache_valid = false;
}

void dependency_manager_t::set_custom_js_runtime(fs::path path) {
    std::lock_guard lock(m_mutex);
    m_custom_js = std::move(path);
    m_cache_valid = false;
}

void dependency_manager_t::set_allow_remote_components(bool allow) {
    std::lock_guard lock(m_mutex);
    m_allow_remote_components = allow;
    m_cache_valid = false;
}

fs::path dependency_manager_t::managed_ytdlp_path() const {
    return m_managed_dir / exe_name("yt-dlp");
}

std::optional<std::pair<fs::path, tool_origin_t>> dependency_manager_t::locate_ytdlp() const {
    if (!m_custom_ytdlp.empty()) {
        return std::make_pair(m_custom_ytdlp, tool_origin_t::custom);
    }
    if (is_executable_file(managed_ytdlp_path())) {
        return std::make_pair(managed_ytdlp_path(), tool_origin_t::managed);
    }
    const fs::path bundled = m_bundled_dir / exe_name("yt-dlp");
    if (is_executable_file(bundled)) {
        return std::make_pair(bundled, tool_origin_t::bundled);
    }
    if (auto system = find_in_path("yt-dlp")) {
        return std::make_pair(*system, tool_origin_t::system);
    }
    return std::nullopt;
}

std::optional<std::pair<fs::path, std::string>> dependency_manager_t::locate_js_runtime() const {
    if (!m_custom_js.empty()) {
        const std::string stem = str::to_lower(m_custom_js.stem().string());
        const std::string name = stem.find("node") != std::string::npos ? "node"
                               : stem.find("bun") != std::string::npos  ? "bun"
                                                                        : "deno";
        return std::make_pair(m_custom_js, name);
    }
    // deno — рекомендуемый рантайм для yt-dlp; node и bun поддерживаются как запасные.
    for (const fs::path& dir : {m_managed_dir, m_bundled_dir}) {
        const fs::path candidate = dir / exe_name("deno");
        if (is_executable_file(candidate)) {
            return std::make_pair(candidate, std::string("deno"));
        }
    }
    for (const char* name : {"deno", "node", "bun"}) {
        if (auto path = find_in_path(name)) {
            return std::make_pair(*path, std::string(name));
        }
    }
    return std::nullopt;
}

ytdlp_config_t dependency_manager_t::ytdlp_config() const {
    std::lock_guard lock(m_mutex);
    if (m_cache_valid) {
        return m_cached;
    }
    ytdlp_config_t config;
    if (auto found = locate_ytdlp()) {
        config.m_executable = found->first;
    }
    if (auto js = locate_js_runtime()) {
        config.m_js_runtime = js->first;
        config.m_js_runtime_name = js->second;
    }
    config.m_allow_remote_components = m_allow_remote_components;
    m_cached = config;
    m_cache_valid = true;
    return config;
}

tool_status_t dependency_manager_t::check_ytdlp(const cancel_token_t& cancel) {
    tool_status_t status;
    status.m_name = "yt-dlp";
    std::optional<std::pair<fs::path, tool_origin_t>> found;
    {
        std::lock_guard lock(m_mutex);
        found = locate_ytdlp();
        m_cache_valid = false;
    }
    if (!found) {
        status.m_problem = "yt-dlp не найден. Нажмите «Установить», чтобы скачать официальную сборку.";
        return status;
    }
    status.m_found = true;
    status.m_path = found->first;
    status.m_origin = found->second;
    process_options_t options;
    options.m_timeout = std::chrono::seconds(30);
    options.m_cancel = cancel;
    auto result = run_process(found->first, {"--version"}, options);
    if (!result) {
        status.m_problem = result.error().m_message;
        return status;
    }
    if (result->m_exit_code != 0) {
        status.m_problem = std::format("yt-dlp --version завершился с кодом {}", result->m_exit_code);
        return status;
    }
    status.m_version = first_line(result->m_stdout);
    status.m_working = !status.m_version.empty();
    return status;
}

tool_status_t dependency_manager_t::check_js_runtime(const cancel_token_t& cancel) {
    tool_status_t status;
    std::optional<std::pair<fs::path, std::string>> found;
    {
        std::lock_guard lock(m_mutex);
        found = locate_js_runtime();
    }
    if (!found) {
        status.m_name = "deno";
        status.m_problem = "JavaScript-рантайм не найден: без него yt-dlp не сможет воспроизводить YouTube. "
                           "Установите deno (рекомендуется), node или bun.";
        return status;
    }
    status.m_name = found->second;
    status.m_found = true;
    status.m_path = found->first;
    status.m_origin = tool_origin_t::system;
    process_options_t options;
    options.m_timeout = std::chrono::seconds(15);
    options.m_cancel = cancel;
    auto result = run_process(found->first, {"--version"}, options);
    if (result && result->m_exit_code == 0) {
        status.m_version = first_line(result->m_stdout);
        status.m_working = true;
    } else {
        status.m_problem = result ? std::string("рантайм не запускается") : result.error().m_message;
    }
    return status;
}

result_t<std::string> dependency_manager_t::install_ytdlp(net::http_client_t& http,
                                                          const std::optional<net::socks_proxy_t>& proxy,
                                                          const cancel_token_t& cancel) {
    const std::string asset = release_asset_name();
    net::http_request_t sums_request;
    sums_request.m_url = std::string(k_release_base) + "SHA2-256SUMS";
    sums_request.m_proxy = proxy;
    sums_request.m_max_body = 64 * 1024;
    auto sums = http.get_blocking(sums_request, cancel);
    if (!sums) {
        return sums.error();
    }
    if (sums->m_status != 200) {
        return make_error(errc_t::network, std::format("SHA2-256SUMS: HTTP {}", sums->m_status));
    }
    std::string expected;
    for (const auto line : str::split(sums->m_body, '\n')) {
        const auto parts = str::split(str::trim(line), ' ');
        if (parts.size() >= 2 && str::trim(parts.back()) == asset) {
            expected = str::to_lower(parts.front());
        }
    }
    if (expected.size() != 64) {
        return make_error(errc_t::parse, std::format("в SHA2-256SUMS нет записи для {}", asset));
    }
    // Версия релиза — из финального URL редиректа .../releases/download/<версия>/SHA2-256SUMS.
    std::string release_version;
    if (const auto pos = sums->m_final_url.find("/download/"); pos != std::string::npos) {
        const auto rest = std::string_view(sums->m_final_url).substr(pos + 10);
        release_version = std::string(rest.substr(0, rest.find('/')));
    }

    net::http_request_t binary_request;
    binary_request.m_url = std::string(k_release_base) + asset;
    binary_request.m_proxy = proxy;
    binary_request.m_max_body = 128 * 1024 * 1024;
    binary_request.m_timeout = std::chrono::minutes(5);
    log::info(k_log, "downloading {} ({})", asset, release_version);
    auto binary = http.get_blocking(binary_request, cancel);
    if (!binary) {
        return binary.error();
    }
    if (binary->m_status != 200) {
        return make_error(errc_t::network, std::format("{}: HTTP {}", asset, binary->m_status));
    }
    if (sha256_hex(binary->m_body) != expected) {
        return make_error(errc_t::permission_denied, "контрольная сумма yt-dlp не совпала — файл отклонён");
    }

    std::error_code ec;
    fs::create_directories(m_managed_dir, ec);
    const fs::path target = managed_ytdlp_path();
    const fs::path temp = target.string() + ".download";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(binary->m_body.data(), static_cast<std::streamsize>(binary->m_body.size()));
        if (!out) {
            return make_error(errc_t::internal, std::format("не удалось записать {}", temp.string()));
        }
    }
#if !defined(_WIN32)
    fs::permissions(temp, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                              fs::perms::others_read | fs::perms::others_exec, ec);
#endif
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp, ec);
        return make_error(errc_t::internal, std::format("не удалось установить yt-dlp: {}", ec.message()));
    }
    {
        std::lock_guard lock(m_mutex);
        m_cache_valid = false;
    }
    log::info(k_log, "yt-dlp {} installed to {}", release_version, target.string());
    return release_version;
}

result_t<std::string> dependency_manager_t::update_ytdlp(net::http_client_t& http,
                                                         const std::optional<net::socks_proxy_t>& proxy,
                                                         const cancel_token_t& cancel) {
    // Управляемая копия обновляется заменой на свежий проверенный релиз — это работает
    // одинаково на всех ОС, не требует прав записи в системные каталоги и не зависит
    // от механизма yt-dlp -U.
    return install_ytdlp(http, proxy, cancel);
}

} // namespace ph::tools
