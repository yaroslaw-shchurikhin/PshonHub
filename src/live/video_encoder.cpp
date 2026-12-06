#include "live/video_encoder.hpp"

#include "core/log.hpp"
#include "core/time.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstring>
#include <format>
#include <thread>

namespace ph::live {

namespace {

constexpr std::string_view k_log = "live";

std::string av_error(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof(text));
    return text;
}

AVPixelFormat to_av(capture::pixel_format_t format) {
    switch (format) {
    case capture::pixel_format_t::bgra: return AV_PIX_FMT_BGRA;
    case capture::pixel_format_t::nv12: return AV_PIX_FMT_NV12;
    case capture::pixel_format_t::p010: return AV_PIX_FMT_P010LE;
    }
    return AV_PIX_FMT_NONE;
}

struct frame_deleter_t {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
struct packet_deleter_t {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
using frame_ptr_t = std::unique_ptr<AVFrame, frame_deleter_t>;
using packet_ptr_t = std::unique_ptr<AVPacket, packet_deleter_t>;

void release_hold(void* opaque, uint8_t* data) {
    (void)data;
    delete static_cast<std::shared_ptr<void>*>(opaque);
}

int software_threads() {
    const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
    // Программный кодировщик не занимает все ядра: игре или приложению на экране они нужнее.
    return static_cast<int>(std::max(2u, cores / 2));
}

void set_option(AVDictionary** options, const char* key, const std::string& value) {
    av_dict_set(options, key, value.c_str(), 0);
}

// SVT-AV1 до версии 3 принимает предельный битрейт только в режиме CRF, а у нас CBR (rc=2).
bool caps_max_rate(const std::string& encoder) {
    return encoder != "libsvtav1";
}

// Постоянное качество с потолком вместо постоянного битрейта: на неподвижной или малоподвижной
// картинке кодировщик не тратит весь канал, а на динамичной упирается в потолок — оценку канала
// зрителей. Не для всех:
// - VideoToolbox: режим качества несовместим с управлением скоростью для малой задержки (+12 мс), а в
//   режиме битрейта он и так не тратит лишнего на простой картинке (замерено);
// - SVT-AV1: потолок битрейта работает только с TPL, которого нет в режиме малой задержки;
// - Quick Sync: режим качества с потолком зависит от драйвера и lookahead.
bool supports_capped_quality(const std::string& name) {
    return name == "libx264" || name == "libx265" || name.ends_with("_nvenc") || name.ends_with("_amf") ||
           name.ends_with("_vaapi");
}

// Целевое качество по режиму: малая задержка, баланс, качество.
int pick(quality_mode_t mode, int latency, int balanced, int quality) {
    return mode == quality_mode_t::low_latency ? latency : (mode == quality_mode_t::quality ? quality : balanced);
}

void apply_rate(AVCodecContext* ctx, const encoder_config_t& config, bool capped, int64_t bitrate) {
    const auto& name = config.m_encoder.m_name;
    // Небольшой буфер скорости: кадры не копятся в сети, задержка остаётся малой.
    ctx->rc_buffer_size = static_cast<int>(std::min<int64_t>(bitrate / 2, INT32_MAX));
    if (!capped) {
        ctx->bit_rate = bitrate;
        ctx->rc_max_rate = caps_max_rate(name) ? bitrate : 0;
        return;
    }
    ctx->rc_max_rate = bitrate;
    if (name.ends_with("_vaapi")) {
        ctx->bit_rate = bitrate; // QVBR: качество + предельный битрейт
        ctx->global_quality = pick(config.m_mode, 27, 25, 23);
    } else if (name.ends_with("_amf")) {
        ctx->bit_rate = bitrate;
    } else {
        ctx->bit_rate = 0; // x264, x265, NVENC: CRF/CQ решает качество, потолок — rc_max_rate
    }
}

// Параметры малой задержки для каждого семейства кодировщиков.
void encoder_options(const encoder_config_t& config, bool capped, AVDictionary** options) {
    const auto& name = config.m_encoder.m_name;
    const auto mode = config.m_mode;
    const bool ten_bit = config.m_hdr;
    if (name.ends_with("_videotoolbox")) {
        set_option(options, "realtime", "1");
        set_option(options, "allow_sw", "0");
        set_option(options, "prio_speed", mode == quality_mode_t::quality ? "0" : "1");
        if (config.m_encoder.m_codec == video_codec_t::hevc) {
            set_option(options, "profile", ten_bit ? "main10" : "main");
        } else {
            set_option(options, "profile", "high");
        }
    } else if (name.ends_with("_nvenc")) {
        set_option(options, "preset", mode == quality_mode_t::quality ? "p5" : (mode == quality_mode_t::balanced ? "p4" : "p2"));
        set_option(options, "tune", mode == quality_mode_t::low_latency ? "ull" : "ll");
        if (capped) {
            set_option(options, "rc", "vbr");
            set_option(options, "cq", std::to_string(pick(mode, 27, 25, 23)));
        } else {
            set_option(options, "rc", "cbr");
        }
        set_option(options, "zerolatency", "1");
        set_option(options, "delay", "0");
        set_option(options, "forced-idr", "1");
        if (ten_bit && config.m_encoder.m_codec == video_codec_t::hevc) {
            set_option(options, "profile", "main10");
        }
    } else if (name.ends_with("_amf")) {
        set_option(options, "usage", mode == quality_mode_t::quality ? "lowlatency" : "ultralowlatency");
        if (capped) {
            set_option(options, "rc", "qvbr");
            set_option(options, "qvbr_quality_level", std::to_string(pick(mode, 21, 23, 26)));
        } else {
            set_option(options, "rc", "cbr");
        }
        set_option(options, "quality", mode == quality_mode_t::quality ? "quality" : (mode == quality_mode_t::balanced ? "balanced" : "speed"));
    } else if (name.ends_with("_qsv")) {
        set_option(options, "preset", mode == quality_mode_t::quality ? "medium" : (mode == quality_mode_t::balanced ? "faster" : "veryfast"));
        set_option(options, "async_depth", "1");
        set_option(options, "look_ahead", "0");
        set_option(options, "low_delay_brc", "1");
    } else if (name.ends_with("_vaapi")) {
        set_option(options, "rc_mode", capped ? "QVBR" : "CBR");
        set_option(options, "async_depth", "1");
    } else if (name == "libx264") {
        set_option(options, "preset", mode == quality_mode_t::quality ? "faster" : (mode == quality_mode_t::balanced ? "veryfast" : "superfast"));
        set_option(options, "tune", "zerolatency");
        set_option(options, "x264-params", "repeat-headers=1:sliced-threads=1:rc-lookahead=0:sync-lookahead=0");
        if (capped) {
            set_option(options, "crf", std::to_string(pick(mode, 25, 23, 21)));
        }
    } else if (name == "libx265") {
        set_option(options, "preset", mode == quality_mode_t::quality ? "superfast" : "ultrafast");
        set_option(options, "tune", "zerolatency");
        set_option(options, "x265-params", "repeat-headers=1:bframes=0:rc-lookahead=0:log-level=error");
        if (capped) {
            set_option(options, "crf", std::to_string(pick(mode, 29, 27, 25)));
        }
    } else if (name == "libsvtav1") {
        set_option(options, "preset", mode == quality_mode_t::quality ? "9" : (mode == quality_mode_t::balanced ? "10" : "12"));
        set_option(options, "svtav1-params",
                   std::format("pred-struct=1:rc=2:lp={}:keyint=-1:scd=0:enable-overlays=0", software_threads()));
    }
}

} // namespace

std::string_view to_string(quality_mode_t mode) {
    switch (mode) {
    case quality_mode_t::low_latency: return "latency";
    case quality_mode_t::balanced: return "balanced";
    case quality_mode_t::quality: return "quality";
    }
    return "balanced";
}

std::optional<quality_mode_t> parse_quality_mode(std::string_view text) {
    if (text == "latency") {
        return quality_mode_t::low_latency;
    }
    if (text == "balanced") {
        return quality_mode_t::balanced;
    }
    if (text == "quality") {
        return quality_mode_t::quality;
    }
    return std::nullopt;
}

struct video_encoder_t::impl_t {
    AVCodecContext* m_ctx = nullptr;
    AVBufferRef* m_hw_device = nullptr;
    AVBufferRef* m_hw_frames = nullptr;
    SwsContext* m_sws = nullptr;
    frame_ptr_t m_convert;  // кадр в формате кодировщика (памяти процесса)
    frame_ptr_t m_hw_frame; // кадр VA-API
    packet_ptr_t m_packet{av_packet_alloc()};
    AVPixelFormat m_sw_format = AV_PIX_FMT_NONE;
    capture::frame_storage_t m_storage = capture::frame_storage_t::cpu;
    capture::pixel_format_t m_source_format = capture::pixel_format_t::bgra;
    int m_source_width = 0;
    int m_source_height = 0;
    int64_t m_base_us = -1;
    int64_t m_last_pts = -1;
    bool m_passthrough = false; // кадры GPU идут в кодировщик без преобразования
    bool m_capped = false;      // постоянное качество с потолком (иначе постоянный битрейт)

