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
        : m_state(std::make_shared<state_t>(io, std::move(user), std::move(password))) {
        m_state->start();
    }

    fake_socks_server_t(const fake_socks_server_t&) = delete;
    fake_socks_server_t& operator=(const fake_socks_server_t&) = delete;

    ~fake_socks_server_t() {
        m_state->m_stopped = true;
        std::promise<void> closed;
        auto future = closed.get_future();
        asio::post(m_state->m_io, [state = m_state, &closed] {
            state->close_all();
            closed.set_value();
        });
        future.get();
    }

    uint16_t port() const { return m_state->m_port; }
    int connections() const { return m_state->m_connections.load(); }
    std::string last_host() const {
        std::lock_guard lock(m_state->m_mutex);
        return m_state->m_last_host;
    }

    void drop_all() {
        asio::post(m_state->m_io, [state = m_state] { state->close_sockets(); });
    }

private:
    struct state_t : std::enable_shared_from_this<state_t> {
        state_t(asio::io_context& io, std::string user, std::string password)
            : m_io(io), m_acceptor(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0)),
              m_port(m_acceptor.local_endpoint().port()), m_user(std::move(user)),
              m_password(std::move(password)) {}

        void start() { asio::co_spawn(m_io, accept_loop(), asio::detached); }

        void track(const std::shared_ptr<tcp::socket>& socket) {
            std::erase_if(m_sockets, [](const auto& weak) { return weak.expired(); });
            m_sockets.push_back(socket);
        }

        void close_sockets() {
            for (auto& weak : m_sockets) {
                if (auto s = weak.lock()) {
                    boost::system::error_code ec;
                    s->close(ec);
                }
            }
            m_sockets.clear();
        }

        void close_all() {
            boost::system::error_code ec;
            m_acceptor.close(ec);
            close_sockets();
        }

        asio::awaitable<void> pump(std::shared_ptr<tcp::socket> from, std::shared_ptr<tcp::socket> to) {
            std::array<char, 8192> buf{};
            while (!m_stopped) {
                auto [ec, n] = co_await from->async_read_some(asio::buffer(buf), use_nothrow);
                if (ec || m_stopped) {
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
            auto self = shared_from_this();
            track(client);
            ++m_connections;
            std::array<uint8_t, 2> head{};
            if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(head), use_nothrow); ec || m_stopped) {
                co_return;
            }
            std::vector<uint8_t> methods(head[1]);
            if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(methods), use_nothrow); ec || m_stopped) {
                co_return;
            }
            const bool need_auth = !m_user.empty();
            const uint8_t method = need_auth ? 0x02 : 0x00;
            std::array<uint8_t, 2> choice{0x05, method};
            if (auto [ec, n] = co_await asio::async_write(*client, asio::buffer(choice), use_nothrow); ec || m_stopped) {
                co_return;
            }
            if (need_auth) {
                std::array<uint8_t, 2> vh{};
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(vh), use_nothrow); ec || m_stopped) {
                    co_return;
                }
                std::string user(vh[1], '\0');
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(user), use_nothrow);
                    ec || m_stopped) {
                    co_return;
                }
                std::array<uint8_t, 1> pl{};
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(pl), use_nothrow); ec || m_stopped) {
                    co_return;
                }
                std::string pass(pl[0], '\0');
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(pass), use_nothrow);
                    ec || m_stopped) {
                    co_return;
                }
                const bool ok = user == m_user && pass == m_password;
                std::array<uint8_t, 2> status{0x01, static_cast<uint8_t>(ok ? 0 : 1)};
                if (auto [ec, n] = co_await asio::async_write(*client, asio::buffer(status), use_nothrow);
                    ec || m_stopped || !ok) {
                    co_return;
                }
            }
            std::array<uint8_t, 4> req{};
            if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(req), use_nothrow); ec || m_stopped) {
                co_return;
            }
            std::string host;
            if (req[3] == 0x03) {
                std::array<uint8_t, 1> len{};
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(len), use_nothrow);
                    ec || m_stopped) {
                    co_return;
                }
                host.resize(len[0]);
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(host), use_nothrow);
                    ec || m_stopped) {
                    co_return;
                }
            } else if (req[3] == 0x01) {
                std::array<uint8_t, 4> ip{};
                if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(ip), use_nothrow);
                    ec || m_stopped) {
                    co_return;
                }
                host = asio::ip::address_v4(ip).to_string();
            } else {
                co_return;
            }
            std::array<uint8_t, 2> port_bytes{};
            if (auto [ec, n] = co_await asio::async_read(*client, asio::buffer(port_bytes), use_nothrow);
                ec || m_stopped) {
                co_return;
            }
            const uint16_t port = static_cast<uint16_t>((port_bytes[0] << 8) | port_bytes[1]);
            {
                std::lock_guard lock(m_mutex);
                m_last_host = host;
            }
            auto upstream = std::make_shared<tcp::socket>(m_io);
            track(upstream);
            tcp::resolver resolver(m_io);
            auto [rec, eps] = co_await resolver.async_resolve(host == "localhost" ? "127.0.0.1" : host,
                                                              std::to_string(port), use_nothrow);
            if (m_stopped) {
                co_return;
            }
            boost::system::error_code cec = rec;
            if (!rec) {
                std::tie(cec, std::ignore) = co_await asio::async_connect(*upstream, eps, use_nothrow);
            }
            if (m_stopped) {
                co_return;
            }
            std::array<uint8_t, 10> reply{0x05, static_cast<uint8_t>(cec ? 0x05 : 0x00), 0x00, 0x01, 127, 0, 0, 1, 0, 0};
            if (auto [ec, n] = co_await asio::async_write(*client, asio::buffer(reply), use_nothrow);
                ec || cec || m_stopped) {
                co_return;
            }
            using namespace asio::experimental::awaitable_operators;
            co_await (pump(client, upstream) && pump(upstream, client));
        }

        asio::awaitable<void> accept_loop() {
            auto self = shared_from_this();
            while (!m_stopped) {
                auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
                if (ec || m_stopped) {
                    co_return;
                }
                asio::co_spawn(m_io, handle(std::make_shared<tcp::socket>(std::move(socket))), asio::detached);
            }
        }

        asio::io_context& m_io;
        tcp::acceptor m_acceptor;
        uint16_t m_port = 0;
        std::string m_user;
        std::string m_password;
        std::atomic<int> m_connections{0};
        std::atomic<bool> m_stopped{false};
        mutable std::mutex m_mutex;
        std::string m_last_host;
        std::vector<std::weak_ptr<tcp::socket>> m_sockets;
    };

    std::shared_ptr<state_t> m_state;
};

