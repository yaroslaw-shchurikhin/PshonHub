#include "sources/kick/kick_chat.hpp"

#include "core/cancel.hpp"
#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/http_client.hpp"
#include "net/ws_client.hpp"
#include "sources/chat_common.hpp"
#include "sources/ytdlp_formats.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <utility>
#include <vector>

namespace ph::sources {

namespace asio = boost::asio;
using nlohmann::json;

namespace {

constexpr std::string_view k_log = "kick_chat";
// Публичный ключ приложения Pusher на сайте Kick (может смениться при обновлении клиента Kick).
constexpr std::string_view k_pusher_ws_url =
    "wss://ws-us2.pusher.com/app/32cbd69e4b950bf97679?protocol=7&client=js&version=8.4.0&flash=false";
constexpr int k_max_reconnect_attempts = 6;
constexpr size_t k_max_api_bytes = 4 * 1024 * 1024;

bool slug_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

std::string json_id_string(const json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return {};
    }
    if (it->is_string()) {
        return it->get<std::string>();
    }
    if (it->is_number_integer()) {
        return std::to_string(it->get<int64_t>());
    }
    if (it->is_number_unsigned()) {
        return std::to_string(it->get<uint64_t>());
    }
    return {};
}

std::string replace_kick_emotes(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (text.substr(i).starts_with("[emote:")) {
            const size_t colon = text.find(':', i + 7);
            const size_t close = colon == std::string_view::npos ? std::string_view::npos : text.find(']', colon + 1);
            if (colon != std::string_view::npos && close != std::string_view::npos) {
                const std::string_view id = text.substr(i + 7, colon - (i + 7));
                const std::string_view name = text.substr(colon + 1, close - (colon + 1));
                if (!id.empty() && !name.empty() && name.find('[') == std::string_view::npos) {
                    out.append(name);
                    i = close + 1;
                    continue;
                }
            }
        }
        out.push_back(text[i++]);
    }
    return out;
}

std::vector<media::chat_badge_t> parse_kick_badges(const json& identity) {
    std::vector<media::chat_badge_t> out;
    const auto badges = identity.find("badges");
    if (badges == identity.end() || !badges->is_array()) {
        return out;
    }
    const auto push_unique = [&](media::chat_badge_t b) {
        if (std::ranges::find(out, b) == out.end()) {
            out.push_back(b);
        }
    };
    for (const auto& entry : *badges) {
        if (!entry.is_object()) {
            continue;
        }
        const std::string type = str::to_lower(json_string(entry, "type"));
        if (type == "broadcaster") {
            push_unique(media::chat_badge_t::broadcaster);
        } else if (type == "moderator") {
            push_unique(media::chat_badge_t::moderator);
        } else if (type == "vip") {
            push_unique(media::chat_badge_t::vip);
        } else if (type == "subscriber") {
            push_unique(media::chat_badge_t::subscriber);
        } else if (type == "founder" || type == "og") {
            push_unique(media::chat_badge_t::founder);
        } else if (type == "verified") {
            push_unique(media::chat_badge_t::verified);
        }
    }
    return out;
}

class kick_session_t final : public media::chat_session_t {
public:
    struct impl_t : std::enable_shared_from_this<impl_t> {
        asio::io_context& m_io;
        net::http_client_t& m_http;
        std::string m_slug;
        std::optional<net::socks_proxy_t> m_proxy;
        media::chat_events_t m_events;
        std::unique_ptr<net::ws_client_t> m_ws;
        asio::steady_timer m_timer;
        cancel_source_t m_cancel;
        bool m_closed = false;
        bool m_connected = false;
        bool m_permanent_error = false;
        int64_t m_chatroom_id = 0;
        int m_attempt = 0;

        impl_t(asio::io_context& io, net::http_client_t& http, std::string slug,
               std::optional<net::socks_proxy_t> proxy, media::chat_events_t events)
            : m_io(io), m_http(http), m_slug(std::move(slug)), m_proxy(std::move(proxy)), m_events(std::move(events)),
              m_timer(io) {}

        void start() {
            emit_state(media::chat_state_t::connecting, "Подключение к чату Kick…");
            fetch_channel(false);
        }

        void close() {
            if (m_closed) {
                return;
            }
            m_closed = true;
            m_cancel.cancel();
            m_timer.cancel();
            if (m_ws) {
                m_ws->close();
            }
        }

    private:
        void emit_state(media::chat_state_t state, std::string text) {
            if (!m_closed && m_events.m_on_state) {
                m_events.m_on_state(state, std::move(text));
            }
        }

        void fetch_channel(bool fallback_v1) {
            if (m_closed) {
                return;
            }
            net::http_request_t req;
            req.m_url = std::format("https://kick.com/api/{}/channels/{}", fallback_v1 ? "v1" : "v2", m_slug);
            req.m_https_only = true;
            req.m_proxy = m_proxy;
            req.m_timeout = std::chrono::seconds(15);
            req.m_max_body = k_max_api_bytes;
            req.m_headers = {
                {"User-Agent", std::string(chat_user_agent())},
                {"Accept", "application/json"},
            };

            std::weak_ptr<impl_t> weak = shared_from_this();
            m_http.get_async(std::move(req), m_cancel.token(), [weak, fallback_v1](result_t<net::http_response_t> res) {
                if (auto self = weak.lock()) {
                    self->on_channel(fallback_v1, std::move(res));
                }
            });
        }

