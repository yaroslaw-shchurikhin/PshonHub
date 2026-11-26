#pragma once

#include "core/result.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace ph {

enum class image_format_t { png, jpeg, webp };

struct image_info_t {
    image_format_t m_format = image_format_t::png;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    bool m_animated = false; // APNG / анимированный WebP: пока показывается первый кадр
};

struct image_limits_t {
    size_t m_max_bytes = 10 * 1024 * 1024;
    uint32_t m_max_side = 8192;
    uint64_t m_max_pixels = 40'000'000;
};

// Определение формата по сигнатуре и размеров по заголовкам — без декодирования
// пикселей. Расширение файла и Content-Type не учитываются: доверяем только содержимому.
result_t<image_info_t> probe_image(std::span<const uint8_t> data);

// probe_image + проверка ограничений (размер файла, сторона, число пикселей).
result_t<image_info_t> validate_image(std::span<const uint8_t> data, const image_limits_t& limits);

const char* mime_type(image_format_t format);
const char* file_extension(image_format_t format);

inline std::span<const uint8_t> as_bytes(std::string_view data) {
    return {reinterpret_cast<const uint8_t*>(data.data()), data.size()};
}

} // namespace ph
