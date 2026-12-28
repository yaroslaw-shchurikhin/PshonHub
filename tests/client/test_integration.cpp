#include "client/media_service.hpp"
#include "media/byte_pipe.hpp"
#include "client/playback_controller.hpp"
#include "client/room_client.hpp"
#include "core/log.hpp"
#include "core/worker_pool.hpp"
#include "protocol/codec.hpp"
#include "server/ws_server.hpp"
#include "test_support.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <vector>

using namespace ph;
using namespace ph::test;

namespace {

// Живой край имитации эфира в метках времени потока: эфир идёт давно, метки у всех участников общие.
const int64_t g_live_t0_us = time::steady_us();
double live_edge_now() {
    return 50'000.0 + static_cast<double>(time::steady_us() - g_live_t0_us) / 1e6;
}

// Плеер-имитация: позиция идёт по монотонным часам, загрузка и перемотка занимают время.
class fake_player_t final : public player::player_t {
public:
    uint64_t load(const media::playback_request_t& request, const player::load_options_t& options) override {
        ++m_status.m_load_generation;
        m_status.m_has_media = false;
        m_status.m_started = false;
        m_status.m_eof = false;
        m_status.m_paused = options.m_paused;
        m_status.m_duration = request.m_duration;
        m_base = options.m_start;
        m_base_us = time::steady_us();
        m_status.m_start_time = 0;
        if (request.m_is_live && request.m_live_seekable) {
            // Перематываемый эфир: окно в 10 минут до живого края; без начальной позиции плеер встаёт
            // на край со своей задержкой (у участников она разная, как у настоящих CDN).
            const double edge = live_edge_now();
            m_status.m_start_time = edge - 600;
            m_status.m_duration = 600;
            m_base = options.m_start > 0.01 ? options.m_start : edge - m_live_latency;
        }
        m_ready_at_us = m_base_us + 150'000;
        m_loads++;
        if (m_forbidden_loads > 0) {
            // Имитация отказа сервера видео (HTTP 403) для этой загрузки.
            --m_forbidden_loads;
            m_ready_at_us = 0;
            m_events.push_back({player::player_event_kind_t::failed, m_status.m_load_generation, "HTTP error 403", true});
        }
        return m_status.m_load_generation;
    }
    void stop() override {
        ++m_status.m_load_generation;
        m_status.m_has_media = false;
        m_ready_at_us = 0;
    }
    void set_paused(bool paused) override {
        if (paused == m_status.m_paused) {
            return;
        }
        rebase();
        m_status.m_paused = paused;
    }
    void seek(double position) override {
        m_base = position;
        m_base_us = time::steady_us();
        m_status.m_seeking = true;
        m_status.m_started = false;
        m_seek_done_us = m_base_us + 80'000;
        m_seeks++;
    }
    void set_speed(double speed) override {
        rebase();
        m_status.m_speed = speed;
    }
    void set_volume(double) override {}
    void set_muted(bool) override {}
    void set_audio_track(int64_t) override {}
    void set_subtitle_track(int64_t) override {}
    void add_subtitle(const media::subtitle_option_t&) override {}
    void set_video_enabled(bool enabled) override { m_status.m_video_enabled = enabled; }

    void process_events() override {
        const int64_t now = time::steady_us();
        if (m_ready_at_us && now >= m_ready_at_us && !m_status.m_has_media) {
            m_status.m_has_media = true;
            m_base_us = now;
            m_events.push_back({player::player_event_kind_t::loaded, m_status.m_load_generation, {}, false});
            if (!m_hold_first_frame) {
                show_first_frame();
            }
        }
        if (m_seek_done_us && now >= m_seek_done_us) {
            m_seek_done_us = 0;
            m_status.m_seeking = false;
            m_status.m_started = true;
            m_base_us = now;
            m_events.push_back({player::player_event_kind_t::restarted, m_status.m_load_generation, {}, false});
        }
        m_status.m_position = position();
        m_status.m_position_time_us = now;
    }
    const player::player_status_t& status() const override { return m_status; }
    std::vector<player::player_event_t> take_events() override { return std::exchange(m_events, {}); }

    double position() const {
        if (!m_status.m_has_media || m_status.m_paused || m_status.m_seeking) {
            return m_base;
        }
        return m_base + static_cast<double>(time::steady_us() - m_base_us) / 1e6 * m_status.m_speed;
    }
    bool playing() const { return m_status.m_has_media && !m_status.m_paused && !m_status.m_seeking; }
    // Имитация пропавшей дорожки: файл играет дальше, но данные части потока не загружаются.
    void fail_stream() {
        m_events.push_back({player::player_event_kind_t::stream_failing, m_status.m_load_generation, "HTTP error 404", false});
    }

    // Первый кадр после загрузки появляется, только когда это разрешат (show_first_frame): имитация
    // плеера, у которого ещё нет данных опорного кадра.
    void show_first_frame() {
        m_status.m_started = true;
        m_base_us = time::steady_us();
        m_events.push_back({player::player_event_kind_t::restarted, m_status.m_load_generation, {}, false});
    }

    int m_loads = 0;
    int m_seeks = 0;
    double m_live_latency = 3.0; // отставание от живого края при открытии эфира без позиции
    bool m_hold_first_frame = false;
    int m_forbidden_loads = 0; // сколько следующих загрузок завершатся 403

private:
    void rebase() {
        m_base = position();
        m_base_us = time::steady_us();
    }

    player::player_status_t m_status;
    std::vector<player::player_event_t> m_events;
    double m_base = 0;
    int64_t m_base_us = 0;
    int64_t m_ready_at_us = 0;
    int64_t m_seek_done_us = 0;
};

// Поток эфира без сети: запоминает паузу и перезапуски с опорного кадра.
class pause_feed_t final : public media::live_feed_t {
public:
    std::shared_ptr<media::byte_pipe_t> pipe() const override { return m_pipe; }
    uint64_t generation() const override { return 1; }
    double on_position(int64_t, double) override { return 1.0; }
    void resync() override { ++m_resyncs; }
    void set_audio_only(bool) override {}
    void set_paused(bool paused) override { m_paused = paused; }
    std::string state_text() const override { return {}; }
    bool failed() const override { return false; }

