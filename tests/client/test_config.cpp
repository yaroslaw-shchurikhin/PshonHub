#include "core/worker_pool.hpp"
#include <fstream>
#include <pshon/core/file.hpp>
#include <thread>
#include <vector>
#include "client/room_client.hpp"
#include "config/settings.hpp"
#include "net/proxy.hpp"

#include <doctest/doctest.h>

#include <filesystem>

using namespace ph;

TEST_CASE("settings round trip and tolerance") {
    config::settings_t s;
    s.m_display_name = "Тест";
    s.m_proxy_enabled = true;
    s.m_proxy_for_source["direct"] = false;
    s.m_recent_rooms.push_back({"ws://a/ws", "abc", "Room", "m1", "tok"});
    s.m_pip_window = {10, 20, 480, 270, false};
    const auto restored = config::deserialize(config::serialize(s));
    CHECK(restored.m_display_name == "Тест");
    CHECK(restored.proxy_for("youtube"));
    CHECK_FALSE(restored.proxy_for("direct"));
    REQUIRE(restored.m_recent_rooms.size() == 1);
    CHECK(restored.m_recent_rooms[0].m_token == "tok");
    CHECK(restored.m_pip_window.m_width == 480);
    CHECK(restored.m_broadcast_layout == "grid");
    CHECK(restored.m_broadcast_places.empty());

    // Свободная раскладка «Эфиров»: режим и места плиток по слотам.
    s.m_broadcast_layout = "free";
    s.m_broadcast_places = {{"shared", 0.25f, 0.5f, 0.5f, 0.5f, 7}, {"broadcast-1", 0, 0, 0.4f, 0.3f, 3}};
    const auto with_places = config::deserialize(config::serialize(s));
    CHECK(with_places.m_broadcast_layout == "free");
    REQUIRE(with_places.m_broadcast_places.size() == 2);
    CHECK(with_places.m_broadcast_places[0].m_slot == "shared");
    CHECK(with_places.m_broadcast_places[0].m_x == doctest::Approx(0.25f));
    CHECK(with_places.m_broadcast_places[0].m_z == 7);
    CHECK(with_places.m_broadcast_places[1].m_h == doctest::Approx(0.3f));
    const auto bad_places = config::deserialize(
        R"({"broadcast_layout":"spiral","broadcast_places":[{"slot":"shared","x":0.9,"y":-1,"w":0.5,"h":2},)"
        R"({"slot":"","w":0.5,"h":0.5},{"slot":"broadcast-1","w":0,"h":0.5},"junk"]})");
    CHECK(bad_places.m_broadcast_layout == "grid");
    REQUIRE(bad_places.m_broadcast_places.size() == 1);
    CHECK(bad_places.m_broadcast_places[0].m_x + bad_places.m_broadcast_places[0].m_w <= 1.0f);
    CHECK(bad_places.m_broadcast_places[0].m_y == doctest::Approx(0.0f));
    CHECK(bad_places.m_broadcast_places[0].m_h == doctest::Approx(1.0f));

    const auto broken = config::deserialize(R"({"volume":"loud","pip_opacity":5,"theme":"light","ui_scale":-3})");
    CHECK(broken.m_volume == doctest::Approx(80));
    CHECK(broken.m_pip_opacity == doctest::Approx(1.0f));
    CHECK(broken.m_theme == config::theme_t::light);
    CHECK(broken.m_ui_scale == doctest::Approx(0.0f));
    CHECK(config::deserialize("garbage").m_server_url == config::settings_t{}.m_server_url);
}

TEST_CASE("settings file save/load") {
    const auto dir = std::filesystem::temp_directory_path() / "pshonhub_test_settings";
    std::filesystem::remove_all(dir);
    config::settings_t s;
    s.m_volume = 33;
    REQUIRE(config::save(dir / "settings.json", s));
    auto loaded = config::load(dir / "settings.json");
    REQUIRE(loaded);
    CHECK(loaded->m_volume == doctest::Approx(33));
    std::filesystem::remove_all(dir);
}

