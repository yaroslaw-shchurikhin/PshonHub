#include "live/audio_encoder.hpp"

#include "core/log.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#include <cmath>
#include <cstring>
#include <format>

namespace ph::live {

namespace {

constexpr std::string_view k_log = "live";
constexpr int64_t k_reanchor_us = 40'000;

std::string av_error(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof(text));
    return text;
}

} // namespace

struct audio_encoder_t::impl_t {
    AVCodecContext* m_ctx = nullptr;
    SwrContext* m_swr = nullptr;
    AVAudioFifo* m_fifo = nullptr;
    AVFrame* m_frame = nullptr;
    AVPacket* m_packet = nullptr;
    int m_in_rate = 0;
    int m_in_channels = 0;
    int64_t m_fifo_start_us = -1; // время захвата первого отсчёта в очереди
    std::vector<float> m_resampled;

    ~impl_t() {
        avcodec_free_context(&m_ctx);
        swr_free(&m_swr);
        if (m_fifo) {
            av_audio_fifo_free(m_fifo);
        }
        av_frame_free(&m_frame);
        av_packet_free(&m_packet);
    }
};

audio_encoder_t::~audio_encoder_t() = default;

result_t<std::unique_ptr<audio_encoder_t>> audio_encoder_t::open(int bitrate) {
    const AVCodec* codec = avcodec_find_encoder_by_name("libopus");
    const bool native = codec == nullptr;
    if (native) {
        codec = avcodec_find_encoder(AV_CODEC_ID_OPUS);
    }
    if (!codec) {
        return make_error(errc_t::unsupported, "кодировщик Opus недоступен");
    }
    std::unique_ptr<audio_encoder_t> encoder(new audio_encoder_t());
    encoder->m_bitrate = bitrate;
    encoder->m_impl = std::make_unique<impl_t>();
    auto& impl = *encoder->m_impl;
    impl.m_ctx = avcodec_alloc_context3(codec);
    auto* ctx = impl.m_ctx;
    if (!ctx) {
        return make_error(errc_t::internal, "нет памяти для контекста Opus");
    }
    ctx->sample_rate = k_audio_rate;
    ctx->sample_fmt = native ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_FLT;
    av_channel_layout_default(&ctx->ch_layout, k_audio_channels);
    ctx->bit_rate = bitrate;
    ctx->time_base = AVRational{1, k_audio_rate};
    if (native) {
        ctx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    }
    AVDictionary* options = nullptr;
    // Ограниченный VBR: средний поток держится у заданного (без выбросов на тонах и тишине).
    if (av_dict_set(&options, "application", "lowdelay", 0) < 0 ||
        av_dict_set(&options, "frame_duration", "10", 0) < 0 ||
        (!native && av_dict_set(&options, "vbr", "constrained", 0) < 0)) {
        av_dict_free(&options);
        return make_error(errc_t::internal, "нет памяти для параметров Opus");
    }
    const int err = avcodec_open2(ctx, codec, &options);
    av_dict_free(&options);
    if (err < 0) {
        return make_error(errc_t::unsupported, "Opus: " + av_error(err));
    }
    impl.m_fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLT, k_audio_channels, k_audio_rate);
    impl.m_frame = av_frame_alloc();
    impl.m_packet = av_packet_alloc();
    if (!impl.m_fifo || !impl.m_frame || !impl.m_packet) {
        return make_error(errc_t::internal, "нет памяти для звука");
    }
    impl.m_frame->nb_samples = ctx->frame_size;
    impl.m_frame->format = ctx->sample_fmt;
    impl.m_frame->sample_rate = k_audio_rate;
    if (av_channel_layout_copy(&impl.m_frame->ch_layout, &ctx->ch_layout) < 0 ||
        av_frame_get_buffer(impl.m_frame, 0) < 0) {
        return make_error(errc_t::internal, "нет памяти для звука");
    }
    log::info(k_log, "audio encoder {} {} kbit/s, frame {} samples", codec->name, bitrate / 1000, ctx->frame_size);
    return encoder;
}

