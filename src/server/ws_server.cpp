#include "server/ws_server.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "net/address_policy.hpp"
#include "net/http_client.hpp"
#include "server/asset_store.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <algorithm>
#include <deque>
#include <fstream>
#include <format>
#include <set>
#include <unordered_map>

namespace ph::server {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using asio::awaitable;
using asio::use_awaitable;

namespace {

constexpr std::string_view k_log = "server";
constexpr auto k_tick_interval = std::chrono::milliseconds(500);
constexpr auto k_http_timeout = std::chrono::seconds(15);
constexpr auto use_nothrow = asio::as_tuple(use_awaitable);

struct session_base_t {
    virtual ~session_base_t() = default;
    virtual void enqueue(std::string text) = 0;
    virtual void close() = 0;
};

// Хеши ключей владельца постоянных комнат: <data>/rooms/<id>.owner-key.
std::filesystem::path owner_key_path(const std::filesystem::path& data_dir, const std::string& room_id) {
    return data_dir / "rooms" / (room_id + ".owner-key");
}

// Настройки постоянных комнат (фон, повтор и т. д., хеш пароля): <data>/rooms/<id>.state.json.
std::filesystem::path state_path(const std::filesystem::path& data_dir, const std::string& room_id) {
    return data_dir / "rooms" / (room_id + ".state.json");
}

// Очередь до 500 элементов и полка «На потом» до 500 видео со ссылками до 2 КБ — до ~3 МБ JSON.
constexpr std::streamsize k_max_state_file = 8 * 1024 * 1024;

std::filesystem::path companions_path(const std::filesystem::path& data_dir, const std::string& room_id) {
    return data_dir / "rooms" / (room_id + ".companions.json");
}

int64_t service_to_system_ms(int64_t service_ms) {
    return service_ms - time::steady_ms() + time::system_ms();
}

int64_t system_to_service_ms(int64_t system_ms) {
    return system_ms - time::system_ms() + time::steady_ms();
}

std::vector<room::companion_record_t> load_companions(const std::filesystem::path& path) {
    std::vector<room::companion_record_t> out;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return out;
    }
    std::string text(static_cast<size_t>(k_max_state_file) + 1, '\0');
    in.read(text.data(), k_max_state_file + 1);
    if (in.gcount() > k_max_state_file) {
        log::warn(k_log, "{} is too large, ignored", path.string());
        return out;
    }
    text.resize(static_cast<size_t>(in.gcount()));
    const auto json = protocol::json_t::parse(text, nullptr, false);
    const auto list = json.is_object() ? json.find("companions") : json.end();
    if (list == json.end() || !list->is_array()) {
        log::warn(k_log, "{} is damaged, ignored", path.string());
        return out;
    }
    for (const auto& entry : *list) {
        if (auto record = room::parse_companion_record(entry)) {
            record->m_expires_ms = system_to_service_ms(record->m_expires_ms);
            out.push_back(std::move(*record));
        }
    }
    return out;
}

std::optional<room::persistent_state_t> load_state(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::string text(static_cast<size_t>(k_max_state_file) + 1, '\0');
    in.read(text.data(), k_max_state_file + 1);
    if (in.gcount() > k_max_state_file) {
        log::warn(k_log, "{} is too large, ignored", path.string());
        return std::nullopt;
    }
    text.resize(static_cast<size_t>(in.gcount()));
    auto state = room::parse_persistent_state(protocol::json_t::parse(text, nullptr, false));
    if (!state) {
        log::warn(k_log, "{} is damaged, ignored", path.string());
    }
    return state;
}

std::string load_owner_key(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::string hash;
    if (in && std::getline(in, hash) && hash.starts_with("pbkdf2-sha256$")) {
        return hash;
    }
    return {};
}

bool valid_room_id(std::string_view id) {
    return !id.empty() && id.size() <= protocol::limits::k_max_id &&
           std::ranges::all_of(id, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); });
}

