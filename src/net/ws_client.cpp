#include "net/ws_client.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/connect.hpp"
#include "net/tls.hpp"
#include "protocol/types.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <deque>

namespace ph::net {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using asio::awaitable;

namespace {

constexpr std::string_view k_log = "ws";
constexpr auto use_nothrow = asio::as_tuple(asio::use_awaitable);
constexpr auto k_connect_timeout = std::chrono::seconds(15);

struct connection_base_t {
    virtual ~connection_base_t() = default;
    virtual void send(std::string text) = 0;
    virtual void close() = 0;
};

} // namespace

struct ws_client_t::impl_t : std::enable_shared_from_this<impl_t> {
    asio::io_context& m_io;
    callbacks_t m_callbacks;
    std::shared_ptr<asio::ssl::context> m_tls;
    std::shared_ptr<connection_base_t> m_connection;
    uint64_t m_generation = 0;

    impl_t(asio::io_context& io, callbacks_t callbacks) : m_io(io), m_callbacks(std::move(callbacks)) {}

    template <typename stream_t>
    struct connection_t : connection_base_t, std::enable_shared_from_this<connection_t<stream_t>> {
        std::shared_ptr<impl_t> m_owner;
        uint64_t m_generation;
        websocket::stream<stream_t> m_ws;
        std::deque<std::string> m_queue;
        asio::steady_timer m_signal;
        bool m_open = false;
        bool m_closing = false;
        bool m_done = false;

        connection_t(std::shared_ptr<impl_t> owner, uint64_t generation, stream_t stream)
            : m_owner(std::move(owner)), m_generation(generation), m_ws(std::move(stream)),
              m_signal(m_owner->m_io) {}

        void send(std::string text) override {
            if (m_closing || m_done) {
                return;
            }
            m_queue.push_back(std::move(text));
            m_signal.cancel();
        }

        void close() override {
            m_closing = true;
            m_signal.cancel();
        }

        bool current() const { return m_owner->m_generation == m_generation; }

        awaitable<void> writer() {
            auto self = this->shared_from_this();
            while (!m_done) {
                if (m_queue.empty()) {
                    if (m_closing) {
                        break;
                    }
                    m_signal.expires_at(asio::steady_timer::time_point::max());
                    co_await m_signal.async_wait(use_nothrow);
                    continue;
                }
                std::string text = std::move(m_queue.front());
                m_queue.pop_front();
                if (auto [ec, n] = co_await m_ws.async_write(asio::buffer(text), use_nothrow); ec) {
                    break;
                }
            }
            if (!m_done) {
                co_await m_ws.async_close(websocket::close_code::normal, use_nothrow);
            }
        }

        awaitable<void> run(std::string host, std::string target) {
            auto self = this->shared_from_this();
            m_ws.set_option(websocket::stream_base::timeout::suggested(beast::role_type::client));
            m_ws.set_option(websocket::stream_base::decorator(
                [](websocket::request_type& req) { req.set(beast::http::field::user_agent, "PshonHub/0.2"); }));
            m_ws.read_message_max(protocol::limits::k_max_server_message_bytes);
            m_ws.text(true);
            beast::get_lowest_layer(m_ws).expires_after(k_connect_timeout);
            if (auto [ec] = co_await m_ws.async_handshake(host, target, use_nothrow); ec) {
                finish(std::format("handshake: {}", ec.message()));
                co_return;
            }
            beast::get_lowest_layer(m_ws).expires_never();
            m_open = true;
            if (current() && m_owner->m_callbacks.m_on_open) {
                m_owner->m_callbacks.m_on_open();
            }
            asio::co_spawn(m_owner->m_io, writer(), asio::detached);
            beast::flat_buffer buffer;
            std::string reason = "closed";
            while (true) {
                auto [ec, n] = co_await m_ws.async_read(buffer, use_nothrow);
                if (ec) {
                    reason = ec == websocket::error::closed ? std::string("closed by server") : ec.message();
                    break;
                }
                if (current() && m_owner->m_callbacks.m_on_message) {
                    const auto data = buffer.cdata();
                    m_owner->m_callbacks.m_on_message(
                        std::string(static_cast<const char*>(data.data()), data.size()));
                }
                buffer.consume(buffer.size());
            }
            finish(reason);
        }

