#pragma once

#include "core/result.hpp"
#include "live/codec.hpp"
#include "platform/capture/capture.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ph::live {

// Баланс между задержкой, качеством и нагрузкой (пресеты кодировщиков).
enum class quality_mode_t { low_latency, balanced, quality };

std::string_view to_string(quality_mode_t mode);
std::optional<quality_mode_t> parse_quality_mode(std::string_view text);

struct encoder_config_t {
    encoder_desc_t m_encoder;
    int m_width = 0;  // размер на выходе; 0 — как у кадров захвата
    int m_height = 0;
    double m_fps = 60;
    int64_t m_bitrate = 0;
    quality_mode_t m_mode = quality_mode_t::balanced;
    bool m_hdr = false; // 10 бит, BT.2020 PQ
};

struct encoded_frame_t {
    std::shared_ptr<const std::vector<std::byte>> m_data;
    int64_t m_capture_us = 0;
    bool m_key = false;
    int m_width = 0;
    int m_height = 0;
};

// Кодировщик видео поверх libavcodec: аппаратный (VideoToolbox, NVENC, AMF, Quick Sync, VA-API)
// или программный. Настроен на малую задержку: без B-кадров, заголовки в каждом опорном кадре,
// опорный кадр по запросу. Не потокобезопасен: вызывается из одного потока кодирования.
class video_encoder_t {
public:
    ~video_encoder_t();
    video_encoder_t(const video_encoder_t&) = delete;
    video_encoder_t& operator=(const video_encoder_t&) = delete;

    // Размер и формат первого кадра задают параметры кодировщика; кадр другого размера
    // требует нового кодировщика (см. accepts()).
    static result_t<std::unique_ptr<video_encoder_t>> open(const encoder_config_t& config,
                                                            const capture::video_frame_t& first);

    bool accepts(const capture::video_frame_t& frame) const;
    status_t encode(const capture::video_frame_t& frame, bool force_key, std::vector<encoded_frame_t>& out);
    // false — кодировщик не умеет менять битрейт на ходу, нужен перезапуск.
    bool set_bitrate(int64_t bitrate);

    const encoder_config_t& config() const { return m_config; }
    int width() const;
    int height() const;
    double last_encode_ms() const { return m_last_encode_ms; }

    // Постоянное качество с потолком (rc_max_rate = битрейт) или постоянный битрейт.
    bool capped_quality() const;

private:
    video_encoder_t() = default;
    static result_t<std::unique_ptr<video_encoder_t>> open_with(const encoder_config_t& config,
                                                                const capture::video_frame_t& first, bool capped);
    struct impl_t;
    std::unique_ptr<impl_t> m_impl;
    encoder_config_t m_config;
    double m_last_encode_ms = 0;
};

} // namespace ph::live
