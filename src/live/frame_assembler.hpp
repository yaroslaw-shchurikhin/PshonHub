#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace ph::live {

struct assembler_config_t {
    int64_t m_max_wait_us = 200'000;   // дольше пакет не ждём: кадр теряется, нужен опорный
    int64_t m_reorder_grace_us = 5'000; // пакеты из-за смены пути могут прийти не по порядку
    int64_t m_min_nack_interval_us = 20'000;
    int m_max_nack_retries = 3;
    bool m_nack = true;
    size_t m_max_packets = 4096;
    size_t m_max_bytes = 8 * 1024 * 1024;
};

struct assembler_stats_t {
    uint64_t m_received = 0;
    uint64_t m_lost = 0;      // не восстановлено
    uint64_t m_recovered = 0; // пришло после запроса повтора
    uint64_t m_late = 0;      // пришло после решения о потере или повтор
    uint64_t m_frames = 0;
    uint64_t m_dropped_frames = 0;
};

// Сборка кадров из пакетов RTP: упорядочение, запросы повтора (NACK) пропущенных пакетов,
// отказ от кадра, если пакет не пришёл за m_max_wait_us. Кадр выдаётся целиком — неполный кадр
// декодер не получает; после потери запрашивается опорный кадр. Чистая логика: время внедряется,
// P — дескриптор пакета (в программе — сообщение libdatachannel).
template <typename P>
class frame_assembler_t {
public:
    explicit frame_assembler_t(assembler_config_t config = {}) : m_config(config) {}

    void push(uint16_t seq, uint32_t timestamp, bool marker, P packet, int64_t now_us, size_t bytes = sizeof(P)) {
        ++m_stats.m_received;
        const int64_t ext = unwrap(seq);
        if (!m_started) {
            m_started = true;
            m_next = ext;
            m_highest = ext - 1;
        }
        if (ext < m_next || m_buffer.contains(ext)) {
            ++m_stats.m_late;
            return;
        }
        if (m_overflow_ts) {
            if (timestamp == *m_overflow_ts) {
                m_next = ext + 1;
                m_highest = ext;
                if (marker) {
                    m_overflow_ts.reset();
                }
                return;
            }
            m_overflow_ts.reset();
            m_next = ext;
            m_highest = ext - 1;
        }
        const auto first_missing = std::max(m_highest + 1, m_next);
        const auto gap = static_cast<size_t>(std::max<int64_t>(0, ext - first_missing));
        const auto added_slots = gap + (m_missing.contains(ext) ? 0 : 1);
        if (added_slots > m_config.m_max_packets - retained_slots() ||
            bytes > m_config.m_max_bytes - retained_bytes()) {
            drop_current();
            m_buffer.clear();
            m_buffer_bytes = 0;
            m_missing.clear();
            m_next = ext + 1;
            m_highest = ext;
            m_skip_until_marker = false;
            if (!marker) {
                m_overflow_ts = timestamp;
            }
            return;
        }
        if (ext > m_highest) {
            for (int64_t s = first_missing; s < ext; ++s) {
                m_missing.emplace(s, missing_t{now_us, 0, 0});
            }
            m_highest = ext;
        }
        if (const auto it = m_missing.find(ext); it != m_missing.end()) {
            if (it->second.m_retries > 0) {
                ++m_stats.m_recovered;
            }
            m_missing.erase(it);
        }
        m_buffer_bytes += bytes;
        m_buffer.emplace(ext, entry_t{timestamp, marker, std::move(packet), bytes});
        drain();
        poll(now_us);
    }

    // Отказаться от пакетов, которые ждём слишком долго.
    void poll(int64_t now_us) {
        while (!m_missing.empty()) {
            const auto it = m_missing.find(m_next);
            if (it == m_missing.end()) {
                break;
            }
            const auto& miss = it->second;
            const bool expired = now_us - miss.m_first_us >= m_config.m_max_wait_us;
            if (!expired) {
                break;
            }
            give_up();
        }
    }

    // Номера пакетов, повтор которых пора запросить.
    std::vector<uint16_t> take_nacks(int64_t now_us, int64_t rtt_us) {
        std::vector<uint16_t> out;
        if (!m_config.m_nack) {
            return out;
        }
        const int64_t interval = std::max(m_config.m_min_nack_interval_us, rtt_us + rtt_us / 4);
        for (auto& [ext, miss] : m_missing) {
            if (miss.m_retries >= m_config.m_max_nack_retries) {
                continue;
            }
            const bool first = miss.m_retries == 0 && now_us - miss.m_first_us >= m_config.m_reorder_grace_us;
            const bool again = miss.m_retries > 0 && now_us - miss.m_last_nack_us >= interval;
            if (first || again) {
                ++miss.m_retries;
                miss.m_last_nack_us = now_us;
                out.push_back(static_cast<uint16_t>(ext & 0xFFFF));
                if (out.size() >= 256) {
                    break;
                }
            }
        }
        return out;
    }