    std::shared_ptr<media::byte_pipe_t> m_pipe = std::make_shared<media::byte_pipe_t>(4096);
    std::atomic<bool> m_paused{false};
    std::atomic<int> m_resyncs{0};
};

class fake_source_t final : public media::source_t {
public:
    fake_source_t() {
        m_info.m_id = "fake";
        m_info.m_display_name = "Fake";
        m_info.m_caps = {media::capability_t::seek, media::capability_t::skip_segments};
    }
    result_t<std::vector<media::skip_segment_t>> skip_segments(const media_item_t&, const media::source_context_t&) override {
        return std::vector<media::skip_segment_t>{{30.0, 45.0, "sponsor"}};
    }
    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override { return input.starts_with("fake:"); }
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input, const media::source_context_t&) override {
        media_item_t item;
        item.m_source = "fake";
        item.m_locator = std::string(input);
        item.m_title = "Fake video";
        item.m_duration = 600;
        return std::vector<media_item_t>{item};
    }
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item, const media::playback_preferences_t&,
                                                         const media::source_context_t&) override {
        {
            std::lock_guard lock(m_mutex);
            m_resolved.push_back(item.m_locator);
        }
        media::playback_request_t request;
        if (m_feed && protocol::parse_live_locator(item.m_locator)) {
            // Эфир участника: плеер читает поток фида, а не URL.
            request.m_feed = m_feed;
            request.m_pipe_format = "mpegts";
            request.m_is_live = true;
            request.m_seekable = false;
            return request;
        }
        request.m_streams.push_back({"fake://" + item.m_locator, media::stream_kind_t::combined});
        request.m_duration = item.m_duration;
        if (item.m_locator.starts_with("fake:live")) {
            request.m_is_live = true;
            request.m_seekable = false;
            request.m_live_seekable = true;
            request.m_duration = 0;
        }
        return request;
    }

    std::shared_ptr<pause_feed_t> m_feed; // задан — элементы с локатором эфира играют из него

    std::vector<std::string> resolved() {
        std::lock_guard lock(m_mutex);
        return m_resolved;
    }

private:
    media::source_info_t m_info;
    std::mutex m_mutex;
    std::vector<std::string> m_resolved; // локаторы, для которых запрашивался поток
};

struct participant_t {
    task_queue_t& m_main;
    client::room_client_t m_room;
    fake_player_t m_player;
    client::media_service_t m_media;
    client::playback_controller_t m_controller;
    int m_joins = 0;
    std::vector<protocol::room_summary_t> m_last_rooms;
    int m_room_lists = 0;

    participant_t(task_queue_t& main, media::source_registry_t& registry, worker_pool_t& pool)
        : m_main(main), m_room(make_callbacks()),
          m_media(registry, pool, main, [](const media::source_t&) { return media::source_context_t{}; }),
          m_controller(m_room, m_player, m_media, {}) {}

    client::room_client_t::callbacks_t make_callbacks() {
        client::room_client_t::callbacks_t cb;
        cb.m_on_joined = [this] { ++m_joins; };
        cb.m_on_room_list = [this](std::vector<protocol::room_summary_t> list) {
            m_last_rooms = std::move(list);
            ++m_room_lists;
        };
        return cb;
    }

    void tick() {
        const int64_t now = time::steady_us();
        m_room.tick(now);
        m_controller.update(now);
    }
};

} // namespace

TEST_CASE("two clients stay in sync through a real server, survive reconnect") {
    // Очередь GUI-потока объявлена первой: она должна пережить потоки ввода-вывода, иначе
    // закрытие соединения после disconnect() кладёт задачу в уже уничтоженную очередь.
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    config.m_service.m_resume_grace_ms = 30'000;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    fake_socks_server_t socks(client_io.io());

    worker_pool_t pool(2);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());

    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };

    alice.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Alice");
    // Боб ходит через SOCKS5 — так мы сможем оборвать его соединение.
    const net::socks_proxy_t proxy{"127.0.0.1", socks.port(), {}, {}};
    bob.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, proxy, std::move(cb));
    }, "Bob");

    client::create_room_options_t options;
    options.m_name = "Тест";
    alice.m_room.create_room(options);
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.clock_synced(); },
                       std::chrono::seconds(5), tick_all));
    CHECK(bob.m_room.room().m_members.size() == 2);

    // Добавление элемента: синхронный старт после загрузки у обоих.
    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:movie";
    item.m_title = "Movie";
    item.m_duration = 600;
    alice.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing(); },
                       std::chrono::seconds(8), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(600), tick_all);
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.08);

    // Пауза одного — пауза у всех на той же позиции.
    alice.m_controller.toggle_pause();
    REQUIRE(pump_until(main, [&] { return !alice.m_player.playing() && !bob.m_player.playing(); },
                       std::chrono::seconds(5), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(400), tick_all);
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.3);

    // Перемотка вторым участником, затем воспроизведение.
    bob.m_controller.seek(120.0);
    pump_until(main, [] { return false; }, std::chrono::milliseconds(500), tick_all);
    CHECK(alice.m_player.position() == doctest::Approx(120.0).epsilon(0.01));
    bob.m_controller.toggle_pause();
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing(); },
                       std::chrono::seconds(5), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(800), tick_all);
    CHECK(alice.m_player.position() > 120.0);
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.08);

    auto episode = item;
    episode.m_locator = "fake:episode";
    episode.m_group_id = "series";
    episode.m_group_title = "Series";
    alice.m_room.queue_add({episode}, "end");
    REQUIRE(pump_until(main, [&] { return alice.m_room.room().m_queue.m_items.size() == 2; },
                       std::chrono::seconds(3), tick_all));
    REQUIRE(alice.m_room.current_item());
    alice.m_room.queue_move(alice.m_room.current_item()->m_id, 0, "series");
    const auto grouped = [&] {
        const auto& a = alice.m_room.room().m_queue.m_items;
        const auto& b = bob.m_room.room().m_queue.m_items;
        return a.size() == 2 && a == b && a.front().m_group_id == "series" && a.front().m_group_title == "Series";
    };
    REQUIRE(pump_until(main, grouped, std::chrono::seconds(3), tick_all));

    // Обрыв соединения Боба: переподключение и восстановление того же членства.
    const std::string bob_id = bob.m_room.member_id();
    socks.drop_all();
    REQUIRE(pump_until(main, [&] { return bob.m_room.state() == client::connection_state_t::reconnecting; },
                       std::chrono::seconds(5), tick_all));
    REQUIRE(pump_until(main, [&] { return bob.m_room.state() == client::connection_state_t::connected &&
                                          bob.m_joins >= 2; },
                       std::chrono::seconds(10), tick_all));
    CHECK(bob.m_room.member_id() == bob_id);
    CHECK(grouped());
    CHECK(bob.m_room.room().m_members.size() == 2);
    pump_until(main, [] { return false; }, std::chrono::milliseconds(1500), tick_all);
    CHECK(bob.m_player.playing());
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.15);

    // Кнопка «Переподключиться» при живом соединении: новое соединение, то же членство.
    bob.m_room.reconnect_now();
    CHECK(bob.m_room.state() == client::connection_state_t::connecting);
    REQUIRE(pump_until(main, [&] { return bob.m_room.state() == client::connection_state_t::connected &&
                                          bob.m_joins >= 3; },
                       std::chrono::seconds(10), tick_all));
    CHECK(bob.m_room.member_id() == bob_id);
    CHECK(bob.m_room.room().m_members.size() == 2);

    // Позднее подключение третьего участника к уже идущему видео.
    participant_t carol(main, registry, pool);
    carol.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Carol");
    carol.m_room.join_room(alice.m_room.room().m_room_id, {});
    const auto tick3 = [&] {
        tick_all();
        carol.tick();
    };
    REQUIRE(pump_until(main, [&] { return carol.m_player.playing(); }, std::chrono::seconds(8), tick3));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(4500), tick3);
    CHECK(std::abs(alice.m_player.position() - carol.m_player.position()) < 0.15);

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    carol.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

