#include "platform/aspect_resize.hpp"

#include <doctest/doctest.h>

using ph::platform::aspect_resize_state_t;
using ph::platform::constrain_aspect_resize;

TEST_CASE("aspect resize scales from horizontal edge") {
    constexpr double aspect = 16.0 / 9.0;
    aspect_resize_state_t st{480.0, 270.0, false, false};

    const auto wider = constrain_aspect_resize(st, 640.0, 270.0, aspect, 200.0, 112.0);
    CHECK(wider.m_width == doctest::Approx(640.0));
    CHECK(wider.m_height == doctest::Approx(360.0));

    const auto narrower = constrain_aspect_resize(st, 320.0, 270.0, aspect, 200.0, 112.0);
    CHECK(narrower.m_width == doctest::Approx(320.0));
    CHECK(narrower.m_height == doctest::Approx(180.0));
}

TEST_CASE("aspect resize scales from vertical edge") {
    constexpr double aspect = 16.0 / 9.0;
    aspect_resize_state_t st{480.0, 270.0, false, false};

    const auto taller = constrain_aspect_resize(st, 480.0, 360.0, aspect, 200.0, 112.0);
    CHECK(taller.m_width == doctest::Approx(640.0));
    CHECK(taller.m_height == doctest::Approx(360.0));

    const auto shorter = constrain_aspect_resize(st, 480.0, 180.0, aspect, 200.0, 112.0);
    CHECK(shorter.m_width == doctest::Approx(320.0));
    CHECK(shorter.m_height == doctest::Approx(180.0));
}

TEST_CASE("aspect resize scales from corner without axis flicker") {
    constexpr double aspect = 16.0 / 9.0;
    aspect_resize_state_t st{480.0, 270.0, false, false};

    const auto grow = constrain_aspect_resize(st, 640.0, 310.0, aspect, 200.0, 112.0);
    CHECK(grow.m_width == doctest::Approx(640.0));
    CHECK(grow.m_height == doctest::Approx(360.0));

    // После начала углового перетаскивания возврат одной из осей к старту не сбрасывает режим угла.
    const auto back_on_y = constrain_aspect_resize(st, 720.0, 270.0, aspect, 200.0, 112.0);
    CHECK(back_on_y.m_width == doctest::Approx(720.0));
    CHECK(back_on_y.m_height == doctest::Approx(405.0));

    const auto shrink = constrain_aspect_resize(st, 400.0, 180.0, aspect, 200.0, 112.0);
    CHECK(shrink.m_width == doctest::Approx(400.0));
    CHECK(shrink.m_height == doctest::Approx(225.0));
}

TEST_CASE("aspect resize clamps to minimum size across aspect ratios") {
    // 16:9 (обычное видео)
    {
        constexpr double aspect = 16.0 / 9.0;
        aspect_resize_state_t st{480.0, 270.0, false, false};
        const auto h = constrain_aspect_resize(st, 100.0, 270.0, aspect, 200.0, 112.0);
        CHECK(h.m_width >= 200.0);
        CHECK(h.m_height >= 112.0);

        aspect_resize_state_t st2{480.0, 270.0, false, false};
        const auto v = constrain_aspect_resize(st2, 480.0, 50.0, aspect, 200.0, 112.0);
        CHECK(v.m_width >= 200.0);
        CHECK(v.m_height >= 112.0);
    }

    // 9:16 (вертикальное видео)
    {
        constexpr double aspect = 9.0 / 16.0;
        aspect_resize_state_t st{270.0, 480.0, false, false};
        const auto v = constrain_aspect_resize(st, 270.0, 100.0, aspect, 200.0, 112.0);
        CHECK(v.m_width >= 200.0);
        CHECK(v.m_height >= 355.0);

        aspect_resize_state_t st2{270.0, 480.0, false, false};
        const auto h = constrain_aspect_resize(st2, 120.0, 480.0, aspect, 200.0, 112.0);
        CHECK(h.m_width >= 200.0);
        CHECK(h.m_height >= 355.0);
    }

    // 21:9 (широкоформатное видео)
    {
        constexpr double aspect = 21.0 / 9.0;
        aspect_resize_state_t st{630.0, 270.0, false, false};
        const auto h = constrain_aspect_resize(st, 150.0, 270.0, aspect, 200.0, 112.0);
        CHECK(h.m_width >= 262.0);
        CHECK(h.m_height >= 112.0);

        aspect_resize_state_t st2{630.0, 270.0, false, false};
        const auto v = constrain_aspect_resize(st2, 630.0, 50.0, aspect, 200.0, 112.0);
        CHECK(v.m_width >= 261.0);
        CHECK(v.m_height >= 112.0);
    }
}

TEST_CASE("aspect resize passes through invalid aspect") {
    aspect_resize_state_t st{480.0, 270.0, false, false};
    const auto res = constrain_aspect_resize(st, 512.0, 300.0, 0.0, 200.0, 112.0);
    CHECK(res.m_width == doctest::Approx(512.0));
    CHECK(res.m_height == doctest::Approx(300.0));
}