server_config_t with_saved_rooms(server_config_t config) {
    std::set<std::string> known_ids;
    for (auto& room : config.m_service.m_persistent_rooms) {
        known_ids.insert(room.m_id);
        room.m_owner_key_hash = load_owner_key(owner_key_path(config.m_data_dir, room.m_id));
        room.m_saved_state = load_state(state_path(config.m_data_dir, room.m_id));
        room.m_companions = load_companions(companions_path(config.m_data_dir, room.m_id));
    }

    const auto rooms_dir = config.m_data_dir / "rooms";
    std::error_code ec;
    if (!std::filesystem::is_directory(rooms_dir, ec)) {
        return config;
    }
    std::vector<std::filesystem::path> state_files;
    constexpr std::string_view k_suffix = ".state.json";
    for (std::filesystem::directory_iterator it(rooms_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
            continue;
        }
        const std::string name = it->path().filename().string();
        if (name.ends_with(k_suffix)) {
            state_files.push_back(it->path());
        }
    }
    std::ranges::sort(state_files);
    for (const auto& path : state_files) {
        const std::string filename = path.filename().string();
        const std::string id = filename.substr(0, filename.size() - k_suffix.size());
        if (!valid_room_id(id) || known_ids.contains(id)) {
            continue;
        }
        auto state = load_state(path);
        if (!state || !state->m_dynamic) {
            continue;
        }
        if (config.m_service.m_persistent_rooms.size() >= config.m_service.m_max_persistent_rooms) {
            log::warn(k_log, "persistent room limit ({}) reached, skipping remaining saved rooms",
                      config.m_service.m_max_persistent_rooms);
            break;
        }
        room::persistent_room_t room;
        room.m_id = id;
        room.m_name = state->m_settings.m_name;
        room.m_owner_key_hash = load_owner_key(owner_key_path(config.m_data_dir, id));
        room.m_saved_state = std::move(*state);
        room.m_companions = load_companions(companions_path(config.m_data_dir, id));
        room.m_dynamic = true;
        known_ids.insert(id);
        config.m_service.m_persistent_rooms.push_back(std::move(room));
    }
    return config;
}

// Атомарная запись (временный файл + переименование), только для владельца процесса: в файлах — хеши.
void save_private_file(const std::filesystem::path& path, std::string_view text, std::string_view what,
                       const std::string& room_id) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto temp = path.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc | std::ios::binary);
        out << text;
        if (!out) {
            log::error(k_log, "cannot save {} of room {}", what, room_id);
            return;
        }
    }
    std::filesystem::permissions(temp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        log::error(k_log, "cannot save {} of room {}: {}", what, room_id, ec.message());
    }
}

void save_owner_key(const std::filesystem::path& data_dir, const std::string& room_id, const std::string& hash) {
    const auto path = owner_key_path(data_dir, room_id);
    if (hash.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return;
    }
    save_private_file(path, hash + "\n", "owner key", room_id);
}

void save_companions(const std::filesystem::path& data_dir, const std::string& room_id,
                     const std::vector<room::companion_record_t>& companions) {
    const auto path = companions_path(data_dir, room_id);
    if (companions.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return;
    }
    protocol::json_t list = protocol::json_t::array();
    for (auto record : companions) {
        record.m_expires_ms = service_to_system_ms(record.m_expires_ms);
        list.push_back(room::to_json(record));
    }
    const protocol::json_t j = {{"version", 1}, {"companions", std::move(list)}};
    save_private_file(path, j.dump(2) + "\n", "browser extensions", room_id);
}

void save_state(const std::filesystem::path& data_dir, const std::string& room_id,
                const room::persistent_state_t& state) {
    const std::string text = room::to_json(state).dump(2, ' ', false, protocol::json_t::error_handler_t::replace);
    save_private_file(state_path(data_dir, room_id), text + "\n", "state", room_id);
}

} // namespace

