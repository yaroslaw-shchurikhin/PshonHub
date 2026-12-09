#pragma once

#include "core/task_queue.hpp"
#include "core/time.hpp"
#include "media/chat.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::client {

enum class chat_view_state_t { off, connecting, connected, ended, failed };

struct chat_entry_t {
    media::chat_message_t m_message;
    int64_t m_arrived_ms = 0;
    uint64_t m_seq = 0;
    bool m_deleted = false;
};

// Клиентская служба чата прямого эфира: следит за текущим элементом комнаты, хранит ленту
// сообщений с учётом задержки плеера и передаёт события из сетевого потока в GUI-поток.
class chat_service_t {
public:
    using context_factory_t = std::function<media::chat_context_t(const media_item_t&)>;

    chat_service_t(const media::chat_registry_t& registry, task_queue_t& main, context_factory_t context_factory,
                   std::function<int64_t()> clock_ms = [] { return time::steady_ms(); });
    ~chat_service_t();

    chat_service_t(const chat_service_t&) = delete;
    chat_service_t& operator=(const chat_service_t&) = delete;

    bool supports(const media_item_t& item, bool live) const;
    void follow(const media_item_t* item, bool live, bool enabled);
    void set_delay_ms(int64_t delay_ms);
    void close();

    bool active() const { return !m_active_key.empty() || m_test_mode; }
    chat_view_state_t state() const { return m_state; }
    const std::string& state_text() const { return m_state_text; }
    std::string_view provider_name() const { return m_provider_name; }
    const std::deque<chat_entry_t>& entries() const { return m_entries; }
    size_t visible_count(int64_t now_ms) const;
    int64_t next_wakeup_ms(int64_t now_ms) const;
    uint64_t revision() const { return m_revision; }

    // Тестовая лента для самотеста интерфейса (без сети, active() == true до сброса).
    void set_test_feed(std::optional<std::vector<media::chat_message_t>> messages, chat_view_state_t state,
                       std::string provider = "Twitch", std::vector<std::string> deleted_ids = {});

private:
    std::string default_state_text(chat_view_state_t state) const;
    void apply_messages(std::vector<media::chat_message_t> messages);
    void apply_deleted(const std::vector<std::string>& ids);
    void apply_author_cleared(std::string_view author_id);
    void apply_state(media::chat_state_t state, std::string text);

    const media::chat_registry_t& m_registry;
    task_queue_t& m_main;
    context_factory_t m_context_factory;
    std::function<int64_t()> m_clock_ms;

    std::shared_ptr<int> m_alive = std::make_shared<int>(1);
    std::unique_ptr<media::chat_session_t> m_session;
    std::string m_active_key;
    std::string m_provider_name;
    chat_view_state_t m_state = chat_view_state_t::off;
    std::string m_state_text;
    std::deque<chat_entry_t> m_entries;
    int64_t m_delay_ms = 0;
    uint64_t m_generation = 0;
    uint64_t m_next_seq = 1;
    uint64_t m_revision = 0;
    bool m_test_mode = false;
};

} // namespace ph::client
