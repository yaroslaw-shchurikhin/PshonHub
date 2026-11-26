#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace ph {

// Авторитетное состояние воспроизведения комнаты в терминах серверного времени.
// Позиция в момент t: m_position + (t - m_reference_time) * m_rate, если не на паузе.
struct timeline_t {
    std::string m_item_id;
    bool m_paused = true;
    double m_position = 0.0;      // секунды в момент m_reference_time
    int64_t m_reference_time = 0; // серверное время, мс
    double m_rate = 1.0;

    double position_at(int64_t server_time_ms) const {
        if (m_paused) {
            return m_position;
        }
        // До опорного момента (запланированный старт) позиция стоит на месте.
        const int64_t elapsed = std::max<int64_t>(0, server_time_ms - m_reference_time);
        return m_position + static_cast<double>(elapsed) / 1000.0 * m_rate;
    }

    // Переводит шкалу к новому опорному моменту без изменения траектории.
    void rebase(int64_t server_time_ms) {
        m_position = position_at(server_time_ms);
        m_reference_time = server_time_ms;
    }

    bool operator==(const timeline_t&) const = default;
};

} // namespace ph
