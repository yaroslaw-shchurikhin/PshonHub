#pragma once

#include "protocol/types.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ph::client {

enum class room_activity_kind_t {
    stream_started, // другой участник начал трансляцию
    watch_started,  // в «Смотреть вместе» включили новое видео или сняли паузу после простоя
    member_joined,  // другой участник вошёл в комнату
};

struct room_activity_event_t {
    room_activity_kind_t m_kind = room_activity_kind_t::stream_started;
    std::string m_stream_id; // для stream_started
    std::string m_actor;     // имя автора эфира или вошедшего участника
    std::string m_title;     // название эфира или видео
    bool m_is_live = false;  // для watch_started: прямой эфир площадки
};

// Контекст интерфейса, чтобы не спамить уведомлениями о том, что пользователь уже видит.
struct room_activity_context_t {
    bool m_in_watch = true;             // активна вкладка «Смотреть вместе»
    bool m_shared_visible = false;      // общее видео видно (плитка на сцене или окно PiP)
    bool m_streams_hub_visible = false; // виден хаб эфиров на пустой сцене или панель «Все эфиры»
    bool m_fullscreen = false;          // полноэкранный режим главного окна
};

// Детерминированный детектор событий комнаты для уведомлений и индикаторов вкладок.
// Первый снимок после входа/переподключения синхронизирует состояние без уведомлений.
class room_activity_t {
public:
    static constexpr int64_t k_resume_notify_pause_ms = 3000;
    static constexpr int64_t k_local_action_grace_ms = 2500;

    void reset();
    // Запомнить, что пользователь сам управлял воспроизведением/очередью, чтобы не уведомлять о своём действии.
    void note_local_watch_action(int64_t now_ms);

    void mark_watch_seen() { m_unseen_watch = false; }
    void mark_streams_seen() { m_unseen_streams = false; }

    bool unseen_watch() const { return m_unseen_watch; }
    bool unseen_streams() const { return m_unseen_streams; }

    std::vector<room_activity_event_t> update(const protocol::room_snapshot_t& room,
                                              const std::vector<protocol::stream_info_t>& streams,
                                              std::string_view self_member_id, const room_activity_context_t& ctx,
                                              int64_t now_ms);

private:
    bool m_initialized = false;
    std::string m_room_id;
    std::string m_item_id;
    bool m_playing = false;
    int64_t m_paused_since_ms = 0;
    int64_t m_local_watch_action_ms = -100000;
    std::set<std::string> m_stream_ids;
    std::set<std::string> m_member_ids;
    bool m_unseen_watch = false;
    bool m_unseen_streams = false;
};

} // namespace ph::client
