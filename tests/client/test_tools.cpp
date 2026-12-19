#include "net/http_client.hpp"
#include "test_support.hpp"
#include "tools/dependencies.hpp"
#include "tools/process.hpp"
#include "tools/ytdlp.hpp"
#include "tools/zip_extract.hpp"

#include <doctest/doctest.h>
#include <zlib.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace ph;
namespace fs = std::filesystem;

namespace {

struct zip_file_t {
    std::string m_name;
    std::string m_data;
    bool m_deflate = true;
    uint32_t m_unix_mode = 0100644;
    int32_t m_crc_delta = 0; // для проверки отказа на испорченной CRC
};

void put16(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
}

void put32(std::string& out, uint32_t v) {
    put16(out, v & 0xFFFF);
    put16(out, v >> 16);
}

std::string raw_deflate(const std::string& data) {
    z_stream z{};
    deflateInit2(&z, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    std::string out(deflateBound(&z, static_cast<uLong>(data.size())), '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    z.avail_in = static_cast<uInt>(data.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = static_cast<uInt>(out.size());
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}

// Минимальный zip-архив (как у PyInstaller-сборок yt-dlp): локальные заголовки, каталог, EOCD.
std::string make_zip(const std::vector<zip_file_t>& files) {
    std::string out;
    std::string central;
    for (const auto& f : files) {
        const std::string packed = f.m_deflate ? raw_deflate(f.m_data) : f.m_data;
        const uint32_t crc =
            static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(f.m_data.data()), static_cast<uInt>(f.m_data.size())) +
                                  f.m_crc_delta);
        const uint32_t offset = static_cast<uint32_t>(out.size());
        const uint16_t method = f.m_deflate ? 8 : 0;
        put32(out, 0x04034b50);
        put16(out, 20);
        put16(out, 0);
        put16(out, method);
        put32(out, 0);
        put32(out, crc);
        put32(out, static_cast<uint32_t>(packed.size()));
        put32(out, static_cast<uint32_t>(f.m_data.size()));
        put16(out, static_cast<uint32_t>(f.m_name.size()));
        put16(out, 0);
        out += f.m_name;
        out += packed;

        put32(central, 0x02014b50);
        put16(central, (3u << 8) | 20); // создан в unix
        put16(central, 20);
        put16(central, 0);
        put16(central, method);
        put32(central, 0);
        put32(central, crc);
        put32(central, static_cast<uint32_t>(packed.size()));
        put32(central, static_cast<uint32_t>(f.m_data.size()));
        put16(central, static_cast<uint32_t>(f.m_name.size()));
        put16(central, 0);
        put16(central, 0);
        put16(central, 0);
        put16(central, 0);
        put32(central, f.m_unix_mode << 16);
        put32(central, offset);
        central += f.m_name;
    }
    const uint32_t dir_offset = static_cast<uint32_t>(out.size());
    out += central;
    put32(out, 0x06054b50);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<uint32_t>(files.size()));
    put16(out, static_cast<uint32_t>(files.size()));
    put32(out, static_cast<uint32_t>(central.size()));
    put32(out, dir_offset);
    put16(out, 0);
    return out;
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

fs::path fresh_dir(const char* name) {
    const fs::path dir = fs::temp_directory_path() / name;
    fs::remove_all(dir);
    return dir;
}

} // namespace

TEST_CASE("zip extraction: stored and deflated files, directories, executable bit") {
    const fs::path dir = fresh_dir("pshonhub_zip_ok");
    const std::string big(200000, 'x');
    const auto zip = make_zip({
        {"tool", "#!/bin/sh\necho ok\n", false, 0100755},
        {"_internal/", "", false, 040755},
        {"_internal/lib/data.bin", big, true, 0100644},
        {"_internal/имя.txt", "юникод", true, 0100644},
    });
    REQUIRE(tools::extract_zip(zip, dir));
    CHECK(read_file(dir / "tool") == "#!/bin/sh\necho ok\n");
    CHECK(read_file(dir / "_internal" / "lib" / "data.bin") == big);
    CHECK(read_file(dir / "_internal" / fs::path(u8"имя.txt")) == "юникод");
#if !defined(_WIN32)
    CHECK((fs::status(dir / "tool").permissions() & fs::perms::owner_exec) != fs::perms::none);
    CHECK((fs::status(dir / "_internal" / "lib" / "data.bin").permissions() & fs::perms::owner_exec) == fs::perms::none);
#endif
    fs::remove_all(dir);
}

