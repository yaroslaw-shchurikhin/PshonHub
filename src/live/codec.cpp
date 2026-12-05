#include "live/codec.hpp"

#include "core/log.hpp"
#include "core/time.hpp"
#include "live/video_encoder.hpp"

extern "C" {
#include <libavutil/log.h>
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <cmath>

namespace ph::live {

namespace {

constexpr std::string_view k_log = "live";

struct candidate_t {
    const char* m_name;
    video_codec_t m_codec;
    const char* m_label;
    bool m_hardware;
    bool m_dynamic_bitrate;
    encoder_input_t m_input;
};

// Порядок — предпочтение при автоматическом выборе: аппаратные кодировщики первыми.
// Кодировщиков другой ОС в сборке FFmpeg нет — они просто не находятся.
constexpr candidate_t k_candidates[] = {
    {"hevc_videotoolbox", video_codec_t::hevc, "VideoToolbox", true, false, encoder_input_t::videotoolbox},
    {"h264_videotoolbox", video_codec_t::h264, "VideoToolbox", true, false, encoder_input_t::videotoolbox},
    {"av1_nvenc", video_codec_t::av1, "NVENC", true, true, encoder_input_t::cpu},
    {"hevc_nvenc", video_codec_t::hevc, "NVENC", true, true, encoder_input_t::cpu},
    {"h264_nvenc", video_codec_t::h264, "NVENC", true, true, encoder_input_t::cpu},
    {"av1_amf", video_codec_t::av1, "AMF", true, true, encoder_input_t::cpu},
    {"hevc_amf", video_codec_t::hevc, "AMF", true, true, encoder_input_t::cpu},
    {"h264_amf", video_codec_t::h264, "AMF", true, true, encoder_input_t::cpu},
    {"av1_qsv", video_codec_t::av1, "Quick Sync", true, true, encoder_input_t::cpu},
    {"hevc_qsv", video_codec_t::hevc, "Quick Sync", true, true, encoder_input_t::cpu},
    {"h264_qsv", video_codec_t::h264, "Quick Sync", true, true, encoder_input_t::cpu},
    {"av1_vaapi", video_codec_t::av1, "VA-API", true, false, encoder_input_t::vaapi},
    {"hevc_vaapi", video_codec_t::hevc, "VA-API", true, false, encoder_input_t::vaapi},
    {"h264_vaapi", video_codec_t::h264, "VA-API", true, false, encoder_input_t::vaapi},
    {"libsvtav1", video_codec_t::av1, "SVT-AV1 (процессор)", false, false, encoder_input_t::cpu},
    {"libx265", video_codec_t::hevc, "x265 (процессор)", false, false, encoder_input_t::cpu},
    {"libx264", video_codec_t::h264, "x264 (процессор)", false, true, encoder_input_t::cpu},
};

bool try_encoder(const encoder_desc_t& desc) {
    if (!avcodec_find_encoder_by_name(desc.m_name.c_str())) {
        return false;
    }
    constexpr int k_width = 320;
    constexpr int k_height = 240;
    auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(k_width) * k_height * 3 / 2, 128);
    capture::video_frame_t frame;
    frame.m_width = k_width;
    frame.m_height = k_height;
    frame.m_format = capture::pixel_format_t::nv12;
    frame.m_cpu.m_format = capture::pixel_format_t::nv12;
    frame.m_cpu.m_planes[0] = pixels->data();
    frame.m_cpu.m_planes[1] = pixels->data() + k_width * k_height;
    frame.m_cpu.m_strides[0] = k_width;
    frame.m_cpu.m_strides[1] = k_width;
    frame.m_hold = pixels;
    encoder_config_t config;
    config.m_encoder = desc;
    config.m_fps = 30;
    config.m_bitrate = 1'000'000;
    auto encoder = video_encoder_t::open(config, frame);
    if (!encoder) {
        log::debug(k_log, "encoder {} unavailable: {}", desc.m_name, encoder.error().m_message);
        return false;
    }
    std::vector<encoded_frame_t> out;
    // Первые пакеты кодировщик может отдать не сразу: несколько кадров подряд.
    for (int i = 0; i < 8 && out.empty(); ++i) {
        frame.m_capture_us = i * 33'333;
        if (!(*encoder)->encode(frame, i == 0, out)) {
            return false;
        }
    }
    return !out.empty();
}

} // namespace

std::string_view to_string(video_codec_t codec) {
    switch (codec) {
    case video_codec_t::h264: return "h264";
    case video_codec_t::hevc: return "hevc";
    case video_codec_t::av1: return "av1";
    }
    return "h264";
}

std::string_view display_name(video_codec_t codec) {
    switch (codec) {
    case video_codec_t::h264: return "H.264";
    case video_codec_t::hevc: return "HEVC";
    case video_codec_t::av1: return "AV1";
    }
    return "H.264";
}

std::optional<video_codec_t> parse_codec(std::string_view text) {
    for (const auto codec : k_all_codecs) {
        if (to_string(codec) == text) {
            return codec;
        }
    }
    return std::nullopt;
}

std::string_view to_string(codec_preference_t value) {
    switch (value) {
    case codec_preference_t::automatic: return "auto";
    case codec_preference_t::h264: return "h264";
    case codec_preference_t::hevc: return "hevc";
    case codec_preference_t::av1: return "av1";
    }
    return "auto";
}

std::optional<codec_preference_t> parse_codec_preference(std::string_view text) {
    if (text == "auto") {
        return codec_preference_t::automatic;
    }
    if (const auto codec = parse_codec(text)) {
        switch (*codec) {
        case video_codec_t::h264: return codec_preference_t::h264;
        case video_codec_t::hevc: return codec_preference_t::hevc;
        case video_codec_t::av1: return codec_preference_t::av1;
        }
    }
    return std::nullopt;
}

media_caps_t probe_media_caps(const capture::hw_decode_t& hw_decode, bool probe_encoders) {
    media_caps_t caps;
    caps.m_probed = probe_encoders;
    // Сообщения библиотек FFmpeg о пробных кадрах не нужны в журнале; ошибки остаются.
    av_log_set_level(AV_LOG_ERROR);
    const int64_t started = time::steady_ms();
    if (probe_encoders) {
        for (const auto& candidate : k_candidates) {
            encoder_desc_t desc;
            desc.m_codec = candidate.m_codec;
            desc.m_name = candidate.m_name;
            desc.m_label = candidate.m_label;
            desc.m_hardware = candidate.m_hardware;
            desc.m_ten_bit = candidate.m_codec != video_codec_t::h264;
            desc.m_dynamic_bitrate = candidate.m_dynamic_bitrate;
            desc.m_input = candidate.m_input;
            if (try_encoder(desc)) {
                caps.m_encoders.push_back(std::move(desc));
            }
        }
    }
    caps.m_opus = avcodec_find_encoder_by_name("libopus") != nullptr || avcodec_find_encoder(AV_CODEC_ID_OPUS) != nullptr;
    const auto add_decoder = [&](video_codec_t codec, bool hardware, bool software) {
        if (hardware || software) {
            caps.m_decoders.push_back({codec, hardware});
        }
    };
    add_decoder(video_codec_t::av1, hw_decode.m_av1, avcodec_find_decoder_by_name("libdav1d") != nullptr);
    add_decoder(video_codec_t::hevc, hw_decode.m_hevc, avcodec_find_decoder(AV_CODEC_ID_HEVC) != nullptr);
    add_decoder(video_codec_t::h264, hw_decode.m_h264, avcodec_find_decoder(AV_CODEC_ID_H264) != nullptr);
    std::string summary;
    for (const auto& e : caps.m_encoders) {
        summary += (summary.empty() ? "" : ", ") + e.m_name;
    }
    log::info(k_log, "media caps probed in {} ms: encoders [{}], hw decode h264={} hevc={} av1={}",
              time::steady_ms() - started, summary, hw_decode.m_h264, hw_decode.m_hevc, hw_decode.m_av1);
    return caps;
}

const decode_cap_t* find_decoder(const std::vector<decode_cap_t>& caps, video_codec_t codec) {
    const auto it = std::ranges::find_if(caps, [&](const auto& c) { return c.m_codec == codec; });
    return it == caps.end() ? nullptr : &*it;
}

std::optional<codec_choice_t> choose_codec(codec_preference_t preference, std::string_view encoder_name,
                                           bool allow_software, const std::vector<encoder_desc_t>& encoders,
                                           const std::vector<decode_cap_t>& viewer,
                                           const std::vector<video_codec_t>& running) {
    // Кодировщик для кодека: явно выбранный, иначе первый аппаратный, иначе программный.
    const auto encoder_for = [&](video_codec_t codec, bool hardware_only) -> const encoder_desc_t* {
        if (!encoder_name.empty()) {
            const auto it = std::ranges::find_if(encoders, [&](const auto& e) { return e.m_name == encoder_name; });
            if (it != encoders.end() && it->m_codec == codec) {
                return &*it;
            }
        }
        for (const auto& e : encoders) {
            if (e.m_codec == codec && e.m_hardware) {
                return &e;
            }
        }
        if (hardware_only || !allow_software) {
            return nullptr;
        }
        for (const auto& e : encoders) {
            if (e.m_codec == codec && !e.m_hardware) {
                return &e;
            }
        }
        return nullptr;
    };
    const auto decodes = [&](video_codec_t codec, bool hardware) {
        const auto* cap = find_decoder(viewer, codec);
        return cap && (!hardware || cap->m_hardware);
    };
    const auto make = [&](video_codec_t codec, const encoder_desc_t* encoder) {
        return codec_choice_t{codec, *encoder};
    };

    std::optional<video_codec_t> explicit_codec;
    switch (preference) {
    case codec_preference_t::automatic: break;
    case codec_preference_t::h264: explicit_codec = video_codec_t::h264; break;
    case codec_preference_t::hevc: explicit_codec = video_codec_t::hevc; break;
    case codec_preference_t::av1: explicit_codec = video_codec_t::av1; break;
    }
    if (!explicit_codec && !encoder_name.empty()) {
        // Выбран кодировщик — значит, выбран и его кодек.
        const auto it = std::ranges::find_if(encoders, [&](const auto& e) { return e.m_name == encoder_name; });
        if (it != encoders.end()) {
            explicit_codec = it->m_codec;
        }
    }
    if (explicit_codec && decodes(*explicit_codec, false)) {
        if (const auto* e = encoder_for(*explicit_codec, false)) {
            return make(*explicit_codec, e);
        }
    }
    for (const auto codec : running) {
        if (decodes(codec, true)) {
            if (const auto* e = encoder_for(codec, false)) {
                return make(codec, e);
            }
        }
    }
    for (const auto codec : k_all_codecs) {
        if (decodes(codec, true)) {
            if (const auto* e = encoder_for(codec, true)) {
                return make(codec, e);
            }
        }
    }
    for (const auto codec : running) {
        if (decodes(codec, false)) {
            if (const auto* e = encoder_for(codec, false)) {
                return make(codec, e);
            }
        }
    }
    if (decodes(video_codec_t::h264, false)) {
        if (const auto* e = encoder_for(video_codec_t::h264, false)) {
            return make(video_codec_t::h264, e);
        }
    }
    for (const auto codec : k_all_codecs) {
        if (decodes(codec, false)) {
            if (const auto* e = encoder_for(codec, false)) {
                return make(codec, e);
            }
        }
    }
    return std::nullopt;
}

int64_t auto_bitrate(video_codec_t codec, int width, int height, double fps, bool ten_bit) {
    double bits_per_pixel = 0.08;
    if (codec == video_codec_t::hevc) {
        bits_per_pixel = 0.055;
    } else if (codec == video_codec_t::av1) {
        bits_per_pixel = 0.045;
    }
    const double rate = std::max(fps, 1.0);
    // Соседние кадры экрана похожи: с ростом частоты битрейт растёт медленнее числа кадров.
    const double effective_fps = 30.0 * std::pow(rate / 30.0, 0.7);
    double bitrate = static_cast<double>(std::max(width, 16)) * std::max(height, 16) * bits_per_pixel * effective_fps;
    if (ten_bit) {
        bitrate *= 1.15;
    }
    return std::max<int64_t>(300'000, static_cast<int64_t>(bitrate));
}

} // namespace ph::live
