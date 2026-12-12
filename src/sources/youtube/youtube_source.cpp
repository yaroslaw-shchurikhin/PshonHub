#include "sources/youtube/youtube_source.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"
#include "net/sha256.hpp"
#include "sources/ytdlp_formats.hpp"

#include <algorithm>
#include <charconv>
#include <array>
#include <chrono>
#include <cmath>
#include <format>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr size_t k_max_cache = 64;
constexpr int64_t k_default_ttl_ms = 3 * 3600 * 1000;
constexpr int64_t k_expiry_margin_ms = 10 * 60 * 1000;
constexpr int k_max_playlist = 500;

bool valid_id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool is_video_id(std::string_view id) {
    return id.size() == 11 && std::ranges::all_of(id, valid_id_char);
}

// Автоматические миксы YouTube (RD..., LM...) бесконечны — для них открываем одно видео,
// а пользовательские плейлисты (PL..., OLAK..., UU...) разворачиваем в группу очереди.
bool is_real_playlist(std::string_view list_id) {
    return !list_id.empty() && !list_id.starts_with("RD") && !list_id.starts_with("LM");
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

// «браузер[:профиль]» в формате yt-dlp. Отдельный аргумент процесса — пробелы в пути не мешают,
// а двоеточие диска Windows yt-dlp не путает с разделителем контейнера «::».
std::string auth_spec(const source_context_t& ctx) {
    return ctx.m_auth_profile.empty() ? ctx.m_auth_browser : ctx.m_auth_browser + ":" + ctx.m_auth_profile;
}

// Аргументы входа: cookies сессии YouTube из браузера пользователя (для видео 18+ и т.п.).
// Вход используется только по необходимости: с cookies YouTube нередко отдаёт другой набор
// форматов (часть — без прямых ссылок), а лишние запросы от имени аккаунта повышают риск его
// ограничения.
std::vector<std::string> with_auth(std::vector<std::string> args, const source_context_t& ctx) {
    args.push_back("--cookies-from-browser");
    args.push_back(auth_spec(ctx));
    return args;
}

bool can_retry_signed_in(const error_t& error, const source_context_t& ctx) {
    return error.m_code == errc_t::permission_denied && !ctx.m_auth_browser.empty();
}

// Со входом YouTube всё равно требует его: yt-dlp не нашёл в браузере сессии YouTube или не смог её
// расшифровать (новые Chrome, Edge и Brave на Windows) — и молча продолжил без cookies. Совет «включите
// вход» тут вводит в заблуждение: вход уже включён.
result_t<json> explain_signed_in(result_t<json> info) {
    if (!info && info.error().m_code == errc_t::permission_denied) {
        return make_error(errc_t::permission_denied,
                          "YouTube не принял вход из браузера. Откройте youtube.com в выбранном браузере и "
                          "убедитесь, что вы вошли (аватар в углу), либо смените сервер VPN или прокси. На Windows "
                          "Chrome, Edge и Brave не подходят — выберите Firefox или Zen (Настройки → Воспроизведение "
                          "→ Вход из браузера).");
    }
    return info;
}

// С входом и без него ответы YouTube различаются — кэшируем раздельно.
std::string cache_key(const std::string& id, const source_context_t& ctx, bool signed_in) {
    return signed_in ? id + "@" + auth_spec(ctx) : id;
}

std::string thumbnail_for(std::string_view id) {
    return std::format("https://i.ytimg.com/vi/{}/mqdefault.jpg", id);
}

} // namespace

