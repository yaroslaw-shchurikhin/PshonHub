#include "sync/drift_controller.hpp"

#include <doctest/doctest.h>

#include <cmath>

using namespace ph::sync;

namespace {

drift_input_t playing(double local, double expected, int64_t now_ms) {
    drift_input_t in;
    in.m_local_position = local;
    in.m_expected_position = expected;
    in.m_playing = true;
    in.m_local_stable = true;
    in.m_now_ms = now_ms;
    return in;
}

} // namespace

TEST_CASE("no correction inside dead zone") {
    drift_controller_t ctl;
    const auto d = ctl.update(playing(10.02, 10.0, 10'000));
    CHECK(d.m_action == drift_action_t::none);
    CHECK(d.m_rate == doctest::Approx(1.0));
}

TEST_CASE("small drift is corrected by rate with hysteresis") {
    drift_controller_t ctl;
    int64_t now = 10'000;
    drift_decision_t d;
    for (int i = 0; i < 5; ++i) {
        d = ctl.update(playing(10.3, 10.0, now += 250));
    }
    CHECK(d.m_correcting);
    CHECK(d.m_rate < 1.0); // впереди — замедляемся
    CHECK(d.m_rate >= 0.95);

    // Отстаём — ускоряемся.
    drift_controller_t behind;
    for (int i = 0; i < 5; ++i) {
        d = behind.update(playing(9.7, 10.0, now += 250));
    }
    CHECK(d.m_rate > 1.0);

    // Внутри мёртвой зоны, но выше зоны успокоения — коррекция продолжается (гистерезис).
    for (int i = 0; i < 5; ++i) {
        d = behind.update(playing(9.97, 10.0, now += 250));
    }
    CHECK(d.m_correcting);
    for (int i = 0; i < 5; ++i) {
        d = behind.update(playing(9.995, 10.0, now += 250));
    }
    CHECK_FALSE(d.m_correcting);
    CHECK(d.m_rate == doctest::Approx(1.0));
}

TEST_CASE("large drift triggers seek, then cooldown and compensation learning") {
    drift_controller_t ctl;
    int64_t now = 100'000;
    drift_decision_t d;
    for (int i = 0; i < 3; ++i) {
        d = ctl.update(playing(5.0, 20.0, now += 250));
        if (d.m_action == drift_action_t::seek) {
            break;
        }
    }
    REQUIRE(d.m_action == drift_action_t::seek);
    CHECK(d.m_seek_to == doctest::Approx(20.0 + ctl.seek_compensation()));

    // Сразу после перемотки замеры игнорируются.
    d = ctl.update(playing(5.0, 20.5, now += 300));
    CHECK(d.m_action != drift_action_t::seek);

    // Первый стабильный замер: отстали на 0.4 с — компенсация растёт.
    now += 1500;
    d = ctl.update(playing(21.6, 22.0, now));
    CHECK(ctl.seek_compensation() > 0.1);
}

TEST_CASE("not seekable streams are not seeked") {
    drift_controller_t ctl;
    auto in = playing(5.0, 20.0, 100'000);
    in.m_seekable = false;
    drift_decision_t d;
    for (int i = 0; i < 5; ++i) {
        in.m_now_ms += 250;
        d = ctl.update(in);
    }
    CHECK(d.m_action != drift_action_t::seek);
    CHECK(d.m_rate == doctest::Approx(1.05));
}

TEST_CASE("paused or buffering resets rate to room rate") {
    drift_controller_t ctl;
    int64_t now = 10'000;
    for (int i = 0; i < 5; ++i) {
        (void)ctl.update(playing(10.3, 10.0, now += 250));
    }
    auto in = playing(10.3, 10.0, now += 250);
    in.m_local_stable = false;
    in.m_room_rate = 1.5;
    const auto d = ctl.update(in);
    CHECK(d.m_action == drift_action_t::set_rate);
    CHECK(d.m_rate == doctest::Approx(1.5));
}

TEST_CASE("single outlier does not trigger seek") {
    drift_controller_t ctl;
    int64_t now = 10'000;
    drift_decision_t d;
    for (int i = 0; i < 4; ++i) {
        d = ctl.update(playing(10.0, 10.0, now += 250));
    }
    d = ctl.update(playing(13.0, 10.0, now += 250));
    CHECK(d.m_action != drift_action_t::seek);
}
