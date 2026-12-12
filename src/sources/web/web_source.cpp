#include "sources/web/web_source.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"
#include "sources/kodik/kodik_source.hpp"
#include "sources/ytdlp_formats.hpp"

#include <algorithm>
#include <array>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr int64_t k_live_cache_ms = 5 * 60 * 1000;
constexpr int64_t k_vod_cache_ms = 30 * 60 * 1000;
constexpr size_t k_max_cache = 32;

// Расширения медиафайлов и манифестов: такие ссылки открывает плеер напрямую, без yt-dlp.
constexpr std::array<std::string_view, 17> k_media_extensions = {
    ".mp4", ".m4v", ".mkv", ".webm", ".mov", ".avi", ".ts",   ".m3u8", ".m3u",
    ".mpd", ".mp3", ".m4a", ".aac",  ".ogg", ".opus", ".flac", ".wav"};

} // namespace

web_source_t::web_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp, kodik_source_t* kodik)
    : m_ytdlp(std::move(ytdlp)), m_kodik(kodik) {
    m_info.m_id = "web";
    m_info.m_display_name = "Другие сайты";
    m_info.m_caps = {capability_t::metadata, capability_t::live, capability_t::seek, capability_t::quality,
                     capability_t::network};
    m_info.m_input_hint = "https://x.com/…/status/…, vimeo.com/…, vk.com/video…";
}

std::optional<std::string> web_source_t::page_url(std::string_view input) {
    const std::string text(str::trim(input));
    const auto url = str::parse_url(text);
    if (!url || (url->m_scheme != "http" && url->m_scheme != "https") || url->m_host.empty()) {
        return std::nullopt;
    }
    const std::string path = str::to_lower(url->m_target.substr(0, url->m_target.find('?')));
    if (std::ranges::any_of(k_media_extensions, [&](std::string_view ext) { return path.ends_with(ext); })) {
        return std::nullopt;
    }
    return text.substr(0, text.find('#'));
}

bool web_source_t::accepts(std::string_view input) const {
    return page_url(input).has_value();
}

result_t<json> web_source_t::fetch(const std::string& url, const source_context_t& ctx) {
    const int64_t now = time::steady_ms();
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_cache.find(url); it != m_cache.end() && it->second.second > now) {
            return it->second.first;
        }
    }
    auto info = m_ytdlp->dump_json(url, {"--no-playlist"}, ctx.m_proxy, ctx.m_cancel);
    if (!info) {
        return info.error();
    }
    if (json_string(*info, "_type") == "playlist") {
        return make_error(errc_t::unsupported, "по ссылке несколько видео — откройте ссылку на одно видео");
    }
    const bool live = json_string(*info, "live_status") == "is_live";
    std::lock_guard lock(m_mutex);
    if (m_cache.size() >= k_max_cache) {
        m_cache.clear();
    }
    m_cache[url] = {*info, now + (live ? k_live_cache_ms : k_vod_cache_ms)};
    return info;
}

result_t<std::vector<media_item_t>> web_source_t::resolve_input(std::string_view input, const source_context_t& ctx) {
    const auto url = page_url(input);
    if (!url) {
        return make_error(errc_t::invalid_argument, "ожидается ссылка на страницу с видео");
    }
    auto info = fetch(*url, ctx);
    if (!info) {
        if (m_kodik && !ctx.m_cancel.cancelled()) {
            if (auto kodik_items = m_kodik->resolve_page(input, ctx)) {
                return kodik_items;
            }
        }
        return info.error();
    }
    media_item_t item = item_from_info(*info, m_info.m_id, *url);
    if (item.m_title.empty()) {
        item.m_title = str::parse_url(*url)->m_host;
    }
    return std::vector<media_item_t>{std::move(item)};
}

result_t<playback_request_t> web_source_t::resolve_playback(const media_item_t& item,
                                                            const playback_preferences_t& prefs,
                                                            const source_context_t& ctx) {
    const auto url = page_url(item.m_locator);
    if (!url) {
        return make_error(errc_t::invalid_argument, "некорректная ссылка");
    }
    auto info = fetch(*url, ctx);
    if (!info) {
        if (m_kodik && !ctx.m_cancel.cancelled()) {
            if (auto req = m_kodik->resolve_playback(item, prefs, ctx)) {
                return req;
            }
        }
        return info.error();
    }
    auto request = build_playback_request(*info, prefs);
    if (!request) {
        std::lock_guard lock(m_mutex);
        m_cache.erase(*url);
        return request.error();
    }
    request->m_use_proxy = ctx.m_proxy.has_value();
    request->m_seekable = !request->m_is_live;
    return request;
}

void web_source_t::invalidate(const media_item_t& item) {
    if (const auto url = page_url(item.m_locator)) {
        std::lock_guard lock(m_mutex);
        m_cache.erase(*url);
    }
}

} // namespace ph::sources
