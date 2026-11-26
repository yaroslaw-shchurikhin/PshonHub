#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace ph {

// Небольшой пул потоков для блокирующих операций (внешние процессы, разбор метаданных).
// Потоки спят на condition_variable, пока нет задач.
class worker_pool_t {
public:
    explicit worker_pool_t(size_t thread_count) {
        for (size_t i = 0; i < thread_count; ++i) {
            m_threads.emplace_back([this] { run(); });
        }
    }

    worker_pool_t(const worker_pool_t&) = delete;
    worker_pool_t& operator=(const worker_pool_t&) = delete;

    ~worker_pool_t() { shutdown(); }

    // Дожидается завершения уже поставленных задач и останавливает потоки.
    // Вызывать до разрушения объектов, на которые ссылаются задачи.
    void shutdown() {
        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
        }
        m_cv.notify_all();
        for (auto& thread : m_threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    void submit(std::function<void()> task) {
        {
            std::lock_guard lock(m_mutex);
            m_tasks.push_back(std::move(task));
        }
        m_cv.notify_one();
    }

private:
    void run() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this] { return m_stopping || !m_tasks.empty(); });
                if (m_tasks.empty()) {
                    return;
                }
                task = std::move(m_tasks.front());
                m_tasks.pop_front();
            }
            task();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::function<void()>> m_tasks;
    bool m_stopping = false;
    std::vector<std::thread> m_threads;
};

} // namespace ph