TEST_CASE("proxy parsing") {
    auto p = net::socks_proxy_t::parse("127.0.0.1:2080");
    REQUIRE(p);
    CHECK(p->m_port == 2080);
    CHECK(p->url() == "socks5h://127.0.0.1:2080");
    p = net::socks_proxy_t::parse("socks5://u:p@proxy.local:1080");
    REQUIRE(p);
    CHECK(p->m_user == "u");
    CHECK(p->url() == "socks5h://u:p@proxy.local:1080");
    CHECK_FALSE(net::socks_proxy_t::parse("http://127.0.0.1:8080"));
}

TEST_CASE("join targets and invite links") {
    auto t = client::parse_join_target("ABC123def456");
    REQUIRE(t);
    CHECK(t->m_room == "abc123def456");
    CHECK(t->m_server.empty());

    const auto link = client::make_invite_link("wss://watch.example.com/ws", "abc123");
    t = client::parse_join_target(link);
    REQUIRE(t);
    CHECK(t->m_server == "wss://watch.example.com/ws");
    CHECK(t->m_room == "abc123");

    t = client::parse_join_target("ws://host:8787/ws?room=xyz");
    REQUIRE(t);
    CHECK(t->m_server == "ws://host:8787/ws");
    CHECK_FALSE(client::parse_join_target("bad room!"));

    CHECK(client::make_web_invite_link("https://pshonhub.mooo.com/", "ABC123def456") ==
          "https://pshonhub.mooo.com/r/abc123def456");
    CHECK(client::make_web_invite_link("http://insecure.example.com", "abc123").empty());
    CHECK(client::make_web_invite_link("https://pshonhub.mooo.com", "bad room!").empty());

    t = client::parse_join_target("https://pshonhub.mooo.com/r/1e81590d02b5");
    REQUIRE(t);
    CHECK(t->m_server == "wss://pshonhub.mooo.com/ws");
    CHECK(t->m_room == "1e81590d02b5");

    t = client::parse_join_target("http://127.0.0.1:8080/r/ABC123/");
    REQUIRE(t);
    CHECK(t->m_server == "ws://127.0.0.1:8080/ws");
    CHECK(t->m_room == "abc123");

    CHECK_FALSE(client::parse_join_target("https://pshonhub.mooo.com/r/bad!id"));
    CHECK_FALSE(client::parse_join_target("https://pshonhub.mooo.com/other/abc123"));
    CHECK_FALSE(client::parse_join_target("http://example.com/r/abc123"));
}

TEST_CASE("youtube sign-in browser setting accepts only known browsers") {
    CHECK(config::deserialize(R"({"youtube_auth_browser":"safari"})").m_youtube_auth_browser == "safari");
    CHECK(config::deserialize(R"({"youtube_auth_browser":"zen"})").m_youtube_auth_browser == "zen");
    CHECK(config::deserialize(R"({"youtube_auth_browser":"firefox:profile; rm -rf"})").m_youtube_auth_browser.empty());
    config::settings_t s;
    s.m_youtube_auth_browser = "chrome";
    CHECK(config::deserialize(config::serialize(s)).m_youtube_auth_browser == "chrome");
}

TEST_CASE("update settings defaults, round trip and old files") {
    const config::settings_t defaults;
    CHECK(defaults.m_update_check_automatically);
    CHECK_FALSE(defaults.m_update_download_automatically);

    config::settings_t s;
    s.m_update_check_automatically = false;
    s.m_update_download_automatically = true;
    const auto restored = config::deserialize(config::serialize(s));
    CHECK_FALSE(restored.m_update_check_automatically);
    CHECK(restored.m_update_download_automatically);

    const auto old_file = config::deserialize(R"({"version":1,"volume":50})");
    CHECK(old_file.m_update_check_automatically);
    CHECK_FALSE(old_file.m_update_download_automatically);

    const auto broken = config::deserialize(R"({"update_check_automatically":"yes","update_download_automatically":1})");
    CHECK(broken.m_update_check_automatically);
    CHECK_FALSE(broken.m_update_download_automatically);
}

