#pragma once

#include "core/cancel.hpp"
#include "core/image_probe.hpp"
#include "core/result.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "net/http_client.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace ph::client {

struct asset_ref_t {
    std::string m_id; // SHA-256 содержимого
    uint32_t m_width = 0;
    uint32_t m_height = 0;
};

// Ресурсы комнаты (изображения фона): загрузка на сервер по HTTP, скачивание и
// дисковый кэш по хешу содержимого. Файл с данным хешем никогда не меняется, поэтому
// повторно не скачивается. Без сервера (локальный режим) кэш сам служит хранилищем.
class asset_service_t {
public:
    struct endpoint_t {
        std::string m_http_base; // http(s)://host:port, пусто — локальный режим
        std::optional<net::socks_proxy_t> m_proxy;
        std::string m_room;
        std::string m_member;
        std::string m_token;
    };

    using ref_callback_t = std::function<void(result_t<asset_ref_t>)>;
    using path_callback_t = std::function<void(result_t<std::filesystem::path>)>;

    asset_service_t(net::http_client_t& http, worker_pool_t& pool, task_queue_t& main, std::filesystem::path cache_dir,
                    image_limits_t limits = {});
    ~asset_service_t();

    // Адрес и учётные данные текущей комнаты (вызывать при каждом входе/переподключении).
    void set_endpoint(endpoint_t endpoint);

    std::shared_ptr<cancel_source_t> upload_file(std::filesystem::path file, ref_callback_t done);
    std::shared_ptr<cancel_source_t> upload_url(std::string url, ref_callback_t done);
    // Путь к локальной копии: из кэша или после скачивания и проверки хеша.
    std::shared_ptr<cancel_source_t> fetch(std::string id, path_callback_t done);

    // Для встроенного сервера комнат в локальном режиме.
    std::optional<asset_ref_t> lookup_cached(std::string_view id) const;

    const image_limits_t& limits() const { return m_limits; }

    // Удаление давно не использованных файлов, пока кэш больше max_bytes (блокирующий вызов).
    size_t prune(uint64_t max_bytes) const;

    // ws(s)://host:port/ws -> http(s)://host:port
    static std::string http_base_from_ws(std::string_view ws_url);

private:
    result_t<asset_ref_t> store_local(std::string_view data) const;
    result_t<asset_ref_t> post(const endpoint_t& endpoint, std::string target, std::string body,
                               std::string content_type, const cancel_token_t& cancel);
    std::filesystem::path cache_path(std::string_view id) const;
    endpoint_t endpoint() const;

    template <typename result_type>
    std::shared_ptr<cancel_source_t> run(std::function<result_type(const cancel_token_t&)> job,
                                         std::function<void(result_type)> done);

    net::http_client_t& m_http;
    worker_pool_t& m_pool;
    task_queue_t& m_main;
    std::filesystem::path m_cache_dir;
    image_limits_t m_limits;
    mutable std::mutex m_mutex;
    endpoint_t m_endpoint;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace ph::client
