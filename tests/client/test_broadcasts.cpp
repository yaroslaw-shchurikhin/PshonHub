#include "client/broadcast_layout.hpp"
#include "client/broadcast_watches.hpp"
#include "client/media_service.hpp"
#include "core/worker_pool.hpp"
#include "media/byte_pipe.hpp"
#include "protocol/codec.hpp"
#include "test_support.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <tuple>

using namespace ph;
using namespace ph::test;

namespace {

// Сетка и главный кадр: промежуток и наибольшая ширина миниатюры под главным кадром.
constexpr client::tile_metrics_t k_fixed{.m_gap = 10, .m_thumb_w = 144};

// Поток трансляции без сети: поколение, сбой и «только звук» задаёт тест.
class fake_feed_t final : public media::live_feed_t {
public:
    std::shared_ptr<media::byte_pipe_t> pipe() const override {
        std::lock_guard lock(m_mutex);
        return m_generation ? m_pipe : nullptr;
    }
    uint64_t generation() const override {
        std::lock_guard lock(m_mutex);
        return m_generation;
    }
    double on_position(int64_t, double) override {
        ++m_positions;
        return 1.0;
    }
    void resync() override {}
    void set_audio_only(bool audio_only) override { m_audio_only = audio_only; }
    void set_paused(bool paused) override { m_paused = paused; }
    std::string state_text() const override {
        std::lock_guard lock(m_mutex);
        return m_state;
    }
    bool failed() const override {
        std::lock_guard lock(m_mutex);
        return m_failed;
    }

    // Новое соединение с автором (0 — соединения нет, идёт переподключение).
    void connect(uint64_t generation) {
        std::lock_guard lock(m_mutex);
        m_generation = generation;
        m_pipe = std::make_shared<media::byte_pipe_t>(4096);
        m_state = generation ? std::string() : std::string("Подключение…");
    }
    void fail(std::string reason) {
        std::lock_guard lock(m_mutex);
        m_failed = true;
        m_state = std::move(reason);
    }

    std::atomic<bool> m_audio_only{false};
    std::atomic<bool> m_paused{false};
    std::atomic<int> m_positions{0};

private:
    mutable std::mutex m_mutex;
    uint64_t m_generation = 0;
    std::shared_ptr<media::byte_pipe_t> m_pipe;
    std::string m_state = "Подключение…";
    bool m_failed = false;
};

// Источник «live» как у клиента: один поток на эфир, пока его кто-то держит (как live_hub_t).
class fake_live_source_t final : public media::source_t {
public:
    fake_live_source_t() {
        m_info.m_id = std::string(protocol::k_live_source);
        m_info.m_caps = {media::capability_t::live};
    }
    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view) const override { return false; }
    result_t<std::vector<media_item_t>> resolve_input(std::string_view, const media::source_context_t&) override {
        return make_error(errc_t::unsupported, "нет");
    }
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item, const media::playback_preferences_t&,
                                                         const media::source_context_t&) override {
        const auto id = protocol::parse_live_locator(item.m_locator);
        if (!id) {
            return make_error(errc_t::invalid_argument, "неверный адрес");
        }
        std::lock_guard lock(m_mutex);
        ++m_resolves[*id];
        auto& slot = m_feeds[*id];
        auto feed = slot.lock();
        if (!feed) {
            feed = std::make_shared<fake_feed_t>();
            feed->connect(1);
            slot = feed;
        }
        media::playback_request_t request;
        request.m_is_live = true;
        request.m_seekable = false;
        request.m_feed = feed;
        return request;
    }

    std::shared_ptr<fake_feed_t> feed(const std::string& stream) {
        std::lock_guard lock(m_mutex);
        return m_feeds[stream].lock();
    }
    int resolves(const std::string& stream) {
        std::lock_guard lock(m_mutex);
        return m_resolves[stream];
    }

private:
    media::source_info_t m_info;
    std::mutex m_mutex;
    std::map<std::string, std::weak_ptr<fake_feed_t>> m_feeds;
    std::map<std::string, int> m_resolves;
};

// Плеер без вывода: загрузка готова к следующему process_events.
class fake_player_t final : public player::player_t {
public:
    uint64_t load(const media::playback_request_t& request, const player::load_options_t& options) override {
        ++m_status.m_load_generation;
        m_status.m_has_media = false;
        m_status.m_started = false;
        m_status.m_paused = options.m_paused;
        m_pending = request.m_pipe != nullptr;
        ++m_loads;
        return m_status.m_load_generation;
    }
    void stop() override {
        ++m_status.m_load_generation;
        m_status.m_has_media = false;
        m_status.m_started = false;
        m_pending = false;
        ++m_stops;
    }
    void set_paused(bool paused) override { m_status.m_paused = paused; }
    void seek(double) override {}
    void set_speed(double speed) override { m_status.m_speed = speed; }
    void set_volume(double volume) override { m_status.m_volume = volume; }
    void set_muted(bool muted) override { m_status.m_muted = muted; }
    void set_audio_track(int64_t) override {}
    void set_subtitle_track(int64_t) override {}
    void add_subtitle(const media::subtitle_option_t&) override {}
    void set_video_enabled(bool enabled) override { m_status.m_video_enabled = enabled; }
    void process_events() override {
        if (m_pending) {
            m_pending = false;
            m_status.m_has_media = true;
            m_status.m_started = true;
            m_status.m_width = 1280;
            m_status.m_height = 720;
            m_status.m_position_time_us = time::steady_us();
        }
    }
    const player::player_status_t& status() const override { return m_status; }
    std::vector<player::player_event_t> take_events() override { return {}; }

    int m_loads = 0;
    int m_stops = 0;

private:
    player::player_status_t m_status;
    bool m_pending = false;
};

struct fixture_t {
    task_queue_t m_main;
    worker_pool_t m_pool{2};
    media::source_registry_t m_registry;
    fake_live_source_t* m_source = nullptr;
    std::unique_ptr<client::media_service_t> m_media;
    std::atomic<int> m_created{0};
    std::unique_ptr<client::broadcast_watches_t> m_watches;

    fixture_t() {
        auto source = std::make_unique<fake_live_source_t>();
        m_source = source.get();
        m_registry.add(std::move(source));
        m_media = std::make_unique<client::media_service_t>(m_registry, m_pool, m_main,
                                                            [](const media::source_t&) { return media::source_context_t{}; });
        m_watches = std::make_unique<client::broadcast_watches_t>(*m_media, m_pool, m_main, [this] {
            ++m_created;
            return std::make_unique<fake_player_t>();
        });
    }
    ~fixture_t() {
        m_watches.reset();
        m_pool.shutdown();
    }