        void on_channel(bool fallback_v1, result_t<net::http_response_t> res) {
            if (m_closed) {
                return;
            }
            if (!res && res.error().m_code == errc_t::cancelled) {
                return;
            }
            std::optional<int64_t> chatroom;
            if (res && res->m_status == 200) {
                chatroom = kick_chat_t::parse_chatroom_id(res->m_body);
            } else {
                log::warn(k_log, "kick channel api v{} failed for {}: {}", fallback_v1 ? 1 : 2, m_slug,
                          res ? std::format("HTTP {}", res->m_status) : res.error().m_message);
            }
            if (!chatroom) {
                if (!fallback_v1) {
                    fetch_channel(true);
                    return;
                }
                emit_state(media::chat_state_t::failed,
                           "Kick не отдал данные канала: сайт закрыт от программ (Cloudflare). Видео при этом идёт.");
                return;
            }
            m_chatroom_id = *chatroom;
            connect_ws();
        }

        void connect_ws() {
            if (m_closed) {
                return;
            }
            if (!m_ws) {
                std::weak_ptr<impl_t> weak = shared_from_this();
                net::ws_client_t::callbacks_t cb;
                cb.m_on_message = [weak](std::string text) {
                    if (auto self = weak.lock()) {
                        self->on_message(text);
                    }
                };
                cb.m_on_close = [weak](std::string reason) {
                    if (auto self = weak.lock()) {
                        self->on_close(reason);
                    }
                };
                m_ws = std::make_unique<net::ws_client_t>(m_io, std::move(cb));
            }
            m_ws->connect(std::string(k_pusher_ws_url), m_proxy);
        }

        void on_message(std::string_view text) {
            if (m_closed) {
                return;
            }
            const auto ev = kick_chat_t::parse_pusher_event(text);
            if (!ev) {
                return;
            }
            if (std::holds_alternative<kick_connected_t>(*ev)) {
                if (m_ws) {
                    const json sub = {
                        {"event", "pusher:subscribe"},
                        {"data", {{"auth", ""}, {"channel", std::format("chatrooms.{}.v2", m_chatroom_id)}}},
                    };
                    m_ws->send(sub.dump());
                }
            } else if (std::holds_alternative<kick_subscribed_t>(*ev)) {
                m_attempt = 0;
                if (!m_connected) {
                    m_connected = true;
                    emit_state(media::chat_state_t::connected, {});
                }
            } else if (std::holds_alternative<kick_ping_t>(*ev)) {
                if (m_ws) {
                    m_ws->send(R"({"event":"pusher:pong","data":{}})");
                }
            } else if (const auto* msg = std::get_if<kick_message_t>(&*ev)) {
                if (m_events.m_on_messages) {
                    m_events.m_on_messages({msg->m_message});
                }
            } else if (const auto* del = std::get_if<kick_deleted_t>(&*ev)) {
                if (m_events.m_on_deleted) {
                    m_events.m_on_deleted({del->m_id});
                }
            } else if (const auto* clr = std::get_if<kick_author_cleared_t>(&*ev)) {
                if (m_events.m_on_author_cleared) {
                    m_events.m_on_author_cleared(clr->m_author_id);
                }
            } else if (const auto* err = std::get_if<kick_error_t>(&*ev)) {
                log::warn(k_log, "kick pusher error {}: {}", err->m_code, err->m_message);
                if (err->m_code >= 4000 && err->m_code < 4100) {
                    m_permanent_error = true;
                    m_connected = false;
                    emit_state(media::chat_state_t::failed,
                               "Чат Kick недоступен: ключ Pusher устарел или площадка сменила протокол. Видео при этом идёт.");
                    close();
                }
            }
        }

        void on_close(const std::string& reason) {
            if (m_closed || m_permanent_error) {
                return;
            }
            ++m_attempt;
            if (m_attempt > k_max_reconnect_attempts) {
                m_connected = false;
                emit_state(media::chat_state_t::failed, std::format("Не удалось подключиться к чату Kick: {}", reason));
                return;
            }
            m_connected = false;
            emit_state(media::chat_state_t::connecting, "Переподключение…");
            const int64_t delay_ms = chat_backoff_ms(m_attempt - 1);
            m_timer.expires_after(std::chrono::milliseconds(delay_ms));
            std::weak_ptr<impl_t> weak = shared_from_this();
            m_timer.async_wait([weak](const boost::system::error_code& ec) {
                if (ec) {
                    return;
                }
                if (auto self = weak.lock()) {
                    self->connect_ws();
                }
            });
        }
    };

    explicit kick_session_t(std::shared_ptr<impl_t> impl) : m_impl(std::move(impl)) {
        asio::post(m_impl->m_io, [impl = m_impl] { impl->start(); });
    }

    ~kick_session_t() override { close(); }

