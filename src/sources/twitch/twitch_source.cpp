#include "sources/twitch/twitch_source.hpp"

#include "core/log.hpp"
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
constexpr std::string_view k_log = "twitch";

// «браузер[:профиль]» в формате yt-dlp (как в youtube_source.cpp).
std::string auth_spec(const source_context_t& ctx) {
    return ctx.m_auth_profile.empty() ? ctx.m_auth_browser : ctx.m_auth_browser + ":" + ctx.m_auth_profile;
}

std::string cache_key(const std::string& url, const source_context_t& ctx) {
    return ctx.m_auth_browser.empty() ? url : url + "@" + auth_spec(ctx);
}

bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool valid_name(std::string_view s) {
    return !s.empty() && s.size() <= 100 && std::ranges::all_of(s, name_char);
}

// Для эфиров каналов (twitch:stream) yt-dlp кладёт в title имя канала с пометкой (live)/(rerun)
// и датой, а настоящее название трансляции — в description (broadcastSettings.title). У VOD и
// клипов title уже настоящий, а description — описание ролика.
bool is_channel_stream(const json& info, std::string_view url) {
    const std::string extractor = json_string(info, "extractor");
    if (!extractor.empty()) {
        return extractor == "twitch:stream";
    }
    return url.starts_with("https://www.twitch.tv/") && !url.starts_with("https://www.twitch.tv/videos/");
}

std::string single_line(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool pending_space = false;
    for (const char c : text) {
        if (c == '\r' || c == '\n' || c == '\t') {
            pending_space = !out.empty() && out.back() != ' ';
            continue;
        }
        if (c == ' ') {
            pending_space = false;
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(c);
    }
    return std::string(str::trim(out));
}

std::string channel_name(const json& info) {
    std::string channel = json_string(info, "uploader");
    if (channel.empty()) {
        channel = json_string(info, "uploader_id");
    }
    return channel;
}

std::string stream_title(const json& info, std::string_view url, std::string_view fallback) {
    if (!is_channel_stream(info, url)) {
        return std::string(fallback);
    }
    std::string title = single_line(json_string(info, "description"));
    if (title.empty()) {
        title = std::string(fallback);
    }
    const std::string channel = channel_name(info);
    if (title.empty()) {
        return str::truncate_utf8(channel, 300);
    }
    if (!channel.empty() && str::to_lower(title).find(str::to_lower(channel)) == std::string::npos) {
        return str::truncate_utf8(std::format("{} — {}", channel, title), 300);
    }
    return str::truncate_utf8(title, 300);
}

} // namespace

twitch_source_t::twitch_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp) : m_ytdlp(std::move(ytdlp)) {
    m_info.m_id = "twitch";
    m_info.m_display_name = "Twitch";
    m_info.m_caps = {capability_t::metadata, capability_t::live, capability_t::seek, capability_t::quality,
                     capability_t::network, capability_t::auth};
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
    const bool use_auth = !ctx.m_auth_browser.empty();
    const std::string key = cache_key(url, ctx);
    const int64_t now = time::steady_ms();
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_cache.find(key); it != m_cache.end() && it->second.second > now) {
            return it->second.first;
        }
    }
    // На Twitch вход нужен сразу: без auth-token сервер вклеивает преролл-заглушку (SSAI)
    // даже пользователям с Twitch Turbo или подпиской на канал.
    std::vector<std::string> args = {"--no-playlist"};
    if (use_auth) {
        args.push_back("--cookies-from-browser");
        args.push_back(auth_spec(ctx));
    }
    bool cookies_failed = false;
    auto info = m_ytdlp->dump_json(url, args, ctx.m_proxy, ctx.m_cancel, &cookies_failed);
    if (!info && use_auth && cookies_failed) {
        // Нечитаемая база cookies (нет доступа к диску, браузер держит файл) или протухший
        // токен не должны ломать обычные публичные эфиры — пробуем без входа.
        log::warn(k_log, "browser cookies unavailable, retrying without sign-in: {}", info.error().m_message);
        auto anon = m_ytdlp->dump_json(url, {"--no-playlist"}, ctx.m_proxy, ctx.m_cancel);
        if (anon) {
            info = std::move(anon);
        } else if (anon.error().m_code != errc_t::permission_denied) {
            return anon.error();
        }
    }
    if (!info) {
        return info.error();
    }
    const bool live = json_string(*info, "live_status") == "is_live" ||
                      (info->contains("is_live") && (*info)["is_live"].is_boolean() && (*info)["is_live"].get<bool>());
    std::lock_guard lock(m_mutex);
    if (m_cache.size() > 32) {
        m_cache.clear();
    }
    m_cache[key] = {*info, now + (live ? k_live_cache_ms : k_vod_cache_ms)};
    return info;
}

media_item_t twitch_source_t::make_item(const json& info, const std::string& url) {
    media_item_t item = item_from_info(info, "twitch", url);
    if (item.m_author.empty()) {
        item.m_author = str::truncate_utf8(channel_name(info), 120);
    }
    item.m_title = stream_title(info, url, item.m_title);
    if (item.m_is_live) {
        item.m_duration = 0;
    }
    // Превью Twitch отдаётся шаблоном размера: берём компактный вариант.
    for (std::string_view pattern : {"-0x0.", "-{width}x{height}."}) {
        if (const auto pos = item.m_thumbnail.find(pattern); pos != std::string::npos) {
            item.m_thumbnail.replace(pos, pattern.size(), "-320x180.");
        }
    }
    return item;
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
    return std::vector<media_item_t>{make_item(*info, *url)};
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
    request->m_title = stream_title(*info, *url, request->m_title);
    request->m_use_proxy = ctx.m_proxy.has_value();
    // Twitch отдаёт эфир HLS-плейлистом с низкой задержкой; позиция в нём у каждого
    // клиента своя, поэтому перемотка для синхронизации эфира не используется.
    request->m_seekable = !request->m_is_live;
    return request;
}

void twitch_source_t::invalidate(const media_item_t& item) {
    if (const auto url = canonical_url(item.m_locator)) {
        std::lock_guard lock(m_mutex);
        std::erase_if(m_cache, [&](const auto& entry) { return entry.first == *url || entry.first.starts_with(*url + "@"); });
    }
}

} // namespace ph::sources