youtube_source_t::youtube_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp, net::http_client_t* http)
    : m_ytdlp(std::move(ytdlp)), m_http(http) {
    m_info.m_id = "youtube";
    m_info.m_display_name = "YouTube";
    m_info.m_caps = {capability_t::search,       capability_t::metadata, capability_t::playlists,
                     capability_t::live,         capability_t::seek,     capability_t::quality,
                     capability_t::audio_tracks, capability_t::subtitles, capability_t::network,
                     capability_t::auth};
    if (m_http) {
        m_info.m_caps = {capability_t::search,       capability_t::metadata,  capability_t::playlists,
                         capability_t::live,         capability_t::seek,      capability_t::quality,
                         capability_t::audio_tracks, capability_t::subtitles, capability_t::network,
                         capability_t::auth,         capability_t::skip_segments};
    }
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
        return explain_signed_in(fetch_info_as(id, ctx, true));
    }
    return info;
}

result_t<json> youtube_source_t::dump_with_sign_in_fallback(const std::string& url, std::vector<std::string> args,
                                                            const source_context_t& ctx) {
    auto info = m_ytdlp->dump_json(url, args, ctx.m_proxy, ctx.m_cancel);
    if (!info && can_retry_signed_in(info.error(), ctx)) {
        return explain_signed_in(m_ytdlp->dump_json(url, with_auth(std::move(args), ctx), ctx.m_proxy, ctx.m_cancel));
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
    if (vid && !(list && is_real_playlist(*list))) {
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
    std::string group_title = str::truncate_utf8(json_string(*info, "title"), 200);
    if (group_title.empty()) {
        group_title = "Плейлист YouTube";
    }
    const std::string group_key = list ? *list : json_string(*info, "id");
    const std::string group_id =
        "yt:" + str::truncate_utf8(group_key.empty() ? url : group_key, 200);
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
    if (items.size() > 1) {
        for (auto& item : items) {
            // Сохраняем &list= в локаторе: так группировка плейлиста в блок работает даже через
            // старые серверы комнат, которые ещё не передают отдельные поля group_id/group_title.
            if (list && item.m_locator.find("list=") == std::string::npos) {
                item.m_locator += "&list=" + *list;
            }
            item.m_group_id = group_id;
            item.m_group_title = group_title;
        }
    }
    if (items.empty()) {
        return make_error(errc_t::not_found, "в плейлисте нет доступных видео");
    }
    return items;
}

std::string youtube_source_t::item_url(const media_item_t& item) const {
    const auto id = video_id(item.m_locator);
    return id ? canonical_url(*id) : item.m_locator;
}

std::optional<media_item_t> youtube_source_t::quick_item(std::string_view input) const {
    if (const auto list = playlist_id(input); list && is_real_playlist(*list)) {
        return std::nullopt;
    }
    const auto vid = video_id(input);
    if (!vid) {
        return std::nullopt;
    }
    media_item_t item;
    item.m_source = m_info.m_id;
    item.m_locator = canonical_url(*vid);
    item.m_thumbnail = thumbnail_for(*vid);
    return item;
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
    mark_live_window(*request);
    request->m_access_hint =
        "YouTube отклоняет запросы с этого IP-адреса — так бывает с общими адресами VPN и прокси. Выберите другой "
        "сервер VPN (лучше в другой стране) и нажмите «Повторить». Если VPN настроен правилами по доменам, "
        "проверьте, что через него идёт и *.googlevideo.com, а не только youtube.com.";
    return request;
}

void youtube_source_t::mark_live_window(playback_request_t& request) {
    if (!request.m_is_live || request.m_streams.empty()) {
        return;
    }
    double window = 0;
    for (const auto& stream : request.m_streams) {
        const std::string_view url = stream.m_url;
        if (url.find("/playlist_type/DVR/") == std::string_view::npos) {
            return; // хотя бы один поток без окна перемотки — эфир не перематывается
        }
        constexpr std::string_view k_duration = "/playlist_duration/";
        if (const auto pos = url.find(k_duration); pos != std::string_view::npos) {
            const auto begin = pos + k_duration.size();
            int seconds = 0;
            const auto [end, ec] = std::from_chars(url.data() + begin, url.data() + url.size(), seconds);
            if (ec == std::errc{} && end != url.data() + begin && seconds > 0) {
                window = window > 0 ? std::min(window, static_cast<double>(seconds)) : seconds;
            }
        }
    }
    request.m_live_seekable = true;
    request.m_live_window = window;
}

void youtube_source_t::invalidate(const media_item_t& item) {
    if (const auto id = video_id(item.m_locator)) {
        std::lock_guard lock(m_mutex);
        // Все варианты: без входа и с входом из любого браузера.
        std::erase_if(m_cache, [&](const auto& entry) { return entry.first == *id || entry.first.starts_with(*id + "@"); });
    }
}

std::vector<skip_segment_t> youtube_source_t::parse_sponsorblock(std::string_view body, std::string_view video_id) {
    static constexpr std::array k_categories = {"sponsor", "selfpromo", "interaction"};
    std::vector<skip_segment_t> segments;
    const auto root = nlohmann::json::parse(body, nullptr, false);
    if (!root.is_array()) {
        return segments;
    }
    for (const auto& video : root) {
        if (!video.is_object() || json_string(video, "videoID") != video_id) {
            continue;
        }
        const auto list = video.find("segments");
        if (list == video.end() || !list->is_array()) {
            continue;
        }
        for (const auto& s : *list) {
            if (!s.is_object() || segments.size() >= 50) {
                continue;
            }
            const std::string category = json_string(s, "category");
            const auto range = s.find("segment");
            if (std::ranges::find(k_categories, category) == k_categories.end() ||
                json_string(s, "actionType") != "skip" || range == s.end() || !range->is_array() || range->size() != 2 ||
                !(*range)[0].is_number() || !(*range)[1].is_number()) {
                continue;
            }
            const double start = (*range)[0].get<double>();
            const double end = (*range)[1].get<double>();
            // Слишком короткие отрезки не стоят перемотки у всей комнаты.
            if (!std::isfinite(start) || !std::isfinite(end) || start < 0 || end - start < 1.0) {
                continue;
            }
            segments.push_back({start, end, category});
        }
    }
    std::ranges::sort(segments, {}, &skip_segment_t::m_start);
    return segments;
}

result_t<std::vector<skip_segment_t>> youtube_source_t::skip_segments(const media_item_t& item,
                                                                      const source_context_t& ctx) {
    if (!m_http) {
        return make_error(errc_t::unsupported, "SponsorBlock недоступен");
    }
    const auto id = video_id(item.m_locator);
    if (!id) {
        return make_error(errc_t::invalid_argument, "некорректный локатор YouTube");
    }
    const int64_t now = time::system_ms();
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_segments_cache.find(*id); it != m_segments_cache.end() && it->second.m_valid_until_ms > now) {
            return it->second.m_segments;
        }
    }
    net::http_request_t request;
    request.m_url = std::format("https://sponsor.ajay.app/api/skipSegments/{}"
                                "?categories=%5B%22sponsor%22,%22selfpromo%22,%22interaction%22%5D&actionType=skip",
                                net::sha256_hex(*id).substr(0, 4));
    request.m_proxy = ctx.m_proxy;
    request.m_timeout = std::chrono::milliseconds(8000);
    request.m_max_body = 2 * 1024 * 1024;
    auto response = m_http->get_blocking(std::move(request), ctx.m_cancel);
    if (!response) {
        return response.error();
    }
    std::vector<skip_segment_t> segments;
    if (response->m_status == 200) {
        segments = parse_sponsorblock(response->m_body, *id);
    } else if (response->m_status != 404) { // 404 — для этих видео отрезков нет
        return make_error(errc_t::network, std::format("SponsorBlock ответил HTTP {}", response->m_status));
    }
    std::lock_guard lock(m_mutex);
    if (m_segments_cache.size() >= 200) {
        m_segments_cache.clear();
    }
    m_segments_cache[*id] = cached_segments_t{segments, now + 60 * 60 * 1000};
    return segments;
}

} // namespace ph::sources
