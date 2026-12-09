#include "sources/chat_common.hpp"

#include "core/strings.hpp"

#include <algorithm>
#include <array>

namespace ph::sources {

namespace {

int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

} // namespace

std::optional<uint32_t> parse_hex_color(std::string_view text) {
    text = str::trim(text);
    if (text.size() != 7 || text[0] != '#') {
        return std::nullopt;
    }
    uint32_t value = 0;
    for (size_t i = 1; i < 7; ++i) {
        const int d = hex_digit(text[i]);
        if (d < 0) {
            return std::nullopt;
        }
        value = (value << 4) | static_cast<uint32_t>(d);
    }
    return value;
}

std::string clean_chat_text(std::string_view text, size_t max_bytes) {
    std::string out;
    out.reserve(std::min(text.size(), max_bytes));
    bool pending_space = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!out.empty()) {
                pending_space = true;
            }
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            continue;
        }
        if (c == ' ') {
            if (!out.empty()) {
                pending_space = true;
            }
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        if (out.size() >= max_bytes && (c & 0xC0) != 0x80) {
            break;
        }
        out.push_back(static_cast<char>(c));
        if (out.size() >= max_bytes + 4) {
            break;
        }
    }
    std::string trimmed(str::trim(out));
    return str::truncate_utf8(trimmed, max_bytes);
}

int64_t chat_backoff_ms(int attempt) {
    static constexpr std::array<int64_t, 5> k_delays = {1000, 2000, 5000, 10000, 30000};
    if (attempt <= 0) {
        return k_delays.front();
    }
    const size_t idx = std::min(static_cast<size_t>(attempt), k_delays.size() - 1);
    return k_delays[idx];
}

std::string_view chat_user_agent() {
    return "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
           "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
}

} // namespace ph::sources