    bool pump(const std::function<bool()>& condition) {
        return pump_until(m_main, condition, std::chrono::seconds(5), [this] { m_watches->update(time::steady_us()); });
    }
    void settle() {
        pump_until(m_main, [] { return false; }, std::chrono::milliseconds(150), [this] { m_watches->update(time::steady_us()); });
    }
    const client::broadcast_watch_t& watch(uint64_t id) { return *m_watches->find(id); }
    fake_player_t& player(uint64_t id) { return *static_cast<fake_player_t*>(watch(id).player()); }
    bool playing(uint64_t id) {
        const auto* w = m_watches->find(id);
        return w && w->phase() == client::broadcast_phase_t::playing;
    }
};

} // namespace

TEST_CASE("broadcast watches: two streams play at once, each with its own player and subscription") {
    fixture_t f;
    const auto a = f.m_watches->open("a", "Эфир А");
    const auto b = f.m_watches->open("b", "Эфир Б");
    REQUIRE(a);
    REQUIRE(b);
    CHECK(*a != *b);
    CHECK(f.m_watches->full());
    CHECK_FALSE(f.m_watches->open("c", "Эфир В")); // третий не помещается
    CHECK(f.m_watches->open("a", "Эфир А") == a);  // уже открытый — тот же просмотр
    REQUIRE(f.pump([&] { return f.playing(*a) && f.playing(*b); }));
    CHECK(f.watch(*a).player() != f.watch(*b).player());
    CHECK(f.m_created == 2);
    CHECK(f.player(*a).m_loads == 1);
    CHECK(f.player(*b).m_loads == 1);
    CHECK(f.m_source->feed("a") != f.m_source->feed("b"));
    // Регулятор задержки получает позицию каждого плеера.
    f.settle();
    CHECK(f.m_source->feed("a")->m_positions > 0);
    CHECK(f.m_source->feed("b")->m_positions > 0);
}

TEST_CASE("broadcast watches: muting one tile mutes only its own player") {
    fixture_t f;
    const auto a = *f.m_watches->open("a", "А");
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(a) && f.playing(b); }));
    f.m_watches->set_muted(a, true);
    CHECK(f.watch(a).muted());
    CHECK(f.player(a).status().m_muted);
    CHECK_FALSE(f.watch(b).muted());
    CHECK_FALSE(f.player(b).status().m_muted);
    // Общая громкость доходит до обоих, выключенный у себя звук остаётся выключенным.
    f.m_watches->set_volume(40, false);
    CHECK(f.player(a).status().m_volume == 40);
    CHECK(f.player(b).status().m_volume == 40);
    CHECK(f.player(a).status().m_muted);
    CHECK_FALSE(f.player(b).status().m_muted);
    // Общее выключение звука действует на обе плитки и не меняет их собственный выбор.
    f.m_watches->set_volume(40, true);
    CHECK(f.player(b).status().m_muted);
    f.m_watches->set_volume(40, false);
    CHECK_FALSE(f.player(b).status().m_muted);
    CHECK(f.player(a).status().m_muted);
}

TEST_CASE("broadcast watches: changing the main tile and the order keeps both watches and subscriptions") {
    fixture_t f;
    const auto a = *f.m_watches->open("a", "А");
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(a) && f.playing(b); }));
    using client::tile_id_t;
    client::broadcast_layout_t layout;
    layout.sync(f.m_watches->ids());
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(a), tile_id_t::broadcast(b)});
    const auto* player_a = f.watch(a).player();
    const auto* player_b = f.watch(b).player();
    const auto feed_a = f.m_source->feed("a");
    const auto feed_b = f.m_source->feed("b");

    layout.make_main(tile_id_t::broadcast(b));
    CHECK(layout.m_mode == client::broadcast_layout_mode_t::focus);
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(b), tile_id_t::broadcast(a)});
    const auto tiles = client::broadcast_tiles(layout, 1000, 500, k_fixed);
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].m_id == tile_id_t::broadcast(b));
    CHECK(tiles[0].m_main);
    CHECK(tiles[1].m_thumb);
    CHECK(tiles[0].m_w > tiles[1].m_w);
    layout.m_mode = client::broadcast_layout_mode_t::grid;
    layout.sync(f.m_watches->ids()); // порядок показа не зависит от порядка открытия
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(b), tile_id_t::broadcast(a)});
    f.settle();

    // Раскладка — только место плиток: те же просмотры, плееры, потоки, без новых загрузок и запросов.
    CHECK(f.watch(a).player() == player_a);
    CHECK(f.watch(b).player() == player_b);
    CHECK(f.m_source->feed("a") == feed_a);
    CHECK(f.m_source->feed("b") == feed_b);
    CHECK(f.m_source->resolves("a") == 1);
    CHECK(f.m_source->resolves("b") == 1);
    CHECK(f.player(a).m_loads == 1);
    CHECK(f.player(b).m_loads == 1);
    CHECK(f.playing(a));
    CHECK(f.playing(b));
}

TEST_CASE("broadcast watches: reconnecting or ending one broadcast leaves the other playing") {
    fixture_t f;
    const auto a = *f.m_watches->open("a", "А");
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(a) && f.playing(b); }));

    // Соединение с автором Б потеряно и восстановлено: А не перезагружается.
    f.m_source->feed("b")->connect(0);
    REQUIRE(f.pump([&] { return f.watch(b).phase() == client::broadcast_phase_t::connecting; }));
    CHECK(f.playing(a));
    f.m_source->feed("b")->connect(2);
    REQUIRE(f.pump([&] { return f.playing(b); }));
    CHECK(f.player(b).m_loads == 2);
    CHECK(f.player(a).m_loads == 1);
    CHECK(f.playing(a));

    // Эфир А завершён: его плитка сообщает об этом, Б играет дальше.
    f.m_source->feed("a")->fail("Трансляция завершена");
    REQUIRE(f.pump([&] { return f.watch(a).phase() == client::broadcast_phase_t::failed; }));
    CHECK(f.watch(a).state_text() == "Трансляция завершена");
    CHECK(f.playing(b));
    // Закрытие отпускает поток А (live_service_t отписывается от эфира), Б не трогается.
    f.m_watches->close(a);
    CHECK_FALSE(f.m_source->feed("a"));
    f.settle();
    CHECK(f.playing(b));
    CHECK(f.player(b).m_loads == 2);
}

