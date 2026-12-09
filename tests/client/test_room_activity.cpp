#include "client/room_activity.hpp"

#include <doctest/doctest.h>

namespace {

ph::protocol::room_snapshot_t make_room(const std::string& id = "room-1") {
    ph::protocol::room_snapshot_t r;
    r.m_room_id = id;
    r.m_members.push_back({"me", "Иван", ph::protocol::role_t::owner, {}});
    r.m_members.push_back({"u2", "Алексей", ph::protocol::role_t::member, {}});
    r.m_members.push_back({"u3", "Мария", ph::protocol::role_t::member, {}});
    return r;
}

ph::protocol::stream_info_t make_stream(const std::string& id, const std::string& owner, const std::string& name) {
    ph::protocol::stream_info_t s;
    s.m_id = id;
    s.m_owner = owner;
    s.m_name = name;
    return s;
}

void set_video(ph::protocol::room_snapshot_t& room, const std::string& id, const std::string& title, bool playing,
               const std::string& locator = "https://example.com/v") {
    ph::media_item_t item;
    item.m_id = id;
    item.m_title = title;
    item.m_locator = locator;
    room.m_queue.m_items = {item};
    room.m_playback.m_timeline.m_item_id = id;
    room.m_playback.m_timeline.m_paused = !playing;
}

} // namespace

TEST_CASE("room_activity: initial snapshot produces no events") {
    ph::client::room_activity_t act;
    auto room = make_room();
    set_video(room, "i1", "Интерстеллар", true);
    std::vector<ph::protocol::stream_info_t> streams = {make_stream("s1", "u2", "Dota 2")};

    const auto evs = act.update(room, streams, "me", {.m_in_watch = true}, 1000);
    CHECK(evs.empty());
    CHECK_FALSE(act.unseen_watch());
    CHECK_FALSE(act.unseen_streams());
}

TEST_CASE("room_activity: foreign stream started while in watch tab") {
    ph::client::room_activity_t act;
    auto room = make_room();
    std::vector<ph::protocol::stream_info_t> streams;
    act.update(room, streams, "me", {.m_in_watch = true}, 1000);

    streams.push_back(make_stream("s1", "u2", "Dota 2"));
    const auto evs = act.update(room, streams, "me", {.m_in_watch = true}, 2000);
    REQUIRE(evs.size() == 1);
    CHECK(evs[0].m_kind == ph::client::room_activity_kind_t::stream_started);
    CHECK(evs[0].m_stream_id == "s1");
    CHECK(evs[0].m_actor == "Алексей");
    CHECK(evs[0].m_title == "Dota 2");
    CHECK(act.unseen_streams());

    // Переключение во вкладку «Эфиры» сбрасывает маркер непросмотренного.
    const auto evs2 = act.update(room, streams, "me", {.m_in_watch = false, .m_streams_hub_visible = true}, 2500);
    CHECK(evs2.empty());
    CHECK_FALSE(act.unseen_streams());
}

TEST_CASE("room_activity: own stream and stream while hub visible are suppressed") {
    ph::client::room_activity_t act;
    auto room = make_room();
    std::vector<ph::protocol::stream_info_t> streams;
    act.update(room, streams, "me", {.m_in_watch = true}, 1000);

    // Свой эфир не генерирует уведомление.
    streams.push_back(make_stream("s_own", "me", "Мой экран"));
    CHECK(act.update(room, streams, "me", {.m_in_watch = true}, 2000).empty());
    CHECK_FALSE(act.unseen_streams());

    // Чужой эфир при открытом хабе не генерирует тост.
    streams.push_back(make_stream("s2", "u3", "Figma"));
    CHECK(act.update(room, streams, "me", {.m_in_watch = false, .m_streams_hub_visible = true}, 3000).empty());
    CHECK_FALSE(act.unseen_streams());
}

TEST_CASE("room_activity: video started while in streams tab") {
    ph::client::room_activity_t act;
    auto room = make_room();
    std::vector<ph::protocol::stream_info_t> streams;
    act.update(room, streams, "me", {.m_in_watch = false}, 1000);

    set_video(room, "i1", "Интерстеллар", true);
    const auto evs = act.update(room, streams, "me", {.m_in_watch = false, .m_shared_visible = false}, 2000);
    REQUIRE(evs.size() == 1);
    CHECK(evs[0].m_kind == ph::client::room_activity_kind_t::watch_started);
    CHECK(evs[0].m_title == "Интерстеллар");
    CHECK(act.unseen_watch());

    // Добавление общего видео на сцену сбрасывает маркер.
    CHECK(act.update(room, streams, "me", {.m_in_watch = false, .m_shared_visible = true}, 2500).empty());
    CHECK_FALSE(act.unseen_watch());
}

TEST_CASE("room_activity: short pause resume suppressed, long pause resume notifies") {
    ph::client::room_activity_t act;
    auto room = make_room();
    set_video(room, "i1", "Кино", true);
    act.update(room, {}, "me", {.m_in_watch = false}, 1000);

    // Короткая пауза 1 с — без уведомления.
    room.m_playback.m_timeline.m_paused = true;
    act.update(room, {}, "me", {.m_in_watch = false}, 2000);
    room.m_playback.m_timeline.m_paused = false;
    CHECK(act.update(room, {}, "me", {.m_in_watch = false}, 3000).empty());

    // Длинная пауза 4 с — уведомляет.
    room.m_playback.m_timeline.m_paused = true;
    act.update(room, {}, "me", {.m_in_watch = false}, 4000);
    room.m_playback.m_timeline.m_paused = false;
    const auto evs = act.update(room, {}, "me", {.m_in_watch = false}, 8500);
    REQUIRE(evs.size() == 1);
    CHECK(evs[0].m_kind == ph::client::room_activity_kind_t::watch_started);
}

TEST_CASE("room_activity: local action suppresses watch_started") {
    ph::client::room_activity_t act;
    auto room = make_room();
    act.update(room, {}, "me", {.m_in_watch = false}, 1000);

    act.note_local_watch_action(2000);
    set_video(room, "i1", "Свой ролик", true);
    CHECK(act.update(room, {}, "me", {.m_in_watch = false}, 2500).empty());
    CHECK_FALSE(act.unseen_watch());
}
