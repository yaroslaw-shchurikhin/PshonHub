#include "net/stun.hpp"

#include <algorithm>

namespace ph::net::stun {

namespace {

constexpr uint16_t k_binding_request = 0x0001;
constexpr uint16_t k_binding_success = 0x0101;
constexpr uint16_t k_xor_mapped_address = 0x0020;

uint16_t read16(std::span<const uint8_t> data, size_t at) {
    return static_cast<uint16_t>(data[at] << 8 | data[at + 1]);
}

uint32_t read32(std::span<const uint8_t> data, size_t at) {
    return static_cast<uint32_t>(data[at]) << 24 | static_cast<uint32_t>(data[at + 1]) << 16 |
           static_cast<uint32_t>(data[at + 2]) << 8 | data[at + 3];
}

void write16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

// Маска XOR для адреса: magic cookie, для IPv6 — ещё и идентификатор транзакции.
std::array<uint8_t, 16> xor_mask(const transaction_id_t& id) {
    std::array<uint8_t, 16> mask{};
    mask[0] = static_cast<uint8_t>(k_magic_cookie >> 24);
    mask[1] = static_cast<uint8_t>(k_magic_cookie >> 16);
    mask[2] = static_cast<uint8_t>(k_magic_cookie >> 8);
    mask[3] = static_cast<uint8_t>(k_magic_cookie);
    std::copy(id.begin(), id.end(), mask.begin() + 4);
    return mask;
}

bool valid_header(std::span<const uint8_t> data, uint16_t type) {
    if (data.size() < k_header_size || data.size() > k_max_request || (data[0] & 0xC0) != 0) {
        return false;
    }
    const uint16_t length = read16(data, 2);
    return read16(data, 0) == type && length % 4 == 0 && length + k_header_size == data.size() &&
           read32(data, 4) == k_magic_cookie;
}

} // namespace

std::optional<transaction_id_t> parse_binding_request(std::span<const uint8_t> datagram) {
    if (!valid_header(datagram, k_binding_request)) {
        return std::nullopt;
    }
    transaction_id_t id{};
    std::copy_n(datagram.begin() + 8, id.size(), id.begin());
    return id;
}

std::vector<uint8_t> make_binding_response(const transaction_id_t& id, const address_t& mapped) {
    const size_t address_size = mapped.m_ipv6 ? 16 : 4;
    const auto value_size = static_cast<uint16_t>(4 + address_size);
    std::vector<uint8_t> out;
    out.reserve(k_header_size + 4 + value_size);
    write16(out, k_binding_success);
    write16(out, static_cast<uint16_t>(4 + value_size));
    const auto mask = xor_mask(id);
    out.insert(out.end(), mask.begin(), mask.begin() + 4);
    out.insert(out.end(), id.begin(), id.end());
    write16(out, k_xor_mapped_address);
    write16(out, value_size);
    out.push_back(0);
    out.push_back(mapped.m_ipv6 ? 0x02 : 0x01);
    write16(out, static_cast<uint16_t>(mapped.m_port ^ (k_magic_cookie >> 16)));
    for (size_t i = 0; i < address_size; ++i) {
        out.push_back(static_cast<uint8_t>(mapped.m_bytes[i] ^ mask[i]));
    }
    return out;
}

std::optional<address_t> parse_binding_response(std::span<const uint8_t> datagram, const transaction_id_t& id) {
    if (datagram.size() < k_header_size || read16(datagram, 0) != k_binding_success ||
        read32(datagram, 4) != k_magic_cookie || !std::equal(id.begin(), id.end(), datagram.begin() + 8)) {
        return std::nullopt;
    }
    size_t at = k_header_size;
    while (at + 4 <= datagram.size()) {
        const uint16_t type = read16(datagram, at);
        const uint16_t length = read16(datagram, at + 2);
        if (at + 4 + length > datagram.size()) {
            return std::nullopt;
        }
        if (type == k_xor_mapped_address && length >= 8) {
            address_t address;
            address.m_ipv6 = datagram[at + 5] == 0x02;
            const size_t size = address.m_ipv6 ? 16 : 4;
            if (length < 4 + size) {
                return std::nullopt;
            }
            address.m_port = static_cast<uint16_t>(read16(datagram, at + 6) ^ (k_magic_cookie >> 16));
            const auto mask = xor_mask(id);
            for (size_t i = 0; i < size; ++i) {
                address.m_bytes[i] = static_cast<uint8_t>(datagram[at + 8 + i] ^ mask[i]);
            }
            return address;
        }
        at += 4 + ((length + 3) & ~size_t{3});
    }
    return std::nullopt;
}

} // namespace ph::net::stun
