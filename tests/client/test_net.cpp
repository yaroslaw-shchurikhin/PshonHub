#include "net/connect.hpp"
#include "net/http_bridge.hpp"
#include "net/http_client.hpp"
#include "test_support.hpp"

#include <boost/beast/core/detail/base64.hpp>
#include <doctest/doctest.h>

#include <future>

using namespace ph;
using namespace ph::test;

namespace {

template <typename T>
T run_coro(asio::io_context& io, asio::awaitable<T> coro) {
    std::promise<T> promise;
    auto future = promise.get_future();
    asio::co_spawn(io, std::move(coro), [&](std::exception_ptr e, T value) {
        if (e) {
            promise.set_exception(e);
        } else {
            promise.set_value(std::move(value));
        }
    });
    return future.get();
}

std::string roundtrip(asio::io_context& io, tcp::socket& socket, std::string text, size_t expect) {
    return run_coro<std::string>(io, [&]() -> asio::awaitable<std::string> {
        co_await asio::async_write(socket, asio::buffer(text), use_nothrow);
        std::string out(expect, '\0');
        auto [ec, n] = co_await asio::async_read(socket, asio::buffer(out), use_nothrow);
        out.resize(n);
        co_return out;
    }());
}

} // namespace

TEST_CASE("tcp_connect through SOCKS5 with domain name and auth") {
    io_thread_t io;
    echo_server_t echo(io.io());
    fake_socks_server_t socks(io.io(), "user", "secret");

    net::socks_proxy_t proxy;
    proxy.m_host = "127.0.0.1";
    proxy.m_port = socks.port();
    proxy.m_user = "user";
    proxy.m_password = "secret";
    auto socket = run_coro(io.io(), net::tcp_connect("localhost", echo.port(), proxy, std::chrono::seconds(5)));
    REQUIRE(socket);
    CHECK(socks.last_host() == "localhost"); // имя разрешено на стороне прокси
    CHECK(roundtrip(io.io(), *socket, "ping", 4) == "ping");
    io.run_sync([&] { socket->close(); });

    proxy.m_password = "wrong";
    auto denied = run_coro(io.io(), net::tcp_connect("localhost", echo.port(), proxy, std::chrono::seconds(5)));
    CHECK_FALSE(denied);
}

TEST_CASE("tcp_connect reports unreachable proxy") {
    io_thread_t io;
    net::socks_proxy_t proxy;
    proxy.m_host = "127.0.0.1";
    proxy.m_port = 1; // никто не слушает
    auto socket = run_coro(io.io(), net::tcp_connect("example.com", 80, proxy, std::chrono::seconds(3)));
    CHECK_FALSE(socket);
}

TEST_CASE("http bridge tunnels CONNECT and plain HTTP via SOCKS5, rejects without token") {
    io_thread_t io;
    echo_server_t echo(io.io());
    echo_server_t http_target(io.io(), true);
    fake_socks_server_t socks(io.io());
    net::socks_proxy_t proxy;
    proxy.m_port = socks.port();
    net::http_socks_bridge_t bridge(io.io(), proxy, "tok123");
    const uint16_t port = bridge.start();
    REQUIRE(port != 0);
    CHECK(bridge.proxy_url() == "http://ph:tok123@127.0.0.1:" + std::to_string(port));

    namespace b64 = boost::beast::detail::base64;
    std::string auth(b64::encoded_size(10), '\0');
    auth.resize(b64::encode(auth.data(), "ph:tok123", 9));

    const auto connect_bridge = [&] {
        return run_coro(io.io(), net::tcp_connect("127.0.0.1", port, std::nullopt, std::chrono::seconds(5)));
    };

    auto s1 = connect_bridge();
    REQUIRE(s1);
    const std::string no_auth = roundtrip(io.io(), *s1, "CONNECT 127.0.0.1:1 HTTP/1.1\r\nHost: x\r\n\r\n", 12);
    CHECK(no_auth.starts_with("HTTP/1.1 407"));

    auto s2 = connect_bridge();
    REQUIRE(s2);
    const std::string head = "CONNECT localhost:" + std::to_string(echo.port()) +
                             " HTTP/1.1\r\nProxy-Authorization: Basic " + auth + "\r\n\r\n";
    const std::string established = "HTTP/1.1 200 Connection established\r\n\r\n";
    CHECK(roundtrip(io.io(), *s2, head, established.size()) == established);
    CHECK(roundtrip(io.io(), *s2, "tunnel-data", 11) == "tunnel-data");

    auto s3 = connect_bridge();
    REQUIRE(s3);
    const std::string get = "GET http://localhost:" + std::to_string(http_target.port()) +
                            "/path?q=1 HTTP/1.1\r\nHost: localhost\r\nProxy-Authorization: Basic " + auth + "\r\n\r\n";
    const std::string response = roundtrip(io.io(), *s3, get, 200);
    CHECK(response.find("hello through proxy") != std::string::npos);
    CHECK(http_target.last_request().starts_with("GET /path?q=1 HTTP/1.1"));
    CHECK(http_target.last_request().find("Proxy-Authorization") == std::string::npos);
    io.run_sync([&] {
        s1->close();
        s2->close();
        s3->close();
    });
    bridge.stop();
}

TEST_CASE("http client GET via SOCKS5") {
    io_thread_t io;
    echo_server_t http_target(io.io(), true);
    fake_socks_server_t socks(io.io());
    net::http_client_t http(io.io());
    net::http_request_t request;
    request.m_url = "http://localhost:" + std::to_string(http_target.port()) + "/thumb.jpg";
    request.m_proxy = net::socks_proxy_t{"127.0.0.1", socks.port(), {}, {}};
    auto response = http.get_blocking(request, {});
    REQUIRE(response);
    CHECK(response->m_status == 200);
    CHECK(response->m_body == "hello through proxy");
    CHECK(socks.connections() == 1);
}

TEST_CASE("http client cancellation") {
    io_thread_t io;
    // Сервер принимает соединение, но не отвечает.
    tcp::acceptor silent(io.io(), tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    std::shared_ptr<tcp::socket> held;
    silent.async_accept([&](boost::system::error_code, tcp::socket s) { held = std::make_shared<tcp::socket>(std::move(s)); });
    net::http_client_t http(io.io());
    net::http_request_t request;
    request.m_url = "http://127.0.0.1:" + std::to_string(silent.local_endpoint().port()) + "/";
    cancel_source_t cancel;
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        cancel.cancel();
    });
    const auto started = std::chrono::steady_clock::now();
    auto response = http.get_blocking(request, cancel.token());
    canceller.join();
    CHECK_FALSE(response);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    io.run_sync([&] {
        silent.close();
        if (held) {
            held->close();
        }
    });
}
