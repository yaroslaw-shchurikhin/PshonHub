#pragma once

#include "core/task_queue.hpp"
#include "core/time.hpp"

#include <boost/asio.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <thread>

namespace ph::test {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;
constexpr auto use_nothrow = asio::as_tuple(asio::use_awaitable);

// io_context в отдельном потоке.
class io_thread_t {
public:
    io_thread_t() : m_guard(asio::make_work_guard(m_io)), m_thread([this] { m_io.run(); }) {}
    ~io_thread_t() {
        m_guard.reset();
        m_io.stop();
        m_thread.join();
    }
    asio::io_context& io() { return m_io; }

    template <typename fn_t>
    void run_sync(fn_t fn) {
        std::promise<void> done;
        asio::post(m_io, [&] {
            fn();
            done.set_value();
        });
        done.get_future().get();
    }

private:
    asio::io_context m_io;
    asio::executor_work_guard<asio::io_context::executor_type> m_guard;
    std::thread m_thread;
};

// Минимальный SOCKS5-сервер для тестов: без аутентификации или с логином/паролем,
// поддерживает CONNECT по домену и IPv4. drop_all() рвёт все туннели.
class fake_socks_server_t {
public:
    fake_socks_server_t(asio::io_context& io, std::string user = {}, std::string password = {})
        : m_io(io), m_acceptor(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0)), m_user(std::move(user)),
          m_password(std::move(password)) {
        asio::co_spawn(m_io, accept_loop(), asio::detached);
    }

    uint16_t port() const { return m_acceptor.local_endpoint().port(); }
    int connections() const { return m_connections.load(); }
    std::string last_host() const {
        std::lock_guard lock(m_mutex);
        return m_last_host;
    }

    void drop_all() {
        asio::post(m_io, [this] {
            for (auto& weak : m_sockets) {
                if (auto s = weak.lock()) {
                    boost::system::error_code ec;
                    s->close(ec);
                }
            }
            m_sockets.clear();
        });
    }

private:
    asio::awaitable<void> pump(std::shared_ptr<tcp::socket> from, std::shared_ptr<tcp::socket> to) {
        std::array<char, 8192> buf{};
        while (true) {
            auto [ec, n] = co_await from->async_read_some(asio::buffer(buf), use_nothrow);
            if (ec) {
                break;
            }
            auto [wec, w] = co_await asio::async_write(*to, asio::buffer(buf.data(), n), use_nothrow);
            if (wec) {
                break;
            }
        }
        boost::system::error_code ignored;
        to->close(ignored);
        from->close(ignored);
    }

