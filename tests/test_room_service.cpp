#include "protocol/codec.hpp"
#include "room/service.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <format>
#include <map>
#include <set>

using namespace ph;
using namespace ph::protocol;
using namespace ph::room;

namespace {

crypto_t fake_crypto() {
    crypto_t c;
    auto counter = std::make_shared<int>(0);
    c.m_random_hex = [counter](size_t bytes) { return std::format("{:0{}x}", ++*counter, bytes * 2); };
    c.m_hash_password = [](std::string_view p) { return "h:" + std::string(p); };
    c.m_verify_password = [](std::string_view p, std::string_view h) { return h == "h:" + std::string(p); };
    c.m_constant_time_equal = [](std::string_view a, std::string_view b) { return a == b; };
    c.m_hash_token = [](std::string_view t) { return std::format("{:0>64}", std::hash<std::string_view>{}(t)); };
    return c;
}

// Тестовый стенд: сервисная логика + «клиенты» с журналом полученных сообщений.
struct harness_t {
    service_t m_service;
    int64_t m_now_us = 1'000'000'000;
    std::map<session_id_t, std::vector<json_t>> m_inbox;
    std::vector<session_id_t> m_closed;

    explicit harness_t(service_config_t config = {}, crypto_t crypto = fake_crypto())
        : m_service(config, std::move(crypto)) {}

    void pump() {
        for (auto& out : m_service.take_outbound()) {
            m_inbox[out.m_session].push_back(json_t::parse(out.m_text));
        }
        for (auto id : m_service.take_closures()) {
            m_closed.push_back(id);
        }
    }

    void advance_ms(int64_t ms) {
        m_now_us += ms * 1000;
        m_service.tick(m_now_us);
        pump();
    }

    int64_t now_ms() const { return m_now_us / 1000; }

    session_id_t connect(session_id_t id, std::string name = "user", std::string ip = "10.0.0.1") {
        REQUIRE(m_service.connect(id, ip, m_now_us));
        send(id, {{"type", "hello"}, {"protocol", 1}, {"name", name}});
        REQUIRE(last(id, "welcome"));
        return id;
    }

    void send(session_id_t id, const json_t& message) {
        m_service.message(id, serialize(message), m_now_us);
        pump();
    }

    const json_t* last(session_id_t id, std::string_view type) const {
        const auto it = m_inbox.find(id);
        if (it == m_inbox.end()) {
            return nullptr;
        }
        for (auto m = it->second.rbegin(); m != it->second.rend(); ++m) {
            if ((*m)["type"] == type) {
                return &*m;
            }
        }
        return nullptr;
    }

    size_t count(session_id_t id, std::string_view type) const {
        const auto it = m_inbox.find(id);
        if (it == m_inbox.end()) {
            return 0;
        }
        return static_cast<size_t>(std::ranges::count_if(it->second, [&](const json_t& m) { return m["type"] == type; }));
    }

    playback_t playback(session_id_t id) const {
        const json_t* m = last(id, "playback");
        REQUIRE(m);
        auto pb = parse_playback((*m)["playback"]);
        REQUIRE(pb);
        return *pb;
    }

    queue_t queue(session_id_t id) const {
        const json_t* m = last(id, "queue");
        REQUIRE(m);
        auto q = parse_queue((*m)["queue"]);
        REQUIRE(q);
        return *q;
    }

    std::string create_room(session_id_t id, json_t extra = json_t::object()) {
        json_t m = {{"type", "create_room"}, {"name", "Комната"}};
        m.update(extra);
        send(id, m);
        const json_t* joined = last(id, "joined");
        REQUIRE(joined);
        return (*joined)["snapshot"]["room"].get<std::string>();
    }

    void join(session_id_t id, const std::string& room, std::string password = {}) {
        send(id, {{"type", "join_room"}, {"room", room}, {"password", password}});
        REQUIRE(last(id, "joined"));
    }

    void report(session_id_t id, std::string_view state, const playback_t& pb, double pos = 0) {
        send(id, {{"type", "status"},
                  {"status",
                   {{"state", state}, {"item", pb.m_timeline.m_item_id}, {"pos", pos}, {"rev", pb.m_revision}}}});
    }

    static json_t item(std::string locator, double duration = 100) {
        return {{"source", "direct"}, {"locator", locator}, {"title", locator}, {"duration", duration}};
    }
};

} // namespace

TEST_CASE("hello is required and protocol version is checked") {
    harness_t h;
    REQUIRE(h.m_service.connect(1, "1.1.1.1", h.m_now_us));
    h.send(1, {{"type", "list_rooms"}});
    CHECK(h.last(1, "error"));
    CHECK(h.m_closed == std::vector<session_id_t>{1});

    REQUIRE(h.m_service.connect(2, "1.1.1.1", h.m_now_us));
    h.send(2, {{"type", "hello"}, {"protocol", 0}});
    REQUIRE(h.last(2, "error"));
    CHECK((*h.last(2, "error"))["code"] == "unsupported_protocol");
}

TEST_CASE("malformed messages are rejected without crashing") {
    harness_t h;
    h.connect(1);
    h.m_service.message(1, "{not json", h.m_now_us);
    h.m_service.message(1, R"({"type":"play"})", h.m_now_us);
    h.m_service.message(1, R"({"type":"queue_add","items":"x"})", h.m_now_us);
    h.pump();
    CHECK(h.count(1, "error") == 3);
}

TEST_CASE("create, join, private listing and passwords") {
    harness_t h;
    h.connect(1, "Аня");
    h.connect(2, "Боря");
    const auto room = h.create_room(1, {{"visibility", "private"}, {"password", "secret"}});

    h.send(2, {{"type", "list_rooms"}});
    REQUIRE(h.last(2, "room_list"));
    CHECK((*h.last(2, "room_list"))["rooms"].empty());

    h.send(2, {{"type", "join_room"}, {"room", room}, {"password", "wrong"}});
    CHECK((*h.last(2, "error"))["code"] == "wrong_password");
    h.join(2, room, "secret");
    const json_t* members = h.last(1, "members");
    REQUIRE(members);
    CHECK((*members)["members"].size() == 2);
    CHECK((*members)["members"][0]["role"] == "owner");
    CHECK((*members)["members"][1]["name"] == "Боря");
}

TEST_CASE("public rooms are listed") {
    harness_t h;
    h.connect(1);
    h.create_room(1, {{"visibility", "public"}});
    h.connect(2);
    h.send(2, {{"type", "list_rooms"}});
    CHECK((*h.last(2, "room_list"))["rooms"].size() == 1);
}

TEST_CASE("synchronized start waits for everyone to load") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);

    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a"), harness_t::item("b")})}});
    auto pb = h.playback(2);
    CHECK(pb.m_hold == hold_t::loading);
    CHECK(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_item_id == "i1");

    h.report(1, "ready", pb);
    CHECK(h.playback(2).m_hold == hold_t::loading); // ждём второго
    h.report(2, "ready", pb);
    pb = h.playback(2);
    CHECK(pb.m_hold == hold_t::none);
    CHECK_FALSE(pb.m_timeline.m_paused);
    // Старт запланирован с упреждением, одинаковым для всех.
    CHECK(pb.m_timeline.m_reference_time > h.now_ms());
}

TEST_CASE("loading hold times out for a stuck member") {
    service_config_t config;
    config.m_loading_hold_timeout_ms = 5000;
    harness_t h(config);
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.advance_ms(6000);
    CHECK(h.playback(1).m_hold == hold_t::none);
    CHECK_FALSE(h.playback(1).m_timeline.m_paused);
}

TEST_CASE("buffering member pauses everyone under pause_all") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1, {{"buffering", "pause_all"}});
    h.join(2, room);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    pb = h.playback(1);
    REQUIRE(pb.m_hold == hold_t::none);

    h.advance_ms(10'000);
    h.report(2, "buffering", pb, 9.5);
    auto held = h.playback(1);
    CHECK(held.m_hold == hold_t::buffering);
    CHECK(held.m_timeline.m_paused);
    CHECK(held.m_timeline.m_position == doctest::Approx(9.6).epsilon(0.01));

    h.report(1, "paused", held, held.m_timeline.m_position);
    CHECK(h.playback(1).m_hold == hold_t::buffering);
    h.report(2, "ready", held, held.m_timeline.m_position);
    auto resumed = h.playback(1);
    CHECK(resumed.m_hold == hold_t::none);
    CHECK_FALSE(resumed.m_timeline.m_paused);
    CHECK(resumed.m_timeline.m_position == doctest::Approx(held.m_timeline.m_position));
}

TEST_CASE("continue policy ignores buffering members") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1, {{"buffering", "continue"}});
    h.join(2, room);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    pb = h.playback(1);
    const auto revision = pb.m_revision;
    h.report(2, "buffering", pb, 1);
    CHECK(h.playback(1).m_revision == revision);
}

TEST_CASE("pause, play and seek commands with stale detection") {
    harness_t h;
    h.connect(1);
    const auto room = h.create_room(1, {{"buffering", "continue"}});
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a"), harness_t::item("b")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.advance_ms(3000);

    h.send(1, {{"type", "pause"}, {"item", "i1"}, {"pos", 2.5}});
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_position == doctest::Approx(2.5));

    h.send(1, {{"type", "seek"}, {"item", "i1"}, {"pos", 50.0}});
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_position == doctest::Approx(50));
    CHECK(pb.m_timeline.m_paused);

    h.send(1, {{"type", "play"}, {"item", "i1"}});
    pb = h.playback(1);
    CHECK_FALSE(pb.m_timeline.m_paused);

    // Команда для другого элемента — устаревшая.
    h.send(1, {{"type", "pause"}, {"item", "i2"}, {"pos", 1.0}});
    CHECK((*h.last(1, "error"))["code"] == "stale");

    // Позиция ограничивается длительностью.
    h.send(1, {{"type", "seek"}, {"item", "i1"}, {"pos", 1000.0}});
    CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(100));
}

TEST_CASE("live_seek: a live stream is rewound on the stream timeline and returns to the edge") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1, {{"buffering", "pause_all"}});
    h.join(2, room);
    const auto features = (*h.last(1, "welcome"))["features"].get<std::vector<std::string>>();
    CHECK(std::ranges::find(features, "live_seek") != features.end());
    json_t live = harness_t::item("https://example.com/live.m3u8", 0);
    live["live"] = true;
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({live, harness_t::item("b")})}});
    auto pb = h.playback(1);
    REQUIRE(pb.m_is_live);
    CHECK_FALSE(pb.m_shifted);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    pb = h.playback(1);
    REQUIRE_FALSE(pb.m_timeline.m_paused);

    // «В эфире» участник, ушедший в буферизацию, комнату не останавливает: живой край у каждого свой.
    h.report(2, "buffering", pb);
    CHECK(h.playback(1).m_hold == hold_t::none);
    h.report(2, "playing", pb);

    // Перемотка эфира — метка времени потока: она не ограничивается длительностью (у эфира её нет).
    h.send(1, {{"type", "seek"}, {"item", "i1"}, {"pos", 66001.5}});
    pb = h.playback(2);
    CHECK(pb.m_shifted);
    CHECK(pb.m_hold == hold_t::buffering); // все перематываются и стартуют вместе
    CHECK(pb.m_timeline.m_position == doctest::Approx(66001.5));
    h.report(1, "ready", pb, 66001.5);
    h.report(2, "ready", pb, 66001.5);
    pb = h.playback(1);
    CHECK(pb.m_hold == hold_t::none);
    CHECK_FALSE(pb.m_timeline.m_paused);

    // Отмотанный эфир синхронизируется как видео: буферизация участника держит комнату, пауза — с позицией.
    h.advance_ms(5000);
    h.report(2, "buffering", pb, 66006.0);
    CHECK(h.playback(1).m_hold == hold_t::buffering);
    h.send(1, {{"type", "pause"}, {"item", "i1"}, {"pos", 66010.0}});
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_position == doctest::Approx(66010.0));
    CHECK(pb.m_shifted);

    // «К эфиру» для всех: позиция снова не синхронизируется, пауза сохраняется.
    h.send(2, {{"type", "seek"}, {"item", "i1"}, {"edge", true}});
    pb = h.playback(1);
    CHECK_FALSE(pb.m_shifted);
    CHECK(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_position == doctest::Approx(0));
    h.send(1, {{"type", "pause"}, {"item", "i1"}, {"pos", 12.0}});
    CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0));

    // Смена элемента сбрасывает отмотку; «К эфиру» для видео — ошибка.
    h.send(1, {{"type", "seek"}, {"item", "i1"}, {"pos", 66020.0}});
    REQUIRE(h.playback(1).m_shifted);
    h.send(1, {{"type", "queue_next"}, {"from", "i1"}});
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_item_id == "i2");
    CHECK_FALSE(pb.m_is_live);
    CHECK_FALSE(pb.m_shifted);
    h.send(1, {{"type", "seek"}, {"item", "i2"}, {"edge", true}});
    CHECK((*h.last(1, "error"))["code"] == "bad_message");
}

TEST_CASE("concurrent next requests skip only one item") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.send(1, {{"type", "queue_add"},
               {"items", json_t::array({harness_t::item("a"), harness_t::item("b"), harness_t::item("c")})}});
    h.send(1, {{"type", "queue_next"}, {"from", "i1"}});
    h.send(2, {{"type", "queue_next"}, {"from", "i1"}});
    CHECK(h.playback(1).m_timeline.m_item_id == "i2");
    CHECK((*h.last(2, "error"))["code"] == "stale");
}

