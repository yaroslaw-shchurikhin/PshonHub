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
#include <array>
#include <chrono>
#include <format>
#include <limits>
#include <random>
#include <utility>
#include <vector>

namespace ph::sources {

namespace asio = boost::asio;
using nlohmann::json;

namespace {

constexpr std::string_view k_log = "kick_chat";
constexpr int k_max_reconnect_attempts = 6;
constexpr size_t k_max_api_bytes = 4 * 1024 * 1024;
constexpr size_t k_max_realtime_api_bytes = 256 * 1024;

bool slug_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

std::string make_uuid_v4() {
    std::random_device rd;
    std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()));
    std::array<uint8_t, 16> bytes{};
    for (size_t i = 0; i < bytes.size(); i += 8) {
        const uint64_t v = rng();
        for (size_t j = 0; j < 8; ++j) {
            bytes[i + j] = static_cast<uint8_t>((v >> (j * 8)) & 0xFFu);
        }
    }
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);
    return std::format(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9], bytes[10],
        bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

int64_t json_positive_int64(const json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return 0;
    }
    int64_t value = 0;
    if (it->is_number_integer()) {
        value = it->get<int64_t>();
    } else if (it->is_number_unsigned()) {
        const uint64_t raw = it->get<uint64_t>();
        if (raw <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            value = static_cast<int64_t>(raw);
        }
    }
    return value > 0 ? value : 0;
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

json parse_event_data(const json& root) {
    const auto data_it = root.find("data");
    if (data_it == root.end()) {
        return json();
    }
    if (data_it->is_string()) {
        return json::parse(data_it->get<std::string>(), nullptr, false);
    }
    if (data_it->is_object()) {
        return *data_it;
    }
    return json();
}

