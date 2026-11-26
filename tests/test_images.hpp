#pragma once

#if defined(PH_TEST_HAVE_WEBP)
#include <webp/encode.h>
#endif

#include <stb_image_write.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ph::test {

// Генерация тестовых изображений в памяти (градиент).
inline std::vector<uint8_t> gradient(int w, int h) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = px.data() + (static_cast<size_t>(y) * w + x) * 4;
            p[0] = static_cast<uint8_t>(x * 255 / std::max(1, w - 1));
            p[1] = static_cast<uint8_t>(y * 255 / std::max(1, h - 1));
            p[2] = 128;
            p[3] = 255;
        }
    }
    return px;
}

inline void append(void* ctx, void* data, int size) {
    static_cast<std::string*>(ctx)->append(static_cast<const char*>(data), static_cast<size_t>(size));
}

inline std::string make_png(int w, int h) {
    std::string out;
    const auto px = gradient(w, h);
    stbi_write_png_to_func(append, &out, w, h, 4, px.data(), w * 4);
    return out;
}

inline std::string make_jpeg(int w, int h) {
    std::string out;
    const auto px = gradient(w, h);
    stbi_write_jpg_to_func(append, &out, w, h, 4, px.data(), 90);
    return out;
}

#if defined(PH_TEST_HAVE_WEBP)
inline std::string make_webp(int w, int h, bool lossless) {
    const auto px = gradient(w, h);
    uint8_t* data = nullptr;
    const size_t size = lossless ? WebPEncodeLosslessRGBA(px.data(), w, h, w * 4, &data)
                                 : WebPEncodeRGBA(px.data(), w, h, w * 4, 80.0f, &data);
    std::string out(reinterpret_cast<const char*>(data), size);
    WebPFree(data);
    return out;
}
#endif

} // namespace ph::test
