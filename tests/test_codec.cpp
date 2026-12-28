#include "protocol/codec.hpp"
#include "protocol/messages.hpp"

#include <doctest/doctest.h>

#include <format>
#include <string>

using namespace ph;
using namespace ph::protocol;

TEST_CASE("parse_message validation") {
    CHECK(parse_message(R"({"type":"hello"})"));
    CHECK_FALSE(parse_message("not json"));
    CHECK_FALSE(parse_message(R"([1,2,3])"));
    CHECK_FALSE(parse_message(R"({"kind":"x"})"));
    CHECK_FALSE(parse_message(std::string(limits::k_max_message_bytes + 1, ' ')));
    const std::string big = R"({"type":"queue_changed","pad":")" + std::string(1024 * 1024, 'x') + R"("})";
    CHECK_FALSE(parse_message(big));
    CHECK(parse_message(big, limits::k_max_server_message_bytes));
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
    item.m_group_id = "yt:PL123456";
    item.m_group_title = "Мой плейлист";
    auto parsed = parse_media_item(to_json(item));
    REQUIRE(parsed);
    CHECK(*parsed == item);

    json_t bad = to_json(item);
    bad["group_title"] = std::string(limits::k_max_title + 1, 'a');
    CHECK_FALSE(parse_media_item(bad));
    bad = to_json(item);
    bad["group_id"] = std::string(limits::k_max_group_id + 1, 'a');
    CHECK_FALSE(parse_media_item(bad));
    bad = to_json(item);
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

TEST_CASE("playback of a rewound live stream round trips; shifted needs live") {
    playback_t pb;
    pb.m_timeline.m_item_id = "i1";
    pb.m_timeline.m_position = 66001.25; // метка времени потока, не секунды от начала
    pb.m_is_live = true;
    pb.m_shifted = true;
    const json_t j = to_json(pb);
    CHECK(j["shifted"] == true);
    auto parsed = parse_playback(json_t::parse(serialize(j)));
    REQUIRE(parsed);
    CHECK(*parsed == pb);

    // «В эфире» поле не передаётся: для старых клиентов сообщение не меняется.
    pb.m_shifted = false;
    CHECK_FALSE(to_json(pb).contains("shifted"));

    // Отмотанным может быть только эфир.
    json_t not_live = j;
    not_live["live"] = false;
    parsed = parse_playback(not_live);
    REQUIRE(parsed);
    CHECK_FALSE(parsed->m_shifted);
}

TEST_CASE("background settings round trip and forward compatibility") {
    room_settings_t s;
    s.m_name = "x";
    s.m_background.m_kind = background_kind_t::image;
    s.m_background.m_asset = std::string(64, 'a');
    s.m_background.m_origin = "фон.png";
    s.m_background.m_width = 1920;
    s.m_background.m_height = 1080;
    s.m_background.m_dim = 0.3;
    s.m_background.m_blur = 0.25;
    s.m_background.m_fit = background_fit_t::contain;
    s.m_background.m_pos_x = 0.1;
    s.m_background.m_pos_y = 0.9;
    auto parsed = parse_room_settings(json_t::parse(serialize(to_json(s))));
    REQUIRE(parsed);
    CHECK(parsed->m_background == s.m_background);

    // Неизвестный (будущий) вид фона — стандартный фон, а не ошибка разбора.
    json_t future = to_json(s);
    future["background"] = {{"kind", "animated"}, {"asset", "x"}};
    parsed = parse_room_settings(future);
    REQUIRE(parsed);
    CHECK(parsed->m_background.m_kind == background_kind_t::none);

    json_t bad = to_json(s);
    bad["background"]["asset"] = "../../../etc/passwd";
    CHECK_FALSE(parse_room_settings(bad));
    bad = to_json(s);
    bad["background"]["dim"] = 2.0;
    CHECK_FALSE(parse_room_settings(bad));
    CHECK(is_asset_id(std::string(64, 'f')));
    CHECK_FALSE(is_asset_id(std::string(64, 'F')));
    CHECK_FALSE(is_asset_id(std::string(63, 'a')));
}

TEST_CASE("repeat and sponsor skipping settings: round trip and older servers") {
    room_settings_t s;
    s.m_name = "x";
    s.m_repeat = repeat_t::one;
    s.m_skip_sponsors = true;
    auto parsed = parse_room_settings(json_t::parse(serialize(to_json(s))));
    REQUIRE(parsed);
    CHECK(parsed->m_repeat == repeat_t::one);
    CHECK(parsed->m_skip_sponsors);

    // Сервер до 0.3.1 этих полей не присылает — значения по умолчанию.
    json_t old = to_json(s);
    old.erase("repeat");
    old.erase("skip_sponsors");
    parsed = parse_room_settings(old);
    REQUIRE(parsed);
    CHECK(parsed->m_repeat == repeat_t::off);
    CHECK_FALSE(parsed->m_skip_sponsors);

    json_t bad = to_json(s);
    bad["repeat"] = "forever";
    CHECK_FALSE(parse_room_settings(bad));
    CHECK(parse_repeat("all") == repeat_t::all);
    CHECK_FALSE(parse_repeat(""));
}

TEST_CASE("browser extension member: round trip and older servers") {
    member_t m;
    m.m_id = "m3";
    m.m_name = "Аня (браузер)";
    m.m_connected = false;
    m.m_companion = true;
    const json_t j = to_json(m);
    CHECK(j["companion"] == true);
    auto parsed = parse_member(j);
    REQUIRE(parsed);
    CHECK(*parsed == m);

    m.m_companion = false;
    CHECK_FALSE(to_json(m).contains("companion"));
    json_t old = to_json(m);
    auto plain = parse_member(old);
    REQUIRE(plain);
    CHECK_FALSE(plain->m_companion);
}

TEST_CASE("member client version and status error: round trip and older peers") {
    member_t member;
    member.m_id = "m1";
    member.m_name = "Аня";
    member.m_client = "pshonhub/0.4.1";
    auto parsed = parse_member(to_json(member));
    REQUIRE(parsed);
    CHECK(*parsed == member);
    // Старый сервер поля не присылает.
    member.m_client.clear();
    CHECK_FALSE(to_json(member).contains("client"));
    REQUIRE(parse_member(to_json(member)));
    CHECK_FALSE(parse_member(json_t{{"id", "m1"}, {"name", "x"}, {"role", "member"}, {"perms", {{"control", true}, {"queue", true}}},
                                    {"client", std::string(limits::k_max_client + 1, 'v')}}));

    member_status_t status;
    status.m_member_id = "m1";
    status.m_state = member_state_t::error;
    status.m_error = "Видео недоступно";
    auto st = parse_member_status(to_json(status));
    REQUIRE(st);
    CHECK(*st == status);
    status.m_error.clear();
    CHECK_FALSE(to_json(status).contains("error"));
}

TEST_CASE("live: stream info and ICE servers round trip and validation") {
    stream_info_t info;
    info.m_id = "s0001";
    info.m_owner = "m1";
    info.m_name = "Экран";
    info.m_width = 3440;
    info.m_height = 1440;
    info.m_fps = 120;
    info.m_codec = "av1";
    info.m_hdr = true;
    info.m_viewers = {"m2", "m3"};
    info.m_started = 123;
    const auto back = parse_stream_info(to_json(info));
    REQUIRE(back);
    CHECK(*back == info);

    json_t bad = to_json(info);
    bad["w"] = limits::k_max_stream_dim + 1;
    CHECK_FALSE(parse_stream_info(bad));
    bad = to_json(info);
    bad["codec"] = "verylongcodec";
    CHECK_FALSE(parse_stream_info(bad));
    // Незнакомый кодек нового клиента читается: старый клиент просто не сможет его смотреть.
    bad["codec"] = "vvc";
    CHECK(parse_stream_info(bad));

    const ice_server_info_t turn{"turn:t.example:3478?transport=udp", "1:r-m1", "abc="};
    const auto turn_back = parse_ice_server(to_json(turn));
    REQUIRE(turn_back);
    CHECK(turn_back->m_urls == turn.m_urls);
    CHECK(turn_back->m_credential == "abc=");
    CHECK(parse_ice_server(json_t{{"urls", "stun::8787"}}));
    CHECK_FALSE(parse_ice_server(json_t{{"urls", "http://evil"}}));
}

TEST_CASE("live: locator, stream permission and away status are optional for older peers") {
    CHECK(live_locator("s00ab") == "stream:s00ab");
    CHECK(parse_live_locator("stream:s00ab") == "s00ab");
    CHECK_FALSE(parse_live_locator("stream:"));
    CHECK_FALSE(parse_live_locator("stream:../x"));
    CHECK_FALSE(parse_live_locator("https://example.org"));

    const auto old_perms = parse_permissions(json_t{{"control", true}, {"queue", false}});
    REQUIRE(old_perms);
    CHECK(old_perms->m_stream);
    permissions_t perms;
    perms.m_stream = false;
    CHECK(to_json(perms)["stream"] == false);
    CHECK_FALSE(parse_permissions(to_json(perms))->m_stream);

    member_status_t status;
    status.m_away = true;
    const auto status_back = parse_member_status(to_json(status));
    REQUIRE(status_back);
    CHECK(status_back->m_away);
    json_t old_status = to_json(status);
    old_status.erase("away");
    CHECK_FALSE(parse_member_status(old_status)->m_away);
}

TEST_CASE("live session and rejection sequence fields are optional and bounded") {
    auto message = make_message(msg::k_stream_session);
    field_reader_t legacy(message);
    CHECK_FALSE(legacy.optional_integer("seq", 1, INT64_MAX));
    CHECK(legacy.ok());

    message["seq"] = 17;
    const auto parsed = parse_message(serialize(message));
    REQUIRE(parsed);
    field_reader_t session(*parsed);
    CHECK(session.optional_integer("seq", 1, INT64_MAX) == 17);
    CHECK(session.ok());

    message["seq"] = "17";
    field_reader_t invalid(message);
    CHECK_FALSE(invalid.optional_integer("seq", 1, INT64_MAX));
    CHECK_FALSE(invalid.ok());

    const auto rejection = make_error_message("limit", "too many viewers", 17);
    field_reader_t error(rejection);
    CHECK(error.optional_integer("seq", 1, INT64_MAX) == 17);
    CHECK(error.ok());
}

TEST_CASE("room summary round trip and backward compatibility") {
    room_summary_t s;
    s.m_id = "kino";
    s.m_name = "Киноклуб";
    s.m_members = 4;
    s.m_has_password = true;
    s.m_now_playing = "Big Buck Bunny";
    s.m_playback_state = room_playback_state_t::playing;
    s.m_queue_size = 3;
    s.m_persistent = true;
    s.m_member_names = {"Саша", "Марина"};
    s.m_streams = {{"Марина", "Закулисье"}};

    const auto parsed = parse_room_summary(json_t::parse(serialize(to_json(s))));
    REQUIRE(parsed);
    CHECK(*parsed == s);

    // Сообщение старого сервера без новых полей читается с разумными значениями по умолчанию.
    const json_t legacy = {
        {"id", "r1"},
        {"name", "Старая"},
        {"members", 2},
        {"has_password", false},
        {"now_playing", "Клип"},
    };
    const auto legacy_parsed = parse_room_summary(legacy);
    REQUIRE(legacy_parsed);
    CHECK(legacy_parsed->m_id == "r1");
    CHECK(legacy_parsed->m_playback_state == room_playback_state_t::idle);
    CHECK(legacy_parsed->m_queue_size == 0);
    CHECK_FALSE(legacy_parsed->m_persistent);
    CHECK(legacy_parsed->m_member_names.empty());
    CHECK(legacy_parsed->m_streams.empty());

    // Неизвестное состояние воспроизведения не ломает разбор карточки.
    json_t future = to_json(s);
    future["playback_state"] = "unknown_future_state";
    CHECK(parse_room_summary(future));

    json_t bad = to_json(s);
    bad["member_names"] = {123};
    CHECK_FALSE(parse_room_summary(bad));

    bad = to_json(s);
    bad["queue_size"] = -1;
    CHECK_FALSE(parse_room_summary(bad));
}

TEST_CASE("streamer round trip, validation and room snapshot compatibility") {
    streamer_t st;
    st.m_id = "s01";
    st.m_platform = "twitch";
    st.m_channel = "nix";
    st.m_locator = "https://www.twitch.tv/nix";
    st.m_name = "Nix";

    const json_t j = to_json(st);
    const auto parsed = parse_streamer(json_t::parse(serialize(j)));
    REQUIRE(parsed);
    CHECK(*parsed == st);

    // Очистка управляющих символов в имени и обязательность ключевых полей.
    json_t dirty = j;
    dirty["name"] = "Nix\n\tLive";
    const auto cleaned = parse_streamer(dirty);
    REQUIRE(cleaned);
    CHECK(cleaned->m_name == "NixLive");

    json_t bad = j;
    bad["platform"] = "Twitch!";
    CHECK_FALSE(parse_streamer(bad));
    bad = j;
    bad["channel"] = "";
    CHECK_FALSE(parse_streamer(bad));
    bad = j;
    bad.erase("locator");
    CHECK_FALSE(parse_streamer(bad));

    // Снимок комнаты поддерживает массив streamers и остаётся совместимым со старыми серверами без него.
    room_snapshot_t snap;
    snap.m_room_id = "r1";
    snap.m_settings.m_name = "Комната";
    snap.m_streamers = {st};
    const json_t snap_json = to_json(snap);
    const auto snap_back = parse_room_snapshot(snap_json);
    REQUIRE(snap_back);
    CHECK(snap_back->m_streamers == snap.m_streamers);

    json_t legacy_snap = snap_json;
    legacy_snap.erase("streamers");
    const auto legacy_back = parse_room_snapshot(legacy_snap);
    REQUIRE(legacy_back);
    CHECK(legacy_back->m_streamers.empty());
}

TEST_CASE("deferred round trip, validation and snapshot compatibility") {
    media_item_t v;
    v.m_id = "di1";
    v.m_source = "youtube";
    v.m_locator = "https://www.youtube.com/watch?v=aqz-KE-bpKQ";
    v.m_title = "Big Buck Bunny";
    v.m_author = "Blender";
    v.m_thumbnail = "https://i.ytimg.com/vi/aqz-KE-bpKQ/hq.jpg";
    v.m_duration = 634;

    deferred_entry_t ev;
    ev.m_id = "d1";
    ev.m_kind = deferred_kind_t::video;
    ev.m_title = "Big Buck Bunny";
    ev.m_author = "Blender";
    ev.m_thumbnail = v.m_thumbnail;
    ev.m_added_by = "Аня";
    ev.m_added_at = 1'700'000'100;
    ev.m_position = 125.5;
    ev.m_total_items = 1;
    ev.m_items = {v};

    media_item_t ep1 = v;
    ep1.m_id = "di2";
    ep1.m_locator = "https://www.youtube.com/watch?v=ep1";
    ep1.m_title = "Лекция 1";
    media_item_t ep2 = v;
    ep2.m_id = "di3";
    ep2.m_locator = "https://www.youtube.com/watch?v=ep2";
    ep2.m_title = "Лекция 2";

    deferred_entry_t epl;
    epl.m_id = "d2";
    epl.m_kind = deferred_kind_t::playlist;
    epl.m_group_id = "yt:PL1";
    epl.m_title = "MIT 6.006";
    epl.m_author = "MIT";
    epl.m_added_by = "Боря";
    epl.m_added_at = 1'700'000'200;
    epl.m_total_items = 6;
    epl.m_items = {ep1, ep2};

    deferred_list_t list;
    list.m_revision = 4;
    list.m_entries = {ev, epl};

    const json_t list_json = to_json(list);
    const auto parsed = parse_deferred_list(json_t::parse(serialize(list_json)));
    REQUIRE(parsed);
    CHECK(*parsed == list);

    // Очистка управляющих символов в added_by и сброс позиции у плейлиста.
    json_t dirty = to_json(epl);
    dirty["added_by"] = "Боря\n\t";
    dirty["pos"] = 42.0;
    const auto cleaned = parse_deferred_entry(dirty);
    REQUIRE(cleaned);
    CHECK(cleaned->m_added_by == "Боря");
    CHECK(cleaned->m_position == 0.0);

    // Отклоняем некорректные записи.
    json_t bad = to_json(ev);
    bad["kind"] = "stream";
    CHECK_FALSE(parse_deferred_entry(bad));

    bad = to_json(ev);
    bad["thumbnail"] = "file:///etc/passwd";
    CHECK_FALSE(parse_deferred_entry(bad));

    bad = to_json(ev);
    bad["items"] = json_t::array();
    CHECK_FALSE(parse_deferred_entry(bad));

    bad = to_json(ev);
    bad["items"].push_back(to_json(ep1));
    CHECK_FALSE(parse_deferred_entry(bad));

    bad = to_json(ev);
    bad["items"][0]["live"] = true;
    CHECK_FALSE(parse_deferred_entry(bad));

    bad = to_json(ev);
    bad["items"][0]["source"] = "live";
    bad["items"][0]["locator"] = "stream:abc";
    CHECK_FALSE(parse_deferred_entry(bad));

    // Ограничение суммарного количества видео (k_max_deferred_items).
    deferred_list_t overflow;
    overflow.m_revision = 1;
    for (size_t i = 0; i < 11; ++i) {
        deferred_entry_t chunk = epl;
        chunk.m_id = std::format("dx{}", i);
        chunk.m_items.assign(50, ep1);
        overflow.m_entries.push_back(std::move(chunk));
    }
    CHECK_FALSE(parse_deferred_list(to_json(overflow)));

    // Снимок комнаты поддерживает deferred и остаётся совместим со старым снимком без него.
    room_snapshot_t snap;
    snap.m_room_id = "r1";
    snap.m_settings.m_name = "Комната";
    snap.m_deferred = list;
    const json_t snap_json = to_json(snap);
    const auto snap_back = parse_room_snapshot(snap_json);
    REQUIRE(snap_back);
    CHECK(snap_back->m_deferred == list);

    json_t legacy_snap = snap_json;
    legacy_snap.erase("deferred");
    const auto legacy_back = parse_room_snapshot(legacy_snap);
    REQUIRE(legacy_back);
    CHECK(legacy_back->m_deferred.m_entries.empty());
}

TEST_CASE("watch_progress round trip, validation and snapshot compatibility") {
    watch_progress_t wp;
    wp.m_source = "youtube";
    wp.m_locator = "https://www.youtube.com/watch?v=abc";
    wp.m_position = 123.5;
    wp.m_duration = 600.0;
    wp.m_updated_at = 1734000000;

    const json_t wp_json = to_json(wp);
    const auto wp_back = parse_watch_progress(json_t::parse(serialize(wp_json)));
    REQUIRE(wp_back);
    CHECK(*wp_back == wp);

    // Некорректные записи отклоняются.
    json_t bad = wp_json;
    bad["source"] = "";
    CHECK_FALSE(parse_watch_progress(bad));

    bad = wp_json;
    bad["source"] = "live";
    CHECK_FALSE(parse_watch_progress(bad));

    bad = wp_json;
    bad["locator"] = "";
    CHECK_FALSE(parse_watch_progress(bad));

    bad = wp_json;
    bad["pos"] = -1.0;
    CHECK_FALSE(parse_watch_progress(bad));

    bad = wp_json;
    bad["dur"] = -5.0;
    CHECK_FALSE(parse_watch_progress(bad));

    // Снимок комнаты переносит progress и совместим со старым снимком без него.
    room_snapshot_t snap;
    snap.m_room_id = "r1";
    snap.m_settings.m_name = "Комната";
    snap.m_progress = {wp};
    const json_t snap_json = to_json(snap);
    const auto snap_back = parse_room_snapshot(snap_json);
    REQUIRE(snap_back);
    CHECK(snap_back->m_progress == snap.m_progress);

    json_t legacy_snap = snap_json;
    legacy_snap.erase("progress");
    const auto legacy_back = parse_room_snapshot(legacy_snap);
    REQUIRE(legacy_back);
    CHECK(legacy_back->m_progress.empty());

    // Нулевая позиция недопустима в снимке (pos == 0 означает удаление при progress_update).
    json_t bad_snap = snap_json;
    bad_snap["progress"][0]["pos"] = 0.0;
    CHECK_FALSE(parse_room_snapshot(bad_snap));
}

TEST_CASE("normalize_web_url validates and canonicalizes origins") {
    CHECK(normalize_web_url("https://pshonhub.mooo.com") == "https://pshonhub.mooo.com");
    CHECK(normalize_web_url("  https://pshonhub.mooo.com/  ") == "https://pshonhub.mooo.com");
    CHECK(normalize_web_url("https://EXAMPLE.com:443/") == "https://example.com");
    CHECK(normalize_web_url("https://EXAMPLE.com:8443/") == "https://example.com:8443");
    CHECK(normalize_web_url("http://127.0.0.1:8080") == "http://127.0.0.1:8080");
    CHECK(normalize_web_url("http://localhost:80/") == "http://localhost");
    CHECK(normalize_web_url("http://[::1]:3000/") == "http://[::1]:3000");

    CHECK_FALSE(normalize_web_url(""));
    CHECK_FALSE(normalize_web_url("http://example.com"));
    CHECK_FALSE(normalize_web_url("https://user@example.com"));
    CHECK_FALSE(normalize_web_url("https://@example.com"));
    CHECK_FALSE(normalize_web_url("https://example.com?a=1"));
    CHECK_FALSE(normalize_web_url("https://example.com#frag"));
    CHECK_FALSE(normalize_web_url("https://example.com/r/123"));
    CHECK_FALSE(normalize_web_url("javascript:alert(1)"));
    CHECK_FALSE(normalize_web_url("https://example.com/" + std::string(limits::k_max_web_url, 'a')));
}