TEST_CASE("zip extraction rejects unsafe or corrupted archives") {
    const fs::path base = fresh_dir("pshonhub_zip_bad");
    const fs::path dir = base / "out";
    CHECK_FALSE(tools::extract_zip(make_zip({{"../escape.txt", "x"}}), dir));
    CHECK_FALSE(tools::extract_zip(make_zip({{"a/../../escape.txt", "x"}}), dir));
    CHECK_FALSE(tools::extract_zip(make_zip({{"/abs.txt", "x"}}), dir));
    CHECK_FALSE(tools::extract_zip(make_zip({{"C:/win.txt", "x"}}), dir));
    CHECK_FALSE(tools::extract_zip(make_zip({{"a\\b.txt", "x"}}), dir));
    CHECK_FALSE(tools::extract_zip(make_zip({{"link", "/etc/passwd", false, 0120777}}), dir));
    CHECK_FALSE(tools::extract_zip(make_zip({{"bad.txt", "data", true, 0100644, 1}}), dir));
    CHECK_FALSE(tools::extract_zip("not a zip at all, definitely", dir));
    tools::zip_limits_t limits;
    limits.m_max_total_size = 1000;
    CHECK_FALSE(tools::extract_zip(make_zip({{"big.bin", std::string(5000, 'a')}}), dir, limits));
    CHECK_FALSE(fs::exists(base / "escape.txt"));
    fs::remove_all(base);
}

TEST_CASE("dependency manager prefers the yt-dlp directory build over the single-file one") {
    const fs::path root = fresh_dir("pshonhub_deps_onedir");
    const fs::path bundled = root / "bundled";
    const fs::path managed = root / "managed";
    fs::create_directories(bundled / "ytdlp");
    fs::create_directories(managed);
    const auto make_exe = [](const fs::path& path) {
        std::ofstream(path) << "#!/bin/sh\necho 2099.01.01\n";
        fs::permissions(path, fs::perms::owner_all);
    };
    const char* exe = tools::dependency_manager_t::onedir_executable_name();
    make_exe(bundled / "ytdlp" / exe);
#if defined(_WIN32)
    make_exe(bundled / "yt-dlp.exe");
#else
    make_exe(bundled / "yt-dlp");
#endif
    tools::dependency_manager_t deps(managed, bundled);
    CHECK(deps.ytdlp_config().m_executable == bundled / "ytdlp" / exe);
    // Однофайловая копия, скачанная прежней версией, не перебивает быструю поставляемую.
#if defined(_WIN32)
    make_exe(managed / "yt-dlp.exe");
#else
    make_exe(managed / "yt-dlp");
#endif
    CHECK(tools::dependency_manager_t(managed, bundled).ytdlp_config().m_executable == bundled / "ytdlp" / exe);
    // Управляемая сборка-каталог (обновлённая из приложения) важнее поставляемой.
    fs::create_directories(managed / "ytdlp");
    make_exe(managed / "ytdlp" / exe);
    tools::dependency_manager_t deps2(managed, bundled);
    CHECK(deps2.ytdlp_config().m_executable == managed / "ytdlp" / exe);
    CHECK(std::string(tools::dependency_manager_t::release_asset_name()).ends_with(".zip"));
    fs::remove_all(root);
}

