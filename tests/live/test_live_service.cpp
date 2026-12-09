#include "client/live_service.hpp"
#include "client/room_client.hpp"
#include "core/time.hpp"
#include "protocol/messages.hpp"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <semaphore>
#include <thread>

using namespace ph;
using namespace ph::client;
using protocol::json_t;

namespace {

using namespace std::chrono_literals;

struct backend_state_t {
    std::binary_semaphore m_in_start{0};
    std::binary_semaphore m_release_start{0};
    std::binary_semaphore m_in_list{0};
    std::binary_semaphore m_release_list{0};
    std::atomic<int> m_starts{0};
    std::atomic<int> m_stops{0};
    bool m_can_exclude = true;
    bool m_excludes_own_audio = false;
    capture::audio_mode_t m_audio_mode = capture::audio_mode_t::none;
    bool m_delay_start = false;
    bool m_delay_list = false;
    std::string m_start_error;
    std::function<void(std::string)> m_on_stopped;
};

class session_t final : public capture::session_t {
public:
    explicit session_t(std::shared_ptr<backend_state_t> state) : m_state(std::move(state)) {}

    capture::audio_mode_t audio_mode() const override { return m_state->m_audio_mode; }
    bool excludes_own_audio() const override { return m_state->m_excludes_own_audio; }
    void set_frame_rate(double) override {}
    void repeat_last_frame() override {}
    void stop() override { ++m_state->m_stops; }

private:
    std::shared_ptr<backend_state_t> m_state;
};

class backend_t final : public capture::backend_t {
public:
    explicit backend_t(std::shared_ptr<backend_state_t> state) : m_state(std::move(state)) {}

    capture::backend_caps_t caps() const override { return {.m_exclude_own_audio = m_state->m_can_exclude}; }
    result_t<std::vector<capture::source_t>> list_sources() override {
        if (m_state->m_delay_list) {
            m_state->m_in_list.release();
            if (!m_state->m_release_list.try_acquire_for(8s)) {
                return make_error(errc_t::timeout, "тайм-аут списка источников");
            }
        }
        return std::vector<capture::source_t>{};
    }

    result_t<std::unique_ptr<capture::session_t>> start(const capture::options_t& options, capture::callbacks_t callbacks) override {
        ++m_state->m_starts;
        m_state->m_excludes_own_audio = options.m_exclude_own_audio;
        m_state->m_audio_mode = options.m_audio;
        m_state->m_on_stopped = std::move(callbacks.m_on_stopped);
        if (m_state->m_delay_start) {
            m_state->m_in_start.release();
            if (!m_state->m_release_start.try_acquire_for(8s)) {
                return make_error(errc_t::timeout, "тайм-аут испытательного захвата");
            }
        }
        if (!m_state->m_start_error.empty()) {
            return make_error(errc_t::not_found, m_state->m_start_error);
        }
        return std::unique_ptr<capture::session_t>(std::make_unique<session_t>(m_state));
    }

private:
    std::shared_ptr<backend_state_t> m_state;
};

class transport_t final : public client::transport_t {
public:
    transport_t(task_queue_t& queue, callbacks_t callbacks, std::vector<json_t>& requests)
        : m_receive(callbacks.m_on_message), m_local(make_local_transport(queue, std::move(callbacks))),
          m_requests(requests) {}

    void open() override { m_local->open(); }
    void close() override { m_local->close(); }
    void tick(int64_t now) override { m_local->tick(now); }
    bool is_local() const override { return true; }

    void send(std::string text) override {
        const auto message = json_t::parse(text);
        const auto& type = message.at("type");
        if (type == "stream_start" || type == "stream_stop" || type == "stream_watch" || type == "stream_unwatch") {
            m_requests.push_back(message);
        } else {
            m_local->send(std::move(text));
        }
    }

    void deliver(const json_t& message) { m_receive(message.dump()); }

private:
    std::function<void(std::string)> m_receive;
    std::unique_ptr<client::transport_t> m_local;
    std::vector<json_t>& m_requests;
};

struct fixture_t {
    task_queue_t m_main;
    worker_pool_t m_pool{1};
    std::shared_ptr<backend_state_t> m_backend = std::make_shared<backend_state_t>();
    std::vector<json_t> m_requests;
    std::vector<std::string> m_errors;
    int m_general_errors = 0;
    transport_t* m_transport = nullptr;
    room_client_t m_room{callbacks()};
    std::unique_ptr<live_service_t> m_live;

