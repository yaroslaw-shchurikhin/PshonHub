#include "core/strings.hpp"

#include <doctest/doctest.h>

using namespace ph;

TEST_CASE("utf8 validation") {
    CHECK(str::is_valid_utf8("hello"));
    CHECK(str::is_valid_utf8("Привет, мир 👋"));
    CHECK_FALSE(str::is_valid_utf8("\xC0\xAF"));         // overlong
    CHECK_FALSE(str::is_valid_utf8("\xED\xA0\x80"));     // суррогат
    CHECK_FALSE(str::is_valid_utf8("abc\xE2\x82"));      // обрыв
    CHECK_FALSE(str::is_valid_utf8("\xFF"));
}

TEST_CASE("utf8 truncation keeps code points intact") {
    const std::string text = "ПРИВЕТ";
    const auto cut = str::truncate_utf8(text, 5);
    CHECK(cut == "ПР");
    CHECK(str::is_valid_utf8(cut));
}

TEST_CASE("utf8 lowercasing") {
    CHECK(str::to_lower_utf8("") == "");
    CHECK(str::to_lower_utf8("Hello, World! 123") == "hello, world! 123");
    CHECK(str::to_lower_utf8("ПРИВЕТ, ЁЖИК! ЄІЇҐ") == "привет, ёжик! єіїґ");
    CHECK(str::to_lower_utf8("ÜBER ŁÓDŹ Ÿ") == "über łódź ÿ");
    CHECK(str::to_lower_utf8("Музыка 👋 テスト") == "музыка 👋 テスト");
    CHECK(str::to_lower_utf8(std::string("A\xFF\xC0\xAF" "Б", 6)) == std::string("a\xFF\xC0\xAF" "б", 6));
}

TEST_CASE("url parsing") {
    auto u = str::parse_url("socks5h://user:p%40ss@127.0.0.1:2080");
    REQUIRE(u);
    CHECK(u->m_scheme == "socks5h");
    CHECK(u->m_user == "user");
    CHECK(u->m_password == "p@ss");
    CHECK(u->m_host == "127.0.0.1");
    CHECK(u->m_port == 2080);

    u = str::parse_url("wss://example.com/ws?room=abc");
    REQUIRE(u);
    CHECK(u->effective_port() == 443);
    CHECK(u->m_target == "/ws?room=abc");
    CHECK(str::query_param(u->m_target, "room") == "abc");

    u = str::parse_url("http://[::1]:8080");
    REQUIRE(u);
    CHECK(u->m_host == "::1");
    CHECK(u->host_port() == "[::1]:8080");

    CHECK_FALSE(str::parse_url("not a url"));
    CHECK_FALSE(str::parse_url("http://host:99999/"));
}

TEST_CASE("duration formatting") {
    CHECK(str::format_duration(0) == "0:00");
    CHECK(str::format_duration(65) == "1:05");
    CHECK(str::format_duration(3725) == "1:02:05");
}

TEST_CASE("stream urls in error messages are shortened to hosts") {
    CHECK(str::shorten_urls("EDL: Could not open source file 'https://rr2---sn-x.googlevideo.com/videoplayback?expire=1&sig=AB'.") ==
          "EDL: Could not open source file 'rr2---sn-x.googlevideo.com'.");
    CHECK(str::shorten_urls("Failed to open http://a.example/x y https://b.example/z") == "Failed to open a.example y b.example");
    CHECK(str::shorten_urls("no urls, just httpd text") == "no urls, just httpd text");
    CHECK(str::shorten_urls("") == "");
}