        void finish(const std::string& reason) {
            if (m_done) {
                return;
            }
            m_done = true;
            m_signal.cancel();
            log::debug(k_log, "connection closed: {}", reason);
            if (current() && m_owner->m_callbacks.m_on_close) {
                m_owner->m_callbacks.m_on_close(reason);
            }
        }
    };

    awaitable<void> open(uint64_t generation, std::string url_text, std::optional<socks_proxy_t> proxy) {
        auto self = shared_from_this();
        const auto url = str::parse_url(url_text);
        const auto fail = [&](const std::string& reason) {
            if (m_generation == generation && m_callbacks.m_on_close) {
                m_callbacks.m_on_close(reason);
            }
        };
        if (!url || (url->m_scheme != "ws" && url->m_scheme != "wss")) {
            fail("invalid server url");
            co_return;
        }
        auto socket = co_await tcp_connect(url->m_host, url->effective_port(), proxy,
                                           std::chrono::duration_cast<std::chrono::milliseconds>(k_connect_timeout));
        if (!socket) {
            fail(socket.error().m_message);
            co_return;
        }
        if (m_generation != generation) {
            co_return;
        }
        const std::string host = url->m_port ? url->host_port() : url->m_host;
        if (url->m_scheme == "wss") {
            if (!m_tls) {
                m_tls = make_client_tls_context();
            }
            using stream_t = beast::ssl_stream<beast::tcp_stream>;
            stream_t stream(beast::tcp_stream(std::move(*socket)), *m_tls);
            if (!SSL_set_tlsext_host_name(stream.native_handle(), url->m_host.c_str())) {
                fail("tls: cannot set SNI");
                co_return;
            }
            stream.set_verify_callback(asio::ssl::host_name_verification(url->m_host));
            beast::get_lowest_layer(stream).expires_after(k_connect_timeout);
            if (auto [ec] = co_await stream.async_handshake(asio::ssl::stream_base::client, use_nothrow); ec) {
                fail(std::format("tls: {}", ec.message()));
                co_return;
            }
            auto connection = std::make_shared<connection_t<stream_t>>(self, generation, std::move(stream));
            if (m_generation != generation) {
                co_return;
            }
            m_connection = connection;
            co_await connection->run(host, url->m_target);
        } else {
            auto connection =
                std::make_shared<connection_t<beast::tcp_stream>>(self, generation, beast::tcp_stream(std::move(*socket)));
            m_connection = connection;
            co_await connection->run(host, url->m_target);
        }
    }
};

ws_client_t::ws_client_t(asio::io_context& io, callbacks_t callbacks)
    : m_impl(std::make_shared<impl_t>(io, std::move(callbacks))) {}

ws_client_t::~ws_client_t() {
    auto impl = m_impl;
    // Колбэки больше не должны вызываться: владелец уничтожается.
    asio::post(impl->m_io, [impl] {
        ++impl->m_generation;
        impl->m_callbacks = {};
        if (impl->m_connection) {
            impl->m_connection->close();
            impl->m_connection.reset();
        }
    });
}

void ws_client_t::connect(std::string url, std::optional<socks_proxy_t> proxy) {
    auto impl = m_impl;
    asio::post(impl->m_io, [impl, url = std::move(url), proxy = std::move(proxy)]() mutable {
        const uint64_t generation = ++impl->m_generation;
        if (impl->m_connection) {
            impl->m_connection->close();
            impl->m_connection.reset();
        }
        asio::co_spawn(impl->m_io, impl->open(generation, std::move(url), std::move(proxy)), asio::detached);
    });
}

void ws_client_t::send(std::string text) {
    auto impl = m_impl;
    asio::post(impl->m_io, [impl, text = std::move(text)]() mutable {
        if (impl->m_connection) {
            impl->m_connection->send(std::move(text));
        }
    });
}

void ws_client_t::close() {
    auto impl = m_impl;
    asio::post(impl->m_io, [impl] {
        ++impl->m_generation;
        if (impl->m_connection) {
            impl->m_connection->close();
            impl->m_connection.reset();
        }
    });
}

} // namespace ph::net