TEST_CASE("broadcast watches: closing releases streams, players are reused, retry keeps the watch id") {
    fixture_t f;
    const auto a = *f.m_watches->open("a", "А");
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(a) && f.playing(b); }));
    // Повтор — тот же просмотр (тот же id) с новым получением потока.
    f.m_watches->retry(b);
    CHECK(f.m_watches->find(b));
    REQUIRE(f.pump([&] { return f.playing(b) && f.m_source->resolves("b") == 2; }));
    CHECK(f.playing(a));

    f.m_watches->close_all();
    CHECK(f.m_watches->empty());
    CHECK_FALSE(f.m_source->feed("a"));
    CHECK_FALSE(f.m_source->feed("b"));
    CHECK(f.m_watches->players().size() == 2); // плееры в запасе

    const auto c = *f.m_watches->open("c", "В");
    CHECK(c != a);
    CHECK(c != b);
    REQUIRE(f.pump([&] { return f.playing(c); }));
    CHECK(f.m_created == 2); // новый просмотр взял запасной плеер
}

TEST_CASE("broadcast watches: hidden tiles stop video, the stream keeps only sound") {
    fixture_t f;
    const auto a = *f.m_watches->open("a", "А");
    REQUIRE(f.pump([&] { return f.playing(a); }));
    f.m_watches->set_video_enabled(false);
    CHECK(f.m_source->feed("a")->m_audio_only);
    CHECK_FALSE(f.player(a).status().m_video_enabled);
    // Новый просмотр, открытый при скрытых плитках, тоже без видео.
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(b); }));
    CHECK(f.m_source->feed("b")->m_audio_only);
    CHECK_FALSE(f.player(b).status().m_video_enabled);
    f.m_watches->set_video_enabled(true);
    CHECK_FALSE(f.m_source->feed("a")->m_audio_only);
    CHECK(f.player(b).status().m_video_enabled);
}

TEST_CASE("broadcast layout: grid and focus tiles") {
    using client::tile_id_t;
    client::broadcast_layout_t layout;
    CHECK(client::broadcast_tiles(layout, 800, 400, k_fixed).empty());
    layout.sync(std::vector<uint64_t>{7});
    auto tiles = client::broadcast_tiles(layout, 800, 400, k_fixed);
    REQUIRE(tiles.size() == 1);
    CHECK(tiles[0].m_w == 800);
    CHECK(tiles[0].m_h == 400);

    layout.sync(std::vector<uint64_t>{7, 9});
    tiles = client::broadcast_tiles(layout, 800, 400, k_fixed); // широкая сцена — рядом
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].m_y == tiles[1].m_y);
    CHECK(tiles[0].m_w == tiles[1].m_w);
    CHECK(tiles[1].m_x >= tiles[0].m_x + tiles[0].m_w + 10);
    CHECK(tiles[1].m_x + tiles[1].m_w <= 800);
    tiles = client::broadcast_tiles(layout, 400, 800, k_fixed); // узкая — столбцом
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].m_x == tiles[1].m_x);
    CHECK(tiles[1].m_y >= tiles[0].m_y + tiles[0].m_h + 10);
    CHECK(tiles[1].m_y + tiles[1].m_h <= 800);

    // Три плитки на широкой сцене — две строки (кадр 16:9 крупнее), неполная строка по центру.
    layout.sync(std::vector<uint64_t>{7, 9, 11});
    tiles = client::broadcast_tiles(layout, 1000, 600, k_fixed);
    REQUIRE(tiles.size() == 3);
    CHECK(tiles[0].m_y == tiles[1].m_y);
    CHECK(tiles[2].m_y >= tiles[0].m_y + tiles[0].m_h + 10);
    CHECK(tiles[2].m_x + tiles[2].m_w * 0.5f == doctest::Approx(500).epsilon(0.01));
    for (const auto& t : tiles) {
        CHECK(t.m_w == tiles[0].m_w);
        CHECK(t.m_h == tiles[0].m_h);
        CHECK_FALSE(t.m_thumb);
    }
    layout.sync(std::vector<uint64_t>{7, 9});

    // Главный кадр: вся ширина над полосой миниатюр, миниатюра 16:9 не шире m_thumb_w и по центру.
    layout.m_mode = client::broadcast_layout_mode_t::focus;
    tiles = client::broadcast_tiles(layout, 1000, 500, k_fixed);
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].m_id == tile_id_t::broadcast(7)); // без выбора главная — первая по порядку
    CHECK(tiles[0].m_main);
    CHECK_FALSE(tiles[0].m_thumb);
    CHECK(tiles[0].m_x == 0);
    CHECK(tiles[0].m_y == 0);
    CHECK(tiles[0].m_w == 1000);
    CHECK_FALSE(tiles[1].m_main);
    CHECK(tiles[1].m_thumb);
    CHECK(tiles[1].m_w == 144);
    CHECK(tiles[1].m_h == 81);
    CHECK(tiles[1].m_y + tiles[1].m_h == 500);
    CHECK(tiles[0].m_h + 10 + tiles[1].m_h == 500);
    CHECK(tiles[1].m_x == 428);

    // Много миниатюр в узкой сцене — одна строка, миниатюры уже, полоса не выше; все на сцене.
    layout.sync(std::vector<uint64_t>{7, 9, 11, 13, 15, 17, 19});
    tiles = client::broadcast_tiles(layout, 400, 500, k_fixed);
    REQUIRE(tiles.size() == 7);
    for (size_t i = 1; i < tiles.size(); ++i) {
        CAPTURE(i);
        CHECK(tiles[i].m_thumb);
        CHECK(tiles[i].m_y == tiles[1].m_y);
        CHECK(tiles[i].m_h <= 81);
        CHECK(tiles[i].m_x >= 0);
        CHECK(tiles[i].m_x + tiles[i].m_w <= 400);
        CHECK(tiles[i].m_w * 9 == doctest::Approx(tiles[i].m_h * 16).epsilon(0.03));
    }
    CHECK(tiles[0].m_h > 400);
    // Низкая сцена — полоса не больше трети высоты.
    tiles = client::broadcast_tiles(layout, 2000, 200, k_fixed);
    CHECK(tiles[1].m_h <= 60);
    CHECK(tiles[0].m_h >= 130);
    layout.sync(std::vector<uint64_t>{7, 9});

    // Выбор миниатюры: она — главный кадр, прежний главный — первым в полосе.
    layout.sync(std::vector<uint64_t>{7, 9, 11});
    layout.make_main(tile_id_t::broadcast(11));
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(11), tile_id_t::broadcast(7), tile_id_t::broadcast(9)});
    layout.make_main(tile_id_t::broadcast(9));
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(9), tile_id_t::broadcast(11), tile_id_t::broadcast(7)});
    tiles = client::broadcast_tiles(layout, 1000, 500, k_fixed);
    CHECK(tiles[0].m_id == tile_id_t::broadcast(9));
    CHECK(tiles[1].m_id == tile_id_t::broadcast(11));
    CHECK(tiles[1].m_x < tiles[2].m_x);
    layout.sync(std::vector<uint64_t>{7, 9});
    layout.m_main.reset();
    layout.m_order = {tile_id_t::broadcast(7), tile_id_t::broadcast(9)};

    // Одна плитка в главном кадре — вся сцена, без полосы.
    {
        client::broadcast_layout_t one;
        one.sync(std::vector<uint64_t>{5});
        one.m_mode = client::broadcast_layout_mode_t::focus;
        const auto single = client::broadcast_tiles(one, 900, 500, k_fixed);
        REQUIRE(single.size() == 1);
        CHECK(single[0].m_main);
        CHECK_FALSE(single[0].m_thumb);
        CHECK(single[0].m_w == 900);
        CHECK(single[0].m_h == 500);
    }

    // Главная плитка закрыта — главной становится оставшаяся, порядок без закрытой.
    layout.make_main(tile_id_t::broadcast(9));
    layout.sync(std::vector<uint64_t>{7});
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(7)});
    CHECK(layout.main_tile() == tile_id_t::broadcast(7));
    layout.make_main(tile_id_t::broadcast(42)); // неизвестная плитка ничего не меняет
    CHECK(layout.main_tile() == tile_id_t::broadcast(7));
}

