#include "client/asset_service.hpp"
#include "client/room_client.hpp"
#include "image/image.hpp"
#include "net/http_client.hpp"
#include "net/sha256.hpp"
#include "server/ws_server.hpp"
#include "test_images.hpp"
#include "test_support.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>

using namespace ph;
using namespace ph::test;
namespace fs = std::filesystem;

namespace {

// HTTP-сервер, отдающий одно изображение (источник «внешней ссылки» для теста).
class image_http_server_t {
public:
    image_http_server_t(asio::io_context& io, std::string body)
        : m_acceptor(io, tcp::endpoint(asio::ip::address_v4::loopback(), 0)), m_body(std::move(body)) {
        asio::co_spawn(io, loop(io), asio::detached);
    }
    uint16_t port() const { return m_acceptor.local_endpoint().port(); }

private:
    asio::awaitable<void> loop(asio::io_context& io) {
        while (true) {
            auto [ec, socket] = co_await m_acceptor.async_accept(use_nothrow);
            if (ec) {
                co_return;
            }
            asio::co_spawn(io, serve(std::move(socket)), asio::detached);
        }
    }
    asio::awaitable<void> serve(tcp::socket socket) {
        std::array<char, 4096> buf{};
        co_await socket.async_read_some(asio::buffer(buf), use_nothrow);
        const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: " +
                                     std::to_string(m_body.size()) + "\r\nConnection: close\r\n\r\n" + m_body;
        co_await asio::async_write(socket, asio::buffer(response), use_nothrow);
    }
    tcp::acceptor m_acceptor;
    std::string m_body;
};

struct server_fixture_t {
    io_thread_t m_io;
    std::unique_ptr<server::ws_server_t> m_server;
    std::string m_url;
    fs::path m_dir;

