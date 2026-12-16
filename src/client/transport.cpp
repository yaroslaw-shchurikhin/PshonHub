#include "client/transport.hpp"

#include "core/time.hpp"
#include "net/ws_client.hpp"
#include "room/service.hpp"

namespace ph::client {

namespace {

using asset_lookup_fn_t = std::function<std::optional<std::pair<uint32_t, uint32_t>>(std::string_view)>;

// Флаг жизни: колбэки, отложенные в очередь, не должны обращаться к уничтоженному объекту.
using alive_t = std::shared_ptr<bool>;

class ws_transport_t final : public transport_t {
public:
    ws_transport_t(boost::asio::io_context& io, task_queue_t& main, std::string url,
                   std::optional<net::socks_proxy_t> proxy, callbacks_t callbacks)
        : m_main(main), m_url(std::move(url)), m_proxy(std::move(proxy)), m_callbacks(std::move(callbacks)),
          m_alive(std::make_shared<bool>(true)),
          m_client(io, make_ws_callbacks()) {}

    ~ws_transport_t() override { *m_alive = false; }

    void open() override { m_client.connect(m_url, m_proxy); }
    void send(std::string text) override { m_client.send(std::move(text)); }
    void close() override { m_client.close(); }

private:
    net::ws_client_t::callbacks_t make_ws_callbacks() {
        net::ws_client_t::callbacks_t cb;
        // На сетевом потоке не обращаемся к this: объект может уничтожаться в GUI-потоке.
        task_queue_t* main = &m_main;
        cb.m_on_open = [this, main, alive = m_alive] {
            main->post([this, alive] {
                if (*alive && m_callbacks.m_on_open) {
                    m_callbacks.m_on_open();
                }
            });
        };
        cb.m_on_message = [this, main, alive = m_alive](std::string text) {
            main->post([this, alive, text = std::move(text)]() mutable {
                if (*alive && m_callbacks.m_on_message) {
                    m_callbacks.m_on_message(std::move(text));
                }
            });
        };
        cb.m_on_close = [this, main, alive = m_alive](std::string reason) {
            main->post([this, alive, reason = std::move(reason)]() mutable {
                if (*alive && m_callbacks.m_on_close) {
                    m_callbacks.m_on_close(std::move(reason));
                }
            });
        };
        return cb;
    }

    task_queue_t& m_main;
    std::string m_url;
    std::optional<net::socks_proxy_t> m_proxy;
    callbacks_t m_callbacks;
    alive_t m_alive;
    net::ws_client_t m_client;
};

class local_transport_t final : public transport_t {
public:
    local_transport_t(task_queue_t& main, callbacks_t callbacks, asset_lookup_fn_t lookup)
        : m_main(main), m_callbacks(std::move(callbacks)), m_alive(std::make_shared<bool>(true)),
          m_service(std::make_unique<room::service_t>(local_config(), room::make_openssl_crypto())) {
        if (lookup) {
            m_service->set_asset_lookup([lookup = std::move(lookup)](std::string_view id) -> std::optional<room::asset_meta_t> {
                if (auto size = lookup(id)) {
                    return room::asset_meta_t{size->first, size->second};
                }
                return std::nullopt;
            });
        }
    }

    ~local_transport_t() override { *m_alive = false; }

    void open() override {
        m_service->connect(k_session, "local", time::steady_us());
        m_main.post([this, alive = m_alive] {
            if (*alive && m_callbacks.m_on_open) {
                m_callbacks.m_on_open();
            }
        });
    }

    void send(std::string text) override {
        m_service->message(k_session, text, time::steady_us());
        deliver();
    }

    void close() override { m_service->disconnect(k_session, time::steady_us()); }

    void tick(int64_t now_us) override {
        m_service->tick(now_us);
        deliver();
    }

    bool is_local() const override { return true; }

private:
    static room::service_config_t local_config() {
        room::service_config_t config;
        config.m_message_rate = 1000;
        config.m_message_burst = 1000;
        config.m_unix_seconds = [] { return time::system_ms() / 1000; };
        return config;
    }

    // Доставка асинхронно, чтобы обработчик ответа не выполнялся внутри send().
    void deliver() {
        for (auto& out : m_service->take_outbound()) {
            m_main.post([this, alive = m_alive, text = std::move(out.m_text)]() mutable {
                if (*alive && m_callbacks.m_on_message) {
                    m_callbacks.m_on_message(std::move(text));
                }
            });
        }
        (void)m_service->take_closures();
    }

    static constexpr room::session_id_t k_session = 1;
    task_queue_t& m_main;
    callbacks_t m_callbacks;
    alive_t m_alive;
    std::unique_ptr<room::service_t> m_service;
};

} // namespace

std::unique_ptr<transport_t> make_ws_transport(boost::asio::io_context& io, task_queue_t& main, std::string url,
                                               std::optional<net::socks_proxy_t> proxy,
                                               transport_t::callbacks_t callbacks) {
    return std::make_unique<ws_transport_t>(io, main, std::move(url), std::move(proxy), std::move(callbacks));
}

std::unique_ptr<transport_t> make_local_transport(task_queue_t& main, transport_t::callbacks_t callbacks,
                                                  asset_lookup_fn_t asset_lookup) {
    return std::make_unique<local_transport_t>(main, std::move(callbacks), std::move(asset_lookup));
}

} // namespace ph::client