TEST_CASE("queue_add preserves order across count and serialized byte limits") {
    for (const std::string mode : {"play", "next", "end"}) {
        for (const int count : {50, 51, 101, 500}) {
            CAPTURE(mode);
            CAPTURE(count);
            task_queue_t main;
            worker_pool_t pool(1);
            media::source_registry_t registry;
            registry.add(std::make_unique<fake_source_t>());
            participant_t solo(main, registry, pool);
            solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
                return client::make_local_transport(main, std::move(cb));
            }, "Solo");
            solo.m_room.create_room({});
            const auto tick = [&] { solo.tick(); };
            REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
            media_item_t seed;
            seed.m_source = "fake";
            seed.m_locator = "fake:seed";
            seed.m_duration = 100;
            auto tail = seed;
            tail.m_locator = "fake:tail";
            auto& room = solo.m_room;
            const bool empty = count == 500;
            if (!empty) {
                room.queue_add({seed, tail}, "end");
                REQUIRE(pump_until(main, [&] { return room.current_item() != nullptr; },
                                   std::chrono::seconds(3), tick));
            }

            std::vector<media_item_t> items;
            for (int i = 0; i < count; ++i) {
                auto item = seed;
                item.m_locator = "fake:" + std::to_string(i);
                if (count == 50) {
                    item.m_group_id.assign(512, '"');
                    item.m_group_title.assign(300, 'x');
                }
                items.push_back(item);
            }
            room.queue_add(items, mode);
            const auto& queue = room.room().m_queue.m_items;
            REQUIRE(pump_until(main, [&] { return queue.size() == items.size() + (empty ? 0 : 2); },
                               std::chrono::seconds(5), tick));
            const size_t start = empty ? 0 : (mode == "end" ? 2 : 1);
            for (size_t i = 0; i < items.size(); ++i) {
                CHECK(queue[start + i].m_locator == items[i].m_locator);
            }
            REQUIRE(room.current_item());
            CHECK(room.current_item()->m_locator == (empty || mode == "play" ? "fake:0" : "fake:seed"));
        }
    }
}

TEST_CASE("local transport runs a room in-process") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:x";
    item.m_duration = 100;
    solo.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    CHECK(solo.m_room.is_local());
}

TEST_CASE("next queue item is resolved in advance while the current one plays") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    auto* fake = source.get();
    registry.add(std::move(source));
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
    media_item_t first;
    first.m_source = "fake";
    first.m_locator = "fake:first";
    first.m_duration = 100;
    media_item_t second = first;
    second.m_locator = "fake:second";
    solo.m_room.queue_add({first, second}, "end");
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    REQUIRE(pump_until(main, [&] { return fake->resolved().size() >= 2; }, std::chrono::seconds(3), tick));
    const auto resolved = fake->resolved();
    CHECK(resolved[0] == "fake:first");
    CHECK(resolved[1] == "fake:second");
    pump_until(main, [] { return false; }, std::chrono::milliseconds(300), tick);
    CHECK(fake->resolved().size() == 2); // повторно не запрашивается
}

TEST_CASE("HTTP 403 reopens the same stream quickly before fetching new links") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    auto* fake = source.get();
    registry.add(std::move(source));
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));

    // Два отказа подряд: поток открывается заново без нового запроса к источнику.
    solo.m_player.m_forbidden_loads = 2;
    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:flaky";
    item.m_duration = 100;
    solo.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    CHECK(solo.m_player.m_loads == 3);
    CHECK(fake->resolved().size() == 1);

    // Постоянные отказы: после быстрых повторов — новые ссылки от источника.
    solo.m_player.m_forbidden_loads = 100;
    media_item_t second = item;
    second.m_locator = "fake:blocked";
    solo.m_room.queue_add({second}, "play");
    REQUIRE(pump_until(main, [&] {
        const auto r = fake->resolved();
        return std::count(r.begin(), r.end(), std::string("fake:blocked")) >= 2;
    }, std::chrono::seconds(10), tick));
    CHECK(solo.m_controller.phase() != client::local_phase_t::ready);
}

TEST_CASE("stream failing mid-playback fetches new links and reloads at the current position") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    auto* fake = source.get();
    registry.add(std::move(source));
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:silent";
    item.m_duration = 600;
    solo.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing() && solo.m_player.position() > 0.5; },
                       std::chrono::seconds(5), tick));
    const int loads = solo.m_player.m_loads;
    const double before = solo.m_player.position();

    solo.m_player.fail_stream();
    REQUIRE(pump_until(main, [&] { return fake->resolved().size() >= 2 && solo.m_player.m_loads > loads &&
                                          solo.m_player.playing(); },
                       std::chrono::seconds(8), tick));
    CHECK(solo.m_player.position() >= before); // не с начала видео
    CHECK(solo.m_controller.phase() == client::local_phase_t::ready);
}

TEST_CASE("reload for everyone: both clients fetch new links and continue together") {
    // Очередь GUI-потока объявлена первой: она должна пережить потоки ввода-вывода, иначе
    // закрытие соединения после disconnect() кладёт задачу в уже уничтоженную очередь.
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    worker_pool_t pool(2);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    auto* fake = source.get();
    registry.add(std::move(source));
    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };
    for (auto* p : {&alice, &bob}) {
        p->m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, p == &alice ? "Alice" : "Bob");
    }
    alice.m_room.create_room({});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.clock_synced(); },
                       std::chrono::seconds(5), tick_all));
    CHECK(alice.m_room.server_supports("reload"));
    // Участники видят версию программы друг друга.
    REQUIRE(alice.m_room.member(bob.m_room.member_id()));
    CHECK(alice.m_room.member(bob.m_room.member_id())->m_client == "pshonhub/" PH_APP_VERSION);

    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:movie";
    item.m_duration = 600;
    alice.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing() &&
                                          alice.m_player.position() > 1.0; },
                       std::chrono::seconds(8), tick_all));
    const auto resolved = fake->resolved().size();
    const int alice_loads = alice.m_player.m_loads;
    const int bob_loads = bob.m_player.m_loads;
    const double before = alice.m_player.position();

    alice.m_room.reload_all();
    // Оба заново получают поток (кэш ссылок сброшен), загружают его и продолжают вместе.
    REQUIRE(pump_until(main, [&] {
        return fake->resolved().size() >= resolved + 2 && alice.m_player.m_loads > alice_loads &&
               bob.m_player.m_loads > bob_loads && alice.m_player.playing() && bob.m_player.playing();
    }, std::chrono::seconds(10), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(600), tick_all);
    CHECK(alice.m_player.position() >= before); // с той же позиции, не с начала
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.1);

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

