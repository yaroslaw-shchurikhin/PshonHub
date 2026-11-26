#pragma once

#include "core/image_probe.hpp"
#include "core/result.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace ph::image {

struct rgba_image_t {
    int m_width = 0;
    int m_height = 0;
    std::vector<uint8_t> m_pixels; // RGBA8, строки сверху вниз

    bool empty() const { return m_pixels.empty(); }
};

// Декодирование PNG, JPEG, WebP. Сначала формат и размеры проверяются по заголовкам
// (validate_image), поэтому «бомба» с огромным разрешением отсекается до выделения памяти.
// Анимированные изображения декодируются как первый кадр.
result_t<rgba_image_t> decode(std::span<const uint8_t> data, const image_limits_t& limits);

// Уменьшение усреднением по площади так, чтобы большая сторона была не больше max_side.
rgba_image_t downscale(const rgba_image_t& source, int max_side);

// Размытие, близкое к гауссову: несколько проходов раздельного box-фильтра.
void box_blur(rgba_image_t& image, int radius, int passes = 3);

} // namespace ph::image