    ~impl_t() {
        if (m_ctx) {
            // Завершение потока: часть кодировщиков (SVT-AV1) иначе сообщает об ошибке при закрытии.
            if (avcodec_send_frame(m_ctx, nullptr) == 0 && m_packet) {
                while (avcodec_receive_packet(m_ctx, m_packet.get()) == 0) {
                    av_packet_unref(m_packet.get());
                }
            }
            avcodec_free_context(&m_ctx);
        }
        av_buffer_unref(&m_hw_frames);
        av_buffer_unref(&m_hw_device);
        sws_freeContext(m_sws);
    }
};

video_encoder_t::~video_encoder_t() = default;

int video_encoder_t::width() const {
    return m_impl->m_ctx->width;
}

int video_encoder_t::height() const {
    return m_impl->m_ctx->height;
}

result_t<std::unique_ptr<video_encoder_t>> video_encoder_t::open(const encoder_config_t& config,
                                                                 const capture::video_frame_t& first) {
    if (supports_capped_quality(config.m_encoder.m_name)) {
        auto encoder = open_with(config, first, true);
        if (encoder) {
            return encoder;
        }
        // Драйвер или сборка не умеют режим качества (старые NVENC и AMF, VA-API без QVBR) —
        // постоянный битрейт работает везде.
        log::info(k_log, "encoder {}: capped quality unavailable ({}), using constant bitrate",
                  config.m_encoder.m_name, encoder.error().m_message);
    }
    return open_with(config, first, false);
}

result_t<std::unique_ptr<video_encoder_t>> video_encoder_t::open_with(const encoder_config_t& config,
                                                                      const capture::video_frame_t& first,
                                                                      bool capped) {
    const AVCodec* codec = avcodec_find_encoder_by_name(config.m_encoder.m_name.c_str());
    if (!codec) {
        return make_error(errc_t::unsupported, std::format("кодировщик {} недоступен", config.m_encoder.m_name));
    }
    std::unique_ptr<video_encoder_t> encoder(new video_encoder_t());
    encoder->m_config = config;
    encoder->m_impl = std::make_unique<impl_t>();
    auto& impl = *encoder->m_impl;
    impl.m_storage = first.m_storage;
    impl.m_source_format = first.m_format;
    impl.m_source_width = first.m_width;
    impl.m_source_height = first.m_height;

    // Размер чётный (4:2:0); пропорции источника сохраняются, увеличения нет.
    int width = config.m_width > 0 ? std::min(config.m_width, first.m_width) : first.m_width;
    int height = config.m_height > 0 ? std::min(config.m_height, first.m_height) : first.m_height;
    if (config.m_width > 0 && config.m_height > 0 && (config.m_width != first.m_width || config.m_height != first.m_height)) {
        const double scale = std::min(static_cast<double>(width) / first.m_width, static_cast<double>(height) / first.m_height);
        width = static_cast<int>(first.m_width * scale);
        height = static_cast<int>(first.m_height * scale);
    }
    width = std::max(2, width & ~1);
    height = std::max(2, height & ~1);

    const bool ten_bit = config.m_hdr && config.m_encoder.m_ten_bit;
    const bool hw_input = config.m_encoder.m_input == encoder_input_t::videotoolbox &&
                          first.m_storage == capture::frame_storage_t::cv_pixel_buffer && width == first.m_width &&
                          height == first.m_height;
    if (config.m_encoder.m_hardware) {
        impl.m_sw_format = ten_bit ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
    } else {
        impl.m_sw_format = ten_bit ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    impl.m_ctx = ctx;
    ctx->width = width;
    ctx->height = height;
    ctx->time_base = AVRational{1, 1'000'000};
    const double fps = config.m_fps > 0 ? config.m_fps : 60;
    ctx->framerate = av_d2q(fps, 100'000);
    ctx->gop_size = static_cast<int>(std::clamp(fps * 10, 30.0, 6000.0));
    ctx->max_b_frames = 0;
    impl.m_capped = capped;
    apply_rate(ctx, config, capped, config.m_bitrate);
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (!config.m_encoder.m_hardware) {
        ctx->thread_count = software_threads();
    }
    if (ten_bit) {
        ctx->color_primaries = AVCOL_PRI_BT2020;
        ctx->color_trc = AVCOL_TRC_SMPTE2084;
        ctx->colorspace = AVCOL_SPC_BT2020_NCL;
    } else {
        ctx->color_primaries = AVCOL_PRI_BT709;
        ctx->color_trc = AVCOL_TRC_BT709;
        ctx->colorspace = AVCOL_SPC_BT709;
    }
    ctx->color_range = AVCOL_RANGE_MPEG;

    if (hw_input && first.m_format != capture::pixel_format_t::bgra) {
        ctx->pix_fmt = AV_PIX_FMT_VIDEOTOOLBOX;
        ctx->sw_pix_fmt = to_av(first.m_format);
        impl.m_passthrough = true;
        if (first.m_full_range) {
            ctx->color_range = AVCOL_RANGE_JPEG;
        }
    } else if (config.m_encoder.m_input == encoder_input_t::vaapi) {
        int err = av_hwdevice_ctx_create(&impl.m_hw_device, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
        if (err < 0) {
            return make_error(errc_t::unsupported, "VA-API: " + av_error(err));
        }
        impl.m_hw_frames = av_hwframe_ctx_alloc(impl.m_hw_device);
        auto* frames = reinterpret_cast<AVHWFramesContext*>(impl.m_hw_frames->data);
        frames->format = AV_PIX_FMT_VAAPI;
        frames->sw_format = impl.m_sw_format;
        frames->width = width;
        frames->height = height;
        frames->initial_pool_size = 4;
        if ((err = av_hwframe_ctx_init(impl.m_hw_frames)) < 0) {
            return make_error(errc_t::unsupported, "VA-API: " + av_error(err));
        }
        ctx->pix_fmt = AV_PIX_FMT_VAAPI;
        ctx->hw_frames_ctx = av_buffer_ref(impl.m_hw_frames);
    } else {
        ctx->pix_fmt = impl.m_sw_format;
    }

    AVDictionary* options = nullptr;
    encoder_options(config, capped, &options);
    const int err = avcodec_open2(ctx, codec, &options);
    av_dict_free(&options);
    if (err < 0) {
        return make_error(errc_t::unsupported, std::format("{}: {}", config.m_encoder.m_name, av_error(err)));
    }
    log::info(k_log, "encoder {} {}x{} @{:.0f} fps, {} {} kbit/s{}", config.m_encoder.m_name, width, height, fps,
              capped ? "quality, cap" : "constant", config.m_bitrate / 1000, impl.m_passthrough ? ", zero-copy" : "");
    return encoder;
}

bool video_encoder_t::accepts(const capture::video_frame_t& frame) const {
    return frame.m_width == m_impl->m_source_width && frame.m_height == m_impl->m_source_height &&
           frame.m_storage == m_impl->m_storage && frame.m_format == m_impl->m_source_format;
}

bool video_encoder_t::capped_quality() const {
    return m_impl->m_capped;
}

bool video_encoder_t::set_bitrate(int64_t bitrate) {
    if (!m_config.m_encoder.m_dynamic_bitrate) {
        return false;
    }
    m_config.m_bitrate = bitrate;
    apply_rate(m_impl->m_ctx, m_config, m_impl->m_capped, bitrate);
    return true;
}

status_t video_encoder_t::encode(const capture::video_frame_t& frame, bool force_key, std::vector<encoded_frame_t>& out) {
    auto& impl = *m_impl;
    AVCodecContext* ctx = impl.m_ctx;
    const int64_t started = time::steady_us();
    if (impl.m_base_us < 0) {
        impl.m_base_us = frame.m_capture_us;
    }
    int64_t pts = frame.m_capture_us - impl.m_base_us;
    if (pts <= impl.m_last_pts) {
        pts = impl.m_last_pts + 1;
    }
    impl.m_last_pts = pts;

    frame_ptr_t input;
    if (impl.m_passthrough) {
        input.reset(av_frame_alloc());
        input->format = AV_PIX_FMT_VIDEOTOOLBOX;
        input->width = frame.m_width;
        input->height = frame.m_height;
        input->data[3] = static_cast<uint8_t*>(frame.m_native);
        input->buf[0] = av_buffer_create(nullptr, 0, release_hold, new std::shared_ptr<void>(frame.m_hold), 0);
    } else {
        capture::cpu_view_t view = frame.m_cpu;
        if (frame.m_storage != capture::frame_storage_t::cpu && (!frame.m_map_cpu || !frame.m_map_cpu(view))) {
            return make_error(errc_t::internal, "кадр недоступен в памяти процесса");
        }
        if (!impl.m_convert) {
            impl.m_convert.reset(av_frame_alloc());
            impl.m_convert->format = impl.m_sw_format;
            impl.m_convert->width = ctx->width;
            impl.m_convert->height = ctx->height;
            if (av_frame_get_buffer(impl.m_convert.get(), 32) < 0) {
                return make_error(errc_t::internal, "нет памяти для кадра");
            }
        }
        if (av_frame_make_writable(impl.m_convert.get()) < 0) {
            return make_error(errc_t::internal, "кадр кодировщика занят");
        }
        const AVPixelFormat source = to_av(view.m_format);
        impl.m_sws = sws_getCachedContext(impl.m_sws, frame.m_width, frame.m_height, source, ctx->width, ctx->height,
                                          impl.m_sw_format, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!impl.m_sws) {
            return make_error(errc_t::unsupported, "нет преобразования формата кадра");
        }
        const int* coefficients = sws_getCoefficients(m_config.m_hdr ? SWS_CS_BT2020 : SWS_CS_ITU709);
        sws_setColorspaceDetails(impl.m_sws, coefficients, frame.m_full_range ? 1 : 0, coefficients, 0, 0, 1 << 16, 1 << 16);
        const uint8_t* planes[4] = {view.m_planes[0], view.m_planes[1], nullptr, nullptr};
        const int strides[4] = {view.m_strides[0], view.m_strides[1], 0, 0};
        sws_scale(impl.m_sws, planes, strides, 0, frame.m_height, impl.m_convert->data, impl.m_convert->linesize);
        if (impl.m_hw_frames) {
            impl.m_hw_frame.reset(av_frame_alloc());
            if (av_hwframe_get_buffer(impl.m_hw_frames, impl.m_hw_frame.get(), 0) < 0 ||
                av_hwframe_transfer_data(impl.m_hw_frame.get(), impl.m_convert.get(), 0) < 0) {
                return make_error(errc_t::internal, "VA-API: не удалось передать кадр");
            }
            input = std::move(impl.m_hw_frame);
        } else {
            input.reset(av_frame_clone(impl.m_convert.get()));
        }
    }
    input->pts = pts;
    input->pict_type = force_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (force_key) {
        input->flags |= AV_FRAME_FLAG_KEY;
    }
    int err = avcodec_send_frame(ctx, input.get());
    if (err < 0 && err != AVERROR(EAGAIN)) {
        return make_error(errc_t::internal, std::format("{}: {}", m_config.m_encoder.m_name, av_error(err)));
    }
    while ((err = avcodec_receive_packet(ctx, impl.m_packet.get())) >= 0) {
        auto data = std::make_shared<std::vector<std::byte>>(static_cast<size_t>(impl.m_packet->size));
        std::memcpy(data->data(), impl.m_packet->data, data->size());
        encoded_frame_t encoded;
        encoded.m_data = std::move(data);
        encoded.m_capture_us = impl.m_packet->pts + impl.m_base_us;
        encoded.m_key = (impl.m_packet->flags & AV_PKT_FLAG_KEY) != 0;
        encoded.m_width = ctx->width;
        encoded.m_height = ctx->height;
        out.push_back(std::move(encoded));
        av_packet_unref(impl.m_packet.get());
    }
    if (err != AVERROR(EAGAIN) && err != AVERROR_EOF) {
        return make_error(errc_t::internal, std::format("{}: {}", m_config.m_encoder.m_name, av_error(err)));
    }
    m_last_encode_ms = static_cast<double>(time::steady_us() - started) / 1000.0;
    return {};
}

} // namespace ph::live
