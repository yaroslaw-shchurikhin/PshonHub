#include "client/stream_actions.hpp"

#include <doctest/doctest.h>

using namespace ph::client;

namespace {

stream_action_context_t viewer() {
    stream_action_context_t c;
    c.m_live = true;
    c.m_exists = true;
    return c;
}

} // namespace

TEST_CASE("stream actions: nothing without live support or for an unknown stream") {
    for (const auto action : {stream_action_t::watch_here, stream_action_t::stop_watching, stream_action_t::show_to_all,
                              stream_action_t::stop}) {
        auto c = viewer();
        c.m_can_edit_queue = true;
        c.m_is_owner = true;
        c.m_live = false;
        CHECK_FALSE(stream_action_state(action, c).m_visible);
        c.m_live = true;
        c.m_exists = false;
        CHECK_FALSE(stream_action_state(action, c).m_visible);
    }
}

TEST_CASE("stream actions: watch here and stop watching swap places") {
    auto c = viewer();
    CHECK(stream_action_state(stream_action_t::watch_here, c).m_enabled);
    CHECK_FALSE(stream_action_state(stream_action_t::stop_watching, c).m_visible);
    c.m_watching_here = true;
    CHECK_FALSE(stream_action_state(stream_action_t::watch_here, c).m_visible);
    CHECK(stream_action_state(stream_action_t::stop_watching, c).m_enabled);
    // Свой эфир у себя не открывается.
    auto own = viewer();
    own.m_own = true;
    CHECK_FALSE(stream_action_state(stream_action_t::watch_here, own).m_visible);
}

TEST_CASE("stream actions: show to everyone follows the queue permission") {
    auto c = viewer();
    const auto denied = stream_action_state(stream_action_t::show_to_all, c);
    CHECK(denied.m_visible);
    CHECK_FALSE(denied.m_enabled);
    CHECK(denied.m_reason != nullptr);
    c.m_can_edit_queue = true;
    const auto allowed = stream_action_state(stream_action_t::show_to_all, c);
    CHECK(allowed.m_enabled);
    CHECK(allowed.m_reason == nullptr);
}

TEST_CASE("stream actions: only the room owner stops someone else's stream") {
    auto c = viewer();
    CHECK_FALSE(stream_action_state(stream_action_t::stop, c).m_visible);
    c.m_is_owner = true;
    CHECK(stream_action_state(stream_action_t::stop, c).m_enabled);
    c.m_own = true; // свой — кнопкой своего эфира
    CHECK_FALSE(stream_action_state(stream_action_t::stop, c).m_visible);
}

TEST_CASE("stream actions: a third stream cannot be opened while two are open here") {
    auto c = viewer();
    c.m_watch_slot_free = false;
    const auto full = stream_action_state(stream_action_t::watch_here, c);
    CHECK(full.m_visible);
    CHECK_FALSE(full.m_enabled);
    CHECK(full.m_reason != nullptr);
    // Уже открытый эфир закрывается и при заполненных местах.
    c.m_watching_here = true;
    CHECK(stream_action_state(stream_action_t::stop_watching, c).m_enabled);
}
