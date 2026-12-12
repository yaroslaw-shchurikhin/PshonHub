#include "client/room_activity.hpp"
#include "protocol/codec.hpp"

#include <algorithm>

namespace ph::client {

namespace {

const media_item_t* find_current_item(const protocol::room_snapshot_t& room) {
    const std::string& id = room.m_playback.m_timeline.m_item_id;
    if (id.empty()) {
        return nullptr;
    }
    for (const auto& item : room.m_queue.m_items) {
        if (item.m_id == id) {
            return &item;
        }
    }
    return nullptr;
}

std::string member_display_name(const protocol::room_snapshot_t& room, std::string_view member_id) {
    for (const auto& m : room.m_members) {
        if (m.m_id == member_id && !m.m_name.empty()) {
            return m.m_name;
        }
    }
    return "Участник";
}

bool is_own_live_item(const media_item_t& item, const std::vector<protocol::stream_info_t>& streams,
                      std::string_view self_member_id) {
    const auto stream_id = protocol::parse_live_locator(item.m_locator);
    if (!stream_id) {
        return false;
    }
    for (const auto& s : streams) {
        if (s.m_id == *stream_id) {
            return s.m_owner == self_member_id;
        }
    }
    return false;
}

} // namespace

void room_activity_t::reset() {
    m_initialized = false;
    m_room_id.clear();
    m_item_id.clear();
    m_playing = false;
    m_paused_since_ms = 0;
    m_local_watch_action_ms = -100000;
    m_stream_ids.clear();
    m_member_ids.clear();
    m_unseen_watch = false;
    m_unseen_streams = false;
}

void room_activity_t::note_local_watch_action(int64_t now_ms) {
    m_local_watch_action_ms = now_ms;
}

std::vector<room_activity_event_t> room_activity_t::update(const protocol::room_snapshot_t& room,
                                                           const std::vector<protocol::stream_info_t>& streams,
                                                           std::string_view self_member_id,
                                                           const room_activity_context_t& ctx, int64_t now_ms) {
    std::vector<room_activity_event_t> events;
    if (room.m_room_id.empty()) {
        reset();
        return events;
    }

    const media_item_t* current = find_current_item(room);
    const std::string item_id = current ? current->m_id : std::string();
    const bool playing = current != nullptr && !room.m_playback.m_timeline.m_paused;

    if (!m_initialized || m_room_id != room.m_room_id) {
        m_initialized = true;
        m_room_id = room.m_room_id;
        m_item_id = item_id;
        m_playing = playing;
        // Если зашли на паузе, снятие паузы кем-то другим должно считаться новым стартом.
        m_paused_since_ms = playing ? 0 : (now_ms - k_resume_notify_pause_ms);
        m_stream_ids.clear();
        for (const auto& s : streams) {
            m_stream_ids.insert(s.m_id);
        }
        m_member_ids.clear();
        for (const auto& m : room.m_members) {
            if (!m.m_companion) {
                m_member_ids.insert(m.m_id);
            }
        }
        m_unseen_watch = false;
        m_unseen_streams = false;
        return events;
    }

    // Пользователь уже смотрит соответствующий раздел — снимаем маркеры непросмотренного.
    if ((ctx.m_in_watch && !ctx.m_fullscreen) || ctx.m_shared_visible) {
        m_unseen_watch = false;
    }
    if ((!ctx.m_in_watch && !ctx.m_fullscreen) || ctx.m_streams_hub_visible) {
        m_unseen_streams = false;
    }

    // 1. Новые чужие эфиры.
    std::set<std::string> next_streams;
    for (const auto& s : streams) {
        next_streams.insert(s.m_id);
        if (m_stream_ids.contains(s.m_id)) {
            continue;
        }
        if (s.m_owner == self_member_id) {
            continue;
        }
        if (ctx.m_in_watch || ctx.m_fullscreen) {
            m_unseen_streams = true;
        }
        if (!ctx.m_streams_hub_visible || ctx.m_fullscreen) {
            room_activity_event_t ev;
            ev.m_kind = room_activity_kind_t::stream_started;
            ev.m_stream_id = s.m_id;
            ev.m_actor = member_display_name(room, s.m_owner);
            ev.m_title = s.m_name;
            events.push_back(std::move(ev));
        }
    }
    m_stream_ids = std::move(next_streams);
    if (m_stream_ids.empty()) {
        m_unseen_streams = false;
    }

    // 2. Старт или возобновление общего видео.
    if (!playing) {
        if (m_playing || m_paused_since_ms == 0) {
            m_paused_since_ms = now_ms;
        }
        if (!current) {
            m_unseen_watch = false;
        }
    } else {
        const bool item_changed = item_id != m_item_id;
        const bool resumed_after_pause = !m_playing && (now_ms - m_paused_since_ms >= k_resume_notify_pause_ms);
        const bool local_action = (now_ms - m_local_watch_action_ms) <= k_local_action_grace_ms;
        const bool watching_room = (ctx.m_in_watch) || ctx.m_shared_visible;
        if ((item_changed || resumed_after_pause) && !local_action && !watching_room &&
            !is_own_live_item(*current, streams, self_member_id)) {
            m_unseen_watch = true;
            room_activity_event_t ev;
            ev.m_kind = room_activity_kind_t::watch_started;
            ev.m_title = current->m_title.empty() ? current->m_locator : current->m_title;
            ev.m_is_live = current->m_is_live;
            events.push_back(std::move(ev));
        }
        m_paused_since_ms = 0;
    }

    m_item_id = item_id;
    m_playing = playing;

    // 3. Вход новых участников (без браузерных компаньонов и кратковременных переподключений).
    std::set<std::string> next_members;
    for (const auto& m : room.m_members) {
        if (m.m_companion) {
            continue;
        }
        next_members.insert(m.m_id);
        if (m_member_ids.contains(m.m_id) || m.m_id == self_member_id || !m.m_connected) {
            continue;
        }
        room_activity_event_t ev;
        ev.m_kind = room_activity_kind_t::member_joined;
        ev.m_actor = m.m_name.empty() ? "Участник" : m.m_name;
        events.push_back(std::move(ev));
    }
    m_member_ids = std::move(next_members);

    return events;
}

} // namespace ph::client