std::optional<kick_event_t> parse_kick_app_event(std::string_view event, const json& payload) {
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

std::optional<kick_event_t> parse_kick_app_event(const json& root) {
    const std::string event = json_string(root, "event");
    if (event.empty()) {
        return std::nullopt;
    }
    const json payload = parse_event_data(root);
    if (payload.is_discarded() || !payload.is_object()) {
        return std::nullopt;
    }
    return parse_kick_app_event(event, payload);
}

class kick_session_t final : public media::chat_session_t {
public:
    struct impl_t : std::enable_shared_from_this<impl_t> {
        asio::io_context& m_io;
        net::http_client_t& m_http;
        std::string m_slug;
        std::string m_client_id;
        std::optional<net::socks_proxy_t> m_proxy;
        media::chat_events_t m_events;
        std::unique_ptr<net::ws_client_t> m_ws;
        asio::steady_timer m_timer;
        asio::steady_timer m_refresh_timer;
        cancel_source_t m_cancel;
        bool m_closed = false;
        bool m_connected = false;
        bool m_permanent_error = false;
        int64_t m_channel_id = 0;
        int64_t m_chatroom_id = 0;
        kick_transport_t m_transport = kick_transport_t::centrifugo;
        std::string m_ws_url;
        std::string m_token;
        uint64_t m_cmd_id = 0;
        int m_attempt = 0;

        impl_t(asio::io_context& io, net::http_client_t& http, std::string slug,
               std::optional<net::socks_proxy_t> proxy, media::chat_events_t events)
            : m_io(io), m_http(http), m_slug(std::move(slug)), m_proxy(std::move(proxy)), m_events(std::move(events)),
              m_timer(io), m_refresh_timer(io) {}

        void start() {
            m_client_id = make_uuid_v4();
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
            m_refresh_timer.cancel();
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
            std::optional<kick_channel_info_t> info;
            if (res && res->m_status == 200) {
                info = kick_chat_t::parse_channel_info(res->m_body);
            } else {
                log::warn(k_log, "kick channel api v{} failed for {}: {}", fallback_v1 ? 1 : 2, m_slug,
                          res ? std::format("HTTP {}", res->m_status) : res.error().m_message);
            }
            if (!info) {
                if (!fallback_v1) {
                    fetch_channel(true);
                    return;
                }
                emit_state(media::chat_state_t::failed,
                           "Kick не отдал данные канала: сайт закрыт от программ (Cloudflare). Видео при этом идёт.");
                return;
            }
            m_channel_id = info->m_channel_id;
            m_chatroom_id = info->m_chatroom_id;
            fetch_connection();
        }

        void fetch_connection() {
            if (m_closed || m_permanent_error) {
                return;
            }
            const json body = {
                {"client", {{"id", m_client_id}, {"type", "web"}}},
                {"capabilities",
                 {{"accepted_providers", json::array({{{"provider", "centrifugo"}}, {{"provider", "pusher"}}})}}},
            };
            net::http_request_t req;
            req.m_method = "POST";
            req.m_url = std::format("https://web.kick.com/api/v1/realtime/channels/{}/chat/connection", m_channel_id);
            req.m_body = body.dump();
            req.m_content_type = "application/json";
            req.m_https_only = true;
            req.m_proxy = m_proxy;
            req.m_timeout = std::chrono::seconds(15);
            req.m_max_body = k_max_realtime_api_bytes;
            req.m_headers = {
                {"User-Agent", std::string(chat_user_agent())},
                {"Accept", "application/json"},
            };

            std::weak_ptr<impl_t> weak = shared_from_this();
            m_http.get_async(std::move(req), m_cancel.token(), [weak](result_t<net::http_response_t> res) {
                if (auto self = weak.lock()) {
                    self->on_connection(std::move(res));
                }
            });
        }

        void on_connection(result_t<net::http_response_t> res) {
            if (m_closed || m_permanent_error) {
                return;
            }
            if (!res && res.error().m_code == errc_t::cancelled) {
                return;
            }
            std::optional<kick_realtime_connection_t> conn;
            if (res && res->m_status == 200) {
                conn = kick_chat_t::parse_realtime_connection(res->m_body);
            } else {
                log::warn(k_log, "kick realtime connection api failed for {}: {}", m_slug,
                          res ? std::format("HTTP {}", res->m_status) : res.error().m_message);
            }
            if (!conn) {
                if (m_attempt > 0) {
                    schedule_reconnect("не удалось получить параметры подключения");
                    return;
                }
                emit_state(media::chat_state_t::failed,
                           "Kick не отдал параметры подключения к чату. Видео при этом идёт.");
                return;
            }
            m_transport = conn->m_transport;
            m_ws_url = std::move(conn->m_ws_url);
            if (m_transport == kick_transport_t::centrifugo) {
                fetch_auth_token(false);
            } else {
                connect_ws();
            }
        }

        void fetch_auth_token(bool refresh) {
            if (m_closed || m_permanent_error) {
                return;
            }
            const json body = {{"client_id", m_client_id}};
            net::http_request_t req;
            req.m_method = "POST";
            req.m_url = "https://web.kick.com/api/v1/realtime/auth/connection";
            req.m_body = body.dump();
            req.m_content_type = "application/json";
            req.m_https_only = true;
            req.m_proxy = m_proxy;
            req.m_timeout = std::chrono::seconds(15);
            req.m_max_body = k_max_realtime_api_bytes;
            req.m_headers = {
                {"User-Agent", std::string(chat_user_agent())},
                {"Accept", "application/json"},
            };

            std::weak_ptr<impl_t> weak = shared_from_this();
            m_http.get_async(std::move(req), m_cancel.token(), [weak, refresh](result_t<net::http_response_t> res) {
                if (auto self = weak.lock()) {
                    self->on_auth_token(refresh, std::move(res));
                }
            });
        }

        void on_auth_token(bool refresh, result_t<net::http_response_t> res) {
            if (m_closed || m_permanent_error) {
                return;
            }
            if (!res && res.error().m_code == errc_t::cancelled) {
                return;
            }
            std::optional<std::string> token;
            if (res && res->m_status == 200) {
                token = kick_chat_t::parse_realtime_token(res->m_body);
            } else {
                log::warn(k_log, "kick realtime auth api failed for {}: {}", m_slug,
                          res ? std::format("HTTP {}", res->m_status) : res.error().m_message);
            }
            if (!token) {
                if (refresh) {
                    // Если обновить токен заранее не удалось, сервер сам закроет сокет по TTL, и сессия переподключится.
                    return;
                }
                if (m_attempt > 0) {
                    schedule_reconnect("не удалось получить токен чата");
                    return;
                }
                emit_state(media::chat_state_t::failed, "Не удалось получить токен чата Kick. Видео при этом идёт.");
                return;
            }
            m_token = std::move(*token);
            if (refresh) {
                if (m_ws && m_connected) {
                    const json frame = {
                        {"refresh", {{"token", m_token}}},
                        {"id", ++m_cmd_id},
                    };
                    m_ws->send(frame.dump());
                } else {
                    connect_ws();
                }
                return;
            }
            connect_ws();
        }

        void connect_ws() {
            if (m_closed || m_permanent_error) {
                return;
            }
            if (!m_ws) {
                std::weak_ptr<impl_t> weak = shared_from_this();
                net::ws_client_t::callbacks_t cb;
                cb.m_on_open = [weak]() {
                    if (auto self = weak.lock()) {
                        self->on_open();
                    }
                };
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
            m_ws->connect(m_ws_url, m_proxy);
        }

        void on_open() {
            if (m_closed || m_permanent_error) {
                return;
            }
            if (m_transport == kick_transport_t::centrifugo && m_ws) {
                m_cmd_id = 0;
                const json frame = {
                    {"connect", {{"token", m_token}}},
                    {"id", ++m_cmd_id},
                };
                m_ws->send(frame.dump());
            }
        }

        void schedule_refresh(int64_t ttl_s) {
            if (m_closed || m_permanent_error || ttl_s <= 0) {
                return;
            }
            const int64_t delay_s = std::clamp<int64_t>(ttl_s - 60, 30, 86400);
            m_refresh_timer.expires_after(std::chrono::seconds(delay_s));
            std::weak_ptr<impl_t> weak = shared_from_this();
            m_refresh_timer.async_wait([weak](const boost::system::error_code& ec) {
                if (ec) {
                    return;
                }
                if (auto self = weak.lock()) {
                    if (!self->m_closed && !self->m_permanent_error) {
                        self->fetch_auth_token(true);
                    }
                }
            });
        }

        void on_message(std::string_view text) {
            if (m_closed || m_permanent_error) {
                return;
            }
            if (m_transport == kick_transport_t::centrifugo) {
                for (const auto& ev : kick_chat_t::parse_centrifugo_frames(text)) {
                    handle_event(ev);
                    if (m_closed || m_permanent_error) {
                        break;
                    }
                }
                return;
            }
            if (const auto ev = kick_chat_t::parse_pusher_event(text)) {
                handle_event(*ev);
            }
        }

        void handle_event(const kick_event_t& ev) {
            if (const auto* conn = std::get_if<kick_connected_t>(&ev)) {
                if (m_transport == kick_transport_t::centrifugo) {
                    schedule_refresh(conn->m_ttl_s);
                    if (m_ws) {
                        const json sub = {
                            {"subscribe", {{"channel", std::format("chatrooms.{}.v2", m_chatroom_id)}}},
                            {"id", ++m_cmd_id},
                        };
                        m_ws->send(sub.dump());
                    }
                } else if (m_ws) {
                    const json sub = {
                        {"event", "pusher:subscribe"},
                        {"data", {{"auth", ""}, {"channel", std::format("chatrooms.{}.v2", m_chatroom_id)}}},
                    };
                    m_ws->send(sub.dump());
                }
            } else if (std::holds_alternative<kick_subscribed_t>(ev)) {
                m_attempt = 0;
                if (!m_connected) {
                    m_connected = true;
                    emit_state(media::chat_state_t::connected, {});
                }
            } else if (const auto* ref = std::get_if<kick_refreshed_t>(&ev)) {
                schedule_refresh(ref->m_ttl_s);
            } else if (std::holds_alternative<kick_ping_t>(ev)) {
                if (m_ws) {
                    m_ws->send(m_transport == kick_transport_t::centrifugo ? "{}" : R"({"event":"pusher:pong","data":{}})");
                }
            } else if (const auto* msg = std::get_if<kick_message_t>(&ev)) {
                if (m_events.m_on_messages) {
                    m_events.m_on_messages({msg->m_message});
                }
            } else if (const auto* del = std::get_if<kick_deleted_t>(&ev)) {
                if (m_events.m_on_deleted) {
                    m_events.m_on_deleted({del->m_id});
                }
            } else if (const auto* clr = std::get_if<kick_author_cleared_t>(&ev)) {
                if (m_events.m_on_author_cleared) {
                    m_events.m_on_author_cleared(clr->m_author_id);
                }
            } else if (const auto* disc = std::get_if<kick_disconnect_t>(&ev)) {
                log::warn(k_log, "kick centrifugo disconnect {}: {}", disc->m_code, disc->m_reason);
                if (!disc->m_reconnect && disc->m_code != 3501) {
                    m_permanent_error = true;
                    m_connected = false;
                    emit_state(media::chat_state_t::failed,
                               "Чат Kick отключил соединение. Видео при этом идёт.");
                    close();
                } else {
                    // ws_client_t::close() подавляет on_close, поэтому переподключение запускаем явно.
                    m_refresh_timer.cancel();
                    if (m_ws) {
                        m_ws->close();
                    }
                    schedule_reconnect(disc->m_reason.empty() ? "disconnect" : disc->m_reason);
                }
            } else if (const auto* err = std::get_if<kick_error_t>(&ev)) {
                if (m_transport == kick_transport_t::pusher) {
                    log::warn(k_log, "kick pusher error {}: {}", err->m_code, err->m_message);
                    if (err->m_code >= 4000 && err->m_code < 4100) {
                        m_permanent_error = true;
                        m_connected = false;
                        emit_state(media::chat_state_t::failed,
                                   "Чат Kick недоступен: ключ Pusher устарел или площадка сменила протокол. Видео при этом идёт.");
                        close();
                    }
                    return;
                }
                log::warn(k_log, "kick centrifugo error {} (temporary={}): {}", err->m_code, err->m_temporary,
                          err->m_message);
                if (err->m_code == 109) {
                    m_refresh_timer.cancel();
                    if (m_ws) {
                        m_ws->close();
                    }
                    schedule_reconnect("token expired");
                } else if (!err->m_temporary && !m_connected) {
                    m_permanent_error = true;
                    m_connected = false;
                    emit_state(media::chat_state_t::failed,
                               "Чат Kick недоступен: площадка отклонила подключение. Видео при этом идёт.");
                    close();
                }
            }
        }

        void on_close(const std::string& reason) {
            if (m_closed || m_permanent_error) {
                return;
            }
            m_refresh_timer.cancel();
            schedule_reconnect(reason);
        }

        void schedule_reconnect(const std::string& reason) {
            if (m_closed || m_permanent_error) {
                return;
            }
            m_refresh_timer.cancel();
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
                    // При переподключении заново запрашиваем адрес и гостевой JWT, чтобы не использовать протухший токен.
                    self->fetch_connection();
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

std::optional<kick_channel_info_t> kick_chat_t::parse_channel_info(std::string_view body) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::nullopt;
    }
    const auto cr = root.find("chatroom");
    if (cr == root.end() || !cr->is_object()) {
        return std::nullopt;
    }
    const int64_t chatroom_id = json_positive_int64(*cr, "id");
    int64_t channel_id = json_positive_int64(root, "id");
    if (channel_id <= 0) {
        channel_id = json_positive_int64(*cr, "channel_id");
    }
    if (channel_id <= 0 || chatroom_id <= 0) {
        return std::nullopt;
    }
    return kick_channel_info_t{channel_id, chatroom_id};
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
    const int64_t id = json_positive_int64(*cr, "id");
    if (id <= 0) {
        return std::nullopt;
    }
    return id;
}

std::optional<kick_realtime_connection_t> kick_chat_t::parse_realtime_connection(std::string_view body) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::nullopt;
    }
    const auto data = root.find("data");
    if (data == root.end() || !data->is_object()) {
        return std::nullopt;
    }
    const auto conns = data->find("connections");
    if (conns == data->end() || !conns->is_array()) {
        return std::nullopt;
    }
    std::optional<kick_realtime_connection_t> pusher_fallback;
    for (const auto& entry : *conns) {
        if (!entry.is_object()) {
            continue;
        }
        const std::string provider = str::to_lower(json_string(entry, "provider"));
        const auto creds = entry.find("credentials");
        if (creds == entry.end() || !creds->is_object()) {
            continue;
        }
        const std::string ws_url = json_string(*creds, "url");
        const auto parsed = str::parse_url(ws_url);
        if (!parsed || parsed->m_scheme != "wss" || parsed->m_host.empty()) {
            continue;
        }
        if (provider == "centrifugo") {
            return kick_realtime_connection_t{kick_transport_t::centrifugo, ws_url};
        }
        if (provider == "pusher" && !pusher_fallback) {
            pusher_fallback = kick_realtime_connection_t{kick_transport_t::pusher, ws_url};
        }
    }
    return pusher_fallback;
}

std::optional<std::string> kick_chat_t::parse_realtime_token(std::string_view body) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::nullopt;
    }
    const auto data = root.find("data");
    if (data == root.end() || !data->is_object()) {
        return std::nullopt;
    }
    std::string token = json_string(*data, "token");
    if (token.empty()) {
        return std::nullopt;
    }
    return token;
}

