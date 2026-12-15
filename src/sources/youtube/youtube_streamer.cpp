#include "sources/youtube/youtube_streamer.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/http_client.hpp"
#include "sources/chat_common.hpp"
#include "sources/youtube/youtube_source.hpp"
#include "sources/ytdlp_formats.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <memory>
#include <span>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr std::string_view k_log = "youtube_streamer";
constexpr size_t k_max_live_page_bytes = 4 * 1024 * 1024;
constexpr size_t k_max_concurrent = 4;

bool youtube_host(std::string_view host) {
    const std::string h = str::to_lower(str::trim(host));
    return h == "youtube.com" || h == "www.youtube.com" || h == "m.youtube.com";
}

bool handle_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           c == '.';
}

bool id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

std::string normalize_input_url(std::string_view input) {
    const std::string_view trimmed = str::trim(input);
    if (trimmed.empty()) {
        return {};
    }
    if (trimmed.find("://") == std::string_view::npos) {
        return std::format("https://{}", trimmed);
    }
    return std::string(trimmed);
}

bool allowed_tab_suffix(std::string_view tab) {
    const std::string lower = str::to_lower(tab);
    return lower == "live" || lower == "streams" || lower == "videos" || lower == "featured" || lower == "about";
}

std::optional<std::string_view> extract_json_object(std::string_view html, std::span<const std::string_view> markers) {
    size_t start = std::string_view::npos;
    for (const std::string_view marker : markers) {
        const size_t pos = html.find(marker);
        if (pos != std::string_view::npos) {
            const size_t brace = html.find('{', pos + marker.size());
            if (brace != std::string_view::npos && brace - (pos + marker.size()) < 32) {
                start = brace;
                break;
            }
        }
    }
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (size_t i = start; i < html.size(); ++i) {
        const char c = html[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                return html.substr(start, i - start + 1);
            }
        }
    }
    return std::nullopt;
}

std::optional<bool> read_optional_bool(const json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return std::nullopt;
}

int64_t parse_digits_int(std::string_view s) {
    std::string digits;
    digits.reserve(s.size());
    for (const char c : s) {
        if (c >= '0' && c <= '9') {
            digits.push_back(c);
        }
    }
    if (digits.empty()) {
        return 0;
    }
    int64_t val = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val);
    return (ec == std::errc{} && end == digits.data() + digits.size() && val > 0) ? val : 0;
}

// Аккуратный поиск количества зрителей в ytInitialData (originalViewCount или videoViewCountRenderer).
int64_t find_viewers_in_json(const json& node, int depth = 0) {
    if (depth > 16) {
        return 0;
    }
    if (node.is_object()) {
        if (const auto it = node.find("originalViewCount"); it != node.end() && it->is_string()) {
            const int64_t v = parse_digits_int(it->get<std::string>());
            if (v > 0) {
                return v;
            }
        }
        if (const auto it = node.find("concurrentViewers"); it != node.end() && it->is_string()) {
            const int64_t v = parse_digits_int(it->get<std::string>());
            if (v > 0) {
                return v;
            }
        }
        for (const auto& [k, v] : node.items()) {
            if (v.is_object() || v.is_array()) {
                if (const int64_t found = find_viewers_in_json(v, depth + 1); found > 0) {
                    return found;
                }
            }
        }
    } else if (node.is_array()) {
        for (const auto& item : node) {
            if (item.is_object() || item.is_array()) {
                if (const int64_t found = find_viewers_in_json(item, depth + 1); found > 0) {
                    return found;
                }
            }
        }
    }
    return 0;
}

streamer_status_t make_error_status(const streamer_channel_t& ch, std::string msg) {
    streamer_status_t st;
    st.m_streamer_id = ch.m_id;
    st.m_state = streamer_check_state_t::error;
    st.m_error = std::move(msg);
    return st;
}

