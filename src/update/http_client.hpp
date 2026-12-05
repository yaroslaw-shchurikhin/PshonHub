#pragma once

#include "net/proxy.hpp"

#include <pshon/updater/http.hpp>

#include <optional>
#include <stop_token>
#include <string>

namespace ph::update {

class updater_http_client_t final : public pshon::updater::http_client_i {
public:
    updater_http_client_t(std::optional<net::socks_proxy_t> proxy, std::string user_agent);

    pshon::updater::http_reply_t get(const pshon::updater::http_request_t& request,
                                     const pshon::updater::http_sink_t* sink, std::stop_token stop) override;

private:
    std::optional<net::socks_proxy_t> m_proxy;
    std::string m_user_agent;
};

} // namespace ph::update
