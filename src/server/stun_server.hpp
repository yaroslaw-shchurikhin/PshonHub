#pragma once

#include <boost/asio/io_context.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace ph::server {

// Ответчик STUN на UDP (только Binding): участники узнают свой внешний адрес для прямых
// соединений при трансляциях. Работает в потоке io_context сервера.
class stun_server_t {
public:
    explicit stun_server_t(boost::asio::io_context& io);
    ~stun_server_t();
    stun_server_t(const stun_server_t&) = delete;
    stun_server_t& operator=(const stun_server_t&) = delete;

    // Фактический порт; 0 — открыть не удалось (ошибка в журнале).
    uint16_t start(const std::string& address, uint16_t port);
    void stop();

private:
    struct impl_t;
    std::shared_ptr<impl_t> m_impl;
};

} // namespace ph::server
