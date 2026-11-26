#include "core/log.hpp"

#include "core/time.hpp"

#include <atomic>
#include <cstdio>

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

} // namespace ph::log