std::optional<kick_event_t> kick_chat_t::parse_centrifugo_frame(std::string_view line) {
    const json root = json::parse(line, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::nullopt;
    }
    if (root.empty()) {
        return kick_ping_t{};
    }
    if (const auto err_it = root.find("error"); err_it != root.end() && err_it->is_object()) {
        kick_error_t err;
        err.m_code = static_cast<int>(json_positive_int64(*err_it, "code"));
        err.m_message = json_string(*err_it, "message");
        if (const auto t = err_it->find("temporary"); t != err_it->end() && t->is_boolean()) {
            err.m_temporary = t->get<bool>();
        }
        return err;
    }
    if (const auto conn_it = root.find("connect"); conn_it != root.end() && conn_it->is_object()) {
        const bool expires = conn_it->contains("expires") && (*conn_it)["expires"].is_boolean() &&
                             (*conn_it)["expires"].get<bool>();
        const int64_t ttl = json_positive_int64(*conn_it, "ttl");
        return kick_connected_t{(expires || ttl > 0) ? ttl : 0};
    }
    if (const auto sub_it = root.find("subscribe"); sub_it != root.end() && sub_it->is_object()) {
        return kick_subscribed_t{};
    }
    if (const auto ref_it = root.find("refresh"); ref_it != root.end() && ref_it->is_object()) {
        const bool expires = ref_it->contains("expires") && (*ref_it)["expires"].is_boolean() &&
                             (*ref_it)["expires"].get<bool>();
        const int64_t ttl = json_positive_int64(*ref_it, "ttl");
        return kick_refreshed_t{(expires || ttl > 0) ? ttl : 0};
    }
    if (const auto push_it = root.find("push"); push_it != root.end() && push_it->is_object()) {
        if (const auto disc_it = push_it->find("disconnect"); disc_it != push_it->end() && disc_it->is_object()) {
            kick_disconnect_t disc;
            disc.m_code = static_cast<int>(json_positive_int64(*disc_it, "code"));
            disc.m_reason = json_string(*disc_it, "reason");
            const auto rec = disc_it->find("reconnect");
            disc.m_reconnect = rec != disc_it->end() && rec->is_boolean() && rec->get<bool>();
            return disc;
        }
        if (const auto pub_it = push_it->find("pub"); pub_it != push_it->end() && pub_it->is_object()) {
            const json pub_data = parse_event_data(*pub_it);
            if (pub_data.is_discarded() || !pub_data.is_object()) {
                return kick_ignored_t{};
            }
            return parse_kick_app_event(pub_data);
        }
        return kick_ignored_t{};
    }
    return kick_ignored_t{};
}

std::vector<kick_event_t> kick_chat_t::parse_centrifugo_frames(std::string_view text) {
    std::vector<kick_event_t> out;
    for (const std::string_view raw_line : str::split(text, '\n')) {
        const std::string_view line = str::trim(raw_line);
        if (line.empty()) {
            continue;
        }
        if (auto ev = parse_centrifugo_frame(line)) {
            out.push_back(std::move(*ev));
        }
    }
    return out;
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

    const json payload = parse_event_data(root);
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
    return parse_kick_app_event(event, payload);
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
