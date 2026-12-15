#include "sources/kick/kick_streamer.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/http_client.hpp"
#include "sources/chat_common.hpp"
#include "sources/kick/kick_chat.hpp"
#include "sources/ytdlp_formats.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <memory>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr std::string_view k_log = "kick_streamer";
constexpr size_t k_max_api_bytes = 4 * 1024 * 1024;
constexpr size_t k_max_concurrent = 4;

bool slug_char(char c) {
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

std::optional<std::string> extract_slug(std::string_view input, std::string* raw_name = nullptr) {
    const std::string normalized = normalize_input_url(input);
    if (normalized.empty()) {
        return std::nullopt;
    }
    const auto url = str::parse_url(normalized);
    if (!url || (url->m_scheme != "https" && url->m_scheme != "http")) {
        return std::nullopt;
    }
    const std::string host = str::to_lower(url->m_host);
    if (host != "kick.com" && host != "www.kick.com") {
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
    if (path.empty() || path.find('/') != std::string_view::npos || path.size() > 64) {
        return std::nullopt;
    }
    if (!std::ranges::all_of(path, slug_char)) {
        return std::nullopt;
    }
    const std::string lower = str::to_lower(path);
    static constexpr std::string_view k_reserved[] = {
        "categories", "category", "browse", "following", "search", "video", "videos", "clips", "api",
    };
    if (std::ranges::find(k_reserved, lower) != std::end(k_reserved)) {
        return std::nullopt;
    }
    if (raw_name) {
        *raw_name = std::string(path);
    }
    return lower;
}

int64_t read_nonneg_int(const json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return 0;
    }
    if (it->is_number_integer()) {
        const int64_t v = it->get<int64_t>();
        return v > 0 ? v : 0;
    }
    if (it->is_number_unsigned()) {
        const uint64_t u = it->get<uint64_t>();
        if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(u);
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

} // namespace

std::optional<parsed_channel_t> kick_streamer_t::parse_channel(std::string_view input) const {
    std::string raw_name;
    const auto slug = extract_slug(input, &raw_name);
    if (!slug) {
        return std::nullopt;
    }
    parsed_channel_t out;
    out.m_platform = "kick";
    out.m_channel = *slug;
    out.m_locator = std::format("https://kick.com/{}", *slug);
    out.m_name = raw_name.empty() ? *slug : raw_name;
    return out;
}

bool kick_streamer_t::matches_queue_item(const streamer_channel_t& channel, const streamer_status_t&,
                                         const media_item_t& item) const {
    if (const auto slug = kick_chat_t::channel_slug(item.m_locator)) {
        return *slug == str::to_lower(channel.m_channel);
    }
    return false;
}

streamer_status_t kick_streamer_t::parse_channel_response(const streamer_channel_t& channel, std::string_view body) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return make_error_status(channel, "Некорректный ответ Kick");
    }

    streamer_status_t st;
    st.m_streamer_id = channel.m_id;
    if (const auto user = root.find("user"); user != root.end() && user->is_object()) {
        st.m_display_name = clean_chat_text(json_string(*user, "username"), 80);
    }
    if (st.m_display_name.empty()) {
        st.m_display_name = clean_chat_text(json_string(root, "slug"), 80);
    }

    const auto live_it = root.find("livestream");
    if (live_it == root.end() || live_it->is_null() || !live_it->is_object()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }
    if (const auto is_live_it = live_it->find("is_live");
        is_live_it != live_it->end() && is_live_it->is_boolean() && !is_live_it->get<bool>()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }

    st.m_state = streamer_check_state_t::live;
    st.m_title = clean_chat_text(json_string(*live_it, "session_title"), 240);
    st.m_viewers = read_nonneg_int(*live_it, "viewer_count");
    st.m_watch_url = channel.m_locator;
    return st;
}

void kick_streamer_t::check_batch(std::vector<streamer_channel_t> channels, const streamer_check_context_t& ctx,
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
                fetch(idx, false);
            }
        }

        void fetch(size_t idx, bool fallback_v1) {
            if (m_cancel.cancelled()) {
                return;
            }
            const auto& ch = m_channels[idx];
            net::http_request_t req;
            req.m_url = std::format("https://kick.com/api/{}/channels/{}", fallback_v1 ? "v1" : "v2",
                                    str::to_lower(ch.m_channel));
            req.m_https_only = true;
            req.m_proxy = m_ctx.m_proxy;
            req.m_timeout = std::chrono::seconds(15);
            req.m_max_body = k_max_api_bytes;
            req.m_headers = {
                {"User-Agent", std::string(chat_user_agent())},
                {"Accept", "application/json"},
            };

            auto self = shared_from_this();
            m_ctx.m_http->get_async(std::move(req), m_cancel,
                                    [self, idx, fallback_v1](result_t<net::http_response_t> res) {
                self->on_item(idx, fallback_v1, std::move(res));
            });
        }

        void on_item(size_t idx, bool fallback_v1, result_t<net::http_response_t> res) {
            if (!res && res.error().m_code == errc_t::cancelled) {
                return;
            }
            const auto& ch = m_channels[idx];
            if (res && res->m_status == 200) {
                auto parsed = parse_channel_response(ch, res->m_body);
                if (parsed.m_state != streamer_check_state_t::error) {
                    m_results[idx] = std::move(parsed);
                    finish_one();
                    return;
                }
            }
            if (!fallback_v1 && (!res || res->m_status != 404)) {
                fetch(idx, true);
                return;
            }
            if (!res) {
                log::warn(k_log, "kick channel api failed for {}: {}", ch.m_channel, res.error().m_message);
                m_results[idx] = make_error_status(ch, "Нет ответа от Kick");
            } else if (res->m_status == 404) {
                streamer_status_t st;
                st.m_streamer_id = ch.m_id;
                st.m_state = streamer_check_state_t::offline;
                m_results[idx] = std::move(st);
            } else {
                log::warn(k_log, "kick channel api HTTP {} for {}", res->m_status, ch.m_channel);
                m_results[idx] = make_error_status(ch, "Нет ответа от Kick");
            }
            finish_one();
        }

        void finish_one() {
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
