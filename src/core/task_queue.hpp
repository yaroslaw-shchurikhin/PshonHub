#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <utility>

namespace ph {

// Очередь задач для потока-владельца (обычно GUI-поток). Фоновые потоки кладут
// задачи через post(), владелец выполняет их в drain(). Функция пробуждения
// позволяет разбудить событийный цикл без активного ожидания.
class task_queue_t {
public:
    using task_t = std::function<void()>;

    explicit task_queue_t(std::function<void()> wakeup = {}) : m_wakeup(std::move(wakeup)) {}

    void set_wakeup(std::function<void()> wakeup) {
        std::lock_guard lock(m_mutex);
        m_wakeup = std::move(wakeup);
    }

    void post(task_t task) {
        std::function<void()> wakeup;
        {
            std::lock_guard lock(m_mutex);
            const bool was_empty = m_tasks.empty();
            m_tasks.push_back(std::move(task));
            if (was_empty) {
                wakeup = m_wakeup;
            }
        }
        if (wakeup) {
            wakeup();
        }
    }

    // Возвращает количество выполненных задач.
    size_t drain() {
        std::deque<task_t> tasks;
        {
            std::lock_guard lock(m_mutex);
            tasks.swap(m_tasks);
        }
        for (auto& task : tasks) {
            task();
        }
        return tasks.size();
    }

    bool empty() const {
        std::lock_guard lock(m_mutex);
        return m_tasks.empty();
    }

private:
    mutable std::mutex m_mutex;
    std::deque<task_t> m_tasks;
    std::function<void()> m_wakeup;
};

} // namespace ph