TEST_CASE("video decoding is off in a hidden window by default and the choice is saved") {
    CHECK(config::settings_t{}.m_video_off_when_hidden);
    CHECK(config::deserialize("{}").m_video_off_when_hidden);
    config::settings_t s;
    s.m_video_off_when_hidden = false;
    CHECK_FALSE(config::deserialize(config::serialize(s)).m_video_off_when_hidden);
}

TEST_CASE("stream chat settings defaults, round trip and range check") {
    const config::settings_t defaults;
    CHECK(defaults.m_chat_enabled);
    CHECK(defaults.m_chat_delay_s == 0);

    config::settings_t s;
    s.m_chat_enabled = false;
    s.m_chat_delay_s = 15;
    const auto restored = config::deserialize(config::serialize(s));
    CHECK_FALSE(restored.m_chat_enabled);
    CHECK(restored.m_chat_delay_s == 15);

    CHECK(config::deserialize(R"({"chat_delay_s":-5})").m_chat_delay_s == 0);
    CHECK(config::deserialize(R"({"chat_delay_s":61})").m_chat_delay_s == 0);
    CHECK(config::deserialize(R"({"chat_delay_s":60})").m_chat_delay_s == 60);
    CHECK(config::deserialize(R"({"chat_enabled":"yes","chat_delay_s":"bad"})").m_chat_enabled);
}

TEST_CASE("pip keeps main window visible by default and migrates v1 settings") {
    CHECK_FALSE(config::settings_t{}.m_pip_hide_main);
    CHECK_FALSE(config::deserialize("{}").m_pip_hide_main);
    CHECK_FALSE(config::deserialize(R"({"version":1,"pip_hide_main":true})").m_pip_hide_main);
    CHECK(config::deserialize(R"({"version":4294967297,"pip_hide_main":true})").m_pip_hide_main);
    CHECK_FALSE(config::deserialize(R"({"pip_hide_main":true})").m_pip_hide_main);

    config::settings_t s;
    s.m_pip_hide_main = true;
    CHECK(config::deserialize(config::serialize(s)).m_pip_hide_main);
    CHECK_FALSE(config::deserialize(R"({"version":2,"pip_hide_main":"yes"})").m_pip_hide_main);
}

TEST_CASE("auto-rejoin room setting defaults, round trip and target selection") {
    const config::settings_t defaults;
    CHECK_FALSE(defaults.m_auto_rejoin_room);
    CHECK_FALSE(defaults.m_rejoin_last_room);
    CHECK(defaults.auto_rejoin_target() == nullptr);

    config::settings_t s;
    s.m_auto_rejoin_room = true;
    s.m_rejoin_last_room = true;
    s.m_recent_rooms.push_back({"wss://watch.example.com/ws", "abc123", "Room", "m1", "tok"});
    const auto restored = config::deserialize(config::serialize(s));
    CHECK(restored.m_auto_rejoin_room);
    CHECK(restored.m_rejoin_last_room);
    REQUIRE(restored.auto_rejoin_target() != nullptr);
    CHECK(restored.auto_rejoin_target()->m_server == "wss://watch.example.com/ws");
    CHECK(restored.auto_rejoin_target()->m_room == "abc123");

    config::settings_t disabled = restored;
    disabled.m_auto_rejoin_room = false;
    CHECK(disabled.auto_rejoin_target() == nullptr);

    config::settings_t left = restored;
    left.m_rejoin_last_room = false;
    CHECK(left.auto_rejoin_target() == nullptr);

    config::settings_t empty = restored;
    empty.m_recent_rooms.clear();
    CHECK(empty.auto_rejoin_target() == nullptr);

    config::settings_t no_server = restored;
    no_server.m_recent_rooms[0].m_server.clear();
    CHECK(no_server.auto_rejoin_target() == nullptr);

    const auto old_file = config::deserialize(R"({"version":2,"volume":50})");
    CHECK_FALSE(old_file.m_auto_rejoin_room);
    CHECK_FALSE(old_file.m_rejoin_last_room);

    const auto broken = config::deserialize(R"({"auto_rejoin_room":"yes","rejoin_last_room":1})");
    CHECK_FALSE(broken.m_auto_rejoin_room);
    CHECK_FALSE(broken.m_rejoin_last_room);
}