// Эхо-сервер: возвращает всё полученное. Для HTTP отвечает фиксированным ответом.
class echo_server_t {
public:
    explicit echo_server_t(asio::io_context& io, bool http = false, std::string response = {})
        : m_state(std::make_shared<state_t>(io, http)) {
        m_state->m_response = std::move(response);
        m_state->start();
    }

    echo_server_t(const echo_server_t&) = delete;
    echo_server_t& operator=(const echo_server_t&) = delete;

    ~echo_server_t() {
        m_state->m_stopped = true;
        std::promise<void> closed;
        auto future = closed.get_future();
        asio::post(m_state->m_io, [state = m_state, &closed] {
            state->close_all();
            closed.set_value();
        });
        future.get();
    }

    uint16_t port() const { return m_state->m_port; }
    std::string last_request() const {
        std::lock_guard lock(m_state->m_mutex);
        return m_state->m_last_request;
    }

private:
    struct state_t : std::enable_shared_from_this<state_t> {
        state_t(asio::io_context& io, bool http)
            : m_io(io), m_acceptor(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0)),
              m_port(m_acceptor.local_endpoint().port()), m_http(http) {}

        void start() { asio::co_spawn(m_io, accept_loop(), asio::detached); }

        void track(const std::shared_ptr<tcp::socket>& socket) {
            std::erase_if(m_sockets, [](const auto& weak) { return weak.expired(); });
            m_sockets.push_back(socket);
        }

        void close_all() {
            boost::system::error_code ec;
            m_acceptor.close(ec);
            for (auto& weak : m_sockets) {
                if (auto s = weak.lock()) {
                    s->close(ec);
                }
            }
            m_sockets.clear();
        }

        asio::awaitable<void> handle(std::shared_ptr<tcp::socket> socket) {
            auto self = shared_from_this();
            track(socket);
            std::array<char, 4096> buf{};
            while (!m_stopped) {
                auto [ec, n] = co_await socket->async_read_some(asio::buffer(buf), use_nothrow);
                if (ec || m_stopped) {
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
                    co_await asio::async_write(*socket, asio::buffer(m_response.empty() ? response : m_response),
                                               use_nothrow);
                    co_return;
                }
                if (auto [wec, wn] = co_await asio::async_write(*socket, asio::buffer(buf.data(), n), use_nothrow);
                    wec) {
                    co_return;
                }
            }
        }

        asio::awaitable<void> accept_loop() {
            auto self = shared_from_this();
            while (!m_stopped) {
                auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
                if (ec || m_stopped) {
                    co_return;
                }
                asio::co_spawn(m_io, handle(std::make_shared<tcp::socket>(std::move(socket))), asio::detached);
            }
        }

        asio::io_context& m_io;
        tcp::acceptor m_acceptor;
        uint16_t m_port = 0;
        bool m_http;
        std::string m_response;
        std::atomic<bool> m_stopped{false};
        mutable std::mutex m_mutex;
        std::string m_last_request;
        std::vector<std::weak_ptr<tcp::socket>> m_sockets;
    };

    std::shared_ptr<state_t> m_state;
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