TEST_CASE("broadcast layout: the shared video tile is local, stable and absent until added") {
    using client::tile_id_t;
    client::broadcast_layout_t layout;
    layout.sync(std::vector<uint64_t>{3, 4});
    CHECK_FALSE(layout.has_shared());
    CHECK(client::broadcast_tiles(layout, 1200, 600, k_fixed).size() == 2);

    // Добавлено — в конец; повторное добавление ничего не меняет.
    layout.add_shared();
    layout.add_shared();
    REQUIRE(layout.m_order.size() == 3);
    CHECK(layout.m_order.back() == tile_id_t::shared_video());
    CHECK(tile_id_t::shared_video() != tile_id_t::broadcast(0));

    // Плитка общего видео переживает смену набора эфиров: конец одного эфира её не убирает.
    layout.sync(std::vector<uint64_t>{4});
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(4), tile_id_t::shared_video()});
    layout.sync(std::vector<uint64_t>{4, 8});
    CHECK(layout.m_order ==
          std::vector<tile_id_t>{tile_id_t::broadcast(4), tile_id_t::shared_video(), tile_id_t::broadcast(8)});

    // Главный кадр: общее видео крупно, эфиры — миниатюрами под ним; идентичности плиток прежние.
    layout.make_main(tile_id_t::shared_video());
    auto tiles = client::broadcast_tiles(layout, 1200, 600, k_fixed);
    REQUIRE(tiles.size() == 3);
    CHECK(tiles[0].m_id == tile_id_t::shared_video());
    CHECK(tiles[0].m_main);
    CHECK(tiles[1].m_id == tile_id_t::broadcast(4));
    CHECK(tiles[2].m_id == tile_id_t::broadcast(8));
    CHECK(tiles[1].m_thumb);
    CHECK(tiles[2].m_thumb);
    CHECK(tiles[1].m_y == tiles[2].m_y);
    CHECK(tiles[2].m_x >= tiles[1].m_x + tiles[1].m_w + 10);
    CHECK(tiles[1].m_y >= tiles[0].m_y + tiles[0].m_h + 10);
    CHECK(tiles[2].m_y + tiles[2].m_h <= 600);

    // Звук общего видео выключен только пока плитка в раскладке.
    layout.m_shared_muted = true;
    CHECK(layout.shared_muted());

    // Убрана — главной снова становится первая плитка, эфиры на месте.
    layout.remove_shared();
    CHECK_FALSE(layout.has_shared());
    CHECK_FALSE(layout.shared_muted());
    CHECK(layout.main_tile() == tile_id_t::broadcast(4));
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::broadcast(4), tile_id_t::broadcast(8)});

    // Только общее видео, без эфиров — одна плитка на всю сцену.
    layout.sync(std::vector<uint64_t>{});
    layout.add_shared();
    tiles = client::broadcast_tiles(layout, 800, 400, k_fixed);
    REQUIRE(tiles.size() == 1);
    CHECK(tiles[0].m_id == tile_id_t::shared_video());
    CHECK(tiles[0].m_w == 800);
}

namespace {

// Верхняя полоса плитки b (ручка перетаскивания) открыта на всю высоту под плитками выше неё (по порядку
// наложения) — отрезок не короче grab.
bool header_reachable(const std::vector<client::broadcast_tile_t>& tiles, size_t i, float header, float grab) {
    const auto& b = tiles[i];
    // Проверка с шагом в пиксель: независимо от алгоритма раскладки.
    float run = 0;
    float best = 0;
    for (float x = b.m_x; x < b.m_x + b.m_w; x += 1.0f) {
        bool covered = false;
        for (size_t j = i + 1; j < tiles.size(); ++j) {
            const auto& o = tiles[j];
            covered = covered || (x >= o.m_x && x < o.m_x + o.m_w && o.m_y < b.m_y + header && o.m_y + o.m_h > b.m_y);
        }
        run = covered ? 0 : run + 1;
        best = std::max(best, run);
    }
    return best >= grab - 1;
}

bool inside(const client::broadcast_tile_t& t, float w, float h) {
    return t.m_x >= 0 && t.m_y >= 0 && t.m_x + t.m_w <= w && t.m_y + t.m_h <= h;
}

} // namespace

