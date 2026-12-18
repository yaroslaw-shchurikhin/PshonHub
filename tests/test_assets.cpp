#include "core/image_probe.hpp"
#include "net/address_policy.hpp"
#include "net/sha256.hpp"
#include "server/asset_store.hpp"
#include "test_images.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <thread>

using namespace ph;
namespace fs = std::filesystem;

TEST_CASE("image probe recognises formats by content and reads dimensions") {
    const auto png = test::make_png(320, 200);
    auto info = probe_image(as_bytes(png));
    REQUIRE(info);
    CHECK(info->m_format == image_format_t::png);
    CHECK(info->m_width == 320);
    CHECK(info->m_height == 200);

    const auto jpg = test::make_jpeg(64, 48);
    info = probe_image(as_bytes(jpg));
    REQUIRE(info);
    CHECK(info->m_format == image_format_t::jpeg);
    CHECK(info->m_width == 64);
    CHECK(info->m_height == 48);

#if defined(PH_TEST_HAVE_WEBP)
    for (const bool lossless : {false, true}) {
        const auto webp = test::make_webp(100, 70, lossless);
        info = probe_image(as_bytes(webp));
        REQUIRE(info);
        CHECK(info->m_format == image_format_t::webp);
        CHECK(info->m_width == 100);
        CHECK(info->m_height == 70);
    }
#endif
}

TEST_CASE("image probe rejects disguised and malformed files") {
    CHECK_FALSE(probe_image(as_bytes(std::string("<svg xmlns='http://www.w3.org/2000/svg'/>"))));
    CHECK_FALSE(probe_image(as_bytes(std::string("GIF89a......"))));
    CHECK_FALSE(probe_image(as_bytes(std::string("\x89PNG\r\n\x1a\n", 8))));
    CHECK_FALSE(probe_image(as_bytes(std::string("\xFF\xD8\xFF\xE0\x00\x10JFIF", 10))));
    std::string truncated = test::make_png(10, 10);
    truncated.resize(20);
    CHECK_FALSE(probe_image(as_bytes(truncated)));
    // Расширение и Content-Type не важны: HTML с «.png» в имени — не изображение.
    CHECK_FALSE(probe_image(as_bytes(std::string("<html><script>alert(1)</script></html>"))));
}

TEST_CASE("image limits: file size, side and pixel count") {
    image_limits_t limits;
    limits.m_max_side = 256;
    CHECK(validate_image(as_bytes(test::make_png(256, 100)), limits));
    auto big = validate_image(as_bytes(test::make_png(300, 100)), limits);
    REQUIRE_FALSE(big);
    CHECK(big.error().m_code == errc_t::limit_exceeded);
    // Заголовок PNG, заявляющий гигантское разрешение (бомба), отсекается без декодирования.
    std::string bomb = test::make_png(16, 16);
    bomb[16] = 0x00;
    bomb[17] = 0x01;
    bomb[18] = 0x00;
    bomb[19] = 0x00; // ширина 65536
    CHECK_FALSE(validate_image(as_bytes(bomb), image_limits_t{}));
    limits = {};
    limits.m_max_bytes = 100;
    CHECK_FALSE(validate_image(as_bytes(test::make_png(64, 64)), limits));
}

TEST_CASE("public address policy blocks internal targets") {
    using boost::asio::ip::make_address;
    for (const char* blocked : {"127.0.0.1", "10.1.2.3", "172.16.0.1", "172.31.255.255", "192.168.1.1", "169.254.169.254",
                                "100.64.0.1", "0.0.0.0", "224.0.0.1", "255.255.255.255", "::1", "::", "fe80::1",
                                "fc00::1", "fd12:3456::1", "::ffff:127.0.0.1", "::ffff:10.0.0.1", "64:ff9b::a00:1",
                                "2002:c0a8:0101::1", "2001:db8::1", "198.18.0.1"}) {
        CHECK_MESSAGE(!net::is_public_address(make_address(blocked)), blocked);
    }
    for (const char* allowed : {"8.8.8.8", "1.1.1.1", "172.32.0.1", "2606:4700:4700::1111", "::ffff:8.8.8.8",
                                "64:ff9b::808:808"}) {
        CHECK_MESSAGE(net::is_public_address(make_address(allowed)), allowed);
    }
}

TEST_CASE("asset store: content addressing, deduplication, validation, garbage collection") {
    const fs::path dir = fs::temp_directory_path() / "pshonhub_test_assets";
    fs::remove_all(dir);
    server::asset_store_config_t config;
    config.m_dir = dir;
    config.m_grace_seconds = 0;
    {
        server::asset_store_t store(config);
        const auto png = test::make_png(40, 30);
        const auto id = net::sha256_hex(png);
        const auto blocked = dir / (id + ".png");
        REQUIRE(fs::create_directory(blocked));
        const auto failed = store.put(png);
        REQUIRE_FALSE(failed);
        CHECK(failed.error().m_code == errc_t::internal);
        CHECK(store.used_bytes() == 0);
        CHECK_FALSE(store.get(id));
        fs::remove(blocked);
        auto first = store.put(png);
        REQUIRE(first);
        CHECK(first->m_id == net::sha256_hex(png));
        CHECK(first->m_info.m_width == 40);
        CHECK(fs::exists(first->m_path));
        auto again = store.put(png);
        REQUIRE(again);
        CHECK(again->m_id == first->m_id);
        CHECK(store.used_bytes() == png.size());

        CHECK_FALSE(store.put("not an image"));
        CHECK_FALSE(store.get("../../etc/passwd"));

        const auto other = store.put(test::make_jpeg(20, 20));
        REQUIRE(other);
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        CHECK(store.collect_garbage({first->m_id}) == 1);
        CHECK(store.get(first->m_id));
        CHECK_FALSE(store.get(other->m_id));
    }
    // Повторный запуск подхватывает файлы с диска и проверяет их.
    {
        server::asset_store_t store(config);
        CHECK(store.used_bytes() > 0);
    }
    fs::remove_all(dir);
}
