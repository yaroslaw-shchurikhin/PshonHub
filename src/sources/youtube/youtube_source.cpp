#include "sources/youtube/youtube_source.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"
#include "sources/ytdlp_formats.hpp"

#include <algorithm>
#include <format>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr size_t k_max_cache = 64;
constexpr int64_t k_default_ttl_ms = 3 * 3600 * 1000;
constexpr int64_t k_expiry_margin_ms = 10 * 60 * 1000;
constexpr int k_max_playlist = 200;

bool valid_id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool is_video_id(std::string_view id) {
    return id.size() == 11 && std::ranges::all_of(id, valid_id_char);
}

bool youtube_host(std::string_view host) {
    host = str::trim(host);
    const std::string h = str::to_lower(host);
    return h == "youtube.com" || h == "www.youtube.com" || h == "m.youtube.com" || h == "music.youtube.com" ||
           h == "youtu.be" || h == "www.youtube-nocookie.com" || h == "youtube-nocookie.com";
}

std::string path_of(const str::url_t& url) {
    return url.m_target.substr(0, url.m_target.find('?'));
}

// Аргументы входа: cookies сессии YouTube из браузера пользователя (для видео 18+ и т.п.).
// Вход используется только по необходимости: с cookies YouTube нередко отдаёт другой набор
// форматов (часть — без прямых ссылок), а лишние запросы от имени аккаунта повышают риск его
// ограничения.
std::vector<std::string> with_auth(std::vector<std::string> args, const source_context_t& ctx) {
    args.push_back("--cookies-from-browser");
    args.push_back(ctx.m_auth_browser);
    return args;
}

bool can_retry_signed_in(const error_t& error, const source_context_t& ctx) {
    return error.m_code == errc_t::permission_denied && !ctx.m_auth_browser.empty();
}

// С входом и без него ответы YouTube различаются — кэшируем раздельно.
std::string cache_key(const std::string& id, const source_context_t& ctx, bool signed_in) {
    return signed_in ? id + "@" + ctx.m_auth_browser : id;
}

std::string thumbnail_for(std::string_view id) {
    return std::format("https://i.ytimg.com/vi/{}/mqdefault.jpg", id);
}

} // namespace

youtube_source_t::youtube_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp) : m_ytdlp(std::move(ytdlp)) {
    m_info.m_id = "youtube";
    m_info.m_display_name = "YouTube";
    m_info.m_caps = {capability_t::search,       capability_t::metadata, capability_t::playlists,
                     capability_t::live,         capability_t::seek,     capability_t::quality,
                     capability_t::audio_tracks, capability_t::subtitles, capability_t::network,
                     capability_t::auth};
    m_info.m_input_hint = "https://www.youtube.com/watch?v=…";
}

