#include "sync/clock_sync.hpp"

#include <doctest/doctest.h>

#include <cstdlib>
#include <random>

using namespace ph::sync;

TEST_CASE("clock offset with symmetric delay") {
    clock_sync_t clock;
    const int64_t true_offset = 5'000'000; // сервер впереди на 5 с
    for (int i = 0; i < 5; ++i) {
        const int64_t t0 = 1'000'000 + i * 100'000;
        const int64_t one_way = 20'000;
        clock.add_sample(t0, t0 + one_way + true_offset, t0 + 2 * one_way);
    }
    CHECK(clock.synced());
    CHECK(std::llabs(clock.offset_us() - true_offset) < 1000);
    CHECK(clock.rtt_us() == doctest::Approx(40'000).epsilon(0.01));
}

TEST_CASE("clock filter prefers low-rtt samples under asymmetric jitter") {
    clock_sync_t clock;
    const int64_t true_offset = -2'000'000;
    std::mt19937 rng(42);
    std::uniform_int_distribution<int64_t> jitter(0, 80'000);
    int64_t t = 0;
    for (int i = 0; i < 40; ++i) {
        t += 500'000;
        const int64_t up = 15'000 + jitter(rng);   // асимметричная очередь в одну сторону
        const int64_t down = 15'000;
        clock.add_sample(t, t + up + true_offset, t + up + down);
    }
    // Ошибка не превышает половины асимметрии лучшего замера.
    CHECK(std::llabs(clock.offset_us() - true_offset) < 10'000);
}

TEST_CASE("clock sync rejects inverted samples and resets") {
    clock_sync_t clock;
    clock.add_sample(100, 50, 90);
    CHECK_FALSE(clock.synced());
    clock.add_sample(100, 150, 200);
    CHECK(clock.synced());
    clock.reset();
    CHECK_FALSE(clock.synced());
}
