#pragma once

#include "core/cancel.hpp"
#include "core/task_queue.hpp"
#include "core/time.hpp"
#include "media/streamer.hpp"
#include "protocol/types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::client {

// Клиентская служба проверки статусов стримеров комнаты: следит за списком protocol::streamer_t,
// асинхронно опрашивает площадки через media::streamer_registry_t и доставляет результаты в GUI-поток.
class streamer_service_t {
public:
    using context_factory_t = std::function<media::streamer_check_context_t(std::string_view platform)>;

    streamer_service_t(const media::streamer_registry_t& registry, task_queue_t& main,
                       context_factory_t context_factory,
                       std::function<int64_t()> clock_ms = [] { return time::steady_ms(); });
    ~streamer_service_t();

    streamer_service_t(const streamer_service_t&) = delete;
    streamer_service_t& operator=(const streamer_service_t&) = delete;

    void sync(const std::vector<protocol::streamer_t>& streamers, bool active_view, bool window_visible);
    void refresh_now(bool force = false);
    void clear();

    const media::streamer_status_t* status(std::string_view id) const;
    size_t live_count() const;
    bool checking() const { return m_in_flight > 0; }
    int64_t last_checked_ms() const { return m_last_checked_ms; }
    uint64_t revision() const { return m_revision; }
    int64_t next_wakeup_ms(int64_t now_ms) const;

    std::optional<media::parsed_channel_t> parse_channel(std::string_view input) const;
    bool matches_queue_item(const protocol::streamer_t& streamer, const media_item_t& item) const;

    // Фиксированные статусы для самотеста интерфейса (без сетевых запросов).
    void set_test_statuses(std::optional<std::map<std::string, media::streamer_status_t>> statuses,
                           int64_t checked_ms = 0);

private:
    void start_check(std::vector<protocol::streamer_t> targets, bool update_poll_time);
    void apply_results(uint64_t gen, const std::vector<media::streamer_status_t>& results, bool update_poll_time);

    const media::streamer_registry_t& m_registry;
    task_queue_t& m_main;
    context_factory_t m_context_factory;
    std::function<int64_t()> m_clock_ms;

    std::shared_ptr<int> m_alive = std::make_shared<int>(1);
    std::shared_ptr<cancel_source_t> m_cancel;
    std::vector<protocol::streamer_t> m_channels;
    std::map<std::string, media::streamer_status_t, std::less<>> m_statuses;

    bool m_active_view = false;
    bool m_window_visible = true;
    int64_t m_last_checked_ms = 0;
    int64_t m_last_started_ms = 0;
    int64_t m_next_poll_ms = 0;
    size_t m_in_flight = 0;
    uint64_t m_generation = 0;
    uint64_t m_revision = 0;
    bool m_test_mode = false;
};

} // namespace ph::client
