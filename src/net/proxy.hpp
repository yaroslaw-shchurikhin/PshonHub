#pragma once

#include "core/strings.hpp"

#include <cstdint>
#include <format>
#include <optional>
#include <string>

namespace ph::net {

// Настройки SOCKS5-прокси. Разрешение имён выполняется на стороне прокси (аналог socks5h),
// чтобы DNS-запросы не утекали мимо него и работали при блокировках на уровне DNS.
struct socks_proxy_t {
    std::string m_host = "127.0.0.1";
    uint16_t m_port = 2080;
    std::string m_user;
    std::string m_password;

    // URL для внешних инструментов (yt-dlp понимает socks5h://).
    std::string url() const {
        std::string auth;
        if (!m_user.empty()) {
            auth = std::format("{}:{}@", m_user, m_password);
        }
        const bool ipv6 = m_host.find(':') != std::string::npos;
        return std::format("socks5h://{}{}{}{}:{}", auth, ipv6 ? "[" : "", m_host, ipv6 ? "]" : "", m_port);
    }

    static std::optional<socks_proxy_t> parse(std::string_view text) {
        std::string value(str::trim(text));
        if (value.find("://") == std::string::npos) {
            value = "socks5h://" + value;
        }
        const auto url = str::parse_url(value);
        if (!url || (url->m_scheme != "socks5" && url->m_scheme != "socks5h")) {
            return std::nullopt;
        }
        socks_proxy_t proxy;
        proxy.m_host = url->m_host;
        proxy.m_port = url->effective_port();
        proxy.m_user = url->m_user;
        proxy.m_password = url->m_password;
        return proxy;
    }

    bool operator==(const socks_proxy_t&) const = default;
};

} // namespace ph::net
