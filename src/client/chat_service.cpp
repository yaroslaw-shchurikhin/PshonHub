#include "client/chat_service.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ph::client {

namespace {

constexpr size_t k_max_entries = 1000;

std::string item_key(const media_item_t& item) {
    return item.m_id + "\n" + item.m_locator;
}

chat_view_state_t map_state(media::chat_state_t s) {
    switch (s) {
    case media::chat_state_t::connecting: return chat_view_state_t::connecting;
    case media::chat_state_t::connected: return chat_view_state_t::connected;
    case media::chat_state_t::ended: return chat_view_state_t::ended;
    case media::chat_state_t::failed: return chat_view_state_t::failed;
    }
    return chat_view_state_t::off;
}

} // namespace

chat_service_t::chat_service_t(const media::chat_registry_t& registry, task_queue_t& main,
                               context_factory_t context_factory, std::function<int64_t()> clock_ms)
    : m_registry(registry), m_main(main), m_context_factory(std::move(context_factory)),
      m_clock_ms(std::move(clock_ms)) {}

chat_service_t::~chat_service_t() {
    close();
    m_alive.reset();
}

bool chat_service_t::supports(const media_item_t& item, bool live) const {
    return live && m_registry.find(item) != nullptr;
}

void chat_service_t::follow(const media_item_t* item, bool live, bool enabled) {
    if (m_test_mode) {
        return;
    }
    if (!enabled || !item) {
        close();
        return;
    }
    const std::string key = item_key(*item);
    if (!m_active_key.empty()) {
        if (m_active_key == key) {
            // Эфир может завершиться, пока элемент ещё в плеере: вкладка и история остаются.
            return;
        }
        close();
    }
    if (!live) {
        return;
    }
    media::chat_provider_t* provider = m_registry.find(*item);
    if (!provider) {
        return;
    }
    m_active_key = key;
    m_provider_name = std::string(provider->display_name());
    m_state = chat_view_state_t::connecting;
    m_state_text = default_state_text(m_state);
    const uint64_t gen = ++m_generation;
    ++m_revision;

    std::weak_ptr<int> weak = m_alive;
    media::chat_events_t events;
    events.m_on_messages = [this, weak, gen](std::vector<media::chat_message_t> msgs) {
        m_main.post([this, weak, gen, msgs = std::move(msgs)]() mutable {
            const auto guard = weak.lock();
            if (!guard || gen != m_generation) {
                return;
            }
            apply_messages(std::move(msgs));
        });
    };
    events.m_on_deleted = [this, weak, gen](std::vector<std::string> ids) {
        m_main.post([this, weak, gen, ids = std::move(ids)]() mutable {
            const auto guard = weak.lock();
            if (!guard || gen != m_generation) {
                return;
            }
            apply_deleted(ids);
        });
    };
    events.m_on_author_cleared = [this, weak, gen](std::string author_id) {
        m_main.post([this, weak, gen, author_id = std::move(author_id)]() mutable {
            const auto guard = weak.lock();
            if (!guard || gen != m_generation) {
                return;
            }
            apply_author_cleared(author_id);
        });
    };
    events.m_on_state = [this, weak, gen](media::chat_state_t st, std::string text) {
        m_main.post([this, weak, gen, st, text = std::move(text)]() mutable {
            const auto guard = weak.lock();
            if (!guard || gen != m_generation) {
                return;
            }
            apply_state(st, std::move(text));
        });
    };

    media::chat_context_t ctx = m_context_factory ? m_context_factory(*item) : media::chat_context_t{};
    m_session = provider->open(*item, ctx, std::move(events));
    if (!m_session) {
        m_state = chat_view_state_t::failed;
        m_state_text = "Чат недоступен";
        ++m_revision;
    }
}

void chat_service_t::set_delay_ms(int64_t delay_ms) {
    m_delay_ms = std::max<int64_t>(0, delay_ms);
}

