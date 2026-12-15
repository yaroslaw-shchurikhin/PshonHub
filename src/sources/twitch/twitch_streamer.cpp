#include "sources/twitch/twitch_streamer.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/http_client.hpp"
#include "sources/chat_common.hpp"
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

constexpr std::string_view k_log = "twitch_streamer";
constexpr std::string_view k_gql_url = "https://gql.twitch.tv/gql";
constexpr std::string_view k_gql_client_id = "kimne78kx3ncx6brgo4mv6wki5h1ko";
constexpr size_t k_batch_limit = 25;
constexpr size_t k_max_gql_bytes = 2 * 1024 * 1024;
constexpr std::string_view k_gql_query =
    "query($login:String!){user(login:$login){displayName stream{id title viewersCount}}}";

bool channel_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool valid_login(std::string_view s) {
    return !s.empty() && s.size() <= 64 && std::ranges::all_of(s, channel_char);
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

std::optional<std::string> extract_login(std::string_view input, std::string* raw_name = nullptr) {
    const std::string normalized = normalize_input_url(input);
    if (normalized.empty()) {
        return std::nullopt;
    }
    const auto url = str::parse_url(normalized);
    if (!url || (url->m_scheme != "https" && url->m_scheme != "http")) {
        return std::nullopt;
    }
    const std::string host = str::to_lower(url->m_host);
    if (host != "twitch.tv" && host != "www.twitch.tv" && host != "m.twitch.tv") {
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
    // Если после имени канала идёт /videos, /clip и т.п. — это ролик/клип, а не канал.
    if (parts.size() > 1) {
        return std::nullopt;
    }
    const std::string lower = str::to_lower(parts[0]);
    static constexpr std::string_view k_reserved[] = {
        "directory", "settings", "search", "p", "downloads", "jobs", "videos", "clip", "clips", "subs", "wallet",
    };
    if (std::ranges::find(k_reserved, lower) != std::end(k_reserved) || !valid_login(parts[0])) {
        return std::nullopt;
    }
    if (raw_name) {
        *raw_name = std::string(parts[0]);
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

streamer_status_t status_from_gql_entry(const streamer_channel_t& ch, const json& entry) {
    streamer_status_t st;
    st.m_streamer_id = ch.m_id;
    if (!entry.is_object()) {
        st.m_state = streamer_check_state_t::error;
        st.m_error = "Некорректный ответ Twitch";
        return st;
    }
    if (entry.contains("errors") && !entry.contains("data")) {
        st.m_state = streamer_check_state_t::error;
        st.m_error = "Ошибка Twitch API";
        return st;
    }
    const auto data_it = entry.find("data");
    if (data_it == entry.end() || !data_it->is_object()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }
    const auto user_it = data_it->find("user");
    if (user_it == data_it->end() || user_it->is_null() || !user_it->is_object()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }
    st.m_display_name = clean_chat_text(json_string(*user_it, "displayName"), 80);
    const auto stream_it = user_it->find("stream");
    if (stream_it == user_it->end() || stream_it->is_null() || !stream_it->is_object()) {
        st.m_state = streamer_check_state_t::offline;
        return st;
    }
    st.m_state = streamer_check_state_t::live;
    st.m_title = clean_chat_text(json_string(*stream_it, "title"), 240);
    st.m_viewers = read_nonneg_int(*stream_it, "viewersCount");
    st.m_watch_url = ch.m_locator;
    return st;
}

} // namespace

std::optional<parsed_channel_t> twitch_streamer_t::parse_channel(std::string_view input) const {
    std::string raw_name;
    const auto login = extract_login(input, &raw_name);
    if (!login) {
        return std::nullopt;
    }
    parsed_channel_t out;
    out.m_platform = "twitch";
    out.m_channel = *login;
    out.m_locator = std::format("https://www.twitch.tv/{}", *login);
    out.m_name = raw_name.empty() ? *login : raw_name;
    return out;
}

bool twitch_streamer_t::matches_queue_item(const streamer_channel_t& channel, const streamer_status_t&,
                                           const media_item_t& item) const {
    if (const auto login = extract_login(item.m_locator)) {
        return *login == str::to_lower(channel.m_channel);
    }
    return false;
}

std::vector<streamer_status_t> twitch_streamer_t::parse_gql_response(
    const std::vector<streamer_channel_t>& channels, std::string_view body) {
    std::vector<streamer_status_t> out;
    out.reserve(channels.size());
    const json parsed = json::parse(body, nullptr, false);
    if (parsed.is_discarded()) {
        for (const auto& ch : channels) {
            out.push_back(make_error_status(ch, "Некорректный ответ Twitch"));
        }
        return out;
    }
    if (parsed.is_array()) {
        for (size_t i = 0; i < channels.size(); ++i) {
            if (i < parsed.size()) {
                out.push_back(status_from_gql_entry(channels[i], parsed[i]));
            } else {
                out.push_back(make_error_status(channels[i], "Неполный ответ Twitch"));
            }
        }
        return out;
    }
    if (parsed.is_object() && channels.size() == 1) {
        out.push_back(status_from_gql_entry(channels.front(), parsed));
        return out;
    }
    for (const auto& ch : channels) {
        out.push_back(make_error_status(ch, "Некорректный ответ Twitch"));
    }
    return out;
}

void twitch_streamer_t::check_batch(std::vector<streamer_channel_t> channels, const streamer_check_context_t& ctx,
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

    struct state_t {
        std::vector<streamer_channel_t> m_channels;
        std::vector<streamer_status_t> m_results;
        size_t m_pending = 0;
        std::function<void(std::vector<streamer_status_t>)> m_on_done;
    };

    auto st = std::make_shared<state_t>();
    st->m_channels = std::move(channels);
    st->m_results.resize(st->m_channels.size());
    st->m_on_done = std::move(on_done);

    const size_t total = st->m_channels.size();
    const size_t chunks = (total + k_batch_limit - 1) / k_batch_limit;
    st->m_pending = chunks;

    for (size_t chunk = 0; chunk < chunks; ++chunk) {
        const size_t begin = chunk * k_batch_limit;
        const size_t end = std::min(total, begin + k_batch_limit);
        std::vector<streamer_channel_t> slice(st->m_channels.begin() + static_cast<std::ptrdiff_t>(begin),
                                              st->m_channels.begin() + static_cast<std::ptrdiff_t>(end));

        json payload = json::array();
        for (const auto& ch : slice) {
            payload.push_back({
                {"query", std::string(k_gql_query)},
                {"variables", {{"login", str::to_lower(ch.m_channel)}}},
            });
        }

        net::http_request_t req;
        req.m_method = "POST";
        req.m_url = std::string(k_gql_url);
        req.m_content_type = "application/json";
        req.m_body = payload.dump();
        req.m_https_only = true;
        req.m_proxy = ctx.m_proxy;
        req.m_timeout = std::chrono::seconds(15);
        req.m_max_body = k_max_gql_bytes;
        req.m_headers = {
            {"Client-ID", std::string(k_gql_client_id)},
            {"User-Agent", std::string(chat_user_agent())},
            {"Accept", "application/json"},
        };

        ctx.m_http->get_async(std::move(req), cancel,
                              [st, begin, slice = std::move(slice)](result_t<net::http_response_t> res) {
            std::vector<streamer_status_t> chunk_res;
            if (!res) {
                if (res.error().m_code == errc_t::cancelled) {
                    return;
                }
                log::warn(k_log, "twitch gql failed: {}", res.error().m_message);
                chunk_res.reserve(slice.size());
                for (const auto& ch : slice) {
                    chunk_res.push_back(make_error_status(ch, "Нет ответа от Twitch"));
                }
            } else if (res->m_status != 200) {
                log::warn(k_log, "twitch gql HTTP {}", res->m_status);
                chunk_res.reserve(slice.size());
                for (const auto& ch : slice) {
                    chunk_res.push_back(make_error_status(ch, std::format("Twitch: HTTP {}", res->m_status)));
                }
            } else {
                chunk_res = parse_gql_response(slice, res->m_body);
            }

            for (size_t i = 0; i < chunk_res.size(); ++i) {
                st->m_results[begin + i] = std::move(chunk_res[i]);
            }
            if (--st->m_pending == 0 && st->m_on_done) {
                auto cb = std::move(st->m_on_done);
                cb(std::move(st->m_results));
            }
        });
    }
}

} // namespace ph::sources