struct ws_server_t::impl_t : std::enable_shared_from_this<impl_t> {
    asio::io_context& m_io;
    server_config_t m_config;
    room::service_t m_service;
    tcp::acceptor m_acceptor;
    asio::steady_timer m_tick_timer;
    std::optional<asio::ssl::context> m_ssl;
    std::unordered_map<room::session_id_t, std::weak_ptr<session_base_t>> m_sessions;
    room::session_id_t m_next_session = 1;
    bool m_stopped = false;
    std::unique_ptr<asset_store_t> m_assets;
    std::unique_ptr<net::http_client_t> m_http;
    std::unordered_map<std::string, std::deque<int64_t>> m_api_calls;
    int64_t m_last_gc_ms = 0;

    impl_t(asio::io_context& io, server_config_t config)
        : m_io(io), m_config(std::move(config)), m_service(m_config.m_service, room::make_openssl_crypto()),
          m_acceptor(io), m_tick_timer(io) {
        asset_store_config_t store;
        store.m_dir = m_config.m_data_dir / "assets";
        store.m_quota_bytes = m_config.m_asset_quota_bytes;
        m_assets = std::make_unique<asset_store_t>(store);
        m_http = std::make_unique<net::http_client_t>(io);
        m_service.set_owner_key_listener([this](const std::string& room_id, const std::string& hash) {
            save_owner_key(m_config.m_data_dir, room_id, hash);
        });
        m_service.set_state_listener([this](const std::string& room_id, const room::persistent_state_t& state) {
            save_state(m_config.m_data_dir, room_id, state);
        });
        m_service.set_companion_listener(
            [this](const std::string& room_id, const std::vector<room::companion_record_t>& companions) {
                save_companions(m_config.m_data_dir, room_id, companions);
            });
        m_service.set_asset_lookup([this](std::string_view id) -> std::optional<room::asset_meta_t> {
            if (auto asset = m_assets->get(id)) {
                return room::asset_meta_t{asset->m_info.m_width, asset->m_info.m_height};
            }
            return std::nullopt;
        });
    }

    // Доставляет исходящие сообщения и закрывает сессии по решению логики комнат.
    void flush() {
        for (auto& out : m_service.take_outbound()) {
            if (const auto it = m_sessions.find(out.m_session); it != m_sessions.end()) {
                if (auto session = it->second.lock()) {
                    session->enqueue(std::move(out.m_text));
                }
            }
        }
        for (const auto id : m_service.take_closures()) {
            if (const auto it = m_sessions.find(id); it != m_sessions.end()) {
                if (auto session = it->second.lock()) {
                    session->close();
                }
            }
        }
    }

    template <typename stream_t>
    struct ws_session_t : session_base_t, std::enable_shared_from_this<ws_session_t<stream_t>> {
        impl_t& m_server;
        websocket::stream<stream_t> m_ws;
        room::session_id_t m_id;
        std::deque<std::string> m_queue;
        asio::steady_timer m_signal;
        bool m_closing = false;
        bool m_closed = false;

        ws_session_t(impl_t& server, stream_t stream, room::session_id_t id)
            : m_server(server), m_ws(std::move(stream)), m_id(id), m_signal(server.m_io) {
            m_signal.expires_at(asio::steady_timer::time_point::max());
        }

        void enqueue(std::string text) override {
            if (m_closing) {
                return;
            }
            if (m_queue.size() >= m_server.m_config.m_max_write_queue) {
                log::warn(k_log, "session {}: write queue overflow, closing", m_id);
                close();
                return;
            }
            m_queue.push_back(std::move(text));
            m_signal.cancel();
        }

        void close() override {
            m_closing = true;
            m_signal.cancel();
        }

        awaitable<void> writer() {
            auto self = this->shared_from_this();
            while (!m_closed) {
                if (m_queue.empty()) {
                    if (m_closing) {
                        break;
                    }
                    m_signal.expires_at(asio::steady_timer::time_point::max());
                    co_await m_signal.async_wait(use_nothrow);
                    continue;
                }
                std::string text = std::move(m_queue.front());
                m_queue.pop_front();
                auto [ec, n] = co_await m_ws.async_write(asio::buffer(text), use_nothrow);
                if (ec) {
                    m_closed = true;
                    break;
                }
            }
            if (!m_closed) {
                m_closed = true;
                co_await m_ws.async_close(websocket::close_code::normal, use_nothrow);
            }
        }

