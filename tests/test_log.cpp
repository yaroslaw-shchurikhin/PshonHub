#include "core/log.hpp"
#include "core/paths.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct temp_dir_t {
    fs::path m_path;
    explicit temp_dir_t(std::string_view tag) {
        m_path = fs::temp_directory_path() / ("ph-test-log-" + std::string(tag));
        std::error_code ec;
        fs::remove_all(m_path, ec);
        fs::create_directories(m_path, ec);
    }
    ~temp_dir_t() {
        std::error_code ec;
        fs::remove_all(m_path, ec);
    }
};

std::vector<std::string> list_names(const fs::path& dir) {
    std::vector<std::string> out;
    for (const auto& entry : fs::directory_iterator(dir)) {
        out.push_back(ph::path_to_utf8(entry.path().filename()));
    }
    std::ranges::sort(out);
    return out;
}

std::string read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("open_run_log keeps only last N runs and ignores unrelated files") {
    temp_dir_t dir("retain");
    // Посторонние файлы в том же каталоге не должны удаляться.
    std::ofstream(dir.m_path / "pshonhub-updater.log") << "updater\n";
    std::ofstream(dir.m_path / "notes.txt") << "notes\n";

    // 2026-01-02 03:04:05 UTC = 1767323045 s.
    constexpr int64_t k_base_ms = 1767323045'000LL;
    for (int i = 0; i < 5; ++i) {
        auto run = ph::log::open_run_log(dir.m_path, "pshonhub", 3, k_base_ms + i * 1000LL);
        REQUIRE(run.m_sink);
        run.m_sink({ph::log::level_t::info, k_base_ms + i * 1000LL + 250, "main", "run " + std::to_string(i)});
        const std::string content = read_all(run.m_path);
        CHECK(content.find("2026-01-02 03:04:0" + std::to_string(5 + i) + ".250Z [info] main: run " +
                           std::to_string(i)) != std::string::npos);
    }

    const auto names = list_names(dir.m_path);
    CHECK(names == std::vector<std::string>{
                       "notes.txt",
                       "pshonhub-2026-01-02_03-04-07Z.log",
                       "pshonhub-2026-01-02_03-04-08Z.log",
                       "pshonhub-2026-01-02_03-04-09Z.log",
                       "pshonhub-updater.log",
                   });
}

TEST_CASE("open_run_log disambiguates same-second launches in chronological order") {
    temp_dir_t dir("collision");
    constexpr int64_t k_ts_ms = 1767323045'000LL;

    auto first = ph::log::open_run_log(dir.m_path, "pshonhub", 3, k_ts_ms);
    auto second = ph::log::open_run_log(dir.m_path, "pshonhub", 3, k_ts_ms);
    auto third = ph::log::open_run_log(dir.m_path, "pshonhub", 3, k_ts_ms);
    REQUIRE(first.m_sink);
    REQUIRE(second.m_sink);
    REQUIRE(third.m_sink);
    CHECK(ph::path_to_utf8(first.m_path.filename()) == "pshonhub-2026-01-02_03-04-05Z.log");
    CHECK(ph::path_to_utf8(second.m_path.filename()) == "pshonhub-2026-01-02_03-04-05Z_002.log");
    CHECK(ph::path_to_utf8(third.m_path.filename()) == "pshonhub-2026-01-02_03-04-05Z_003.log");
    // На Windows открытый файл нельзя удалить: отпускаем дескрипторы завершившихся запусков.
    first.m_sink = {};
    second.m_sink = {};
    third.m_sink = {};

    // Четвёртый и пятый запуски в ту же секунду сохраняют монотонный порядок суффиксов.
    auto fourth = ph::log::open_run_log(dir.m_path, "pshonhub", 3, k_ts_ms);
    REQUIRE(fourth.m_sink);
    fourth.m_sink = {};
    auto fifth = ph::log::open_run_log(dir.m_path, "pshonhub", 3, k_ts_ms);
    REQUIRE(fifth.m_sink);
    fifth.m_sink = {};
    CHECK(list_names(dir.m_path) == std::vector<std::string>{
                                        "pshonhub-2026-01-02_03-04-05Z_003.log",
                                        "pshonhub-2026-01-02_03-04-05Z_004.log",
                                        "pshonhub-2026-01-02_03-04-05Z_005.log",
                                    });
}

TEST_CASE("open_run_log never deletes the newly created file when clock moves backwards") {
    temp_dir_t dir("backwards");
    constexpr int64_t k_later_ms = 1767323100'000LL;
    constexpr int64_t k_earlier_ms = 1767323000'000LL;

    REQUIRE(ph::log::open_run_log(dir.m_path, "pshonhub", 2, k_later_ms).m_sink);
    REQUIRE(ph::log::open_run_log(dir.m_path, "pshonhub", 2, k_later_ms + 1000).m_sink);

    auto current = ph::log::open_run_log(dir.m_path, "pshonhub", 2, k_earlier_ms);
    REQUIRE(current.m_sink);
    CHECK(fs::exists(current.m_path));
    CHECK(list_names(dir.m_path).size() == 2);
}

TEST_CASE("native log path spelling survives conversion") {
    const std::string name = "logs/\xd0\xaf\xf0\x9f\x8e\xae.log";
    CHECK(ph::path_to_utf8(ph::utf8_to_path(name)) == name);
#ifndef _WIN32
    CHECK(ph::path_to_utf8(ph::utf8_to_path("\xff")) == "\xff");
#endif
}
