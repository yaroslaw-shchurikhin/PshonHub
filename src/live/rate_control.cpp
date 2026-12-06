#include "live/rate_control.hpp"

#include <algorithm>
#include <cmath>

namespace ph::live {

namespace {

constexpr size_t k_trend_window = 20;
constexpr double k_smoothing = 0.9;
constexpr double k_trend_gain = 4.0;
constexpr double k_threshold_up = 0.01;
constexpr double k_threshold_down = 0.00018;
constexpr int64_t k_overuse_time_us = 10'000;
constexpr int64_t k_rate_window_us = 500'000;

} // namespace

bandwidth_estimator_t::bandwidth_estimator_t(bandwidth_config_t config)
    : m_config(config), m_estimate(std::clamp(config.m_start_bps, config.m_min_bps, config.m_max_bps)) {}

void bandwidth_estimator_t::on_bytes(int64_t arrival_us, size_t bytes) {
    m_bytes.emplace_back(arrival_us, bytes);
    while (!m_bytes.empty() && arrival_us - m_bytes.front().first > k_rate_window_us) {
        m_bytes.pop_front();
    }
}

void bandwidth_estimator_t::on_frame(int64_t arrival_us, int64_t capture_us) {
    if (!m_have_prev) {
        m_have_prev = true;
        m_prev_arrival_us = arrival_us;
        m_prev_capture_us = capture_us;
        return;
    }
    if (capture_us <= m_prev_capture_us) {
        return;
    }
    const double delta_ms =
        static_cast<double>((arrival_us - m_prev_arrival_us) - (capture_us - m_prev_capture_us)) / 1000.0;
    m_prev_arrival_us = arrival_us;
    m_prev_capture_us = capture_us;
    m_accumulated_ms += delta_ms;
    m_smoothed_ms = k_smoothing * m_smoothed_ms + (1 - k_smoothing) * m_accumulated_ms;
    m_window.push_back({arrival_us, m_smoothed_ms});
    if (m_window.size() > k_trend_window) {
        m_window.pop_front();
    }
    if (m_window.size() >= k_trend_window / 2) {
        // Наклон линейной регрессии задержки по времени прихода.
        double mean_x = 0;
        double mean_y = 0;
        for (const auto& s : m_window) {
            mean_x += static_cast<double>(s.m_arrival_us - m_window.front().m_arrival_us) / 1000.0;
            mean_y += s.m_delay_ms;
        }
        mean_x /= static_cast<double>(m_window.size());
        mean_y /= static_cast<double>(m_window.size());
        double num = 0;
        double den = 0;
        for (const auto& s : m_window) {
            const double x = static_cast<double>(s.m_arrival_us - m_window.front().m_arrival_us) / 1000.0 - mean_x;
            num += x * (s.m_delay_ms - mean_y);
            den += x * x;
        }
        const double slope = den > 0 ? num / den : 0;
        m_trend = slope * static_cast<double>(m_window.size()) * k_trend_gain;
    }
    detect(arrival_us);
}

void bandwidth_estimator_t::detect(int64_t now_us) {
    const double dt_ms = m_last_threshold_us > 0 ? std::min(100.0, static_cast<double>(now_us - m_last_threshold_us) / 1000.0) : 0;
    m_last_threshold_us = now_us;
    if (m_trend > m_threshold) {
        if (m_overuse_since_us == 0) {
            m_overuse_since_us = now_us;
        }
        m_usage = now_us - m_overuse_since_us >= k_overuse_time_us ? bandwidth_usage_t::overuse : bandwidth_usage_t::normal;
    } else if (m_trend < -m_threshold) {
        m_overuse_since_us = 0;
        m_usage = bandwidth_usage_t::underuse;
    } else {
        m_overuse_since_us = 0;
        m_usage = bandwidth_usage_t::normal;
    }
    // Адаптивный порог: быстро растёт при всплесках, медленно возвращается.
    const double abs_trend = std::abs(m_trend);
    if (abs_trend < m_threshold + 15) {
        const double k = abs_trend < m_threshold ? k_threshold_down : k_threshold_up;
        m_threshold += k * (abs_trend - m_threshold) * dt_ms;
        m_threshold = std::clamp(m_threshold, 6.0, 600.0);
    }
}

void bandwidth_estimator_t::on_loss(int64_t now_us, uint64_t expected, uint64_t lost) {
    (void)now_us;
    if (expected == 0) {
        return;
    }
    const double ratio = std::min(1.0, static_cast<double>(lost) / static_cast<double>(expected));
    m_loss = 0.5 * m_loss + 0.5 * ratio;
}

void bandwidth_estimator_t::update(int64_t now_us) {
    size_t bytes = 0;
    for (const auto& [time, size] : m_bytes) {
        if (now_us - time <= k_rate_window_us) {
            bytes += size;
        }
    }
    m_receive_rate = static_cast<int64_t>(static_cast<double>(bytes) * 8.0 * 1e6 / k_rate_window_us);
    const double dt = m_last_update_us > 0 ? std::min(1.0, static_cast<double>(now_us - m_last_update_us) / 1e6) : 0;
    m_last_update_us = now_us;

    double estimate = static_cast<double>(m_estimate);
    const bool recently_decreased = now_us - m_last_decrease_us < 300'000;
    if (m_usage == bandwidth_usage_t::overuse && !recently_decreased) {
        // Перегрузка: ниже фактической скорости приёма, иначе очередь в сети не рассосётся.
        const double base = m_receive_rate > 0 ? static_cast<double>(m_receive_rate) : estimate;
        estimate = std::min(estimate, base * m_config.m_decrease_factor);
        m_last_decrease_us = now_us;
    } else if (m_loss > 0.10 && !recently_decreased) {
        estimate *= 1.0 - 0.5 * m_loss;
        m_last_decrease_us = now_us;
    } else if (m_usage == bandwidth_usage_t::normal && m_loss < 0.02 && now_us - m_last_decrease_us > 1'000'000 &&
               static_cast<double>(m_receive_rate) >= 0.5 * estimate) {
        // Рост только при загруженном канале: иначе оценка растёт без проверки (статичный экран шлёт мало).
        estimate *= std::pow(1.0 + m_config.m_increase_per_second, dt);
    }
    m_estimate = std::clamp(static_cast<int64_t>(estimate), m_config.m_min_bps, m_config.m_max_bps);
}

latency_controller_t::decision_t latency_controller_t::update(int64_t now_us, double latency_ms, double rtt_ms,
                                                              double jitter_ms) {
    decision_t decision;
    if (m_started_us == 0) {
        m_started_us = now_us;
        m_min_window_us = now_us;
    }
    if (now_us - m_min_window_us >= 1'000'000) {
        m_min_ms[1] = m_min_ms[0];
        m_min_ms[0] = 1e9;
        m_min_window_us = now_us;
    }
    const double recent_min = std::min(m_min_ms[0], m_min_ms[1]);
    m_min_ms[0] = std::min(m_min_ms[0], latency_ms);
    // Остановка: ускоренный плеер выбрал всё, что было (задержка на минимуме), и встал.
    // Скачки сразу после запуска и после остановки — не в счёт (позиция плеера ещё неустойчива).
    const bool stalled = m_last_us != 0 && now_us - m_started_us >= m_config.m_warmup_us &&
                         now_us - m_last_us < 500'000 && m_speed > 1.0 &&
                         latency_ms - m_last_latency_ms > m_config.m_stall_jump_ms &&
                         m_last_latency_ms <= recent_min + m_config.m_stall_near_min_ms;
    if (stalled) {
        m_floor_ms = std::max(m_floor_ms, std::min(recent_min, m_last_latency_ms) + m_config.m_floor_margin_ms);
        m_floor_changed_us = now_us;
        m_started_us = now_us;
        m_speed = 1.0;
    } else if (m_floor_ms > 0 && now_us - m_floor_changed_us >= m_config.m_floor_decay_us) {
        m_floor_ms = std::max(0.0, m_floor_ms - m_config.m_floor_decay_ms);
        m_floor_changed_us = now_us;
    }
    m_last_latency_ms = latency_ms;
    m_last_us = now_us;
    // Цель: половина RTT (путь в одну сторону) + запас на джиттер + декодирование и вывод звука,
    // но не ниже найденной границы устройства вывода.
    const double target = std::clamp(std::max(rtt_ms / 2 + 2 * jitter_ms + 60, m_floor_ms), m_config.m_min_target_ms,
                                     m_config.m_max_target_ms);
    decision.m_target_ms = target;
    const double excess = latency_ms - target;
    if (excess > m_config.m_resync_ms) {
        if (m_behind_since_us == 0) {
            m_behind_since_us = now_us;
        }
        if (now_us - m_behind_since_us >= m_config.m_resync_after_us) {
            decision.m_resync = true;
            m_behind_since_us = 0;
        }
    } else {
        m_behind_since_us = 0;
    }
    if (excess > m_config.m_tolerance_ms) {
        m_speed = 1.0 + std::clamp(excess / 2000.0, 0.02, m_config.m_max_speedup);
    } else if (excess < m_config.m_tolerance_ms / 2) {
        m_speed = 1.0;
    }
    decision.m_speed = m_speed;
    return decision;
}

latency_controller_t::decision_t latency_controller_t::hold() {
    m_speed = 1.0;
    m_behind_since_us = 0;
    // Следующее измерение — как первое после паузы: иначе возврат к живой картинке сочли бы остановкой.
    m_last_us = 0;
    return {};
}

void latency_controller_t::reset() {
    // Граница устройства вывода сохраняется: она не зависит от потока.
    m_speed = 1.0;
    m_behind_since_us = 0;
    m_last_us = 0;
    m_started_us = 0;
    m_min_ms[0] = m_min_ms[1] = 1e9;
}

} // namespace ph::live