// Проверка на настоящем архиве релиза yt-dlp: PSHONHUB_TEST_YTDLP_ZIP=<путь к yt-dlp_*.zip>.
TEST_CASE("real yt-dlp directory build extracts and has the expected executable") {
    const char* path = std::getenv("PSHONHUB_TEST_YTDLP_ZIP");
    if (path == nullptr) {
        return;
    }
    const fs::path dir = fresh_dir("pshonhub_real_ytdlp");
    const std::string zip = read_file(path);
    REQUIRE(tools::extract_zip(zip, dir));
    CHECK(fs::is_regular_file(dir / tools::dependency_manager_t::onedir_executable_name()));
    CHECK(fs::is_directory(dir / "_internal"));
    MESSAGE("extracted to " << dir.string());
}

// Настоящая установка из релизов GitHub: PSHONHUB_TEST_YTDLP_INSTALL=1 [PSHONHUB_TEST_PROXY=host:port].
TEST_CASE("installing yt-dlp from the official release replaces the managed directory build") {
    if (std::getenv("PSHONHUB_TEST_YTDLP_INSTALL") == nullptr) {
        return;
    }
    std::optional<net::socks_proxy_t> proxy;
    if (const char* p = std::getenv("PSHONHUB_TEST_PROXY")) {
        proxy = net::socks_proxy_t::parse(p);
    }
    const fs::path managed = fresh_dir("pshonhub_deps_install");
    fs::create_directories(managed);
    std::ofstream(managed / "yt-dlp") << "old single-file build";
    test::io_thread_t io;
    net::http_client_t http(io.io());
    tools::dependency_manager_t deps(managed, {});
    for (int round = 0; round < 2; ++round) { // второй раз — замена уже установленного каталога
        auto version = deps.update_ytdlp(http, proxy, {});
        REQUIRE_MESSAGE(version, (version ? std::string() : version.error().m_message));
        CHECK_FALSE(version->empty());
        MESSAGE("installed " << *version);
    }
    CHECK(deps.ytdlp_config().m_executable == managed / "ytdlp" / tools::dependency_manager_t::onedir_executable_name());
    CHECK_FALSE(fs::exists(managed / "yt-dlp"));
    CHECK_FALSE(fs::exists(managed / "ytdlp.old"));
    const auto status = deps.check_ytdlp({});
    CHECK(status.m_working);
    MESSAGE("yt-dlp " << status.m_version << " at " << status.m_path.string());
    fs::remove_all(managed);
}

#if !defined(_WIN32)
TEST_CASE("run_process does not hang on grandchild holding inherited pipes") {
    tools::process_options_t options;
    options.m_timeout = std::chrono::seconds(10);
    const auto t0 = std::chrono::steady_clock::now();
    auto res = tools::run_process("/bin/sh", {"-c", "(sleep 5) >/dev/null 2>&1 & printf ok; sleep 5 &"}, options);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    REQUIRE(res);
    CHECK(res->m_exit_code == 0);
    CHECK(res->m_stdout == "ok");
    CHECK(elapsed < std::chrono::seconds(2));
}