    fixture_t() {
        m_room.connect("local", [this](client::transport_t::callbacks_t callbacks) {
            auto transport = std::make_unique<transport_t>(m_main, std::move(callbacks), m_requests);
            m_transport = transport.get();
            return transport;
        }, "Автор");
        m_room.create_room({});
        until([this] { return m_room.in_room(); });
        m_live = std::make_unique<live_service_t>(m_room, m_pool, m_main, [this](const std::string& message, bool error) {
            if (error) {
                m_errors.push_back(message);
            }
        }, [state = m_backend] { return std::make_unique<backend_t>(state); });
        until([this] { return m_live->caps().m_backend_ok; });
    }

    ~fixture_t() {
        if (m_live) {
            m_live->shutdown();
        }
        m_pool.shutdown();
        m_live.reset();
        m_main.drain();
    }

    room_client_t::callbacks_t callbacks() {
        room_client_t::callbacks_t cb;
        cb.m_on_stream = [this](const std::string& type, const json_t& message) {
            if (m_live) {
                m_live->on_stream_message(type, message);
            }
        };
        cb.m_on_stream_error = [this](int64_t seq, const std::string& code, const std::string& message) {
            return m_live && m_live->on_stream_error(seq, code, message);
        };
        cb.m_on_error = [this](std::string, std::string) { ++m_general_errors; };
        return cb;
    }

    template <class Predicate>
    void until(Predicate predicate) {
        const auto deadline = time::steady_us() + 8'000'000;
        while (!predicate() && time::steady_us() < deadline) {
            m_main.drain();
            std::this_thread::sleep_for(5ms);
        }
        REQUIRE(predicate());
    }

    void start() {
        m_live->start({.m_source_id = "fixture", .m_audio = capture::audio_mode_t::none});
    }
};

} // namespace

TEST_CASE("live service: shutdown can drain an in-flight backend probe or source list") {
    SUBCASE("backend probe") {
        task_queue_t main;
        worker_pool_t pool(1);
        room_client_t room({});
        std::binary_semaphore entered(0);
        std::binary_semaphore release(0);
        auto service = std::make_unique<live_service_t>(room, pool, main, [](const std::string&, bool) {}, [&] {
            entered.release();
            if (!release.try_acquire_for(8s)) {
                return std::unique_ptr<capture::backend_t>{};
            }
            return std::unique_ptr<capture::backend_t>(std::make_unique<backend_t>(std::make_shared<backend_state_t>()));
        });
        const bool running = entered.try_acquire_for(8s);
        service->shutdown();
        release.release();
        pool.shutdown();
        REQUIRE(running);
        service.reset();
        main.drain();
    }
    SUBCASE("source list") {
        fixture_t f;
        f.m_backend->m_delay_list = true;
        f.m_live->list_sources();
        const bool running = f.m_backend->m_in_list.try_acquire_for(8s);
        f.m_live->shutdown();
        f.m_backend->m_release_list.release();
        f.m_pool.shutdown();
        REQUIRE(running);
        f.m_live.reset();
        f.m_main.drain();
    }
}

TEST_CASE("live service: shutdown stops capture while a viewer peer is connecting") {
    fixture_t f;
    f.start();
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "local"}, {"seq", f.m_requests.back().at("seq")}});
    REQUIRE(f.m_live->state() == live_state_t::live);
    f.m_transport->deliver({{"type", "stream_viewer"}, {"stream", "local"}, {"viewer", "guest"}, {"on", true},
                            {"decode", json_t::array({{{"codec", "h264"}, {"hw", false}}})}});
    f.m_live->shutdown();
    f.m_pool.shutdown();
    f.m_live.reset();
    f.m_main.drain();
    CHECK(f.m_backend->m_stops == 1);
    CHECK(f.m_errors.empty());
}

TEST_CASE("live service: audio startup failure is reported without announcing a track") {
    fixture_t f;
    f.m_backend->m_start_error = "звуковое устройство недоступно";
    f.m_live->start({.m_source_id = "fixture", .m_audio = capture::audio_mode_t::system});
    f.until([&] { return f.m_live->state() == live_state_t::idle; });
    CHECK(f.m_requests.empty());
    REQUIRE(f.m_errors.size() == 1);
    CHECK(f.m_errors.front().find(f.m_backend->m_start_error) != std::string::npos);
}

