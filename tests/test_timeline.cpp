#include "core/timeline.hpp"

#include <doctest/doctest.h>

using namespace ph;

TEST_CASE("timeline position") {
    timeline_t tl;
    tl.m_position = 10;
    tl.m_reference_time = 1000;
    tl.m_paused = true;
    CHECK(tl.position_at(5000) == doctest::Approx(10));

    tl.m_paused = false;
    CHECK(tl.position_at(3000) == doctest::Approx(12));
    // Запланированный старт в будущем: позиция стоит.
    CHECK(tl.position_at(500) == doctest::Approx(10));

    tl.m_rate = 2.0;
    CHECK(tl.position_at(2000) == doctest::Approx(12));

    tl.rebase(2000);
    CHECK(tl.m_reference_time == 2000);
    CHECK(tl.m_position == doctest::Approx(12));
    CHECK(tl.position_at(2500) == doctest::Approx(13));
}
