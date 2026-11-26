#include "net/address_policy.hpp"

#include <algorithm>
#include <array>
#include <cstdint>

namespace ph::net {

namespace {

bool public_v4(const boost::asio::ip::address_v4& v4) {
    const uint32_t a = v4.to_uint();
    struct range_t {
        uint32_t m_net;
        int m_bits;
    };
    static constexpr std::array<range_t, 16> k_blocked = {{
        {0x00000000, 8},  // 0.0.0.0/8 «эта сеть»
        {0x0A000000, 8},  // 10.0.0.0/8
        {0x64400000, 10}, // 100.64.0.0/10 CGNAT
        {0x7F000000, 8},  // 127.0.0.0/8 loopback
        {0xA9FE0000, 16}, // 169.254.0.0/16 link-local, метаданные облаков
        {0xAC100000, 12}, // 172.16.0.0/12
        {0xC0000000, 24}, // 192.0.0.0/24 IETF
        {0xC0000200, 24}, // 192.0.2.0/24 TEST-NET-1
        {0xC0586300, 24}, // 192.88.99.0/24 6to4 relay
        {0xC0A80000, 16}, // 192.168.0.0/16
        {0xC6120000, 15}, // 198.18.0.0/15 тестирование
        {0xC6336400, 24}, // 198.51.100.0/24 TEST-NET-2
        {0xCB007100, 24}, // 203.0.113.0/24 TEST-NET-3
        {0xE0000000, 4},  // 224.0.0.0/4 multicast
        {0xF0000000, 4},  // 240.0.0.0/4 зарезервировано
        {0xFFFFFFFF, 32}, // broadcast
    }};
    for (const auto& r : k_blocked) {
        const uint32_t mask = r.m_bits == 0 ? 0 : ~uint32_t{0} << (32 - r.m_bits);
        if ((a & mask) == (r.m_net & mask)) {
            return false;
        }
    }
    return true;
}

} // namespace

bool is_public_address(const boost::asio::ip::address& address) {
    if (address.is_v4()) {
        return public_v4(address.to_v4());
    }
    const auto v6 = address.to_v6();
    if (v6.is_v4_mapped()) {
        return public_v4(boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, v6));
    }
    if (v6.is_loopback() || v6.is_unspecified() || v6.is_link_local() || v6.is_site_local() || v6.is_multicast()) {
        return false;
    }
    const auto b = v6.to_bytes();
    if ((b[0] & 0xFE) == 0xFC) { // fc00::/7 unique local
        return false;
    }
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0D && b[3] == 0xB8) { // 2001:db8::/32 документация
        return false;
    }
    // 64:ff9b::/96 NAT64 — проверяем встроенный IPv4; ::/96 (устаревший IPv4-compatible) — запрещаем.
    const bool nat64 = b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B &&
                       std::all_of(b.begin() + 4, b.begin() + 12, [](uint8_t x) { return x == 0; });
    if (nat64) {
        return public_v4(boost::asio::ip::address_v4({b[12], b[13], b[14], b[15]}));
    }
    if (std::all_of(b.begin(), b.begin() + 12, [](uint8_t x) { return x == 0; })) {
        return false;
    }
    // 2002::/16 6to4 — встроенный IPv4 в байтах 2..5.
    if (b[0] == 0x20 && b[1] == 0x02) {
        return public_v4(boost::asio::ip::address_v4({b[2], b[3], b[4], b[5]}));
    }
    return true;
}

} // namespace ph::net