        awaitable<void> run(http::request<http::string_body> request, std::string ip) {
            auto self = this->shared_from_this();
            m_ws.set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
            m_ws.set_option(websocket::stream_base::decorator(
                [](websocket::response_type& res) { res.set(http::field::server, "pshonhub-server"); }));
            m_ws.read_message_max(protocol::limits::k_max_message_bytes);
            m_ws.text(true);
            auto [accept_ec] = co_await m_ws.async_accept(request, use_nothrow);
            if (accept_ec) {
                co_return;
            }
            if (!m_server.m_service.connect(m_id, ip, time::steady_us())) {
                co_await m_ws.async_close(websocket::close_code::try_again_later, use_nothrow);
                co_return;
            }
            m_server.m_sessions[m_id] = self;
            log::debug(k_log, "session {} connected from {}", m_id, ip);
            asio::co_spawn(m_server.m_io, writer(), asio::detached);

            beast::flat_buffer buffer;
            while (!m_closed) {
                auto [ec, n] = co_await m_ws.async_read(buffer, use_nothrow);
                if (ec) {
                    break;
                }
                if (!m_ws.got_text()) {
                    buffer.consume(buffer.size());
                    continue;
                }
                const auto data = buffer.cdata();
                const std::string_view text(static_cast<const char*>(data.data()), data.size());
                m_server.m_service.message(m_id, text, time::steady_us());
                buffer.consume(buffer.size());
                m_server.flush();
            }
            m_closed = true;
            m_closing = true;
            m_signal.cancel();
            m_server.m_sessions.erase(m_id);
            m_server.m_service.disconnect(m_id, time::steady_us());
            m_server.flush();
            log::debug(k_log, "session {} disconnected", m_id);
        }
    };

    std::string client_ip(const tcp::socket& socket, const http::request<http::string_body>& request) const {
        beast::error_code ec;
        const auto endpoint = socket.remote_endpoint(ec);
        if (ec) {
            return "unknown";
        }
        // Доверяем X-Forwarded-For только от локальных/приватных адресов обратного прокси.
        if (m_config.m_trust_forwarded_for && !net::is_public_address(endpoint.address())) {
            const auto header = request["X-Forwarded-For"];
            if (!header.empty()) {
                const auto comma = header.find(',');
                const auto forwarded = str::trim(header.substr(0, comma));
                if (!forwarded.empty()) {
                    return std::string(forwarded);
                }
            }
        }
        return endpoint.address().to_string();
    }

    using string_response_t = http::response<http::string_body>;

    static string_response_t make_response(unsigned version, http::status status, std::string_view content_type,
                                           std::string body) {
        string_response_t response{status, version};
        response.set(http::field::server, "pshonhub-server");
        response.set(http::field::content_type, content_type);
        response.set("X-Content-Type-Options", "nosniff");
        response.keep_alive(false);
        response.body() = std::move(body);
        response.prepare_payload();
        return response;
    }

    static string_response_t json_error(unsigned version, http::status status, std::string_view code,
                                        std::string_view message) {
        protocol::json_t j = {{"error", code}, {"message", message}};
        return make_response(version, status, "application/json", protocol::serialize(j));
    }

    // Ограничение частоты загрузок с одного IP (скользящее окно).
    bool api_rate_allowed(const std::string& ip) {
        const int64_t now = time::steady_ms();
        auto& times = m_api_calls[ip];
        while (!times.empty() && now - times.front() > 60'000) {
            times.pop_front();
        }
        if (times.size() >= m_config.m_api_calls_per_minute) {
            return false;
        }
        times.push_back(now);
        return true;
    }

