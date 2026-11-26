#include "sync/clock_sync.hpp"

#include <algorithm>
#include <cstdlib>

namespace ph::sync {

namespace {

// Изменения смещения меньше порога сглаживаются, чтобы ожидаемая позиция не «дрожала».
constexpr int64_t k_smoothing_threshold_us = 20'000;
constexpr double k_smoothing_alpha = 0.25;

} // namespace

void clock_sync_t::add_sample(int64_t local_send_us, int64_t server_us, int64_t local_recv_us) {
    if (local_recv_us < local_send_us) {
        return;
    }
    sample_t sample;
    sample.m_rtt_us = local_recv_us - local_send_us;
    sample.m_offset_us = server_us - (local_send_us + local_recv_us) / 2;
    sample.m_local_time_us = local_recv_us;

    m_samples.push_back(sample);
    while (m_samples.size() > m_window) {
        m_samples.pop_front();
    }

    if (m_smoothed_rtt_us == 0) {
        m_smoothed_rtt_us = sample.m_rtt_us;
    } else {
        // Как в TCP (RFC 6298): SRTT и отклонение RTT.
        const int64_t deviation = std::abs(sample.m_rtt_us - m_smoothed_rtt_us);
        m_jitter_us = (3 * m_jitter_us + deviation) / 4;
        m_smoothed_rtt_us = (7 * m_smoothed_rtt_us + sample.m_rtt_us) / 8;
    }

    const auto best = std::ranges::min_element(m_samples, {}, &sample_t::m_rtt_us);
    m_min_rtt_us = best->m_rtt_us;
    const int64_t estimate = best->m_offset_us;

    if (!m_offset_us || std::abs(estimate - *m_offset_us) > k_smoothing_threshold_us) {
        m_offset_us = estimate;
    } else {
        const double blended = static_cast<double>(*m_offset_us) +
                               k_smoothing_alpha * static_cast<double>(estimate - *m_offset_us);
        m_offset_us = static_cast<int64_t>(blended);
    }
}

void clock_sync_t::reset() {
    m_samples.clear();
    m_offset_us.reset();
    m_smoothed_rtt_us = 0;
    m_min_rtt_us = 0;
    m_jitter_us = 0;
}

} // namespace ph::sync