    explicit server_fixture_t(bool allow_private_fetch) {
        m_dir = fs::temp_directory_path() / ("pshonhub_bg_test_" + std::to_string(allow_private_fetch));
        fs::remove_all(m_dir);
        server::server_config_t config;
        config.m_listen_address = "127.0.0.1";
        config.m_port = 0;
        config.m_data_dir = m_dir;
        config.m_allow_private_fetch = allow_private_fetch;
        uint16_t port = 0;
        m_io.run_sync([&] {
            m_server = std::make_unique<server::ws_server_t>(m_io.io(), config);
            port = m_server->start();
        });
        m_url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";
    }
    ~server_fixture_t() {
        m_io.run_sync([&] { m_server->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        m_io.run_sync([&] { m_server.reset(); });
        fs::remove_all(m_dir);
    }
};

struct member_t {
    client::room_client_t m_room{{}};
    std::unique_ptr<client::asset_service_t> m_assets;
    fs::path m_cache;

    member_t(net::http_client_t& http, worker_pool_t& pool, task_queue_t& main, const std::string& name) {
        m_cache = fs::temp_directory_path() / ("pshonhub_bg_cache_" + name);
        fs::remove_all(m_cache);
        m_assets = std::make_unique<client::asset_service_t>(http, pool, main, m_cache);
    }
    ~member_t() { fs::remove_all(m_cache); }

    void sync_endpoint() {
        client::asset_service_t::endpoint_t ep;
        ep.m_http_base = client::asset_service_t::http_base_from_ws(m_room.server_label());
        ep.m_room = m_room.room().m_room_id;
        ep.m_member = m_room.member_id();
        ep.m_token = m_room.member_token();
        m_assets->set_endpoint(ep);
    }
};

template <typename T>
std::optional<T> wait_result(task_queue_t& main, const std::function<void(std::function<void(T)>)>& start,
                             const std::function<void()>& tick) {
    std::optional<T> out;
    start([&](T value) { out = std::move(value); });
    pump_until(main, [&] { return out.has_value(); }, std::chrono::seconds(10), tick);
    return out;
}

} // namespace

TEST_CASE("image decoding, downscale and blur") {
    const image_limits_t limits;
    for (const auto& data : {make_png(64, 32), make_jpeg(64, 32), make_webp(64, 32, false), make_webp(64, 32, true)}) {
        auto img = image::decode(as_bytes(data), limits);
        REQUIRE(img);
        CHECK(img->m_width == 64);
        CHECK(img->m_height == 32);
        CHECK(img->m_pixels.size() == 64u * 32 * 4);
    }
    CHECK_FALSE(image::decode(as_bytes(std::string("garbage")), limits));

    auto img = image::decode(as_bytes(make_png(400, 200)), limits);
    REQUIRE(img);
    const auto small = image::downscale(*img, 100);
    CHECK(small.m_width == 100);
    CHECK(small.m_height == 50);
    // Градиент по X: левый край тёмный, правый светлый — сохраняется после уменьшения.
    CHECK(small.m_pixels[0] < 20);
    CHECK(small.m_pixels[(99) * 4] > 230);

    image::rgba_image_t blurred = small;
    image::box_blur(blurred, 8);
    // Размытие сглаживает: соседние пиксели становятся ближе, крайние значения сохраняют порядок.
    CHECK(blurred.m_pixels[0] > small.m_pixels[0]);
    CHECK(blurred.m_pixels[0] < blurred.m_pixels[99 * 4]);
}

TEST_CASE("room background: upload, sync to participants, cache, permissions, SSRF") {
    server_fixture_t fixture(false);
    io_thread_t client_io;
    net::http_client_t http(client_io.io());
    task_queue_t main;
    worker_pool_t pool(2);
    member_t alice(http, pool, main, "alice");
    member_t bob(http, pool, main, "bob");
    const auto tick = [&] {
        const int64_t now = time::steady_us();
        alice.m_room.tick(now);
        bob.m_room.tick(now);
    };
    const std::string url = fixture.m_url;
    for (auto* m : {&alice, &bob}) {
        m->m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, "x");
    }
    alice.m_room.create_room({});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick));
    bob.m_room.join_room(alice.m_room.room().m_room_id, {});
    REQUIRE(pump_until(main, [&] { return bob.m_room.in_room(); }, std::chrono::seconds(5), tick));
    alice.sync_endpoint();
    bob.sync_endpoint();

    const std::string png = make_png(320, 180);
    const fs::path file = fs::temp_directory_path() / "pshonhub_bg_upload.png";
    std::ofstream(file, std::ios::binary) << png;

    using ref_result = result_t<client::asset_ref_t>;
    auto uploaded = wait_result<ref_result>(main, [&](auto done) { alice.m_assets->upload_file(file, done); }, tick);
    REQUIRE(uploaded);
    REQUIRE(*uploaded);
    CHECK((*uploaded)->m_id == net::sha256_hex(png));
    CHECK((*uploaded)->m_width == 320);

    // Не владелец загружать не может.
    auto denied = wait_result<ref_result>(main, [&](auto done) { bob.m_assets->upload_file(file, done); }, tick);
    REQUIRE(denied);
    CHECK_FALSE(*denied);

    // Владелец применяет фон — второй участник получает его без переподключения.
    protocol::background_t bg;
    bg.m_kind = protocol::background_kind_t::image;
    bg.m_asset = (*uploaded)->m_id;
    bg.m_dim = 0.6;
    alice.m_room.update_settings({{"background", protocol::to_json(bg)}});
    REQUIRE(pump_until(main, [&] { return bob.m_room.room().m_settings.m_background.m_asset == bg.m_asset; },
                       std::chrono::seconds(5), tick));
    CHECK(bob.m_room.room().m_settings.m_background.m_width == 320);
    CHECK(bob.m_room.room().m_settings.m_background.m_dim == doctest::Approx(0.6));

    // Скачивание с проверкой хеша и кэшированием (второй запрос — из кэша).
    using path_result = result_t<fs::path>;
    auto fetched = wait_result<path_result>(main, [&](auto done) { bob.m_assets->fetch(bg.m_asset, done); }, tick);
    REQUIRE(fetched);
    REQUIRE(*fetched);
    std::ifstream in(**fetched, std::ios::binary);
    const std::string cached((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(cached == png);
    CHECK(bob.m_assets->lookup_cached(bg.m_asset));

    // HTTP-кэширование: ETag и неизменяемость.
    net::http_request_t head;
    head.m_url = client::asset_service_t::http_base_from_ws(url) + "/assets/" + bg.m_asset;
    head.m_headers = {{"If-None-Match", "\"" + bg.m_asset + "\""}};
    auto not_modified = http.get_blocking(head, {});
    REQUIRE(not_modified);
    CHECK(not_modified->m_status == 304);

    // SSRF: сервер отказывается скачивать с локального адреса.
    image_http_server_t source(client_io.io(), png);
    const std::string local_url = "http://127.0.0.1:" + std::to_string(source.port()) + "/cat.png";
    auto blocked = wait_result<ref_result>(main, [&](auto done) { alice.m_assets->upload_url(local_url, done); }, tick);
    REQUIRE(blocked);
    CHECK_FALSE(*blocked);

    // Участник покидает комнату — его подключение не влияет на фон.
    alice.m_room.disconnect();
    bob.m_room.disconnect();
    main.drain();
    fs::remove(file);
}

TEST_CASE("background by URL is fetched by the server when the address is allowed") {
    server_fixture_t fixture(true); // тестовый сервер разрешает локальные адреса
    io_thread_t client_io;
    net::http_client_t http(client_io.io());
    task_queue_t main;
    worker_pool_t pool(1);
    member_t alice(http, pool, main, "alice2");
    const auto tick = [&] { alice.m_room.tick(time::steady_us()); };
    const std::string url = fixture.m_url;
    alice.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
        return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
    }, "x");
    alice.m_room.create_room({});
    REQUIRE(pump_until(main, [&] { return alice.m_room.in_room(); }, std::chrono::seconds(5), tick));
    alice.sync_endpoint();

    const std::string jpg = make_jpeg(200, 100);
    image_http_server_t source(client_io.io(), jpg);
    using ref_result = result_t<client::asset_ref_t>;
    auto ref = wait_result<ref_result>(main, [&](auto done) {
        alice.m_assets->upload_url("http://127.0.0.1:" + std::to_string(source.port()) + "/a.jpg", done);
    }, tick);
    REQUIRE(ref);
    REQUIRE(*ref);
    CHECK((*ref)->m_id == net::sha256_hex(jpg));
    CHECK((*ref)->m_width == 200);

    // Не изображение по ссылке — отказ проверки формата.
    image_http_server_t html(client_io.io(), "<html>not an image</html>");
    auto bad = wait_result<ref_result>(main, [&](auto done) {
        alice.m_assets->upload_url("http://127.0.0.1:" + std::to_string(html.port()) + "/x.png", done);
    }, tick);
    REQUIRE(bad);
    CHECK_FALSE(*bad);
    alice.m_room.disconnect();
    main.drain();
}

