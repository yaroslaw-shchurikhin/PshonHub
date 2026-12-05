#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// Минимальный STUN (RFC 5389): только запрос Binding и ответ с XOR-MAPPED-ADDRESS — участник
// узнаёт свой внешний адрес для соединения с другими участниками. Без учётных данных: адрес
// отправителя запрос и так раскрывает, а ответ не длиннее запроса (не годится для усиления атак).
namespace ph::net::stun {

inline constexpr uint32_t k_magic_cookie = 0x2112A442;
inline constexpr size_t k_header_size = 20;
inline constexpr size_t k_max_request = 548;

using transaction_id_t = std::array<uint8_t, 12>;

// Адрес отправителя: 4 байта IPv4 или 16 байт IPv6 в порядке сети.
struct address_t {
    bool m_ipv6 = false;
    std::array<uint8_t, 16> m_bytes{};
    uint16_t m_port = 0;
};

// Идентификатор транзакции, если датаграмма — корректный запрос Binding; иначе nullopt
// (ответы, индикации, мусор и чужие протоколы на этом порту молча игнорируются).
std::optional<transaction_id_t> parse_binding_request(std::span<const uint8_t> datagram);

std::vector<uint8_t> make_binding_response(const transaction_id_t& id, const address_t& mapped);

// Для проверок: адрес из XOR-MAPPED-ADDRESS успешного ответа.
std::optional<address_t> parse_binding_response(std::span<const uint8_t> datagram, const transaction_id_t& id);

} // namespace ph::net::stun