TEST_CASE("live service: system audio scope requires consent to include PshonHub") {
    fixture_t f;
    bool include = false;
    SUBCASE("exclude PshonHub") {}
    SUBCASE("include PshonHub") { include = true; }
    SUBCASE("backend cannot exclude PshonHub") {
        f.m_backend->m_can_exclude = false;
        f.m_live->start({.m_source_id = "fixture", .m_audio = capture::audio_mode_t::system});
        CHECK(f.m_live->state() == live_state_t::idle);
        CHECK(f.m_backend->m_starts == 0);
        CHECK(f.m_requests.empty());
        REQUIRE(f.m_errors.size() == 1);
        include = true;
    }
    f.m_live->start({.m_source_id = "fixture", .m_audio = capture::audio_mode_t::system, .m_include_own_audio = include});
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    CHECK(f.m_backend->m_excludes_own_audio == !include);
    CHECK(f.m_live->options().m_include_own_audio == include);
    CHECK(f.m_requests.back().at("audio") == true);
}

TEST_CASE("live service: loss of an active audio device stops the announced stream") {
    fixture_t f;
    f.m_live->start({.m_source_id = "fixture", .m_audio = capture::audio_mode_t::system});
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "local"}, {"seq", f.m_requests.back().at("seq")}});
    REQUIRE(f.m_live->state() == live_state_t::live);
    REQUIRE(f.m_backend->m_on_stopped);
    f.m_backend->m_on_stopped("звуковое устройство отключено");
    f.until([&] { return f.m_live->state() == live_state_t::idle; });
    CHECK(f.m_requests.back().at("type") == "stream_stop");
    CHECK(f.m_requests.back().at("stream") == "local");
    REQUIRE(f.m_errors.size() == 1);
    CHECK(f.m_errors.front().find("звуковое устройство отключено") != std::string::npos);
}

TEST_CASE("live service: cancelled capture is stopped even when its backend succeeds late") {
    fixture_t f;
    f.m_backend->m_delay_start = true;
    f.start();
    REQUIRE(f.m_backend->m_in_start.try_acquire_for(8s));
    f.m_live->shutdown();
    f.m_backend->m_release_start.release();
    f.m_pool.shutdown();
    f.m_main.drain();
    CHECK(f.m_backend->m_starts == 1);
    CHECK(f.m_backend->m_stops == 1);
    CHECK(f.m_requests.empty());
    CHECK(f.m_errors.empty());
}

TEST_CASE("live service: start rejection or timeout stops capture and stale replies cannot start a newer request") {
    fixture_t f;
    f.start();
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    const auto first = f.m_requests.back().at("seq").get<int64_t>();

    SUBCASE("room limit rejection reaches the live service") {
        f.m_transport->deliver(protocol::make_error_message("limit", "too many streams", first));
        CHECK(f.m_general_errors == 0);
    }
    SUBCASE("missing reply expires") {
        f.m_live->tick(time::steady_us() + 11'000'000);
    }
    REQUIRE(f.m_live->state() == live_state_t::idle);
    REQUIRE(f.m_errors.size() == 1);
    f.until([&] { return f.m_backend->m_stops == 1; });

    f.start();
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    const auto second = f.m_requests.back().at("seq").get<int64_t>();
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "old"}, {"seq", first}});
    CHECK(f.m_requests.back().at("type") == "stream_stop");
    CHECK(f.m_requests.back().at("stream") == "old");
    CHECK(f.m_live->state() == live_state_t::starting);
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "new"}, {"seq", second}});
    CHECK(f.m_live->state() == live_state_t::live);
    CHECK(f.m_live->stream_id() == "new");
}

TEST_CASE("live service: stop followed by start sends cleanup before claiming another stream slot") {
    fixture_t f;
    f.start();
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    const auto first = f.m_requests.back().at("seq").get<int64_t>();
    f.m_live->stop();
    f.start();
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    REQUIRE(f.m_requests.size() == 1);

    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "old"}, {"seq", first}});
    REQUIRE(f.m_requests.size() == 3);
    CHECK(f.m_requests[1].at("type") == "stream_stop");
    CHECK(f.m_requests[1].at("stream") == "old");
    CHECK(f.m_requests[2].at("type") == "stream_start");
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "new"}, {"seq", f.m_requests[2].at("seq")}});
    CHECK(f.m_live->stream_id() == "new");
}

