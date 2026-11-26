#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace ph {

namespace detail {

struct cancel_state_t {
    std::atomic<bool> m_cancelled{false};
    std::mutex m_mutex;
    std::vector<std::pair<uint64_t, std::function<void()>>> m_callbacks;
    uint64_t m_next_id = 1;
};

} // namespace detail

class cancel_token_t;

// Подписка на отмену; автоматически снимается при разрушении (RAII).
class cancel_subscription_t {
public:
    cancel_subscription_t() = default;
    cancel_subscription_t(std::shared_ptr<detail::cancel_state_t> state, uint64_t id)
        : m_state(std::move(state)), m_id(id) {}
    cancel_subscription_t(const cancel_subscription_t&) = delete;
    cancel_subscription_t& operator=(const cancel_subscription_t&) = delete;
    cancel_subscription_t(cancel_subscription_t&& other) noexcept
        : m_state(std::move(other.m_state)), m_id(other.m_id) {}
    cancel_subscription_t& operator=(cancel_subscription_t&& other) noexcept {
        if (this != &other) {
            reset();
            m_state = std::move(other.m_state);
            m_id = other.m_id;
        }
        return *this;
    }
    ~cancel_subscription_t() { reset(); }

    void reset() {
        if (!m_state) {
            return;
        }
        std::lock_guard lock(m_state->m_mutex);
        std::erase_if(m_state->m_callbacks, [this](const auto& entry) { return entry.first == m_id; });
        m_state.reset();
    }

private:
    std::shared_ptr<detail::cancel_state_t> m_state;
    uint64_t m_id = 0;
};

class cancel_token_t {
public:
    cancel_token_t() = default;
    explicit cancel_token_t(std::shared_ptr<detail::cancel_state_t> state) : m_state(std::move(state)) {}

    bool cancelled() const noexcept { return m_state && m_state->m_cancelled.load(std::memory_order_acquire); }

    // Колбэк вызывается сразу, если отмена уже произошла.
    [[nodiscard]] cancel_subscription_t on_cancel(std::function<void()> callback) const {
        if (!m_state) {
            return {};
        }
        std::unique_lock lock(m_state->m_mutex);
        if (m_state->m_cancelled.load()) {
            lock.unlock();
            callback();
            return {};
        }
        const uint64_t id = m_state->m_next_id++;
        m_state->m_callbacks.emplace_back(id, std::move(callback));
        return cancel_subscription_t(m_state, id);
    }

private:
    std::shared_ptr<detail::cancel_state_t> m_state;
};

class cancel_source_t {
public:
    cancel_source_t() : m_state(std::make_shared<detail::cancel_state_t>()) {}

    cancel_token_t token() const { return cancel_token_t(m_state); }

    void cancel() {
        std::vector<std::pair<uint64_t, std::function<void()>>> callbacks;
        {
            std::lock_guard lock(m_state->m_mutex);
            if (m_state->m_cancelled.exchange(true)) {
                return;
            }
            callbacks.swap(m_state->m_callbacks);
        }
        for (auto& [id, callback] : callbacks) {
            callback();
        }
    }

    bool cancelled() const noexcept { return m_state->m_cancelled.load(); }

private:
    std::shared_ptr<detail::cancel_state_t> m_state;
};

} // namespace ph