    asio::awaitable<void> handle(std::shared_ptr<tcp::socket> client) {
        ++m_connections;
        std::array<uint8_t, 2> head{};
        if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(head), use_nothrow); ec) {
            co_return;
        }
        std::vector<uint8_t> methods(head[1]);
        co_await asio::async_read(*client, asio::buffer(methods), use_nothrow);
        const bool need_auth = !m_user.empty();
        const uint8_t method = need_auth ? 0x02 : 0x00;
        std::array<uint8_t, 2> choice{0x05, method};
        co_await asio::async_write(*client, asio::buffer(choice), use_nothrow);
        if (need_auth) {
            std::array<uint8_t, 2> vh{};
            co_await asio::async_read(*client, asio::buffer(vh), use_nothrow);
            std::string user(vh[1], '\0');
            co_await asio::async_read(*client, asio::buffer(user), use_nothrow);
            std::array<uint8_t, 1> pl{};
            co_await asio::async_read(*client, asio::buffer(pl), use_nothrow);
            std::string pass(pl[0], '\0');
            co_await asio::async_read(*client, asio::buffer(pass), use_nothrow);
            const bool ok = user == m_user && pass == m_password;
            std::array<uint8_t, 2> status{0x01, static_cast<uint8_t>(ok ? 0 : 1)};
            co_await asio::async_write(*client, asio::buffer(status), use_nothrow);
            if (!ok) {
                co_return;
            }
        }
        std::array<uint8_t, 4> req{};
        co_await asio::async_read(*client, asio::buffer(req), use_nothrow);
        std::string host;
        if (req[3] == 0x03) {
            std::array<uint8_t, 1> len{};
            co_await asio::async_read(*client, asio::buffer(len), use_nothrow);
            host.resize(len[0]);
            co_await asio::async_read(*client, asio::buffer(host), use_nothrow);
        } else if (req[3] == 0x01) {
            std::array<uint8_t, 4> ip{};
            co_await asio::async_read(*client, asio::buffer(ip), use_nothrow);
            host = asio::ip::address_v4(ip).to_string();
        } else {
            co_return;
        }
        std::array<uint8_t, 2> port_bytes{};
        co_await asio::async_read(*client, asio::buffer(port_bytes), use_nothrow);
        const uint16_t port = static_cast<uint16_t>((port_bytes[0] << 8) | port_bytes[1]);
        {
            std::lock_guard lock(m_mutex);
            m_last_host = host;
        }
        auto upstream = std::make_shared<tcp::socket>(m_io);
        tcp::resolver resolver(m_io);
        auto [rec, eps] = co_await resolver.async_resolve(host == "localhost" ? "127.0.0.1" : host,
                                                          std::to_string(port), use_nothrow);
        boost::system::error_code cec = rec;
        if (!rec) {
            std::tie(cec, std::ignore) = co_await asio::async_connect(*upstream, eps, use_nothrow);
        }
        std::array<uint8_t, 10> reply{0x05, static_cast<uint8_t>(cec ? 0x05 : 0x00), 0x00, 0x01, 127, 0, 0, 1, 0, 0};
        co_await asio::async_write(*client, asio::buffer(reply), use_nothrow);
        if (cec) {
            co_return;
        }
        m_sockets.push_back(client);
        m_sockets.push_back(upstream);
        using namespace asio::experimental::awaitable_operators;
        co_await (pump(client, upstream) && pump(upstream, client));
    }

    asio::awaitable<void> accept_loop() {
        while (true) {
            auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
            if (ec) {
                co_return;
            }
            asio::co_spawn(m_io, handle(std::make_shared<tcp::socket>(std::move(socket))), asio::detached);
        }
    }

    asio::io_context& m_io;
    tcp::acceptor m_acceptor;
    std::string m_user;
    std::string m_password;
    std::atomic<int> m_connections{0};
    mutable std::mutex m_mutex;
    std::string m_last_host;
    std::vector<std::weak_ptr<tcp::socket>> m_sockets;
};

// Эхо-сервер: возвращает всё полученное. Для HTTP отвечает фиксированным ответом.
class echo_server_t {
public:
    explicit echo_server_t(asio::io_context& io, bool http = false)
        : m_io(io), m_acceptor(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0)), m_http(http) {
        asio::co_spawn(m_io, accept_loop(), asio::detached);
    }
    uint16_t port() const { return m_acceptor.local_endpoint().port(); }
    std::string last_request() const {
        std::lock_guard lock(m_mutex);
        return m_last_request;
    }

private:
    asio::awaitable<void> handle(tcp::socket socket) {
        std::array<char, 4096> buf{};
        while (true) {
            auto [ec, n] = co_await socket.async_read_some(asio::buffer(buf), use_nothrow);
            if (ec) {
                co_return;
            }
            if (m_http) {
                {
                    std::lock_guard lock(m_mutex);
                    m_last_request.assign(buf.data(), n);
                }
                const std::string body = "hello through proxy";
                const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " +
                                             std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                co_await asio::async_write(socket, asio::buffer(response), use_nothrow);
                co_return;
            }
            co_await asio::async_write(socket, asio::buffer(buf.data(), n), use_nothrow);
        }
    }

    asio::awaitable<void> accept_loop() {
        while (true) {
            auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
            if (ec) {
                co_return;
            }
            asio::co_spawn(m_io, handle(std::move(socket)), asio::detached);
        }
    }

    asio::io_context& m_io;
    tcp::acceptor m_acceptor;
    bool m_http;
    mutable std::mutex m_mutex;
    std::string m_last_request;
};

// Прокачивает очередь GUI-потока, пока условие не выполнится или не истечёт время.
inline bool pump_until(task_queue_t& queue, const std::function<bool()>& condition,
                       std::chrono::milliseconds timeout, const std::function<void()>& tick = {}) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        queue.drain();
        if (tick) {
            tick();
        }
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    queue.drain();
    return condition();
}

} // namespace ph::test
