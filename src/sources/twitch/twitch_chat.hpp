#pragma once

#include "media/chat.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace ph::sources {

struct twitch_irc_message_t {
    media::chat_message_t m_message;
};
struct twitch_irc_deleted_t {
    std::string m_id;
};
struct twitch_irc_author_cleared_t {
    std::string m_author_id;
};
struct twitch_irc_ping_t {
    std::string m_payload;
};
struct twitch_irc_reconnect_t {};
struct twitch_irc_joined_t {};
struct twitch_irc_ignored_t {};

using twitch_irc_event_t =
    std::variant<twitch_irc_message_t, twitch_irc_deleted_t, twitch_irc_author_cleared_t, twitch_irc_ping_t,
                 twitch_irc_reconnect_t, twitch_irc_joined_t, twitch_irc_ignored_t>;

// Чат прямого эфира Twitch (анонимное подключение к IRC-шлюзу по WebSocket, только чтение).
class twitch_chat_t final : public media::chat_provider_t {
public:
    std::string_view display_name() const override { return "Twitch"; }
    bool supports(const media_item_t& item) const override;
    std::unique_ptr<media::chat_session_t> open(const media_item_t& item, const media::chat_context_t& ctx,
                                                 media::chat_events_t events) override;

    // Разбор адреса канала и строк IRC — открыт для юнит-тестов.
    static std::optional<std::string> channel_login(std::string_view locator);
    static std::optional<twitch_irc_event_t> parse_irc_line(std::string_view line);
};

} // namespace ph::sources