TEST_CASE("local mode stores backgrounds in the client cache") {
    io_thread_t client_io;
    net::http_client_t http(client_io.io());
    task_queue_t main;
    worker_pool_t pool(1);
    member_t solo(http, pool, main, "solo");
    solo.m_room.connect("local", [&](client::transport_t::callbacks_t cb) {
        return client::make_local_transport(main, std::move(cb),
                                            [&](std::string_view id) -> std::optional<std::pair<uint32_t, uint32_t>> {
                                                if (auto r = solo.m_assets->lookup_cached(id)) {
                                                    return std::make_pair(r->m_width, r->m_height);
                                                }
                                                return std::nullopt;
                                            });
    }, "solo");
    solo.m_room.create_room({});
    const auto tick = [&] { solo.m_room.tick(time::steady_us()); };
    REQUIRE(pump_until(main, [&] { return solo.m_room.in_room(); }, std::chrono::seconds(3), tick));
    const fs::path file = fs::temp_directory_path() / "pshonhub_bg_local.webp";
    std::ofstream(file, std::ios::binary) << make_webp(90, 60, false);
    using ref_result = result_t<client::asset_ref_t>;
    auto ref = wait_result<ref_result>(main, [&](auto done) { solo.m_assets->upload_file(file, done); }, tick);
    REQUIRE(ref);
    REQUIRE(*ref);
    protocol::background_t bg;
    bg.m_kind = protocol::background_kind_t::image;
    bg.m_asset = (*ref)->m_id;
    solo.m_room.update_settings({{"background", protocol::to_json(bg)}});
    REQUIRE(pump_until(main, [&] { return solo.m_room.room().m_settings.m_background.m_width == 90; },
                       std::chrono::seconds(3), tick));
    fs::remove(file);
}

