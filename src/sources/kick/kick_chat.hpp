#pragma once

#include "media/chat.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace ph::sources {

enum class kick_transport_t {
    centrifugo,
    pusher,
};

struct kick_channel_info_t {
    int64_t m_channel_id = 0;
    int64_t m_chatroom_id = 0;
};

struct kick_realtime_connection_t {
    kick_transport_t m_transport = kick_transport_t::centrifugo;
    std::string m_ws_url;
};

struct kick_connected_t {
    int64_t m_ttl_s = 0;
};
struct kick_subscribed_t {};
struct kick_refreshed_t {
    int64_t m_ttl_s = 0;
};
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
    bool m_temporary = false;
};
struct kick_disconnect_t {
    int m_code = 0;
    std::string m_reason;
    bool m_reconnect = true;
};
struct kick_ignored_t {};

using kick_event_t = std::variant<kick_connected_t, kick_subscribed_t, kick_refreshed_t, kick_ping_t, kick_message_t,
                                  kick_deleted_t, kick_author_cleared_t, kick_error_t, kick_disconnect_t,
                                  kick_ignored_t>;

// Чат прямого эфира Kick (API канала, realtime-согласование и Centrifugo/Pusher WebSocket, только чтение).
class kick_chat_t final : public media::chat_provider_t {
public:
    std::string_view display_name() const override { return "Kick"; }
    bool supports(const media_item_t& item) const override;
    std::unique_ptr<media::chat_session_t> open(const media_item_t& item, const media::chat_context_t& ctx,
                                                 media::chat_events_t events) override;

    // Разбор адреса канала, ответов API и событий WebSocket — открыт для юнит-тестов.
    static std::optional<std::string> channel_slug(std::string_view locator);
    static std::optional<kick_channel_info_t> parse_channel_info(std::string_view body);
    static std::optional<int64_t> parse_chatroom_id(std::string_view body);
    static std::optional<kick_realtime_connection_t> parse_realtime_connection(std::string_view body);
    static std::optional<std::string> parse_realtime_token(std::string_view body);
    static std::optional<kick_event_t> parse_centrifugo_frame(std::string_view line);
    static std::vector<kick_event_t> parse_centrifugo_frames(std::string_view text);
    static std::optional<kick_event_t> parse_pusher_event(std::string_view text);
};

} // namespace ph::sources