TEST_CASE("broadcast layout: free placement keeps tile identity, survives other modes and window sizes") {
    using client::tile_id_t;
    const client::tile_metrics_t metrics{.m_gap = 12, .m_header = 44, .m_min_w = 200, .m_min_h = 116, .m_grab = 36};
    client::broadcast_layout_t layout;
    layout.sync(std::vector<uint64_t>{5, 6});
    layout.add_shared();
    const auto grid = client::broadcast_tiles(layout, 1200, 600, metrics);
    layout.m_mode = client::broadcast_layout_mode_t::free;

    // Переход в свободную раскладку: места по умолчанию — клетки сетки, ничего не сдвигается.
    layout.ensure_free_places(1200, 600, metrics);
    REQUIRE(layout.m_free.size() == 3);
    auto tiles = client::broadcast_tiles(layout, 1200, 600, metrics);
    REQUIRE(tiles.size() == 3);
    for (const auto& g : grid) {
        const auto it = std::ranges::find(tiles, g.m_id, &client::broadcast_tile_t::m_id);
        REQUIRE(it != tiles.end());
        CHECK(it->m_x == doctest::Approx(g.m_x).epsilon(0.01));
        CHECK(it->m_w == doctest::Approx(g.m_w).epsilon(0.01));
    }
    CHECK(layout.free_place(tile_id_t::shared_video())->m_slot == "shared");
    CHECK(layout.free_place(tile_id_t::broadcast(5))->m_slot == "broadcast-1");
    CHECK(layout.free_place(tile_id_t::broadcast(6))->m_slot == "broadcast-2");

    // Переместить и изменить размер: место по id плитки, в долях сцены; поднятая плитка рисуется последней.
    layout.place(tile_id_t::broadcast(5), {0.1f, 0.2f, 0.5f, 0.6f});
    CHECK(layout.raise(tile_id_t::broadcast(5)));
    CHECK_FALSE(layout.raise(tile_id_t::broadcast(5))); // уже сверху
    tiles = client::broadcast_tiles(layout, 1200, 600, metrics);
    CHECK(tiles.back().m_id == tile_id_t::broadcast(5));
    CHECK(tiles.back().m_x == doctest::Approx(120));
    CHECK(tiles.back().m_y == doctest::Approx(120));
    CHECK(tiles.back().m_w == doctest::Approx(600));
    CHECK(tiles.back().m_h == doctest::Approx(360));

    // Сетка, главный кадр и обратно: свободные места те же, у тех же плиток.
    const auto before = layout.m_free;
    layout.m_mode = client::broadcast_layout_mode_t::grid;
    CHECK(client::broadcast_tiles(layout, 1200, 600, metrics).size() == 3);
    layout.make_main(tile_id_t::broadcast(6));
    CHECK(layout.m_mode == client::broadcast_layout_mode_t::focus);
    layout.m_mode = client::broadcast_layout_mode_t::free;
    layout.ensure_free_places(1200, 600, metrics);
    CHECK(layout.m_free.size() == before.size());
    for (const auto& [id, place] : before) {
        REQUIRE(layout.free_place(id));
        CHECK(layout.free_place(id)->m_rect == place.m_rect);
        CHECK(layout.free_place(id)->m_z == place.m_z);
    }

    // Другой размер окна и крупный масштаб (те же места в долях, размеры токенов ×1,5): все плитки на
    // сцене, у каждой видна верхняя полоса.
    const client::tile_metrics_t big{.m_gap = 18, .m_header = 66, .m_min_w = 300, .m_min_h = 174, .m_grab = 54};
    for (const auto& [w, h, mt] : {std::tuple{1200.0f, 600.0f, metrics}, std::tuple{560.0f, 300.0f, metrics},
                                   std::tuple{560.0f, 300.0f, big}, std::tuple{420.0f, 260.0f, big}}) {
        CAPTURE(w);
        CAPTURE(h);
        CAPTURE(mt.m_header);
        tiles = client::broadcast_tiles(layout, w, h, mt);
        REQUIRE(tiles.size() == 3);
        for (size_t i = 0; i < tiles.size(); ++i) {
            CAPTURE(i);
            CHECK(inside(tiles[i], w, h));
            CHECK(tiles[i].m_w >= std::min(mt.m_min_w, w));
            CHECK(header_reachable(tiles, i, mt.m_header, mt.m_grab));
        }
    }
    // Сохранённые места не меняются от размера окна: при прежнем размере плитки там же.
    CHECK(layout.free_place(tile_id_t::broadcast(5))->m_rect == (client::free_rect_t{0.1f, 0.2f, 0.5f, 0.6f}));
}

