#include "sources/twitch/twitch_chat.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/ws_client.hpp"
#include "sources/chat_common.hpp"
#include "sources/twitch/twitch_source.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <random>
#include <utility>
#include <vector>

namespace ph::sources {

namespace asio = boost::asio;

namespace {

constexpr std::string_view k_log = "twitch_chat";
constexpr std::string_view k_irc_ws_url = "wss://irc-ws.chat.twitch.tv:443";
constexpr int k_max_reconnect_attempts = 6;

bool login_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

std::string unescape_tag_value(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size()) {
            const char next = value[++i];
            switch (next) {
            case 's': out.push_back(' '); break;
            case ':': out.push_back(';'); break;
            case '\\': out.push_back('\\'); break;
            case 'r': out.push_back('\r'); break;
            case 'n': out.push_back('\n'); break;
            default: out.push_back(next); break;
            }
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

struct irc_tags_t {
    std::string m_id;
    std::string m_author_id;
    std::string m_display_name;
    std::string m_color;
    std::string m_badges;
    std::string m_bits;
    std::string m_system_msg;
    std::string m_target_msg_id;
    std::string m_target_user_id;
};

void parse_tags(std::string_view raw, irc_tags_t& tags) {
    for (const std::string_view entry : str::split(raw, ';')) {
        const size_t eq = entry.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = entry.substr(0, eq);
        const std::string_view val = entry.substr(eq + 1);
        if (key == "id") {
            tags.m_id = unescape_tag_value(val);
        } else if (key == "user-id") {
            tags.m_author_id = unescape_tag_value(val);
        } else if (key == "display-name") {
            tags.m_display_name = unescape_tag_value(val);
        } else if (key == "color") {
            tags.m_color = std::string(val);
        } else if (key == "badges") {
            tags.m_badges = std::string(val);
        } else if (key == "bits") {
            tags.m_bits = std::string(val);
        } else if (key == "system-msg") {
            tags.m_system_msg = unescape_tag_value(val);
        } else if (key == "target-msg-id") {
            tags.m_target_msg_id = unescape_tag_value(val);
        } else if (key == "target-user-id") {
            tags.m_target_user_id = unescape_tag_value(val);
        }
    }
}

std::vector<media::chat_badge_t> parse_badges(std::string_view raw) {
    std::vector<media::chat_badge_t> out;
    if (raw.empty()) {
        return out;
    }
    const auto push_unique = [&](media::chat_badge_t b) {
        if (std::ranges::find(out, b) == out.end()) {
            out.push_back(b);
        }
    };
    for (const std::string_view item : str::split(raw, ',')) {
        const size_t slash = item.find('/');
        const std::string_view name = slash == std::string_view::npos ? item : item.substr(0, slash);
        if (name == "broadcaster") {
            push_unique(media::chat_badge_t::broadcaster);
        } else if (name == "moderator") {
            push_unique(media::chat_badge_t::moderator);
        } else if (name == "vip") {
            push_unique(media::chat_badge_t::vip);
        } else if (name == "subscriber") {
            push_unique(media::chat_badge_t::subscriber);
        } else if (name == "founder") {
            push_unique(media::chat_badge_t::founder);
        } else if (name == "partner") {
            push_unique(media::chat_badge_t::verified);
        }
    }
    return out;
}

std::string_view strip_ctcp_action(std::string_view text) {
    constexpr std::string_view k_prefix = "\x01" "ACTION ";
    if (text.starts_with(k_prefix)) {
        text.remove_prefix(k_prefix.size());
        if (!text.empty() && text.back() == '\x01') {
            text.remove_suffix(1);
        }
    }
    return text;
}

class twitch_session_t final : public media::chat_session_t {
public:
    struct impl_t : std::enable_shared_from_this<impl_t> {
        asio::io_context& m_io;
        std::string m_login;
        std::optional<net::socks_proxy_t> m_proxy;
        media::chat_events_t m_events;
        std::unique_ptr<net::ws_client_t> m_ws;
        asio::steady_timer m_timer;
        bool m_closed = false;
        bool m_connected = false;
        int m_attempt = 0;

        impl_t(asio::io_context& io, std::string login, std::optional<net::socks_proxy_t> proxy,
               media::chat_events_t events)
            : m_io(io), m_login(std::move(login)), m_proxy(std::move(proxy)), m_events(std::move(events)),
              m_timer(io) {}

        void start() {
            std::weak_ptr<impl_t> weak = shared_from_this();
            net::ws_client_t::callbacks_t cb;
            cb.m_on_open = [weak] {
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
            emit_state(media::chat_state_t::connecting, "Подключение к чату Twitch…");
            connect();
        }

        void close() {
            if (m_closed) {
                return;
            }
            m_closed = true;
            m_timer.cancel();
            if (m_ws) {
                m_ws->close();
            }
        }

    private:
        void connect() {
            if (m_closed || !m_ws) {
                return;
            }
            m_ws->connect(std::string(k_irc_ws_url), m_proxy);
        }

        void emit_state(media::chat_state_t state, std::string text) {
            if (!m_closed && m_events.m_on_state) {
                m_events.m_on_state(state, std::move(text));
            }
        }

        void on_open() {
            if (m_closed || !m_ws) {
                return;
            }
            std::random_device rd;
            const int nick_id = 10000 + static_cast<int>(rd() % 90000);
            m_ws->send("CAP REQ :twitch.tv/tags twitch.tv/commands");
            m_ws->send("PASS SCHMOOPIIE");
            m_ws->send(std::format("NICK justinfan{}", nick_id));
            m_ws->send(std::format("JOIN #{}", m_login));
        }

        void on_message(std::string_view frame) {
            if (m_closed) {
                return;
            }
            std::vector<media::chat_message_t> messages;
            std::vector<std::string> deleted;
            std::vector<std::string> cleared_authors;
            bool joined = false;
            bool reconnect = false;

            for (std::string_view line : str::split(frame, '\n')) {
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1);
                }
                if (line.empty()) {
                    continue;
                }
                const auto ev = twitch_chat_t::parse_irc_line(line);
                if (!ev) {
                    continue;
                }
                if (const auto* msg = std::get_if<twitch_irc_message_t>(&*ev)) {
                    messages.push_back(msg->m_message);
                } else if (const auto* del = std::get_if<twitch_irc_deleted_t>(&*ev)) {
                    deleted.push_back(del->m_id);
                } else if (const auto* clr = std::get_if<twitch_irc_author_cleared_t>(&*ev)) {
                    cleared_authors.push_back(clr->m_author_id);
                } else if (const auto* ping = std::get_if<twitch_irc_ping_t>(&*ev)) {
                    if (m_ws) {
                        m_ws->send(ping->m_payload.empty() ? std::string("PONG :tmi.twitch.tv")
                                                           : std::format("PONG :{}", ping->m_payload));
                    }
                } else if (std::holds_alternative<twitch_irc_joined_t>(*ev)) {
                    joined = true;
                } else if (std::holds_alternative<twitch_irc_reconnect_t>(*ev)) {
                    reconnect = true;
                }
            }

            if (joined) {
                m_attempt = 0;
                if (!m_connected) {
                    m_connected = true;
                    emit_state(media::chat_state_t::connected, {});
                }
            }
            if (!messages.empty() && m_events.m_on_messages) {
                m_events.m_on_messages(std::move(messages));
            }
            if (!deleted.empty() && m_events.m_on_deleted) {
                m_events.m_on_deleted(std::move(deleted));
            }
            if (m_events.m_on_author_cleared) {
                for (auto& author : cleared_authors) {
                    m_events.m_on_author_cleared(std::move(author));
                }
            }
            if (reconnect) {
                log::info(k_log, "twitch requested reconnect for #{}", m_login);
                if (m_ws) {
                    m_ws->close();
                }
                schedule_reconnect("Переподключение…");
            }
        }

        void on_close(const std::string& reason) {
            if (m_closed) {
                return;
            }
            schedule_reconnect(reason);
        }

        void schedule_reconnect(const std::string& reason) {
            if (m_closed) {
                return;
            }
            ++m_attempt;
            if (m_attempt > k_max_reconnect_attempts) {
                m_connected = false;
                emit_state(media::chat_state_t::failed, std::format("Не удалось подключиться к чату Twitch: {}", reason));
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
                    self->connect();
                }
            });
        }
    };

