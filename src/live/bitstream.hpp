#pragma once

#include "live/codec.hpp"

#include <cstddef>
#include <span>

namespace ph::live {

// Опорный ли кадр (с него можно начать декодирование): IDR для H.264, IRAP для HEVC,
// заголовок последовательности для AV1 (кодировщики добавляют его к опорным кадрам).
// Данные H.264/HEVC — в формате Annex B, AV1 — OBU с полями размера (low overhead).
bool is_keyframe(video_codec_t codec, std::span<const std::byte> data);

} // namespace ph::live
