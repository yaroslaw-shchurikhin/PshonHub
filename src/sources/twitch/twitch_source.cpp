#include "sources/twitch/twitch_source.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"
#include "sources/ytdlp_formats.hpp"

#include <algorithm>
#include <format>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr int64_t k_live_cache_ms = 5 * 60 * 1000;
constexpr int64_t k_vod_cache_ms = 60 * 60 * 1000;

bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool valid_name(std::string_view s) {
    return !s.empty() && s.size() <= 100 && std::ranges::all_of(s, name_char);
}

} // namespace

twitch_source_t::twitch_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp) : m_ytdlp(std::move(ytdlp)) {
    m_info.m_id = "twitch";
    m_info.m_display_name = "Twitch";
    m_info.m_caps = {capability_t::metadata, capability_t::live, capability_t::seek, capability_t::quality,
                     capability_t::network};
    m_info.m_input_hint = "https://www.twitch.tv/<канал> или /videos/<id>";
}

std::optional<std::string> twitch_source_t::canonical_url(std::string_view input) {
    const auto url = str::parse_url(input);
    if (!url) {
        return std::nullopt;
    }
    const std::string host = str::to_lower(url->m_host);
    const std::string path = url->m_target.substr(0, url->m_target.find('?'));
    const auto parts = str::split(std::string_view(path).substr(1), '/');
    if (host == "clips.twitch.tv") {
        if (!parts.empty() && valid_name(parts[0])) {
            return std::format("https://clips.twitch.tv/{}", parts[0]);
        }
        return std::nullopt;
    }
    if (host != "twitch.tv" && host != "www.twitch.tv" && host != "m.twitch.tv") {
        return std::nullopt;
    }
    if (parts.empty() || parts[0].empty()) {
        return std::nullopt;
    }
    if (parts[0] == "videos" && parts.size() >= 2 && valid_name(parts[1])) {
        return std::format("https://www.twitch.tv/videos/{}", parts[1]);
    }
    if (parts.size() >= 3 && parts[1] == "clip" && valid_name(parts[2])) {
        return std::format("https://clips.twitch.tv/{}", parts[2]);
    }
    static constexpr std::string_view k_reserved[] = {"directory", "settings", "search", "p", "downloads", "jobs"};
    if (std::ranges::find(k_reserved, parts[0]) != std::end(k_reserved) || !valid_name(parts[0])) {
        return std::nullopt;
    }
    return std::format("https://www.twitch.tv/{}", str::to_lower(parts[0]));
}

bool twitch_source_t::accepts(std::string_view input) const {
    return canonical_url(input).has_value();
}

result_t<json> twitch_source_t::fetch(const std::string& url, const source_context_t& ctx) {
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
    const bool live = json_string(*info, "live_status") == "is_live" ||
                      (info->contains("is_live") && (*info)["is_live"].is_boolean() && (*info)["is_live"].get<bool>());
    std::lock_guard lock(m_mutex);
    if (m_cache.size() > 32) {
        m_cache.clear();
    }
    m_cache[url] = {*info, now + (live ? k_live_cache_ms : k_vod_cache_ms)};
    return info;
}

result_t<std::vector<media_item_t>> twitch_source_t::resolve_input(std::string_view input,
                                                                   const source_context_t& ctx) {
    const auto url = canonical_url(input);
    if (!url) {
        return make_error(errc_t::invalid_argument, "ссылка не похожа на Twitch");
    }
    auto info = fetch(*url, ctx);
    if (!info) {
        return info.error();
    }
    media_item_t item = item_from_info(*info, m_info.m_id, *url);
    if (item.m_is_live) {
        // Для эфира заголовок — название трансляции; добавим имя канала.
        const std::string channel = json_string(*info, "uploader");
        if (!channel.empty() && item.m_title.find(channel) == std::string::npos) {
            item.m_title = str::truncate_utf8(std::format("{} — {}", channel, item.m_title), 300);
        }
        item.m_duration = 0;
    }
    // Превью Twitch отдаётся шаблоном размера: берём компактный вариант.
    for (std::string_view pattern : {"-0x0.", "-{width}x{height}."}) {
        if (const auto pos = item.m_thumbnail.find(pattern); pos != std::string::npos) {
            item.m_thumbnail.replace(pos, pattern.size(), "-320x180.");
        }
    }
    return std::vector<media_item_t>{std::move(item)};
}

result_t<playback_request_t> twitch_source_t::resolve_playback(const media_item_t& item,
                                                               const playback_preferences_t& prefs,
                                                               const source_context_t& ctx) {
    const auto url = canonical_url(item.m_locator);
    if (!url) {
        return make_error(errc_t::invalid_argument, "некорректная ссылка Twitch");
    }
    auto info = fetch(*url, ctx);
    if (!info) {
        return info.error();
    }
    auto request = build_playback_request(*info, prefs);
    if (!request) {
        return request.error();
    }
    request->m_use_proxy = ctx.m_proxy.has_value();
    // Twitch отдаёт эфир HLS-плейлистом с низкой задержкой; позиция в нём у каждого
    // клиента своя, поэтому перемотка для синхронизации эфира не используется.
    request->m_seekable = !request->m_is_live;
    return request;
}

void twitch_source_t::invalidate(const media_item_t& item) {
    if (const auto url = canonical_url(item.m_locator)) {
        std::lock_guard lock(m_mutex);
        m_cache.erase(*url);
    }
}

} // namespace ph::sources
