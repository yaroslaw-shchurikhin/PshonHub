#include "platform/capture/capture.hpp"

#include "core/time.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <thread>

namespace ph::capture {

namespace {

constexpr int k_default_width = 1280;
constexpr int k_default_height = 720;
constexpr int k_audio_chunk = 480; // 10 мс при 48 кГц

class test_session_t final : public session_t {
public:
    test_session_t(const options_t& options, callbacks_t callbacks)
        : m_options(options), m_callbacks(std::move(callbacks)) {
        m_width = options.m_width > 0 ? options.m_width & ~1 : k_default_width;
        m_height = options.m_height > 0 ? options.m_height & ~1 : k_default_height;
        m_fps = options.m_fps > 0 ? options.m_fps : 30;
        m_video_thread = std::thread([this] { video_loop(); });
        if (options.m_audio != audio_mode_t::none) {
            m_audio_thread = std::thread([this] { audio_loop(); });
        }
    }

    ~test_session_t() override { stop(); }

    void set_frame_rate(double fps) override {
        std::lock_guard lock(m_mutex);
        m_fps = fps;
    }

    void repeat_last_frame() override { m_repeat = true; }

    void stop() override {
        m_stop = true;
        if (m_video_thread.joinable()) {
            m_video_thread.join();
        }
        if (m_audio_thread.joinable()) {
            m_audio_thread.join();
        }
    }

private:
    void video_loop() {
        auto next = std::chrono::steady_clock::now();
        int64_t index = 0;
        while (!m_stop) {
            double fps = 0;
            {
                std::lock_guard lock(m_mutex);
                fps = m_fps;
            }
            if (fps <= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                next = std::chrono::steady_clock::now();
                continue;
            }
            next += std::chrono::microseconds(static_cast<int64_t>(1e6 / fps));
            std::this_thread::sleep_until(next);
            auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(m_width) * m_height * 4);
            draw(*pixels, index++);
            video_frame_t frame;
            frame.m_capture_us = time::steady_us();
            frame.m_width = m_width;
            frame.m_height = m_height;
            frame.m_format = pixel_format_t::bgra;
            frame.m_storage = frame_storage_t::cpu;
            frame.m_full_range = true;
            frame.m_cpu.m_format = pixel_format_t::bgra;
            frame.m_cpu.m_planes[0] = pixels->data();
            frame.m_cpu.m_strides[0] = m_width * 4;
            frame.m_hold = pixels;
            if (m_callbacks.m_on_video) {
                m_callbacks.m_on_video(frame);
            }
        }
    }

    void draw(std::vector<uint8_t>& out, int64_t index) const {
        const int bar = static_cast<int>((index * 8) % m_width);
        for (int y = 0; y < m_height; ++y) {
            uint8_t* row = out.data() + static_cast<size_t>(y) * m_width * 4;
            for (int x = 0; x < m_width; ++x) {
                const bool moving = x >= bar && x < bar + m_width / 16;
                row[x * 4 + 0] = moving ? 0 : static_cast<uint8_t>(x * 255 / m_width);
                row[x * 4 + 1] = moving ? 153 : static_cast<uint8_t>(y * 255 / m_height);
                row[x * 4 + 2] = moving ? 255 : static_cast<uint8_t>((x + y + index) & 0xFF);
                row[x * 4 + 3] = 255;
            }
        }
    }

    void audio_loop() {
        auto next = std::chrono::steady_clock::now();
        double phase = 0;
        while (!m_stop) {
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);
            audio_frame_t frame;
            frame.m_capture_us = time::steady_us() - 10'000;
            frame.m_samples.resize(k_audio_chunk * 2);
            for (int i = 0; i < k_audio_chunk; ++i) {
                const float v = static_cast<float>(0.2 * std::sin(phase));
                phase += 2 * std::numbers::pi * 440.0 / 48000.0;
                frame.m_samples[static_cast<size_t>(i) * 2] = v;
                frame.m_samples[static_cast<size_t>(i) * 2 + 1] = v;
            }
            if (m_callbacks.m_on_audio) {
                m_callbacks.m_on_audio(frame);
            }
        }
    }

    options_t m_options;
    callbacks_t m_callbacks;
    int m_width = 0;
    int m_height = 0;
    std::mutex m_mutex;
    double m_fps = 30;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_repeat{false};
    std::thread m_video_thread;
    std::thread m_audio_thread;
};

class test_backend_t final : public backend_t {
public:
    backend_caps_t caps() const override {
        backend_caps_t caps;
        caps.m_name = "test";
        caps.m_displays = true;
        caps.m_system_audio = true;
        caps.m_scaling = true;
        return caps;
    }

    result_t<std::vector<source_t>> list_sources() override {
        source_t source;
        source.m_id = "test";
        source.m_kind = source_kind_t::display;
        source.m_title = "Испытательная картинка";
        source.m_width = k_default_width;
        source.m_height = k_default_height;
        source.m_refresh = 60;
        return std::vector<source_t>{source};
    }

    result_t<std::unique_ptr<session_t>> start(const options_t& options, callbacks_t callbacks) override {
        return std::unique_ptr<session_t>(std::make_unique<test_session_t>(options, std::move(callbacks)));
    }
};

} // namespace

std::unique_ptr<backend_t> make_test_backend() {
    return std::make_unique<test_backend_t>();
}

} // namespace ph::capture
