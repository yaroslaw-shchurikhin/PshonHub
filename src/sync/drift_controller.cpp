#include "sync/drift_controller.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace ph::sync {

namespace {

constexpr size_t k_filter_window = 5;
constexpr double k_max_seek_compensation = 1.5;

double median(std::deque<double> values) {
    std::ranges::sort(values);
    const size_t n = values.size();
    return n % 2 == 1 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

} // namespace

double drift_controller_t::filtered_drift(double raw) {
    m_recent.push_back(raw);
    while (m_recent.size() > k_filter_window) {
        m_recent.pop_front();
    }
    // Медиана устойчива к единичным выбросам (рывок кадра, задержка события).
    return median(m_recent);
}

void drift_controller_t::notify_external_seek(int64_t now_ms) {
    m_last_seek_ms = now_ms;
    m_measure_after_seek = false;
    m_recent.clear();
    m_correcting = false;
}

void drift_controller_t::reset() {
    m_recent.clear();
    m_current_rate = 1.0;
    m_correcting = false;
    m_last_seek_ms = -1'000'000;
    m_measure_after_seek = false;
}

drift_decision_t drift_controller_t::update(const drift_input_t& input) {
    drift_decision_t decision;
    const double base_rate = input.m_room_rate > 0 ? input.m_room_rate : 1.0;

    if (!input.m_playing || !input.m_local_stable) {
        m_recent.clear();
        m_correcting = false;
        decision.m_rate = base_rate;
        if (m_current_rate != base_rate) {
            m_current_rate = base_rate;
            decision.m_action = drift_action_t::set_rate;
        }
        return decision;
    }

    const int64_t since_seek = input.m_now_ms - m_last_seek_ms;
    if (since_seek < m_config.m_settle_after_seek_ms) {
        decision.m_rate = m_current_rate;
        return decision;
    }

    const double raw = input.m_local_position - input.m_expected_position;
    if (m_measure_after_seek) {
        // Первый стабильный замер после нашей перемотки: насколько мы отстали из-за
        // времени, ушедшего на перемотку и буферизацию. Учимся на этом (EMA).
        m_measure_after_seek = false;
        if (std::abs(raw) < m_config.m_seek_threshold) {
            m_seek_compensation = std::clamp(m_seek_compensation - raw * 0.5, 0.0, k_max_seek_compensation);
        }
    }

    const double drift = filtered_drift(raw);
    decision.m_drift = drift;
    const double magnitude = std::abs(drift);

    if (magnitude >= m_config.m_seek_threshold && input.m_seekable &&
        since_seek >= m_config.m_seek_cooldown_ms) {
        decision.m_action = drift_action_t::seek;
        decision.m_seek_to = std::max(0.0, input.m_expected_position + m_seek_compensation * base_rate);
        decision.m_rate = base_rate;
        m_current_rate = base_rate;
        m_last_seek_ms = input.m_now_ms;
        m_measure_after_seek = true;
        m_recent.clear();
        m_correcting = false;
        return decision;
    }

    if (m_correcting ? magnitude > m_config.m_settle_zone : magnitude > m_config.m_dead_zone) {
        m_correcting = true;
        // Пропорциональный регулятор: убрать отклонение за m_correction_time секунд.
        const double adjust =
            std::clamp(-drift / m_config.m_correction_time, -m_config.m_max_rate_adjust, m_config.m_max_rate_adjust);
        // Квантуем до 0.1%, чтобы не дёргать плеер на каждом замере.
        const double rate = std::round(base_rate * (1.0 + adjust) * 1000.0) / 1000.0;
        decision.m_rate = rate;
    } else {
        m_correcting = false;
        decision.m_rate = base_rate;
    }
    decision.m_correcting = m_correcting;
    if (decision.m_rate != m_current_rate) {
        m_current_rate = decision.m_rate;
        decision.m_action = drift_action_t::set_rate;
    }
    return decision;
}

} // namespace ph::sync
