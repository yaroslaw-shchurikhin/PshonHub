#pragma once

#include "core/result.hpp"
#include "net/proxy.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <chrono>
#include <optional>
#include <string_view>

namespace ph::net {

using tcp = boost::asio::ip::tcp;

// Рукопожатие SOCKS5 (RFC 1928, RFC 1929) на уже подключённом к прокси сокете.
boost::asio::awaitable<status_t> socks5_handshake(tcp::socket& socket, const socks_proxy_t& proxy,
                                                  std::string_view host, uint16_t port);

// TCP-соединение с host:port напрямую или через SOCKS5, с общим таймаутом.
boost::asio::awaitable<result_t<tcp::socket>> tcp_connect(std::string_view host, uint16_t port,
                                                          const std::optional<socks_proxy_t>& proxy,
                                                          std::chrono::milliseconds timeout);

} // namespace ph::net