status_t audio_encoder_t::encode(const capture::audio_frame_t& frame, std::vector<encoded_audio_t>& out) {
    auto& impl = *m_impl;
    if (frame.m_channels <= 0 || frame.m_sample_rate <= 0 || frame.m_samples.empty()) {
        return {};
    }
    const int in_samples = static_cast<int>(frame.m_samples.size() / static_cast<size_t>(frame.m_channels));
    const float* samples = frame.m_samples.data();
    int count = in_samples;
    if (frame.m_sample_rate != k_audio_rate || frame.m_channels != k_audio_channels) {
        if (!impl.m_swr || impl.m_in_rate != frame.m_sample_rate || impl.m_in_channels != frame.m_channels) {
            swr_free(&impl.m_swr);
            AVChannelLayout in_layout{};
            AVChannelLayout out_layout{};
            av_channel_layout_default(&in_layout, frame.m_channels);
            av_channel_layout_default(&out_layout, k_audio_channels);
            if (swr_alloc_set_opts2(&impl.m_swr, &out_layout, AV_SAMPLE_FMT_FLT, k_audio_rate, &in_layout,
                                    AV_SAMPLE_FMT_FLT, frame.m_sample_rate, 0, nullptr) < 0 ||
                swr_init(impl.m_swr) < 0) {
                return make_error(errc_t::unsupported, "нет преобразования звука");
            }
            impl.m_in_rate = frame.m_sample_rate;
            impl.m_in_channels = frame.m_channels;
        }
        const int capacity = swr_get_out_samples(impl.m_swr, in_samples);
        impl.m_resampled.resize(static_cast<size_t>(capacity) * k_audio_channels);
        auto* out_ptr = reinterpret_cast<uint8_t*>(impl.m_resampled.data());
        const auto* in_ptr = reinterpret_cast<const uint8_t*>(samples);
        count = swr_convert(impl.m_swr, &out_ptr, capacity, &in_ptr, in_samples);
        if (count < 0) {
            return make_error(errc_t::internal, "ошибка преобразования звука");
        }
        samples = impl.m_resampled.data();
    }
    // Время очереди привязано к часам захвата: при расхождении больше k_reanchor_us
    // (потеря данных, сон системы) отсчёт начинается заново.
    const int queued = av_audio_fifo_size(impl.m_fifo);
    const int64_t expected_us = impl.m_fifo_start_us + static_cast<int64_t>(queued) * 1'000'000 / k_audio_rate;
    if (impl.m_fifo_start_us < 0 || std::llabs(expected_us - frame.m_capture_us) > k_reanchor_us) {
        impl.m_fifo_start_us = frame.m_capture_us - static_cast<int64_t>(queued) * 1'000'000 / k_audio_rate;
    }
    void* data = const_cast<float*>(samples);
    if (av_audio_fifo_write(impl.m_fifo, &data, count) < count) {
        return make_error(errc_t::internal, "очередь звука переполнена");
    }
    auto* ctx = impl.m_ctx;
    while (av_audio_fifo_size(impl.m_fifo) >= ctx->frame_size) {
        if (av_frame_make_writable(impl.m_frame) < 0) {
            return make_error(errc_t::internal, "кадр звука занят");
        }
        if (ctx->sample_fmt == AV_SAMPLE_FMT_FLTP) {
            std::vector<float> interleaved(static_cast<size_t>(ctx->frame_size) * k_audio_channels);
            void* tmp = interleaved.data();
            av_audio_fifo_read(impl.m_fifo, &tmp, ctx->frame_size);
            for (int c = 0; c < k_audio_channels; ++c) {
                auto* plane = reinterpret_cast<float*>(impl.m_frame->data[c]);
                for (int i = 0; i < ctx->frame_size; ++i) {
                    plane[i] = interleaved[static_cast<size_t>(i) * k_audio_channels + c];
                }
            }
        } else {
            void* dst = impl.m_frame->data[0];
            av_audio_fifo_read(impl.m_fifo, &dst, ctx->frame_size);
        }
        const int64_t capture_us = impl.m_fifo_start_us;
        impl.m_fifo_start_us += static_cast<int64_t>(ctx->frame_size) * 1'000'000 / k_audio_rate;
        impl.m_frame->pts = capture_us * k_audio_rate / 1'000'000;
        int err = avcodec_send_frame(ctx, impl.m_frame);
        if (err < 0) {
            return make_error(errc_t::internal, "Opus: " + av_error(err));
        }
        while ((err = avcodec_receive_packet(ctx, impl.m_packet)) >= 0) {
            auto bytes = std::make_shared<std::vector<std::byte>>(static_cast<size_t>(impl.m_packet->size));
            std::memcpy(bytes->data(), impl.m_packet->data, bytes->size());
            out.push_back({std::move(bytes), capture_us, ctx->frame_size});
            av_packet_unref(impl.m_packet);
        }
    }
    return {};
}

} // namespace ph::live