TEST_CASE("broadcast layout: a buried header is uncovered, but not while another tile is being dragged") {
    using client::tile_id_t;
    const client::tile_metrics_t metrics{.m_gap = 12, .m_header = 44, .m_min_w = 200, .m_min_h = 116, .m_grab = 36};
    client::broadcast_layout_t layout;
    layout.m_mode = client::broadcast_layout_mode_t::free;
    layout.sync(std::vector<uint64_t>{1, 2});
    layout.ensure_free_places(1000, 600, metrics);
    // Плитка 2 целиком накрывает плитку 1.
    layout.place(tile_id_t::broadcast(1), {0.2f, 0.2f, 0.3f, 0.3f});
    layout.place(tile_id_t::broadcast(2), {0.1f, 0.1f, 0.6f, 0.6f});
    layout.raise(tile_id_t::broadcast(2));

    // Пока плитку 2 тащат, плитка 1 остаётся на своём месте (под ней).
    auto tiles = client::broadcast_tiles(layout, 1000, 600, metrics, tile_id_t::broadcast(2));
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].m_id == tile_id_t::broadcast(1));
    CHECK(tiles[0].m_x == doctest::Approx(200));
    CHECK(tiles[0].m_y == doctest::Approx(120));
    CHECK(tiles[1].m_id == tile_id_t::broadcast(2));

    // Отпустили: верхняя полоса плитки 1 снова видна — она у края плитки 2, сохранённое место прежнее.
    tiles = client::broadcast_tiles(layout, 1000, 600, metrics);
    REQUIRE(tiles.size() == 2);
    CHECK(header_reachable(tiles, 0, 44, 36));
    CHECK(inside(tiles[0], 1000, 600));
    CHECK(layout.free_place(tile_id_t::broadcast(1))->m_rect == (client::free_rect_t{0.2f, 0.2f, 0.3f, 0.3f}));

    // Заголовок закрыт только снизу (ниже средней линии) — это тоже не годится: название и кнопки обрезаны.
    layout.place(tile_id_t::broadcast(1), {0.1f, 0.1f, 0.6f, 0.4f});  // y = 60, верхняя полоса до 104
    layout.place(tile_id_t::broadcast(2), {0.1f, 0.15f, 0.6f, 0.5f}); // y = 90
    tiles = client::broadcast_tiles(layout, 1000, 600, metrics);
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].m_id == tile_id_t::broadcast(1));
    CHECK(header_reachable(tiles, 0, 44, 36));
    CHECK(tiles[0].m_y + 44 <= tiles[1].m_y + 0.5f);

    // Тесная сцена: три плитки на всю сцену — ступенями, верхняя полоса каждой видна.
    layout.sync(std::vector<uint64_t>{1, 2, 3});
    layout.ensure_free_places(400, 300, metrics);
    for (const uint64_t id : {1, 2, 3}) {
        layout.place(tile_id_t::broadcast(id), {0, 0, 1, 1});
    }
    tiles = client::broadcast_tiles(layout, 400, 300, metrics);
    REQUIRE(tiles.size() == 3);
    for (size_t i = 0; i < tiles.size(); ++i) {
        CAPTURE(i);
        CHECK(inside(tiles[i], 400, 300));
        CHECK(header_reachable(tiles, i, 44, 36));
    }
    // Минимальное окно при масштабе 150 %: ступени верхних полос и минимальная высота вместе не помещаются
    // (2 × 66 + 174 > 276) — полосы важнее, верхняя плитка получает оставшуюся высоту.
    const client::tile_metrics_t big{.m_gap = 18, .m_header = 66, .m_min_w = 336, .m_min_h = 174, .m_grab = 72};
    tiles = client::broadcast_tiles(layout, 388, 276, big);
    REQUIRE(tiles.size() == 3);
    for (size_t i = 0; i < tiles.size(); ++i) {
        CAPTURE(i);
        CHECK(inside(tiles[i], 388, 276));
        CHECK(header_reachable(tiles, i, 66, 72));
    }
    CHECK(tiles.back().m_h >= 276 - 2 * 66);
}

TEST_CASE("broadcast layout: free places are kept by slot and follow the same tile") {
    using client::tile_id_t;
    const client::tile_metrics_t metrics{.m_gap = 12, .m_header = 44, .m_min_w = 200, .m_min_h = 116, .m_grab = 36};
    client::broadcast_layout_t layout;
    layout.m_mode = client::broadcast_layout_mode_t::free;
    layout.sync(std::vector<uint64_t>{10, 11});
    layout.add_shared();
    layout.ensure_free_places(1000, 600, metrics);
    layout.place(tile_id_t::broadcast(10), {0.05f, 0.05f, 0.4f, 0.4f});
    layout.place(tile_id_t::broadcast(11), {0.5f, 0.1f, 0.45f, 0.45f});
    layout.place(tile_id_t::shared_video(), {0.2f, 0.5f, 0.5f, 0.45f});

    // Закрыли первый эфир: его место у плитки пропало, у слота осталось; второй эфир — на месте.
    layout.sync(std::vector<uint64_t>{11});
    CHECK(layout.free_place(tile_id_t::broadcast(10)) == nullptr);
    CHECK(layout.free_place(tile_id_t::broadcast(11))->m_rect == (client::free_rect_t{0.5f, 0.1f, 0.45f, 0.45f}));
    // Новый эфир занимает освободившийся слот и его место.
    layout.sync(std::vector<uint64_t>{11, 12});
    layout.ensure_free_places(1000, 600, metrics);
    CHECK(layout.free_place(tile_id_t::broadcast(12))->m_slot == "broadcast-1");
    CHECK(layout.free_place(tile_id_t::broadcast(12))->m_rect == (client::free_rect_t{0.05f, 0.05f, 0.4f, 0.4f}));

    // Плитка общего видео убрана и возвращена — то же место.
    layout.remove_shared();
    CHECK(layout.free_place(tile_id_t::shared_video()) != nullptr);
    layout.add_shared();
    layout.ensure_free_places(1000, 600, metrics);
    CHECK(layout.free_place(tile_id_t::shared_video())->m_rect == (client::free_rect_t{0.2f, 0.5f, 0.5f, 0.45f}));

    // Перезапуск: сохранённые места по слотам восстанавливаются у новых просмотров.
    std::vector<client::free_place_t> saved;
    for (const auto& [slot, place] : layout.m_saved) {
        saved.push_back(place);
    }
    client::broadcast_layout_t next;
    next.m_mode = client::broadcast_layout_mode_t::free;
    next.restore_saved(saved);
    next.sync(std::vector<uint64_t>{1, 2});
    next.add_shared();
    next.ensure_free_places(800, 500, metrics);
    CHECK(next.free_place(tile_id_t::broadcast(1))->m_rect == (client::free_rect_t{0.05f, 0.05f, 0.4f, 0.4f}));
    CHECK(next.free_place(tile_id_t::broadcast(2))->m_rect == (client::free_rect_t{0.5f, 0.1f, 0.45f, 0.45f}));
    CHECK(next.free_place(tile_id_t::shared_video())->m_rect == (client::free_rect_t{0.2f, 0.5f, 0.5f, 0.45f}));
    // Порядок наложения сохраняется: подъём после восстановления — выше всех сохранённых.
    CHECK(next.raise(tile_id_t::broadcast(1)));
    CHECK(client::broadcast_tiles(next, 800, 500, metrics).back().m_id == tile_id_t::broadcast(1));

    // Неверные доли приводятся к сцене.
    next.place(tile_id_t::broadcast(2), {-1.0f, 2.0f, 3.0f, 0.0f});
    const auto& r = next.free_place(tile_id_t::broadcast(2))->m_rect;
    CHECK(r.m_x >= 0);
    CHECK(r.m_y + r.m_h <= 1.0f);
    CHECK(r.m_w <= 1.0f);
    CHECK(r.m_h > 0);
}