std::string decode_basic_entities(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const std::string_view rest = text.substr(i);
        if (rest.starts_with("&amp;")) {
            out.push_back('&');
            i += 5;
        } else if (rest.starts_with("&quot;")) {
            out.push_back('"');
            i += 6;
        } else if (rest.starts_with("&#39;")) {
            out.push_back('\'');
            i += 5;
        } else if (rest.starts_with("&lt;")) {
            out.push_back('<');
            i += 4;
        } else if (rest.starts_with("&gt;")) {
            out.push_back('>');
            i += 4;
        } else {
            out.push_back(text[i++]);
        }
    }
    return out;
}

std::string extract_og_title(std::string_view html) {
    constexpr std::string_view k_marker = "property=\"og:title\"";
    const size_t pos = html.find(k_marker);
    if (pos == std::string_view::npos) {
        return {};
    }
    const size_t tag_start = html.rfind('<', pos);
    const size_t tag_end = html.find('>', pos);
    if (tag_start == std::string_view::npos || tag_end == std::string_view::npos) {
        return {};
    }
    const std::string_view tag = html.substr(tag_start, tag_end - tag_start);
    constexpr std::string_view k_content = "content=\"";
    const size_t cpos = tag.find(k_content);
    if (cpos == std::string_view::npos) {
        return {};
    }
    const size_t val_start = cpos + k_content.size();
    const size_t val_end = tag.find('"', val_start);
    if (val_end == std::string_view::npos) {
        return {};
    }
    std::string decoded = decode_basic_entities(tag.substr(val_start, val_end - val_start));
    if (decoded == "YouTube") {
        return {};
    }
    return decoded;
}

std::string extract_channel_name(std::string_view html, const json& data, const json& player) {
    if (player.is_object()) {
        if (const auto details = player.find("videoDetails"); details != player.end() && details->is_object()) {
            if (std::string author = clean_chat_text(json_string(*details, "author"), 80); !author.empty()) {
                return author;
            }
        }
    }
    if (data.is_object()) {
        if (const auto md = data.find("metadata"); md != data.end() && md->is_object()) {
            if (const auto cmr = md->find("channelMetadataRenderer"); cmr != md->end() && cmr->is_object()) {
                if (std::string title = clean_chat_text(json_string(*cmr, "title"), 80); !title.empty()) {
                    return title;
                }
            }
        }
        if (const auto hdr = data.find("header"); hdr != data.end() && hdr->is_object()) {
            if (const auto phr = hdr->find("pageHeaderRenderer"); phr != hdr->end() && phr->is_object()) {
                if (std::string title = clean_chat_text(json_string(*phr, "pageTitle"), 80); !title.empty()) {
                    return title;
                }
            }
            if (const auto c4 = hdr->find("c4TabbedHeaderRenderer"); c4 != hdr->end() && c4->is_object()) {
                if (std::string title = clean_chat_text(json_string(*c4, "title"), 80); !title.empty()) {
                    return title;
                }
            }
        }
    }
    return clean_chat_text(extract_og_title(html), 80);
}

} // namespace

std::optional<parsed_channel_t> youtube_streamer_t::parse_channel(std::string_view input) const {
    const std::string normalized = normalize_input_url(input);
    if (normalized.empty()) {
        return std::nullopt;
    }
    const auto url = str::parse_url(normalized);
    if (!url || (url->m_scheme != "https" && url->m_scheme != "http") || !youtube_host(url->m_host)) {
        return std::nullopt;
    }
    std::string_view path = url->m_target;
    if (const size_t q = path.find('?'); q != std::string_view::npos) {
        path = path.substr(0, q);
    }
    while (path.starts_with('/')) {
        path.remove_prefix(1);
    }
    while (path.ends_with('/')) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return std::nullopt;
    }
    const auto parts = str::split(path, '/');
    if (parts.empty() || parts[0].empty()) {
        return std::nullopt;
    }

    std::string canonical_path;
    std::string display;
    if (parts[0].starts_with('@')) {
        const std::string_view handle = parts[0].substr(1);
        if (handle.empty() || handle.size() > 64 || !std::ranges::all_of(handle, handle_char)) {
            return std::nullopt;
        }
        if (parts.size() > 2 || (parts.size() == 2 && !allowed_tab_suffix(parts[1]))) {
            return std::nullopt;
        }
        canonical_path = std::string(parts[0]);
        display = std::string(handle);
    } else if (parts[0] == "channel" || parts[0] == "c" || parts[0] == "user") {
        if (parts.size() < 2 || parts[1].empty() || parts[1].size() > 80 || !std::ranges::all_of(parts[1], handle_char)) {
            return std::nullopt;
        }
        if (parts[0] == "channel" && !parts[1].starts_with("UC")) {
            if (!std::ranges::all_of(parts[1], id_char)) {
                return std::nullopt;
            }
        }
        if (parts.size() > 3 || (parts.size() == 3 && !allowed_tab_suffix(parts[2]))) {
            return std::nullopt;
        }
        canonical_path = std::format("{}/{}", parts[0], parts[1]);
        display = std::string(parts[1]);
    } else {
        return std::nullopt;
    }

    parsed_channel_t out;
    out.m_platform = "youtube";
    out.m_channel = canonical_path;
    out.m_locator = std::format("https://www.youtube.com/{}", canonical_path);
    out.m_name = display;
    return out;
}