    // Загрузка ресурса разрешена только владельцу комнаты (по токену членства).
    std::optional<string_response_t> authorize(const http::request<http::string_body>& request) {
        const auto auth = request[http::field::authorization];
        const std::string_view bearer = "Bearer ";
        if (!auth.starts_with(bearer)) {
            return json_error(request.version(), http::status::unauthorized, "unauthorized", "token required");
        }
        switch (m_service.authorize_owner(request["X-PH-Room"], request["X-PH-Member"], auth.substr(bearer.size()))) {
        case room::auth_result_t::ok: return std::nullopt;
        case room::auth_result_t::forbidden:
            return json_error(request.version(), http::status::forbidden, "permission_denied", "owner only");
        case room::auth_result_t::unknown_member: break;
        }
        return json_error(request.version(), http::status::unauthorized, "unauthorized", "unknown membership");
    }

    string_response_t stored_response(unsigned version, const result_t<asset_t>& asset) {
        if (!asset) {
            const auto status = asset.error().m_code == errc_t::limit_exceeded ? http::status::payload_too_large
                                : asset.error().m_code == errc_t::internal ? http::status::internal_server_error
                                                                            : http::status::unsupported_media_type;
            return json_error(version, status, "bad_image", asset.error().m_message);
        }
        protocol::json_t j = {{"id", asset->m_id},
                              {"w", asset->m_info.m_width},
                              {"h", asset->m_info.m_height},
                              {"format", file_extension(asset->m_info.m_format)},
                              {"size", asset->m_size}};
        return make_response(version, http::status::created, "application/json", protocol::serialize(j));
    }

    // Сервер сам скачивает изображение: адреса проверяются после разрешения имени (и на каждом
    // редиректе), порты ограничены, размер и время — тоже. Клиенты затем получают уже проверенный ресурс.
    awaitable<string_response_t> fetch_remote(const http::request<http::string_body>& request) {
        const auto body = protocol::json_t::parse(request.body(), nullptr, false);
        protocol::field_reader_t r(body);
        const std::string url = body.is_object() ? r.string("url", 2048) : std::string();
        const auto parsed = str::parse_url(url);
        if (!r.ok() || !parsed || (parsed->m_scheme != "http" && parsed->m_scheme != "https") ||
            !parsed->m_user.empty()) {
            co_return json_error(request.version(), http::status::bad_request, "bad_url", "нужна http(s)-ссылка");
        }
        net::http_request_t fetch;
        fetch.m_url = url;
        fetch.m_max_body = m_assets->config().m_limits.m_max_bytes;
        fetch.m_timeout = std::chrono::seconds(15);
        fetch.m_max_redirects = 3;
        fetch.m_headers = {{"Accept", "image/png,image/jpeg,image/webp"}};
        if (!m_config.m_allow_private_fetch) {
            fetch.m_address_filter = net::is_public_address;
            fetch.m_allowed_ports = {80, 443, 8080, 8443};
        }
        auto response = co_await m_http->get(std::move(fetch));
        if (!response) {
            log::info(k_log, "fetch {} failed: {}", parsed->m_host, response.error().m_message);
            co_return json_error(request.version(), http::status::bad_gateway, "fetch_failed", response.error().m_message);
        }
        if (response->m_status != 200) {
            co_return json_error(request.version(), http::status::bad_gateway, "fetch_failed",
                                 std::format("HTTP {}", response->m_status));
        }
        co_return stored_response(request.version(), m_assets->put(response->m_body));
    }

