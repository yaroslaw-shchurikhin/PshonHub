#include "net/http_client.hpp"

#include "core/strings.hpp"
#include "net/connect.hpp"
#include "net/tls.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>

#include <algorithm>
#include <future>

namespace ph::net {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;

namespace {

constexpr auto use_nothrow = asio::as_tuple(asio::use_awaitable);

template <typename stream_t>
asio::awaitable<result_t<http::response<http::string_body>>> exchange(stream_t& stream, const str::url_t& url,
                                                                      const http_request_t& request) {
    http::request<http::string_body> req{request.m_method == "POST" ? http::verb::post : http::verb::get,
                                         url.m_target, 11};
    req.set(http::field::host, url.m_host);
    req.set(http::field::user_agent, "PshonHub/0.2");
    req.set(http::field::accept_encoding, "identity");
    req.set(http::field::connection, "close");
    for (const auto& [name, value] : request.m_headers) {
        req.set(name, value);
    }
    if (request.m_method == "POST") {
        req.body() = request.m_body;
        req.set(http::field::content_type,
                request.m_content_type.empty() ? std::string("application/octet-stream") : request.m_content_type);
        req.prepare_payload();
    }
    beast::get_lowest_layer(stream).expires_after(request.m_timeout);
    if (auto [ec, n] = co_await http::async_write(stream, req, use_nothrow); ec) {
        co_return make_error(errc_t::network, std::format("http write: {}", ec.message()));
    }
    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(request.m_max_body);
    if (auto [ec, n] = co_await http::async_read(stream, buffer, parser, use_nothrow); ec) {
        if (ec == http::error::body_limit) {
            co_return make_error(errc_t::limit_exceeded, "http: response too large");
        }
        co_return make_error(ec == beast::error::timeout ? errc_t::timeout : errc_t::network,
                             std::format("http read: {}", ec.message()));
    }
    co_return parser.release();
}

std::string resolve_location(const str::url_t& base, std::string_view location) {
    if (location.find("://") != std::string_view::npos) {
        return std::string(location);
    }
    const std::string origin = std::format("{}://{}", base.m_scheme, base.m_port ? base.host_port() : base.m_host);
    if (location.starts_with("//")) {
        return std::format("{}:{}", base.m_scheme, location);
    }
    if (location.starts_with('/')) {
        return origin + std::string(location);
    }
    const auto slash = base.m_target.rfind('/');
    return origin + base.m_target.substr(0, slash + 1) + std::string(location);
}

} // namespace

http_client_t::http_client_t(asio::io_context& io) : m_io(io), m_tls(make_client_tls_context()) {}

http_client_t::~http_client_t() = default;

asio::awaitable<result_t<http_response_t>> http_client_t::get(http_request_t request) {
    std::string current = request.m_url;
    std::vector<std::string> redirects;
    for (int redirect = 0; redirect <= request.m_max_redirects; ++redirect) {
        const auto url = str::parse_url(current);
        if (!url || (url->m_scheme != "http" && url->m_scheme != "https")) {
            co_return make_error(errc_t::invalid_argument, std::format("unsupported url: {}", current));
        }
        if (!request.m_allowed_ports.empty() &&
            std::ranges::find(request.m_allowed_ports, url->effective_port()) == request.m_allowed_ports.end()) {
            co_return make_error(errc_t::permission_denied, std::format("порт {} запрещён", url->effective_port()));
        }
        auto socket = co_await tcp_connect(url->m_host, url->effective_port(), request.m_proxy, request.m_timeout,
                                           request.m_address_filter);
        if (!socket) {
            co_return socket.error();
        }
        result_t<http::response<http::string_body>> response = make_error(errc_t::internal, "not executed");
        if (url->m_scheme == "https") {
            beast::ssl_stream<beast::tcp_stream> stream(beast::tcp_stream(std::move(*socket)), *m_tls);
            if (!SSL_set_tlsext_host_name(stream.native_handle(), url->m_host.c_str())) {
                co_return make_error(errc_t::network, "tls: cannot set SNI");
            }
            stream.set_verify_callback(asio::ssl::host_name_verification(url->m_host));
            beast::get_lowest_layer(stream).expires_after(request.m_timeout);
            if (auto [ec] = co_await stream.async_handshake(asio::ssl::stream_base::client, use_nothrow); ec) {
                co_return make_error(errc_t::network, std::format("tls handshake with {}: {}", url->m_host, ec.message()));
            }
            response = co_await exchange(stream, *url, request);
            beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(2));
            co_await stream.async_shutdown(use_nothrow);
        } else {
            beast::tcp_stream stream(std::move(*socket));
            response = co_await exchange(stream, *url, request);
        }
        if (!response) {
            co_return response.error();
        }
        const unsigned status = response->result_int();
        if (status >= 300 && status < 400 && status != 304 && request.m_method == "GET") {
            const auto location = (*response)[http::field::location];
            if (location.empty()) {
                co_return make_error(errc_t::network, "http: redirect without location");
            }
            current = resolve_location(*url, location);
            redirects.push_back(current);
            continue;
        }
        http_response_t out;
        out.m_status = status;
        out.m_body = std::move(response->body());
        out.m_content_type = std::string((*response)[http::field::content_type]);
        out.m_final_url = current;
        out.m_redirects = std::move(redirects);
        co_return out;
    }
    co_return make_error(errc_t::network, "http: too many redirects");
}

void http_client_t::get_async(http_request_t request, cancel_token_t cancel,
                              std::function<void(result_t<http_response_t>)> on_done) {
    auto signal = std::make_shared<asio::cancellation_signal>();
    auto subscription = std::make_shared<cancel_subscription_t>();
    asio::post(m_io, [this, request = std::move(request), cancel, on_done = std::move(on_done), signal,
                      subscription]() mutable {
        asio::co_spawn(m_io, get(std::move(request)),
                       asio::bind_cancellation_slot(
                           signal->slot(), [on_done = std::move(on_done), signal, subscription](
                                               std::exception_ptr e, result_t<http_response_t> result) {
                               subscription->reset();
                               if (e) {
                                   on_done(make_error(errc_t::cancelled, "request aborted"));
                                   return;
                               }
                               on_done(std::move(result));
                           }));
        *subscription = cancel.on_cancel([this, signal] {
            asio::post(m_io, [signal] { signal->emit(asio::cancellation_type::terminal); });
        });
    });
}

result_t<http_response_t> http_client_t::get_blocking(http_request_t request, const cancel_token_t& cancel) {
    std::promise<result_t<http_response_t>> promise;
    auto future = promise.get_future();
    get_async(std::move(request), cancel, [&promise](result_t<http_response_t> result) {
        promise.set_value(std::move(result));
    });
    auto result = future.get();
    if (cancel.cancelled()) {
        return make_error(errc_t::cancelled, "cancelled");
    }
    return result;
}

} // namespace ph::net
