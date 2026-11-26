#pragma once

#include <boost/asio/ip/address.hpp>

namespace ph::net {

// Адрес в публичном Интернете? Отсекает loopback, частные сети (RFC 1918), CGNAT,
// link-local (включая 169.254.169.254 — метаданные облаков), multicast, зарезервированные
// и служебные диапазоны IPv4/IPv6, а также IPv4, встроенные в IPv6 (mapped, NAT64).
// Используется сервером при загрузке изображений по URL (защита от SSRF).
bool is_public_address(const boost::asio::ip::address& address);

} // namespace ph::net