// Перемотка эфира (ADR 0031): позиции — метки времени потока, общие у всех. Отмотанный эфир идёт
// синхронно, как видео; «К эфиру» возвращает всех на свой живой край.
TEST_CASE("a live stream rewound by one member plays in sync for everyone and returns to the edge") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    worker_pool_t pool(2);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());
    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    bob.m_player.m_live_latency = 5.0;
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };
    for (auto* p : {&alice, &bob}) {
        p->m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, p == &alice ? "Alice" : "Bob");
    }
    alice.m_room.create_room({});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.clock_synced(); },
                       std::chrono::seconds(5), tick_all));
    REQUIRE(alice.m_room.server_supports("live_seek"));

    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:live";
    item.m_is_live = true;
    alice.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing(); },
                       std::chrono::seconds(8), tick_all));
    // «В эфире» у каждого свой живой край.
    CHECK(alice.m_controller.is_live());
    CHECK(alice.m_controller.can_seek());
    CHECK_FALSE(alice.m_controller.live_shifted());
    CHECK(alice.m_player.position() - bob.m_player.position() == doctest::Approx(2.0).epsilon(0.05));
    const auto window = alice.m_controller.live_window();
    REQUIRE(window);
    CHECK(window->m_end == doctest::Approx(live_edge_now()).epsilon(0.001));
    CHECK(window->m_end - window->m_start == doctest::Approx(600));

    // Перемотка на две минуты назад: оба встают на одну метку потока и идут вместе.
    const int bob_loads = bob.m_player.m_loads;
    const double target = alice.m_player.position() - 120;
    alice.m_controller.seek(target);
    REQUIRE(pump_until(main, [&] {
        return bob.m_room.room().m_playback.m_shifted && alice.m_player.playing() && bob.m_player.playing() &&
               std::abs(bob.m_player.position() - target) < 30;
    }, std::chrono::seconds(8), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(800), tick_all);
    CHECK(bob.m_controller.live_shifted());
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.1);
    CHECK(alice.m_player.position() < live_edge_now() - 100);
    CHECK(bob.m_player.m_loads == bob_loads); // перемотка в том же потоке, без переоткрытия

    // Перемотка вперёд за живой край — «К эфиру» для всех: оба заново открывают поток на своём крае.
    bob.m_controller.seek_relative(1000);
    REQUIRE(pump_until(main, [&] {
        return !alice.m_room.room().m_playback.m_shifted && alice.m_player.playing() && bob.m_player.playing() &&
               alice.m_player.position() > live_edge_now() - 10 && bob.m_player.position() > live_edge_now() - 10;
    }, std::chrono::seconds(8), tick_all));
    CHECK_FALSE(alice.m_controller.live_shifted());
    CHECK(bob.m_player.m_loads > bob_loads);
    CHECK(alice.m_player.position() - bob.m_player.position() == doctest::Approx(2.0).epsilon(0.05));

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

// Пока участник смотрит эфиры у себя без плитки общего видео, комната у него «в фоне»: плеер комнаты
// держит тот же элемент на её шкале без видео, участник для комнаты «отошёл», его пауза и перемотка ей
// не уходят. Возврат (плитка общего видео или закрытие эфиров) не перезагружает элемент.
TEST_CASE("room playback in the background keeps its session and timeline, sends nothing to the room") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    worker_pool_t pool(2);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    registry.add(std::move(source));
    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };
    for (auto* p : {&alice, &bob}) {
        p->m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, p == &alice ? "Alice" : "Bob");
    }
    alice.m_room.create_room({});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.clock_synced(); },
                       std::chrono::seconds(5), tick_all));

    media_item_t movie;
    movie.m_source = "fake";
    movie.m_locator = "fake:movie";
    movie.m_duration = 600;
    alice.m_room.queue_add({movie}, "end");
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing() &&
                                          alice.m_player.position() > 0.5; },
                       std::chrono::seconds(8), tick_all));

    const int loads = bob.m_player.m_loads;
    bob.m_controller.set_background(true, time::steady_us());
    REQUIRE(pump_until(main, [&] {
        const auto* status = alice.m_room.status_of(bob.m_room.member_id());
        return status && status->m_away;
    }, std::chrono::seconds(8), tick_all));
    CHECK(bob.m_controller.away());
    CHECK(bob.m_player.playing());
    CHECK_FALSE(bob.m_player.status().m_video_enabled);
    const int64_t revision = alice.m_room.room().m_playback.m_revision;
    // Пауза и перемотка (пробел, щелчок, горячие клавиши) в это время в комнату не уходят.
    bob.m_controller.toggle_pause();
    bob.m_controller.seek(300.0);
    pump_until(main, [] { return false; }, std::chrono::milliseconds(1500), tick_all);
    CHECK(alice.m_room.room().m_playback.m_revision == revision);
    CHECK(alice.m_player.playing());
    CHECK(bob.m_player.playing());
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.15);

    // Команды комнаты от других участников плеер в фоне выполняет: он остаётся на общей шкале.
    alice.m_controller.seek(120.0);
    REQUIRE(pump_until(main, [&] {
        return alice.m_player.playing() && bob.m_player.playing() && alice.m_player.position() > 120.0 &&
               bob.m_player.position() > 120.0;
    }, std::chrono::seconds(8), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(1500), tick_all);
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.15);
    const int64_t room_revision = alice.m_room.room().m_playback.m_revision;

    bob.m_controller.set_background(false, time::steady_us());
    REQUIRE(pump_until(main, [&] {
        const auto* status = alice.m_room.status_of(bob.m_room.member_id());
        return status && !status->m_away;
    }, std::chrono::seconds(8), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(500), tick_all);
    // Сеанс тот же: ни одной новой загрузки, видео снова включено, расхождение с комнатой прежнее.
    CHECK(bob.m_player.m_loads == loads);
    CHECK(bob.m_player.status().m_video_enabled);
    CHECK(bob.m_controller.phase() == client::local_phase_t::ready);
    CHECK(std::abs(alice.m_player.position() - bob.m_player.position()) < 0.15);
    CHECK(alice.m_room.room().m_playback.m_revision == room_revision);

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

// Комната показывает эфир, а участник открыл этот же эфир плиткой: плеер комнаты его не загружает
// (один поток эфира не читают два плеера, у автора нет второй подписки) и сразу отпускает уже
// загруженный. Когда плитку закрывают, плеер комнаты снова играет элемент комнаты.
TEST_CASE("a room broadcast that is open here as a tile is not played twice") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    worker_pool_t pool(2);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());
    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };
    for (auto* p : {&alice, &bob}) {
        p->m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, p == &alice ? "Alice" : "Bob");
    }
    alice.m_room.create_room({});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.clock_synced(); },
                       std::chrono::seconds(5), tick_all));

    // Элемент с локатором эфира; источник — имитация, чтобы не поднимать транспорт трансляций.
    media_item_t stream;
    stream.m_source = "fake";
    stream.m_locator = protocol::live_locator("s1");
    stream.m_duration = 600;
    alice.m_room.queue_add({stream}, "end");
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing(); },
                       std::chrono::seconds(8), tick_all));
    const int loads = bob.m_player.m_loads;

    // Другой эфир плиткой — элемент комнаты не трогается.
    bob.m_controller.set_local_streams({"s2"});
    CHECK_FALSE(bob.m_controller.yielded());
    CHECK(bob.m_player.status().m_has_media);

    // Тот же эфир плиткой: плеер комнаты отпускает его сразу, в том же вызове.
    bob.m_controller.set_local_streams({"s2", "s1"});
    CHECK(bob.m_controller.yielded());
    CHECK(bob.m_controller.away());
    CHECK_FALSE(bob.m_player.status().m_has_media);
    REQUIRE(pump_until(main, [&] {
        const auto* status = alice.m_room.status_of(bob.m_room.member_id());
        return status && status->m_away;
    }, std::chrono::seconds(8), tick_all));
    CHECK_FALSE(bob.m_player.status().m_has_media);
    CHECK(bob.m_player.m_loads == loads);
    CHECK(alice.m_player.playing());

    bob.m_controller.set_local_streams({});
    REQUIRE(pump_until(main, [&] {
        const auto* status = alice.m_room.status_of(bob.m_room.member_id());
        return bob.m_player.playing() && status && !status->m_away;
    }, std::chrono::seconds(8), tick_all));
    CHECK(bob.m_player.m_loads == loads + 1);

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

