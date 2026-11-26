#include "server/ws_server.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <deque>
#include <format>
#include <unordered_map>

namespace ph::server {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using asio::awaitable;
using asio::use_awaitable;

namespace {

constexpr std::string_view k_log = "server";
constexpr auto k_tick_interval = std::chrono::milliseconds(500);
constexpr auto k_http_timeout = std::chrono::seconds(15);
constexpr auto use_nothrow = asio::as_tuple(use_awaitable);

struct session_base_t {
    virtual ~session_base_t() = default;
    virtual void enqueue(std::string text) = 0;
    virtual void close() = 0;
};

} // namespace

struct ws_server_t::impl_t : std::enable_shared_from_this<impl_t> {
    asio::io_context& m_io;
    server_config_t m_config;
    room::service_t m_service;
    tcp::acceptor m_acceptor;
    asio::steady_timer m_tick_timer;
    std::optional<asio::ssl::context> m_ssl;
    std::unordered_map<room::session_id_t, std::weak_ptr<session_base_t>> m_sessions;
    room::session_id_t m_next_session = 1;
    bool m_stopped = false;

    impl_t(asio::io_context& io, server_config_t config)
        : m_io(io), m_config(std::move(config)), m_service(m_config.m_service, room::make_openssl_crypto()),
          m_acceptor(io), m_tick_timer(io) {}

    // Доставляет исходящие сообщения и закрывает сессии по решению логики комнат.
    void flush() {
        for (auto& out : m_service.take_outbound()) {
            if (const auto it = m_sessions.find(out.m_session); it != m_sessions.end()) {
                if (auto session = it->second.lock()) {
                    session->enqueue(std::move(out.m_text));
                }
            }
        }
        for (const auto id : m_service.take_closures()) {
            if (const auto it = m_sessions.find(id); it != m_sessions.end()) {
                if (auto session = it->second.lock()) {
                    session->close();
                }
            }
        }
    }

    template <typename stream_t>
    struct ws_session_t : session_base_t, std::enable_shared_from_this<ws_session_t<stream_t>> {
        impl_t& m_server;
        websocket::stream<stream_t> m_ws;
        room::session_id_t m_id;
        std::deque<std::string> m_queue;
        asio::steady_timer m_signal;
        bool m_closing = false;
        bool m_closed = false;

        ws_session_t(impl_t& server, stream_t stream, room::session_id_t id)
            : m_server(server), m_ws(std::move(stream)), m_id(id), m_signal(server.m_io) {
            m_signal.expires_at(asio::steady_timer::time_point::max());
        }

        void enqueue(std::string text) override {
            if (m_closing) {
                return;
            }
            if (m_queue.size() >= m_server.m_config.m_max_write_queue) {
                log::warn(k_log, "session {}: write queue overflow, closing", m_id);
                close();
                return;
            }
            m_queue.push_back(std::move(text));
            m_signal.cancel();
        }

        void close() override {
            m_closing = true;
            m_signal.cancel();
        }

        awaitable<void> writer() {
            auto self = this->shared_from_this();
            while (!m_closed) {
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
                auto [ec, n] = co_await m_ws.async_write(asio::buffer(text), use_nothrow);
                if (ec) {
                    m_closed = true;
                    break;
                }
            }
            if (!m_closed) {
                m_closed = true;
                co_await m_ws.async_close(websocket::close_code::normal, use_nothrow);
            }
        }

        awaitable<void> run(http::request<http::string_body> request, std::string ip) {
            auto self = this->shared_from_this();
            m_ws.set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
            m_ws.set_option(websocket::stream_base::decorator(
                [](websocket::response_type& res) { res.set(http::field::server, "pshonhub-server"); }));
            m_ws.read_message_max(protocol::limits::k_max_message_bytes);
            m_ws.text(true);
            auto [accept_ec] = co_await m_ws.async_accept(request, use_nothrow);
            if (accept_ec) {
                co_return;
            }
            if (!m_server.m_service.connect(m_id, ip, time::steady_us())) {
                co_await m_ws.async_close(websocket::close_code::try_again_later, use_nothrow);
                co_return;
            }
            m_server.m_sessions[m_id] = self;
            log::debug(k_log, "session {} connected from {}", m_id, ip);
            asio::co_spawn(m_server.m_io, writer(), asio::detached);

            beast::flat_buffer buffer;
            while (!m_closed) {
                auto [ec, n] = co_await m_ws.async_read(buffer, use_nothrow);
                if (ec) {
                    break;
                }
                if (!m_ws.got_text()) {
                    buffer.consume(buffer.size());
                    continue;
                }
                const auto data = buffer.cdata();
                const std::string_view text(static_cast<const char*>(data.data()), data.size());
                m_server.m_service.message(m_id, text, time::steady_us());
                buffer.consume(buffer.size());
                m_server.flush();
            }
            m_closed = true;
            m_closing = true;
            m_signal.cancel();
            m_server.m_sessions.erase(m_id);
            m_server.m_service.disconnect(m_id, time::steady_us());
            m_server.flush();
            log::debug(k_log, "session {} disconnected", m_id);
        }
    };

    std::string client_ip(const tcp::socket& socket, const http::request<http::string_body>& request) const {
        if (m_config.m_trust_forwarded_for) {
            const auto header = request["X-Forwarded-For"];
            if (!header.empty()) {
                const auto comma = header.find(',');
                return std::string(str::trim(header.substr(0, comma)));
            }
        }
        beast::error_code ec;
        const auto endpoint = socket.remote_endpoint(ec);
        return ec ? std::string("unknown") : endpoint.address().to_string();
    }

