#pragma once

#include <cstddef>
#include <cstdint>

namespace ph::capture {

struct wasapi_silence_t {
    int64_t m_capture_us;
    size_t m_frames;
};

inline wasapi_silence_t wasapi_silence(int64_t now_us, bool got_packet, int sample_rate, int64_t& timeline_us) {
    constexpr int64_t k_max_gap_us = 100'000;
    constexpr int64_t k_min_silence_us = 50'000;
    const auto gap = now_us - timeline_us;
    if (gap > k_max_gap_us) {
        timeline_us = now_us;
    } else if (!got_packet && gap >= k_min_silence_us) {
        const auto first_us = timeline_us;
        timeline_us = now_us;
        return {first_us, static_cast<size_t>(gap * sample_rate / 1'000'000)};
    }
    return {now_us, 0};
}

} // namespace ph::capture