    std::vector<std::vector<P>> take_frames() {
        m_ready_bytes = 0;
        m_ready_packets = 0;
        return std::exchange(m_frames, {});
    }
    bool take_keyframe_request() { return std::exchange(m_need_keyframe, false); }
    const assembler_stats_t& stats() const { return m_stats; }
    size_t retained_slots() const { return m_buffer.size() + m_missing.size() + m_current.size() + m_ready_packets; }
    size_t retained_bytes() const { return m_buffer_bytes + m_current_bytes + m_ready_bytes; }

    void reset() {
        m_started = false;
        m_have_last = false;
        m_buffer.clear();
        m_buffer_bytes = 0;
        m_missing.clear();
        m_current.clear();
        m_current_bytes = 0;
        take_frames();
        m_overflow_ts.reset();
        m_need_keyframe = false;
        m_skip_until_marker = false;
    }

private:
    struct entry_t {
        uint32_t m_timestamp = 0;
        bool m_marker = false;
        P m_packet;
        size_t m_bytes;
    };
    struct missing_t {
        int64_t m_first_us = 0;
        int64_t m_last_nack_us = 0;
        int m_retries = 0;
    };

    int64_t unwrap(uint16_t seq) {
        if (!m_have_last) {
            m_have_last = true;
            m_last_ext = seq;
            return m_last_ext;
        }
        const auto last16 = static_cast<uint16_t>(m_last_ext & 0xFFFF);
        const auto delta = static_cast<int16_t>(static_cast<uint16_t>(seq - last16));
        const int64_t ext = m_last_ext + delta;
        if (ext > m_last_ext) {
            m_last_ext = ext;
        }
        return ext;
    }

    void drain() {
        while (true) {
            const auto it = m_buffer.find(m_next);
            if (it == m_buffer.end()) {
                break;
            }
            entry_t entry = std::move(it->second);
            m_buffer.erase(it);
            m_buffer_bytes -= entry.m_bytes;
            ++m_next;
            if (!m_current.empty() && entry.m_timestamp != m_current_ts) {
                // Метка времени сменилась без маркера: конец кадра потерян раньше — кадр неполный.
                drop_current();
            }
            if (m_skip_until_marker) {
                if (entry.m_marker) {
                    m_skip_until_marker = false;
                }
                continue;
            }
            m_current_ts = entry.m_timestamp;
            m_current.push_back(std::move(entry.m_packet));
            m_current_bytes += entry.m_bytes;
            if (entry.m_marker) {
                m_ready_packets += m_current.size();
                m_ready_bytes += std::exchange(m_current_bytes, 0);
                m_frames.push_back(std::move(m_current));
                m_current.clear();
                ++m_stats.m_frames;
            }
        }
    }

    void drop_current() {
        if (!m_current.empty()) {
            m_current.clear();
            m_current_bytes = 0;
            ++m_stats.m_dropped_frames;
        }
        m_need_keyframe = true;
    }

    void give_up() {
        // Пропущено подряд — до первого пакета, который есть в буфере.
        int64_t gap = 0;
        while (m_missing.contains(m_next + gap)) {
            m_missing.erase(m_next + gap);
            ++gap;
        }
        if (gap == 0) {
            return;
        }
        m_stats.m_lost += static_cast<uint64_t>(gap);
        const auto next = m_buffer.find(m_next + gap);
        // Один потерянный пакет между незавершённым кадром и пакетом с другой меткой времени —
        // это маркер незавершённого кадра: следующий кадр начинается целым.
        const bool only_tail_lost = !m_current.empty() && gap == 1 && next != m_buffer.end() &&
                                    next->second.m_timestamp != m_current_ts;
        if (!m_current.empty()) {
            drop_current();
        } else {
            ++m_stats.m_dropped_frames;
        }
        m_need_keyframe = true;
        m_skip_until_marker = !only_tail_lost;
        m_next += gap;
        drain();
    }

    assembler_config_t m_config;
    assembler_stats_t m_stats;
    bool m_started = false;
    bool m_have_last = false;
    int64_t m_last_ext = 0;
    int64_t m_next = 0;
    int64_t m_highest = -1;
    std::map<int64_t, entry_t> m_buffer;
    std::map<int64_t, missing_t> m_missing;
    std::vector<P> m_current;
    uint32_t m_current_ts = 0;
    bool m_skip_until_marker = false;
    bool m_need_keyframe = false;
    std::vector<std::vector<P>> m_frames;
    std::optional<uint32_t> m_overflow_ts;
    size_t m_buffer_bytes = 0;
    size_t m_current_bytes = 0;
    size_t m_ready_bytes = 0;
    size_t m_ready_packets = 0;
};

} // namespace ph::live
