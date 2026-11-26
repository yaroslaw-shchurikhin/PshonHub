#include "sources/local/local_source.hpp"

#include "core/paths.hpp"
#include "core/strings.hpp"

#include <charconv>
#include <format>

namespace ph::sources {

using namespace media;
namespace fs = std::filesystem;

namespace {

constexpr int k_search_depth = 3;

std::string make_locator(uintmax_t size, const std::string& name) {
    return std::format("{}:{}", size, name);
}

bool parse_locator(std::string_view locator, uintmax_t& size, std::string& name) {
    const auto colon = locator.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    const auto [ptr, ec] = std::from_chars(locator.data(), locator.data() + colon, size);
    if (ec != std::errc() || ptr != locator.data() + colon) {
        return false;
    }
    name = std::string(locator.substr(colon + 1));
    return !name.empty() && name.find('/') == std::string::npos && name.find('\\') == std::string::npos;
}

} // namespace

local_source_t::local_source_t() {
    m_info.m_id = "local";
    m_info.m_display_name = "Локальный файл";
    m_info.m_caps = {capability_t::seek, capability_t::local_files};
    m_info.m_input_hint = "/путь/к/файлу.mkv";
}

fs::path local_source_t::path_from_input(std::string_view input) {
    std::string text(str::trim(input));
    if (str::istarts_with(text, "file://")) {
        text = str::percent_decode(text.substr(7));
#if defined(_WIN32)
        if (text.size() > 2 && text[0] == '/' && text[2] == ':') {
            text.erase(0, 1);
        }
#endif
    }
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
        text = text.substr(1, text.size() - 2);
    }
    return utf8_to_path(text);
}

bool local_source_t::accepts(std::string_view input) const {
    const fs::path path = path_from_input(input);
    std::error_code ec;
    return path.is_absolute() && fs::is_regular_file(path, ec);
}

void local_source_t::set_library_folders(std::vector<fs::path> folders) {
    std::lock_guard lock(m_mutex);
    m_folders = std::move(folders);
}

result_t<std::vector<media_item_t>> local_source_t::resolve_input(std::string_view input,
                                                                  const source_context_t& ctx) {
    (void)ctx;
    const fs::path path = path_from_input(input);
    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) {
        return make_error(errc_t::not_found, std::format("файл недоступен: {}", ec.message()));
    }
    const std::string name = path_to_utf8(path.filename());
    media_item_t item;
    item.m_source = m_info.m_id;
    item.m_locator = make_locator(size, name);
    item.m_title = str::truncate_utf8(path_to_utf8(path.stem()), 300);
    {
        std::lock_guard lock(m_mutex);
        m_known[item.m_locator] = path;
    }
    return std::vector<media_item_t>{std::move(item)};
}

std::optional<fs::path> local_source_t::locate(const std::string& name, uintmax_t size) const {
    std::vector<fs::path> folders;
    {
        std::lock_guard lock(m_mutex);
        folders = m_folders;
    }
    for (const auto& folder : folders) {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(folder, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it.depth() > k_search_depth) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file(ec) && path_to_utf8(it->path().filename()) == name &&
                fs::file_size(it->path(), ec) == size) {
                return it->path();
            }
        }
    }
    return std::nullopt;
}

result_t<playback_request_t> local_source_t::resolve_playback(const media_item_t& item,
                                                              const playback_preferences_t& prefs,
                                                              const source_context_t& ctx) {
    (void)prefs;
    (void)ctx;
    uintmax_t size = 0;
    std::string name;
    if (!parse_locator(item.m_locator, size, name)) {
        return make_error(errc_t::invalid_argument, "некорректный локатор локального файла");
    }
    std::optional<fs::path> path;
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_known.find(item.m_locator); it != m_known.end()) {
            path = it->second;
        }
    }
    if (!path) {
        path = locate(name, size);
    }
    if (!path) {
        return make_error(errc_t::not_found,
                          std::format("Файл «{}» не найден. Положите его в одну из папок медиатеки (настройки).", name));
    }
    playback_request_t request;
    request.m_streams.push_back({path_to_utf8(*path), stream_kind_t::combined});
    request.m_title = item.m_title;
    request.m_duration = item.m_duration;
    return request;
}

} // namespace ph::sources
