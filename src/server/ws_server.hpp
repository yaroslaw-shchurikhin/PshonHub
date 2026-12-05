#pragma once

#include "room/service.hpp"

#include <boost/asio/io_context.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace ph::server {

struct server_config_t {
    std::string m_listen_address = "0.0.0.0";
    uint16_t m_port = 8787;
    std::string m_tls_cert; // PEM; пусто — без TLS (рекомендуется TLS на обратном прокси)
    std::string m_tls_key;
    bool m_trust_forwarded_for = false; // доверять X-Forwarded-For (только за своим прокси)
    size_t m_max_write_queue = 512;     // медленный клиент отключается при переполнении
    std::filesystem::path m_data_dir = "data"; // каталог данных: assets/ — изображения фонов
    uint64_t m_asset_quota_bytes = 2ull * 1024 * 1024 * 1024;
    int64_t m_asset_gc_interval_ms = 10 * 60'000;
    size_t m_api_calls_per_minute = 12;  // загрузок с одного IP в минуту
    bool m_allow_private_fetch = false; // только для тестов: разрешить загрузку с локальных адресов
    room::service_config_t m_service;
};

// WebSocket-сервер поверх room::service_t. Весь ввод-вывод и логика выполняются в одном
// потоке io_context, поэтому синхронизация не требуется.
class ws_server_t {
public:
    ws_server_t(boost::asio::io_context& io, server_config_t config);
    ~ws_server_t();

    // Возвращает фактический порт (полезно при port = 0 в тестах).
    uint16_t start();
    void stop();
    // Сохранить состояние постоянных комнат (очередь и позицию). Вызывать в потоке io_context —
    // например, из обработчика сигнала перед stop().
    void flush_state();

private:
    struct impl_t;
    std::shared_ptr<impl_t> m_impl;
};

} // namespace ph::server