// Эфир в очереди комнаты, пока комната на паузе (или ждёт готовности участников): плеер стоит, и
// пришедшее не должно копиться в его потоке — иначе поток переполняется, приёмник перезапускает его
// каждые пару секунд, а автор каждый раз заново подключает зрителя. После паузы — с опорного кадра.
TEST_CASE("a room broadcast on pause does not fill the player's stream and restarts from a keyframe") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    auto feed = std::make_shared<pause_feed_t>();
    source->m_feed = feed;
    registry.add(std::move(source));
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room() && solo.m_room.clock_synced(); },
                       std::chrono::seconds(3), tick));

    media_item_t stream;
    stream.m_source = "fake";
    stream.m_locator = protocol::live_locator("s1");
    stream.m_title = "Эфир";
    stream.m_is_live = true;
    solo.m_room.queue_add({stream}, "end");
    // Новый элемент: комната ждёт готовности участников (удержание «загрузка»), плеер стоит — фид на паузе.
    REQUIRE(pump_until(main, [&] { return solo.m_player.status().m_has_media; }, std::chrono::seconds(5), tick));
    CHECK(solo.m_room.room().m_playback.m_hold == protocol::hold_t::loading);
    CHECK_FALSE(solo.m_player.playing());
    CHECK(feed->m_paused);

    // Удержание снято — пауза фида снята, поток заново с опорного кадра.
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    CHECK_FALSE(feed->m_paused);
    CHECK(feed->m_resyncs == 1);

    // Пауза комнаты.
    solo.m_controller.toggle_pause();
    REQUIRE(pump_until(main, [&] { return solo.m_room.room().m_playback.m_timeline.m_paused; },
                       std::chrono::seconds(5), tick));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(300), tick);
    CHECK_FALSE(solo.m_player.playing());
    CHECK(feed->m_paused);

    solo.m_controller.toggle_pause();
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    CHECK_FALSE(feed->m_paused);
    CHECK(feed->m_resyncs == 2);
    solo.m_room.disconnect();
    main.drain();
}

TEST_CASE("a room broadcast is not paused before its first frame, so the member can become ready") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    auto source = std::make_unique<fake_source_t>();
    auto feed = std::make_shared<pause_feed_t>();
    source->m_feed = feed;
    registry.add(std::move(source));
    participant_t solo(main, registry, pool);
    solo.m_player.m_hold_first_frame = true;
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room() && solo.m_room.clock_synced(); },
                       std::chrono::seconds(3), tick));

    media_item_t stream;
    stream.m_source = "fake";
    stream.m_locator = protocol::live_locator("s1");
    stream.m_title = "Эфир";
    stream.m_is_live = true;
    solo.m_room.queue_add({stream}, "end");
    // Поток открыт, но опорного кадра ещё нет: комната ждёт готовности, плеер стоит, а фид не на паузе —
    // иначе кадр не придёт и участник не станет готов.
    REQUIRE(pump_until(main, [&] { return solo.m_player.status().m_has_media; }, std::chrono::seconds(5), tick));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(300), tick);
    CHECK(solo.m_room.room().m_playback.m_hold == protocol::hold_t::loading);
    CHECK_FALSE(solo.m_player.playing());
    CHECK_FALSE(feed->m_paused);
    CHECK(feed->m_resyncs == 0);

    // Первый кадр показан: фид встаёт на паузу до снятия удержания, затем — заново с опорного кадра.
    solo.m_player.show_first_frame();
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    CHECK_FALSE(feed->m_paused);
    CHECK(feed->m_resyncs == 1);
    solo.m_room.disconnect();
    main.drain();
}

TEST_CASE("placeholder item gets its metadata later through queue_update") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
    CHECK(solo.m_room.server_supports("queue_update"));
    CHECK(solo.m_room.server_supports("repeat"));
    CHECK_FALSE(solo.m_room.server_supports("time_travel"));

    media_item_t placeholder;
    placeholder.m_source = "fake";
    placeholder.m_locator = "fake:later";
    solo.m_room.queue_add({placeholder}, "end");
    REQUIRE(pump_until(main, [&] { return solo.m_room.current_item() != nullptr; }, std::chrono::seconds(3), tick));
    CHECK(solo.m_room.current_item()->m_title == "fake:later");

    media_item_t update = placeholder;
    update.m_title = "Название пришло";
    update.m_duration = 321;
    solo.m_room.queue_update(update);
    REQUIRE(pump_until(main, [&] { return solo.m_room.current_item()->m_title == "Название пришло"; },
                       std::chrono::seconds(3), tick));
    CHECK(solo.m_room.current_item()->m_duration == doctest::Approx(321));
}

