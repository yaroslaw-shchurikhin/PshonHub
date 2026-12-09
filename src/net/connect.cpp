#include "net/connect.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>

#include <array>
#include <format>
#include <vector>

namespace ph::net {

namespace asio = boost::asio;

namespace {

constexpr auto use_nothrow = asio::as_tuple(asio::use_awaitable);

const char* socks_reply_text(uint8_t code) {
    switch (code) {
    case 0x01: return "general SOCKS server failure";
    case 0x02: return "connection not allowed by ruleset";
    case 0x03: return "network unreachable";
    case 0x04: return "host unreachable";
    case 0x05: return "connection refused";
    case 0x06: return "TTL expired";
    case 0x07: return "command not supported";
    case 0x08: return "address type not supported";
    default: return "unknown SOCKS error";
    }
}

// Закрывает сокет и отменяет резолвер по истечении таймаута — прерывает любую ожидающую операцию.
class watchdog_t {
public:
    watchdog_t(tcp::socket& socket, tcp::resolver& resolver, std::chrono::milliseconds timeout)
        : m_timer(socket.get_executor()), m_state(std::make_shared<state_t>(&socket, &resolver)) {
        m_timer.expires_after(timeout);
        m_timer.async_wait([state = m_state](const boost::system::error_code& ec) {
            if (!ec) {
                state->m_expired = true;
                if (state->m_resolver) {
                    state->m_resolver->cancel();
                }
                if (state->m_socket) {
                    boost::system::error_code ignored;
                    state->m_socket->close(ignored);
                }
            }
        });
    }
    ~watchdog_t() {
        // Обработчик может быть уже поставлен в очередь — отвязываем его от сокета и резолвера.
        m_state->m_socket = nullptr;
        m_state->m_resolver = nullptr;
        m_timer.cancel();
    }
    bool expired() const { return m_state->m_expired; }

private:
    struct state_t {
        state_t(tcp::socket* socket, tcp::resolver* resolver) : m_socket(socket), m_resolver(resolver) {}
        tcp::socket* m_socket;
        tcp::resolver* m_resolver;
        bool m_expired = false;
    };
    asio::steady_timer m_timer;
    std::shared_ptr<state_t> m_state;
};

} // namespace

asio::awaitable<status_t> socks5_handshake(tcp::socket& socket, const socks_proxy_t& proxy, std::string_view host,
                                           uint16_t port) {
    const bool with_auth = !proxy.m_user.empty();
    std::vector<uint8_t> greeting = {0x05, static_cast<uint8_t>(with_auth ? 2 : 1), 0x00};
    if (with_auth) {
        greeting.push_back(0x02);
    }
    if (auto [ec, n] = co_await asio::async_write(socket, asio::buffer(greeting), use_nothrow); ec) {
        co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
    }
    std::array<uint8_t, 2> choice{};
    if (auto [ec, n] = co_await asio::async_read(socket, asio::buffer(choice), use_nothrow); ec) {
        co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
    }
    if (choice[0] != 0x05) {
        co_return make_error(errc_t::network, "socks: proxy is not a SOCKS5 server");
    }
    if (choice[1] == 0x02) {
        if (proxy.m_user.size() > 255 || proxy.m_password.size() > 255) {
            co_return make_error(errc_t::invalid_argument, "socks: credentials too long");
        }
        std::vector<uint8_t> auth = {0x01, static_cast<uint8_t>(proxy.m_user.size())};
        auth.insert(auth.end(), proxy.m_user.begin(), proxy.m_user.end());
        auth.push_back(static_cast<uint8_t>(proxy.m_password.size()));
        auth.insert(auth.end(), proxy.m_password.begin(), proxy.m_password.end());
        if (auto [ec, n] = co_await asio::async_write(socket, asio::buffer(auth), use_nothrow); ec) {
            co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
        }
        std::array<uint8_t, 2> status{};
        if (auto [ec, n] = co_await asio::async_read(socket, asio::buffer(status), use_nothrow); ec) {
            co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
        }
        if (status[1] != 0x00) {
            co_return make_error(errc_t::permission_denied, "socks: authentication failed");
        }
    } else if (choice[1] != 0x00) {
        co_return make_error(errc_t::unsupported, "socks: no acceptable authentication method");
    }

    // Запрос CONNECT. IP-литералы передаём как адрес, имена — как домен (DNS на прокси).
    std::vector<uint8_t> request = {0x05, 0x01, 0x00};
    boost::system::error_code addr_ec;
    const auto address = asio::ip::make_address(std::string(host), addr_ec);
    if (!addr_ec && address.is_v4()) {
        request.push_back(0x01);
        const auto bytes = address.to_v4().to_bytes();
        request.insert(request.end(), bytes.begin(), bytes.end());
    } else if (!addr_ec && address.is_v6()) {
        request.push_back(0x04);
        const auto bytes = address.to_v6().to_bytes();
        request.insert(request.end(), bytes.begin(), bytes.end());
    } else {
        if (host.size() > 255 || host.empty()) {
            co_return make_error(errc_t::invalid_argument, "socks: bad host name");
        }
        request.push_back(0x03);
        request.push_back(static_cast<uint8_t>(host.size()));
        request.insert(request.end(), host.begin(), host.end());
    }
    request.push_back(static_cast<uint8_t>(port >> 8));
    request.push_back(static_cast<uint8_t>(port & 0xFF));
    if (auto [ec, n] = co_await asio::async_write(socket, asio::buffer(request), use_nothrow); ec) {
        co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
    }

    std::array<uint8_t, 4> head{};
    if (auto [ec, n] = co_await asio::async_read(socket, asio::buffer(head), use_nothrow); ec) {
        co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
    }
    if (head[0] != 0x05) {
        co_return make_error(errc_t::network, "socks: malformed reply");
    }
    if (head[1] != 0x00) {
        co_return make_error(errc_t::network, std::format("socks: {}", socks_reply_text(head[1])));
    }
    size_t remaining = 2; // порт
    if (head[3] == 0x01) {
        remaining += 4;
    } else if (head[3] == 0x04) {
        remaining += 16;
    } else if (head[3] == 0x03) {
        std::array<uint8_t, 1> len{};
        if (auto [ec, n] = co_await asio::async_read(socket, asio::buffer(len), use_nothrow); ec) {
            co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
        }
        remaining += len[0];
    } else {
        co_return make_error(errc_t::network, "socks: unknown address type in reply");
    }
    std::vector<uint8_t> tail(remaining);
    if (auto [ec, n] = co_await asio::async_read(socket, asio::buffer(tail), use_nothrow); ec) {
        co_return make_error(errc_t::network, std::format("socks: {}", ec.message()));
    }
    co_return status_t{};
}

asio::awaitable<result_t<tcp::socket>> tcp_connect(std::string_view host, uint16_t port,
                                                   const std::optional<socks_proxy_t>& proxy,
                                                   std::chrono::milliseconds timeout, const address_filter_t& filter) {
    auto executor = co_await asio::this_coro::executor;
    tcp::socket socket(executor);
    tcp::resolver resolver(executor);
    watchdog_t watchdog(socket, resolver, timeout);

    const std::string connect_host = proxy ? proxy->m_host : std::string(host);
    const uint16_t connect_port = proxy ? proxy->m_port : port;
    auto [resolve_ec, endpoints] =
        co_await resolver.async_resolve(connect_host, std::to_string(connect_port), use_nothrow);
    if (resolve_ec) {
        if (watchdog.expired()) {
            co_return make_error(errc_t::timeout, std::format("resolve {}: timed out", connect_host));
        }
        co_return make_error(errc_t::network, std::format("resolve {}: {}", connect_host, resolve_ec.message()));
    }
    std::vector<tcp::endpoint> allowed;
    for (const auto& entry : endpoints) {
        if (proxy || !filter || filter(entry.endpoint().address())) {
            allowed.push_back(entry.endpoint());
        }
    }
    if (allowed.empty()) {
        co_return make_error(errc_t::permission_denied, std::format("адрес {} запрещён политикой", connect_host));
    }
    auto [connect_ec, endpoint] = co_await asio::async_connect(socket, allowed, use_nothrow);
    if (connect_ec) {
        if (watchdog.expired()) {
            co_return make_error(errc_t::timeout, std::format("connect {}: timed out", connect_host));
        }
        co_return make_error(errc_t::network,
                             std::format("connect {}:{}: {}", connect_host, connect_port, connect_ec.message()));
    }
    boost::system::error_code opt_ec;
    socket.set_option(tcp::no_delay(true), opt_ec);
    if (proxy) {
        auto status = co_await socks5_handshake(socket, *proxy, host, port);
        if (!status) {
            if (watchdog.expired()) {
                co_return make_error(errc_t::timeout, "socks: handshake timed out");
            }
            co_return status.error();
        }
    }
    co_return std::move(socket);
}

} // namespace ph::net
