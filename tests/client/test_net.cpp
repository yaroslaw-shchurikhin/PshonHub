#include "net/connect.hpp"
#include "net/http_bridge.hpp"
#include "net/http_client.hpp"
#include "test_support.hpp"
#include "update/http_client.hpp"

#include <boost/beast/core/detail/base64.hpp>
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <future>
#include <stop_token>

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

TEST_CASE("http client streams the body to a callback and reports headers") {
    io_thread_t io;
    echo_server_t http_target(io.io(), true);
    net::http_client_t http(io.io());
    net::http_request_t request;
    request.m_url = "http://127.0.0.1:" + std::to_string(http_target.port()) + "/package.zip";
    std::string streamed;
    uint64_t last_received = 0;
    uint64_t total = 0;
    request.m_on_body = [&](std::string_view chunk) {
        streamed.append(chunk);
        return true;
    };
    request.m_on_progress = [&](uint64_t received, uint64_t size) {
        last_received = received;
        total = size;
    };
    auto response = http.get_blocking(request, {});
    REQUIRE(response);
    CHECK(response->m_status == 200);
    CHECK(response->m_body.empty());
    CHECK(streamed == "hello through proxy");
    CHECK(response->m_received == streamed.size());
    CHECK(last_received == streamed.size());
    CHECK(total == streamed.size());
    const auto type = std::ranges::find_if(response->m_headers, [](const auto& h) { return h.first == "content-type"; });
    REQUIRE(type != response->m_headers.end());
    CHECK(type->second == "text/plain");
}

TEST_CASE("http client stops when the body consumer refuses data") {
    io_thread_t io;
    echo_server_t http_target(io.io(), true);
    net::http_client_t http(io.io());
    net::http_request_t request;
    request.m_url = "http://127.0.0.1:" + std::to_string(http_target.port()) + "/package.zip";
    request.m_on_body = [](std::string_view) { return false; };
    auto response = http.get_blocking(request, {});
    REQUIRE_FALSE(response);
    CHECK(response.error().m_code == errc_t::cancelled);
}

TEST_CASE("http client in https-only mode rejects plain http") {
    io_thread_t io;
    echo_server_t http_target(io.io(), true);
    net::http_client_t http(io.io());
    net::http_request_t request;
    request.m_url = "http://127.0.0.1:" + std::to_string(http_target.port()) + "/";
    request.m_https_only = true;
    auto response = http.get_blocking(request, {});
    REQUIRE_FALSE(response);
    CHECK(response.error().m_code == errc_t::permission_denied);
    CHECK(http_target.last_request().empty());
}

TEST_CASE("updater http client accepts only https and honours cancellation") {
    update::updater_http_client_t client(std::nullopt, "PshonHub/test");
    pshon::updater::http_request_t request;
    request.m_url = "http://127.0.0.1:9/releases/latest";
    auto reply = client.get(request, nullptr, {});
    CHECK(reply.m_status == 0);
    CHECK(reply.m_error != 0);
    CHECK(reply.m_error_text.find("insecure") != std::string::npos);
    CHECK_FALSE(reply.m_cancelled);

    std::stop_source stop;
    stop.request_stop();
    reply = client.get(request, nullptr, stop.get_token());
    CHECK(reply.m_cancelled);
    CHECK(reply.m_error == 0);
}

TEST_CASE("http client streams bodies above the buffered limit and rejects them when buffered") {
    io_thread_t io;
    tcp::acceptor acceptor(io.io(), tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    constexpr size_t k_size = 9 * 1024 * 1024;
    asio::co_spawn(
        io.io(),
        [&]() -> asio::awaitable<void> {
            while (true) {
                auto [ec, socket] = co_await acceptor.async_accept(use_nothrow);
                if (ec) {
                    co_return;
                }
                std::array<char, 4096> request{};
                co_await socket.async_read_some(asio::buffer(request), use_nothrow);
                const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(k_size) +
                                         "\r\nConnection: close\r\n\r\n";
                co_await asio::async_write(socket, asio::buffer(head), use_nothrow);
                const std::string block(64 * 1024, 'x');
                for (size_t sent = 0; sent < k_size; sent += block.size()) {
                    if (auto [wec, n] = co_await asio::async_write(socket, asio::buffer(block), use_nothrow); wec) {
                        break;
                    }
                }
            }
        },
        asio::detached);
    net::http_client_t http(io.io());
    net::http_request_t request;
    request.m_url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()) + "/package.zip";
    request.m_max_body = 1024;
    uint64_t streamed = 0;
    request.m_on_body = [&](std::string_view chunk) {
        streamed += chunk.size();
        return true;
    };
    auto response = http.get_blocking(request, {});
    REQUIRE(response);
    CHECK(streamed == k_size);
    CHECK(response->m_received == k_size);

    request.m_on_body = nullptr;
    response = http.get_blocking(request, {});
    REQUIRE_FALSE(response);
    CHECK(response.error().m_code == errc_t::limit_exceeded);
    io.run_sync([&] { acceptor.close(); });
}

