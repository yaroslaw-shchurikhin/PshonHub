#include "client/streamer_service.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace ph::client {

namespace {

constexpr int64_t k_active_poll_ms = 60'000;
constexpr int64_t k_bg_poll_ms = 120'000;
constexpr int64_t k_refresh_cooldown_ms = 3'000;

media::streamer_channel_t to_media_channel(const protocol::streamer_t& s) {
    return {
        .m_id = s.m_id,
        .m_platform = s.m_platform,
        .m_channel = s.m_channel,
        .m_locator = s.m_locator,
        .m_name = s.m_name,
    };
}

} // namespace

streamer_service_t::streamer_service_t(const media::streamer_registry_t& registry, task_queue_t& main,
                                       context_factory_t context_factory, std::function<int64_t()> clock_ms)
    : m_registry(registry), m_main(main), m_context_factory(std::move(context_factory)),
      m_clock_ms(std::move(clock_ms)) {}

streamer_service_t::~streamer_service_t() {
    clear();
    m_alive.reset();
}

void streamer_service_t::sync(const std::vector<protocol::streamer_t>& streamers, bool active_view,
                              bool window_visible) {
    m_active_view = active_view;
    m_window_visible = window_visible;
    if (m_test_mode) {
        m_channels = streamers;
        return;
    }

    const int64_t now = m_clock_ms();
    const bool list_changed = m_channels != streamers;
    if (list_changed) {
        std::set<std::string_view> present_ids;
        for (const auto& s : streamers) {
            present_ids.insert(s.m_id);
        }
        std::erase_if(m_statuses, [&](const auto& entry) { return !present_ids.contains(entry.first); });

        std::vector<protocol::streamer_t> added;
        for (const auto& s : streamers) {
            if (!m_statuses.contains(s.m_id)) {
                media::streamer_status_t st;
                st.m_streamer_id = s.m_id;
                st.m_state = media::streamer_check_state_t::checking;
                m_statuses.emplace(s.m_id, std::move(st));
                added.push_back(s);
            }
        }
        m_channels = streamers;
        ++m_revision;

        if (m_channels.empty()) {
            if (m_cancel) {
                m_cancel->cancel();
                m_cancel.reset();
            }
            ++m_generation;
            m_in_flight = 0;
            m_next_poll_ms = 0;
            return;
        }
        if (!added.empty() && m_window_visible) {
            if (m_in_flight > 0) {
                start_check(m_channels, true);
            } else {
                start_check(std::move(added), m_last_checked_ms == 0);
            }
            return;
        }
    }

    if (!m_window_visible || m_channels.empty() || m_in_flight > 0) {
        return;
    }

    const int64_t interval = m_active_view ? k_active_poll_ms : k_bg_poll_ms;
    const int64_t due_ms = m_last_checked_ms == 0 ? 0 : m_last_checked_ms + interval;
    m_next_poll_ms = due_ms;
    if (now >= due_ms) {
        start_check(m_channels, true);
    }
}

void streamer_service_t::refresh_now(bool force) {
    if (m_test_mode || m_channels.empty()) {
        return;
    }
    const int64_t now = m_clock_ms();
    if (!force && m_in_flight > 0) {
        return;
    }
    if (!force && m_last_started_ms > 0 && now - m_last_started_ms < k_refresh_cooldown_ms) {
        return;
    }
    start_check(m_channels, true);
}

void streamer_service_t::clear() {
    const bool had_state = !m_channels.empty() || !m_statuses.empty() || m_in_flight > 0 || m_test_mode;
    ++m_generation;
    if (m_cancel) {
        m_cancel->cancel();
        m_cancel.reset();
    }
    m_channels.clear();
    m_statuses.clear();
    m_in_flight = 0;
    m_last_checked_ms = 0;
    m_last_started_ms = 0;
    m_next_poll_ms = 0;
    m_test_mode = false;
    if (had_state) {
        ++m_revision;
    }
}