TEST_CASE("notification sound settings defaults, round trip, clamping and old files") {
    const config::settings_t defaults;
    CHECK(defaults.m_notify_sounds);
    CHECK(defaults.m_notify_volume == 70);

    config::settings_t s;
    s.m_notify_sounds = false;
    s.m_notify_volume = 35;
    const auto restored = config::deserialize(config::serialize(s));
    CHECK_FALSE(restored.m_notify_sounds);
    CHECK(restored.m_notify_volume == 35);

    CHECK(config::deserialize(R"({"notify_volume":-10})").m_notify_volume == 0);
    CHECK(config::deserialize(R"({"notify_volume":150})").m_notify_volume == 100);

    const auto old_file = config::deserialize(R"({"version":2,"volume":50})");
    CHECK(old_file.m_notify_sounds);
    CHECK(old_file.m_notify_volume == 70);

    const auto broken = config::deserialize(R"({"notify_sounds":"yes","notify_volume":"loud"})");
    CHECK(broken.m_notify_sounds);
    CHECK(broken.m_notify_volume == 70);
}

TEST_CASE("settings writer drains queued snapshots and preserves legacy input") {
    const auto dir = std::filesystem::temp_directory_path() / "pshonhub_settings_queue";
    std::filesystem::create_directories(dir);
    const auto file = dir / u8"настройки.json";
    std::ofstream(file) << R"({"volume":42})";
    auto loaded = config::load(file);
    REQUIRE(loaded);
    REQUIRE(loaded->m_volume == 42);
    worker_pool_t writer(1);
    for (int volume : {43, 44}) {
        loaded->m_volume = volume;
        writer.submit([file, snapshot = *loaded] {
            auto result = config::save(file, snapshot);
            static_cast<void>(result);
        });
    }
    writer.shutdown();
    std::ifstream in(file, std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>{in}, {});
    CHECK(bytes == config::serialize(*loaded));
    in.close();
    CHECK_FALSE(config::save(file / "child", *loaded));
    std::filesystem::remove_all(dir);
}