bool youtube_streamer_t::matches_queue_item(const streamer_channel_t& channel, const streamer_status_t& status,
                                            const media_item_t& item) const {
    if (!status.m_watch_url.empty()) {
        const auto status_vid = youtube_source_t::video_id(status.m_watch_url);
        const auto item_vid = youtube_source_t::video_id(item.m_locator);
        if (status_vid && item_vid && *status_vid == *item_vid) {
            return true;
        }
    }
    return item.m_locator == channel.m_locator;
}

streamer_status_t youtube_streamer_t::parse_live_page(const streamer_channel_t& channel, std::string_view html) {
    streamer_status_t st;
    st.m_streamer_id = channel.m_id;

    static constexpr std::array<std::string_view, 8> k_player_markers = {
        "var ytInitialPlayerResponse =",
        "var ytInitialPlayerResponse=",
        "ytInitialPlayerResponse =",
        "ytInitialPlayerResponse=",
        "window[\"ytInitialPlayerResponse\"] =",
        "window[\"ytInitialPlayerResponse\"]=",
        "window['ytInitialPlayerResponse'] =",
        "window['ytInitialPlayerResponse']=",
    };
    static constexpr std::array<std::string_view, 8> k_data_markers = {
        "var ytInitialData =",
        "var ytInitialData=",
        "ytInitialData =",
        "ytInitialData=",
        "window[\"ytInitialData\"] =",
        "window[\"ytInitialData\"]=",
        "window['ytInitialData'] =",
        "window['ytInitialData']=",
    };

    json data;
    if (const auto data_raw = extract_json_object(html, k_data_markers)) {
        const json parsed = json::parse(*data_raw, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            data = parsed;
        }
    }

    json player;
    if (const auto player_raw = extract_json_object(html, k_player_markers)) {
        const json parsed = json::parse(*player_raw, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            player = parsed;
        }
    }

    st.m_display_name = extract_channel_name(html, data, player);

    if (!player.is_object()) {
        // Если на канале нет /live, YouTube редиректит на главную канала без playerResponse.
        st.m_state = streamer_check_state_t::offline;
        return st;
    }

    const auto playability = player.find("playabilityStatus");
    if (playability == player.end() || !playability->is_object() ||
        json_string(*playability, "status") != "OK") {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }

    const auto details_it = player.find("videoDetails");
    if (details_it == player.end() || !details_it->is_object()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }
    const json& details = *details_it;

    std::optional<bool> is_live_now;
    if (const auto mf = player.find("microformat"); mf != player.end() && mf->is_object()) {
        if (const auto pmr = mf->find("playerMicroformatRenderer"); pmr != mf->end() && pmr->is_object()) {
            if (const auto lbd = pmr->find("liveBroadcastDetails"); lbd != pmr->end() && lbd->is_object()) {
                is_live_now = read_optional_bool(*lbd, "isLiveNow");
            }
        }
    }
    const bool video_is_live = read_optional_bool(details, "isLive").value_or(false);
    // Исключаем запланированные трансляции (isUpcoming / isLiveNow == false).
    const bool live_now = (is_live_now && *is_live_now) || (video_is_live && is_live_now != false);
    const std::string video_id = json_string(details, "videoId");
    if (!live_now || video_id.empty()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }

    st.m_state = streamer_check_state_t::live;
    st.m_title = clean_chat_text(json_string(details, "title"), 240);
    st.m_watch_url = youtube_source_t::canonical_url(video_id);
    st.m_viewers = parse_digits_int(json_string(details, "viewCount"));

    if (data.is_object()) {
        if (const int64_t viewers = find_viewers_in_json(data); viewers > 0) {
            st.m_viewers = viewers;
        }
    }
    return st;
}

