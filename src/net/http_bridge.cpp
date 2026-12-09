#include "net/http_bridge.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/connect.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/detail/base64.hpp>

#include <atomic>
#include <future>
#include <vector>

namespace ph::net {

namespace asio = boost::asio;
using asio::awaitable;

namespace {

constexpr std::string_view k_log = "bridge";
constexpr auto use_nothrow = asio::as_tuple(asio::use_awaitable);
constexpr size_t k_max_head = 16 * 1024;
constexpr auto k_connect_timeout = std::chrono::seconds(15);

std::string base64(std::string_view text) {
    namespace b64 = boost::beast::detail::base64;
    std::string out(b64::encoded_size(text.size()), '\0');
    out.resize(b64::encode(out.data(), text.data(), text.size()));
    return out;
}

awaitable<void> pump(tcp::socket& from, tcp::socket& to) {
    std::array<char, 32 * 1024> buffer{};
    while (true) {
        auto [read_ec, n] = co_await from.async_read_some(asio::buffer(buffer), use_nothrow);
        if (read_ec || n == 0) {
            break;
        }
        auto [write_ec, written] = co_await asio::async_write(to, asio::buffer(buffer.data(), n), use_nothrow);
        if (write_ec) {
            break;
        }
    }
    boost::system::error_code ignored;
    to.shutdown(tcp::socket::shutdown_send, ignored);
}

awaitable<void> reply(tcp::socket& socket, std::string_view text) {
    co_await asio::async_write(socket, asio::buffer(text), use_nothrow);
}

struct request_head_t {
    std::string m_method;
    std::string m_target;
    std::string m_version;
    std::vector<std::pair<std::string, std::string>> m_headers;
};

std::optional<request_head_t> parse_head(std::string_view text) {
    request_head_t head;
    auto lines = str::split(text, '\n');
    if (lines.empty()) {
        return std::nullopt;
    }
    const auto first = str::split(str::trim(lines[0]), ' ');
    if (first.size() != 3) {
        return std::nullopt;
    }
    head.m_method = std::string(first[0]);
    head.m_target = std::string(first[1]);
    head.m_version = std::string(first[2]);
    for (size_t i = 1; i < lines.size(); ++i) {
        const auto line = str::trim(lines[i]);
        if (line.empty()) {
            continue;
        }
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return std::nullopt;
        }
        head.m_headers.emplace_back(std::string(str::trim(line.substr(0, colon))),
                                    std::string(str::trim(line.substr(colon + 1))));
    }
    return head;
}

std::optional<std::pair<std::string, uint16_t>> split_host_port(std::string_view authority, uint16_t default_port) {
    auto url = str::parse_url(std::string("x://") + std::string(authority));
    if (!url) {
        return std::nullopt;
    }
    return std::make_pair(url->m_host, url->m_port ? url->m_port : default_port);
}

} // namespace

struct http_socks_bridge_t::impl_t : std::enable_shared_from_this<impl_t> {
    asio::io_context& m_io;
    socks_proxy_t m_proxy;
    std::string m_token;
    std::string m_expected_auth;
    tcp::acceptor m_acceptor;
    std::vector<std::weak_ptr<tcp::socket>> m_sockets; // только в потоке m_io
    std::atomic<uint16_t> m_port{0};
    std::atomic<bool> m_stopped{false};

    impl_t(asio::io_context& io, socks_proxy_t proxy, std::string token)
        : m_io(io), m_proxy(std::move(proxy)), m_token(std::move(token)),
          m_expected_auth("Basic " + base64("ph:" + m_token)), m_acceptor(io) {}

    void track(const std::shared_ptr<tcp::socket>& socket) {
        std::erase_if(m_sockets, [](const auto& w) { return w.expired(); });
        m_sockets.push_back(socket);
    }

