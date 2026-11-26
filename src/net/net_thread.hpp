#pragma once

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <thread>

namespace ph::net {

// Поток сетевого ввода-вывода клиента. Спит в epoll/kqueue/IOCP, пока нет событий.
class net_thread_t {
public:
    net_thread_t() : m_io(1), m_guard(boost::asio::make_work_guard(m_io)), m_thread([this] { m_io.run(); }) {}

    net_thread_t(const net_thread_t&) = delete;
    net_thread_t& operator=(const net_thread_t&) = delete;

    ~net_thread_t() { stop(); }

    void stop() {
        if (m_thread.joinable()) {
            m_guard.reset();
            m_io.stop();
            m_thread.join();
        }
    }

    boost::asio::io_context& io() { return m_io; }

private:
    boost::asio::io_context m_io;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> m_guard;
    std::thread m_thread;
};

} // namespace ph::net
