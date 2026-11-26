#include "client/asset_service.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "net/sha256.hpp"
#include "protocol/codec.hpp"

#include <algorithm>
#include <format>
#include <vector>
#include <fstream>
#include <iterator>

namespace ph::client {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view k_log = "assets";

result_t<std::string> read_file(const fs::path& path, size_t max_bytes) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return make_error(errc_t::not_found, std::format("файл недоступен: {}", ec.message()));
    }
    if (size > max_bytes) {
        return make_error(errc_t::limit_exceeded, std::format("файл больше {} МБ", max_bytes / (1024 * 1024)));
    }
    std::ifstream in(path, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!in.good() && !in.eof()) {
        return make_error(errc_t::internal, "не удалось прочитать файл");
    }
    return data;
}

bool write_atomic(const fs::path& path, std::string_view data) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path temp = path.string() + ".part";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!out) {
            return false;
        }
    }
    fs::rename(temp, path, ec);
    return !ec;
}

} // namespace

asset_service_t::asset_service_t(net::http_client_t& http, worker_pool_t& pool, task_queue_t& main, fs::path cache_dir,
                                 image_limits_t limits)
    : m_http(http), m_pool(pool), m_main(main), m_cache_dir(std::move(cache_dir)), m_limits(limits) {}

asset_service_t::~asset_service_t() {
    *m_alive = false;
}

std::string asset_service_t::http_base_from_ws(std::string_view ws_url) {
    auto url = str::parse_url(ws_url);
    if (!url || (url->m_scheme != "ws" && url->m_scheme != "wss")) {
        return {};
    }
    const std::string scheme = url->m_scheme == "wss" ? "https" : "http";
    return url->m_port ? std::format("{}://{}", scheme, url->host_port()) : std::format("{}://{}", scheme, url->m_host);
}

void asset_service_t::set_endpoint(endpoint_t endpoint) {
    std::lock_guard lock(m_mutex);
    m_endpoint = std::move(endpoint);
}

asset_service_t::endpoint_t asset_service_t::endpoint() const {
    std::lock_guard lock(m_mutex);
    return m_endpoint;
}

fs::path asset_service_t::cache_path(std::string_view id) const {
    return m_cache_dir / std::string(id);
}

std::optional<asset_ref_t> asset_service_t::lookup_cached(std::string_view id) const {
    if (!protocol::is_asset_id(id)) {
        return std::nullopt;
    }
    std::ifstream in(cache_path(id), std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    // Для размеров достаточно заголовков файла.
    std::string head(64 * 1024, '\0');
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<size_t>(in.gcount()));
    auto info = probe_image(as_bytes(head));
    if (!info) {
        return std::nullopt;
    }
    return asset_ref_t{std::string(id), info->m_width, info->m_height};
}

result_t<asset_ref_t> asset_service_t::store_local(std::string_view data) const {
    auto info = validate_image(as_bytes(data), m_limits);
    if (!info) {
        return info.error();
    }
    const std::string id = net::sha256_hex(data);
    if (!fs::exists(cache_path(id)) && !write_atomic(cache_path(id), data)) {
        return make_error(errc_t::internal, "не удалось сохранить изображение в кэш");
    }
    return asset_ref_t{id, info->m_width, info->m_height};
}

result_t<asset_ref_t> asset_service_t::post(const endpoint_t& endpoint, std::string target, std::string body,
                                            std::string content_type, const cancel_token_t& cancel) {
    net::http_request_t request;
    request.m_method = "POST";
    request.m_url = endpoint.m_http_base + target;
    request.m_body = std::move(body);
    request.m_content_type = std::move(content_type);
    request.m_proxy = endpoint.m_proxy;
    request.m_timeout = std::chrono::seconds(60);
    request.m_max_body = 64 * 1024;
    request.m_headers = {{"Authorization", "Bearer " + endpoint.m_token},
                         {"X-PH-Room", endpoint.m_room},
                         {"X-PH-Member", endpoint.m_member}};
    auto response = m_http.get_blocking(std::move(request), cancel);
    if (!response) {
        return response.error();
    }
    const auto json = protocol::json_t::parse(response->m_body, nullptr, false);
    if (response->m_status != 201) {
        const std::string message = json.is_object() ? json.value("message", "") : std::string();
        return make_error(response->m_status == 403 ? errc_t::permission_denied : errc_t::network,
                          message.empty() ? std::format("сервер ответил {}", response->m_status) : message);
    }
    protocol::field_reader_t r(json);
    asset_ref_t ref;
    ref.m_id = r.string("id", protocol::limits::k_asset_id);
    ref.m_width = static_cast<uint32_t>(r.integer("w", 1, 65535));
    ref.m_height = static_cast<uint32_t>(r.integer("h", 1, 65535));
    if (!r.ok() || !protocol::is_asset_id(ref.m_id)) {
        return make_error(errc_t::parse, "некорректный ответ сервера");
    }
    return ref;
}