TEST_CASE("item_ended advances only near the end") {
    harness_t h;
    h.connect(1);
    h.create_room(1, {{"buffering", "continue"}});
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a", 30), harness_t::item("b")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.advance_ms(1000);
    h.send(1, {{"type", "item_ended"}, {"item", "i1"}});
    CHECK(h.playback(1).m_timeline.m_item_id == "i1"); // ещё далеко от конца
    h.advance_ms(29'000);
    h.send(1, {{"type", "item_ended"}, {"item", "i1"}});
    CHECK(h.playback(1).m_timeline.m_item_id == "i2");
}

TEST_CASE("queue editing: move, remove current, clear") {
    harness_t h;
    h.connect(1);
    h.create_room(1);
    h.send(1, {{"type", "queue_add"},
               {"items", json_t::array({harness_t::item("a"), harness_t::item("b"), harness_t::item("c")})}});
    h.send(1, {{"type", "queue_move"}, {"item", "i3"}, {"index", 0}});
    auto q = h.queue(1);
    REQUIRE(q.m_items.size() == 3);
    CHECK(q.m_items[0].m_id == "i3");

    h.send(1, {{"type", "queue_remove"}, {"item", "i1"}});
    CHECK(h.playback(1).m_timeline.m_item_id == "i2");

    h.send(1, {{"type", "queue_add"}, {"mode", "next"}, {"items", json_t::array({harness_t::item("d")})}});
    q = h.queue(1);
    CHECK(q.m_items[2].m_locator == "d");

    h.send(1, {{"type", "queue_clear"}});
    CHECK(h.queue(1).m_items.empty());
    CHECK(h.playback(1).m_timeline.m_item_id.empty());
}

TEST_CASE("permissions are enforced and owner can grant them") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1, {{"everyone_controls", false}});
    h.join(2, room);
    h.send(2, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");

    h.send(2, {{"type", "kick"}, {"member", "m1"}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");

    h.send(1, {{"type", "set_permissions"}, {"member", "m2"}, {"perms", {{"control", true}, {"queue", true}}}});
    h.send(2, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    CHECK(h.queue(1).m_items.size() == 1);
}

TEST_CASE("reconnect restores membership and state") {
    service_config_t config;
    config.m_resume_grace_ms = 30'000;
    harness_t h(config);
    h.connect(1, "Аня");
    h.connect(2, "Боря");
    const auto room = h.create_room(1);
    h.join(2, room);
    const json_t joined = *h.last(2, "joined");
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});

    h.m_service.disconnect(2, h.m_now_us);
    h.pump();
    CHECK((*h.last(1, "members"))["members"][1]["connected"] == false);

    h.advance_ms(10'000);
    h.connect(3, "Боря");
    h.send(3, {{"type", "resume"}, {"room", room}, {"member_id", joined["member_id"]}, {"token", "bad"}});
    CHECK((*h.last(3, "error"))["code"] == "resume_failed");
    h.send(3, {{"type", "resume"}, {"room", room}, {"member_id", joined["member_id"]}, {"token", joined["token"]}});
    const json_t* resumed = h.last(3, "joined");
    REQUIRE(resumed);
    CHECK((*resumed)["member_id"] == joined["member_id"]);
    CHECK((*resumed)["snapshot"]["queue"]["items"].size() == 1);
    CHECK((*h.last(1, "members"))["members"][1]["connected"] == true);
}

TEST_CASE("grace expiry removes member and transfers ownership") {
    service_config_t config;
    config.m_resume_grace_ms = 5000;
    harness_t h(config);
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.m_service.disconnect(1, h.m_now_us);
    h.pump();
    h.advance_ms(6000);
    const json_t* members = h.last(2, "members");
    REQUIRE(members);
    REQUIRE((*members)["members"].size() == 1);
    CHECK((*members)["members"][0]["id"] == "m2");
    CHECK((*members)["members"][0]["role"] == "owner");
}

TEST_CASE("empty rooms expire") {
    service_config_t config;
    config.m_empty_room_ttl_ms = 1000;
    config.m_resume_grace_ms = 500;
    harness_t h(config);
    h.connect(1);
    h.create_room(1);
    CHECK(h.m_service.room_count() == 1);
    h.m_service.disconnect(1, h.m_now_us);
    h.advance_ms(600);
    h.advance_ms(1500);
    CHECK(h.m_service.room_count() == 0);
}

TEST_CASE("rate limiting and connection limits") {
    service_config_t config;
    config.m_message_burst = 5;
    config.m_message_rate = 1;
    config.m_max_violations = 3;
    config.m_max_sessions_per_ip = 2;
    harness_t h(config);
    h.connect(1);
    for (int i = 0; i < 12; ++i) {
        h.send(1, {{"type", "ping"}, {"t0", i}});
    }
    CHECK(h.last(1, "error"));
    CHECK(std::ranges::find(h.m_closed, session_id_t{1}) != h.m_closed.end());

    CHECK(h.m_service.connect(10, "9.9.9.9", h.m_now_us));
    CHECK(h.m_service.connect(11, "9.9.9.9", h.m_now_us));
    CHECK_FALSE(h.m_service.connect(12, "9.9.9.9", h.m_now_us));
}

TEST_CASE("ping returns server time") {
    harness_t h;
    h.connect(1);
    h.send(1, {{"type", "ping"}, {"t0", 42}});
    const json_t* pong = h.last(1, "pong");
    REQUIRE(pong);
    CHECK((*pong)["t0"] == 42);
    CHECK((*pong)["server_us"] == h.m_now_us);
}

TEST_CASE("room background: owner sets it, everyone receives it, server fills dimensions") {
    harness_t h;
    const std::string known(64, 'a');
    h.m_service.set_asset_lookup([&](std::string_view id) -> std::optional<asset_meta_t> {
        if (id == known) {
            return asset_meta_t{1280, 720};
        }
        return std::nullopt;
    });
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);

    json_t bg = {{"kind", "image"}, {"asset", known}, {"w", 1}, {"h", 1}, {"dim", 0.5}, {"blur", 0.2},
                 {"fit", "contain"}, {"x", 0.0}, {"y", 1.0}, {"origin", "kitty.png"}};
    h.send(1, {{"type", "update_settings"}, {"background", bg}});
    const json_t* settings = h.last(2, "settings");
    REQUIRE(settings);
    auto parsed = parse_room_settings((*settings)["settings"]);
    REQUIRE(parsed);
    CHECK(parsed->m_background.m_kind == background_kind_t::image);
    CHECK(parsed->m_background.m_width == 1280); // не со слов клиента
    CHECK(parsed->m_background.m_fit == background_fit_t::contain);
    CHECK(parsed->m_background.m_origin == "kitty.png");
    CHECK(h.m_service.referenced_assets() == std::set<std::string>{known});

    // Новый участник получает фон вместе со снимком комнаты.
    h.connect(3);
    h.join(3, room);
    auto snapshot = parse_room_snapshot((*h.last(3, "joined"))["snapshot"]);
    REQUIRE(snapshot);
    CHECK(snapshot->m_settings.m_background.m_asset == known);

    // Несуществующий ресурс отклоняется, фон не меняется.
    bg["asset"] = std::string(64, 'b');
    h.send(1, {{"type", "update_settings"}, {"background", bg}});
    CHECK((*h.last(1, "error"))["code"] == "not_found");

    // Права: менять фон может только владелец.
    h.send(2, {{"type", "update_settings"}, {"background", {{"kind", "none"}}}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");

    h.send(1, {{"type", "update_settings"}, {"background", {{"kind", "none"}}}});
    parsed = parse_room_settings((*h.last(2, "settings"))["settings"]);
    REQUIRE(parsed);
    CHECK(parsed->m_background.m_kind == background_kind_t::none);
    CHECK(h.m_service.referenced_assets().empty());
}

TEST_CASE("asset upload authorization requires owner token") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    const json_t owner = *h.last(1, "joined");
    const json_t guest = *h.last(2, "joined");
    CHECK(h.m_service.authorize_owner(room, owner["member_id"].get<std::string>(), owner["token"].get<std::string>()) ==
          auth_result_t::ok);
    CHECK(h.m_service.authorize_owner(room, guest["member_id"].get<std::string>(), guest["token"].get<std::string>()) ==
          auth_result_t::forbidden);
    CHECK(h.m_service.authorize_owner(room, owner["member_id"].get<std::string>(), "wrong") ==
          auth_result_t::unknown_member);
    CHECK(h.m_service.authorize_owner("nope", "m1", "x") == auth_result_t::unknown_member);
}

TEST_CASE("persistent rooms survive being empty and keep their id") {
    service_config_t config;
    config.m_empty_room_ttl_ms = 1000;
    config.m_resume_grace_ms = 500;
    config.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    harness_t h(config);
    CHECK(h.m_service.room_count() == 1);
    h.connect(1);
    h.join(1, "laundry");
    const json_t joined = *h.last(1, "joined");
    CHECK(joined["snapshot"]["settings"]["name"] == "Прачечная");
    CHECK((*h.last(1, "members"))["members"][0]["role"] == "owner"); // первый вошедший — владелец
    h.m_service.disconnect(1, h.m_now_us);
    h.advance_ms(600);
    h.advance_ms(5000);
    CHECK(h.m_service.room_count() == 1);
    h.connect(2);
    h.join(2, "laundry");
    CHECK((*h.last(2, "members"))["members"][0]["role"] == "owner");

    CHECK(parse_persistent_room("abc123:Кино")->m_name == "Кино");
    CHECK(parse_persistent_room("ABC:Кино")->m_id == "abc");
    CHECK_FALSE(parse_persistent_room("bad id:x"));
    CHECK_FALSE(parse_persistent_room("abc:"));
    CHECK_FALSE(parse_persistent_room(":x"));
}

TEST_CASE("owner key lets a member become owner from another device") {
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    harness_t h(config);
    std::vector<std::pair<std::string, std::string>> saved;
    h.m_service.set_owner_key_listener([&](const std::string& room, const std::string& hash) { saved.emplace_back(room, hash); });
    h.connect(1);
    h.join(1, "laundry");
    h.connect(2);
    h.join(2, "laundry");

    h.send(2, {{"type", "claim_owner"}, {"key", "secret"}});
    CHECK((*h.last(2, "error"))["code"] == "not_found"); // ключ не задан

    h.send(2, {{"type", "update_settings"}, {"owner_key", "secret"}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied"); // задаёт только владелец

    h.send(1, {{"type", "update_settings"}, {"owner_key", "secret"}});
    auto settings = parse_room_settings((*h.last(2, "settings"))["settings"]);
    REQUIRE(settings);
    CHECK(settings->m_has_owner_key);
    CHECK(h.last(2, "settings")->dump().find("secret") == std::string::npos); // сам ключ не рассылается
    REQUIRE(saved.size() == 1);
    CHECK(saved[0].first == "laundry");
    CHECK(saved[0].second == "h:secret");

    h.send(2, {{"type", "claim_owner"}, {"key", "wrong"}});
    CHECK((*h.last(2, "error"))["code"] == "wrong_password");
    h.send(2, {{"type", "claim_owner"}, {"key", "secret"}});
    const json_t& members = (*h.last(1, "members"))["members"];
    CHECK(members[0]["role"] == "member");
    CHECK(members[1]["role"] == "owner");

    // Попытки ограничены (как для паролей комнат).
    for (int i = 0; i < 6; ++i) {
        h.send(1, {{"type", "claim_owner"}, {"key", "x"}});
    }
    CHECK((*h.last(1, "error"))["code"] == "rate_limited");
}

TEST_CASE("saved owner key of a persistent room is restored") {
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная", "h:k"}};
    harness_t h(config);
    h.connect(1);
    h.join(1, "laundry");
    CHECK((*h.last(1, "joined"))["snapshot"]["settings"]["has_owner_key"] == true);
    h.connect(2);
    h.join(2, "laundry");
    h.send(2, {{"type", "claim_owner"}, {"key", "k"}});
    CHECK((*h.last(2, "members"))["members"][1]["role"] == "owner");
}

TEST_CASE("settings of a persistent room are reported for saving and restored") {
    const std::string asset(64, 'a');
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    persistent_state_t saved;
    int saves = 0;
    {
        harness_t h(config);
        h.m_service.set_asset_lookup([&](std::string_view id) -> std::optional<asset_meta_t> {
            return id == asset ? std::optional<asset_meta_t>(asset_meta_t{1920, 1080}) : std::nullopt;
        });
        h.m_service.set_state_listener([&](const std::string& room, const persistent_state_t& state) {
            CHECK(room == "laundry");
            saved = state;
            ++saves;
        });
        h.connect(1);
        h.join(1, "laundry");
        h.send(1, {{"type", "update_settings"},
                   {"background", {{"kind", "image"}, {"asset", asset}, {"dim", 0.4}, {"blur", 0.2}}},
                   {"skip_sponsors", true},
                   {"password", "pw"}});
        h.send(1, {{"type", "set_repeat"}, {"mode", "all"}});
        // Обычные комнаты не сохраняются.
        h.connect(2);
        const auto other = h.create_room(2);
        h.send(2, {{"type", "update_settings"}, {"skip_sponsors", true}});
        CHECK(other != "laundry");
    }
    CHECK(saves == 2);
    CHECK(saved.m_settings.m_background.m_asset == asset);
    CHECK(saved.m_settings.m_background.m_width == 1920);
    CHECK(saved.m_settings.m_repeat == repeat_t::all);
    CHECK(saved.m_settings.m_skip_sponsors);
    CHECK(saved.m_password_hash == "h:pw");
    CHECK(saved.m_configured_name == "Прачечная");

    // Через JSON (как на диске) и обратно — без потерь.
    const auto reparsed = parse_persistent_state(json_t::parse(to_json(saved).dump()));
    REQUIRE(reparsed);
    CHECK(*reparsed == saved);

    config.m_persistent_rooms[0].m_saved_state = *reparsed;
    harness_t h(config);
    h.m_service.set_asset_lookup([&](std::string_view id) -> std::optional<asset_meta_t> {
        return id == asset ? std::optional<asset_meta_t>(asset_meta_t{1920, 1080}) : std::nullopt;
    });
    h.connect(1);
    h.join(1, "laundry", "pw"); // пароль тоже восстановлен
    const auto settings = parse_room_settings((*h.last(1, "joined"))["snapshot"]["settings"]);
    REQUIRE(settings);
    CHECK(settings->m_background.m_asset == asset);
    CHECK(settings->m_background.m_dim == doctest::Approx(0.4));
    CHECK(settings->m_repeat == repeat_t::all);
    CHECK(settings->m_skip_sponsors);
    CHECK(settings->m_has_password);
    CHECK(h.m_service.referenced_assets().contains(asset)); // файл фона не удаляется как ненужный
}

TEST_CASE("restored persistent room: --room name wins when changed, missing background is reset") {
    persistent_state_t state;
    state.m_settings.m_name = "Переименовали";
    state.m_configured_name = "Прачечная";
    state.m_settings.m_background.m_kind = background_kind_t::image;
    state.m_settings.m_background.m_asset = std::string(64, 'b');
    state.m_settings.m_has_password = true; // без хеша пароль не включается
    {
        service_config_t config;
        config.m_persistent_rooms = {{"laundry", "Прачечная", {}, state}};
        harness_t h(config);
        h.m_service.set_asset_lookup([](std::string_view) { return std::optional<asset_meta_t>(); });
        h.connect(1);
        h.join(1, "laundry");
        const auto settings = parse_room_settings((*h.last(1, "joined"))["snapshot"]["settings"]);
        REQUIRE(settings);
        CHECK(settings->m_name == "Переименовали");
        CHECK(settings->m_background.m_kind == background_kind_t::none);
        CHECK_FALSE(settings->m_has_password);
        CHECK(h.m_service.referenced_assets().empty());
    }
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Кино", {}, state}};
    harness_t h(config);
    h.connect(1);
    h.join(1, "laundry");
    CHECK((*h.last(1, "joined"))["snapshot"]["settings"]["name"] == "Кино");
}

TEST_CASE("damaged persistent state is rejected") {
    CHECK_FALSE(parse_persistent_state(json_t()));
    CHECK_FALSE(parse_persistent_state(json_t::parse(R"({"version":1})")));
    CHECK_FALSE(parse_persistent_state(json_t::parse(R"({"settings":{"name":"x"}})")));
    CHECK_FALSE(parse_persistent_state(json_t::parse(
        R"({"settings":{"name":"x","visibility":"private","buffering":"pause_all","default_perms":{"control":true,"queue":true},"background":{"kind":"image","asset":"../../etc"}}})")));
    CHECK_FALSE(parse_persistent_state(json_t::parse(
        R"({"settings":{"name":"x","visibility":"private","buffering":"pause_all","default_perms":{"control":true,"queue":true}},"password_hash":7})")));
}

TEST_CASE("welcome lists compatible protocol extensions") {
    harness_t h;
    h.connect(1);
    const json_t* welcome = h.last(1, "welcome");
    REQUIRE(welcome);
    const auto features = (*welcome)["features"].get<std::vector<std::string>>();
    for (const char* name : {"queue_groups", "queue_update", "queue_shuffle", "repeat", "skip_sponsors", "persistent_rooms"}) {
        CHECK(std::ranges::find(features, name) != features.end());
    }
}

TEST_CASE("queue groups survive updates, moves and a second participant resuming") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    const auto joined = *h.last(2, "joined");
    auto a = harness_t::item("a");
    a["group_id"] = "g";
    a["group_title"] = "First";
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({a, harness_t::item("b")})}});
    const auto initial = h.queue(2).m_items;
    REQUIRE(initial.size() == 2);
    CHECK(initial[0].m_group_id == "g");
    CHECK(initial[0].m_group_title == "First");
    CHECK(initial[1].m_group_id.empty());
    CHECK(initial[1].m_group_title.empty());

    a["group_id"] = "new";
    a["group_title"] = "Second";
    h.send(1, {{"type", "queue_update"}, {"item", a}});
    h.send(1, {{"type", "queue_update"}, {"item", harness_t::item("a")}});
    CHECK(h.queue(2).m_items.at(0).m_group_id == "new");
    CHECK(h.queue(2).m_items.at(0).m_group_title == "Second");

    json_t move = {{"type", "queue_move"}, {"item", initial[1].m_id}, {"index", 1}, {"group_id", "new"}};
    h.send(1, move);
    for (auto id : {1, 2}) {
        const auto items = h.queue(id).m_items;
        CHECK(items.at(1).m_group_id == "new");
        CHECK(items.at(1).m_group_title == "Second");
    }
    h.m_service.disconnect(2, h.m_now_us);
    h.pump();
    h.connect(3);
    h.send(3, {{"type", "resume"}, {"room", room}, {"member_id", joined["member_id"]}, {"token", joined["token"]}});
    REQUIRE(h.last(3, "joined"));
    auto snapshot = parse_queue((*h.last(3, "joined"))["snapshot"]["queue"]);
    REQUIRE(snapshot);
    CHECK(snapshot->m_items == h.queue(1).m_items);

    move.erase("group_id");
    move["index"] = 0;
    h.send(1, move);
    CHECK(h.queue(3).m_items.at(0).m_id == initial[1].m_id);
    CHECK(h.queue(3).m_items.at(0).m_group_id == "new");
    move["group_id"] = "";
    h.send(1, move);
    CHECK(h.queue(3).m_items.at(0).m_group_id.empty());
    CHECK(h.queue(3).m_items.at(0).m_group_title.empty());
}