    template <typename stream_t>
    awaitable<void> serve_http(stream_t stream, std::string ip_hint) {
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.body_limit(4096);
        parser.header_limit(8192);
        beast::get_lowest_layer(stream).expires_after(k_http_timeout);
        auto [ec, n] = co_await http::async_read(stream, buffer, parser, use_nothrow);
        if (ec) {
            co_return;
        }
        auto request = parser.release();
        const std::string ip = client_ip(beast::get_lowest_layer(stream).socket(), request);
        (void)ip_hint;

        if (websocket::is_upgrade(request) && (request.target() == "/ws" || request.target().starts_with("/ws?"))) {
            beast::get_lowest_layer(stream).expires_never();
            auto session = std::make_shared<ws_session_t<stream_t>>(*this, std::move(stream), m_next_session++);
            co_await session->run(std::move(request), ip);
            co_return;
        }

        http::response<http::string_body> response;
        response.version(request.version());
        response.set(http::field::server, "pshonhub-server");
        response.keep_alive(false);
        if (request.method() == http::verb::get && request.target() == "/health") {
            response.result(http::status::ok);
            response.set(http::field::content_type, "application/json");
            response.body() = std::format(R"({{"status":"ok","protocol":{},"rooms":{},"sessions":{}}})",
                                          protocol::k_protocol_version, m_service.room_count(),
                                          m_service.session_count());
        } else {
            response.result(http::status::not_found);
            response.set(http::field::content_type, "text/plain");
            response.body() = "PshonHub room server. WebSocket endpoint: /ws\n";
        }
        response.prepare_payload();
        co_await http::async_write(stream, response, use_nothrow);
    }

    awaitable<void> handle(tcp::socket socket) {
        beast::error_code opt_ec;
        socket.set_option(tcp::no_delay(true), opt_ec);
        beast::tcp_stream stream(std::move(socket));
        if (m_ssl) {
            beast::ssl_stream<beast::tcp_stream> tls(std::move(stream), *m_ssl);
            beast::get_lowest_layer(tls).expires_after(k_http_timeout);
            auto [ec] = co_await tls.async_handshake(asio::ssl::stream_base::server, use_nothrow);
            if (ec) {
                co_return;
            }
            co_await serve_http(std::move(tls), {});
        } else {
            co_await serve_http(std::move(stream), {});
        }
    }

    awaitable<void> accept_loop() {
        auto self = shared_from_this();
        while (!m_stopped) {
            auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
            if (ec) {
                if (m_stopped) {
                    break;
                }
                log::warn(k_log, "accept failed: {}", ec.message());
                continue;
            }
            asio::co_spawn(m_io, handle(std::move(socket)), [](std::exception_ptr e) {
                if (e) {
                    try {
                        std::rethrow_exception(e);
                    } catch (const std::exception& ex) {
                        log::error(k_log, "connection handler failed: {}", ex.what());
                    }
                }
            });
        }
    }

    awaitable<void> tick_loop() {
        auto self = shared_from_this();
        while (!m_stopped) {
            m_tick_timer.expires_after(k_tick_interval);
            auto [ec] = co_await m_tick_timer.async_wait(use_nothrow);
            if (ec || m_stopped) {
                break;
            }
            m_service.tick(time::steady_us());
            flush();
        }
    }
};

ws_server_t::ws_server_t(asio::io_context& io, server_config_t config)
    : m_impl(std::make_shared<impl_t>(io, std::move(config))) {}

ws_server_t::~ws_server_t() {
    stop();
}

uint16_t ws_server_t::start() {
    auto& impl = *m_impl;
    if (!impl.m_config.m_tls_cert.empty()) {
        impl.m_ssl.emplace(asio::ssl::context::tls_server);
        impl.m_ssl->set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 |
                                asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1 |
                                asio::ssl::context::no_tlsv1_1);
        impl.m_ssl->use_certificate_chain_file(impl.m_config.m_tls_cert);
        impl.m_ssl->use_private_key_file(impl.m_config.m_tls_key, asio::ssl::context::pem);
    }
    const tcp::endpoint endpoint(asio::ip::make_address(impl.m_config.m_listen_address), impl.m_config.m_port);
    impl.m_acceptor.open(endpoint.protocol());
    impl.m_acceptor.set_option(asio::socket_base::reuse_address(true));
    impl.m_acceptor.bind(endpoint);
    impl.m_acceptor.listen(asio::socket_base::max_listen_connections);
    const uint16_t port = impl.m_acceptor.local_endpoint().port();
    log::info(k_log, "listening on {}:{} ({})", impl.m_config.m_listen_address, port,
              impl.m_ssl ? "wss" : "ws");
    asio::co_spawn(impl.m_io, impl.accept_loop(), asio::detached);
    asio::co_spawn(impl.m_io, impl.tick_loop(), asio::detached);
    return port;
}

void ws_server_t::stop() {
    if (!m_impl || m_impl->m_stopped) {
        return;
    }
    auto impl = m_impl;
    impl->m_stopped = true;
    asio::post(impl->m_io, [impl] {
        beast::error_code ec;
        impl->m_acceptor.close(ec);
        impl->m_tick_timer.cancel();
        for (auto& [id, weak] : impl->m_sessions) {
            if (auto session = weak.lock()) {
                session->close();
            }
        }
    });
}

} // namespace ph::server