void streamer_service_t::start_check(std::vector<protocol::streamer_t> targets, bool update_poll_time) {
    if (targets.empty()) {
        return;
    }
    if (m_cancel) {
        m_cancel->cancel();
    }
    m_cancel = std::make_shared<cancel_source_t>();
    const uint64_t gen = ++m_generation;
    m_last_started_ms = m_clock_ms();

    // Группируем каналы по id площадки.
    std::map<std::string, std::vector<media::streamer_channel_t>, std::less<>> groups;
    for (const auto& s : targets) {
        auto& st = m_statuses[s.m_id];
        st.m_streamer_id = s.m_id;
        if (st.m_state == media::streamer_check_state_t::unknown) {
            st.m_state = media::streamer_check_state_t::checking;
        }
        groups[s.m_platform].push_back(to_media_channel(s));
    }

    m_in_flight = 0;
    ++m_revision;

    std::vector<media::streamer_status_t> immediate;
    for (auto& [platform, batch] : groups) {
        const media::streamer_provider_t* provider = m_registry.find(platform);
        if (!provider) {
            for (const auto& ch : batch) {
                media::streamer_status_t st;
                st.m_streamer_id = ch.m_id;
                st.m_state = media::streamer_check_state_t::error;
                st.m_error = "Площадка не поддерживается";
                immediate.push_back(std::move(st));
            }
            continue;
        }
        const media::streamer_check_context_t ctx =
            m_context_factory ? m_context_factory(platform) : media::streamer_check_context_t{};
        ++m_in_flight;
        std::weak_ptr<int> weak = m_alive;
        provider->check_batch(std::move(batch), ctx, m_cancel->token(),
                              [this, weak, gen, update_poll_time](std::vector<media::streamer_status_t> res) {
            m_main.post([this, weak, gen, update_poll_time, res = std::move(res)]() mutable {
                if (weak.expired() || gen != m_generation) {
                    return;
                }
                if (m_in_flight > 0) {
                    --m_in_flight;
                }
                apply_results(gen, res, update_poll_time && m_in_flight == 0);
            });
        });
    }

    if (!immediate.empty()) {
        apply_results(gen, immediate, update_poll_time && m_in_flight == 0);
    }
}

void streamer_service_t::apply_results(uint64_t gen, const std::vector<media::streamer_status_t>& results,
                                       bool update_poll_time) {
    if (gen != m_generation) {
        return;
    }
    for (const auto& st : results) {
        const bool still_present =
            std::ranges::any_of(m_channels, [&](const auto& c) { return c.m_id == st.m_streamer_id; });
        if (!still_present) {
            continue;
        }
        m_statuses[st.m_streamer_id] = st;
    }
    if (update_poll_time) {
        const int64_t now = m_clock_ms();
        m_last_checked_ms = now;
        m_next_poll_ms = now + (m_active_view ? k_active_poll_ms : k_bg_poll_ms);
    }
    ++m_revision;
}

const media::streamer_status_t* streamer_service_t::status(std::string_view id) const {
    const auto it = m_statuses.find(id);
    return it == m_statuses.end() ? nullptr : &it->second;
}

size_t streamer_service_t::live_count() const {
    size_t n = 0;
    for (const auto& s : m_channels) {
        if (const auto* st = status(s.m_id); st && st->m_state == media::streamer_check_state_t::live) {
            ++n;
        }
    }
    return n;
}

int64_t streamer_service_t::next_wakeup_ms(int64_t now_ms) const {
    if (m_test_mode || !m_window_visible || m_channels.empty() || m_in_flight > 0) {
        return std::numeric_limits<int64_t>::max();
    }
    const int64_t interval = m_active_view ? k_active_poll_ms : k_bg_poll_ms;
    const int64_t due_ms = m_last_checked_ms == 0 ? now_ms : m_last_checked_ms + interval;
    return std::max<int64_t>(1, due_ms - now_ms);
}

std::optional<media::parsed_channel_t> streamer_service_t::parse_channel(std::string_view input) const {
    return m_registry.parse(input);
}

bool streamer_service_t::matches_queue_item(const protocol::streamer_t& streamer, const media_item_t& item) const {
    const media::streamer_provider_t* provider = m_registry.find(streamer.m_platform);
    if (!provider) {
        return item.m_locator == streamer.m_locator;
    }
    const media::streamer_status_t* st = status(streamer.m_id);
    const media::streamer_status_t empty_status;
    return provider->matches_queue_item(to_media_channel(streamer), st ? *st : empty_status, item);
}

void streamer_service_t::set_test_statuses(std::optional<std::map<std::string, media::streamer_status_t>> statuses,
                                           int64_t checked_ms) {
    ++m_generation;
    if (m_cancel) {
        m_cancel->cancel();
        m_cancel.reset();
    }
    m_in_flight = 0;
    if (!statuses) {
        m_test_mode = false;
        m_statuses.clear();
        m_last_checked_ms = 0;
        ++m_revision;
        return;
    }
    m_test_mode = true;
    m_statuses.clear();
    for (auto& [id, st] : *statuses) {
        m_statuses.emplace(id, std::move(st));
    }
    m_last_checked_ms = checked_ms > 0 ? checked_ms : m_clock_ms();
    ++m_revision;
}

} // namespace ph::client
