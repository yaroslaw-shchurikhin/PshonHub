#pragma once

#include "core/task_queue.hpp"
#include "net/proxy.hpp"

#include <boost/asio/io_context.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace ph::room {
class service_t;
}

namespace ph::client {

// Канал до сервера комнат. Колбэки всегда вызываются в GUI-потоке (через task_queue).
class transport_t {
public:
    struct callbacks_t {
        std::function<void()> m_on_open;
        std::function<void(std::string)> m_on_message;
        std::function<void(std::string reason)> m_on_close;
    };

    virtual ~transport_t() = default;
    virtual void open() = 0;
    virtual void send(std::string text) = 0;
    virtual void close() = 0;
    virtual void tick(int64_t now_us) { (void)now_us; }
    virtual bool is_local() const { return false; }
};

std::unique_ptr<transport_t> make_ws_transport(boost::asio::io_context& io, task_queue_t& main, std::string url,
                                               std::optional<net::socks_proxy_t> proxy,
                                               transport_t::callbacks_t callbacks);

// Сервер комнат внутри процесса: режим без сети (один участник) и тесты.
// asset_lookup — проверка изображений фона (в локальном режиме это кэш клиента).
std::unique_ptr<transport_t> make_local_transport(
    task_queue_t& main, transport_t::callbacks_t callbacks,
    std::function<std::optional<std::pair<uint32_t, uint32_t>>(std::string_view id)> asset_lookup = {});

} // namespace ph::client