TEST_CASE("http bridge stop closes active tunnels") {
    io_thread_t io;
    tcp::acceptor silent_target(io.io(), tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    std::shared_ptr<tcp::socket> held;
    asio::co_spawn(
        io.io(),
        [&]() -> asio::awaitable<void> {
            auto [ec, socket] = co_await silent_target.async_accept(use_nothrow);
            if (!ec) {
                held = std::make_shared<tcp::socket>(std::move(socket));
            }
        },
        asio::detached);

    fake_socks_server_t socks(io.io());
    net::socks_proxy_t proxy;
    proxy.m_port = socks.port();
    net::http_socks_bridge_t bridge(io.io(), proxy, "tok123");
    const uint16_t port = bridge.start();
    REQUIRE(port != 0);

    namespace b64 = boost::beast::detail::base64;
    std::string auth(b64::encoded_size(10), '\0');
    auth.resize(b64::encode(auth.data(), "ph:tok123", 9));

    auto client = run_coro(io.io(), net::tcp_connect("127.0.0.1", port, std::nullopt, std::chrono::seconds(5)));
    REQUIRE(client);
    const std::string head = "CONNECT 127.0.0.1:" + std::to_string(silent_target.local_endpoint().port()) +
                             " HTTP/1.1\r\nProxy-Authorization: Basic " + auth + "\r\n\r\n";
    const std::string established = "HTTP/1.1 200 Connection established\r\n\r\n";
    CHECK(roundtrip(io.io(), *client, head, established.size()) == established);

    // Чтение из туннеля блокируется (удалённая сторона молчит), пока bridge.stop() не закроет туннель.
    const auto t0 = std::chrono::steady_clock::now();
    std::promise<boost::system::error_code> read_done;
    auto read_future = read_done.get_future();
    std::array<char, 64> buf{};
    asio::post(io.io(), [&] {
        client->async_read_some(asio::buffer(buf),
                                [&](const boost::system::error_code& ec, size_t) { read_done.set_value(ec); });
    });
    bridge.stop();
    REQUIRE(read_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(read_future.get());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));

    io.run_sync([&] {
        boost::system::error_code ec;
        client->close(ec);
        if (held) {
            held->close(ec);
            held.reset();
        }
        silent_target.close(ec);
    });
}

TEST_CASE("HTTP rejects malformed, interrupted and oversized loopback replies") {
    io_thread_t io;
    net::http_client_t client(io.io());
    auto fetch = [&](std::string wire) {
        echo_server_t server(io.io(), true, std::move(wire));
        net::http_request_t request;
        request.m_url = "http://127.0.0.1:" + std::to_string(server.port()) + "/";
        request.m_max_body = 3;
        request.m_max_redirects = 1;
        return client.get_blocking(request, {});
    };
    for (const auto* wire : {"invalid\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nab",
                             "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n"}) {
        auto result = fetch(wire);
        REQUIRE_FALSE(result);
        CHECK(result.error().m_code == errc_t::network);
    }
    auto oversized = fetch("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nab\r\n2\r\ncd\r\n0\r\n\r\n");
    REQUIRE_FALSE(oversized);
    CHECK(oversized.error().m_code == errc_t::limit_exceeded);
    auto valid = fetch("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc");
    REQUIRE(valid);
    CHECK(valid->m_body == "abc");
}

TEST_CASE("HTTP times out awaiting loopback response headers") {
    io_thread_t io;
    tcp::acceptor silent(io.io(), tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    net::http_client_t client(io.io());
    net::http_request_t request;
    request.m_url = "http://127.0.0.1:" + std::to_string(silent.local_endpoint().port()) + "/";
    request.m_timeout = std::chrono::milliseconds(250);
    auto result = client.get_blocking(request, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().m_code == errc_t::timeout);
}
