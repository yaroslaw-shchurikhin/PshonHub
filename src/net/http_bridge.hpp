#pragma once

#include "net/proxy.hpp"

#include <boost/asio/io_context.hpp>

#include <memory>
#include <string>

namespace ph::net {

// Локальный HTTP-прокси (127.0.0.1, случайный порт), пересылающий соединения через SOCKS5.
// Нужен потому, что FFmpeg (а значит, и mpv) поддерживает только HTTP-прокси.
// Поддерживаются CONNECT (HTTPS) и запросы с абсолютным URL (HTTP).
// Доступ защищён случайным токеном в Proxy-Authorization (Basic).
class http_socks_bridge_t {
public:
    http_socks_bridge_t(boost::asio::io_context& io, socks_proxy_t proxy, std::string token);
    ~http_socks_bridge_t();

    http_socks_bridge_t(const http_socks_bridge_t&) = delete;
    http_socks_bridge_t& operator=(const http_socks_bridge_t&) = delete;

    // Потокобезопасно. Возвращает порт.
    uint16_t start();
    void stop();

    // URL для опции mpv http-proxy: http://ph:<token>@127.0.0.1:<port>
    std::string proxy_url() const;
    uint16_t port() const;

private:
    struct impl_t;
    std::shared_ptr<impl_t> m_impl;
};

} // namespace ph::net