TEST_CASE("queue_update fills in metadata of own placeholder items only") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    // Заготовка без заголовка: сервер подставляет адрес.
    const json_t placeholder = {{"source", "youtube"}, {"locator", "https://www.youtube.com/watch?v=abcdefghijk"}};
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({placeholder})}});
    h.send(2, {{"type", "queue_add"}, {"items", json_t::array({placeholder})}});
    auto q = h.queue(1);
    REQUIRE(q.m_items.size() == 2);
    CHECK(q.m_items[0].m_title == q.m_items[0].m_locator);

    json_t update = placeholder;
    update["title"] = "Настоящее название";
    update["author"] = "Канал";
    update["duration"] = 212.5;
    update["thumbnail"] = "https://i.ytimg.com/vi/abcdefghijk/mqdefault.jpg";
    h.send(1, {{"type", "queue_update"}, {"item", update}});
    q = h.queue(2);
    CHECK(q.m_items[0].m_title == "Настоящее название");
    CHECK(q.m_items[0].m_author == "Канал");
    CHECK(q.m_items[0].m_duration == doctest::Approx(212.5));
    // Элемент другого участника с тем же адресом не меняется.
    CHECK(q.m_items[1].m_title == q.m_items[1].m_locator);

    json_t other = update;
    other["locator"] = "https://www.youtube.com/watch?v=zzzzzzzzzzz";
    h.send(1, {{"type", "queue_update"}, {"item", other}});
    CHECK((*h.last(1, "error"))["code"] == "not_found");

    json_t bad = update;
    bad["thumbnail"] = "file:///etc/passwd";
    h.send(1, {{"type", "queue_update"}, {"item", bad}});
    CHECK((*h.last(1, "error"))["code"] == "bad_message");
}

TEST_CASE("queue_update of the current item can turn it into a live stream") {
    harness_t h;
    h.connect(1);
    h.create_room(1);
    const json_t placeholder = {{"source", "twitch"}, {"locator", "https://www.twitch.tv/channel"}};
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({placeholder})}});
    CHECK_FALSE(h.playback(1).m_is_live);
    json_t update = placeholder;
    update["title"] = "Эфир";
    update["live"] = true;
    h.send(1, {{"type", "queue_update"}, {"item", update}});
    CHECK(h.playback(1).m_is_live);
}

TEST_CASE("queue_shuffle keeps every item and puts the current one first") {
    harness_t h;
    h.connect(1);
    h.create_room(1);
    json_t items = json_t::array();
    for (int i = 0; i < 12; ++i) {
        items.push_back(harness_t::item(std::format("v{}", i)));
    }
    h.send(1, {{"type", "queue_add"}, {"items", items}});
    h.send(1, {{"type", "queue_play"}, {"item", "i5"}});
    h.send(1, {{"type", "queue_shuffle"}});
    const auto q = h.queue(1);
    REQUIRE(q.m_items.size() == 12);
    CHECK(q.m_items[0].m_id == "i5");
    std::set<std::string> ids;
    for (const auto& item : q.m_items) {
        ids.insert(item.m_id);
    }
    CHECK(ids.size() == 12);
    CHECK(h.playback(1).m_timeline.m_item_id == "i5");
}

