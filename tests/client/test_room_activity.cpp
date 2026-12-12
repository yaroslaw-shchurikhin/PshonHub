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

TEST_CASE("room_activity: new connected member triggers member_joined") {
    ph::client::room_activity_t act;
    auto room = make_room();
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 1000).empty());

    room.m_members.push_back({"u4", "Олег", ph::protocol::role_t::member, {}});
    const auto evs = act.update(room, {}, "me", {.m_in_watch = true}, 2000);
    REQUIRE(evs.size() == 1);
    CHECK(evs[0].m_kind == ph::client::room_activity_kind_t::member_joined);
    CHECK(evs[0].m_actor == "Олег");

    // Пустое имя заменяется на «Участник».
    room.m_members.push_back({"u5", "", ph::protocol::role_t::member, {}});
    const auto evs2 = act.update(room, {}, "me", {.m_in_watch = true}, 3000);
    REQUIRE(evs2.size() == 1);
    CHECK(evs2[0].m_kind == ph::client::room_activity_kind_t::member_joined);
    CHECK(evs2[0].m_actor == "Участник");
}

TEST_CASE("room_activity: room switch does not emit member_joined") {
    ph::client::room_activity_t act;
    auto room1 = make_room("room-1");
    CHECK(act.update(room1, {}, "me", {.m_in_watch = true}, 1000).empty());

    auto room2 = make_room("room-2");
    room2.m_members.push_back({"u4", "Олег", ph::protocol::role_t::member, {}});
    CHECK(act.update(room2, {}, "me", {.m_in_watch = true}, 2000).empty());
}

TEST_CASE("room_activity: self and companion members do not trigger member_joined") {
    ph::client::room_activity_t act;
    ph::protocol::room_snapshot_t room;
    room.m_room_id = "room-1";
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 1000).empty());

    room.m_members.push_back({"me", "Я", ph::protocol::role_t::owner, {}});
    ph::protocol::member_t comp{"c1", "Браузер", ph::protocol::role_t::member, {}, true, true};
    room.m_members.push_back(comp);
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 2000).empty());
}

TEST_CASE("room_activity: temporary disconnect and reconnect do not re-notify, full leave and rejoin do") {
    ph::client::room_activity_t act;
    auto room = make_room();
    act.update(room, {}, "me", {.m_in_watch = true}, 1000);

    // Кратковременный обрыв и возврат по тому же m_id не уведомляют.
    room.m_members[1].m_connected = false;
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 2000).empty());
    room.m_members[1].m_connected = true;
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 3000).empty());

    // Полный выход (удаление из списка) и повторный вход с новым id — уведомляют.
    room.m_members.erase(room.m_members.begin() + 1);
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 4000).empty());
    room.m_members.push_back({"u2_new", "Алексей", ph::protocol::role_t::member, {}});
    const auto evs = act.update(room, {}, "me", {.m_in_watch = true}, 5000);
    REQUIRE(evs.size() == 1);
    CHECK(evs[0].m_kind == ph::client::room_activity_kind_t::member_joined);
    CHECK(evs[0].m_actor == "Алексей");
}

TEST_CASE("room_activity: disconnected new member is suppressed and multiple joins emit all") {
    ph::client::room_activity_t act;
    auto room = make_room();
    act.update(room, {}, "me", {.m_in_watch = true}, 1000);

    ph::protocol::member_t offline_new{"u4", "Дима", ph::protocol::role_t::member, {}, false};
    room.m_members.push_back(offline_new);
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 2000).empty());

    // Когда такой участник переходит в connected с тем же id, он уже учтён в m_member_ids.
    room.m_members.back().m_connected = true;
    CHECK(act.update(room, {}, "me", {.m_in_watch = true}, 3000).empty());

    // Одновременный вход нескольких участников.
    room.m_members.push_back({"u5", "Кирилл", ph::protocol::role_t::member, {}});
    room.m_members.push_back({"u6", "Лена", ph::protocol::role_t::member, {}});
    const auto evs = act.update(room, {}, "me", {.m_in_watch = true}, 4000);
    REQUIRE(evs.size() == 2);
    CHECK(evs[0].m_kind == ph::client::room_activity_kind_t::member_joined);
    CHECK(evs[0].m_actor == "Кирилл");
    CHECK(evs[1].m_kind == ph::client::room_activity_kind_t::member_joined);
    CHECK(evs[1].m_actor == "Лена");
}