TEST_CASE("broadcast layout: a detached broadcast leaves the room layout and comes back to its place") {
    using client::tile_id_t;
    const client::tile_metrics_t metrics{.m_gap = 12, .m_header = 44, .m_min_w = 200, .m_min_h = 116, .m_grab = 36};
    const auto a = tile_id_t::broadcast(1);
    const auto b = tile_id_t::broadcast(2);
    const auto shared = tile_id_t::shared_video();
    client::broadcast_layout_t layout;
    layout.m_mode = client::broadcast_layout_mode_t::free;
    layout.sync(std::vector<uint64_t>{1, 2});
    layout.add_shared();
    layout.ensure_free_places(1000, 600, metrics);
    layout.place(a, {0.05f, 0.1f, 0.4f, 0.5f});
    layout.place(b, {0.5f, 0.2f, 0.45f, 0.4f});
    CHECK(layout.has_broadcast_tiles());

    // Оба эфира — в отдельных окнах: в раскладке комнаты остаётся только общее видео.
    CHECK(layout.detach(a));
    CHECK(layout.detach(b));
    CHECK_FALSE(layout.detach(a));      // уже в окне
    CHECK_FALSE(layout.detach(shared)); // общее видео остаётся в комнате
    CHECK(layout.m_order == std::vector<tile_id_t>{shared});
    CHECK(layout.detached(a));
    CHECK(layout.detached_watches() == std::vector<uint64_t>{1, 2});
    CHECK_FALSE(layout.has_broadcast_tiles());
    // Синхронизация с открытыми просмотрами не возвращает их в комнату и не трогает их места.
    layout.sync(std::vector<uint64_t>{1, 2});
    CHECK(layout.m_order == std::vector<tile_id_t>{shared});
    CHECK(layout.free_place(a)->m_rect == (client::free_rect_t{0.05f, 0.1f, 0.4f, 0.5f}));
    const auto tiles = client::broadcast_tiles(layout, 1000, 600, metrics);
    REQUIRE(tiles.size() == 1);
    CHECK(tiles[0].m_id == shared);

    // Вернули А: прежнее место (в пределах сцены) и поверх остальных; режим тот же.
    CHECK(layout.attach(a));
    CHECK_FALSE(layout.attach(a));
    CHECK(layout.m_mode == client::broadcast_layout_mode_t::free);
    CHECK(layout.m_order == std::vector<tile_id_t>{a, shared});
    const auto back = client::broadcast_tiles(layout, 1000, 600, metrics);
    REQUIRE(back.size() == 2);
    CHECK(back.back().m_id == a);
    CHECK(back.back().m_x == doctest::Approx(50));
    CHECK(back.back().m_y == doctest::Approx(60));
    CHECK(back.back().m_w == doctest::Approx(400));
    CHECK(back.back().m_h == doctest::Approx(300));
    // Сцена стала меньше, пока эфир был в окне: место приводится к ней, сохранённое не меняется.
    const auto small = client::broadcast_tiles(layout, 400, 300, metrics);
    for (const auto& t : small) {
        CHECK(t.m_x >= 0);
        CHECK(t.m_y >= 0);
        CHECK(t.m_x + t.m_w <= 400.5f);
        CHECK(t.m_y + t.m_h <= 300.5f);
    }
    CHECK(layout.free_place(a)->m_rect == (client::free_rect_t{0.05f, 0.1f, 0.4f, 0.5f}));

    // Конец эфира Б, пока он в окне: окно больше не нужно, слот его места свободен для нового.
    layout.sync(std::vector<uint64_t>{1});
    CHECK(layout.m_detached.empty());
    CHECK(layout.free_place(b) == nullptr);
    CHECK_FALSE(layout.attach(b));
}

TEST_CASE("broadcast layout: returning to a fixed layout keeps the active mode and the grid order") {
    using client::tile_id_t;
    const auto a = tile_id_t::broadcast(1);
    const auto b = tile_id_t::broadcast(2);
    client::broadcast_layout_t layout;
    layout.sync(std::vector<uint64_t>{1, 2});
    layout.add_shared();
    CHECK(layout.m_order == std::vector<tile_id_t>{a, b, tile_id_t::shared_video()});

    // Сетка: первый эфир вынесли и вернули — он снова первый.
    CHECK(layout.detach(a));
    CHECK(layout.attach(a));
    CHECK(layout.m_mode == client::broadcast_layout_mode_t::grid);
    CHECK(layout.m_order == std::vector<tile_id_t>{a, b, tile_id_t::shared_video()});

    // Главный кадр: главная плитка в окне — главной остаётся следующая; вернувшись, главная снова она.
    layout.make_main(b);
    CHECK(layout.detach(b));
    layout.sync(std::vector<uint64_t>{1, 2});
    CHECK(layout.m_mode == client::broadcast_layout_mode_t::focus);
    CHECK(layout.main_tile() == a);
    CHECK(layout.attach(b));
    CHECK(layout.m_mode == client::broadcast_layout_mode_t::focus);
    CHECK(layout.main_tile() == b);
    CHECK(layout.m_order.front() == b);

    // Пока эфир в окне, плиток стало меньше: возврат — в конец, а не за пределы.
    CHECK(layout.detach(tile_id_t::shared_video()) == false);
    CHECK(layout.detach(a));
    layout.remove_shared();
    layout.m_order.erase(layout.m_order.begin()); // в комнате остался только b → убрали и его
    CHECK(layout.attach(a));
    CHECK(layout.m_order == std::vector<tile_id_t>{a});
}

TEST_CASE("broadcast watches: moving a broadcast between windows keeps its watch, player and stream") {
    fixture_t f;
    const auto a = *f.m_watches->open("a", "А");
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(a) && f.playing(b); }));
    using client::tile_id_t;
    client::broadcast_layout_t layout;
    layout.sync(f.m_watches->ids());
    const auto* player_a = f.watch(a).player();
    auto feed_a = f.m_source->feed("a");

    CHECK(layout.detach(tile_id_t::broadcast(a)));
    layout.sync(f.m_watches->ids());
    f.settle();
    CHECK(layout.attach(tile_id_t::broadcast(a)));
    layout.sync(f.m_watches->ids());
    f.settle();
    // Окно — только место показа: тот же просмотр, плеер и поток, без новых запросов и загрузок.
    CHECK(f.watch(a).player() == player_a);
    CHECK(f.m_source->feed("a") == feed_a);
    CHECK(f.m_source->resolves("a") == 1);
    CHECK(f.player(a).m_loads == 1);
    CHECK(f.playing(a));
    CHECK(f.playing(b));

    // Видимость у каждого своя: окно А скрыто — видео выключено только у А.
    f.m_watches->set_video_enabled(a, false);
    CHECK(f.m_source->feed("a")->m_audio_only);
    CHECK_FALSE(f.player(a).status().m_video_enabled);
    CHECK_FALSE(f.m_source->feed("b")->m_audio_only);
    CHECK(f.player(b).status().m_video_enabled);
    f.m_watches->set_video_enabled(a, true);
    CHECK_FALSE(f.m_source->feed("a")->m_audio_only);
    CHECK(f.player(a).status().m_video_enabled);

    // Закрытие окна — «Не смотреть» этот эфир: поток А отпущен, Б играет.
    feed_a.reset();
    f.m_watches->close(a);
    layout.sync(f.m_watches->ids());
    CHECK_FALSE(f.m_source->feed("a"));
    f.settle();
    CHECK(f.playing(b));
    CHECK(f.player(b).m_loads == 1);
}