TEST_CASE("live service: watch errors end requests and missing sessions share a six-attempt limit") {
    fixture_t f;
    protocol::stream_info_t stream;
    stream.m_id = "remote";
    stream.m_name = "Экран";
    stream.m_owner = "other";
    f.m_transport->deliver({{"type", "streams"}, {"streams", json_t::array({protocol::to_json(stream)})}});
    const auto playback = f.m_live->hub()->open(stream.m_id, {});
    REQUIRE(playback);
    REQUIRE(playback->m_feed);
    const auto now = time::steady_us();
    f.m_live->tick(now);
    REQUIRE(f.m_requests.size() == 1);
    REQUIRE(f.m_requests.back().at("type") == "stream_watch");

    SUBCASE("viewer limit is terminal") {
        const auto seq = f.m_requests.back().at("seq").get<int64_t>();
        f.m_transport->deliver(protocol::make_error_message("limit", "too many viewers", seq));
        f.m_live->tick(now + 60'000'000);
        CHECK(f.m_general_errors == 0);
        CHECK(f.m_requests.size() == 1);
    }
    SUBCASE("retry budget applies before the peer is created") {
        for (int i = 1; i < 10; ++i) {
            const auto deadline = now + static_cast<int64_t>(i) * 60'000'000;
            f.m_live->tick(deadline);
            f.m_live->tick(deadline + 30'000'000);
        }
        CHECK(f.m_requests.size() == 6);
    }
}

TEST_CASE("live service: restart stops previous capture before starting new options") {
    fixture_t f;
    f.m_live->start({.m_source_id = "fixture", .m_name = "Первый", .m_fps = 30});
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "s1"}, {"seq", f.m_requests.back().at("seq")}});
    REQUIRE(f.m_live->state() == live_state_t::live);

    f.m_live->restart({.m_source_id = "fixture", .m_name = "Второй", .m_fps = 60});
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    CHECK(f.m_backend->m_stops == 1);
    CHECK(f.m_backend->m_starts == 2);
    REQUIRE(f.m_requests.size() == 3);
    CHECK(f.m_requests[1].at("type") == "stream_stop");
    CHECK(f.m_requests[1].at("stream") == "s1");
    CHECK(f.m_requests[2].at("type") == "stream_start");
    CHECK(f.m_requests[2].at("name") == "Второй");
    CHECK(f.m_requests[2].at("fps") == 60);

    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "s2"}, {"seq", f.m_requests[2].at("seq")}});
    CHECK(f.m_live->state() == live_state_t::live);
    CHECK(f.m_live->stream_id() == "s2");
}

TEST_CASE("live service: dialog preview and live preview produce local RGBA frames without remote viewers") {
    fixture_t f;
    f.m_live->set_dialog_preview("test", true);
    uint64_t serial = 0;
    live_preview_frame_t frame;
    bool got = false;
    f.until([&] { return got || (got = f.m_live->take_preview_frame(serial, frame)); });
    CHECK(frame.m_width > 0);
    CHECK(frame.m_height > 0);
    CHECK(frame.m_rgba.size() == static_cast<size_t>(frame.m_width) * static_cast<size_t>(frame.m_height) * 4);
    f.m_live->set_dialog_preview({}, true);

    // Во время эфира без зрителей включение локального предпросмотра отдаёт кадры из захвата.
    f.m_live->set_live_preview(true);
    f.m_live->start({.m_source_id = "test", .m_name = "Тест", .m_audio = capture::audio_mode_t::none, .m_fps = 30});
    f.until([&] { return f.m_live->state() == live_state_t::starting; });
    f.m_transport->deliver({{"type", "stream_started"}, {"stream", "s1"}, {"seq", f.m_requests.back().at("seq")}});
    REQUIRE(f.m_live->state() == live_state_t::live);

    const uint64_t before = serial;
    got = false;
    f.until([&] { return got || (got = f.m_live->take_preview_frame(serial, frame)); });
    CHECK(serial > before);
    CHECK(frame.m_source_width == 1280);
    CHECK(frame.m_source_height == 720);
    f.m_live->set_live_preview(false);
    f.m_live->stop();
}
