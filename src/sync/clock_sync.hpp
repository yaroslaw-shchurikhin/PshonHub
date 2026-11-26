#pragma once

#include <cstdint>
#include <deque>
#include <optional>

namespace ph::sync {

// Оценка смещения часов клиента относительно сервера по обмену ping/pong.
//   offset = server_time - (t_send + t_recv) / 2
// Используется фильтр NTP: из окна последних замеров берётся замер с минимальным RTT —
// у него минимальная асимметрия задержки и, следовательно, ошибка смещения.
class clock_sync_t {
public:
    struct sample_t {
        int64_t m_rtt_us = 0;
        int64_t m_offset_us = 0;
        int64_t m_local_time_us = 0;
    };

    explicit clock_sync_t(size_t window = 16) : m_window(window) {}

    void add_sample(int64_t local_send_us, int64_t server_us, int64_t local_recv_us);

    bool synced() const noexcept { return m_offset_us.has_value(); }
    size_t sample_count() const noexcept { return m_samples.size(); }

    int64_t offset_us() const noexcept { return m_offset_us.value_or(0); }
    int64_t rtt_us() const noexcept { return m_smoothed_rtt_us; }
    int64_t min_rtt_us() const noexcept { return m_min_rtt_us; }
    int64_t jitter_us() const noexcept { return m_jitter_us; }

    int64_t to_server_us(int64_t local_us) const noexcept { return local_us + offset_us(); }
    int64_t to_server_ms(int64_t local_us) const noexcept { return to_server_us(local_us) / 1000; }

    void reset();

private:
    size_t m_window;
    std::deque<sample_t> m_samples;
    std::optional<int64_t> m_offset_us;
    int64_t m_smoothed_rtt_us = 0;
    int64_t m_min_rtt_us = 0;
    int64_t m_jitter_us = 0;
};

} // namespace ph::sync
