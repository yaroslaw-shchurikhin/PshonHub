#include "core/log.hpp"

#include "core/paths.hpp"
#include "core/time.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <utility>

namespace ph::log {

namespace {

constexpr size_t k_ring_capacity = 500;

struct logger_state_t {
    std::mutex m_mutex;
    std::vector<sink_t> m_sinks;
    std::deque<record_t> m_ring;
};

logger_state_t& state() {
    static logger_state_t instance;
    return instance;
}

std::atomic<level_t> g_min_level{level_t::info};

} // namespace

void set_min_level(level_t level) {
    g_min_level.store(level);
}

level_t min_level() {
    return g_min_level.load(std::memory_order_relaxed);
}

void add_sink(sink_t sink) {
    auto& s = state();
    std::lock_guard lock(s.m_mutex);
    s.m_sinks.push_back(std::move(sink));
}

void write(level_t level, std::string_view channel, std::string text) {
    if (level < min_level()) {
        return;
    }
    record_t record{level, time::system_ms(), std::string(channel), std::move(text)};
    auto& s = state();
    std::lock_guard lock(s.m_mutex);
    for (const auto& sink : s.m_sinks) {
        sink(record);
    }
    s.m_ring.push_back(std::move(record));
    if (s.m_ring.size() > k_ring_capacity) {
        s.m_ring.pop_front();
    }
}

std::vector<record_t> recent(size_t max_count) {
    auto& s = state();
    std::lock_guard lock(s.m_mutex);
    const size_t count = std::min(max_count, s.m_ring.size());
    return {s.m_ring.end() - static_cast<std::ptrdiff_t>(count), s.m_ring.end()};
}

const char* level_name(level_t level) {
    switch (level) {
    case level_t::trace: return "trace";
    case level_t::debug: return "debug";
    case level_t::info: return "info";
    case level_t::warn: return "warn";
    case level_t::error: return "error";
    }
    return "?";
}

sink_t stderr_sink() {
    return [](const record_t& record) {
        std::fprintf(stderr, "[%s] %s: %s\n", level_name(record.m_level), record.m_channel.c_str(),
                     record.m_text.c_str());
    };
}

namespace {

// Формат имени: <prefix>-YYYY-MM-DD_HH-MM-SSZ[_NNN].log
bool is_run_log_name(std::string_view name, std::string_view prefix) {
    constexpr std::string_view k_pattern = "0000-00-00_00-00-00Z";
    constexpr std::string_view k_ext = ".log";
    const size_t min_size = prefix.size() + 1 + k_pattern.size() + k_ext.size();
    if (name.size() < min_size || !name.starts_with(prefix) || name[prefix.size()] != '-' || !name.ends_with(k_ext)) {
        return false;
    }
    const std::string_view stamp = name.substr(prefix.size() + 1, k_pattern.size());
    for (size_t i = 0; i < k_pattern.size(); ++i) {
        if (k_pattern[i] == '0') {
            if (stamp[i] < '0' || stamp[i] > '9') {
                return false;
            }
        } else if (stamp[i] != k_pattern[i]) {
            return false;
        }
    }
    const std::string_view tail =
        name.substr(prefix.size() + 1 + k_pattern.size(), name.size() - min_size);
    if (tail.empty()) {
        return true;
    }
    if (tail.size() < 2 || tail[0] != '_') {
        return false;
    }
    return std::ranges::all_of(tail.substr(1), [](char c) { return c >= '0' && c <= '9'; });
}

} // namespace

run_log_t open_run_log(const std::filesystem::path& dir, std::string_view prefix, size_t keep_runs,
                       std::optional<int64_t> now_ms) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const int64_t ts_ms = now_ms.value_or(time::system_ms());
    const auto at = std::chrono::floor<std::chrono::seconds>(
        std::chrono::sys_time<std::chrono::milliseconds>{std::chrono::milliseconds(ts_ms)});
    const std::string base = std::format("{}-{:%Y-%m-%d_%H-%M-%SZ}", prefix, at);

    // Если в ту же секунду уже были запуски, берём суффикс больше максимального,
    // а '_' > '.' сохраняет хронологический порядок при сортировке по имени.
    const std::string plain_name = base + ".log";
    const std::string suffix_prefix = base + "_";
    size_t max_suffix = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = path_to_utf8(entry.path().filename());
        if (name == plain_name) {
            max_suffix = std::max<size_t>(max_suffix, 1);
        } else if (name.size() > suffix_prefix.size() + 4 && name.starts_with(suffix_prefix) && name.ends_with(".log")) {
            const std::string_view digits =
                std::string_view(name).substr(suffix_prefix.size(), name.size() - suffix_prefix.size() - 4);
            size_t value = 0;
            const auto [ptr, conv_ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
            if (conv_ec == std::errc() && ptr == digits.data() + digits.size()) {
                max_suffix = std::max(max_suffix, value);
            }
        }
    }
    const std::filesystem::path path =
        dir / utf8_to_path(max_suffix == 0 ? plain_name : std::format("{}_{:03}.log", base, max_suffix + 1));

    auto file = std::make_shared<std::ofstream>(path, std::ios::out | std::ios::trunc);
    if (!*file) {
        return {};
    }

    const size_t max_others = std::max<size_t>(1, keep_runs) - 1;
    const std::string self_name = path_to_utf8(path.filename());
    std::vector<std::pair<std::string, std::filesystem::path>> others;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::error_code item_ec;
        if (!entry.is_regular_file(item_ec)) {
            continue;
        }
        const std::string name = path_to_utf8(entry.path().filename());
        if (name != self_name && is_run_log_name(name, prefix)) {
            others.emplace_back(name, entry.path());
        }
    }
    if (others.size() > max_others) {
        std::ranges::sort(others, {}, &std::pair<std::string, std::filesystem::path>::first);
        const size_t remove_count = others.size() - max_others;
        for (size_t i = 0; i < remove_count; ++i) {
            std::error_code rm_ec;
            std::filesystem::remove(others[i].second, rm_ec);
        }
    }

    sink_t sink = [file = std::move(file)](const record_t& r) {
        // Время UTC: по нему жалобу «пропал звук около часа ночи» можно сопоставить с журналом сервера.
        const std::chrono::sys_time<std::chrono::milliseconds> rec_at{std::chrono::milliseconds(r.m_time_ms)};
        *file << std::format("{:%Y-%m-%d %H:%M:%S}Z ", rec_at) << "[" << level_name(r.m_level) << "] " << r.m_channel
              << ": " << r.m_text << "\n";
        file->flush();
    };
    return {std::move(path), std::move(sink)};
}

} // namespace ph::log
