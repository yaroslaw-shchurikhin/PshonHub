#include "live/stream_muxer.hpp"

#include "live/audio_encoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstring>

namespace ph::live {

namespace {

constexpr int k_io_buffer = 64 * 1024;

int write_packet(void* opaque, const uint8_t* data, int size) {
    auto* pipe = static_cast<media::byte_pipe_t*>(opaque);
    return pipe->write(data, static_cast<size_t>(size)) ? size : AVERROR(EAGAIN);
}

AVCodecID codec_id(video_codec_t codec) {
    switch (codec) {
    case video_codec_t::h264: return AV_CODEC_ID_H264;
    case video_codec_t::hevc: return AV_CODEC_ID_HEVC;
    case video_codec_t::av1: return AV_CODEC_ID_AV1;
    }
    return AV_CODEC_ID_NONE;
}

} // namespace

struct stream_muxer_t::impl_t {
    std::shared_ptr<media::byte_pipe_t> m_pipe;
    AVFormatContext* m_format = nullptr;
    AVIOContext* m_io = nullptr;
    AVPacket* m_packet = nullptr;
    bool m_broken = false;
    int64_t m_last_pts[2] = {-1, -1};

    ~impl_t() {
        if (m_format) {
            avformat_free_context(m_format);
        }
        if (m_io) {
            av_freep(&m_io->buffer);
            avio_context_free(&m_io);
        }
        av_packet_free(&m_packet);
    }
};

stream_muxer_t::~stream_muxer_t() = default;

result_t<std::unique_ptr<stream_muxer_t>> stream_muxer_t::open(std::shared_ptr<media::byte_pipe_t> pipe,
                                                               std::optional<video_codec_t> video, int width,
                                                               int height, bool audio) {
    std::unique_ptr<stream_muxer_t> muxer(new stream_muxer_t());
    muxer->m_impl = std::make_unique<impl_t>();
    auto& impl = *muxer->m_impl;
    impl.m_pipe = std::move(pipe);
    if (avformat_alloc_output_context2(&impl.m_format, nullptr, "nut", nullptr) < 0 || !impl.m_format) {
        return make_error(errc_t::unsupported, "мультиплексор NUT недоступен");
    }
    auto* buffer = static_cast<uint8_t*>(av_malloc(k_io_buffer));
    if (!buffer) {
        return make_error(errc_t::internal, "нет памяти для буфера NUT");
    }
    impl.m_io = avio_alloc_context(buffer, k_io_buffer, 1, impl.m_pipe.get(), nullptr, write_packet, nullptr);
    if (!impl.m_io) {
        av_free(buffer);
        return make_error(errc_t::internal, "нет памяти для вывода NUT");
    }
    impl.m_packet = av_packet_alloc();
    if (!impl.m_packet) {
        return make_error(errc_t::internal, "нет памяти для пакета NUT");
    }
    impl.m_format->pb = impl.m_io;
    impl.m_format->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    if (video) {
        AVStream* stream = avformat_new_stream(impl.m_format, nullptr);
        if (!stream) {
            return make_error(errc_t::internal, "нет памяти для дорожки NUT");
        }
        stream->time_base = AVRational{1, 1'000'000};
        stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        stream->codecpar->codec_id = codec_id(*video);
        stream->codecpar->width = width;
        stream->codecpar->height = height;
        muxer->m_video_index = stream->index;
    }
    if (audio) {
        AVStream* stream = avformat_new_stream(impl.m_format, nullptr);
        if (!stream) {
            return make_error(errc_t::internal, "нет памяти для дорожки NUT");
        }
        stream->time_base = AVRational{1, 1'000'000};
        auto* par = stream->codecpar;
        par->codec_type = AVMEDIA_TYPE_AUDIO;
        par->codec_id = AV_CODEC_ID_OPUS;
        par->sample_rate = k_audio_rate;
        av_channel_layout_default(&par->ch_layout, k_audio_channels);
        // OpusHead (RFC 7845): версия 1, 2 канала, пропуск 312 отсчётов, 48 кГц, без усиления.
        static constexpr uint8_t k_head[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, 0x38, 0x01,
                                               0x80, 0xBB, 0, 0, 0, 0, 0};
        par->extradata = static_cast<uint8_t*>(av_mallocz(sizeof(k_head) + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!par->extradata) {
            return make_error(errc_t::internal, "нет памяти для заголовка Opus");
        }
        std::memcpy(par->extradata, k_head, sizeof(k_head));
        par->extradata_size = sizeof(k_head);
        muxer->m_audio_index = stream->index;
    }
    AVDictionary* options = nullptr;
    if (av_dict_set(&options, "write_index", "0", 0) < 0) {
        av_dict_free(&options);
        return make_error(errc_t::internal, "нет памяти для параметров NUT");
    }
    const int err = avformat_write_header(impl.m_format, &options);
    av_dict_free(&options);
    if (err < 0) {
        return make_error(errc_t::internal, "NUT: заголовок не записан");
    }
    avio_flush(impl.m_io);
    if (impl.m_io->error < 0) {
        return make_error(errc_t::internal, "NUT: заголовок не записан");
    }
    return muxer;
}

bool stream_muxer_t::write(int index, std::span<const std::byte> data, int64_t pts_us, bool key) {
    auto& impl = *m_impl;
    if (impl.m_broken || index < 0 || pts_us < 0) {
        return !impl.m_broken;
    }
    const int slot = index == m_video_index ? 0 : 1;
    const AVRational us{1, 1'000'000};
    const int64_t pts = std::max(av_rescale_q(pts_us, us, impl.m_format->streams[index]->time_base),
                                 impl.m_last_pts[slot] + 1);
    impl.m_last_pts[slot] = pts;
    if (av_new_packet(impl.m_packet, static_cast<int>(data.size())) < 0) {
        return false;
    }
    std::memcpy(impl.m_packet->data, data.data(), data.size());
    impl.m_packet->stream_index = index;
    impl.m_packet->pts = pts;
    impl.m_packet->dts = impl.m_packet->pts;
    if (key) {
        impl.m_packet->flags |= AV_PKT_FLAG_KEY;
    }
    // Без перемежения: пакет уходит плееру сразу, порядок между дорожками плеер восстановит сам.
    const int err = av_write_frame(impl.m_format, impl.m_packet);
    av_packet_unref(impl.m_packet);
    if (err >= 0) {
        avio_flush(impl.m_io);
    }
    if (err < 0 || impl.m_io->error < 0) {
        impl.m_broken = true;
        return false;
    }
    return true;
}

bool stream_muxer_t::write_video(std::span<const std::byte> data, int64_t pts_us, bool key) {
    return write(m_video_index, data, pts_us, key);
}

bool stream_muxer_t::write_audio(std::span<const std::byte> data, int64_t pts_us) {
    return write(m_audio_index, data, pts_us, true);
}

} // namespace ph::live
