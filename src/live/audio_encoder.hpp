#pragma once

#include "core/result.hpp"
#include "platform/capture/capture.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ph::live {

inline constexpr int k_audio_rate = 48000;
inline constexpr int k_audio_channels = 2;

struct encoded_audio_t {
    std::shared_ptr<const std::vector<std::byte>> m_data;
    int64_t m_capture_us = 0;
    int m_samples = 0;
};

// Opus, 48 кГц, стерео, кадры по 10 мс (малая задержка). Принимает звук захвата любой частоты
// и числа каналов. Метки времени следуют за числом отсчётов и подстраиваются под часы захвата,
// чтобы расхождение звука и видео не накапливалось.
class audio_encoder_t {
public:
    ~audio_encoder_t();
    audio_encoder_t(const audio_encoder_t&) = delete;
    audio_encoder_t& operator=(const audio_encoder_t&) = delete;

    static result_t<std::unique_ptr<audio_encoder_t>> open(int bitrate);
    status_t encode(const capture::audio_frame_t& frame, std::vector<encoded_audio_t>& out);
    int bitrate() const { return m_bitrate; }

private:
    audio_encoder_t() = default;
    struct impl_t;
    std::unique_ptr<impl_t> m_impl;
    int m_bitrate = 0;
};

} // namespace ph::live
