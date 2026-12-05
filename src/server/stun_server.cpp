#include "server/stun_server.hpp"

#include "core/log.hpp"
#include "core/time.hpp"
#include "net/stun.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <array>
#include <unordered_map>

namespace ph::server {

namespace asio = boost::asio;
using udp = asio::ip::udp;

namespace {

constexpr std::string_view k_log = "stun";
constexpr double k_rate = 20.0;   // запросов в секунду с одного адреса
constexpr double k_burst = 40.0;
constexpr size_t k_max_tracked = 100'000;

struct bucket_t {
    double m_tokens = k_burst;
    int64_t m_refill_ms = 0;
};

} // namespace

struct stun_server_t::impl_t : std::enable_shared_from_this<impl_t> {
    explicit impl_t(asio::io_context& io) : m_socket(io) {}

    asio::awaitable<void> loop() {
        auto self = shared_from_this();
        std::array<uint8_t, 2048> buffer{};
        while (m_socket.is_open()) {
            udp::endpoint from;
            auto [ec, size] = co_await m_socket.async_receive_from(asio::buffer(buffer), from,
                                                                     asio::as_tuple(asio::use_awaitable));
            if (ec == asio::error::operation_aborted || !m_socket.is_open()) {
                break;
            }
            if (ec) {
                continue; // ICMP «порт недоступен» от прошлого ответа и т. п.
            }
            const auto id = net::stun::parse_binding_request(std::span<const uint8_t>(buffer.data(), size));
            if (!id || !allowed(from.address())) {
                continue;
            }
            net::stun::address_t mapped;
            auto address = from.address();
            if (address.is_v6() && address.to_v6().is_v4_mapped()) {
                address = asio::ip::make_address_v4(asio::ip::v4_mapped, address.to_v6());
            }
            mapped.m_port = from.port();
            if (address.is_v4()) {
                const auto bytes = address.to_v4().to_bytes();
                std::copy(bytes.begin(), bytes.end(), mapped.m_bytes.begin());
            } else {
                mapped.m_ipv6 = true;
                const auto bytes = address.to_v6().to_bytes();
                std::copy(bytes.begin(), bytes.end(), mapped.m_bytes.begin());
            }
            const auto response = net::stun::make_binding_response(*id, mapped);
            boost::system::error_code send_ec;
            m_socket.send_to(asio::buffer(response), from, 0, send_ec);
        }
    }

    bool allowed(const asio::ip::address& address) {
        const int64_t now = time::steady_ms();
        if (m_buckets.size() > k_max_tracked) {
            m_buckets.clear(); // защита памяти от перебора адресов
        }
        auto& bucket = m_buckets[address.to_string()];
        if (bucket.m_refill_ms == 0) {
            bucket.m_refill_ms = now;
        }
        bucket.m_tokens = std::min(k_burst, bucket.m_tokens + static_cast<double>(now - bucket.m_refill_ms) / 1000.0 * k_rate);
        bucket.m_refill_ms = now;
        if (bucket.m_tokens < 1) {
            return false;
        }
        bucket.m_tokens -= 1;
        return true;
    }

    udp::socket m_socket;
    std::unordered_map<std::string, bucket_t> m_buckets;
};

stun_server_t::stun_server_t(asio::io_context& io) : m_impl(std::make_shared<impl_t>(io)) {}

stun_server_t::~stun_server_t() {
    stop();
}

uint16_t stun_server_t::start(const std::string& address, uint16_t port) {
    boost::system::error_code ec;
    auto ip = asio::ip::make_address(address, ec);
    if (ec) {
        log::error(k_log, "bad address {}: {}", address, ec.message());
        return 0;
    }
    // 0.0.0.0 — двойной стек: IPv6-сокет принимает и IPv4, если ОС позволяет.
    const bool any_v4 = ip.is_v4() && ip.to_v4().is_unspecified();
    const udp::endpoint endpoint(any_v4 ? asio::ip::address(asio::ip::address_v6::any()) : ip, port);
    m_impl->m_socket.open(endpoint.protocol(), ec);
    if (!ec && any_v4) {
        m_impl->m_socket.set_option(asio::ip::v6_only(false), ec);
    }
    if (!ec) {
        m_impl->m_socket.bind(endpoint, ec);
    }
    if (ec && any_v4) {
        // Без IPv6 в системе — только IPv4.
        boost::system::error_code ignored;
        m_impl->m_socket.close(ignored);
        ec.clear();
        const udp::endpoint v4(asio::ip::address_v4::any(), port);
        m_impl->m_socket.open(v4.protocol(), ec);
        if (!ec) {
            m_impl->m_socket.bind(v4, ec);
        }
    }
    if (ec) {
        log::error(k_log, "cannot listen on UDP {}:{}: {}", address, port, ec.message());
        return 0;
    }
    const uint16_t actual = m_impl->m_socket.local_endpoint().port();
    log::info(k_log, "STUN on UDP port {}", actual);
    asio::co_spawn(m_impl->m_socket.get_executor(), m_impl->loop(), asio::detached);
    return actual;
}

void stun_server_t::stop() {
    if (!m_impl) {
        return;
    }
    boost::system::error_code ec;
    m_impl->m_socket.close(ec);
}

} // namespace ph::server
