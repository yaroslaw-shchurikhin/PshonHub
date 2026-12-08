#include "client/stream_actions.hpp"

#include "client/broadcast_watches.hpp"
#include "client/room_client.hpp"

namespace ph::client {

stream_action_state_t stream_action_state(stream_action_t action, const stream_action_context_t& context) {
    stream_action_state_t s;
    if (!context.m_live || !context.m_exists) {
        return s;
    }
    switch (action) {
    case stream_action_t::watch_here:
        // Свой эфир у себя не открывается: у автора вместо него заглушка.
        s.m_visible = !context.m_own && !context.m_watching_here;
        s.m_enabled = s.m_visible && context.m_watch_slot_free;
        if (s.m_visible && !s.m_enabled) {
            s.m_reason = "У себя уже открыты два эфира — закройте один";
        }
        break;
    case stream_action_t::stop_watching:
        s.m_visible = context.m_watching_here;
        s.m_enabled = s.m_visible;
        break;
    case stream_action_t::show_to_all:
        s.m_visible = true;
        s.m_enabled = context.m_can_edit_queue;
        if (!s.m_enabled) {
            s.m_reason = "Владелец комнаты не разрешил вам менять очередь";
        }
        break;
    case stream_action_t::stop:
        // Свой эфир останавливается кнопкой своего эфира, чужой — только владельцем комнаты.
        s.m_visible = !context.m_own && context.m_is_owner;
        s.m_enabled = s.m_visible;
        break;
    }
    return s;
}

stream_action_context_t stream_action_context(const room_client_t& room, const broadcast_watches_t& watches,
                                              std::string_view stream_id, bool live_built) {
    stream_action_context_t c;
    c.m_live = live_built && room.in_room() && room.server_supports("live");
    const auto* info = room.stream(std::string(stream_id));
    c.m_exists = info != nullptr;
    c.m_own = info && info->m_owner == room.member_id();
    c.m_watching_here = watches.find_stream(stream_id) != nullptr;
    c.m_watch_slot_free = !watches.full();
    c.m_can_edit_queue = room.in_room() && room.can_edit_queue();
    c.m_is_owner = room.in_room() && room.is_owner();
    return c;
}

} // namespace ph::client
