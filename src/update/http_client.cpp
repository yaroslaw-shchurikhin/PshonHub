#include "update/http_client.hpp"

#include "core/cancel.hpp"
#include "core/result.hpp"
#include "net/http_client.hpp"

#include <boost/asio/io_context.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace ph::update {

namespace updater = pshon::updater;

updater_http_client_t::updater_http_client_t(std::optional<net::socks_proxy_t> proxy, std::string user_agent)
    : m_proxy(std::move(proxy)), m_user_agent(std::move(user_agent)) {}

updater::http_reply_t updater_http_client_t::get(const updater::http_request_t& request,
                                                 const updater::http_sink_t* sink, std::stop_token stop) {
    updater::http_reply_t reply;
    if (stop.stop_requested()) {
        reply.m_cancelled = true;
        return reply;
    }
    net::http_request_t req;
    req.m_url = request.m_url;
    req.m_proxy = m_proxy;
    req.m_https_only = true;
    req.m_max_body = static_cast<size_t>(
        std::min<uint64_t>(request.m_max_body, std::numeric_limits<size_t>::max()));
    req.m_headers.emplace_back("User-Agent", m_user_agent);
    req.m_headers.insert(req.m_headers.end(), request.m_headers.begin(), request.m_headers.end());
    bool streamed = false;
    bool sink_failed = false;
    if (sink && sink->m_write) {
        req.m_on_progress = [&streamed, sink](uint64_t received, uint64_t total) {
            streamed = true;
            if (sink->m_progress) {
                sink->m_progress(received, total);
            }
        };
        req.m_on_body = [&sink_failed, &stop, sink](std::string_view chunk) {
            if (stop.stop_requested()) {
                return false;
            }
            if (!sink->m_write(chunk.data(), chunk.size())) {
                sink_failed = true;
                return false;
            }
            return true;
        };
    }

    cancel_source_t cancel;
    std::stop_callback on_stop(stop, [&cancel] { cancel.cancel(); });
    boost::asio::io_context io;
    net::http_client_t http(io);
    result_t<net::http_response_t> result;
    http.get_async(std::move(req), cancel.token(),
                   [&result](result_t<net::http_response_t> response) { result = std::move(response); });
    io.run();

    if (!result) {
        const error_t& error = result.error();
        if (streamed) {
            reply.m_status = 200;
        }
        if (sink_failed) {
            reply.m_error = 1;
            reply.m_error_text = "cannot write the downloaded data";
        } else if (stop.stop_requested() || error.m_code == errc_t::cancelled) {
            reply.m_cancelled = true;
        } else if (error.m_code == errc_t::limit_exceeded) {
            reply.m_too_large = true;
        } else {
            reply.m_timeout = error.m_code == errc_t::timeout;
            reply.m_error = 1;
            reply.m_error_text = error.m_message;
        }
        return reply;
    }
    reply.m_status = static_cast<int32_t>(result->m_status);
    reply.m_body = std::move(result->m_body);
    reply.m_received = result->m_received;
    for (auto& [name, value] : result->m_headers) {
        reply.m_headers[name] = std::move(value);
    }
    return reply;
}

} // namespace ph::update
