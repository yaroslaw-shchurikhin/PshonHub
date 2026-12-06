#include "platform/capture/capture.hpp"

#include "core/time.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <string_view>
#include <thread>

namespace ph::capture {

namespace {

constexpr int k_default_width = 1280;
constexpr int k_default_height = 720;
constexpr int k_audio_chunk = 480; // 10 мс при 48 кГц

// Варианты картинки: "test" меняется целиком (худший случай, как игра или видео); "test:desktop" —
// неподвижный «рабочий стол» с небольшим движущимся окном; "test:idle" — то же, но окно 2 с
// движется и 3 с стоит. Как опрашивающий захват (X11, PrintWindow), источник отдаёт кадры с
// заданной частотой, даже если они не изменились.
enum class pattern_t { full, desktop, idle, still };

pattern_t pattern_of(std::string_view id) {
    if (id == "test:desktop") {
        return pattern_t::desktop;
    }
    if (id == "test:idle") {
        return pattern_t::idle;
    }
    if (id == "test:still") {
        return pattern_t::still;
    }
    return pattern_t::full;
}

class test_session_t final : public session_t {
public:
    test_session_t(const options_t& options, callbacks_t callbacks)
        : m_options(options), m_callbacks(std::move(callbacks)), m_pattern(pattern_of(options.m_source_id)) {
        m_width = options.m_width > 0 ? options.m_width & ~1 : k_default_width;
        m_height = options.m_height > 0 ? options.m_height & ~1 : k_default_height;
        m_fps = options.m_fps > 0 ? options.m_fps : 30;
        m_video_thread = std::thread([this] { video_loop(); });
        m_audio_mode = options.m_audio;
        if (m_audio_mode != audio_mode_t::none) {
            m_audio_thread = std::thread([this] { audio_loop(); });
        }
    }

    ~test_session_t() override { stop(); }
    audio_mode_t audio_mode() const override { return m_audio_mode; }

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
            if (m_pattern == pattern_t::full) {
                draw(*pixels, index);
            } else {
                draw_desktop(*pixels, index, fps);
            }
            ++index;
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

    void draw_desktop(std::vector<uint8_t>& out, int64_t index, double fps) const {
        // Фон — мелкие «строки текста» на светлом поле: такой экран дорог для кодировщика,
        // но не меняется.
        for (int y = 0; y < m_height; ++y) {
            uint8_t* row = out.data() + static_cast<size_t>(y) * m_width * 4;
            const bool text_line = (y % 18) >= 4 && (y % 18) < 13;
            for (int x = 0; x < m_width; ++x) {
                const uint32_t h = static_cast<uint32_t>(x / 7) * 2654435761u ^ static_cast<uint32_t>(y / 18) * 40503u;
                const bool ink = text_line && (x % 7) < 5 && (h >> 13) % 5 != 0 && ((x * 31 + y * 17) % 3) != 0;
                const uint8_t v = ink ? 40 : 235;
                row[x * 4 + 0] = v;
                row[x * 4 + 1] = v;
                row[x * 4 + 2] = ink ? 40 : 238;
                row[x * 4 + 3] = 255;
            }
        }
        // Окно с градиентом, которое ездит по экрану; у "test:idle" — 2 с движения, 3 с покоя.
        int64_t step = m_pattern == pattern_t::still ? 0 : index;
        if (m_pattern == pattern_t::idle) {
            const auto per_second = static_cast<int64_t>(std::max(1.0, fps));
            const int64_t cycle = index / (5 * per_second);
            const int64_t in_cycle = std::min(index % (5 * per_second), 2 * per_second);
            step = cycle * 2 * per_second + in_cycle;
        }
        const int box_w = m_width / 4;
        const int box_h = m_height / 4;
        const int span_x = m_width - box_w;
        const int span_y = m_height - box_h;
        const int bx = static_cast<int>((step * 6) % (2 * span_x));
        const int by = static_cast<int>((step * 3) % (2 * span_y));
        const int x0 = bx < span_x ? bx : 2 * span_x - bx;
        const int y0 = by < span_y ? by : 2 * span_y - by;
        for (int y = y0; y < y0 + box_h; ++y) {
            uint8_t* row = out.data() + static_cast<size_t>(y) * m_width * 4;
            for (int x = x0; x < x0 + box_w; ++x) {
                row[x * 4 + 0] = static_cast<uint8_t>(255 * (x - x0) / box_w);
                row[x * 4 + 1] = 153;
                row[x * 4 + 2] = static_cast<uint8_t>(255 * (y - y0) / box_h);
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
    pattern_t m_pattern = pattern_t::full;
    int m_width = 0;
    int m_height = 0;
    std::mutex m_mutex;
    double m_fps = 30;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_repeat{false};
    std::thread m_video_thread;
    std::thread m_audio_thread;
    audio_mode_t m_audio_mode = audio_mode_t::none;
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
        auto desktop = source;
        desktop.m_id = "test:desktop";
        desktop.m_title = "Испытательный рабочий стол";
        auto idle = source;
        idle.m_id = "test:idle";
        idle.m_title = "Испытательный рабочий стол с паузами";
        auto still = source;
        still.m_id = "test:still";
        still.m_title = "Неподвижная испытательная картинка";
        return std::vector<source_t>{source, desktop, idle, still};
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
