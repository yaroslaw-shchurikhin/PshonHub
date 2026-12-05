#pragma once

#include "platform/capture/capture.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::live {

enum class video_codec_t { h264, hevc, av1 };

inline constexpr video_codec_t k_all_codecs[] = {video_codec_t::av1, video_codec_t::hevc, video_codec_t::h264};

std::string_view to_string(video_codec_t codec);
std::string_view display_name(video_codec_t codec);
std::optional<video_codec_t> parse_codec(std::string_view text);

// Как кодировщик принимает кадры: из памяти процесса или напрямую объектами GPU.
enum class encoder_input_t { cpu, videotoolbox, vaapi };

struct encoder_desc_t {
    video_codec_t m_codec = video_codec_t::h264;
    std::string m_name;  // имя кодировщика FFmpeg: "hevc_videotoolbox", "libx264"
    std::string m_label; // для интерфейса: "VideoToolbox", "NVENC", "x264 (процессор)"
    bool m_hardware = false;
    bool m_ten_bit = false;
    bool m_dynamic_bitrate = false; // битрейт меняется без перезапуска кодировщика
    encoder_input_t m_input = encoder_input_t::cpu;
    bool operator==(const encoder_desc_t&) const = default;
};

struct decode_cap_t {
    video_codec_t m_codec = video_codec_t::h264;
    bool m_hardware = false;
    bool operator==(const decode_cap_t&) const = default;
};

struct media_caps_t {
    std::vector<encoder_desc_t> m_encoders; // в порядке предпочтения: аппаратные первыми
    std::vector<decode_cap_t> m_decoders;
    bool m_opus = false;
    bool m_probed = false;
};

// Проверка возможностей кодирования во время работы: каждый кодировщик открывается и кодирует
// пробный кадр (наличие аппаратного декодера не означает наличия кодировщика). Блокирует:
// вызывать из рабочего потока.
media_caps_t probe_media_caps(const capture::hw_decode_t& hw_decode, bool probe_encoders);

const decode_cap_t* find_decoder(const std::vector<decode_cap_t>& caps, video_codec_t codec);

enum class codec_preference_t { automatic, h264, hevc, av1 };
std::string_view to_string(codec_preference_t value);
std::optional<codec_preference_t> parse_codec_preference(std::string_view text);

struct codec_choice_t {
    video_codec_t m_codec = video_codec_t::h264;
    encoder_desc_t m_encoder;
};

// Выбор кодека для нового зрителя. Предпочтения: уже работающий кодировщик, который зритель
// декодирует аппаратно (кадры переиспользуются), затем AV1 → HEVC → H.264 при аппаратном
// кодировании у отправителя и аппаратном декодировании у зрителя, иначе H.264. Явно выбранный
// кодек, который зритель не декодирует, заменяется автоматическим выбором.
// encoder_name — явно выбранный кодировщик (пусто — автоматически); allow_software — можно ли
// кодировать процессором, если аппаратного кодировщика для кодека нет.
std::optional<codec_choice_t> choose_codec(codec_preference_t preference, std::string_view encoder_name,
                                           bool allow_software, const std::vector<encoder_desc_t>& encoders,
                                           const std::vector<decode_cap_t>& viewer,
                                           const std::vector<video_codec_t>& running);

// Битрейт по умолчанию для размера и частоты кадров, бит/с (содержимое экрана, малая задержка).
int64_t auto_bitrate(video_codec_t codec, int width, int height, double fps, bool ten_bit);

} // namespace ph::live
