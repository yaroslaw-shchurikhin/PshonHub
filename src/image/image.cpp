#include "image/image.hpp"

#include <webp/decode.h>

#include <algorithm>
#include <cstring>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#include <stb_image.h>

namespace ph::image {

namespace {

void blur_line(const uint8_t* src, uint8_t* dst, int count, int stride, int radius) {
    // Скользящее окно шириной 2r+1 с повтором крайних пикселей.
    const int window = 2 * radius + 1;
    for (int c = 0; c < 4; ++c) {
        int sum = 0;
        for (int i = -radius; i <= radius; ++i) {
            sum += src[std::clamp(i, 0, count - 1) * stride + c];
        }
        for (int i = 0; i < count; ++i) {
            dst[i * stride + c] = static_cast<uint8_t>(sum / window);
            const int add = std::min(i + radius + 1, count - 1);
            const int remove = std::max(i - radius, 0);
            sum += src[add * stride + c] - src[remove * stride + c];
        }
    }
}

} // namespace

result_t<rgba_image_t> decode(std::span<const uint8_t> data, const image_limits_t& limits) {
    auto info = validate_image(data, limits);
    if (!info) {
        return info.error();
    }
    rgba_image_t out;
    if (info->m_format == image_format_t::webp) {
        int w = 0;
        int h = 0;
        uint8_t* pixels = WebPDecodeRGBA(data.data(), data.size(), &w, &h);
        if (!pixels) {
            return make_error(errc_t::parse, "не удалось декодировать WebP");
        }
        out.m_width = w;
        out.m_height = h;
        out.m_pixels.assign(pixels, pixels + static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
        WebPFree(pixels);
    } else {
        int w = 0;
        int h = 0;
        int channels = 0;
        stbi_uc* pixels = stbi_load_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &channels, 4);
        if (!pixels) {
            return make_error(errc_t::parse, std::string("не удалось декодировать изображение: ") + stbi_failure_reason());
        }
        out.m_width = w;
        out.m_height = h;
        out.m_pixels.assign(pixels, pixels + static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
        stbi_image_free(pixels);
    }
    // Декодер вернул не то, что обещали заголовки, — файл не принимаем.
    if (static_cast<uint32_t>(out.m_width) != info->m_width || static_cast<uint32_t>(out.m_height) != info->m_height) {
        return make_error(errc_t::parse, "размеры изображения не совпадают с заголовком");
    }
    return out;
}

rgba_image_t downscale(const rgba_image_t& source, int max_side) {
    const int longest = std::max(source.m_width, source.m_height);
    if (longest <= max_side || source.empty()) {
        return source;
    }
    const double scale = static_cast<double>(max_side) / longest;
    rgba_image_t out;
    out.m_width = std::max(1, static_cast<int>(source.m_width * scale + 0.5));
    out.m_height = std::max(1, static_cast<int>(source.m_height * scale + 0.5));
    out.m_pixels.resize(static_cast<size_t>(out.m_width) * out.m_height * 4);
    for (int y = 0; y < out.m_height; ++y) {
        const int y0 = y * source.m_height / out.m_height;
        const int y1 = std::max(y0 + 1, (y + 1) * source.m_height / out.m_height);
        for (int x = 0; x < out.m_width; ++x) {
            const int x0 = x * source.m_width / out.m_width;
            const int x1 = std::max(x0 + 1, (x + 1) * source.m_width / out.m_width);
            uint32_t acc[4] = {0, 0, 0, 0};
            for (int sy = y0; sy < y1; ++sy) {
                const uint8_t* row = source.m_pixels.data() + (static_cast<size_t>(sy) * source.m_width + x0) * 4;
                for (int sx = x0; sx < x1; ++sx, row += 4) {
                    acc[0] += row[0];
                    acc[1] += row[1];
                    acc[2] += row[2];
                    acc[3] += row[3];
                }
            }
            const uint32_t n = static_cast<uint32_t>((y1 - y0) * (x1 - x0));
            uint8_t* dst = out.m_pixels.data() + (static_cast<size_t>(y) * out.m_width + x) * 4;
            for (int c = 0; c < 4; ++c) {
                dst[c] = static_cast<uint8_t>(acc[c] / n);
            }
        }
    }
    return out;
}

void box_blur(rgba_image_t& image, int radius, int passes) {
    if (radius <= 0 || image.empty()) {
        return;
    }
    const int w = image.m_width;
    const int h = image.m_height;
    radius = std::min(radius, std::max(w, h));
    std::vector<uint8_t> temp(image.m_pixels.size());
    for (int pass = 0; pass < passes; ++pass) {
        for (int y = 0; y < h; ++y) {
            const size_t offset = static_cast<size_t>(y) * w * 4;
            blur_line(image.m_pixels.data() + offset, temp.data() + offset, w, 4, radius);
        }
        for (int x = 0; x < w; ++x) {
            blur_line(temp.data() + static_cast<size_t>(x) * 4, image.m_pixels.data() + static_cast<size_t>(x) * 4, h,
                      w * 4, radius);
        }
    }
}

} // namespace ph::image