TEST_CASE("repeat: control permission, whole queue wraps, single item restarts") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1, {{"buffering", "continue"}, {"everyone_controls", false}});
    h.join(2, room);
    h.send(2, {{"type", "set_repeat"}, {"mode", "all"}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");
    h.send(1, {{"type", "set_repeat"}, {"mode", "sometimes"}});
    CHECK((*h.last(1, "error"))["code"] == "bad_message");

    h.send(1, {{"type", "set_repeat"}, {"mode", "all"}});
    REQUIRE(h.last(2, "settings"));
    CHECK((*h.last(2, "settings"))["settings"]["repeat"] == "all");

    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a", 10), harness_t::item("b", 10)})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    h.send(1, {{"type", "queue_next"}, {"from", "i1"}});
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_item_id == "i2");
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    h.advance_ms(11'000);
    h.send(1, {{"type", "item_ended"}, {"item", "i2"}});
    CHECK(h.playback(1).m_timeline.m_item_id == "i1"); // после последнего — снова первый

    h.send(1, {{"type", "set_repeat"}, {"mode", "one"}});
    pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    h.advance_ms(11'000);
    h.send(1, {{"type", "item_ended"}, {"item", "i1"}});
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_item_id == "i1");
    CHECK_FALSE(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_position == doctest::Approx(0.0));
    // Ручное «следующее» при повторе одного элемента всё равно переходит дальше.
    h.send(1, {{"type", "queue_next"}, {"from", "i1"}});
    CHECK(h.playback(1).m_timeline.m_item_id == "i2");
}

TEST_CASE("owner toggles sponsor skipping for the room") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.send(2, {{"type", "update_settings"}, {"skip_sponsors", true}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");
    h.send(1, {{"type", "update_settings"}, {"skip_sponsors", true}});
    REQUIRE(h.last(2, "settings"));
    auto settings = parse_room_settings((*h.last(2, "settings"))["settings"]);
    REQUIRE(settings);
    CHECK(settings->m_skip_sponsors);
}

namespace {

struct companion_t {
    std::string m_room;
    std::string m_member;
    std::string m_token;
};

std::string request_code(harness_t& h, session_id_t member) {
    h.send(member, {{"type", "companion_code"}});
    const json_t* reply = h.last(member, "companion_code");
    REQUIRE(reply);
    return (*reply)["code"].get<std::string>();
}

companion_t pair(harness_t& h, session_id_t extension, const std::string& code) {
    h.send(extension, {{"type", "companion_pair"}, {"code", code}});
    const json_t* reply = h.last(extension, "companion_token");
    REQUIRE(reply);
    return {(*reply)["room"].get<std::string>(), (*reply)["member_id"].get<std::string>(),
            (*reply)["token"].get<std::string>()};
}

void auth(harness_t& h, session_id_t extension, const companion_t& c) {
    h.send(extension, {{"type", "companion_auth"}, {"room", c.m_room}, {"member_id", c.m_member}, {"token", c.m_token}});
}

const json_t* member_json(const harness_t& h, session_id_t observer, const std::string& id) {
    const json_t* members = h.last(observer, "members");
    if (!members) {
        return nullptr;
    }
    for (const auto& m : (*members)["members"]) {
        if (m["id"] == id) {
            return &m;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("browser extension pairs with a single-use code and gets the issuer's permissions") {
    harness_t h;
    h.connect(1, "Аня");
    const std::string room = h.create_room(1, {{"everyone_controls", false}});
    h.connect(2, "Борис");
    h.join(2, room);
    h.connect(10, "ext");

    const std::string code = request_code(h, 2);
    CHECK(code.size() == 9);
    CHECK(code[4] == '-');
    std::string typed = code;
    std::erase(typed, '-');
    for (auto& c : typed) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const companion_t c = pair(h, 10, typed);
    CHECK(c.m_room == room);
    CHECK(c.m_token.size() == 64);

    const json_t* info = member_json(h, 1, c.m_member);
    REQUIRE(info);
    CHECK((*info)["companion"] == true);
    CHECK((*info)["connected"] == false);
    CHECK((*info)["name"] == "Борис (браузер)");
    CHECK((*info)["perms"]["control"] == false);
    CHECK((*info)["perms"]["queue"] == false);

    h.connect(11, "ext2");
    h.send(11, {{"type", "companion_pair"}, {"code", code}});
    REQUIRE(h.last(11, "error"));
    CHECK((*h.last(11, "error"))["code"] == "unauthorized");
}

TEST_CASE("owner's extension can edit the queue; request_id is acknowledged once") {
    harness_t h;
    h.connect(1, "Аня");
    const std::string room = h.create_room(1);
    h.connect(10, "ext");
    const companion_t c = pair(h, 10, request_code(h, 1));
    auth(h, 10, c);
    const json_t* joined = h.last(10, "joined");
    REQUIRE(joined);
    CHECK((*joined)["member_id"] == c.m_member);
    CHECK((*joined)["snapshot"]["room"] == room);

    const json_t add = {{"type", "queue_add"}, {"items", {harness_t::item("https://a/1.mp4")}}, {"mode", "end"},
                        {"request_id", "r1"}, {"seq", 7}};
    h.send(10, add);
    const json_t* ack = h.last(10, "ack");
    REQUIRE(ack);
    CHECK((*ack)["request_id"] == "r1");
    CHECK((*ack)["seq"] == 7);
    CHECK((*ack)["items"].size() == 1);
    CHECK(h.queue(1).m_items.size() == 1);
    CHECK(h.queue(1).m_items[0].m_added_by == c.m_member);

    h.send(10, add);
    CHECK(h.count(10, "ack") == 2);
    CHECK((*h.last(10, "ack"))["duplicate"] == true);
    CHECK(h.queue(1).m_items.size() == 1);

    h.send(1, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/2.mp4")}}});
    CHECK(h.count(1, "ack") == 0);
}

TEST_CASE("queue_add with unique skips items that are already in the queue") {
    harness_t h;
    h.connect(1, "Аня");
    h.create_room(1);
    h.send(1, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/1.mp4"), harness_t::item("https://a/2.mp4")}}});
    h.send(1, {{"type", "queue_add"},
               {"items", {harness_t::item("https://a/2.mp4"), harness_t::item("https://a/3.mp4")}},
               {"unique", true},
               {"request_id", "u1"}});
    CHECK(h.queue(1).m_items.size() == 3);
    CHECK((*h.last(1, "ack"))["existing"].size() == 1);

    h.send(1, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/3.mp4")}}, {"unique", true}, {"seq", 3}});
    REQUIRE(h.last(1, "error"));
    CHECK((*h.last(1, "error"))["code"] == "duplicate");
    CHECK(h.queue(1).m_items.size() == 3);

    h.send(1, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/3.mp4")}}, {"unique", true}, {"mode", "play"}});
    CHECK(h.queue(1).m_items.size() == 3);
    CHECK(h.playback(1).m_timeline.m_item_id == h.queue(1).m_items[2].m_id);
}

TEST_CASE("browser extension does not take part in synchronization or presence") {
    harness_t h;
    h.connect(1, "Аня");
    const std::string room = h.create_room(1, {{"visibility", "public"}});
    h.connect(10, "ext");
    const companion_t c = pair(h, 10, request_code(h, 1));
    auth(h, 10, c);

    h.send(10, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/1.mp4")}}});
    const playback_t loading = h.playback(1);
    CHECK(loading.m_hold == hold_t::loading);
    h.report(1, "ready", loading);
    CHECK(h.playback(1).m_hold == hold_t::none);
    CHECK_FALSE(h.playback(1).m_timeline.m_paused);

    h.connect(3, "guest");
    h.send(3, {{"type", "list_rooms"}});
    REQUIRE(h.last(3, "room_list"));
    CHECK((*h.last(3, "room_list"))["rooms"][0]["members"] == 1);

    h.send(10, {{"type", "status"}, {"status", {{"state", "ready"}, {"item", ""}, {"pos", 0}, {"rev", 0}}}});
    CHECK((*h.last(10, "error"))["code"] == "permission_denied");
    h.send(10, {{"type", "claim_owner"}, {"key", "x"}});
    CHECK(h.count(10, "error") == 2);
    h.send(1, {{"type", "transfer_owner"}, {"member", c.m_member}});
    CHECK((*h.last(1, "error"))["code"] == "permission_denied");

    h.send(1, {{"type", "leave_room"}});
    h.connect(4, "Вера");
    h.join(4, room);
    const json_t* newcomer = h.last(4, "joined");
    std::string owner;
    for (const auto& m : (*newcomer)["snapshot"]["members"]) {
        if (m["role"] == "owner") {
            owner = m["id"].get<std::string>();
        }
    }
    CHECK(owner == (*newcomer)["member_id"].get<std::string>());
}

TEST_CASE("browser extension follows permission changes, kick and self-revocation") {
    harness_t h;
    h.connect(1, "Аня");
    const std::string room = h.create_room(1, {{"everyone_controls", false}});
    h.connect(2, "Борис");
    h.join(2, room);
    h.connect(10, "ext");
    const companion_t c = pair(h, 10, request_code(h, 2));
    auth(h, 10, c);

    h.send(10, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/1.mp4")}}, {"seq", 1}});
    CHECK((*h.last(10, "error"))["code"] == "permission_denied");
    h.send(1, {{"type", "set_permissions"}, {"member", c.m_member}, {"perms", {{"control", false}, {"queue", true}}}});
    h.send(10, {{"type", "queue_add"}, {"items", {harness_t::item("https://a/1.mp4")}}, {"request_id", "a"}});
    CHECK(h.last(10, "ack"));

    h.send(1, {{"type", "kick"}, {"member", c.m_member}});
    CHECK(h.last(10, "kicked"));
    CHECK_FALSE(member_json(h, 1, c.m_member));
    h.connect(11, "ext");
    auth(h, 11, c);
    CHECK((*h.last(11, "error"))["code"] == "unauthorized");

    h.connect(12, "ext");
    const companion_t c2 = pair(h, 12, request_code(h, 2));
    auth(h, 12, c2);
    h.send(12, {{"type", "companion_revoke"}});
    CHECK(h.last(12, "left"));
    CHECK_FALSE(member_json(h, 1, c2.m_member));
    auth(h, 12, c2);
    CHECK((*h.last(12, "error"))["code"] == "unauthorized");
}

TEST_CASE("browser extension access cannot be used through resume and expires when unused") {
    service_config_t config;
    config.m_companion_idle_ttl_ms = 60'000;
    harness_t h(config);
    h.connect(1, "Аня");
    const std::string room = h.create_room(1);
    h.connect(10, "ext");
    const companion_t c = pair(h, 10, request_code(h, 1));

    h.send(10, {{"type", "resume"}, {"room", room}, {"member_id", c.m_member}, {"token", ""}});
    CHECK((*h.last(10, "error"))["code"] == "resume_failed");
    h.send(10, {{"type", "companion_auth"}, {"room", room}, {"member_id", c.m_member}, {"token", "bad"}});
    CHECK((*h.last(10, "error"))["code"] == "unauthorized");

    h.advance_ms(50'000);
    auth(h, 10, c);
    REQUIRE(h.last(10, "joined"));
    h.send(10, {{"type", "leave_room"}});
    CHECK(member_json(h, 1, c.m_member));
    h.advance_ms(50'000);
    CHECK(member_json(h, 1, c.m_member));
    h.advance_ms(20'000);
    CHECK_FALSE(member_json(h, 1, c.m_member));
    auth(h, 10, c);
    CHECK((*h.last(10, "error"))["code"] == "unauthorized");
}

TEST_CASE("pairing codes expire and wrong codes are rate limited") {
    service_config_t config;
    config.m_pairing_code_ttl_ms = 10'000;
    harness_t h(config);
    h.connect(1, "Аня");
    h.create_room(1);
    const std::string code = request_code(h, 1);
    h.advance_ms(11'000);
    h.connect(10, "ext");
    h.send(10, {{"type", "companion_pair"}, {"code", code}});
    CHECK((*h.last(10, "error"))["code"] == "unauthorized");
    for (int i = 0; i < 6; ++i) {
        h.send(10, {{"type", "companion_pair"}, {"code", "0000-0000"}});
    }
    CHECK((*h.last(10, "error"))["code"] == "rate_limited");
}

TEST_CASE("browser extension access of a persistent room survives a server restart") {
    service_config_t config;
    config.m_persistent_rooms = {persistent_room_t{"main", "Main"}};
    std::vector<companion_record_t> saved;
    companion_t c;
    {
        harness_t h(config);
        h.m_service.set_companion_listener(
            [&](const std::string& room, const std::vector<companion_record_t>& records) {
                CHECK(room == "main");
                saved = records;
            });
        h.connect(1, "Аня");
        h.join(1, "main");
        h.connect(10, "ext");
        c = pair(h, 10, request_code(h, 1));
        REQUIRE(saved.size() == 1);
        CHECK(saved[0].m_member_id == c.m_member);
        CHECK(saved[0].m_token_hash.size() == 64);
        CHECK(saved[0].m_token_hash != c.m_token);
        auto parsed = parse_companion_record(to_json(saved[0]));
        REQUIRE(parsed);
        CHECK(*parsed == saved[0]);
    }
    config.m_persistent_rooms[0].m_companions = saved;
    harness_t h(config);
    h.connect(10, "ext");
    auth(h, 10, c);
    REQUIRE(h.last(10, "joined"));
    h.connect(1, "Аня");
    h.join(1, "main");
    CHECK((*h.last(1, "joined"))["member_id"] != c.m_member);
    for (const auto& m : (*h.last(1, "joined"))["snapshot"]["members"]) {
        if (m["id"] == (*h.last(1, "joined"))["member_id"]) {
            CHECK(m["role"] == "owner");
        }
    }
}

TEST_CASE("member list shows the client version from hello") {
    harness_t h;
    REQUIRE(h.m_service.connect(1, "10.0.0.1", h.m_now_us));
    h.send(1, {{"type", "hello"}, {"protocol", 1}, {"name", "Аня"}, {"client", "pshonhub/0.4.1<script>"}});
    const auto room = h.create_room(1);
    auto members = (*h.last(1, "joined"))["snapshot"]["members"];
    REQUIRE(members.size() == 1);
    CHECK(members[0]["client"] == "pshonhub/0.4.1script"); // лишние символы отброшены
    // Клиент без версии (старый) — поля нет.
    h.connect(2);
    h.join(2, room);
    members = (*h.last(1, "members"))["members"];
    REQUIRE(members.size() == 2);
    CHECK_FALSE(members[1].contains("client"));

    // Обновился и вернулся в комнату тем же членством — версия новая.
    const auto joined = *h.last(1, "joined");
    h.m_service.disconnect(1, h.m_now_us);
    REQUIRE(h.m_service.connect(3, "10.0.0.1", h.m_now_us));
    h.send(3, {{"type", "hello"}, {"protocol", 1}, {"name", "Аня"}, {"client", "pshonhub/0.5.0"}});
    h.send(3, {{"type", "resume"}, {"room", room}, {"member_id", joined["member_id"]}, {"token", joined["token"]}});
    members = (*h.last(2, "members"))["members"];
    CHECK(members[0]["client"] == "pshonhub/0.5.0");
}

TEST_CASE("member status carries the error text to other members") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    const auto pb = h.playback(1);
    h.send(2, {{"type", "status"},
               {"status", {{"state", "error"}, {"item", pb.m_timeline.m_item_id}, {"rev", pb.m_revision},
                           {"error", "Видео недоступно"}}}});
    const json_t* status = h.last(1, "member_status");
    REQUIRE(status);
    CHECK((*status)["status"]["error"] == "Видео недоступно");
    // Слишком длинный текст — некорректный статус, он отбрасывается.
    h.send(2, {{"type", "status"},
               {"status", {{"state", "error"}, {"item", pb.m_timeline.m_item_id}, {"rev", pb.m_revision},
                           {"error", std::string(limits::k_max_status_error + 1, 'x')}}}});
    CHECK((*h.last(1, "member_status"))["status"]["error"] == "Видео недоступно");
}

TEST_CASE("reload: everyone reloads the current item and the room waits for all") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1, {{"everyone_controls", false}});
    h.join(2, room);
    const auto features = (*h.last(1, "welcome"))["features"].get<std::vector<std::string>>();
    CHECK(std::ranges::find(features, "reload") != features.end());

    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    h.send(1, {{"type", "play"}, {"item", "i1"}});
    pb = h.playback(1);
    h.report(1, "playing", pb);
    h.report(2, "playing", pb);
    h.advance_ms(30'000);

    // Без права управления — отказ; устаревший элемент — stale.
    h.send(2, {{"type", "reload"}, {"item", "i1"}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");
    h.send(1, {{"type", "reload"}, {"item", "i9"}});
    CHECK((*h.last(1, "error"))["code"] == "stale");

    const size_t playbacks = h.count(2, "playback");
    h.send(1, {{"type", "reload"}, {"item", "i1"}});
    const json_t* reload = h.last(2, "reload");
    REQUIRE(reload);
    CHECK((*reload)["item"] == "i1");
    CHECK((*reload)["by"] == "m1");
    REQUIRE(h.last(1, "reload")); // нажавший тоже перезагружается
    // reload приходит раньше playback с удержанием.
    const auto& inbox = h.m_inbox[2];
    const auto reload_at = std::ranges::find_if(inbox, [](const json_t& m) { return m["type"] == "reload"; });
    CHECK(std::find_if(reload_at, inbox.end(), [](const json_t& m) { return m["type"] == "playback"; }) != inbox.end());
    CHECK(h.count(2, "playback") == playbacks + 1);
    pb = h.playback(2);
    CHECK(pb.m_hold == hold_t::loading);
    CHECK(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_position == doctest::Approx(30.0).epsilon(0.02)); // та же позиция

    // Пока не готовы все — удержание; потом продолжают вместе.
    h.report(1, "ready", pb, 30);
    CHECK(h.playback(1).m_hold == hold_t::loading);
    h.report(2, "ready", pb, 30);
    pb = h.playback(1);
    CHECK(pb.m_hold == hold_t::none);
    CHECK_FALSE(pb.m_timeline.m_paused);
}

TEST_CASE("reload of a paused item keeps it paused") {
    harness_t h;
    h.connect(1);
    h.create_room(1);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.send(1, {{"type", "pause"}, {"item", "i1"}, {"pos", 12.0}});
    REQUIRE(h.playback(1).m_timeline.m_paused);
    h.send(1, {{"type", "reload"}, {"item", "i1"}});
    pb = h.playback(1);
    CHECK(pb.m_hold == hold_t::loading);
    h.report(1, "ready", pb, 12);
    pb = h.playback(1);
    CHECK(pb.m_hold == hold_t::none);
    CHECK(pb.m_timeline.m_paused);
    CHECK(pb.m_timeline.m_position == doctest::Approx(12.0));
}

TEST_CASE("persistent room keeps its queue and position across a restart") {
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    persistent_state_t saved;
    int saves = 0;
    {
        harness_t h(config);
        h.m_service.set_state_listener([&](const std::string&, const persistent_state_t& state) {
            saved = state;
            ++saves;
        });
        h.connect(1);
        h.join(1, "laundry");
        h.send(1, {{"type", "queue_add"},
                   {"items", json_t::array({harness_t::item("a", 600), harness_t::item("b", 600),
                                            harness_t::item("c", 600)})}});
        // Изменения очереди сохраняются не сразу, а пачкой.
        CHECK(saves == 0);
        h.advance_ms(2'500);
        CHECK(saves == 1);
        CHECK(saved.m_queue.m_items.size() == 3);
        CHECK(saved.m_current_item == "i1");
        CHECK(saved.m_queue.m_items[0].m_added_by.empty());

        h.send(1, {{"type", "queue_play"}, {"item", "i2"}});
        auto pb = h.playback(1);
        h.report(1, "ready", pb);
        h.send(1, {{"type", "play"}, {"item", "i2"}});
        pb = h.playback(1);
        h.report(1, "playing", pb);
        // Во время воспроизведения позиция сохраняется и без изменений.
        h.advance_ms(35'000);
        CHECK(saved.m_current_item == "i2");
        CHECK(saved.m_position > 30.0);
        h.advance_ms(10'000);
        h.m_service.flush_state(h.m_now_us); // остановка сервера
        CHECK(saved.m_position == doctest::Approx(45.0).epsilon(0.03));
        h.send(1, {{"type", "set_rate"}, {"item", "i2"}, {"rate", 1.5}});
        h.m_service.flush_state(h.m_now_us);
        CHECK(saved.m_rate == doctest::Approx(1.5));
    }

    // Как на диске: JSON и обратно.
    const auto reparsed = parse_persistent_state(json_t::parse(to_json(saved).dump()));
    REQUIRE(reparsed);
    CHECK(*reparsed == saved);
    config.m_persistent_rooms[0].m_saved_state = *reparsed;

    harness_t h(config);
    h.connect(1);
    h.join(1, "laundry");
    const json_t snapshot = (*h.last(1, "joined"))["snapshot"];
    const auto queue = parse_queue(snapshot["queue"]);
    REQUIRE(queue);
    REQUIRE(queue->m_items.size() == 3);
    CHECK(queue->m_items[1].m_id == "i2");
    const auto pb = parse_playback(snapshot["playback"]);
    REQUIRE(pb);
    CHECK(pb->m_timeline.m_item_id == "i2");
    CHECK(pb->m_timeline.m_paused); // после перезапуска — пауза, продолжит кто-то из участников
    CHECK(pb->m_timeline.m_position == doctest::Approx(45.0).epsilon(0.03));
    CHECK(pb->m_timeline.m_rate == doctest::Approx(1.5));
    CHECK(pb->m_hold == hold_t::none);
    // Новые элементы получают номера после сохранённых.
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("d")})}});
    CHECK(h.queue(1).m_items.back().m_id == "i4");
    // Продолжить с сохранённой позиции.
    h.report(1, "ready", *pb, pb->m_timeline.m_position);
    h.send(1, {{"type", "play"}, {"item", "i2"}});
    CHECK_FALSE(h.playback(1).m_timeline.m_paused);
}

TEST_CASE("saved state of version 1 and a damaged queue still restore the settings") {
    const json_t settings = json_t::parse(
        R"({"name":"x","visibility":"private","buffering":"pause_all","default_perms":{"control":true,"queue":true},"repeat":"all"})");
    auto v1 = parse_persistent_state({{"version", 1}, {"settings", settings}});
    REQUIRE(v1);
    CHECK(v1->m_queue.m_items.empty());
    CHECK(v1->m_current_item.empty());
    CHECK(v1->m_settings.m_repeat == repeat_t::all);

    const json_t item = {{"id", "i1"}, {"source", "direct"}, {"locator", "a"}, {"duration", 5}};
    // Повторяющиеся id — очередь отбрасывается целиком, настройки остаются.
    auto dup = parse_persistent_state(
        {{"settings", settings}, {"queue", {{"rev", 3}, {"items", json_t::array({item, item})}}}});
    REQUIRE(dup);
    CHECK(dup->m_queue.m_items.empty());
    // Элемент без locator — тоже.
    auto bad = parse_persistent_state(
        {{"settings", settings}, {"queue", {{"rev", 3}, {"items", json_t::array({{{"id", "i1"}, {"source", "d"}}})}}}});
    REQUIRE(bad);
    CHECK(bad->m_queue.m_items.empty());

    // Текущий элемент, которого нет в очереди, не выбирается.
    persistent_state_t state;
    state.m_settings = *parse_room_settings(settings);
    state.m_queue.m_items.push_back(*parse_media_item(item));
    state.m_current_item = "i7";
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная", {}, state}};
    harness_t h(config);
    h.connect(1);
    h.join(1, "laundry");
    CHECK((*h.last(1, "joined"))["snapshot"]["playback"]["timeline"]["item"] == "");
    CHECK((*h.last(1, "joined"))["snapshot"]["queue"]["items"].size() == 1);
}

namespace {

std::string start_stream(harness_t& h, session_id_t id, json_t extra = json_t::object()) {
    json_t m = {{"type", "stream_start"}, {"name", "Экран"}, {"w", 1920}, {"h", 1080}, {"fps", 60}, {"codec", "hevc"}};
    m.update(extra);
    h.send(id, m);
    const json_t* started = h.last(id, "stream_started");
    REQUIRE(started);
    return (*started)["stream"].get<std::string>();
}

json_t streams(const harness_t& h, session_id_t id) {
    const json_t* m = h.last(id, "streams");
    REQUIRE(m);
    return (*m)["streams"];
}

} // namespace

TEST_CASE("live: stream lifecycle, sessions and signaling between owner and viewer only") {
    service_config_t config;
    config.m_stun_port = 8787;
    harness_t h(config);
    h.connect(1, "Аня");
    h.connect(2, "Боря");
    h.connect(3, "Вера");
    const auto room = h.create_room(1);
    h.join(2, room);
    h.join(3, room);
    CHECK(streams(h, 2).empty());

    const std::string id = start_stream(h, 1, {{"seq", 41}});
    CHECK((*h.last(1, "stream_started"))["seq"] == 41);
    const json_t* session = h.last(1, "stream_session");
    REQUIRE(session);
    CHECK((*session)["stream"] == id);
    REQUIRE((*session)["ice"].size() == 1);
    CHECK((*session)["ice"][0]["urls"] == "stun::8787");
    auto list = streams(h, 3);
    REQUIRE(list.size() == 1);
    CHECK(list[0]["owner"] == "m1");
    CHECK(list[0]["codec"] == "hevc");
    CHECK(list[0]["w"] == 1920);

    h.send(2, {{"type", "stream_watch"},
               {"seq", 17},
               {"stream", id},
               {"decode", json_t::array({{{"codec", "av1"}, {"hw", true}}, {{"codec", "h264"}, {"hw", true}}})}});
    REQUIRE(h.last(2, "stream_session"));
    CHECK((*h.last(2, "stream_session"))["seq"] == 17);
    CHECK_FALSE(h.last(1, "stream_session")->contains("seq"));
    const json_t* viewer = h.last(1, "stream_viewer");
    REQUIRE(viewer);
    CHECK((*viewer)["viewer"] == "m2");
    CHECK((*viewer)["on"] == true);
    CHECK((*viewer)["decode"].size() == 2);
    CHECK(streams(h, 3)[0]["viewers"] == json_t::array({"m2"}));

    // Предложение от автора зрителю и ответ обратно; адресат ответа — всегда автор.
    h.send(1, {{"type", "stream_signal"}, {"stream", id}, {"to", "m2"}, {"data", {{"sdp", "offer"}}}});
    const json_t* offer = h.last(2, "stream_signal");
    REQUIRE(offer);
    CHECK((*offer)["from"] == "m1");
    CHECK((*offer)["data"]["sdp"] == "offer");
    h.send(2, {{"type", "stream_signal"}, {"stream", id}, {"to", "m3"}, {"data", {{"sdp", "answer"}}}});
    REQUIRE(h.last(1, "stream_signal"));
    CHECK((*h.last(1, "stream_signal"))["data"]["sdp"] == "answer");
    CHECK(h.count(3, "stream_signal") == 0);

    // Посторонний участник не может ни слать, ни получать сигнализацию.
    h.send(3, {{"type", "stream_signal"}, {"stream", id}, {"to", "m1"}, {"data", {{"x", 1}}}});
    CHECK((*h.last(3, "error"))["code"] == "permission_denied");
    h.send(1, {{"type", "stream_signal"}, {"stream", id}, {"to", "m3"}, {"data", {{"x", 1}}}});
    CHECK((*h.last(1, "error"))["code"] == "permission_denied");
    CHECK(h.count(3, "stream_signal") == 0);

    h.send(1, {{"type", "stream_signal"}, {"stream", id}, {"to", "m2"}, {"data", {{"big", std::string(20'000, 'x')}}}});
    CHECK((*h.last(1, "error"))["code"] == "limit");

    h.send(2, {{"type", "stream_unwatch"}, {"stream", id}});
    CHECK(streams(h, 1)[0]["viewers"].empty());
    h.send(2, {{"type", "stream_signal"}, {"stream", id}, {"data", {{"x", 1}}}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");

    h.send(2, {{"type", "stream_watch"}, {"stream", id}, {"audio_only", true}});
    CHECK((*h.last(1, "stream_viewer"))["audio_only"] == true);

    h.send(1, {{"type", "stream_update"}, {"stream", id}, {"codec", "av1"}, {"hdr", true}});
    CHECK(streams(h, 3)[0]["codec"] == "av1");
    CHECK(streams(h, 3)[0]["hdr"] == true);
    h.send(2, {{"type", "stream_update"}, {"stream", id}, {"codec", "h264"}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");

    h.send(3, {{"type", "stream_stop"}, {"stream", id}});
    CHECK((*h.last(3, "error"))["code"] == "permission_denied");
    h.send(1, {{"type", "stream_stop"}, {"stream", id}});
    REQUIRE(h.last(2, "stream_ended"));
    REQUIRE(h.last(1, "stream_ended"));
    CHECK(h.count(3, "stream_ended") == 0);
    CHECK(streams(h, 3).empty());
}

TEST_CASE("live: validation and limits") {
    service_config_t config;
    config.m_max_streams_per_member = 1;
    config.m_max_streams_per_room = 1;
    config.m_max_viewers_per_stream = 1;
    harness_t h(config);
    h.connect(1);
    h.connect(2);
    h.connect(3);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.join(3, room);

    h.send(1, {{"type", "stream_start"}, {"codec", "vp8"}});
    CHECK((*h.last(1, "error"))["code"] == "bad_message");
    h.send(1, {{"type", "stream_start"}, {"w", 100'000}});
    CHECK((*h.last(1, "error"))["code"] == "bad_message");

    const std::string id = start_stream(h, 1);
    h.send(1, {{"type", "stream_start"}, {"seq", 4}});
    CHECK((*h.last(1, "error"))["code"] == "limit");
    CHECK((*h.last(1, "error"))["seq"] == 4);
    h.send(3, {{"type", "stream_start"}, {"seq", 5}});
    CHECK((*h.last(3, "error"))["code"] == "limit");
    CHECK((*h.last(3, "error"))["seq"] == 5);
    CHECK(streams(h, 1).size() == 1);

    h.send(1, {{"type", "stream_watch"}, {"stream", id}});
    CHECK((*h.last(1, "error"))["code"] == "bad_message");
    h.send(2, {{"type", "stream_watch"}, {"stream", "nope"}});
    CHECK((*h.last(2, "error"))["code"] == "not_found");
    h.send(2, {{"type", "stream_watch"}, {"stream", id}, {"decode", json_t::array({{{"codec", "mpeg2"}}})}});
    CHECK((*h.last(2, "error"))["code"] == "bad_message");

    h.send(2, {{"type", "stream_watch"}, {"stream", id}});
    h.send(3, {{"type", "stream_watch"}, {"stream", id}, {"seq", 7}});
    CHECK((*h.last(3, "error"))["code"] == "limit");
    CHECK((*h.last(3, "error"))["seq"] == 7);
    // Повторный запрос того же зрителя (новое соединение) не упирается в лимит.
    h.send(2, {{"type", "stream_watch"}, {"stream", id}});
    CHECK(h.count(2, "error") == 2);
    CHECK(h.count(2, "stream_session") == 2);
    CHECK(h.count(1, "stream_session") == 3); // при старте и на каждый запрос зрителя
    CHECK(streams(h, 1)[0]["viewers"].size() == 1);
}

TEST_CASE("live: stream permission, room owner moderation, leave and kick end streams") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    h.connect(3);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.join(3, room);

    const std::string a = start_stream(h, 2);
    h.send(3, {{"type", "stream_watch"}, {"stream", a}});
    h.send(1, {{"type", "set_permissions"},
               {"member", "m2"},
               {"perms", {{"control", true}, {"queue", true}, {"stream", false}}}});
    REQUIRE(h.last(3, "stream_ended"));
    CHECK(streams(h, 1).empty());
    h.send(2, {{"type", "stream_start"}, {"seq", 5}});
    CHECK((*h.last(2, "error"))["code"] == "permission_denied");
    CHECK((*h.last(2, "error"))["seq"] == 5);

    const std::string b = start_stream(h, 3);
    h.send(2, {{"type", "stream_watch"}, {"stream", b}});
    h.send(1, {{"type", "stream_stop"}, {"stream", b}});
    CHECK((*h.last(2, "stream_ended"))["stream"] == b);
    CHECK((*h.last(3, "stream_ended"))["stream"] == b);

    const std::string c = start_stream(h, 3);
    h.send(2, {{"type", "stream_watch"}, {"stream", c}});
    h.send(2, {{"type", "leave_room"}});
    CHECK(streams(h, 1)[0]["viewers"].empty());
    h.send(1, {{"type", "kick"}, {"member", "m3"}});
    CHECK(streams(h, 1).empty());
}

TEST_CASE("live: queue item points to a stream and ending the stream returns to the previous item") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a"), harness_t::item("b")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    h.advance_ms(10'000);
    REQUIRE_FALSE(h.playback(1).m_timeline.m_paused);

    const std::string id = start_stream(h, 2, {{"name", "Игра"}});
    h.send(1, {{"type", "queue_add"},
               {"items", json_t::array({{{"source", "live"}, {"locator", "stream:missing"}}})}});
    CHECK((*h.last(1, "error"))["code"] == "not_found");
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({{{"source", "live"}, {"locator", "stream:" + id}}})}});
    const auto queue = h.queue(1);
    REQUIRE(queue.m_items.size() == 3);
    const auto& live = queue.m_items[2];
    CHECK(live.m_is_live);
    CHECK(live.m_title == "Игра");
    CHECK(live.m_duration == 0);

    const double before = h.playback(1).m_timeline.position_at(h.now_ms());
    h.send(1, {{"type", "queue_play"}, {"item", live.m_id}});
    CHECK(h.playback(1).m_timeline.m_item_id == live.m_id);
    h.advance_ms(3000);

    h.send(2, {{"type", "stream_stop"}, {"stream", id}});
    CHECK(h.queue(1).m_items.size() == 2);
    pb = h.playback(1);
    CHECK(pb.m_timeline.m_item_id == "i1");
    CHECK(pb.m_timeline.m_position == doctest::Approx(before).epsilon(0.05));
}

TEST_CASE("live: a video paused after loading stays paused when the screen ends") {
    harness_t h;
    h.connect(1);
    h.create_room(1);
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    h.report(1, "ready", h.playback(1));
    REQUIRE_FALSE(h.playback(1).m_timeline.m_paused);
    h.send(1, {{"type", "pause"}, {"item", "i1"}, {"pos", 8.717}});
    const auto id = start_stream(h, 1, {{"name", "Экран"}});
    h.send(1, {{"type", "queue_add"}, {"mode", "play"},
               {"items", json_t::array({{{"source", "live"}, {"locator", "stream:" + id}}})}});
    REQUIRE(h.playback(1).m_is_live);
    h.send(1, {{"type", "stream_stop"}, {"stream", id}});
    h.report(1, "ready", h.playback(1));
    h.advance_ms(3000);
    const auto restored = h.playback(1);
    CHECK(restored.m_hold == hold_t::none);
    CHECK(restored.m_timeline.m_item_id == "i1");
    CHECK(restored.m_timeline.m_paused);
    CHECK(restored.m_timeline.position_at(h.now_ms()) == doctest::Approx(8.717));
}

TEST_CASE("live: stream items of a persistent room do not survive a server restart") {
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    persistent_state_t saved;
    saved.m_settings.m_name = "Прачечная";
    saved.m_configured_name = "Прачечная";
    saved.m_queue.m_revision = 4;
    saved.m_queue.m_items = {
        media_item_t{.m_id = "i1", .m_source = "direct", .m_locator = "https://example.org/a.mp4", .m_duration = 60},
        media_item_t{.m_id = "i2", .m_source = "live", .m_locator = "stream:s1", .m_title = "Игра", .m_is_live = true},
    };
    saved.m_current_item = "i2";
    saved.m_position = 0;
    // Как на диске: JSON и обратно.
    const auto reparsed = parse_persistent_state(json_t::parse(to_json(saved).dump()));
    REQUIRE(reparsed);
    config.m_persistent_rooms[0].m_saved_state = *reparsed;

    harness_t h(config);
    h.connect(1);
    h.join(1, "laundry");
    const json_t snapshot = (*h.last(1, "joined"))["snapshot"];
    const auto queue = parse_queue(snapshot["queue"]);
    REQUIRE(queue);
    REQUIRE(queue->m_items.size() == 1);
    CHECK(queue->m_items[0].m_id == "i1");
    const auto pb = parse_playback(snapshot["playback"]);
    REQUIRE(pb);
    // Текущей была трансляция — после перезапуска ничего не выбрано, а не элемент, которого нет.
    CHECK(pb->m_timeline.m_item_id.empty());
    const json_t* streams = h.last(1, "streams");
    CHECK((streams == nullptr || (*streams)["streams"].empty()));
    // Номера новых элементов не повторяют удалённый.
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("d")})}});
    CHECK(h.queue(1).m_items.back().m_id == "i3");
}

TEST_CASE("live: away members do not hold a synchronized start") {
    harness_t h;
    h.connect(1);
    h.connect(2);
    const auto room = h.create_room(1);
    h.join(2, room);
    h.send(2, {{"type", "status"},
               {"status", {{"state", "idle"}, {"item", ""}, {"pos", 0}, {"rev", 0}, {"away", true}}}});
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("a")})}});
    auto pb = h.playback(1);
    CHECK(pb.m_hold == hold_t::loading);
    h.report(1, "ready", pb);
    CHECK(h.playback(1).m_hold == hold_t::none);
}

TEST_CASE("live: TURN credentials are temporary and bound to the member") {
    service_config_t config;
    config.m_turn_urls = {"turn:turn.example.org:3478?transport=udp"};
    config.m_turn_secret = "secret";
    config.m_turn_ttl_s = 600;
    config.m_unix_seconds = [] { return int64_t{1'700'000'000}; };
    crypto_t crypto = fake_crypto();
    crypto.m_hmac_sha1_base64 = [](std::string_view key, std::string_view data) {
        return std::format("hmac({},{})", key, data);
    };
    harness_t h(config, crypto);
    h.connect(1);
    const auto room = h.create_room(1);
    start_stream(h, 1);
    const json_t* session = h.last(1, "stream_session");
    REQUIRE(session);
    REQUIRE((*session)["ice"].size() == 1);
    const auto& turn = (*session)["ice"][0];
    CHECK(turn["urls"] == "turn:turn.example.org:3478?transport=udp");
    CHECK(turn["username"] == "1700000600:" + room + "-m1");
    CHECK(turn["credential"] == "hmac(secret,1700000600:" + room + "-m1)");
    CHECK((*session)["ttl"] == 600);
}

TEST_CASE("live: welcome lists the live extension") {
    harness_t h;
    h.connect(1);
    const auto features = (*h.last(1, "welcome"))["features"].get<std::vector<std::string>>();
    CHECK(std::ranges::find(features, "live") != features.end());
}

TEST_CASE("list_rooms reports rich status and direct room switching detaches cleanly") {
    service_config_t config;
    config.m_persistent_rooms = {persistent_room_t{"kino", "Киноклуб"}};
    harness_t h(config);
    h.connect(1, "Саша");
    h.connect(2, "Марина");
    h.connect(3, "Антон");
    h.connect(4, "Наблюдатель");

    // 1. Постоянная комната с играющим видео и активным эфиром.
    h.join(1, "kino");
    h.join(2, "kino");
    h.send(1, {{"type", "update_settings"}, {"visibility", "public"}});
    h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("Фильм"), harness_t::item("Трейлер")})}});
    auto pb = h.playback(1);
    h.report(1, "ready", pb);
    h.report(2, "ready", pb);
    h.send(1, {{"type", "play"}, {"item", "i1"}});
    const auto stream_id = start_stream(h, 2, {{"name", "Закулисье"}});
    h.send(1, {{"type", "stream_watch"}, {"stream", stream_id}});

    // 2. Вторая публичная комната под паролем.
    const auto pw_room = h.create_room(3, {{"name", "Секретная"}, {"visibility", "public"}, {"password", "1234"}});
    h.send(3, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("Серия")})}});

    h.send(4, {{"type", "list_rooms"}});
    const json_t* list = h.last(4, "room_list");
    REQUIRE(list);
    REQUIRE((*list)["rooms"].size() == 2);

    std::map<std::string, room_summary_t> by_id;
    for (const auto& entry : (*list)["rooms"]) {
        auto s = parse_room_summary(entry);
        REQUIRE(s);
        by_id.emplace(s->m_id, std::move(*s));
    }
    REQUIRE(by_id.contains("kino"));
    const auto& kino = by_id.at("kino");
    CHECK(kino.m_persistent);
    CHECK(kino.m_members == 2);
    CHECK(kino.m_member_names == std::vector<std::string>{"Саша", "Марина"});
    CHECK(kino.m_playback_state == room_playback_state_t::playing);
    CHECK(kino.m_now_playing == "Фильм");
    CHECK(kino.m_queue_size == 2);
    REQUIRE(kino.m_streams.size() == 1);
    CHECK(kino.m_streams[0].m_owner == "Марина");
    CHECK(kino.m_streams[0].m_name == "Закулисье");

    REQUIRE(by_id.contains(pw_room));
    const auto& sec = by_id.at(pw_room);
    CHECK_FALSE(sec.m_persistent);
    CHECK(sec.m_has_password);
    CHECK(sec.m_members == 1);
    CHECK(sec.m_playback_state == room_playback_state_t::paused);

    // Неверный пароль при переключении оставляет участника в прежней комнате.
    h.send(2, {{"type", "join_room"}, {"room", pw_room}, {"password", "wrong"}});
    REQUIRE(h.last(2, "error"));
    CHECK((*h.last(2, "error"))["code"] == "wrong_password");

    // Прямое переключение Марины из kino в pw_room закрывает её эфир в kino и переносит её в новую комнату.
    const size_t joined_before = h.count(2, "joined");
    h.send(2, {{"type", "join_room"}, {"room", pw_room}, {"password", "1234"}});
    CHECK(h.count(2, "joined") == joined_before + 1);
    CHECK((*h.last(2, "joined"))["snapshot"]["room"] == pw_room);
    REQUIRE(h.last(1, "stream_ended"));
    h.send(4, {{"type", "list_rooms"}});
    const json_t* list2 = h.last(4, "room_list");
    REQUIRE(list2);
    for (const auto& entry : (*list2)["rooms"]) {
        auto s = parse_room_summary(entry);
        REQUIRE(s);
        if (s->m_id == "kino") {
            CHECK(s->m_members == 1);
            CHECK(s->m_streams.empty());
        } else if (s->m_id == pw_room) {
            CHECK(s->m_members == 2);
        }
    }
}

TEST_CASE("client can create persistent rooms, with limit and state persistence") {
    service_config_t config;
    config.m_empty_room_ttl_ms = 1000;
    config.m_resume_grace_ms = 500;
    config.m_max_persistent_rooms = 2;
    config.m_persistent_rooms = {persistent_room_t{"laundry", "Прачечная"}};

    std::string created_id;
    std::optional<persistent_state_t> saved_state;
    {
        harness_t h(config);
        h.m_service.set_state_listener([&](const std::string& room_id, const persistent_state_t& state) {
            if (room_id == created_id) {
                saved_state = state;
            }
        });
        h.connect(1, "Аня");
        const auto features = (*h.last(1, "welcome"))["features"].get<std::vector<std::string>>();
        CHECK(std::ranges::find(features, "persistent_rooms") != features.end());

        // Временная комната (по умолчанию и при persistent: false) продолжает истекать.
        const std::string temp_id = h.create_room(1, {{"name", "На разок"}, {"persistent", false}, {"visibility", "public"}});
        h.send(1, {{"type", "leave_room"}});
        h.advance_ms(1500);
        CHECK(h.m_service.room_count() == 1);

        // Постоянная комната сохраняется сразу, видна с persistent: true и не истекает.
        h.m_service.set_state_listener([&](const std::string&, const persistent_state_t& state) {
            saved_state = state;
        });
        created_id = h.create_room(1, {{"name", "Кинозал"}, {"visibility", "public"}, {"persistent", true}});
        REQUIRE(created_id != temp_id);
        REQUIRE(saved_state);
        CHECK(saved_state->m_dynamic);
        CHECK(saved_state->m_settings.m_name == "Кинозал");

        h.send(1, {{"type", "queue_add"}, {"items", json_t::array({harness_t::item("Кино")})}});
        h.send(1, {{"type", "leave_room"}});
        h.advance_ms(3000);
        REQUIRE(h.m_service.room_count() == 2);
        CHECK(saved_state->m_queue.m_items.size() == 1);

        h.send(1, {{"type", "list_rooms"}});
        const json_t* list = h.last(1, "room_list");
        REQUIRE(list);
        bool found_dynamic = false;
        for (const auto& entry : (*list)["rooms"]) {
            auto s = parse_room_summary(entry);
            REQUIRE(s);
            if (s->m_id == created_id) {
                found_dynamic = true;
                CHECK(s->m_persistent);
                CHECK(s->m_name == "Кинозал");
                CHECK(s->m_queue_size == 1);
            }
        }
        CHECK(found_dynamic);

        // Превышение лимита постоянных комнат (1 из конфига + 1 созданная = 2).
        h.connect(2, "Боря");
        h.send(2, {{"type", "create_room"}, {"name", "Лишняя"}, {"persistent", true}});
        REQUIRE(h.last(2, "error"));
        CHECK((*h.last(2, "error"))["code"] == "server_full");
        // Временная комната при этом создаётся.
        const std::string another_temp = h.create_room(2, {{"name", "Временная"}});
        CHECK(!another_temp.empty());
    }

    // Сериализованное состояние восстанавливает динамическую постоянную комнату и её название.
    const auto reparsed = parse_persistent_state(json_t::parse(to_json(*saved_state).dump()));
    REQUIRE(reparsed);
    CHECK(reparsed->m_dynamic);

    persistent_room_t restored;
    restored.m_id = created_id;
    restored.m_name = reparsed->m_settings.m_name;
    restored.m_saved_state = *reparsed;
    restored.m_dynamic = true;
    config.m_persistent_rooms.push_back(std::move(restored));

    harness_t h2(config);
    CHECK(h2.m_service.room_count() == 2);
    h2.connect(1, "Аня");
    h2.join(1, created_id);
    const json_t joined = *h2.last(1, "joined");
    CHECK(joined["snapshot"]["settings"]["name"] == "Кинозал");
    CHECK(joined["snapshot"]["queue"]["items"].size() == 1);
}

TEST_CASE("room streamers: add, remove, duplicates, permissions, limit and persistence") {
    service_config_t config;
    config.m_persistent_rooms = {persistent_room_t{"laundry", "Прачечная"}};
    config.m_message_burst = 200.0;

    std::optional<persistent_state_t> saved;
    std::string added_id;
    {
        harness_t h(config);
        h.m_service.set_state_listener([&](const std::string& room_id, const persistent_state_t& state) {
            if (room_id == "laundry") {
                saved = state;
            }
        });
        h.connect(1, "Аня");
        const auto features = (*h.last(1, "welcome"))["features"].get<std::vector<std::string>>();
        CHECK(std::ranges::find(features, "streamers") != features.end());

        h.join(1, "laundry");
        h.connect(2, "Боря");
        h.join(2, "laundry");

        // Владелец снимает право m_queue у Бори.
        const std::string borya_id = (*h.last(2, "joined"))["member_id"].get<std::string>();
        h.send(1, {{"type", "set_permissions"},
                   {"member", borya_id},
                   {"perms", {{"control", true}, {"queue", false}, {"stream", true}}}});
        h.send(2, {{"type", "streamer_add"},
                   {"streamer",
                    {{"platform", "twitch"},
                     {"channel", "nix"},
                     {"locator", "https://www.twitch.tv/nix"},
                     {"name", "Nix"}}},
                   {"seq", 1}});
        REQUIRE(h.last(2, "error"));
        CHECK((*h.last(2, "error"))["code"] == "permission_denied");

        // Аня добавляет стримера: рассылается обоим и сохраняется в постоянной комнате.
        h.send(1, {{"type", "streamer_add"},
                   {"streamer",
                    {{"id", "client-ignored"},
                     {"platform", "twitch"},
                     {"channel", "Nix"},
                     {"locator", "https://www.twitch.tv/nix"},
                     {"name", "Nix"}}},
                   {"request_id", "st1"},
                   {"seq", 2}});
        const json_t* ack = h.last(1, "ack");
        REQUIRE(ack);
        CHECK((*ack)["request_id"] == "st1");
        added_id = (*ack)["id"].get<std::string>();
        CHECK(added_id != "client-ignored");

        const json_t* msg1 = h.last(1, "streamers");
        const json_t* msg2 = h.last(2, "streamers");
        REQUIRE(msg1);
        REQUIRE(msg2);
        REQUIRE((*msg1)["streamers"].size() == 1);
        CHECK((*msg1)["streamers"][0]["id"] == added_id);
        CHECK((*msg1)["streamers"] == (*msg2)["streamers"]);
        REQUIRE(saved);
        REQUIRE(saved->m_streamers.size() == 1);
        CHECK(saved->m_streamers[0].m_id == added_id);

        // Повтор того же канала в другом регистре отсекается как duplicate.
        h.send(1, {{"type", "streamer_add"},
                   {"streamer",
                    {{"platform", "twitch"},
                     {"channel", "nix"},
                     {"locator", "https://www.twitch.tv/nix"},
                     {"name", "Nix"}}},
                   {"seq", 3}});
        CHECK((*h.last(1, "error"))["code"] == "duplicate");

        // Добавление второго стримера (YouTube) и удаление первого.
        h.send(1, {{"type", "streamer_add"},
                   {"streamer",
                    {{"platform", "youtube"},
                     {"channel", "@kuplinovplay"},
                     {"locator", "https://www.youtube.com/@kuplinovplay"},
                     {"name", "Kuplinov"}}}});
        CHECK(saved->m_streamers.size() == 2);

        h.send(2, {{"type", "streamer_remove"}, {"id", added_id}, {"seq", 4}});
        CHECK((*h.last(2, "error"))["code"] == "permission_denied");

        h.send(1, {{"type", "streamer_remove"}, {"id", "no-such-id"}, {"seq", 5}});
        CHECK((*h.last(1, "error"))["code"] == "not_found");

        h.send(1, {{"type", "streamer_remove"}, {"id", added_id}});
        REQUIRE(saved->m_streamers.size() == 1);
        CHECK(saved->m_streamers[0].m_platform == "youtube");

        // Проверка лимита k_max_streamers.
        for (size_t i = 1; i < limits::k_max_streamers; ++i) {
            h.send(1, {{"type", "streamer_add"},
                       {"streamer",
                        {{"platform", "kick"},
                         {"channel", std::format("ch{}", i)},
                         {"locator", std::format("https://kick.com/ch{}", i)},
                         {"name", std::format("Ch{}", i)}}}});
        }
        REQUIRE(saved->m_streamers.size() == limits::k_max_streamers);
        h.send(1, {{"type", "streamer_add"},
                   {"streamer",
                    {{"platform", "kick"},
                     {"channel", "overflow"},
                     {"locator", "https://kick.com/overflow"},
                     {"name", "Overflow"}}},
                   {"seq", 99}});
        CHECK((*h.last(1, "error"))["code"] == "limit");
    }

    // Сохранение и восстановление постоянной комнаты.
    const json_t state_json = to_json(*saved);
    const auto reparsed = parse_persistent_state(json_t::parse(state_json.dump()));
    REQUIRE(reparsed);
    CHECK(reparsed->m_streamers.size() == limits::k_max_streamers);

    // Старый файл состояния без поля streamers читается без ошибок.
    json_t legacy_json = state_json;
    legacy_json.erase("streamers");
    const auto legacy_state = parse_persistent_state(legacy_json);
    REQUIRE(legacy_state);
    CHECK(legacy_state->m_streamers.empty());

    config.m_persistent_rooms[0].m_saved_state = *reparsed;
    harness_t h2(config);
    h2.connect(1, "Аня");
    h2.join(1, "laundry");
    const json_t* joined = h2.last(1, "joined");
    REQUIRE(joined);
    CHECK((*joined)["snapshot"]["streamers"].size() == limits::k_max_streamers);
}

TEST_CASE("deferred videos and playlists: commands, permissions, resume position and persistence") {
    std::optional<persistent_state_t> saved;
    service_config_t config;
    config.m_persistent_rooms = {{"laundry", "Прачечная"}};
    int64_t unix_now = 1'700'000'000;
    config.m_unix_seconds = [&] { return unix_now; };

    {
        harness_t h(config);
        h.m_service.set_state_listener([&](const std::string& id, const persistent_state_t& state) {
            if (id == "laundry") {
                saved = state;
            }
        });
        h.connect(1, "Аня");
        const json_t* welcome = h.last(1, "welcome");
        REQUIRE(welcome);
        const auto& features = (*welcome)["features"];
        CHECK(std::ranges::find(features, "deferred") != features.end());

        h.join(1, "laundry");
        h.connect(2, "Боря");
        h.join(2, "laundry");

        // Право queue обязательно для всех операций над «На потом».
        const std::string borya_id = (*h.last(2, "joined"))["member_id"].get<std::string>();
        h.send(1, {{"type", "set_permissions"},
                   {"member", borya_id},
                   {"perms", {{"control", true}, {"queue", false}, {"stream", true}}}});
        h.send(2, {{"type", "deferred_add"}, {"items", json_t::array({harness_t::item("https://v/0")})}, {"seq", 1}});
        REQUIRE(h.last(2, "error"));
        CHECK((*h.last(2, "error"))["code"] == "permission_denied");

        // 1. Добавление одиночного видео и защита от дубликата.
        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({harness_t::item("https://v/1", 600)})},
                   {"title", "Первое видео"},
                   {"request_id", "def1"},
                   {"seq", 2}});
        const json_t* ack1 = h.last(1, "ack");
        REQUIRE(ack1);
        CHECK((*ack1)["request_id"] == "def1");
        const std::string d1 = (*ack1)["entry"].get<std::string>();

        const json_t* def1 = h.last(2, "deferred");
        REQUIRE(def1);
        auto dl1 = parse_deferred_list((*def1)["deferred"]);
        REQUIRE(dl1);
        REQUIRE(dl1->m_entries.size() == 1);
        CHECK(dl1->m_entries[0].m_id == d1);
        CHECK(dl1->m_entries[0].m_added_by == "Аня");
        CHECK(dl1->m_entries[0].m_added_at == unix_now);

        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({harness_t::item("https://v/1", 600)})},
                   {"seq", 3}});
        CHECK((*h.last(1, "error"))["code"] == "duplicate");

        // Запрет откладывать live.
        json_t live_item = harness_t::item("stream:live1", 0);
        live_item["source"] = "live";
        live_item["live"] = true;
        h.send(1, {{"type", "deferred_add"}, {"items", json_t::array({live_item})}, {"seq", 4}});
        CHECK((*h.last(1, "error"))["code"] == "bad_message");

        // 2. Добавление плейлиста и докачка второй пачкой с merge=true.
        json_t p1 = harness_t::item("https://pl/1", 300);
        p1["group_id"] = "pl-1";
        p1["group_title"] = "Курс";
        json_t p2 = harness_t::item("https://pl/2", 320);
        p2["group_id"] = "pl-1";
        p2["group_title"] = "Курс";
        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({p1})},
                   {"group_id", "pl-1"},
                   {"title", "Курс"},
                   {"total_items", 2}});
        json_t p2_dup = p2;
        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({p1, p2_dup})},
                   {"group_id", "pl-1"},
                   {"title", "Курс"},
                   {"total_items", 2},
                   {"merge", true}});
        auto dl2 = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl2);
        REQUIRE(dl2->m_entries.size() == 2);
        CHECK(dl2->m_entries[0].m_kind == deferred_kind_t::playlist);
        CHECK(dl2->m_entries[0].m_items.size() == 2);
        CHECK(dl2->m_entries[0].m_total_items == 2);
        const std::string d_pl = dl2->m_entries[0].m_id;
        const std::string sub1_id = dl2->m_entries[0].m_items[0].m_id;

        // 3. Взятие одного видео из плейлиста и возврат в очередь; затем откладывание текущего видео с позицией.
        h.send(1, {{"type", "deferred_take"}, {"entry", d_pl}, {"item", sub1_id}, {"mode", "play"}});
        auto q_after_sub = h.queue(1);
        REQUIRE(q_after_sub.m_items.size() == 1);
        CHECK(q_after_sub.m_items[0].m_group_id == "pl-1");
        CHECK(q_after_sub.m_items[0].m_group_title == "Курс");

        auto dl3 = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl3);
        CHECK(dl3->m_entries[0].m_items.size() == 1);
        CHECK(dl3->m_entries[0].m_total_items == 2);

        // Запускаем воспроизведение и отматываем на 125 с (> 30 с порога).
        auto pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", q_after_sub.m_items[0].m_id}, {"pos", 125.0}});
        h.send(1, {{"type", "queue_add"},
                   {"items", json_t::array({harness_t::item("https://q/next", 200)})},
                   {"mode", "end"}});

        // Откладываем видео d1 в конец очереди (нет, проверим откладывание текущего видео из очереди с позицией!).
        h.send(1, {{"type", "queue_add"},
                   {"items", json_t::array({harness_t::item("https://q/cur", 500)})},
                   {"mode", "play"}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", pb.m_timeline.m_item_id}, {"pos", 150.0}});
        h.send(1, {{"type", "queue_defer"}, {"item", pb.m_timeline.m_item_id}, {"keep_position", true}});

        auto dl4 = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl4);
        CHECK(dl4->m_entries[0].m_kind == deferred_kind_t::video);
        CHECK(dl4->m_entries[0].m_position == doctest::Approx(150.0).epsilon(0.5));
        const std::string d_cur = dl4->m_entries[0].m_id;

        // Взятие отложенного с сохранённой позицией в mode="play" должно стартовать со 150 с.
        h.send(1, {{"type", "deferred_take"}, {"entry", d_cur}, {"mode", "play"}});
        pb = h.playback(1);
        CHECK(pb.m_timeline.m_position == doctest::Approx(150.0).epsilon(0.5));

        // 4. Отложить весь блок плейлиста из очереди (включая играющий -> остаток).
        json_t g1 = harness_t::item("https://g/1", 100);
        g1["group_id"] = "grp-a";
        g1["group_title"] = "Сериал";
        json_t g2 = harness_t::item("https://g/2", 100);
        g2["group_id"] = "grp-a";
        g2["group_title"] = "Сериал";
        json_t g3 = harness_t::item("https://g/3", 100);
        g3["group_id"] = "grp-a";
        g3["group_title"] = "Сериал";
        h.send(1, {{"type", "queue_add"}, {"items", json_t::array({g1, g2, g3})}, {"mode", "play"}});
        auto q_grp = h.queue(1);
        std::vector<std::string> grp_rest_ids;
        for (const auto& qi : q_grp.m_items) {
            if (qi.m_group_id == "grp-a" && qi.m_locator != "https://g/1") {
                grp_rest_ids.push_back(qi.m_id);
            }
        }
        REQUIRE(grp_rest_ids.size() == 2);
        h.send(1, {{"type", "queue_defer"}, {"items", grp_rest_ids}, {"group_id", "grp-a"}, {"group_title", "Сериал"}});
        auto dl5 = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl5);
        CHECK(dl5->m_entries[0].m_group_id == "grp-a");
        CHECK(dl5->m_entries[0].m_items.size() == 2);

        // Проверка перемещения наверх и сброса позиции у d1.
        h.send(1, {{"type", "deferred_move"}, {"entry", d1}, {"index", 0}});
        h.send(1, {{"type", "deferred_update"}, {"entry", d1}, {"pos", 45.0}});
        auto dl6 = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl6);
        CHECK(dl6->m_entries[0].m_id == d1);
        CHECK(dl6->m_entries[0].m_position == doctest::Approx(45.0));

        h.send(1, {{"type", "deferred_update"}, {"entry", d1}, {"pos", 0.0}});
        auto dl7 = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl7);
        CHECK(dl7->m_entries[0].m_position == 0.0);

        // Проверка, что «Следующим» из полки не разрывает текущий играющий блок grp-a.
        // Добавим ещё 1 серию grp-a сразу после g1 и возьмём d1 как "next".
        h.send(1, {{"type", "queue_add"}, {"items", json_t::array({g2})}, {"mode", "next"}});
        h.send(1, {{"type", "deferred_take"}, {"entry", d1}, {"mode", "next"}});
        auto q_after_next = h.queue(1);
        const auto g1_it = std::ranges::find(q_after_next.m_items, "https://g/1", &media_item_t::m_locator);
        const auto d1_it = std::ranges::find(q_after_next.m_items, "https://v/1", &media_item_t::m_locator);
        REQUIRE(g1_it != q_after_next.m_items.end());
        REQUIRE(d1_it != q_after_next.m_items.end());
        // Между g1 и d1 должен остаться g2 (блок не разорван).
        CHECK(d1_it - g1_it >= 2);
        CHECK((g1_it + 1)->m_group_id == "grp-a");

        // Проверка сохранения на диск (flush_state через advance_ms / flush_state).
        h.m_service.flush_state(h.m_now_us);
        REQUIRE(saved);
        CHECK_FALSE(saved->m_deferred.m_entries.empty());
    }

    // Восстановление постоянной комнаты из state.json и продолжение нумерации d<N>/di<N>.
    const json_t state_json = to_json(*saved);
    const auto reparsed = parse_persistent_state(json_t::parse(state_json.dump()));
    REQUIRE(reparsed);
    CHECK(reparsed->m_deferred == saved->m_deferred);

    // Старый файл состояния без deferred читается без ошибок.
    json_t legacy_json = state_json;
    legacy_json.erase("deferred");
    const auto legacy_state = parse_persistent_state(legacy_json);
    REQUIRE(legacy_state);
    CHECK(legacy_state->m_deferred.m_entries.empty());

    // Испорченное поле deferred отбрасывается без потери настроек и очереди.
    json_t broken_json = state_json;
    broken_json["deferred"] = "corrupted";
    const auto broken_state = parse_persistent_state(broken_json);
    REQUIRE(broken_state);
    CHECK(broken_state->m_deferred.m_entries.empty());
    CHECK(broken_state->m_queue == reparsed->m_queue);

    config.m_persistent_rooms[0].m_saved_state = *reparsed;
    harness_t h2(config);
    h2.connect(1, "Аня");
    h2.join(1, "laundry");
    const json_t* joined = h2.last(1, "joined");
    REQUIRE(joined);
    auto snap_def = parse_deferred_list((*joined)["snapshot"]["deferred"]);
    REQUIRE(snap_def);
    CHECK(snap_def->m_entries == reparsed->m_deferred.m_entries);

    // Новая запись после перезапуска получает уникальный id, не конфликтующий со старыми.
    std::set<std::string> old_ids;
    for (const auto& e : snap_def->m_entries) {
        old_ids.insert(e.m_id);
    }
    h2.send(1, {{"type", "deferred_add"},
                {"items", json_t::array({harness_t::item("https://v/after-restart", 120)})},
                {"request_id", "after-r"}});
    const json_t* ack_after = h2.last(1, "ack");
    REQUIRE(ack_after);
    CHECK_FALSE(old_ids.contains((*ack_after)["entry"].get<std::string>()));
}

