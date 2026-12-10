#include "core/strings.hpp"

#include <charconv>
#include <cmath>
#include <format>

namespace ph::str {

bool is_valid_utf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        size_t extra = 0;
        uint32_t cp = 0;
        if (c < 0x80) {
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + extra >= s.size()) {
            return false;
        }
        for (size_t k = 1; k <= extra; ++k) {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        // Отсекаем overlong-кодировки, суррогаты и выход за пределы Unicode.
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

std::string truncate_utf8(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) {
        --end;
    }
    return std::string(s.substr(0, end));
}

namespace {

uint32_t lowercase_codepoint(uint32_t cp) {
    if ((cp >= 0x0041 && cp <= 0x005A) || (cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00DE)) {
        return cp + 0x20;
    }
    if ((cp >= 0x0100 && cp <= 0x012E && (cp & 1u) == 0) || (cp >= 0x0132 && cp <= 0x0136 && (cp & 1u) == 0) ||
        (cp >= 0x014A && cp <= 0x0176 && (cp & 1u) == 0) || (cp >= 0x0139 && cp <= 0x0147 && (cp & 1u) == 1) ||
        (cp >= 0x0179 && cp <= 0x017D && (cp & 1u) == 1)) {
        return cp + 1;
    }
    if (cp == 0x0178) {
        return 0x00FF;
    }
    if (cp >= 0x0400 && cp <= 0x040F) {
        return cp + 0x50;
    }
    if (cp >= 0x0410 && cp <= 0x042F) {
        return cp + 0x20;
    }
    if ((cp >= 0x0460 && cp <= 0x0480 && (cp & 1u) == 0) || (cp >= 0x048A && cp <= 0x04BE && (cp & 1u) == 0) ||
        (cp >= 0x04D0 && cp <= 0x04FE && (cp & 1u) == 0) || (cp >= 0x04C1 && cp <= 0x04CD && (cp & 1u) == 1)) {
        return cp + 1;
    }
    return cp;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

} // namespace

std::string to_lower_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(lowercase_codepoint(c)));
            ++i;
            continue;
        }
        size_t extra = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07;
        } else {
            out.push_back(s[i]);
            ++i;
            continue;
        }
        if (i + extra >= s.size()) {
            out.push_back(s[i]);
            ++i;
            continue;
        }
        bool valid = true;
        for (size_t k = 1; k <= extra; ++k) {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!valid || (extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.push_back(s[i]);
            ++i;
            continue;
        }
        append_utf8(out, lowercase_codepoint(cp));
        i += extra + 1;
    }
    return out;
}

std::string format_duration(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0) {
        seconds = 0;
    }
    const auto total = static_cast<int64_t>(seconds);
    const int64_t h = total / 3600;
    const int64_t m = (total / 60) % 60;
    const int64_t sec = total % 60;
    if (h > 0) {
        return std::format("{}:{:02}:{:02}", h, m, sec);
    }
    return std::format("{}:{:02}", m, sec);
}

namespace {

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

} // namespace

std::string percent_decode(std::string_view s, bool plus_as_space) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_value(s[i + 1]);
            const int lo = hex_value(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(plus_as_space && s[i] == '+' ? ' ' : s[i]);
    }
    return out;
}

uint16_t url_t::effective_port() const {
    if (m_port != 0) {
        return m_port;
    }
    if (m_scheme == "https" || m_scheme == "wss") {
        return 443;
    }
    if (m_scheme == "http" || m_scheme == "ws") {
        return 80;
    }
    if (m_scheme.starts_with("socks")) {
        return 1080;
    }
    return 0;
}

std::string url_t::host_port() const {
    const bool ipv6 = m_host.find(':') != std::string::npos;
    return std::format("{}{}{}:{}", ipv6 ? "[" : "", m_host, ipv6 ? "]" : "", effective_port());
}

std::optional<url_t> parse_url(std::string_view text) {
    text = trim(text);
    url_t url;
    const size_t scheme_end = text.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return std::nullopt;
    }
    url.m_scheme = to_lower(text.substr(0, scheme_end));
    std::string_view rest = text.substr(scheme_end + 3);
    const size_t path_start = rest.find_first_of("/?#");
    std::string_view authority = rest.substr(0, path_start);
    if (path_start != std::string_view::npos) {
        std::string_view target = rest.substr(path_start);
        if (const size_t hash = target.find('#'); hash != std::string_view::npos) {
            target = target.substr(0, hash);
        }
        url.m_target = target.starts_with('/') ? std::string(target) : "/" + std::string(target);
    } else {
        url.m_target = "/";
    }
    if (const size_t at = authority.rfind('@'); at != std::string_view::npos) {
        const std::string_view userinfo = authority.substr(0, at);
        authority = authority.substr(at + 1);
        const size_t colon = userinfo.find(':');
        url.m_user = percent_decode(userinfo.substr(0, colon));
        if (colon != std::string_view::npos) {
            url.m_password = percent_decode(userinfo.substr(colon + 1));
        }
    }
    std::string_view port_text;
    if (authority.starts_with('[')) {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        url.m_host = std::string(authority.substr(1, close - 1));
        const std::string_view after = authority.substr(close + 1);
        if (after.starts_with(':')) {
            port_text = after.substr(1);
        } else if (!after.empty()) {
            return std::nullopt;
        }
    } else {
        const size_t colon = authority.rfind(':');
        url.m_host = std::string(authority.substr(0, colon));
        if (colon != std::string_view::npos) {
            port_text = authority.substr(colon + 1);
        }
    }
    if (url.m_host.empty()) {
        return std::nullopt;
    }
    if (!port_text.empty()) {
        unsigned value = 0;
        const auto [ptr, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), value);
        if (ec != std::errc() || ptr != port_text.data() + port_text.size() || value == 0 || value > 65535) {
            return std::nullopt;
        }
        url.m_port = static_cast<uint16_t>(value);
    }
    return url;
}

std::optional<std::string> query_param(std::string_view target, std::string_view key) {
    const size_t q = target.find('?');
    if (q == std::string_view::npos) {
        return std::nullopt;
    }
    for (const std::string_view pair : split(target.substr(q + 1), '&')) {
        const size_t eq = pair.find('=');
        if (pair.substr(0, eq) == key) {
            return eq == std::string_view::npos ? std::string() : percent_decode(pair.substr(eq + 1), true);
        }
    }
    return std::nullopt;
}

std::string shorten_urls(std::string_view text) {
    std::string out;
    size_t at = 0;
    while (at < text.size()) {
        const size_t start = text.find("http", at);
        if (start == std::string_view::npos) {
            break;
        }
        const size_t scheme_end = text.find("://", start);
        if (scheme_end == std::string_view::npos || scheme_end - start > 5) {
            out += text.substr(at, start + 4 - at);
            at = start + 4;
            continue;
        }
        size_t end = text.find_first_of(" '\"\n", scheme_end);
        end = end == std::string_view::npos ? text.size() : end;
        out += text.substr(at, start - at);
        const auto url = parse_url(text.substr(start, end - start));
        out += url ? url->m_host : std::string("…");
        at = end;
    }
    out += text.substr(std::min(at, text.size()));
    return out;
}

} // namespace ph::str