TEST_CASE("run_process cancellation does not hang when grandchild inherits pipes") {
    cancel_source_t cancel;
    tools::process_options_t options;
    options.m_timeout = std::chrono::seconds(10);
    options.m_cancel = cancel.token();
    std::jthread killer([&cancel] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancel.cancel();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto res = tools::run_process("/bin/sh", {"-c", "sleep 5 & sleep 5"}, options);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    REQUIRE_FALSE(res);
    CHECK(res.error().m_code == errc_t::cancelled);
    CHECK(elapsed < std::chrono::seconds(2));
}

TEST_CASE("run_process uses working directory when specified") {
    const fs::path dir = fresh_dir("pshonhub_proc_cwd");
    fs::create_directories(dir);
    tools::process_options_t options;
    options.m_timeout = std::chrono::seconds(10);
    options.m_working_dir = dir;
    auto res = tools::run_process("/bin/sh", {"-c", "pwd"}, options);
    REQUIRE(res);
    CHECK(res->m_exit_code == 0);
    std::string out = res->m_stdout;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    CHECK(fs::weakly_canonical(out) == fs::weakly_canonical(dir));
    fs::remove_all(dir);
}

TEST_CASE("ytdlp_t::dump_json runs in temp directory with --no-check-formats") {
    const fs::path dir = fresh_dir("pshonhub_ytdlp_cwd");
    fs::create_directories(dir);
    const fs::path script = dir / "yt-dlp";
    const fs::path cwd_file = dir / "cwd.txt";
    const fs::path args_file = dir / "args.txt";
    {
        std::ofstream out(script);
        out << "#!/bin/sh\n"
            << "pwd > '" << cwd_file.string() << "'\n"
            << "printf '%s' \"$*\" > '" << args_file.string() << "'\n"
            << "echo '{}'\n";
    }
    fs::permissions(script, fs::perms::owner_all);
    tools::ytdlp_t tool([&] {
        tools::ytdlp_config_t config;
        config.m_executable = script;
        return config;
    });
    auto res = tool.dump_json("https://example.com/video", {}, std::nullopt, {});
    REQUIRE(res);
    std::string cwd = read_file(cwd_file);
    while (!cwd.empty() && (cwd.back() == '\n' || cwd.back() == '\r')) {
        cwd.pop_back();
    }
    const std::string args = read_file(args_file);
    CHECK(args.find("--no-check-formats") != std::string::npos);
    CHECK(fs::weakly_canonical(cwd) == fs::weakly_canonical(fs::temp_directory_path()));
    fs::remove_all(dir);
}

TEST_CASE("ytdlp_t::dump_json resolves relative executable/runtime, forwards proxy, and cancels cleanly") {
    const fs::path dir = fresh_dir("pshonhub_ytdlp_rel");
    fs::create_directories(dir);
    const fs::path orig_cwd = fs::current_path();
    const fs::path script = dir / "yt-dlp";
    const fs::path js_bin = dir / "deno";
    const fs::path args_file = dir / "args.txt";
    {
        std::ofstream out(script);
        out << "#!/bin/sh\n"
            << "printf '%s' \"$*\" > '" << args_file.string() << "'\n"
            << "echo '{\"id\":\"ok\"}'\n";
    }
    {
        std::ofstream out(js_bin);
        out << "#!/bin/sh\nexit 0\n";
    }
    fs::permissions(script, fs::perms::owner_all);
    fs::permissions(js_bin, fs::perms::owner_all);

    struct cwd_guard_t {
        fs::path m_prev;
        ~cwd_guard_t() {
            std::error_code ec;
            fs::current_path(m_prev, ec);
        }
    } guard{orig_cwd};
    fs::current_path(dir);

    tools::ytdlp_t tool([&] {
        tools::ytdlp_config_t config;
        config.m_executable = fs::path("yt-dlp");
        config.m_js_runtime = fs::path("deno");
        config.m_js_runtime_name = "deno";
        return config;
    });
    net::socks_proxy_t proxy;
    proxy.m_host = "127.0.0.1";
    proxy.m_port = 1080;
    auto res = tool.dump_json("https://example.com/video", {}, proxy, {});
    REQUIRE(res);
    CHECK((*res)["id"] == "ok");
    const std::string args = read_file(args_file);
    CHECK(args.find("--proxy socks5h://127.0.0.1:1080") != std::string::npos);
    CHECK(args.find("--js-runtimes deno:" + fs::weakly_canonical(dir / "deno").string()) != std::string::npos);

    // Cancellation of slow fake yt-dlp
    const fs::path slow = dir / "yt-dlp-slow";
    {
        std::ofstream out(slow);
        out << "#!/bin/sh\nsleep 10\necho '{}'\n";
    }
    fs::permissions(slow, fs::perms::owner_all);
    tools::ytdlp_t slow_tool([&] {
        tools::ytdlp_config_t config;
        config.m_executable = slow;
        config.m_timeout = std::chrono::seconds(10);
        return config;
    });
    cancel_source_t cancel;
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        cancel.cancel();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto cancelled = slow_tool.dump_json("https://example.com/slow", {}, std::nullopt, cancel.token());
    canceller.join();
    REQUIRE_FALSE(cancelled);
    CHECK(cancelled.error().m_code == errc_t::cancelled);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));

    fs::current_path(orig_cwd);
    fs::remove_all(dir);
}
#endif
