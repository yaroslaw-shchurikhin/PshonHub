#pragma once

#include "net/proxy.hpp"

#include <boost/asio/io_context.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace ph::net {

// WebSocket-клиент (ws:// и wss://, опционально через SOCKS5). Методы потокобезопасны;
// колбэки вызываются в потоке io_context. Одно соединение на объект; переподключение —
// повторный connect() (поколение соединения отсекает колбэки старого).
class ws_client_t {
public:
    struct callbacks_t {
        std::function<void()> m_on_open;
        std::function<void(std::string text)> m_on_message;
        std::function<void(std::string reason)> m_on_close;
    };

    ws_client_t(boost::asio::io_context& io, callbacks_t callbacks);
    ~ws_client_t();

    ws_client_t(const ws_client_t&) = delete;
    ws_client_t& operator=(const ws_client_t&) = delete;

    void connect(std::string url, std::optional<socks_proxy_t> proxy);
    void send(std::string text);
    void close();

private:
    struct impl_t;
    std::shared_ptr<impl_t> m_impl;
};

} // namespace ph::net