void youtube_streamer_t::check_batch(std::vector<streamer_channel_t> channels, const streamer_check_context_t& ctx,
                                     cancel_token_t cancel,
                                     std::function<void(std::vector<streamer_status_t>)> on_done) const {
    if (channels.empty()) {
        on_done({});
        return;
    }
    if (!ctx.m_http) {
        std::vector<streamer_status_t> out;
        out.reserve(channels.size());
        for (const auto& ch : channels) {
            out.push_back(make_error_status(ch, "HTTP-клиент недоступен"));
        }
        on_done(std::move(out));
        return;
    }

    struct batch_t : std::enable_shared_from_this<batch_t> {
        std::vector<streamer_channel_t> m_channels;
        std::vector<streamer_status_t> m_results;
        streamer_check_context_t m_ctx;
        cancel_token_t m_cancel;
        size_t m_next = 0;
        size_t m_done = 0;
        std::function<void(std::vector<streamer_status_t>)> m_on_done;

        void start_next() {
            if (m_cancel.cancelled()) {
                return;
            }
            while (m_next < m_channels.size() && (m_next - m_done) < k_max_concurrent) {
                const size_t idx = m_next++;
                const auto& ch = m_channels[idx];
                net::http_request_t req;
                req.m_url = std::format("{}/live", ch.m_locator);
                req.m_https_only = true;
                req.m_proxy = m_ctx.m_proxy;
                req.m_timeout = std::chrono::seconds(15);
                req.m_max_body = k_max_live_page_bytes;
                req.m_headers = {
                    {"User-Agent", std::string(chat_user_agent())},
                    {"Accept-Language", "ru,en;q=0.8"},
                    {"Cookie", "SOCS=CAI"},
                };

                auto self = shared_from_this();
                m_ctx.m_http->get_async(std::move(req), m_cancel, [self, idx](result_t<net::http_response_t> res) {
                    self->on_item(idx, std::move(res));
                });
            }
        }

        void on_item(size_t idx, result_t<net::http_response_t> res) {
            if (!res && res.error().m_code == errc_t::cancelled) {
                return;
            }
            const auto& ch = m_channels[idx];
            if (!res) {
                log::warn(k_log, "youtube /live failed for {}: {}", ch.m_channel, res.error().m_message);
                m_results[idx] = make_error_status(ch, "Нет ответа от YouTube");
            } else if (res->m_status == 404) {
                streamer_status_t st;
                st.m_streamer_id = ch.m_id;
                st.m_state = streamer_check_state_t::offline;
                m_results[idx] = std::move(st);
            } else if (res->m_status != 200) {
                log::warn(k_log, "youtube /live HTTP {} for {}", res->m_status, ch.m_channel);
                m_results[idx] = make_error_status(ch, std::format("YouTube: HTTP {}", res->m_status));
            } else {
                m_results[idx] = parse_live_page(ch, res->m_body);
            }

            if (++m_done == m_channels.size()) {
                if (m_on_done) {
                    auto cb = std::move(m_on_done);
                    cb(std::move(m_results));
                }
                return;
            }
            start_next();
        }
    };

    auto batch = std::make_shared<batch_t>();
    batch->m_channels = std::move(channels);
    batch->m_results.resize(batch->m_channels.size());
    batch->m_ctx = ctx;
    batch->m_cancel = cancel;
    batch->m_on_done = std::move(on_done);
    batch->start_next();
}

} // namespace ph::sources
