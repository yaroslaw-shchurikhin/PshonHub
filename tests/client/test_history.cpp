#include "client/watch_history.hpp"

#include <doctest/doctest.h>

#include <format>

using namespace ph;
using namespace ph::client;

namespace {

media_item_t video(std::string locator, std::string title) {
    media_item_t item;
    item.m_id = "i7";
    item.m_added_by = "m1";
    item.m_source = "youtube";
    item.m_locator = std::move(locator);
    item.m_title = std::move(title);
    item.m_duration = 60;
    return item;
}

} // namespace

TEST_CASE("watch history: per room, newest first, no duplicates, no placeholders") {
    watch_history_t h;
    CHECK(h.record("room1", video("https://a", "A"), 1000));
    CHECK(h.record("room1", video("https://b", "B"), 2000));
    CHECK_FALSE(h.record("room1", video("https://b", "B"), 2500)); // уже наверху
    CHECK(h.record("room1", video("https://a", "A"), 3000));      // повтор поднимает наверх
    CHECK_FALSE(h.record("room1", video("https://c", "https://c"), 4000)); // заготовка без сведений
    CHECK_FALSE(h.record("", video("https://d", "D"), 4000));
    CHECK(h.record("room2", video("https://z", "Z"), 5000));

    const auto& entries = h.entries("room1");
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].m_item.m_title == "A");
    CHECK(entries[0].m_watched_at_ms == 3000);
    CHECK(entries[0].m_item.m_id.empty()); // id элемента очереди не хранится
    CHECK(entries[0].m_item.m_added_by.empty());
    CHECK(h.entries("room2").size() == 1);
    CHECK(h.entries("nowhere").empty());

    h.remove("room1", "youtube", "https://a");
    CHECK(h.entries("room1").size() == 1);
    h.clear("room1");
    CHECK(h.entries("room1").empty());
}

TEST_CASE("watch history: limits and persistence") {
    watch_history_t h;
    for (size_t i = 0; i < watch_history_t::k_max_per_room + 10; ++i) {
        h.record("room", video(std::format("https://v/{}", i), std::format("V{}", i)), static_cast<int64_t>(i));
    }
    CHECK(h.entries("room").size() == watch_history_t::k_max_per_room);
    CHECK(h.entries("room").front().m_item.m_title == std::format("V{}", watch_history_t::k_max_per_room + 9));
    for (size_t i = 0; i < watch_history_t::k_max_rooms + 3; ++i) {
        h.record(std::format("r{}", i), video("https://x", "X"), 1);
    }
    CHECK(h.entries("room").empty()); // давно не открывавшаяся комната вытеснена

    const auto restored = watch_history_t::from_json(protocol::json_t::parse(h.to_json().dump()));
    CHECK(restored.entries("r5").size() == 1);
    CHECK(restored.entries("r5").front().m_item.m_locator == "https://x");

    // Повреждённый файл: некорректные записи пропускаются, остальное читается.
    const auto damaged = watch_history_t::from_json(protocol::json_t::parse(R"({"rooms":[
        {"room": "ok", "entries": [{"source": "youtube", "locator": "https://y", "title": "Y", "duration": 1, "live": false},
                                   {"source": "", "locator": "x"},
                                   {"source": "youtube", "locator": "https://t", "thumbnail": "file:///etc/passwd"}]},
        {"room": 42},
        "мусор"
    ]})"));
    REQUIRE(damaged.entries("ok").size() == 1);
    CHECK(damaged.entries("ok").front().m_item.m_title == "Y");
    CHECK(watch_history_t::from_json(protocol::json_t()).entries("ok").empty());
}
