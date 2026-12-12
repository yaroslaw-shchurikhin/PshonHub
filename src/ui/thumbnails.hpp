#pragma once

#include "core/cancel.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "net/http_client.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace ph::ui {

struct thumbnail_t {
    uint64_t m_texture = 0;
    int m_width = 0;
    int m_height = 0;
};

// Асинхронный кэш миниатюр с ограничением по количеству (LRU).
class thumbnail_cache_t {
public:
    using proxy_provider_t = std::function<std::optional<net::socks_proxy_t>()>;

    thumbnail_cache_t(net::http_client_t& http, worker_pool_t& pool, task_queue_t& main, proxy_provider_t proxy);
    ~thumbnail_cache_t();

    // Возвращает готовую миниатюру или nullptr (загрузка запускается при первом обращении).
    const thumbnail_t* get(const std::string& url);
    void cancel();
    void clear();

private:
    struct entry_t {
        thumbnail_t m_thumb;
        bool m_pending = true;
        bool m_failed = false;
        std::list<std::string>::iterator m_lru;
    };

    void start(const std::string& url, bool allow_proxy = true);
    void finish(const std::string& url, std::vector<unsigned char> rgba, int width, int height);
    void evict();
    void pump_queue();

    net::http_client_t& m_http;
    worker_pool_t& m_pool;
    task_queue_t& m_main;
    proxy_provider_t m_proxy;
    std::unordered_map<std::string, entry_t> m_entries;
    std::list<std::string> m_lru;
    std::list<std::string> m_waiting;
    int m_in_flight = 0;
    cancel_source_t m_cancel;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace ph::ui