    void close() override {
        if (!m_impl) {
            return;
        }
        auto impl = std::move(m_impl);
        asio::post(impl->m_io, [impl] { impl->close(); });
    }

private:
    std::shared_ptr<impl_t> m_impl;
};

} // namespace

std::optional<std::string> kick_chat_t::channel_slug(std::string_view locator) {
    const auto url = str::parse_url(locator);
    if (!url || url->m_scheme != "https") {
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
    if (const size_t h = path.find('#'); h != std::string_view::npos) {
        path = path.substr(0, h);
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
        "video", "videos", "categories", "category", "search", "following", "clips", "browse",
    };
    if (std::ranges::find(k_reserved, lower) != std::end(k_reserved)) {
        return std::nullopt;
    }
    return lower;
}

std::optional<int64_t> kick_chat_t::parse_chatroom_id(std::string_view body) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::nullopt;
    }
    const auto cr = root.find("chatroom");
    if (cr == root.end() || !cr->is_object()) {
        return std::nullopt;
    }
    const auto id_it = cr->find("id");
    int64_t id = 0;
    if (id_it != cr->end()) {
        if (id_it->is_number_integer()) {
            id = id_it->get<int64_t>();
        } else if (id_it->is_number_unsigned()) {
            id = static_cast<int64_t>(id_it->get<uint64_t>());
        }
    }
    if (id <= 0) {
        return std::nullopt;
    }
    return id;
}

std::optional<kick_event_t> kick_chat_t::parse_pusher_event(std::string_view text) {
    const json root = json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::nullopt;
    }
    const std::string event = json_string(root, "event");
    if (event.empty()) {
        return std::nullopt;
    }
    if (event == "pusher:connection_established") {
        return kick_connected_t{};
    }
    if (event == "pusher_internal:subscription_succeeded") {
        return kick_subscribed_t{};
    }
    if (event == "pusher:ping") {
        return kick_ping_t{};
    }

    json payload;
    const auto data_it = root.find("data");
    if (data_it != root.end()) {
        if (data_it->is_string()) {
            payload = json::parse(data_it->get<std::string>(), nullptr, false);
        } else if (data_it->is_object()) {
            payload = *data_it;
        }
    }
    if (payload.is_discarded() || !payload.is_object()) {
        if (event.starts_with("pusher")) {
            return kick_ignored_t{};
        }
        return std::nullopt;
    }

    if (event == "pusher:error") {
        kick_error_t err;
        if (const auto c = payload.find("code"); c != payload.end()) {
            if (c->is_number_integer()) {
                err.m_code = static_cast<int>(c->get<int64_t>());
            } else if (c->is_number_unsigned()) {
                err.m_code = static_cast<int>(c->get<uint64_t>());
            }
        }
        err.m_message = json_string(payload, "message");
        return err;
    }
    if (event == "App\\Events\\ChatMessageEvent") {
        const auto sender = payload.find("sender");
        if (sender == payload.end() || !sender->is_object()) {
            return std::nullopt;
        }
        media::chat_message_t msg;
        msg.m_id = json_id_string(payload, "id");
        msg.m_author = clean_chat_text(json_string(*sender, "username"), k_chat_max_author_bytes);
        msg.m_author_id = json_id_string(*sender, "id");
        if (const auto identity = sender->find("identity"); identity != sender->end() && identity->is_object()) {
            msg.m_color = parse_hex_color(json_string(*identity, "color"));
            msg.m_badges = parse_kick_badges(*identity);
        }
        msg.m_text = clean_chat_text(replace_kick_emotes(json_string(payload, "content")), k_chat_max_text_bytes);
        if (msg.m_author.empty() || msg.m_text.empty()) {
            return std::nullopt;
        }
        return kick_message_t{std::move(msg)};
    }
    if (event == "App\\Events\\MessageDeletedEvent") {
        const auto m = payload.find("message");
        if (m != payload.end() && m->is_object()) {
            const std::string id = json_id_string(*m, "id");
            if (!id.empty()) {
                return kick_deleted_t{id};
            }
        }
        return kick_ignored_t{};
    }
    if (event == "App\\Events\\UserBannedEvent") {
        const auto u = payload.find("user");
        if (u != payload.end() && u->is_object()) {
            const std::string id = json_id_string(*u, "id");
            if (!id.empty()) {
                return kick_author_cleared_t{id};
            }
        }
        return kick_ignored_t{};
    }
    return kick_ignored_t{};
}

bool kick_chat_t::supports(const media_item_t& item) const {
    return channel_slug(item.m_locator).has_value();
}

std::unique_ptr<media::chat_session_t> kick_chat_t::open(const media_item_t& item, const media::chat_context_t& ctx,
                                                         media::chat_events_t events) {
    if (!ctx.m_io || !ctx.m_http) {
        return nullptr;
    }
    const auto slug = channel_slug(item.m_locator);
    if (!slug) {
        return nullptr;
    }
    auto impl = std::make_shared<kick_session_t::impl_t>(*ctx.m_io, *ctx.m_http, *slug, ctx.m_proxy, std::move(events));
    return std::make_unique<kick_session_t>(std::move(impl));
}

} // namespace ph::sources