std::optional<std::string> youtube_source_t::video_id(std::string_view input) {
    input = str::trim(input);
    if (is_video_id(input)) {
        return std::string(input);
    }
    auto url = str::parse_url(input);
    if (!url || !youtube_host(url->m_host)) {
        return std::nullopt;
    }
    const std::string host = str::to_lower(url->m_host);
    const std::string path = path_of(*url);
    if (host == "youtu.be") {
        const std::string id = path.substr(1, 11);
        return is_video_id(id) ? std::optional(id) : std::nullopt;
    }
    if (auto v = str::query_param(url->m_target, "v"); v && is_video_id(*v)) {
        return *v;
    }
    for (std::string_view prefix : {"/shorts/", "/live/", "/embed/", "/v/"}) {
        if (path.starts_with(prefix)) {
            const std::string id = path.substr(prefix.size(), 11);
            return is_video_id(id) ? std::optional(id) : std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::string> youtube_source_t::playlist_id(std::string_view input) {
    auto url = str::parse_url(input);
    if (!url || !youtube_host(url->m_host)) {
        return std::nullopt;
    }
    auto list = str::query_param(url->m_target, "list");
    if (!list || list->empty() || list->size() > 64 || !std::ranges::all_of(*list, valid_id_char)) {
        return std::nullopt;
    }
    return list;
}

std::string youtube_source_t::canonical_url(std::string_view id) {
    return std::format("https://www.youtube.com/watch?v={}", id);
}

bool youtube_source_t::accepts(std::string_view input) const {
    if (video_id(input) || playlist_id(input)) {
        return true;
    }
    auto url = str::parse_url(input);
    // Каналы и прочие страницы YouTube тоже обрабатываем здесь (yt-dlp разберётся).
    return url && youtube_host(url->m_host);
}

result_t<json> youtube_source_t::fetch_info(const std::string& id, const source_context_t& ctx) {
    if (!ctx.m_auth_browser.empty()) {
        // Видео, для которого уже понадобился вход, сразу берём из кэша варианта со входом.
        std::lock_guard lock(m_mutex);
        if (const auto it = m_cache.find(cache_key(id, ctx, true));
            it != m_cache.end() && it->second.m_valid_until_ms > time::system_ms()) {
            return it->second.m_info;
        }
    }
    auto info = fetch_info_as(id, ctx, false);
    if (!info && can_retry_signed_in(info.error(), ctx)) {
        return fetch_info_as(id, ctx, true);
    }
    return info;
}

result_t<json> youtube_source_t::dump_with_sign_in_fallback(const std::string& url, std::vector<std::string> args,
                                                            const source_context_t& ctx) {
    auto info = m_ytdlp->dump_json(url, args, ctx.m_proxy, ctx.m_cancel);
    if (!info && can_retry_signed_in(info.error(), ctx)) {
        return m_ytdlp->dump_json(url, with_auth(std::move(args), ctx), ctx.m_proxy, ctx.m_cancel);
    }
    return info;
}

result_t<json> youtube_source_t::fetch_info_as(const std::string& id, const source_context_t& ctx, bool signed_in) {
    const int64_t now = time::system_ms();
    const std::string key = cache_key(id, ctx, signed_in);
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_cache.find(key); it != m_cache.end() && it->second.m_valid_until_ms > now) {
            return it->second.m_info;
        }
    }
    std::vector<std::string> args = {"--no-playlist"};
    if (signed_in) {
        args = with_auth(std::move(args), ctx);
    }
    auto info = m_ytdlp->dump_json(canonical_url(id), args, ctx.m_proxy, ctx.m_cancel);
    if (!info) {
        return info.error();
    }
    // Ссылки потоков живут несколько часов — кэшируем до их истечения с запасом.
    int64_t valid_until = now + k_default_ttl_ms;
    if (const auto it = info->find("formats"); it != info->end() && it->is_array()) {
        for (const auto& f : *it) {
            const int64_t expiry = url_expiry_ms(json_string(f, "url"));
            if (expiry > 0) {
                valid_until = std::min(valid_until, expiry - k_expiry_margin_ms);
                break;
            }
        }
    }
    const bool live = json_string(*info, "live_status") == "is_live";
    if (live) {
        valid_until = std::min(valid_until, now + 30 * 60 * 1000);
    }
    std::lock_guard lock(m_mutex);
    if (m_cache.size() >= k_max_cache) {
        const auto oldest = std::ranges::min_element(m_cache, {}, [](const auto& e) { return e.second.m_valid_until_ms; });
        m_cache.erase(oldest);
    }
    m_cache[key] = cached_t{*info, valid_until};
    return info;
}

result_t<std::vector<media_item_t>> youtube_source_t::resolve_input(std::string_view input,
                                                                    const source_context_t& ctx) {
    const auto vid = video_id(input);
    const auto list = playlist_id(input);
    if (vid) {
        auto info = fetch_info(*vid, ctx);
        if (!info) {
            return info.error();
        }
        media_item_t item = item_from_info(*info, m_info.m_id, canonical_url(*vid));
        if (item.m_thumbnail.empty()) {
            item.m_thumbnail = thumbnail_for(*vid);
        }
        return std::vector<media_item_t>{std::move(item)};
    }
    // Плейлист или канал: плоский список без разбора каждого видео.
    const std::string url = list ? std::format("https://www.youtube.com/playlist?list={}", *list)
                                 : std::string(str::trim(input));
    auto info = dump_with_sign_in_fallback(url, {"--flat-playlist", "--playlist-end", std::to_string(k_max_playlist)}, ctx);
    if (!info) {
        return info.error();
    }
    std::vector<media_item_t> items;
    if (const auto entries = info->find("entries"); entries != info->end() && entries->is_array()) {
        for (const auto& entry : *entries) {
            const std::string id = json_string(entry, "id");
            if (!is_video_id(id)) {
                continue;
            }
            media_item_t item = item_from_info(entry, m_info.m_id, canonical_url(id));
            item.m_thumbnail = thumbnail_for(id);
            items.push_back(std::move(item));
        }
    }
    if (items.empty()) {
        return make_error(errc_t::not_found, "в плейлисте нет доступных видео");
    }
    return items;
}

result_t<std::vector<media_item_t>> youtube_source_t::search(std::string_view query, size_t limit,
                                                             const source_context_t& ctx) {
    const std::string q(str::trim(query));
    if (q.empty()) {
        return std::vector<media_item_t>{};
    }
    limit = std::clamp<size_t>(limit, 1, 50);
    // Поиск входа не требует.
    auto info = m_ytdlp->dump_json(std::format("ytsearch{}:{}", limit, q), {"--flat-playlist"}, ctx.m_proxy, ctx.m_cancel);
    if (!info) {
        return info.error();
    }
    std::vector<media_item_t> items;
    if (const auto entries = info->find("entries"); entries != info->end() && entries->is_array()) {
        for (const auto& entry : *entries) {
            const std::string id = json_string(entry, "id");
            if (!is_video_id(id)) {
                continue;
            }
            media_item_t item = item_from_info(entry, m_info.m_id, canonical_url(id));
            item.m_thumbnail = thumbnail_for(id);
            items.push_back(std::move(item));
        }
    }
    return items;
}

result_t<playback_request_t> youtube_source_t::resolve_playback(const media_item_t& item,
                                                                const playback_preferences_t& prefs,
                                                                const source_context_t& ctx) {
    const auto id = video_id(item.m_locator);
    if (!id) {
        return make_error(errc_t::invalid_argument, "некорректная ссылка YouTube");
    }
    auto info = fetch_info(*id, ctx);
    if (!info) {
        return info.error();
    }
    auto request = build_playback_request(*info, prefs);
    if (!request) {
        // Ссылки могли устареть раньше ожидаемого: сбрасываем кэш, повтор решит вызывающий.
        invalidate(item);
        return request.error();
    }
    request->m_use_proxy = ctx.m_proxy.has_value();
    request->m_access_hint =
        "YouTube отклоняет запросы с этого IP-адреса — так бывает с общими адресами VPN и прокси. Выберите другой "
        "сервер VPN (лучше в другой стране) и нажмите «Повторить». Если VPN настроен правилами по доменам, "
        "проверьте, что через него идёт и *.googlevideo.com, а не только youtube.com.";
    return request;
}

void youtube_source_t::invalidate(const media_item_t& item) {
    if (const auto id = video_id(item.m_locator)) {
        std::lock_guard lock(m_mutex);
        // Все варианты: без входа и с входом из любого браузера.
        std::erase_if(m_cache, [&](const auto& entry) { return entry.first == *id || entry.first.starts_with(*id + "@"); });
    }
}

} // namespace ph::sources