TEST_CASE("sponsor segment is skipped for the whole room when enabled") {
    task_queue_t main;
    worker_pool_t pool(1);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());
    participant_t solo(main, registry, pool);
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb));
    }, "Solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.tick(); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
    solo.m_room.update_settings({{"skip_sponsors", true}});
    media_item_t item;
    item.m_source = "fake";
    item.m_locator = "fake:sponsored";
    item.m_duration = 100;
    solo.m_room.queue_add({item}, "end");
    REQUIRE(pump_until(main, [&] { return solo.m_player.playing(); }, std::chrono::seconds(5), tick));
    REQUIRE(pump_until(main, [&] { return !solo.m_controller.skip_segments().empty(); }, std::chrono::seconds(3), tick));

    // Перемотка в начало вставки — комната перескакивает на её конец.
    solo.m_controller.seek(31);
    REQUIRE(pump_until(main, [&] { return solo.m_room.room().m_playback.m_timeline.m_position >= 44.9; },
                       std::chrono::seconds(3), tick));
    // Назад внутрь уже пропущенной вставки — пользователь так решил, повторно не перематываем.
    solo.m_controller.seek(35);
    pump_until(main, [] { return false; }, std::chrono::milliseconds(400), tick);
    CHECK(solo.m_room.room().m_playback.m_timeline.m_position < 40);
}

TEST_CASE("public rooms are loaded after connect and reconnect") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    fake_socks_server_t socks(client_io.io());
    const net::socks_proxy_t proxy{"127.0.0.1", socks.port(), {}, {}};

    // Хозяин создаёт публичную комнату.
    client::room_client_t host{{}};
    host.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Host");
    client::create_room_options_t options;
    options.m_name = "Прачечная";
    options.m_visibility = protocol::visibility_t::public_room;
    host.create_room(options);
    REQUIRE(pump_until(main, [&] { return host.in_room(); }, std::chrono::seconds(5),
                       [&] { host.tick(time::steady_us()); }));

    // 1. Запрос list_rooms() сразу после connect() (до welcome) откладывается и выполняется после рукопожатия.
    std::vector<protocol::room_summary_t> deferred_rooms;
    int deferred_lists = 0;
    client::room_client_t::callbacks_t cb1;
    cb1.m_on_room_list = [&](std::vector<protocol::room_summary_t> rooms) {
        deferred_rooms = std::move(rooms);
        ++deferred_lists;
    };
    client::room_client_t guest1(std::move(cb1));
    guest1.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Guest1");
    guest1.list_rooms();
    REQUIRE(pump_until(main, [&] { return deferred_lists == 1; }, std::chrono::seconds(5),
                       [&] {
                           const int64_t now = time::steady_us();
                           host.tick(now);
                           guest1.tick(now);
                       }));
    REQUIRE(deferred_rooms.size() == 1);
    CHECK(deferred_rooms.front().m_name == "Прачечная");

    // 2. Через m_on_connected список приходит и при входе, и после обрыва/переподключения — без дублей.
    std::vector<protocol::room_summary_t> lobby_rooms;
    int lobby_lists = 0;
    int connects = 0;
    client::room_client_t* guest2_ptr = nullptr;
    client::room_client_t::callbacks_t cb2;
    cb2.m_on_connected = [&] {
        ++connects;
        if (!guest2_ptr->in_room()) {
            guest2_ptr->list_rooms();
        }
    };
    cb2.m_on_room_list = [&](std::vector<protocol::room_summary_t> rooms) {
        lobby_rooms = std::move(rooms);
        ++lobby_lists;
    };
    client::room_client_t guest2(std::move(cb2));
    guest2_ptr = &guest2;
    guest2.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, proxy, std::move(cb));
    }, "Guest2");
    guest2.list_rooms(); // повторный запрос до welcome не должен породить два ответа
    const auto tick_all = [&] {
        const int64_t now = time::steady_us();
        host.tick(now);
        guest1.tick(now);
        guest2.tick(now);
    };
    REQUIRE(pump_until(main, [&] { return lobby_lists >= 1; }, std::chrono::seconds(5), tick_all));
    pump_until(main, [] { return false; }, std::chrono::milliseconds(150), tick_all);
    CHECK(connects == 1);
    CHECK(lobby_lists == 1);
    REQUIRE(lobby_rooms.size() == 1);
    CHECK(lobby_rooms.front().m_name == "Прачечная");

    // Обрыв и переподключение в лобби: список обновляется автоматически.
    socks.drop_all();
    REQUIRE(pump_until(main, [&] { return guest2.state() == client::connection_state_t::reconnecting; },
                       std::chrono::seconds(5), tick_all));
    REQUIRE(pump_until(main, [&] { return connects == 2 && lobby_lists == 2; }, std::chrono::seconds(10), tick_all));
    REQUIRE(lobby_rooms.size() == 1);
    CHECK(lobby_rooms.front().m_name == "Прачечная");

    guest2.disconnect();
    guest1.disconnect();
    host.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