    template <typename stream_t>
    awaitable<void> serve_asset(stream_t& stream, const http::request<http::string_body>& request,
                                std::string_view name) {
        const std::string id(name.substr(0, name.find('.')));
        const auto asset = protocol::is_asset_id(id) ? m_assets->get(id) : std::nullopt;
        if (!asset) {
            auto response = json_error(request.version(), http::status::not_found, "not_found", "no such asset");
            co_await http::async_write(stream, response, use_nothrow);
            co_return;
        }
        const std::string etag = std::format("\"{}\"", id);
        if (request[http::field::if_none_match] == etag) {
            string_response_t response{http::status::not_modified, request.version()};
            response.set(http::field::etag, etag);
            response.keep_alive(false);
            co_await http::async_write(stream, response, use_nothrow);
            co_return;
        }
        http::response<http::file_body> response{http::status::ok, request.version()};
        beast::error_code ec;
        response.body().open(asset->m_path.string().c_str(), beast::file_mode::scan, ec);
        if (ec) {
            auto error = json_error(request.version(), http::status::internal_server_error, "io", ec.message());
            co_await http::async_write(stream, error, use_nothrow);
            co_return;
        }
        response.set(http::field::server, "pshonhub-server");
        response.set(http::field::content_type, mime_type(asset->m_info.m_format));
        // Ресурс адресуется хешем содержимого и никогда не меняется.
        response.set(http::field::cache_control, "public, max-age=31536000, immutable");
        response.set(http::field::etag, etag);
        response.set("X-Content-Type-Options", "nosniff");
        response.set("Content-Security-Policy", "default-src 'none'; sandbox");
        response.keep_alive(false);
        response.prepare_payload();
        if (request.method() == http::verb::head) {
            http::response_serializer<http::file_body> serializer(response);
            co_await http::async_write_header(stream, serializer, use_nothrow);
            co_return;
        }
        co_await http::async_write(stream, response, use_nothrow);
    }