TEST_CASE("v1.5.0 settings fixture round-trip, schema versions, and preservation on write failure") {
    const std::string v150_fixture = R"({
  "version": 2,
  "display_name": "Зритель 🎬",
  "theme": "light",
  "ui_scale": 1.25,
  "server_url": "wss://watch.example.com/ws",
  "recent_rooms": [{"server": "wss://watch.example.com/ws", "room": "1e81590d02b5", "name": "Прачечная", "member_id": "m1", "token": "tok"}],
  "auto_rejoin_room": true,
  "rejoin_last_room": "1e81590d02b5",
  "volume": 85.0,
  "muted": false,
  "max_height": 1080,
  "main_window": {"x": 10, "y": 20, "width": 1440, "height": 900, "maximized": true},
  "pip_window": {"x": 50, "y": 60, "width": 480, "height": 270, "maximized": false},
  "pip_opacity": 0.9,
  "pip_always_on_top": true,
  "pip_hide_main": true,
  "broadcast_layout": "focus",
  "broadcast_places": [{"slot": "room", "x": 0.1, "y": 0.2, "w": 0.5, "h": 0.5, "z": 2}],
  "notify_room_activity": false,
  "notify_in_fullscreen": true,
  "notify_sounds": true,
  "notify_volume": 65,
  "live_fps": 60.0,
  "live_height": 720,
  "live_codec": "hevc"
})";
    const auto parsed = config::deserialize(v150_fixture);
    CHECK(parsed.m_display_name == "Зритель 🎬");
    CHECK(parsed.m_theme == config::theme_t::light);
    CHECK(parsed.m_ui_scale == doctest::Approx(1.25));
    CHECK(parsed.m_main_window.m_width == 1440);
    CHECK(parsed.m_main_window.m_maximized);
    CHECK(parsed.m_pip_window.m_width == 480);
    CHECK(parsed.m_pip_opacity == doctest::Approx(0.9));
    CHECK(parsed.m_pip_always_on_top);
    CHECK(parsed.m_pip_hide_main);
    CHECK(parsed.m_broadcast_layout == "focus");
    REQUIRE(parsed.m_broadcast_places.size() == 1);
    CHECK(parsed.m_broadcast_places[0].m_slot == "room");
    REQUIRE(parsed.m_recent_rooms.size() == 1);
    CHECK(parsed.m_recent_rooms[0].m_name == "Прачечная");
    CHECK_FALSE(parsed.m_notify_room_activity);
    CHECK(parsed.m_notify_in_fullscreen);
    CHECK(parsed.m_notify_volume == 65);
    CHECK(parsed.m_live_codec == "hevc");

    const auto roundtrip = config::deserialize(config::serialize(parsed));
    CHECK(roundtrip.m_display_name == parsed.m_display_name);
    CHECK(roundtrip.m_pip_hide_main == parsed.m_pip_hide_main);
    CHECK(roundtrip.m_broadcast_layout == parsed.m_broadcast_layout);

    // Schema version edge cases and corrupted JSON
    CHECK(config::deserialize(R"({"version":99,"pip_hide_main":true})").m_pip_hide_main);
    CHECK_FALSE(config::deserialize(R"({"version":-1,"pip_hide_main":true})").m_pip_hide_main);
    CHECK_FALSE(config::deserialize(R"({"version":"2","pip_hide_main":true})").m_pip_hide_main);
    CHECK(config::deserialize(R"({"version":2.5,"pip_hide_main":true})").m_pip_hide_main);
    CHECK(config::deserialize("{broken json").m_volume == doctest::Approx(config::settings_t{}.m_volume));

    // Missing parent dir, Unicode filename, and preservation after failed write
    const auto root = std::filesystem::temp_directory_path() / "pshonhub_cfg_persist_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const auto nested = root / u8"папка" / u8"настройки.json";
    REQUIRE(config::save(nested, parsed));
    const std::string valid_before = config::serialize(parsed);
    config::settings_t modified = parsed;
    modified.m_volume = 11.0;
    CHECK_FALSE(config::save(nested / "child.json", modified));
    std::ifstream in(nested, std::ios::binary);
    const std::string after(std::istreambuf_iterator<char>{in}, {});
    CHECK(after == valid_before);
    std::filesystem::remove_all(root, ec);
}

TEST_CASE("concurrent atomic writes keep valid complete JSON and leave no temp files") {
    const auto dir = std::filesystem::temp_directory_path() / "pshonhub_atomic_concurrent";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    const auto file = dir / "settings.json";
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 20; ++i) {
                config::settings_t s;
                s.m_volume = static_cast<double>((t * 20 + i) % 100);
                s.m_display_name = "user_" + std::to_string(t) + "_" + std::to_string(i);
                static_cast<void>(pshon::core::write_file_atomic(file, config::serialize(s)));
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    auto loaded = config::load(file);
    REQUIRE(loaded);
    CHECK(loaded->m_display_name.starts_with("user_"));
    int file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        ++file_count;
        CHECK(entry.path().filename() == "settings.json");
    }
    CHECK(file_count == 1);
    std::filesystem::remove_all(dir, ec);
}
