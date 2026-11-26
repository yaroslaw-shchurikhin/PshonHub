#include "protocol/codec.hpp"

#include <doctest/doctest.h>

using namespace ph;
using namespace ph::protocol;

TEST_CASE("parse_message validation") {
    CHECK(parse_message(R"({"type":"hello"})"));
    CHECK_FALSE(parse_message("not json"));
    CHECK_FALSE(parse_message(R"([1,2,3])"));
    CHECK_FALSE(parse_message(R"({"kind":"x"})"));
    CHECK_FALSE(parse_message(std::string(limits::k_max_message_bytes + 1, ' ')));
    std::string deep = R"({"type":"x","a":)" + std::string(100, '[') + std::string(100, ']') + "}";
    CHECK_FALSE(parse_message(deep));
}

TEST_CASE("field reader limits") {
    const json_t j = json_t::parse(R"({"s":"abc","n":5,"b":true,"bad":"ÿ","i":7})");
    field_reader_t r(j);
    CHECK(r.string("s", 10) == "abc");
    CHECK(r.number("n", 0, 10) == 5);
    CHECK(r.boolean("b"));
    CHECK(r.integer("i", 0, 10) == 7);
    CHECK(r.ok());
    (void)r.string("s", 2);
    CHECK_FALSE(r.ok());

    field_reader_t r2(j);
    (void)r2.number("n", 6, 10);
    CHECK_FALSE(r2.ok());

    field_reader_t r3(j);
    (void)r3.string("missing", 10);
    CHECK_FALSE(r3.ok());
}

TEST_CASE("media item round trip and validation") {
    media_item_t item;
    item.m_id = "i1";
    item.m_source = "youtube";
    item.m_locator = "dQw4w9WgXcQ";
    item.m_title = "Тест";
    item.m_thumbnail = "https://i.ytimg.com/vi/x/hq.jpg";
    item.m_duration = 212;
    auto parsed = parse_media_item(to_json(item));
    REQUIRE(parsed);
    CHECK(*parsed == item);

    json_t bad = to_json(item);
    bad["thumbnail"] = "javascript:alert(1)";
    CHECK_FALSE(parse_media_item(bad));
    bad = to_json(item);
    bad["duration"] = -1;
    CHECK_FALSE(parse_media_item(bad));
    bad = to_json(item);
    bad["source"] = "";
    CHECK_FALSE(parse_media_item(bad));
}

TEST_CASE("snapshot round trip") {
    room_snapshot_t s;
    s.m_room_id = "abc123";
    s.m_settings.m_name = "Комната";
    s.m_settings.m_has_password = true;
    member_t m;
    m.m_id = "m1";
    m.m_name = "Аня";
    m.m_role = role_t::owner;
    s.m_members.push_back(m);
    member_status_t st;
    st.m_member_id = "m1";
    st.m_state = member_state_t::buffering;
    st.m_item_id = "i1";
    st.m_position = 3.5;
    s.m_statuses.push_back(st);
    media_item_t item;
    item.m_id = "i1";
    item.m_source = "direct";
    item.m_locator = "https://example.com/a.mp4";
    s.m_queue.m_items.push_back(item);
    s.m_queue.m_revision = 3;
    s.m_playback.m_timeline.m_item_id = "i1";
    s.m_playback.m_timeline.m_paused = false;
    s.m_playback.m_timeline.m_position = 1.25;
    s.m_playback.m_timeline.m_reference_time = 123456;
    s.m_playback.m_hold = hold_t::loading;
    s.m_playback.m_revision = 9;

    auto parsed = parse_room_snapshot(json_t::parse(serialize(to_json(s))));
    REQUIRE(parsed);
    CHECK(parsed->m_room_id == s.m_room_id);
    CHECK(parsed->m_settings == s.m_settings);
    CHECK(parsed->m_members == s.m_members);
    CHECK(parsed->m_statuses == s.m_statuses);
    CHECK(parsed->m_queue == s.m_queue);
    CHECK(parsed->m_playback == s.m_playback);
}
