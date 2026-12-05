#pragma once

#include "core/result.hpp"
#include "live/codec.hpp"
#include "media/byte_pipe.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace ph::live {

// Упаковка принятых кадров в поток NUT для плеера (FFmpeg читает его без анализа и задержки,
// в NUT помещаются H.264, HEVC, AV1 и Opus). Метки времени — микросекунды от начала потока.
class stream_muxer_t {
public:
    ~stream_muxer_t();
    stream_muxer_t(const stream_muxer_t&) = delete;
    stream_muxer_t& operator=(const stream_muxer_t&) = delete;

    static result_t<std::unique_ptr<stream_muxer_t>> open(std::shared_ptr<media::byte_pipe_t> pipe,
                                                          std::optional<video_codec_t> video, int width, int height,
                                                          bool audio);

    // false — поток сломан (плеер не читает, переполнение): нужен новый поток.
    bool write_video(std::span<const std::byte> data, int64_t pts_us, bool key);
    bool write_audio(std::span<const std::byte> data, int64_t pts_us);
    bool has_video() const { return m_video_index >= 0; }
    bool has_audio() const { return m_audio_index >= 0; }

private:
    stream_muxer_t() = default;
    bool write(int index, std::span<const std::byte> data, int64_t pts_us, bool key);

    struct impl_t;
    std::unique_ptr<impl_t> m_impl;
    int m_video_index = -1;
    int m_audio_index = -1;
};

} // namespace ph::live