TEST_CASE("direct room switch reloads playback even when item id matches") {
    task_queue_t main;
    worker_pool_t pool(2);
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    auto source_a = std::make_unique<fake_source_t>();
    fake_source_t* src_ptr = source_a.get();
    media::source_registry_t registry;
    registry.add(std::move(source_a));

    participant_t host_a(main, registry, pool);
    participant_t host_b(main, registry, pool);
    participant_t guest(main, registry, pool);
    for (auto* p : {&host_a, &host_b, &guest}) {
        p->m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, "User");
    }

    auto tick_all = [&] {
        host_a.tick();
        host_b.tick();
        guest.tick();
    };

    client::create_room_options_t opt_a;
    opt_a.m_name = "Комната А";
    opt_a.m_visibility = protocol::visibility_t::public_room;
    host_a.m_room.create_room(opt_a);

    client::create_room_options_t opt_b;
    opt_b.m_name = "Комната Б";
    opt_b.m_visibility = protocol::visibility_t::public_room;
    host_b.m_room.create_room(opt_b);

    REQUIRE(pump_until(main, [&] { return host_a.m_room.in_room() && host_b.m_room.in_room(); },
                       std::chrono::seconds(5), tick_all));

    media_item_t item_a;
    item_a.m_source = "fake";
    item_a.m_locator = "fake:video-a";
    item_a.m_title = "Видео А";
    item_a.m_duration = 120;
    host_a.m_room.queue_add({item_a}, "end");

    media_item_t item_b;
    item_b.m_source = "fake";
    item_b.m_locator = "fake:video-b";
    item_b.m_title = "Видео Б";
    item_b.m_duration = 120;
    host_b.m_room.queue_add({item_b}, "end");

    REQUIRE(pump_until(main, [&] { return host_a.m_player.playing() && host_b.m_player.playing(); },
                       std::chrono::seconds(5), tick_all));

    // Оба элемента имеют id == "i1", но разные локаторы.
    REQUIRE(host_a.m_room.current_item()->m_id == "i1");
    REQUIRE(host_b.m_room.current_item()->m_id == "i1");

    // Гость заходит в комнату А и начинает смотреть video-a.
    guest.m_room.join_room(host_a.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return guest.m_room.in_room() && guest.m_player.playing(); },
                       std::chrono::seconds(5), tick_all));
    const int loads_before = guest.m_player.m_loads;

    REQUIRE(guest.m_room.can_edit_queue());
    guest.m_room.defer_queue_edit("i1", 1);
    guest.m_room.defer_queue_edit("i1");
    REQUIRE(guest.m_room.next_queue_edit_ms() > 0);
    // Прямое переключение в комнату Б без leave_room().
    guest.m_room.join_room(host_b.m_room.room().m_room_id, {});
    CHECK(guest.m_room.next_queue_edit_ms() == 0);
    REQUIRE(pump_until(main, [&] {
        return guest.m_room.in_room() && guest.m_room.room().m_room_id == host_b.m_room.room().m_room_id &&
               guest.m_player.m_loads > loads_before && guest.m_player.playing();
    }, std::chrono::seconds(5), tick_all));
    CHECK(guest.m_joins == 2);
    const auto resolved = src_ptr->resolved();
    CHECK(std::ranges::find(resolved, "fake:video-b") != resolved.end());

    // Проверяем list_rooms изнутри комнаты.
    const int lists_before = guest.m_room_lists;
    guest.m_room.list_rooms();
    REQUIRE(pump_until(main, [&] { return guest.m_room_lists > lists_before; }, std::chrono::seconds(5), tick_all));
    CHECK(guest.m_last_rooms.size() == 2);
    for (const auto& summary : guest.m_last_rooms) {
        CHECK(summary.m_playback_state == protocol::room_playback_state_t::playing);
        CHECK_FALSE(summary.m_now_playing.empty());
        CHECK(summary.m_members >= 1);
    }

    REQUIRE(guest.m_room.room().m_queue.m_items.size() == 1);
    CHECK(guest.m_room.room().m_queue.m_items.front().m_locator == "fake:video-b");

    // Проверяем и обновление, и снимок при повторном входе через настоящий WebSocket.
    auto large = item_b;
    large.m_locator.append(1800, 'x');
    large.m_group_id.assign(400, 'g');
    large.m_group_title.assign(250, 't');
    REQUIRE(host_b.m_room.queue_add(std::vector<media_item_t>(449, large), "end"));
    REQUIRE(pump_until(main, [&] { return guest.m_room.room().m_queue.m_items.size() == 450; },
                       std::chrono::seconds(15), tick_all));
    const auto before = guest.m_room.room().m_queue;
    REQUIRE(protocol::serialize(protocol::to_json(before)).size() > 1024 * 1024);
    for (const auto mode : {"play", "next", "end"}) {
        CHECK_FALSE(guest.m_room.queue_add(std::vector<media_item_t>(51, item_a), mode));
    }
    guest.m_room.reconnect_now();
    REQUIRE(pump_until(main, [&] { return guest.m_joins == 3; }, std::chrono::seconds(10), tick_all));
    CHECK(guest.m_room.room().m_queue.m_items == before.m_items);
    REQUIRE(guest.m_room.current_item());
    CHECK(guest.m_room.current_item()->m_id == "i1");
    REQUIRE(guest.m_room.queue_add(std::vector<media_item_t>(50, item_a), "next"));
    REQUIRE(pump_until(main, [&] { return host_b.m_room.room().m_queue.m_items.size() == 500; },
                       std::chrono::seconds(10), tick_all));

    guest.m_room.disconnect();
    host_a.m_room.disconnect();
    host_b.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

TEST_CASE("deferred queue end-to-end across WebSocket and reconnect") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    worker_pool_t pool(2);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());

    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };

    alice.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Alice");
    bob.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Bob");

    client::create_room_options_t options;
    options.m_name = "Полка";
    alice.m_room.create_room(options);
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.server_supports("deferred"); },
                       std::chrono::seconds(5), tick_all));

    // 1. Большой плейлист (55 видео) уходит пачками и объединяется в одну запись.
    std::vector<media_item_t> big_pl;
    for (int i = 0; i < 55; ++i) {
        media_item_t ep;
        ep.m_source = "fake";
        ep.m_locator = std::format("fake:ep-{}", i);
        ep.m_title = std::format("Серия {}", i + 1);
        ep.m_duration = 120;
        ep.m_group_id = "big-pl";
        ep.m_group_title = "Большой курс";
        big_pl.push_back(std::move(ep));
    }
    REQUIRE(alice.m_room.deferred_add(big_pl, "big-pl", "Большой курс"));
    REQUIRE(pump_until(main, [&] {
        return bob.m_room.deferred().m_entries.size() == 1 &&
               bob.m_room.deferred().m_entries.front().m_items.size() == 55;
    }, std::chrono::seconds(5), tick_all));

    // 2. Берём одно видео из плейлиста в очередь и сразу включаем.
    const auto pl = bob.m_room.deferred().m_entries.front();
    bob.m_room.deferred_take(pl.m_id, pl.m_items.front().m_id, "play");
    REQUIRE(pump_until(main, [&] {
        return alice.m_room.deferred().m_entries.front().m_items.size() == 54 &&
               alice.m_room.room().m_queue.m_items.size() == 1 &&
               alice.m_player.playing() && bob.m_player.playing();
    }, std::chrono::seconds(8), tick_all));

    // 3. Откладываем текущее видео из очереди (с позицией > 30 с).
    alice.m_controller.seek(45.0);
    pump_until(main, [] { return false; }, std::chrono::milliseconds(400), tick_all);
    const std::string q_id = alice.m_room.room().m_queue.m_items.front().m_id;
    alice.m_room.queue_defer_item(q_id, true);
    REQUIRE(pump_until(main, [&] {
        return bob.m_room.room().m_queue.m_items.empty() && bob.m_room.deferred().m_entries.size() == 2;
    }, std::chrono::seconds(5), tick_all));
    CHECK(bob.m_room.deferred().m_entries.front().m_position >= 44.0);

    // 4. Переподключение Боба восстанавливает актуальную полку «На потом» из снимка.
    const auto expected = alice.m_room.deferred().m_entries;
    bob.m_room.reconnect_now();
    REQUIRE(pump_until(main, [&] { return bob.m_joins >= 2; }, std::chrono::seconds(5), tick_all));
    CHECK(bob.m_room.deferred().m_entries == expected);

    // 5. Возвращаем видео с сохранённой позицией и очищаем полку.
    const std::string video_entry_id = expected.front().m_id;
    alice.m_room.deferred_take(video_entry_id, {}, "play");
    REQUIRE(pump_until(main, [&] {
        return bob.m_room.room().m_queue.m_items.size() == 1 &&
               bob.m_room.deferred().m_entries.size() == 1 &&
               bob.m_player.playing() && bob.m_player.position() >= 44.0;
    }, std::chrono::seconds(8), tick_all));

    alice.m_room.deferred_clear();
    REQUIRE(pump_until(main, [&] { return bob.m_room.deferred().m_entries.empty(); },
                       std::chrono::seconds(5), tick_all));

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