template <typename result_type>
std::shared_ptr<cancel_source_t> asset_service_t::run(std::function<result_type(const cancel_token_t&)> job,
                                                      std::function<void(result_type)> done) {
    auto cancel = std::make_shared<cancel_source_t>();
    m_pool.submit([job = std::move(job), done = std::move(done), cancel, main = &m_main, alive = m_alive]() mutable {
        auto result = job(cancel->token());
        main->post([done = std::move(done), result = std::move(result), cancel, alive]() mutable {
            if (*alive && !cancel->cancelled()) {
                done(std::move(result));
            }
        });
    });
    return cancel;
}

std::shared_ptr<cancel_source_t> asset_service_t::upload_file(fs::path file, ref_callback_t done) {
    return run<result_t<asset_ref_t>>(
        [this, file = std::move(file)](const cancel_token_t& cancel) -> result_t<asset_ref_t> {
            auto data = read_file(file, m_limits.m_max_bytes);
            if (!data) {
                return data.error();
            }
            // Формат проверяется до отправки — понятная ошибка без лишнего трафика.
            if (auto info = validate_image(as_bytes(*data), m_limits); !info) {
                return info.error();
            }
            const endpoint_t ep = endpoint();
            if (ep.m_http_base.empty()) {
                return store_local(*data);
            }
            auto ref = post(ep, "/api/assets", *data, "application/octet-stream", cancel);
            if (ref) {
                // Свой файл сразу кладём в кэш — не придётся скачивать обратно.
                write_atomic(cache_path(ref->m_id), *data);
            }
            return ref;
        },
        std::move(done));
}

std::shared_ptr<cancel_source_t> asset_service_t::upload_url(std::string url, ref_callback_t done) {
    return run<result_t<asset_ref_t>>(
        [this, url = std::move(url)](const cancel_token_t& cancel) -> result_t<asset_ref_t> {
            const endpoint_t ep = endpoint();
            if (!ep.m_http_base.empty()) {
                // Сервер скачивает сам (с защитой от SSRF), участники получают проверенную копию.
                return post(ep, "/api/assets/fetch", protocol::serialize({{"url", url}}), "application/json", cancel);
            }
            net::http_request_t request;
            request.m_url = url;
            request.m_max_body = m_limits.m_max_bytes;
            request.m_timeout = std::chrono::seconds(30);
            auto response = m_http.get_blocking(std::move(request), cancel);
            if (!response) {
                return response.error();
            }
            if (response->m_status != 200) {
                return make_error(errc_t::network, std::format("HTTP {}", response->m_status));
            }
            return store_local(response->m_body);
        },
        std::move(done));
}

std::shared_ptr<cancel_source_t> asset_service_t::fetch(std::string id, path_callback_t done) {
    return run<result_t<fs::path>>(
        [this, id = std::move(id)](const cancel_token_t& cancel) -> result_t<fs::path> {
            if (!protocol::is_asset_id(id)) {
                return make_error(errc_t::invalid_argument, "некорректный идентификатор ресурса");
            }
            const fs::path path = cache_path(id);
            std::error_code ec;
            if (fs::exists(path, ec)) {
                fs::last_write_time(path, fs::file_time_type::clock::now(), ec); // для LRU-очистки кэша
                return path;
            }
            const endpoint_t ep = endpoint();
            if (ep.m_http_base.empty()) {
                return make_error(errc_t::not_found, "изображение отсутствует в кэше");
            }
            net::http_request_t request;
            request.m_url = std::format("{}/assets/{}", ep.m_http_base, id);
            request.m_proxy = ep.m_proxy;
            request.m_max_body = m_limits.m_max_bytes;
            request.m_timeout = std::chrono::seconds(60);
            auto response = m_http.get_blocking(std::move(request), cancel);
            if (!response) {
                return response.error();
            }
            if (response->m_status != 200) {
                return make_error(errc_t::network, std::format("HTTP {}", response->m_status));
            }
            // Целостность: содержимое обязано совпадать с хешем-идентификатором.
            if (net::sha256_hex(response->m_body) != id) {
                return make_error(errc_t::parse, "контрольная сумма изображения не совпала");
            }
            if (!write_atomic(path, response->m_body)) {
                return make_error(errc_t::internal, "не удалось сохранить изображение в кэш");
            }
            log::debug(k_log, "cached {}", id.substr(0, 12));
            return path;
        },
        std::move(done));
}

size_t asset_service_t::prune(uint64_t max_bytes) const {
    struct entry_t {
        fs::path m_path;
        fs::file_time_type m_time;
        uint64_t m_size;
    };
    std::vector<entry_t> entries;
    uint64_t total = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(m_cache_dir, ec)) {
        if (!e.is_regular_file(ec)) {
            continue;
        }
        entries.push_back({e.path(), e.last_write_time(ec), e.file_size(ec)});
        total += entries.back().m_size;
    }
    std::ranges::sort(entries, {}, &entry_t::m_time);
    size_t removed = 0;
    for (const auto& e : entries) {
        if (total <= max_bytes) {
            break;
        }
        fs::remove(e.m_path, ec);
        total -= e.m_size;
        ++removed;
    }
    return removed;
}

} // namespace ph::client