    awaitable<void> handle(tcp::socket raw_client) {
        auto self = shared_from_this();
        auto client = std::make_shared<tcp::socket>(std::move(raw_client));
        track(client);
        asio::streambuf buffer(k_max_head);
        auto [ec, n] = co_await asio::async_read_until(*client, buffer, "\r\n\r\n", use_nothrow);
        if (ec || m_stopped) {
            co_return;
        }
        const std::string head_text(static_cast<const char*>(buffer.data().data()), n);
        buffer.consume(n);
        auto head = parse_head(head_text);
        if (!head) {
            co_await reply(*client, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
            co_return;
        }

        const auto auth = std::ranges::find_if(head->m_headers, [](const auto& h) {
            return str::iequals(h.first, "Proxy-Authorization");
        });
        if (auth == head->m_headers.end() || auth->second != m_expected_auth) {
            co_await reply(*client, "HTTP/1.1 407 Proxy Authentication Required\r\n"
                                    "Proxy-Authenticate: Basic realm=\"pshonhub\"\r\n"
                                    "Content-Length: 0\r\nConnection: close\r\n\r\n");
            co_return;
        }

        const bool is_connect = str::iequals(head->m_method, "CONNECT");
        std::string host;
        uint16_t port = 0;
        std::string forward_head;
        if (is_connect) {
            auto hp = split_host_port(head->m_target, 443);
            if (!hp) {
                co_await reply(*client, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
                co_return;
            }
            std::tie(host, port) = *hp;
        } else {
            auto url = str::parse_url(head->m_target);
            if (!url || url->m_scheme != "http") {
                co_await reply(*client, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
                co_return;
            }
            host = url->m_host;
            port = url->effective_port();
            // Переписываем запрос в origin-form и убираем заголовки, предназначенные прокси.
            forward_head = std::format("{} {} {}\r\n", head->m_method, url->m_target, head->m_version);
            for (const auto& [name, value] : head->m_headers) {
                if (str::istarts_with(name, "Proxy-")) {
                    continue;
                }
                forward_head += std::format("{}: {}\r\n", name, value);
            }
            forward_head += "\r\n";
        }

        auto upstream = co_await tcp_connect(host, port, m_proxy, k_connect_timeout);
        if (m_stopped) {
            co_return;
        }
        if (!upstream) {
            log::warn(k_log, "{}:{} via socks failed: {}", host, port, upstream.error().m_message);
            co_await reply(*client, "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            co_return;
        }
        log::trace(k_log, "tunnel {}:{}", host, port);
        auto server = std::make_shared<tcp::socket>(std::move(*upstream));
        track(server);
        if (is_connect) {
            co_await reply(*client, "HTTP/1.1 200 Connection established\r\n\r\n");
        } else {
            co_await asio::async_write(*server, asio::buffer(forward_head), use_nothrow);
        }
        // Данные, прочитанные вместе с заголовком (тело запроса или начало TLS).
        if (buffer.size() > 0) {
            co_await asio::async_write(*server, buffer.data(), use_nothrow);
            buffer.consume(buffer.size());
        }
        using namespace asio::experimental::awaitable_operators;
        co_await (pump(*client, *server) && pump(*server, *client));
    }

    awaitable<void> accept_loop() {
        auto self = shared_from_this();
        while (!m_stopped) {
            auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
            if (ec) {
                if (m_stopped) {
                    break;
                }
                continue;
            }
            asio::co_spawn(m_io, handle(std::move(socket)), asio::detached);
        }
    }
};

http_socks_bridge_t::http_socks_bridge_t(asio::io_context& io, socks_proxy_t proxy, std::string token)
    : m_impl(std::make_shared<impl_t>(io, std::move(proxy), std::move(token))) {}

http_socks_bridge_t::~http_socks_bridge_t() {
    stop();
}

uint16_t http_socks_bridge_t::start() {
    auto impl = m_impl;
    std::promise<uint16_t> started;
    auto future = started.get_future();
    asio::post(impl->m_io, [impl, &started] {
        try {
            const tcp::endpoint endpoint(asio::ip::address_v4::loopback(), 0);
            impl->m_acceptor.open(endpoint.protocol());
            impl->m_acceptor.bind(endpoint);
            impl->m_acceptor.listen();
            impl->m_port = impl->m_acceptor.local_endpoint().port();
            asio::co_spawn(impl->m_io, impl->accept_loop(), asio::detached);
            started.set_value(impl->m_port);
        } catch (const std::exception& e) {
            log::error(k_log, "cannot start bridge: {}", e.what());
            started.set_value(0);
        }
    });
    return future.get();
}

void http_socks_bridge_t::stop() {
    if (!m_impl || m_impl->m_stopped.exchange(true)) {
        return;
    }
    auto impl = m_impl;
    asio::post(impl->m_io, [impl] {
        boost::system::error_code ec;
        impl->m_acceptor.close(ec);
        // Закрываем активные туннели: это немедленно выводит mpv из зависшего чтения по HTTP.
        for (const auto& weak : impl->m_sockets) {
            if (auto socket = weak.lock()) {
                socket->close(ec);
            }
        }
        impl->m_sockets.clear();
    });
}

std::string http_socks_bridge_t::proxy_url() const {
    return std::format("http://ph:{}@127.0.0.1:{}", m_impl->m_token, m_impl->m_port.load());
}

uint16_t http_socks_bridge_t::port() const {
    return m_impl->m_port;
}

} // namespace ph::net