TEST_CASE("watch progress end-to-end across switching, reconnect and forget") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    server_io.run_sync([&] {
        server = std::make_unique<server::ws_server_t>(server_io.io(), config);
        port = server->start();
    });
    REQUIRE(port != 0);
    const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";

    worker_pool_t pool(2);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());

    participant_t alice(main, registry, pool);
    participant_t bob(main, registry, pool);
    const auto tick_all = [&] {
        alice.tick();
        bob.tick();
    };

    alice.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Alice");
    bob.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "Bob");

    client::create_room_options_t options;
    options.m_name = "Прогресс";
    alice.m_room.create_room(options);
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick_all));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room() && bob.m_room.server_supports("watch_progress"); },
                       std::chrono::seconds(5), tick_all));

    media_item_t first;
    first.m_source = "fake";
    first.m_locator = "fake:wp-1";
    first.m_title = "Первый";
    first.m_duration = 300;
    media_item_t second;
    second.m_source = "fake";
    second.m_locator = "fake:wp-2";
    second.m_title = "Второй";
    second.m_duration = 300;
    REQUIRE(alice.m_room.queue_add({first, second}, "play"));
    REQUIRE(pump_until(main, [&] { return alice.m_player.playing() && bob.m_player.playing(); },
                       std::chrono::seconds(8), tick_all));

    // Перематываем первое видео на 55 с, затем переключаемся на второе.
    alice.m_controller.seek(55.0);
    REQUIRE(pump_until(main, [&] {
        const auto* wp = bob.m_room.progress_for("fake", "fake:wp-1");
        return wp && wp->m_position >= 54.0;
    }, std::chrono::seconds(5), tick_all));

    const std::string second_id = alice.m_room.room().m_queue.m_items[1].m_id;
    alice.m_room.queue_play(second_id);
    REQUIRE(pump_until(main, [&] {
        const auto* cur = bob.m_room.current_item();
        return cur && cur->m_locator == "fake:wp-2" && bob.m_player.playing();
    }, std::chrono::seconds(8), tick_all));

    // Переподключение Боба восстанавливает таблицу прогресса из снимка.
    bob.m_room.reconnect_now();
    REQUIRE(pump_until(main, [&] { return bob.m_joins >= 2; }, std::chrono::seconds(5), tick_all));
    REQUIRE(bob.m_room.progress_for("fake", "fake:wp-1") != nullptr);
    CHECK(bob.m_room.progress_for("fake", "fake:wp-1")->m_position >= 54.0);

    // Возвращаемся на первое видео — плеер продолжает с ~55 с.
    const std::string first_id = alice.m_room.room().m_queue.m_items[0].m_id;
    alice.m_room.queue_play(first_id);
    REQUIRE(pump_until(main, [&] {
        const auto* cur = bob.m_room.current_item();
        return cur && cur->m_locator == "fake:wp-1" && bob.m_player.playing() && bob.m_player.position() >= 54.0;
    }, std::chrono::seconds(8), tick_all));

    // Забыть позицию очищает запись у всех участников.
    alice.m_room.progress_forget("fake", "fake:wp-1");
    REQUIRE(pump_until(main, [&] { return bob.m_room.progress_for("fake", "fake:wp-1") == nullptr; },
                       std::chrono::seconds(5), tick_all));

    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] { server->stop(); });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] { server.reset(); });
}

TEST_CASE("server web_url is exposed via welcome and cleared when absent") {
    task_queue_t main;
    io_thread_t server_io;
    io_thread_t client_io;

    auto start_server = [&](std::string web_url) {
        server::server_config_t config;
        config.m_listen_address = "127.0.0.1";
        config.m_port = 0;
        config.m_service.m_web_url = std::move(web_url);
        std::unique_ptr<server::ws_server_t> server;
        uint16_t port = 0;
        server_io.run_sync([&] {
            server = std::make_unique<server::ws_server_t>(server_io.io(), config);
            port = server->start();
        });
        REQUIRE(port != 0);
        return std::pair{std::move(server), "ws://127.0.0.1:" + std::to_string(port) + "/ws"};
    };

    auto [srv1, url1] = start_server("https://pshonhub.mooo.com/");
    auto [srv2, url2] = start_server("");

    worker_pool_t pool(1);
    media::source_registry_t registry;
    registry.add(std::make_unique<fake_source_t>());
    participant_t alice(main, registry, pool);

    alice.m_room.connect(url1, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url1, std::nullopt, std::move(cb));
    }, "Alice");
    alice.m_room.create_room({.m_name = "Web"});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), [&] { alice.tick(); }));
    CHECK(alice.m_room.web_url() == "https://pshonhub.mooo.com");
    CHECK(client::make_web_invite_link(alice.m_room.web_url(), alice.m_room.room().m_room_id) ==
          "https://pshonhub.mooo.com/r/" + alice.m_room.room().m_room_id);

    alice.m_room.connect(url2, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url2, std::nullopt, std::move(cb));
    }, "Alice");
    alice.m_room.create_room({.m_name = "NoWeb"});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), [&] { alice.tick(); }));
    CHECK(alice.m_room.web_url().empty());

    alice.m_room.disconnect();
    main.drain();
    server_io.run_sync([&] {
        srv1->stop();
        srv2->stop();
    });
    pump_until(main, [] { return false; }, std::chrono::milliseconds(100));
    server_io.run_sync([&] {
        srv1.reset();
        srv2.reset();
    });
}
