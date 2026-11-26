#include "sources/direct/direct_source.hpp"

#include "core/strings.hpp"

namespace ph::sources {

using namespace media;

direct_source_t::direct_source_t() {
    m_info.m_id = "direct";
    m_info.m_display_name = "Прямая ссылка";
    m_info.m_caps = {capability_t::seek, capability_t::live, capability_t::network};
    m_info.m_input_hint = "https://example.com/video.mp4, .m3u8, .mpd";
}

bool direct_source_t::accepts(std::string_view input) const {
    const auto url = str::parse_url(input);
    return url && (url->m_scheme == "http" || url->m_scheme == "https");
}

direct_source_t::kind_t direct_source_t::classify(std::string_view url) {
    const auto parsed = str::parse_url(url);
    const std::string path = parsed ? str::to_lower(parsed->m_target.substr(0, parsed->m_target.find('?'))) : std::string();
    if (path.ends_with(".m3u8") || path.ends_with(".m3u")) {
        return kind_t::hls;
    }
    if (path.ends_with(".mpd")) {
        return kind_t::dash;
    }
    return kind_t::file;
}

std::string direct_source_t::title_from_url(std::string_view url) {
    const auto parsed = str::parse_url(url);
    if (!parsed) {
        return std::string(url);
    }
    std::string path = parsed->m_target.substr(0, parsed->m_target.find('?'));
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    const auto slash = path.rfind('/');
    std::string name = str::percent_decode(slash == std::string::npos ? path : path.substr(slash + 1));
    if (name.empty() || !str::is_valid_utf8(name)) {
        return parsed->m_host;
    }
    return str::truncate_utf8(name, 200);
}

result_t<std::vector<media_item_t>> direct_source_t::resolve_input(std::string_view input,
                                                                   const source_context_t& ctx) {
    (void)ctx;
    const std::string url(str::trim(input));
    if (!accepts(url)) {
        return make_error(errc_t::invalid_argument, "ожидается http(s)-ссылка");
    }
    media_item_t item;
    item.m_source = m_info.m_id;
    item.m_locator = url;
    item.m_title = title_from_url(url);
    // Длительность и признак эфира станут известны плееру после открытия потока.
    return std::vector<media_item_t>{std::move(item)};
}

result_t<playback_request_t> direct_source_t::resolve_playback(const media_item_t& item,
                                                               const playback_preferences_t& prefs,
                                                               const source_context_t& ctx) {
    (void)prefs;
    if (!accepts(item.m_locator)) {
        return make_error(errc_t::invalid_argument, "некорректная ссылка");
    }
    playback_request_t request;
    request.m_streams.push_back({item.m_locator, stream_kind_t::combined});
    request.m_title = item.m_title;
    request.m_duration = item.m_duration;
    request.m_is_live = item.m_is_live;
    request.m_seekable = !item.m_is_live;
    request.m_use_proxy = ctx.m_proxy.has_value();
    return request;
}

} // namespace ph::sources