    explicit twitch_session_t(std::shared_ptr<impl_t> impl) : m_impl(std::move(impl)) {
        asio::post(m_impl->m_io, [impl = m_impl] { impl->start(); });
    }

    ~twitch_session_t() override { close(); }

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

std::optional<std::string> twitch_chat_t::channel_login(std::string_view locator) {
    const auto canonical = twitch_source_t::canonical_url(locator);
    if (!canonical) {
        return std::nullopt;
    }
    constexpr std::string_view k_prefix = "https://www.twitch.tv/";
    if (!canonical->starts_with(k_prefix)) {
        return std::nullopt;
    }
    const std::string_view slug = std::string_view(*canonical).substr(k_prefix.size());
    if (slug.empty() || slug.size() > 25 || slug == "videos" || slug == "clips") {
        return std::nullopt;
    }
    if (!std::ranges::all_of(slug, login_char)) {
        return std::nullopt;
    }
    return std::string(slug);
}

std::optional<twitch_irc_event_t> twitch_chat_t::parse_irc_line(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
    line = str::trim(line);
    if (line.empty()) {
        return std::nullopt;
    }

    irc_tags_t tags;
    if (line.front() == '@') {
        const size_t sp = line.find(' ');
        if (sp == std::string_view::npos) {
            return std::nullopt;
        }
        parse_tags(line.substr(1, sp - 1), tags);
        line = str::trim(line.substr(sp + 1));
    }

    std::string_view prefix_login;
    if (!line.empty() && line.front() == ':') {
        const size_t sp = line.find(' ');
        if (sp == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view prefix = line.substr(1, sp - 1);
        const size_t bang = prefix.find('!');
        prefix_login = bang == std::string_view::npos ? prefix : prefix.substr(0, bang);
        line = str::trim(line.substr(sp + 1));
    }
    if (line.empty()) {
        return std::nullopt;
    }

    const size_t cmd_end = line.find(' ');
    const std::string_view cmd = cmd_end == std::string_view::npos ? line : line.substr(0, cmd_end);
    const std::string_view rest = cmd_end == std::string_view::npos ? std::string_view{} : str::trim(line.substr(cmd_end + 1));

    if (cmd == "PING") {
        std::string_view payload = rest;
        if (!payload.empty() && payload.front() == ':') {
            payload.remove_prefix(1);
        }
        return twitch_irc_ping_t{std::string(payload)};
    }
    if (cmd == "RECONNECT") {
        return twitch_irc_reconnect_t{};
    }
    if (cmd == "ROOMSTATE" || cmd == "366") {
        return twitch_irc_joined_t{};
    }
    if (cmd == "CLEARMSG") {
        if (!tags.m_target_msg_id.empty()) {
            return twitch_irc_deleted_t{std::move(tags.m_target_msg_id)};
        }
        return twitch_irc_ignored_t{};
    }
    if (cmd == "CLEARCHAT") {
        if (!tags.m_target_user_id.empty()) {
            return twitch_irc_author_cleared_t{std::move(tags.m_target_user_id)};
        }
        return twitch_irc_ignored_t{};
    }
    if (cmd == "PRIVMSG" || cmd == "USERNOTICE") {
        if (rest.empty()) {
            return std::nullopt;
        }
        const size_t target_end = rest.find(' ');
        std::string_view trailing;
        if (target_end != std::string_view::npos) {
            std::string_view after_target = str::trim(rest.substr(target_end + 1));
            if (!after_target.empty() && after_target.front() == ':') {
                after_target.remove_prefix(1);
            }
            trailing = after_target;
        } else if (cmd == "PRIVMSG") {
            return std::nullopt;
        }

        media::chat_message_t msg;
        msg.m_id = std::move(tags.m_id);
        msg.m_author_id = std::move(tags.m_author_id);
        std::string raw_author = !tags.m_display_name.empty() ? tags.m_display_name : std::string(prefix_login);
        msg.m_author = clean_chat_text(raw_author, k_chat_max_author_bytes);
        if (msg.m_author.empty() && cmd == "PRIVMSG") {
            return std::nullopt;
        }
        msg.m_color = parse_hex_color(tags.m_color);
        msg.m_badges = parse_badges(tags.m_badges);

        if (cmd == "PRIVMSG") {
            msg.m_text = clean_chat_text(strip_ctcp_action(trailing), k_chat_max_text_bytes);
            if (!tags.m_bits.empty()) {
                int bits = 0;
                const auto [ptr, ec] = std::from_chars(tags.m_bits.data(), tags.m_bits.data() + tags.m_bits.size(), bits);
                if (ec == std::errc{} && ptr == tags.m_bits.data() + tags.m_bits.size() && bits > 0) {
                    msg.m_highlight = true;
                    msg.m_highlight_label = std::format("Bits · {}", bits);
                }
            }
        } else {
            msg.m_highlight = true;
            const std::string sys = clean_chat_text(tags.m_system_msg, 160);
            const std::string user_msg = clean_chat_text(trailing, k_chat_max_text_bytes);
            if (sys.empty() && user_msg.empty()) {
                return twitch_irc_ignored_t{};
            }
            if (!user_msg.empty()) {
                msg.m_highlight_label = sys.empty() ? std::string("Событие") : sys;
                msg.m_text = user_msg;
            } else {
                msg.m_highlight_label = "Событие";
                msg.m_text = sys;
            }
        }
        return twitch_irc_message_t{std::move(msg)};
    }
    if (cmd == "CAP" || cmd == "NOTICE" || cmd == "JOIN" || cmd == "PART" || cmd == "GLOBALUSERSTATE" ||
        cmd == "USERSTATE" || cmd == "HOSTTARGET" ||
        (cmd.size() == 3 && std::ranges::all_of(cmd, [](unsigned char c) { return std::isdigit(c) != 0; }))) {
        return twitch_irc_ignored_t{};
    }
    return std::nullopt;
}

bool twitch_chat_t::supports(const media_item_t& item) const {
    return item.m_source == "twitch" && channel_login(item.m_locator).has_value();
}

std::unique_ptr<media::chat_session_t> twitch_chat_t::open(const media_item_t& item, const media::chat_context_t& ctx,
                                                           media::chat_events_t events) {
    if (!ctx.m_io) {
        return nullptr;
    }
    const auto login = channel_login(item.m_locator);
    if (!login) {
        return nullptr;
    }
    auto impl = std::make_shared<twitch_session_t::impl_t>(*ctx.m_io, *login, ctx.m_proxy, std::move(events));
    return std::make_unique<twitch_session_t>(std::move(impl));
}

} // namespace ph::sources