TEST_CASE("owner key of a persistent room is saved by the server and survives a restart") {
    const fs::path data = fs::temp_directory_path() / "pshonhub_owner_key_test";
    fs::remove_all(data);
    io_thread_t server_io;
    io_thread_t client_io;
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    config.m_data_dir = data;
    config.m_service.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    std::unique_ptr<server::ws_server_t> server;
    uint16_t port = 0;
    const auto start = [&] {
        server_io.run_sync([&] {
            server = std::make_unique<server::ws_server_t>(server_io.io(), config);
            port = server->start();
        });
    };
    const auto stop = [&] {
        server_io.run_sync([&] { server->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server_io.run_sync([&] { server.reset(); });
    };
    start();
    task_queue_t main;
    const auto connect = [&](client::room_client_t& room) {
        const std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";
        room.connect(url, [&, url](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, "x");
        room.join_room("laundry", {});
        REQUIRE(pump_until(main, [&] { return room.in_room(); }, std::chrono::seconds(5),
                           [&] { room.tick(time::steady_us()); }));
    };
    {
        client::room_client_t owner{{}};
        connect(owner);
        REQUIRE(owner.is_owner());
        owner.update_settings({{"owner_key", "ключ-от-прачечной"}});
        REQUIRE(pump_until(main, [&] { return owner.room().m_settings.m_has_owner_key; }, std::chrono::seconds(5),
                           [&] { owner.tick(time::steady_us()); }));
        owner.disconnect();
        main.drain();
    }
    const fs::path key_file = data / "rooms" / "laundry.owner-key";
    REQUIRE(fs::exists(key_file));
    std::string stored;
    {
        // Закрываем файл до удаления каталога: на Windows открытый файл не удалить.
        std::ifstream in(key_file);
        std::getline(in, stored);
    }
    CHECK(stored.starts_with("pbkdf2-sha256$"));
    CHECK(stored.find("ключ") == std::string::npos); // на диске только хеш

    stop();
    start(); // перезапуск сервера: ключ загружается с диска
    client::room_client_t first{{}};
    client::room_client_t second{{}};
    connect(first);   // первый вошедший — владелец
    connect(second);
    const auto tick = [&] {
        first.tick(time::steady_us());
        second.tick(time::steady_us());
    };
    CHECK(second.room().m_settings.m_has_owner_key);
    CHECK_FALSE(second.is_owner());
    second.claim_owner("ключ-от-прачечной");
    REQUIRE(pump_until(main, [&] { return second.is_owner() && !first.is_owner(); }, std::chrono::seconds(5), tick));
    first.disconnect();
    second.disconnect();
    main.drain();
    stop();
    fs::remove_all(data);
}

TEST_CASE("background and settings of a persistent room survive a server restart") {
    const fs::path data = fs::temp_directory_path() / "pshonhub_room_state_test";
    fs::remove_all(data);
    io_thread_t server_io;
    io_thread_t client_io;
    net::http_client_t http(client_io.io());
    worker_pool_t pool(2);
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    config.m_data_dir = data;
    config.m_service.m_persistent_rooms = {{"laundry", "Прачечная", {}}};
    std::unique_ptr<server::ws_server_t> server;
    std::string url;
    const auto start = [&] {
        uint16_t port = 0;
        server_io.run_sync([&] {
            server = std::make_unique<server::ws_server_t>(server_io.io(), config);
            port = server->start();
        });
        url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";
    };
    const auto stop = [&] {
        server_io.run_sync([&] { server->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server_io.run_sync([&] { server.reset(); });
    };
    task_queue_t main;
    const auto enter = [&](member_t& m) {
        const auto tick = [&] { m.m_room.tick(time::steady_us()); };
        m.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, "x");
        m.m_room.join_room("laundry", {});
        REQUIRE(pump_until(main, [&] { return m.m_room.in_room(); }, std::chrono::seconds(5), tick));
        m.sync_endpoint();
    };

    start();
    const std::string png = make_png(200, 100);
    std::string asset_id;
    {
        member_t owner(http, pool, main, "state_owner");
        enter(owner);
        const auto tick = [&] { owner.m_room.tick(time::steady_us()); };
        const fs::path file = fs::temp_directory_path() / "pshonhub_state_bg.png";
        std::ofstream(file, std::ios::binary) << png;
        using ref_result = result_t<client::asset_ref_t>;
        auto uploaded = wait_result<ref_result>(main, [&](auto done) { owner.m_assets->upload_file(file, done); }, tick);
        fs::remove(file);
        REQUIRE(uploaded);
        REQUIRE(*uploaded);
        asset_id = (*uploaded)->m_id;
        protocol::background_t bg;
        bg.m_kind = protocol::background_kind_t::image;
        bg.m_asset = asset_id;
        bg.m_blur = 0.3;
        owner.m_room.update_settings({{"background", protocol::to_json(bg)}, {"password", "пароль"}});
        owner.m_room.set_repeat(protocol::repeat_t::one);
        REQUIRE(pump_until(main, [&] {
            const auto& s = owner.m_room.room().m_settings;
            return s.m_background.m_asset == asset_id && s.m_repeat == protocol::repeat_t::one && s.m_has_password;
        }, std::chrono::seconds(5), tick));
        owner.m_room.disconnect();
        main.drain();
    }
    const fs::path state_file = data / "rooms" / "laundry.state.json";
    REQUIRE(fs::exists(state_file));
    {
        std::ifstream in(state_file);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(text.find(asset_id) != std::string::npos);
        CHECK(text.find("пароль") == std::string::npos); // на диске только хеш пароля
    }

    stop();
    start(); // перезапуск: настройки и фон загружаются с диска, файл фона не удалён
    {
        member_t guest(http, pool, main, "state_guest");
        guest.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, "x");
        guest.m_room.join_room("laundry", "пароль");
        const auto tick = [&] { guest.m_room.tick(time::steady_us()); };
        REQUIRE(pump_until(main, [&] { return guest.m_room.in_room(); }, std::chrono::seconds(5), tick));
        guest.sync_endpoint();
        const auto& s = guest.m_room.room().m_settings;
        CHECK(s.m_background.m_asset == asset_id);
        CHECK(s.m_background.m_width == 200);
        CHECK(s.m_background.m_blur == doctest::Approx(0.3));
        CHECK(s.m_repeat == protocol::repeat_t::one);
        CHECK(s.m_has_password);
        using path_result = result_t<fs::path>;
        auto fetched = wait_result<path_result>(main, [&](auto done) { guest.m_assets->fetch(asset_id, done); }, tick);
        REQUIRE(fetched);
        CHECK(*fetched);
        guest.m_room.disconnect();
        main.drain();
    }
    stop();
    fs::remove_all(data);
}

TEST_CASE("dynamically created persistent rooms survive server restarts and ignore non-dynamic state files") {
    const fs::path data = fs::temp_directory_path() / "pshonhub_dynamic_persistent_test";
    fs::remove_all(data);
    io_thread_t server_io;
    io_thread_t client_io;
    net::http_client_t http(client_io.io());
    worker_pool_t pool(2);
    server::server_config_t config;
    config.m_listen_address = "127.0.0.1";
    config.m_port = 0;
    config.m_data_dir = data;
    std::unique_ptr<server::ws_server_t> server;
    std::string url;
    const auto start = [&] {
        uint16_t port = 0;
        server_io.run_sync([&] {
            server = std::make_unique<server::ws_server_t>(server_io.io(), config);
            port = server->start();
        });
        url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";
    };
    const auto stop = [&] {
        server_io.run_sync([&] { server->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server_io.run_sync([&] { server.reset(); });
    };
    task_queue_t main;

    start();
    std::string room_id;
    {
        member_t creator(http, pool, main, "dyn_creator");
        const auto tick = [&] { creator.m_room.tick(time::steady_us()); };
        creator.m_room.connect(url, [&](client::transport_t::callbacks_t cb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(cb));
        }, "x");
        client::create_room_options_t options;
        options.m_name = "Пшасныш";
        options.m_visibility = protocol::visibility_t::public_room;
        options.m_persistent = true;
        creator.m_room.create_room(options);
        REQUIRE(pump_until(main, [&] { return creator.m_room.in_room(); }, std::chrono::seconds(5), tick));
        room_id = creator.m_room.room().m_room_id;
        creator.m_room.leave_room();
        main.drain();
        creator.m_room.disconnect();
        main.drain();
    }
    const fs::path state_file = data / "rooms" / (room_id + ".state.json");
    REQUIRE(fs::exists(state_file));

    // Посторонний state.json без "dynamic": true (например, от убранной --room) не должен подхватываться.
    {
        room::persistent_state_t legacy;
        legacy.m_settings.m_name = "Старая";
        legacy.m_settings.m_visibility = protocol::visibility_t::public_room;
        legacy.m_dynamic = false;
        std::ofstream(data / "rooms" / "oldstatic.state.json", std::ios::binary) << room::to_json(legacy).dump(2);
    }

    stop();
    start(); // перезапуск без --room: динамическая комната загружается с диска
    {
        std::string error_code;
        std::vector<protocol::room_summary_t> listed;
        bool got_list = false;
        client::room_client_t::callbacks_t cb;
        cb.m_on_error = [&](std::string code, std::string) { error_code = std::move(code); };
        cb.m_on_room_list = [&](std::vector<protocol::room_summary_t> rooms) {
            listed = std::move(rooms);
            got_list = true;
        };
        client::room_client_t guest(std::move(cb));
        const auto tick = [&] { guest.tick(time::steady_us()); };
        guest.connect(url, [&](client::transport_t::callbacks_t tcb) {
            return client::make_ws_transport(client_io.io(), main, url, std::nullopt, std::move(tcb));
        }, "x");
        guest.list_rooms();
        REQUIRE(pump_until(main, [&] { return got_list; }, std::chrono::seconds(5), tick));
        REQUIRE(listed.size() == 1);
        CHECK(listed[0].m_id == room_id);
        CHECK(listed[0].m_name == "Пшасныш");
        CHECK(listed[0].m_persistent);

        guest.join_room(room_id, {});
        REQUIRE(pump_until(main, [&] { return guest.in_room(); }, std::chrono::seconds(5), tick));
        CHECK(guest.room().m_settings.m_name == "Пшасныш");

        // Проверяем, что старый static файл не загрузился.
        guest.join_room("oldstatic", {});
        REQUIRE(pump_until(main, [&] { return !error_code.empty(); }, std::chrono::seconds(5), tick));
        CHECK(error_code == "room_not_found");
        guest.disconnect();
        main.drain();
    }
    stop();
    fs::remove_all(data);
}