TEST_CASE("broadcast watches: per-stream volume is independent from master volume and other streams") {
    fixture_t f;
    f.m_watches->set_volume(80, false);
    const auto a = *f.m_watches->open("a", "А");
    const auto b = *f.m_watches->open("b", "Б");
    REQUIRE(f.pump([&] { return f.playing(a) && f.playing(b); }));
    CHECK(f.watch(a).volume() == 80);
    CHECK(f.watch(b).volume() == 80);

    // Отдельная громкость эфира А снимает его собственный mute и не трогает Б.
    f.m_watches->set_muted(a, true);
    f.m_watches->set_watch_volume(a, 35);
    CHECK(f.watch(a).volume() == 35);
    CHECK_FALSE(f.watch(a).muted());
    CHECK(f.player(a).status().m_volume == 35);
    CHECK_FALSE(f.player(a).status().m_muted);
    CHECK(f.player(b).status().m_volume == 80);

    // Изменение общей громкости обновляет только не настроенный отдельно эфир Б.
    f.m_watches->set_volume(55, false);
    CHECK(f.player(a).status().m_volume == 35);
    CHECK(f.player(b).status().m_volume == 55);

    // Общее выключение звука глушит и эфир с настроенной громкостью, а возврат восстанавливает её.
    f.m_watches->set_volume(55, true);
    CHECK(f.player(a).status().m_muted);
    f.m_watches->set_volume(55, false);
    CHECK_FALSE(f.player(a).status().m_muted);
    CHECK(f.player(a).status().m_volume == 35);

    // Ограничение диапазона 0..130.
    f.m_watches->set_watch_volume(a, 200);
    CHECK(f.watch(a).volume() == 130);
    f.m_watches->set_watch_volume(a, -10);
    CHECK(f.watch(a).volume() == 0);
}

TEST_CASE("broadcast layout: own stream preview tile coexists with broadcasts and shared video without backgrounding room") {
    using client::tile_id_t;
    const client::tile_metrics_t metrics{.m_gap = 12, .m_header = 44, .m_min_w = 200, .m_min_h = 116, .m_grab = 36};
    client::broadcast_layout_t layout;
    layout.add_own_stream();
    CHECK(layout.has_own_stream());
    CHECK_FALSE(layout.has_broadcast_tiles()); // собственный предпросмотр не уводит комнату в фон
    CHECK_FALSE(layout.detach(tile_id_t::own_stream()));

    layout.sync(std::vector<uint64_t>{1});
    layout.add_shared();
    CHECK(layout.m_order == std::vector<tile_id_t>{tile_id_t::own_stream(), tile_id_t::broadcast(1), tile_id_t::shared_video()});
    CHECK(layout.has_broadcast_tiles());

    // Главный кадр и свободный слот работают так же, как для остальных плиток.
    layout.make_main(tile_id_t::own_stream());
    CHECK(layout.main_tile() == tile_id_t::own_stream());
    layout.m_mode = client::broadcast_layout_mode_t::free;
    layout.ensure_free_places(1000, 600, metrics);
    REQUIRE(layout.free_place(tile_id_t::own_stream()));
    CHECK(layout.free_place(tile_id_t::own_stream())->m_slot == "own");

    layout.remove_own_stream();
    CHECK_FALSE(layout.has_own_stream());
    CHECK(layout.main_tile() == tile_id_t::broadcast(1));
}

TEST_CASE("broadcast layout: default fullscreen watch selects hovered, main, topmost, or first broadcast") {
    using client::tile_id_t;
    const client::tile_metrics_t metrics{.m_gap = 12, .m_header = 44, .m_min_w = 200, .m_min_h = 116, .m_grab = 36};
    client::broadcast_layout_t layout;
    CHECK_FALSE(layout.default_fullscreen_watch().has_value());

    layout.add_shared();
    layout.add_own_stream();
    CHECK_FALSE(layout.default_fullscreen_watch().has_value());

    layout.sync(std::vector<uint64_t>{10, 20});
    CHECK(layout.default_fullscreen_watch() == 10);
    CHECK(layout.default_fullscreen_watch(20) == 20);

    // Главный кадр: выбранная плитка, если это эфир; при главном общем видео — nullopt; при главном своём — первый эфир.
    layout.make_main(tile_id_t::broadcast(20));
    CHECK(layout.default_fullscreen_watch() == 20);
    CHECK(layout.default_fullscreen_watch(10) == 10);
    layout.make_main(tile_id_t::shared_video());
    CHECK_FALSE(layout.default_fullscreen_watch().has_value());
    CHECK(layout.default_fullscreen_watch(10) == 10);
    layout.make_main(tile_id_t::own_stream());
    CHECK(layout.default_fullscreen_watch() == 20);

    // Свободная раскладка: верхний (поднятый) эфир.
    layout.m_mode = client::broadcast_layout_mode_t::free;
    layout.ensure_free_places(1000, 600, metrics);
    layout.raise(tile_id_t::broadcast(10));
    CHECK(layout.default_fullscreen_watch() == 10);
    layout.raise(tile_id_t::broadcast(20));
    CHECK(layout.default_fullscreen_watch() == 20);
    CHECK(layout.default_fullscreen_watch(10) == 10);

    // Отсоединённый эфир не выбирается даже при переданном hovered.
    CHECK(layout.detach(tile_id_t::broadcast(20)));
    CHECK(layout.default_fullscreen_watch(20) == 10);
    CHECK(layout.detach(tile_id_t::broadcast(10)));
    CHECK_FALSE(layout.default_fullscreen_watch(10).has_value());
}
