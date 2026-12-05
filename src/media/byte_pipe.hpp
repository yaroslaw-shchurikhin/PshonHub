#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace ph::media {

// Ограниченный поток байтов внутри процесса: источник пишет, плеер читает из своего потока.
// Запись никогда не блокирует: при переполнении она отклоняется, и источник сам решает,
// что выбросить (для прямых трансляций — всё до следующего опорного кадра).
class byte_pipe_t {
public:
    explicit byte_pipe_t(size_t capacity) : m_buffer(std::max<size_t>(capacity, 4096)) {}

    bool write(const uint8_t* data, size_t size) {
        {
            std::lock_guard lock(m_mutex);
            if (m_closed || m_cancelled || size > m_buffer.size() - m_size) {
                return false;
            }
            size_t tail = (m_head + m_size) % m_buffer.size();
            size_t left = size;
            while (left > 0) {
                const size_t chunk = std::min(left, m_buffer.size() - tail);
                std::memcpy(m_buffer.data() + tail, data + (size - left), chunk);
                tail = (tail + chunk) % m_buffer.size();
                left -= chunk;
            }
            m_size += size;
            m_written += size;
        }
        m_cv.notify_all();
        return true;
    }

    // Конец потока: читатель получит оставшиеся данные, затем 0.
    void close() {
        {
            std::lock_guard lock(m_mutex);
            m_closed = true;
        }
        m_cv.notify_all();
    }

    // Прервать ожидание читателя (плеер закрывает поток).
    void cancel() {
        {
            std::lock_guard lock(m_mutex);
            m_cancelled = true;
        }
        m_cv.notify_all();
    }

    // > 0 — прочитано байт, 0 — конец потока, -1 — отменено.
    int64_t read(uint8_t* out, size_t capacity) {
        std::unique_lock lock(m_mutex);
        m_cv.wait(lock, [&] { return m_size > 0 || m_closed || m_cancelled; });
        if (m_cancelled) {
            return -1;
        }
        if (m_size == 0) {
            return 0;
        }
        const size_t total = std::min(capacity, m_size);
        size_t done = 0;
        while (done < total) {
            const size_t chunk = std::min(total - done, m_buffer.size() - m_head);
            std::memcpy(out + done, m_buffer.data() + m_head, chunk);
            m_head = (m_head + chunk) % m_buffer.size();
            done += chunk;
        }
        m_size -= total;
        m_read += total;
        return static_cast<int64_t>(total);
    }

    size_t buffered() const {
        std::lock_guard lock(m_mutex);
        return m_size;
    }
    size_t capacity() const { return m_buffer.size(); }
    uint64_t total_written() const {
        std::lock_guard lock(m_mutex);
        return m_written;
    }
    bool cancelled() const {
        std::lock_guard lock(m_mutex);
        return m_cancelled;
    }

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<uint8_t> m_buffer;
    size_t m_head = 0;
    size_t m_size = 0;
    uint64_t m_written = 0;
    uint64_t m_read = 0;
    bool m_closed = false;
    bool m_cancelled = false;
};

} // namespace ph::media
