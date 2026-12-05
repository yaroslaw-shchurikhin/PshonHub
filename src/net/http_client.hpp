#pragma once

#include "core/cancel.hpp"
#include "core/result.hpp"
#include "net/proxy.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace boost::asio::ssl {
class context;
}

namespace ph::net {

struct http_request_t {
    std::string m_method = "GET"; // GET или POST (редиректы — только для GET)
    std::string m_url;
    std::string m_body;
    std::string m_content_type;
    std::optional<socks_proxy_t> m_proxy;
    std::vector<std::pair<std::string, std::string>> m_headers;
    size_t m_max_body = 16 * 1024 * 1024;
    std::chrono::milliseconds m_timeout{30'000};
    int m_max_redirects = 5;
    // Защита от SSRF: проверка адресов (в т.ч. после редиректов) и разрешённые порты (пусто — любые).
    std::function<bool(const boost::asio::ip::address&)> m_address_filter;
    std::vector<uint16_t> m_allowed_ports;
    bool m_https_only = false;
    std::function<bool(std::string_view chunk)> m_on_body;
    std::function<void(uint64_t received, uint64_t total)> m_on_progress;
};

struct http_response_t {
    unsigned m_status = 0;
    std::string m_body;
    std::string m_content_type;
    std::string m_final_url;
    std::vector<std::string> m_redirects; // адреса, через которые прошли перенаправления (по порядку)
    std::vector<std::pair<std::string, std::string>> m_headers;
    uint64_t m_received = 0;
};

// Простой асинхронный HTTP/1.1 GET-клиент (HTTP и HTTPS, редиректы, SOCKS5).
class http_client_t {
public:
    explicit http_client_t(boost::asio::io_context& io);
    ~http_client_t();

    boost::asio::awaitable<result_t<http_response_t>> get(http_request_t request);

    // Вызов из любого потока; обработчик выполняется в потоке io_context.
    void get_async(http_request_t request, cancel_token_t cancel,
                   std::function<void(result_t<http_response_t>)> on_done);

    // Блокирующий вызов для рабочих потоков (не для потока io_context).
    result_t<http_response_t> get_blocking(http_request_t request, const cancel_token_t& cancel);

private:
    boost::asio::io_context& m_io;
    std::shared_ptr<boost::asio::ssl::context> m_tls;
};

} // namespace ph::net
