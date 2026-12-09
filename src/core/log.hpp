#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::log {

enum class level_t : uint8_t { trace, debug, info, warn, error };

struct record_t {
    level_t m_level;
    int64_t m_time_ms;
    std::string m_channel;
    std::string m_text;
};

using sink_t = std::function<void(const record_t&)>;

// Единственный процессный логгер. Настраивается один раз при старте приложения.
void set_min_level(level_t level);
level_t min_level();
void add_sink(sink_t sink);
void write(level_t level, std::string_view channel, std::string text);

// Кольцевой буфер последних сообщений — для окна диагностики.
std::vector<record_t> recent(size_t max_count);

sink_t stderr_sink();

struct run_log_t {
    std::filesystem::path m_path;
    sink_t m_sink;
};

// Создаёт файл журнала текущего запуска (<prefix>-YYYY-MM-DD_HH-MM-SSZ.log) в dir и удаляет
// более старые журналы того же префикса, оставляя не больше keep_runs последних запусков.
run_log_t open_run_log(const std::filesystem::path& dir, std::string_view prefix, size_t keep_runs,
                       std::optional<int64_t> now_ms = std::nullopt);

const char* level_name(level_t level);

template <typename... args_t>
void trace(std::string_view channel, std::format_string<args_t...> fmt, args_t&&... args) {
    if (min_level() <= level_t::trace) {
        write(level_t::trace, channel, std::format(fmt, std::forward<args_t>(args)...));
    }
}

template <typename... args_t>
void debug(std::string_view channel, std::format_string<args_t...> fmt, args_t&&... args) {
    if (min_level() <= level_t::debug) {
        write(level_t::debug, channel, std::format(fmt, std::forward<args_t>(args)...));
    }
}

template <typename... args_t>
void info(std::string_view channel, std::format_string<args_t...> fmt, args_t&&... args) {
    if (min_level() <= level_t::info) {
        write(level_t::info, channel, std::format(fmt, std::forward<args_t>(args)...));
    }
}

template <typename... args_t>
void warn(std::string_view channel, std::format_string<args_t...> fmt, args_t&&... args) {
    if (min_level() <= level_t::warn) {
        write(level_t::warn, channel, std::format(fmt, std::forward<args_t>(args)...));
    }
}

template <typename... args_t>
void error(std::string_view channel, std::format_string<args_t...> fmt, args_t&&... args) {
    write(level_t::error, channel, std::format(fmt, std::forward<args_t>(args)...));
}

} // namespace ph::log
