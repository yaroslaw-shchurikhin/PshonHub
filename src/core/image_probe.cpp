#include "core/image_probe.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace ph {

namespace {

uint32_t be16(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 8) | p[1];
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint32_t le16(const uint8_t* p) {
    return p[0] | (static_cast<uint32_t>(p[1]) << 8);
}

uint32_t le24(const uint8_t* p) {
    return p[0] | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16);
}

uint32_t le32(const uint8_t* p) {
    return le24(p) | (static_cast<uint32_t>(p[3]) << 24);
}

bool starts_with(std::span<const uint8_t> d, std::initializer_list<uint8_t> sig) {
    return d.size() >= sig.size() && std::equal(sig.begin(), sig.end(), d.begin());
}

error_t bad(std::string_view what) {
    return make_error(errc_t::parse, std::format("повреждённое изображение: {}", what));
}

result_t<image_info_t> probe_png(std::span<const uint8_t> d) {
    // Сигнатура (8) + длина IHDR (4) + "IHDR" (4) + ширина (4) + высота (4).
    if (d.size() < 33 || be32(d.data() + 8) != 13 || !std::equal(d.begin() + 12, d.begin() + 16, "IHDR")) {
        return bad("PNG без IHDR");
    }
    image_info_t info{image_format_t::png, be32(d.data() + 16), be32(d.data() + 20), false};
    // Анимированный PNG объявляет чанк acTL до первого IDAT.
    size_t pos = 8;
    while (pos + 8 <= d.size()) {
        const uint32_t len = be32(d.data() + pos);
        const auto* type = d.data() + pos + 4;
        if (std::equal(type, type + 4, "acTL")) {
            info.m_animated = true;
            break;
        }
        if (std::equal(type, type + 4, "IDAT") || len > d.size()) {
            break;
        }
        pos += 12 + static_cast<size_t>(len);
    }
    return info;
}

result_t<image_info_t> probe_jpeg(std::span<const uint8_t> d) {
    size_t pos = 2;
    while (pos + 4 <= d.size()) {
        if (d[pos] != 0xFF) {
            return bad("JPEG: ожидался маркер");
        }
        const uint8_t marker = d[pos + 1];
        if (marker == 0xFF) { // заполнитель
            ++pos;
            continue;
        }
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            pos += 2;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) {
            break; // конец изображения или начало данных скана без SOF
        }
        const uint32_t len = be16(d.data() + pos + 2);
        if (len < 2 || pos + 2 + len > d.size()) {
            return bad("JPEG: сегмент выходит за пределы файла");
        }
        // SOF0..SOF15, кроме DHT (C4), JPG (C8), DAC (CC).
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            if (len < 7) {
                return bad("JPEG: короткий SOF");
            }
            return image_info_t{image_format_t::jpeg, be16(d.data() + pos + 7), be16(d.data() + pos + 5), false};
        }
        pos += 2 + len;
    }
    return bad("JPEG без SOF");
}

result_t<image_info_t> probe_webp(std::span<const uint8_t> d) {
    if (d.size() < 30) {
        return bad("WebP слишком короткий");
    }
    const auto* chunk = d.data() + 12;
    const auto* payload = chunk + 8;
    if (std::equal(chunk, chunk + 4, "VP8 ")) {
        // Кадр VP8: 3 байта тега, стартовый код 9D 01 2A, 14-битные размеры.
        if (payload[3] != 0x9D || payload[4] != 0x01 || payload[5] != 0x2A) {
            return bad("VP8 без стартового кода");
        }
        return image_info_t{image_format_t::webp, le16(payload + 6) & 0x3FFF, le16(payload + 8) & 0x3FFF, false};
    }
    if (std::equal(chunk, chunk + 4, "VP8L")) {
        if (payload[0] != 0x2F) {
            return bad("VP8L без сигнатуры");
        }
        const uint32_t bits = le32(payload + 1);
        return image_info_t{image_format_t::webp, (bits & 0x3FFF) + 1, ((bits >> 14) & 0x3FFF) + 1, false};
    }
    if (std::equal(chunk, chunk + 4, "VP8X")) {
        const bool animated = (payload[0] & 0x02) != 0;
        return image_info_t{image_format_t::webp, le24(payload + 4) + 1, le24(payload + 7) + 1, animated};
    }
    return bad("неизвестный чанк WebP");
}

} // namespace

result_t<image_info_t> probe_image(std::span<const uint8_t> d) {
    if (starts_with(d, {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A})) {
        return probe_png(d);
    }
    if (starts_with(d, {0xFF, 0xD8, 0xFF})) {
        return probe_jpeg(d);
    }
    if (d.size() >= 12 && starts_with(d, {'R', 'I', 'F', 'F'}) && std::equal(d.begin() + 8, d.begin() + 12, "WEBP")) {
        return probe_webp(d);
    }
    return make_error(errc_t::unsupported, "неподдерживаемый формат: нужен PNG, JPEG или WebP");
}

result_t<image_info_t> validate_image(std::span<const uint8_t> data, const image_limits_t& limits) {
    if (data.size() > limits.m_max_bytes) {
        return make_error(errc_t::limit_exceeded,
                          std::format("файл больше {} МБ", limits.m_max_bytes / (1024 * 1024)));
    }
    auto info = probe_image(data);
    if (!info) {
        return info;
    }
    if (info->m_width == 0 || info->m_height == 0) {
        return bad("нулевой размер");
    }
    if (info->m_width > limits.m_max_side || info->m_height > limits.m_max_side ||
        static_cast<uint64_t>(info->m_width) * info->m_height > limits.m_max_pixels) {
        return make_error(errc_t::limit_exceeded, std::format("разрешение {}×{} больше допустимого ({} px по стороне)",
                                                              info->m_width, info->m_height, limits.m_max_side));
    }
    return info;
}

const char* mime_type(image_format_t format) {
    switch (format) {
    case image_format_t::png: return "image/png";
    case image_format_t::jpeg: return "image/jpeg";
    case image_format_t::webp: return "image/webp";
    }
    return "application/octet-stream";
}

const char* file_extension(image_format_t format) {
    switch (format) {
    case image_format_t::png: return "png";
    case image_format_t::jpeg: return "jpg";
    case image_format_t::webp: return "webp";
    }
    return "bin";
}

} // namespace ph