TEST_CASE("watch progress: thresholds, transitions, playlists, forget and persistence") {
    service_config_t config;
    int64_t unix_now = 1734000500;
    config.m_unix_seconds = [&] { return unix_now; };
    persistent_room_t pr;
    pr.m_id = "laundry";
    pr.m_name = "Прачечная";
    config.m_persistent_rooms = {pr};

    std::optional<persistent_state_t> saved;
    {
        harness_t h(config);
        h.m_service.set_state_listener([&](const std::string& room_id, const persistent_state_t& state) {
            if (room_id == "laundry") {
                saved = state;
            }
        });
        h.connect(1, "Аня");
        const json_t* welcome = h.last(1, "welcome");
        REQUIRE(welcome);
        const auto& features = (*welcome)["features"];
        CHECK(std::ranges::find(features, "watch_progress") != features.end());

        h.join(1, "laundry");
        h.connect(2, "Боря");
        h.join(2, "laundry");

        // 1. Порог начала: < 15 с не запоминается, >= 15 с запоминается при уходе на другое видео.
        h.send(1, {{"type", "queue_add"},
                   {"items", json_t::array({harness_t::item("https://wp/short-start", 120),
                                            harness_t::item("https://wp/main", 600),
                                            harness_t::item("https://wp/zero-dur", 0)})},
                   {"mode", "end"}});
        auto q = h.queue(1);
        REQUIRE(q.m_items.size() == 3);
        const std::string id_short = q.m_items[0].m_id;
        const std::string id_main = q.m_items[1].m_id;
        const std::string id_zero = q.m_items[2].m_id;

        auto pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", id_short}, {"pos", 12.0}});
        h.send(1, {{"type", "queue_play"}, {"item", id_main}});
        // У id_short позиция < 15 с — прогресс не сохранился.
        h.send(1, {{"type", "queue_play"}, {"item", id_short}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0.0));

        // У id_main ставим 125 с, перематываем / паузим -> progress_update всем участникам.
        h.send(1, {{"type", "queue_play"}, {"item", id_main}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", id_main}, {"pos", 125.0}});
        const json_t* upd = h.last(2, "progress_update");
        REQUIRE(upd);
        auto wp = parse_watch_progress((*upd)["progress"]);
        REQUIRE(wp);
        CHECK(wp->m_locator == "https://wp/main");
        CHECK(wp->m_position == doctest::Approx(125.0));

        // 2. Перемотка к самому началу (< 5 с) сбрасывает прогресс.
        h.send(1, {{"type", "seek"}, {"item", id_main}, {"pos", 2.0}});
        upd = h.last(2, "progress_update");
        REQUIRE(upd);
        wp = parse_watch_progress((*upd)["progress"]);
        REQUIRE(wp);
        CHECK(wp->m_position == 0.0);

        // Заново ставим 180 с и переключаемся на другое видео; удаление из очереди и повторное добавление возобновляют.
        h.send(1, {{"type", "seek"}, {"item", id_main}, {"pos", 180.0}});
        h.send(1, {{"type", "queue_remove"}, {"item", id_main}});
        h.send(1, {{"type", "queue_add"},
                   {"items", json_t::array({harness_t::item("https://wp/main", 600)})},
                   {"mode", "play"}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(180.0).epsilon(0.5));

        // 3. queue_play с from_start=true сбрасывает прогресс и запускает с 0:00.
        h.send(1, {{"type", "queue_play"}, {"item", h.playback(1).m_timeline.m_item_id}, {"from_start", true}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0.0));

        // 4. Адаптивный 5% порог досмотра (clamp 15..120 с):
        // 60 с -> порог 15 с (46 с считается досмотренным).
        h.send(1, {{"type", "queue_add"},
                   {"items", json_t::array({harness_t::item("https://wp/60s", 60),
                                            harness_t::item("https://wp/600s", 600),
                                            harness_t::item("https://wp/7200s", 7200)})},
                   {"mode", "end"}});
        auto q2 = h.queue(1);
        const auto find_id = [&](std::string_view loc) {
            return std::ranges::find(q2.m_items, loc, &media_item_t::m_locator)->m_id;
        };
        const std::string id_60 = find_id("https://wp/60s");
        const std::string id_600 = find_id("https://wp/600s");
        const std::string id_7200 = find_id("https://wp/7200s");

        h.send(1, {{"type", "queue_play"}, {"item", id_60}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", id_60}, {"pos", 46.0}});
        h.send(1, {{"type", "queue_play"}, {"item", id_600}});
        h.send(1, {{"type", "queue_play"}, {"item", id_60}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0.0));

        // 600 с -> 5% = 30 с (560 с ещё не досмотрено, 575 с уже досмотрено).
        h.send(1, {{"type", "queue_play"}, {"item", id_600}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", id_600}, {"pos", 560.0}});
        h.send(1, {{"type", "queue_play"}, {"item", id_7200}});
        h.send(1, {{"type", "queue_play"}, {"item", id_600}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(560.0).epsilon(0.5));
        h.send(1, {{"type", "seek"}, {"item", id_600}, {"pos", 575.0}});
        h.send(1, {{"type", "queue_play"}, {"item", id_7200}});
        h.send(1, {{"type", "queue_play"}, {"item", id_600}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0.0));

        // 7200 с -> 5% = 360 с, но clamp до 120 с (7050 с ещё не досмотрено, 7090 с уже досмотрено).
        h.send(1, {{"type", "queue_play"}, {"item", id_7200}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", id_7200}, {"pos", 7050.0}});
        h.send(1, {{"type", "queue_play"}, {"item", id_zero}});
        h.send(1, {{"type", "queue_play"}, {"item", id_7200}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(7050.0).epsilon(0.5));

        // 5. item_ended с duration == 0 должен стереть прогресс и НЕ пересохранить его при advance().
        h.send(1, {{"type", "queue_play"}, {"item", id_zero}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", id_zero}, {"pos", 40.0}});
        h.send(1, {{"type", "play"}, {"item", id_zero}});
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.advance_ms(600);
        h.send(1, {{"type", "item_ended"}, {"item", id_zero}});
        h.send(1, {{"type", "queue_play"}, {"item", id_zero}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0.0));

        // 6. Отложить группу плейлиста вместе с текущей серией — сохраняет позицию и восстанавливает при возврате.
        json_t ep1 = harness_t::item("https://ser/1", 600);
        ep1["group_id"] = "ser-1";
        ep1["group_title"] = "Сериал";
        json_t ep2 = harness_t::item("https://ser/2", 600);
        ep2["group_id"] = "ser-1";
        ep2["group_title"] = "Сериал";
        h.send(1, {{"type", "queue_add"}, {"items", json_t::array({ep1, ep2})}, {"mode", "play"}});
        auto q3 = h.queue(1);
        std::vector<std::string> ser_ids;
        for (const auto& it : q3.m_items) {
            if (it.m_group_id == "ser-1") {
                ser_ids.push_back(it.m_id);
            }
        }
        REQUIRE(ser_ids.size() == 2);
        pb = h.playback(1);
        h.report(1, "ready", pb);
        h.report(2, "ready", pb);
        h.send(1, {{"type", "seek"}, {"item", ser_ids[0]}, {"pos", 220.0}});
        h.send(1, {{"type", "queue_defer"}, {"items", ser_ids}, {"group_id", "ser-1"}, {"group_title", "Сериал"}});
        auto dl = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl);
        REQUIRE(dl->m_entries.size() == 1);
        const std::string ser_def_id = dl->m_entries[0].m_id;
        const std::string ser_sub1_id = dl->m_entries[0].m_items[0].m_id;

        // Взятие той же серии из отложенного плейлиста продолжает с 220 с.
        h.send(1, {{"type", "deferred_take"}, {"entry", ser_def_id}, {"item", ser_sub1_id}, {"mode", "play"}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(220.0).epsilon(0.5));

        // Взятие одиночного видео с from_start=true сбрасывает прогресс.
        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({harness_t::item("https://wp/def-reset", 500)})},
                   {"pos", 95.0}});
        auto dl_r = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl_r);
        const std::string def_r_id = dl_r->m_entries[0].m_id;
        h.send(1, {{"type", "deferred_take"}, {"entry", def_r_id}, {"mode", "play"}, {"from_start", true}});
        CHECK(h.playback(1).m_timeline.m_position == doctest::Approx(0.0));

        // 7. progress_forget требует право queue и сбрасывает и прогресс, и позицию одиночного видео в «На потом».
        const std::string borya_id = (*h.last(2, "joined"))["member_id"].get<std::string>();
        h.send(1, {{"type", "set_permissions"},
                   {"member", borya_id},
                   {"perms", {{"control", true}, {"queue", false}, {"stream", true}}}});
        h.send(2, {{"type", "progress_forget"}, {"source", "direct"}, {"locator", "https://wp/7200s"}, {"seq", 10}});
        REQUIRE(h.last(2, "error"));
        CHECK((*h.last(2, "error"))["code"] == "permission_denied");

        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({harness_t::item("https://wp/forget-me", 500)})},
                   {"pos", 75.0}});
        h.send(1, {{"type", "progress_forget"}, {"source", "direct"}, {"locator", "https://wp/forget-me"}});
        auto dl_f = parse_deferred_list((*h.last(1, "deferred"))["deferred"]);
        REQUIRE(dl_f);
        CHECK(dl_f->m_entries[0].m_position == 0.0);

        h.m_service.flush_state(h.m_now_us);
        REQUIRE(saved);
        CHECK_FALSE(saved->m_progress.empty());
    }

    // 8. Сохранение в state.json, устойчивость к испорченному полю progress и миграция legacy deferred[*].pos.
    const json_t state_json = to_json(*saved);
    const auto reparsed = parse_persistent_state(json_t::parse(state_json.dump()));
    REQUIRE(reparsed);
    CHECK(reparsed->m_progress == saved->m_progress);

    json_t broken = state_json;
    broken["progress"] = "bad";
    const auto broken_state = parse_persistent_state(broken);
    REQUIRE(broken_state);
    CHECK(broken_state->m_progress.empty());
    CHECK(broken_state->m_queue == reparsed->m_queue);

    // Миграция старого файла без progress, но с deferred[*].pos > 0.
    json_t legacy_json = state_json;
    legacy_json.erase("progress");
    const auto legacy_mig_parsed = parse_persistent_state(legacy_json);
    REQUIRE(legacy_mig_parsed);
    CHECK_FALSE(legacy_mig_parsed->m_has_progress);
    persistent_state_t legacy_mig = *legacy_mig_parsed;
    deferred_entry_t leg_def;
    leg_def.m_id = "d99";
    leg_def.m_kind = deferred_kind_t::video;
    leg_def.m_title = "Старое видео";
    media_item_t leg_item;
    leg_item.m_id = "di99";
    leg_item.m_source = "youtube";
    leg_item.m_locator = "https://wp/legacy-def";
    leg_item.m_title = "Старое видео";
    leg_item.m_duration = 400.0;
    leg_def.m_items = {leg_item};
    leg_def.m_position = 111.0;
    leg_def.m_total_items = 1;
    legacy_mig.m_deferred.m_entries.push_back(leg_def);
    config.m_persistent_rooms[0].m_saved_state = legacy_mig;

    harness_t h2(config);
    h2.connect(1, "Аня");
    h2.join(1, "laundry");
    auto snap = parse_room_snapshot((*h2.last(1, "joined"))["snapshot"]);
    REQUIRE(snap);
    const auto mig_it = std::ranges::find(snap->m_progress, "https://wp/legacy-def", &watch_progress_t::m_locator);
    REQUIRE(mig_it != snap->m_progress.end());
    CHECK(mig_it->m_position == doctest::Approx(111.0));
    h2.send(1, {{"type", "deferred_take"}, {"entry", "d99"}, {"mode", "play"}});
    CHECK(h2.playback(1).m_timeline.m_position == doctest::Approx(111.0).epsilon(0.5));
}

TEST_CASE("watch progress eviction stays synchronized with deferred shelf and persistent state") {
    service_config_t config;
    int64_t unix_now = 1734001000;
    config.m_unix_seconds = [&] { return unix_now; };
    persistent_room_t pr;
    pr.m_id = "laundry";
    pr.m_name = "Прачечная";
    config.m_persistent_rooms = {pr};

    // 1. Вытеснение 501-м ключом в реальном времени, синхронизация со вторым участником и возврат с полки.
    std::optional<persistent_state_t> saved;
    {
        harness_t h(config);
        h.m_service.set_state_listener([&](const std::string& room_id, const persistent_state_t& state) {
            if (room_id == "laundry") {
                saved = state;
            }
        });
        h.connect(1, "Аня");
        h.join(1, "laundry");
        h.connect(2, "Боря");
        h.join(2, "laundry");

        h.send(1, {{"type", "deferred_add"},
                   {"items", json_t::array({harness_t::item("https://evict/old", 600)})},
                   {"pos", 40.0}});
        auto dl0 = parse_deferred_list((*h.last(2, "deferred"))["deferred"]);
        REQUIRE(dl0);
        REQUIRE(dl0->m_entries.size() == 1);
        CHECK(dl0->m_entries[0].m_position == doctest::Approx(40.0));
        const std::string old_def_id = dl0->m_entries[0].m_id;

        for (size_t i = 0; i < limits::k_max_watch_progress; ++i) {
            const std::string loc = std::format("https://evict/fill-{}", i);
            h.send(1, {{"type", "queue_add"},
                       {"items", json_t::array({harness_t::item(loc, 600)})},
                       {"mode", "play"}});
            const auto q = h.queue(1);
            REQUIRE(q.m_items.size() == 1);
            const std::string qid = q.m_items[0].m_id;
            h.send(1, {{"type", "seek"}, {"item", qid}, {"pos", 30.0}});
            h.send(1, {{"type", "queue_remove"}, {"item", qid}});
            h.advance_ms(250);
        }

        // Второй участник должен получить progress_update(pos=0) и обновлённую полку deferred (pos=0).
        bool saw_clear_update = false;
        for (const auto& msg : h.m_inbox[2]) {
            if (msg.value("type", "") == "progress_update" && msg.contains("progress")) {
                auto wp = parse_watch_progress(msg["progress"]);
                if (wp && wp->m_locator == "https://evict/old" && wp->m_position == 0.0) {
                    saw_clear_update = true;
                }
            }
        }
        CHECK(saw_clear_update);

        auto dl_after = parse_deferred_list((*h.last(2, "deferred"))["deferred"]);
        REQUIRE(dl_after);
        REQUIRE(dl_after->m_entries.size() == 1);
        CHECK(dl_after->m_entries[0].m_position == 0.0);

        h.m_service.flush_state(h.m_now_us);
        REQUIRE(saved);
        CHECK(saved->m_progress.size() == limits::k_max_watch_progress);
        CHECK(std::ranges::find(saved->m_progress, "https://evict/old", &watch_progress_t::m_locator) ==
              saved->m_progress.end());
        REQUIRE(saved->m_deferred.m_entries.size() == 1);
        CHECK(saved->m_deferred.m_entries[0].m_position == 0.0);

        // 2. Освобождаем 1 слот после вытеснения, сохраняем и восстанавливаем комнату.
        h.send(1, {{"type", "progress_forget"}, {"source", "direct"}, {"locator", "https://evict/fill-499"}});
        h.m_service.flush_state(h.m_now_us);
        REQUIRE(saved);
        CHECK(saved->m_progress.size() == limits::k_max_watch_progress - 1);

        const auto reparsed = parse_persistent_state(json_t::parse(to_json(*saved).dump()));
        REQUIRE(reparsed);
        config.m_persistent_rooms[0].m_saved_state = *reparsed;

        harness_t h2(config);
        h2.connect(1, "Аня");
        h2.join(1, "laundry");
        const auto snap = parse_room_snapshot((*h2.last(1, "joined"))["snapshot"]);
        REQUIRE(snap);
        CHECK(snap->m_progress.size() == limits::k_max_watch_progress - 1);
        CHECK(std::ranges::find(snap->m_progress, "https://evict/old", &watch_progress_t::m_locator) ==
              snap->m_progress.end());
        REQUIRE(snap->m_deferred.m_entries.size() == 1);
        CHECK(snap->m_deferred.m_entries[0].m_position == 0.0);

        h2.send(1, {{"type", "deferred_take"}, {"entry", old_def_id}, {"mode", "play"}});
        CHECK(h2.playback(1).m_timeline.m_position == doctest::Approx(0.0));
    }

    // 3. Современный state.json (с полем progress < 500) и устаревшим deferred.pos > 0 не должен воскрешать позицию.
    {
        json_t modern_stale = to_json(*saved);
        modern_stale["progress"] = json_t::array({to_json(watch_progress_t{"direct", "https://evict/keep", 50.0, 600.0, unix_now})});
        modern_stale["deferred"]["entries"][0]["pos"] = 40.0;
        const auto parsed_modern = parse_persistent_state(modern_stale);
        REQUIRE(parsed_modern);
        config.m_persistent_rooms[0].m_saved_state = *parsed_modern;

        harness_t h_mod(config);
        h_mod.connect(1, "Аня");
        h_mod.join(1, "laundry");
        const auto snap = parse_room_snapshot((*h_mod.last(1, "joined"))["snapshot"]);
        REQUIRE(snap);
        CHECK(snap->m_progress.size() == 1);
        CHECK(std::ranges::find(snap->m_progress, "https://evict/old", &watch_progress_t::m_locator) ==
              snap->m_progress.end());
        REQUIRE(snap->m_deferred.m_entries.size() == 1);
        CHECK(snap->m_deferred.m_entries[0].m_position == 0.0);
    }

    // 4. Вытеснение при сохранении текущего воспроизводимого видео в persistent_state().
    {
        config.m_persistent_rooms[0].m_saved_state.reset();
        std::optional<persistent_state_t> saved_cur;
        harness_t h3(config);
        h3.m_service.set_state_listener([&](const std::string& room_id, const persistent_state_t& state) {
            if (room_id == "laundry") {
                saved_cur = state;
            }
        });
        h3.connect(1, "Аня");
        h3.join(1, "laundry");

        h3.send(1, {{"type", "deferred_add"},
                    {"items", json_t::array({harness_t::item("https://evict/snap-old", 600)})},
                    {"pos", 40.0}});
        for (size_t i = 0; i < limits::k_max_watch_progress - 1; ++i) {
            const std::string loc = std::format("https://evict/sfill-{}", i);
            h3.send(1, {{"type", "queue_add"},
                        {"items", json_t::array({harness_t::item(loc, 600)})},
                        {"mode", "play"}});
            const auto q = h3.queue(1);
            REQUIRE(q.m_items.size() == 1);
            const std::string qid = q.m_items[0].m_id;
            h3.send(1, {{"type", "seek"}, {"item", qid}, {"pos", 30.0}});
            h3.send(1, {{"type", "queue_remove"}, {"item", qid}});
            h3.advance_ms(250);
        }

        // Добавляем 501-й ключ как текущее видео и даём ему проиграть 25 с без seek/pause.
        h3.send(1, {{"type", "queue_add"},
                    {"items", json_t::array({harness_t::item("https://evict/snap-cur", 600)})},
                    {"mode", "play"}});
        auto pb = h3.playback(1);
        h3.report(1, "ready", pb);
        h3.advance_ms(25'000);

        h3.m_service.flush_state(h3.m_now_us);
        REQUIRE(saved_cur);
        REQUIRE(saved_cur->m_progress.size() == limits::k_max_watch_progress);
        CHECK(saved_cur->m_progress.front().m_locator == "https://evict/snap-cur");
        CHECK(std::ranges::find(saved_cur->m_progress, "https://evict/snap-old", &watch_progress_t::m_locator) ==
              saved_cur->m_progress.end());
        REQUIRE(saved_cur->m_deferred.m_entries.size() == 1);
        CHECK(saved_cur->m_deferred.m_entries[0].m_position == 0.0);

        // Восстановление из этого состояния и запуск с полки -> старт с 0:00.
        const auto reparsed_cur = parse_persistent_state(json_t::parse(to_json(*saved_cur).dump()));
        REQUIRE(reparsed_cur);
        config.m_persistent_rooms[0].m_saved_state = *reparsed_cur;

        harness_t h4(config);
        h4.connect(1, "Аня");
        h4.join(1, "laundry");
        const auto snap4 = parse_room_snapshot((*h4.last(1, "joined"))["snapshot"]);
        REQUIRE(snap4);
        CHECK(std::ranges::find(snap4->m_progress, "https://evict/snap-old", &watch_progress_t::m_locator) ==
              snap4->m_progress.end());
        REQUIRE(snap4->m_deferred.m_entries.size() == 1);
        CHECK(snap4->m_deferred.m_entries[0].m_position == 0.0);

        h4.send(1, {{"type", "deferred_take"}, {"entry", snap4->m_deferred.m_entries[0].m_id}, {"mode", "play"}});
        CHECK(h4.playback(1).m_timeline.m_position == doctest::Approx(0.0));
    }
}

TEST_CASE("welcome includes normalized web_url when configured") {
    {
        service_config_t config;
        config.m_web_url = "https://PSHONHUB.mooo.com:443/";
        harness_t h(config);
        h.connect(1, "Аня");
        const json_t* welcome = h.last(1, "welcome");
        REQUIRE(welcome);
        REQUIRE(welcome->contains("web_url"));
        CHECK((*welcome)["web_url"] == "https://pshonhub.mooo.com");
    }
    {
        service_config_t config;
        config.m_web_url = "http://insecure.example.com";
        harness_t h(config);
        h.connect(1, "Аня");
        const json_t* welcome = h.last(1, "welcome");
        REQUIRE(welcome);
        CHECK_FALSE(welcome->contains("web_url"));
    }
}
