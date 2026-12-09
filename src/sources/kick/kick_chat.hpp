#pragma once

#include "media/chat.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace ph::sources {

struct kick_connected_t {};
struct kick_subscribed_t {};
struct kick_ping_t {};
struct kick_message_t {
    media::chat_message_t m_message;
};
struct kick_deleted_t {
    std::string m_id;
};
struct kick_author_cleared_t {
    std::string m_author_id;
};
struct kick_error_t {
    int m_code = 0;
    std::string m_message;
};
struct kick_ignored_t {};

using kick_event_t = std::variant<kick_connected_t, kick_subscribed_t, kick_ping_t, kick_message_t, kick_deleted_t,
                                  kick_author_cleared_t, kick_error_t, kick_ignored_t>;

// Чат прямого эфира Kick (API канала + Pusher WebSocket, только чтение).
class kick_chat_t final : public media::chat_provider_t {
public:
    std::string_view display_name() const override { return "Kick"; }
    bool supports(const media_item_t& item) const override;
    std::unique_ptr<media::chat_session_t> open(const media_item_t& item, const media::chat_context_t& ctx,
                                                 media::chat_events_t events) override;

    // Разбор адреса канала, ответа API и событий Pusher — открыт для юнит-тестов.
    static std::optional<std::string> channel_slug(std::string_view locator);
    static std::optional<int64_t> parse_chatroom_id(std::string_view body);
    static std::optional<kick_event_t> parse_pusher_event(std::string_view text);
};

} // namespace ph::sources