void chat_service_t::close() {
    const bool had_anything = active() || !m_entries.empty() || m_state != chat_view_state_t::off;
    ++m_generation;
    if (m_session) {
        m_session->close();
        m_session.reset();
    }
    m_active_key.clear();
    m_provider_name.clear();
    m_state = chat_view_state_t::off;
    m_state_text.clear();
    m_entries.clear();
    m_test_mode = false;
    if (had_anything) {
        ++m_revision;
    }
}

size_t chat_service_t::visible_count(int64_t now_ms) const {
    if (m_delay_ms <= 0) {
        return m_entries.size();
    }
    const auto it = std::ranges::upper_bound(m_entries, now_ms - m_delay_ms, {}, &chat_entry_t::m_arrived_ms);
    return static_cast<size_t>(it - m_entries.begin());
}

int64_t chat_service_t::next_wakeup_ms(int64_t now_ms) const {
    const size_t vis = visible_count(now_ms);
    if (vis >= m_entries.size()) {
        return std::numeric_limits<int64_t>::max();
    }
    return std::max<int64_t>(1, m_entries[vis].m_arrived_ms + m_delay_ms - now_ms);
}

void chat_service_t::set_test_feed(std::optional<std::vector<media::chat_message_t>> messages, chat_view_state_t state,
                                   std::string provider, std::vector<std::string> deleted_ids) {
    close();
    if (!messages) {
        return;
    }
    m_test_mode = true;
    m_provider_name = std::move(provider);
    m_state = state;
    m_state_text = default_state_text(state);
    const int64_t now = m_clock_ms();
    for (auto& msg : *messages) {
        m_entries.push_back({std::move(msg), now, m_next_seq++, false});
    }
    while (m_entries.size() > k_max_entries) {
        m_entries.pop_front();
    }
    if (!deleted_ids.empty()) {
        apply_deleted(deleted_ids);
    }
    ++m_revision;
}

std::string chat_service_t::default_state_text(chat_view_state_t state) const {
    switch (state) {
    case chat_view_state_t::off: return {};
    case chat_view_state_t::connecting: return "Подключение к чату…";
    case chat_view_state_t::connected: return {};
    case chat_view_state_t::ended: return "Эфир завершён";
    case chat_view_state_t::failed: return "Чат недоступен";
    }
    return {};
}

void chat_service_t::apply_messages(std::vector<media::chat_message_t> messages) {
    if (messages.empty()) {
        return;
    }
    int64_t now = m_clock_ms();
    if (!m_entries.empty()) {
        now = std::max(now, m_entries.back().m_arrived_ms);
    }
    for (auto& msg : messages) {
        m_entries.push_back({std::move(msg), now, m_next_seq++, false});
    }
    while (m_entries.size() > k_max_entries) {
        m_entries.pop_front();
    }
    ++m_revision;
}

void chat_service_t::apply_deleted(const std::vector<std::string>& ids) {
    if (ids.empty()) {
        return;
    }
    bool changed = false;
    for (auto& entry : m_entries) {
        if (entry.m_deleted || entry.m_message.m_id.empty()) {
            continue;
        }
        if (std::ranges::find(ids, entry.m_message.m_id) != ids.end()) {
            entry.m_deleted = true;
            changed = true;
        }
    }
    if (changed) {
        ++m_revision;
    }
}

void chat_service_t::apply_author_cleared(std::string_view author_id) {
    if (author_id.empty()) {
        return;
    }
    bool changed = false;
    for (auto& entry : m_entries) {
        if (!entry.m_deleted && entry.m_message.m_author_id == author_id) {
            entry.m_deleted = true;
            changed = true;
        }
    }
    if (changed) {
        ++m_revision;
    }
}

void chat_service_t::apply_state(media::chat_state_t state, std::string text) {
    m_state = map_state(state);
    m_state_text = text.empty() ? default_state_text(m_state) : std::move(text);
    ++m_revision;
}

} // namespace ph::client
