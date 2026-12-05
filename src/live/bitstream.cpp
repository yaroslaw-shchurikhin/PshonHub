#include "live/bitstream.hpp"

#include <cstdint>

namespace ph::live {

namespace {

// Обход единиц NAL Annex B: тип каждой передаётся в visit, true — остановиться.
template <typename F>
bool for_each_nal(std::span<const std::byte> data, F visit) {
    const size_t size = data.size();
    size_t i = 0;
    while (i + 3 <= size) {
        if (data[i] == std::byte{0} && data[i + 1] == std::byte{0} && data[i + 2] == std::byte{1}) {
            const size_t start = i + 3;
            if (start < size && visit(static_cast<uint8_t>(data[start]))) {
                return true;
            }
            i = start;
        } else {
            ++i;
        }
    }
    return false;
}

bool av1_keyframe(std::span<const std::byte> data) {
    size_t pos = 0;
    while (pos < data.size()) {
        const auto header = static_cast<uint8_t>(data[pos]);
        const int type = (header >> 3) & 0x0F;
        const bool extension = (header & 0x04) != 0;
        const bool has_size = (header & 0x02) != 0;
        if (type == 1) {
            return true; // OBU_SEQUENCE_HEADER
        }
        pos += 1 + (extension ? 1 : 0);
        if (!has_size) {
            return false;
        }
        uint64_t length = 0;
        for (int shift = 0; shift < 56 && pos < data.size(); shift += 7) {
            const auto byte = static_cast<uint8_t>(data[pos++]);
            length |= static_cast<uint64_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) {
                break;
            }
        }
        if (length > data.size() - pos) {
            return false;
        }
        pos += static_cast<size_t>(length);
    }
    return false;
}

} // namespace

bool is_keyframe(video_codec_t codec, std::span<const std::byte> data) {
    switch (codec) {
    case video_codec_t::h264:
        return for_each_nal(data, [](uint8_t header) { return (header & 0x1F) == 5; });
    case video_codec_t::hevc:
        return for_each_nal(data, [](uint8_t header) {
            const int type = (header >> 1) & 0x3F;
            return type >= 16 && type <= 21;
        });
    case video_codec_t::av1: return av1_keyframe(data);
    }
    return false;
}

} // namespace ph::live