    template <typename stream_t>
    awaitable<void> serve_http(stream_t stream) {
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.header_limit(8192);
        beast::get_lowest_layer(stream).expires_after(k_http_timeout);
        if (auto [ec, n] = co_await http::async_read_header(stream, buffer, parser, use_nothrow); ec) {
            co_return;
        }
        // Лимит тела зависит от маршрута: только загрузка файла получает большой лимит.
        const auto target = parser.get().target();
        const bool upload = parser.get().method() == http::verb::post && target == "/api/assets";
        parser.body_limit(upload ? m_assets->config().m_limits.m_max_bytes : 4096);
        if (auto [ec, n] = co_await http::async_read(stream, buffer, parser, use_nothrow); ec) {
            if (ec == http::error::body_limit) {
                auto response = json_error(11, http::status::payload_too_large, "too_large", "request too large");
                co_await http::async_write(stream, response, use_nothrow);
            }
            co_return;
        }
        auto request = parser.release();
        const std::string ip = client_ip(beast::get_lowest_layer(stream).socket(), request);
        const std::string_view path = request.target();

        if (websocket::is_upgrade(request) && (path == "/ws" || path.starts_with("/ws?"))) {
            beast::get_lowest_layer(stream).expires_never();
            auto session = std::make_shared<ws_session_t<stream_t>>(*this, std::move(stream), m_next_session++);
            co_await session->run(std::move(request), ip);
            co_return;
        }
        const auto method = request.method();
        if ((method == http::verb::get || method == http::verb::head) && path.starts_with("/assets/")) {
            co_await serve_asset(stream, request, path.substr(8));
            co_return;
        }

        string_response_t response;
        if (method == http::verb::get && path == "/health") {
            response = make_response(request.version(), http::status::ok, "application/json",
                                     std::format(R"({{"status":"ok","protocol":{},"rooms":{},"sessions":{},"assets_mb":{}}})",
                                                 protocol::k_protocol_version, m_service.room_count(),
                                                 m_service.session_count(), m_assets->used_bytes() / (1024 * 1024)));
        } else if (method == http::verb::post && (path == "/api/assets" || path == "/api/assets/fetch")) {
            if (!api_rate_allowed(ip)) {
                response = json_error(request.version(), http::status::too_many_requests, "rate_limited", "slow down");
            } else if (auto denied = authorize(request)) {
                response = std::move(*denied);
            } else if (path == "/api/assets") {
                response = stored_response(request.version(), m_assets->put(request.body()));
            } else {
                // Во время загрузки по URL соединение и запрос остаются в этой корутине.
                beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(30));
                response = co_await fetch_remote(request);
            }
        } else {
            response = make_response(request.version(), http::status::not_found, "text/plain",
                                     "PshonHub room server. WebSocket endpoint: /ws\n");
        }
        co_await http::async_write(stream, response, use_nothrow);
    }

    awaitable<void> handle(tcp::socket socket) {
        beast::error_code opt_ec;
        socket.set_option(tcp::no_delay(true), opt_ec);
        beast::tcp_stream stream(std::move(socket));
        if (m_ssl) {
            beast::ssl_stream<beast::tcp_stream> tls(std::move(stream), *m_ssl);
            beast::get_lowest_layer(tls).expires_after(k_http_timeout);
            auto [ec] = co_await tls.async_handshake(asio::ssl::stream_base::server, use_nothrow);
            if (ec) {
                co_return;
            }
            co_await serve_http(std::move(tls));
        } else {
            co_await serve_http(std::move(stream));
        }
    }

    awaitable<void> accept_loop() {
        auto self = shared_from_this();
        while (!m_stopped) {
            auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
            if (ec) {
                if (m_stopped) {
                    break;
                }
                log::warn(k_log, "accept failed: {}", ec.message());
                continue;
            }
            asio::co_spawn(m_io, handle(std::move(socket)), [](std::exception_ptr e) {
                if (e) {
                    try {
                        std::rethrow_exception(e);
                    } catch (const std::exception& ex) {
                        log::error(k_log, "connection handler failed: {}", ex.what());
                    }
                }
            });
        }
    }

    awaitable<void> tick_loop() {
        auto self = shared_from_this();
        while (!m_stopped) {
            m_tick_timer.expires_after(k_tick_interval);
            auto [ec] = co_await m_tick_timer.async_wait(use_nothrow);
            if (ec || m_stopped) {
                break;
            }
            m_service.tick(time::steady_us());
            flush();
            const int64_t now = time::steady_ms();
            if (now - m_last_gc_ms > m_config.m_asset_gc_interval_ms) {
                m_last_gc_ms = now;
                m_assets->collect_garbage(m_service.referenced_assets());
                std::erase_if(m_api_calls, [now](const auto& e) { return e.second.empty() || now - e.second.back() > 60'000; });
            }
        }
    }
};

ws_server_t::ws_server_t(asio::io_context& io, server_config_t config)
    : m_impl(std::make_shared<impl_t>(io, with_saved_rooms(std::move(config)))) {}

ws_server_t::~ws_server_t() {
    stop();
}

uint16_t ws_server_t::start() {
    auto& impl = *m_impl;
    if (!impl.m_config.m_tls_cert.empty()) {
        impl.m_ssl.emplace(asio::ssl::context::tls_server);
        impl.m_ssl->set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 |
                                asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1 |
                                asio::ssl::context::no_tlsv1_1);
        impl.m_ssl->use_certificate_chain_file(impl.m_config.m_tls_cert);
        impl.m_ssl->use_private_key_file(impl.m_config.m_tls_key, asio::ssl::context::pem);
    }
    const tcp::endpoint endpoint(asio::ip::make_address(impl.m_config.m_listen_address), impl.m_config.m_port);
    impl.m_acceptor.open(endpoint.protocol());
    impl.m_acceptor.set_option(asio::socket_base::reuse_address(true));
    impl.m_acceptor.bind(endpoint);
    impl.m_acceptor.listen(asio::socket_base::max_listen_connections);
    const uint16_t port = impl.m_acceptor.local_endpoint().port();
    log::info(k_log, "listening on {}:{} ({})", impl.m_config.m_listen_address, port,
              impl.m_ssl ? "wss" : "ws");
    asio::co_spawn(impl.m_io, impl.accept_loop(), asio::detached);
    asio::co_spawn(impl.m_io, impl.tick_loop(), asio::detached);
    return port;
}

void ws_server_t::flush_state() {
    if (m_impl) {
        m_impl->m_service.flush_state(time::steady_us());
    }
}

void ws_server_t::stop() {
    if (!m_impl || m_impl->m_stopped) {
        return;
    }
    auto impl = m_impl;
    impl->m_stopped = true;
    asio::post(impl->m_io, [impl] {
        beast::error_code ec;
        impl->m_acceptor.close(ec);
        impl->m_tick_timer.cancel();
        for (auto& [id, weak] : impl->m_sessions) {
            if (auto session = weak.lock()) {
                session->close();
            }
        }
    });
}

} // namespace ph::server
