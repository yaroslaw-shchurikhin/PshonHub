#include "client/live_service.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "live/rate_control.hpp"
#include "protocol/messages.hpp"

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <format>
#include <tuple>

namespace ph::client {

using protocol::json_t;

namespace {

constexpr std::string_view k_log = "live";
constexpr int64_t k_tick_us = 50'000;
constexpr int64_t k_stats_interval_us = 500'000;
constexpr int64_t k_session_timeout_us = 10'000'000;   // нет stream_session или соединения
constexpr int64_t k_broken_after_us = 4'000'000;       // соединение потеряно — переподключение
constexpr int k_max_attempts = 6;
constexpr std::string_view k_test_source = "test";
constexpr int64_t k_preview_interval_us = 33'000; // предпросмотр не чаще ~30 к/с
constexpr double k_preview_dialog_fps = 15.0;
constexpr double k_preview_live_max_fps = 30.0;
constexpr int k_preview_max_w = 1280;
constexpr int k_preview_max_h = 720;

AVPixelFormat to_av_pixfmt(capture::pixel_format_t format) {
    switch (format) {
    case capture::pixel_format_t::bgra: return AV_PIX_FMT_BGRA;
    case capture::pixel_format_t::nv12: return AV_PIX_FMT_NV12;
    case capture::pixel_format_t::p010: return AV_PIX_FMT_P010LE;
    }
    return AV_PIX_FMT_NONE;
}

int64_t backoff_us(int attempt) {
    return std::min<int64_t>(16'000'000, 1'000'000LL << std::min(attempt, 4));
}

} // namespace

// ---- поток для плеера --------------------------------------------------------------

struct live_service_t::feed_t final : media::live_feed_t {
    feed_t(std::string stream, std::shared_ptr<std::atomic<int64_t>> offset, std::shared_ptr<std::atomic<double>> floor)
        : m_stream(std::move(stream)), m_offset(std::move(offset)), m_floor(std::move(floor)) {
        m_controller.set_floor_ms(m_floor->load());
    }

    std::shared_ptr<media::byte_pipe_t> pipe() const override {
        std::lock_guard lock(m_mutex);
        return m_receiver && m_receiver->started() ? m_receiver->pipe() : nullptr;
    }

    uint64_t generation() const override {
        std::lock_guard lock(m_mutex);
        if (!m_receiver || !m_receiver->started()) {
            return 0;
        }
        return (m_serial << 32) | (m_receiver->pipe_generation() & 0xffffffffu);
    }

    double on_position(int64_t now_us, double position) override {
        std::lock_guard lock(m_mutex);
        if (!m_receiver) {
            return 1.0;
        }
        const auto origin = m_receiver->origin_server_us();
        if (!origin) {
            return m_speed;
        }
        const int64_t server_now = now_us + m_offset->load();
        if (m_receiver->waiting_for_data(position, now_us)) {
            // Экран автора не меняется: последний кадр показан, новых нет. Задержка не растёт.
            m_controller.hold();
            m_speed = 1.0;
            return m_speed;
        }
        m_latency_ms = static_cast<double>(server_now - (*origin + static_cast<int64_t>(position * 1e6))) / 1000.0;
        m_receiver->report_latency(m_latency_ms);
        if (now_us - m_last_control_us < 100'000) {
            return m_speed;
        }
        m_last_control_us = now_us;
        const auto stats = m_receiver->stats();
        const auto decision = m_controller.update(now_us, m_latency_ms,
                                                  static_cast<double>(std::max<int64_t>(stats.m_peer.m_rtt_ms, 0)),
                                                  stats.m_video.m_jitter_ms);
        m_floor->store(m_controller.floor_ms());
        if (now_us - m_last_log_us >= 1'000'000) {
            m_last_log_us = now_us;
            log::debug(k_log, "stream {}: latency {:.0f} ms (target {:.0f}), speed {:.3f}, unread {} bytes", m_stream,
                       m_latency_ms, decision.m_target_ms, decision.m_speed, stats.m_pipe_bytes);
        }
        if (decision.m_resync) {
            log::info(k_log, "stream {}: {:.0f} ms behind, restarting from a keyframe", m_stream, m_latency_ms);
            ++m_latency_restarts;
            m_receiver->resync();
            m_controller.reset();
            m_speed = 1.0;
        } else {
            m_speed = decision.m_speed;
        }
        return m_speed;
    }

    void resync() override {
        std::lock_guard lock(m_mutex);
        if (m_receiver) {
            m_receiver->resync();
        }
        m_controller.reset();
        m_speed = 1.0;
    }

    void set_audio_only(bool audio_only) override { m_audio_only = audio_only; }

    void set_paused(bool paused) override {
        std::lock_guard lock(m_mutex);
        if (m_paused == paused) {
            return;
        }
        m_paused = paused;
        if (m_receiver) {
            m_receiver->set_paused(paused);
        }
    }

    std::string state_text() const override {
        std::lock_guard lock(m_mutex);
        return m_state;
    }

    bool failed() const override {
        std::lock_guard lock(m_mutex);
        return m_failed;
    }

    // GUI-поток.
    void attach(std::shared_ptr<live::receiver_t> receiver) {
        std::lock_guard lock(m_mutex);
        m_receiver = std::move(receiver);
        if (m_receiver) {
            m_receiver->set_paused(m_paused); // новое соединение во время паузы
        }
        ++m_serial;
        m_controller.reset();
        m_speed = 1.0;
        m_state = m_receiver ? std::string() : std::string("Подключение…");
    }

    void fail(std::string reason) {
        std::lock_guard lock(m_mutex);
        m_receiver.reset();
        m_failed = true;
        m_state = std::move(reason);
    }

    std::pair<double, double> latency() const {
        std::lock_guard lock(m_mutex);
        return {m_latency_ms, m_speed};
    }

    uint64_t latency_restarts() const {
        std::lock_guard lock(m_mutex);
        return m_latency_restarts;
    }

    const std::string m_stream;
    std::atomic<bool> m_audio_only{false};

private:
    std::shared_ptr<std::atomic<int64_t>> m_offset;
    std::shared_ptr<std::atomic<double>> m_floor; // граница задержки вывода звука этого компьютера
    mutable std::mutex m_mutex;
    std::shared_ptr<live::receiver_t> m_receiver;
    uint64_t m_serial = 0;
    std::string m_state = "Подключение…";
    bool m_failed = false;
    bool m_paused = false;
    live::latency_controller_t m_controller;
    int64_t m_last_control_us = 0;
    int64_t m_last_log_us = 0;
    double m_speed = 1.0;
    double m_latency_ms = -1;
    uint64_t m_latency_restarts = 0;
};

// ---- доступ источника live (рабочие потоки) ----------------------------------------

struct live_service_t::hub_state_t final : sources::live_hub_t {
    result_t<media::playback_request_t> open(std::string_view stream_id, const cancel_token_t& cancel) override {
        (void)cancel;
        std::shared_ptr<feed_t> feed;
        std::string title;
        {
            std::lock_guard lock(m_mutex);
            if (!m_main || !m_decoders_ready) {
                return make_error(errc_t::unsupported, "трансляции недоступны: декодеры ещё проверяются");
            }
            const auto it = std::ranges::find_if(m_streams, [&](const auto& s) { return s.m_id == stream_id; });
            if (it == m_streams.end()) {
                return make_error(errc_t::not_found, "трансляция завершена");
            }
            title = it->m_name;
            if (it->m_owner == m_member_id) {
                media::playback_request_t request;
                request.m_title = title;
                request.m_is_live = true;
                request.m_seekable = false;
                request.m_placeholder = "Вы ведёте эту трансляцию — зрители видят её, у вас она не воспроизводится";
                return request;
            }
            auto& slot = m_feeds[std::string(stream_id)];
            feed = slot.lock();
            if (!feed) {
                feed = std::make_shared<feed_t>(std::string(stream_id), m_offset, m_output_floor);
                slot = feed;
            }
            m_main->post([] {}); // разбудить GUI-поток: он начнёт соединение
        }
        media::playback_request_t request;
        request.m_title = title;
        request.m_is_live = true;
        request.m_seekable = false;
        request.m_feed = feed;
        request.m_pipe_format = "nut";
        request.m_low_latency = true;
        return request;
    }

    std::mutex m_mutex;
    bool m_decoders_ready = false;
    std::string m_member_id;
    std::vector<protocol::stream_info_t> m_streams;
    std::map<std::string, std::weak_ptr<feed_t>> m_feeds;
    std::shared_ptr<std::atomic<int64_t>> m_offset;
    std::shared_ptr<std::atomic<double>> m_output_floor = std::make_shared<std::atomic<double>>(0);
    task_queue_t* m_main = nullptr;
};

// ---- соединение со своей трансляцией у зрителя ---------------------------------------

struct live_service_t::watch_t {
    std::string m_stream;
    std::weak_ptr<feed_t> m_feed;
    std::shared_ptr<live::receiver_t> m_receiver;
    bool m_waiting_session = false;
    int64_t m_watch_seq = 0;
    int64_t m_requested_us = 0;
    int64_t m_bad_since_us = 0;
    int64_t m_retry_at_us = 0;
    int m_attempts = 0;
    bool m_audio_only = false;
    bool m_ended = false;
};

// Кадры захвата -> отправитель (потоки захвата). Отправитель появляется после ответа сервера.
struct live_service_t::capture_sink_t {
    void set(std::shared_ptr<live::sender_t> sender) {
        std::lock_guard lock(m_mutex);
        m_sender = std::move(sender);
    }
    std::shared_ptr<live::sender_t> get() {
        std::lock_guard lock(m_mutex);
        return m_sender;
    }

    std::mutex m_mutex;
    std::shared_ptr<live::sender_t> m_sender;
};

// Буфер локального предпросмотра: переводит кадры захвата (BGRA/NV12/P010) в RGBA8 с уменьшением
// до k_preview_max_w×k_preview_max_h не чаще ~30 к/с. При выключенном предпросмотре не тратит CPU.
struct live_service_t::preview_buffer_t {
    explicit preview_buffer_t(task_queue_t* main) : m_main(main) {}
    ~preview_buffer_t() {
        if (m_sws) {
            sws_freeContext(m_sws);
        }
    }
    preview_buffer_t(const preview_buffer_t&) = delete;
    preview_buffer_t& operator=(const preview_buffer_t&) = delete;

    void set_enabled(bool enabled) {
        m_enabled.store(enabled, std::memory_order_relaxed);
    }

    void detach_main() {
        m_enabled.store(false, std::memory_order_relaxed);
        std::lock_guard lock(m_sws_mutex);
        m_main = nullptr;
    }

    void clear() {
        std::lock_guard lock(m_frame_mutex);
        m_frame.m_width = 0;
        m_frame.m_height = 0;
        m_frame.m_source_width = 0;
        m_frame.m_source_height = 0;
        m_frame.m_rgba.clear();
        m_last_push_us.store(0, std::memory_order_relaxed);
    }

    void push(const capture::video_frame_t& frame, uint64_t expected_epoch) {
        if (!m_enabled.load(std::memory_order_relaxed)) {
            return;
        }
        if (m_epoch.load(std::memory_order_relaxed) != expected_epoch) {
            return;
        }
        const int64_t now_us = frame.m_capture_us > 0 ? frame.m_capture_us : time::steady_us();
        const int64_t prev_us = m_last_push_us.load(std::memory_order_relaxed);
        if (prev_us != 0 && now_us - prev_us < k_preview_interval_us) {
            return;
        }
        if (frame.m_width <= 0 || frame.m_height <= 0) {
            return;
        }
        capture::cpu_view_t view = frame.m_cpu;
        if (frame.m_storage != capture::frame_storage_t::cpu && (!frame.m_map_cpu || !frame.m_map_cpu(view))) {
            return;
        }
        if (!view.m_planes[0]) {
            return;
        }
        const AVPixelFormat src_fmt = to_av_pixfmt(view.m_format);
        if (src_fmt == AV_PIX_FMT_NONE) {
            return;
        }

        int dst_w = frame.m_width;
        int dst_h = frame.m_height;
        if (dst_w > k_preview_max_w || dst_h > k_preview_max_h) {
            const double scale = std::min(static_cast<double>(k_preview_max_w) / dst_w,
                                          static_cast<double>(k_preview_max_h) / dst_h);
            dst_w = std::max(2, static_cast<int>(std::lround(dst_w * scale)) & ~1);
            dst_h = std::max(2, static_cast<int>(std::lround(dst_h * scale)) & ~1);
        }

        std::lock_guard sws_lock(m_sws_mutex);
        if (!m_main || !m_enabled.load(std::memory_order_relaxed) ||
            m_epoch.load(std::memory_order_relaxed) != expected_epoch) {
            return;
        }
        m_sws = sws_getCachedContext(m_sws, frame.m_width, frame.m_height, src_fmt, dst_w, dst_h, AV_PIX_FMT_RGBA,
                                     SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!m_sws) {
            return;
        }
        if (src_fmt != AV_PIX_FMT_BGRA) {
            const int* coeffs =
                sws_getCoefficients(frame.m_color == capture::color_t::bt2020_pq ? SWS_CS_BT2020 : SWS_CS_ITU709);
            const int src_range = frame.m_full_range ? 1 : 0;
            sws_setColorspaceDetails(m_sws, coeffs, src_range, coeffs, 1, 0, 1 << 16, 1 << 16);
        }
        m_scratch.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4);
        const uint8_t* src_data[4] = {view.m_planes[0], view.m_planes[1], nullptr, nullptr};
        const int src_stride[4] = {view.m_strides[0], view.m_strides[1], 0, 0};
        uint8_t* dst_data[4] = {m_scratch.data(), nullptr, nullptr, nullptr};
        const int dst_stride[4] = {dst_w * 4, 0, 0, 0};
        sws_scale(m_sws, src_data, src_stride, 0, frame.m_height, dst_data, dst_stride);

        if (m_epoch.load(std::memory_order_relaxed) != expected_epoch) {
            return;
        }
        {
            std::lock_guard frame_lock(m_frame_mutex);
            ++m_frame.m_serial;
            m_frame.m_width = dst_w;
            m_frame.m_height = dst_h;
            m_frame.m_source_width = frame.m_width;
            m_frame.m_source_height = frame.m_height;
            m_frame.m_rgba.swap(m_scratch);
        }
        m_last_push_us.store(now_us, std::memory_order_relaxed);
        m_main->post([] {});
    }

    bool take(uint64_t& last_serial, live_preview_frame_t& out) const {
        std::lock_guard lock(m_frame_mutex);
        if (m_frame.m_serial == last_serial || m_frame.m_width <= 0 || m_frame.m_height <= 0 || m_frame.m_rgba.empty()) {
            return false;
        }
        last_serial = m_frame.m_serial;
        out = m_frame;
        return true;
    }

    uint64_t next_epoch() {
        const uint64_t e = m_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
        clear();
        return e;
    }

    std::atomic<bool> m_enabled{false};
    std::atomic<uint64_t> m_epoch{0};
    std::atomic<int64_t> m_last_push_us{0};

private:
    std::mutex m_sws_mutex;
    task_queue_t* m_main = nullptr;
    SwsContext* m_sws = nullptr;
    std::vector<uint8_t> m_scratch;

    mutable std::mutex m_frame_mutex;
    live_preview_frame_t m_frame;
};

// ---- сервис ------------------------------------------------------------------------------

live_service_t::live_service_t(room_client_t& room, worker_pool_t& pool, task_queue_t& main, notify_t notify,
                               backend_factory_t backend_factory)
    : m_room(room), m_pool(pool), m_main(main), m_notify(std::move(notify)),
      m_backend_factory(std::move(backend_factory)), m_hub(std::make_shared<hub_state_t>()),
      m_preview(std::make_shared<preview_buffer_t>(&main)) {
    m_hub->m_offset = m_clock_offset;
    m_hub->m_main = &m_main;
    probe(false);
}

struct live_service_t::capture_start_t {
    std::mutex m_mutex;
    cancel_source_t m_cancel;
    std::shared_ptr<capture::session_t> m_session;
};

live_service_t::~live_service_t() {
    shutdown();
}

void live_service_t::shutdown() {
    if (!std::exchange(*m_alive, false)) {
        return;
    }
    if (m_preview) {
        m_preview->detach_main();
    }
    {
        std::lock_guard lock(m_hub->m_mutex);
        m_hub->m_main = nullptr;
    }
    stop_dialog_preview(true);
    stop_local("", false);
    for (auto& [id, watch] : m_watches) {
        if (auto feed = watch->m_feed.lock()) {
            feed->attach(nullptr);
        }
        drop_receiver(*watch);
    }
    m_watches.clear();
}

std::shared_ptr<sources::live_hub_t> live_service_t::hub() const {
    return m_hub;
}

void live_service_t::probe(bool encoders) {
    if (m_caps.m_probing || (m_caps.m_encoders_ready && encoders) || (m_caps.m_decoders_ready && !encoders)) {
        return;
    }
    m_caps.m_probing = true;
    m_pool.submit([this, alive = m_alive, &main = m_main, factory = m_backend_factory, encoders] {
        auto backend = std::shared_ptr<capture::backend_t>(factory());
        const auto hw = capture::query_hw_decode();
        auto media = live::probe_media_caps(hw, encoders);
        main.post([this, alive, encoders, backend = std::move(backend), media = std::move(media)]() mutable {
            if (!*alive) {
                return;
            }
            m_caps.m_probing = false;
            m_caps.m_media = std::move(media);
            m_caps.m_decoders_ready = true;
            m_caps.m_encoders_ready = m_caps.m_encoders_ready || encoders;
            if (backend) {
                m_backend = std::move(backend);
                m_caps.m_backend = m_backend->caps();
                m_caps.m_backend_ok = true;
            } else {
                m_caps.m_backend_error = "захват экрана в этой системе не поддерживается";
            }
            {
                std::lock_guard lock(m_hub->m_mutex);
                m_hub->m_decoders_ready = true;
            }
            log::info(k_log, "capabilities: {} encoders, {} decoders, capture {}", m_caps.m_media.m_encoders.size(),
                      m_caps.m_media.m_decoders.size(), m_caps.m_backend_ok ? m_caps.m_backend.m_name : "none");
        });
    });
}

void live_service_t::list_sources() {
    if (m_caps.m_listing || !m_backend) {
        return;
    }
    m_caps.m_listing = true;
    m_pool.submit([this, alive = m_alive, &main = m_main, backend = m_backend] {
        auto result = backend->list_sources();
        main.post([this, alive, result = std::move(result)]() mutable {
            if (!*alive) {
                return;
            }
            m_caps.m_listing = false;
            if (result) {
                m_caps.m_sources = std::move(*result);
                m_caps.m_sources_error.clear();
            } else {
                m_caps.m_sources.clear();
                m_caps.m_sources_error = result.error().m_message;
            }
        });
    });
}

int64_t live_service_t::planned_video_bitrate(const live_start_options_t& options, int source_width,
                                              int source_height) const {
    if (options.m_bitrate > 0) {
        return options.m_bitrate;
    }
    const int w = options.m_width > 0 ? options.m_width : source_width;
    const int h = options.m_height > 0 ? options.m_height : source_height;
    live::video_codec_t codec = live::video_codec_t::h264;
    switch (options.m_codec) {
    case live::codec_preference_t::av1: codec = live::video_codec_t::av1; break;
    case live::codec_preference_t::hevc: codec = live::video_codec_t::hevc; break;
    case live::codec_preference_t::h264: codec = live::video_codec_t::h264; break;
    case live::codec_preference_t::automatic: {
        // Как выберет отправитель для зрителя с аппаратными декодерами: первый аппаратный кодек.
        for (const auto& e : m_caps.m_media.m_encoders) {
            if (e.m_hardware || !options.m_hardware) {
                codec = e.m_codec;
                break;
            }
        }
        break;
    }
    }
    return live::auto_bitrate(codec, std::max(w, 320), std::max(h, 180), options.m_fps, options.m_hdr);
}

// ---- своя трансляция ----------------------------------------------------------------

void live_service_t::update_capture_rate() {
    if (!m_capture) {
        m_capture_fps = 0;
        return;
    }
    const double target = m_demand          ? m_options.m_fps
                          : m_live_preview  ? std::min(m_options.m_fps, k_preview_live_max_fps)
                                            : 0.0;
    const bool waking = m_capture_fps <= 0.0 && target > 0.0;
    if (target != m_capture_fps) {
        m_capture_fps = target;
        m_capture->set_frame_rate(target);
    }
    if (waking || m_demand) {
        m_capture->repeat_last_frame();
    }
}

void live_service_t::stop_dialog_preview(bool submit_stop) {
    ++m_preview_serial;
    m_preview_source.clear();
    m_preview_loading = false;
    m_preview_error.clear();
    auto capture = std::move(m_preview_capture);
    if (auto pending = std::exchange(m_preview_start, {})) {
        pending->m_cancel.cancel();
        std::lock_guard lock(pending->m_mutex);
        if (!capture) {
            capture = std::move(pending->m_session);
        }
    }
    m_preview_test_backend.reset();
    if (m_state == live_state_t::idle && m_preview) {
        m_preview->set_enabled(false);
        m_preview->next_epoch();
    }
    if (submit_stop && capture) {
        m_pool.submit([capture]() mutable {
            capture->stop();
            capture.reset();
        });
    }
}

void live_service_t::set_dialog_preview(const std::string& source_id, bool cursor) {
    if (m_state != live_state_t::idle) {
        if (m_preview_capture || m_preview_start || !m_preview_source.empty()) {
            stop_dialog_preview(true);
        }
        return;
    }
    const bool test = source_id.starts_with(k_test_source);
    if (source_id.empty() || (!test && (!m_backend || m_caps.m_backend.m_system_picker))) {
        if (m_preview_capture || m_preview_start || !m_preview_source.empty() || !m_preview_error.empty()) {
            stop_dialog_preview(true);
        }
        return;
    }
    if (source_id == m_preview_source && cursor == m_preview_cursor &&
        (m_preview_capture || m_preview_start || !m_preview_error.empty())) {
        return;
    }

    // Прежний захват предпросмотра останавливается перед запуском нового, чтобы не было двух сессий.
    auto old_capture = std::move(m_preview_capture);
    if (auto pending = std::exchange(m_preview_start, {})) {
        pending->m_cancel.cancel();
        std::lock_guard lock(pending->m_mutex);
        if (!old_capture) {
            old_capture = std::move(pending->m_session);
        }
    }
    m_preview_source = source_id;
    m_preview_cursor = cursor;
    m_preview_loading = true;
    m_preview_error.clear();
    const uint64_t serial = ++m_preview_serial;
    const uint64_t epoch = m_preview->next_epoch();
    m_preview->set_enabled(true);

    auto backend = test ? std::shared_ptr<capture::backend_t>(capture::make_test_backend()) : m_backend;
    if (test) {
        m_preview_test_backend = backend;
    } else {
        m_preview_test_backend.reset();
    }
    capture::options_t capture_options;
    capture_options.m_source_id = source_id;
    capture_options.m_fps = k_preview_dialog_fps;
    capture_options.m_cursor = cursor;
    capture_options.m_audio = capture::audio_mode_t::none;
    capture_options.m_hdr = false;

    capture::callbacks_t callbacks;
    callbacks.m_on_video = [preview = m_preview, epoch](const capture::video_frame_t& frame) {
        preview->push(frame, epoch);
    };
    callbacks.m_on_stopped = [this, alive = m_alive, &main = m_main, serial](std::string reason) {
        main.post([this, alive, serial, reason = std::move(reason)] {
            if (*alive && serial == m_preview_serial && m_state == live_state_t::idle) {
                m_preview_loading = false;
                m_preview_error = reason.empty() ? std::string("Предпросмотр остановлен") : reason;
                auto cap = std::move(m_preview_capture);
                if (cap) {
                    m_pool.submit([cap]() mutable { cap->stop(); });
                }
            }
        });
    };

    m_preview_start = std::make_shared<capture_start_t>();
    capture_options.m_cancel = m_preview_start->m_cancel.token();
    m_pool.submit([this, alive = m_alive, &main = m_main, pending = m_preview_start, serial, backend, capture_options,
                   callbacks = std::move(callbacks), old_capture = std::move(old_capture)]() mutable {
        if (old_capture) {
            old_capture->stop();
            old_capture.reset();
        }
        if (pending->m_cancel.cancelled()) {
            return;
        }
        auto session = backend->start(capture_options, std::move(callbacks));
        std::shared_ptr<capture::session_t> shared;
        std::string error;
        if (session) {
            shared = std::move(*session);
        } else {
            error = session.error().m_message;
        }
        {
            std::lock_guard lock(pending->m_mutex);
            if (!pending->m_cancel.cancelled()) {
                pending->m_session = std::move(shared);
            }
        }
        if (shared) {
            shared->stop();
            return;
        }
        main.post([this, alive, serial, pending, error = std::move(error)]() mutable {
            if (!*alive || serial != m_preview_serial || m_state != live_state_t::idle) {
                return;
            }
            std::shared_ptr<capture::session_t> shared;
            {
                std::lock_guard lock(pending->m_mutex);
                shared = std::move(pending->m_session);
            }
            m_preview_start.reset();
            m_preview_loading = false;
            if (!shared) {
                m_preview_error = error.empty() ? std::string("Не удалось запустить предпросмотр") : error;
                return;
            }
            m_preview_capture = std::move(shared);
        });
    });
}

void live_service_t::set_live_preview(bool active) {
    if (m_live_preview == active) {
        return;
    }
    m_live_preview = active;
    if (m_state != live_state_t::idle && m_preview) {
        m_preview->set_enabled(active);
        if (!active) {
            m_preview->clear();
        }
        update_capture_rate();
    }
}

bool live_service_t::take_preview_frame(uint64_t& last_serial, live_preview_frame_t& out) const {
    return m_preview && m_preview->take(last_serial, out);
}

void live_service_t::start(const live_start_options_t& options) {
    if (m_state != live_state_t::idle) {
        return;
    }
    start_with_cleanup(options, nullptr, nullptr);
}

void live_service_t::restart(const live_start_options_t& options) {
    if (m_state == live_state_t::idle) {
        start_with_cleanup(options, nullptr, nullptr);
        return;
    }
    if (!m_stream_id.empty() && m_room.in_room()) {
        m_room.stream_stop(m_stream_id);
    }
    ++m_start_serial;
    if (m_start_seq != 0 && m_room.in_room()) {
        m_cancelled_start_seq = m_start_seq;
        m_cancelled_start_deadline_us = m_start_deadline_us;
    }
    m_start_seq = 0;
    if (m_sink) {
        m_sink->set(nullptr);
    }
    auto old_capture = std::move(m_capture);
    if (auto pending = std::exchange(m_capture_start, {})) {
        pending->m_cancel.cancel();
        std::lock_guard lock(pending->m_mutex);
        if (!old_capture) {
            old_capture = std::move(pending->m_session);
        }
    }
    auto old_sender = std::move(m_sender);
    m_sink.reset();
    m_test_backend.reset();
    m_stream_id.clear();
    m_state = live_state_t::idle;
    m_sender_stats = {};
    m_demand = false;
    m_capture_fps = 0;
    start_with_cleanup(options, std::move(old_capture), std::move(old_sender));
}

void live_service_t::start_with_cleanup(const live_start_options_t& options, std::shared_ptr<capture::session_t> old_capture,
                                        std::shared_ptr<live::sender_t> old_sender) {
    const auto dispose_old = [&] {
        if (old_capture || old_sender) {
            m_pool.submit([old_capture, old_sender]() mutable {
                if (old_capture) {
                    old_capture->stop();
                }
                old_capture.reset();
                old_sender.reset();
            });
        }
    };
    if (m_state != live_state_t::idle || !m_room.in_room() || !m_room.can_stream()) {
        dispose_old();
        return;
    }
    const bool test = options.m_source_id.starts_with(k_test_source);
    if (!test && !m_backend) {
        dispose_old();
        m_notify("Захват экрана недоступен", true);
        return;
    }
    auto backend = test ? std::shared_ptr<capture::backend_t>(capture::make_test_backend()) : m_backend;
    const bool exclude_own_audio = !test && options.m_audio == capture::audio_mode_t::system &&
                                   !options.m_include_own_audio;
    if (exclude_own_audio && !backend->caps().m_exclude_own_audio) {
        dispose_old();
        m_notify("Захват системы без звука PshonHub недоступен. Разрешите включать звук PshonHub или выберите другой источник звука.", true);
        return;
    }

    // Забираем захват предпросмотра диалога, чтобы остановить его до старта основного захвата.
    ++m_preview_serial;
    m_preview_source.clear();
    m_preview_loading = false;
    m_preview_error.clear();
    auto old_preview = std::move(m_preview_capture);
    if (auto pending = std::exchange(m_preview_start, {})) {
        pending->m_cancel.cancel();
        std::lock_guard lock(pending->m_mutex);
        if (!old_preview) {
            old_preview = std::move(pending->m_session);
        }
    }
    m_preview_test_backend.reset();

    m_options = options;
    m_state = live_state_t::preparing;
    m_started_us = time::steady_us();
    const uint64_t serial = ++m_start_serial;
    const uint64_t preview_epoch = m_preview->next_epoch();
    m_preview->set_enabled(m_live_preview);
    if (test) {
        m_test_backend = backend;
    }
    m_sink = std::make_shared<capture_sink_t>();
    const bool need_encoders = !m_caps.m_encoders_ready;

    capture::options_t capture_options;
    capture_options.m_source_id = options.m_source_id;
    capture_options.m_width = options.m_width;
    capture_options.m_height = options.m_height;
    capture_options.m_fps = options.m_fps;
    capture_options.m_cursor = options.m_cursor;
    capture_options.m_audio = options.m_audio;
    capture_options.m_audio_app = options.m_audio_app;
    capture_options.m_exclude_own_audio = exclude_own_audio;
    capture_options.m_hdr = options.m_hdr;

    capture::callbacks_t callbacks;
    callbacks.m_on_video = [sink = m_sink, preview = m_preview, preview_epoch](const capture::video_frame_t& frame) {
        preview->push(frame, preview_epoch);
        if (auto sender = sink->get()) {
            sender->push_video(frame);
        }
    };
    callbacks.m_on_audio = [sink = m_sink](const capture::audio_frame_t& frame) {
        if (auto sender = sink->get()) {
            sender->push_audio(frame);
        }
    };
    callbacks.m_on_stopped = [this, alive = m_alive, &main = m_main, serial](std::string reason) {
        main.post([this, alive, serial, reason = std::move(reason)] {
            if (*alive && serial == m_start_serial && m_state != live_state_t::idle) {
                m_notify("Трансляция остановлена: " + reason, true);
                stop_local(reason, true);
            }
        });
    };

    m_capture_start = std::make_shared<capture_start_t>();
    capture_options.m_cancel = m_capture_start->m_cancel.token();
    m_pool.submit([this, alive = m_alive, &main = m_main, pending = m_capture_start, serial, backend, capture_options,
                   callbacks = std::move(callbacks), need_encoders, old_capture = std::move(old_capture),
                   old_sender = std::move(old_sender), old_preview = std::move(old_preview)]() mutable {
        if (old_preview) {
            old_preview->stop();
            old_preview.reset();
        }
        if (old_capture) {
            old_capture->stop();
            old_capture.reset();
        }
        old_sender.reset();
        if (pending->m_cancel.cancelled()) {
            return;
        }
        std::optional<live::media_caps_t> media;
        if (need_encoders) {
            media = live::probe_media_caps(capture::query_hw_decode(), true);
        }
        if (pending->m_cancel.cancelled()) {
            return;
        }
        auto session = backend->start(capture_options, std::move(callbacks));
        std::shared_ptr<capture::session_t> shared;
        std::string error;
        if (session) {
            shared = std::move(*session);
            shared->set_frame_rate(0); // частота выставляется после привязки с учётом зрителей и предпросмотра
        } else {
            error = session.error().m_message;
        }
        {
            std::lock_guard lock(pending->m_mutex);
            if (!pending->m_cancel.cancelled()) {
                pending->m_session = std::move(shared);
            }
        }
        if (shared) {
            shared->stop();
            return;
        }
        main.post([this, alive, serial, pending, error, media = std::move(media)]() mutable {
            if (!*alive || serial != m_start_serial || m_state != live_state_t::preparing) {
                return;
            }
            std::shared_ptr<capture::session_t> shared;
            {
                std::lock_guard lock(pending->m_mutex);
                shared = std::move(pending->m_session);
            }
            m_capture_start.reset();
            if (media) {
                m_caps.m_media = std::move(*media);
                m_caps.m_encoders_ready = true;
            }
            if (!shared) {
                m_state = live_state_t::idle;
                m_sink.reset();
                m_notify("Не удалось начать захват: " + error, true);
                return;
            }
            if (m_caps.m_media.m_encoders.empty()) {
                m_pool.submit([shared] { shared->stop(); });
                m_state = live_state_t::idle;
                m_sink.reset();
                m_notify("Нет доступных кодировщиков видео", true);
                return;
            }
            m_options.m_audio = shared->audio_mode();
            m_options.m_include_own_audio = m_options.m_audio == capture::audio_mode_t::system &&
                                            !shared->excludes_own_audio();
            m_capture = std::move(shared);
            m_capture_fps = 0;
            update_capture_rate();
            announce();
        });
    });
}

void live_service_t::announce() {
    if (!m_room.in_room()) {
        stop_local("", false);
        return;
    }
    m_state = live_state_t::starting;
    m_stream_id.clear();
    if (m_cancelled_start_seq != 0) {
        return; // сервер сначала должен освободить место для новой трансляции
    }
    json_t fields = json_t::object();
    fields["name"] = m_options.m_name.empty() ? std::string("Трансляция") : m_options.m_name;
    fields["fps"] = m_options.m_fps;
    fields["video"] = true;
    fields["audio"] = m_options.m_audio != capture::audio_mode_t::none;
    fields["hdr"] = m_options.m_hdr;
    if (m_options.m_width > 0 && m_options.m_height > 0) {
        fields["w"] = m_options.m_width;
        fields["h"] = m_options.m_height;
    }
    m_announced_w = m_options.m_width;
    m_announced_h = m_options.m_height;
    m_announced_codec.clear();
    m_start_seq = m_room.stream_start(fields);
    m_start_deadline_us = time::steady_us() + k_session_timeout_us;
}

void live_service_t::finish_cancelled_start() {
    m_cancelled_start_seq = 0;
    if (m_state == live_state_t::starting && m_start_seq == 0) {
        announce();
    }
}

void live_service_t::create_sender() {
    live::sender_config_t config;
    config.m_stream_id = m_stream_id;
    config.m_codec = m_options.m_codec;
    config.m_encoder = m_options.m_encoder;
    config.m_hardware = m_options.m_hardware;
    config.m_width = m_options.m_width;
    config.m_height = m_options.m_height;
    config.m_fps = m_options.m_fps;
    config.m_bitrate = m_options.m_bitrate;
    config.m_mode = m_options.m_mode;
    config.m_hdr = m_options.m_hdr;
    config.m_audio = m_options.m_audio != capture::audio_mode_t::none;
    config.m_audio_bitrate = m_options.m_audio_bitrate;
    config.m_transport = m_transport;
    config.m_transport.m_relay_only = m_options.m_relay_only;
    config.m_caps = m_caps.m_media;

    live::sender_t::callbacks_t callbacks;
    const std::string stream = m_stream_id;
    callbacks.m_on_signal = [this, alive = m_alive, &main = m_main, stream](const std::string& viewer, json_t message) {
        main.post([this, alive, stream, viewer, message = std::move(message)] {
            if (*alive && stream == m_stream_id) {
                m_room.stream_signal(stream, viewer, message);
            }
        });
    };
    callbacks.m_on_demand = [this, alive = m_alive, &main = m_main, stream](bool needed) {
        main.post([this, alive, stream, needed] {
            if (!*alive || stream != m_stream_id || !m_capture) {
                return;
            }
            if (needed != m_demand) {
                m_demand = needed;
            }
            update_capture_rate();
        });
    };
    m_sender = std::make_shared<live::sender_t>(std::move(config), std::move(callbacks));
    m_sender->set_clock_offset(m_clock_offset->load());
    m_sink->set(m_sender);
    m_demand = false;
    update_capture_rate();
}

void live_service_t::set_bitrate(int64_t bitrate) {
    m_options.m_bitrate = bitrate;
    if (m_sender) {
        m_sender->set_bitrate(bitrate);
    }
}

void live_service_t::stop() {
    if (m_state == live_state_t::idle) {
        return;
    }
    stop_local("", true);
}

void live_service_t::stop_local(const std::string& reason, bool notify_server) {
    (void)reason;
    if (notify_server && !m_stream_id.empty() && m_room.in_room()) {
        m_room.stream_stop(m_stream_id);
    }
    ++m_start_serial;
    if (m_start_seq != 0 && m_room.in_room()) {
        m_cancelled_start_seq = m_start_seq;
        m_cancelled_start_deadline_us = m_start_deadline_us;
    }
    m_start_seq = 0;
    if (m_sink) {
        m_sink->set(nullptr);
    }
    // Остановка захвата и закрытие соединений могут занять время — не в GUI-потоке.
    auto capture = std::move(m_capture);
    if (auto pending = std::exchange(m_capture_start, {})) {
        pending->m_cancel.cancel();
        std::lock_guard lock(pending->m_mutex);
        capture = std::move(pending->m_session);
    }
    auto sender = std::move(m_sender);
    if (capture || sender) {
        m_pool.submit([capture, sender]() mutable {
            if (capture) {
                capture->stop();
            }
            capture.reset();
            sender.reset();
        });
    }
    m_sink.reset();
    m_test_backend.reset();
    m_stream_id.clear();
    m_state = live_state_t::idle;
    m_sender_stats = {};
    m_demand = false;
    m_capture_fps = 0;
    if (m_preview && !m_preview_capture && !m_preview_start) {
        m_preview->set_enabled(false);
        m_preview->next_epoch();
    }
}

// ---- сообщения сервера --------------------------------------------------------------

live::transport_config_t live_service_t::transport_from(const json_t& ice) const {
    live::transport_config_t config;
    config.m_relay_only = m_options.m_relay_only;
    std::string host;
    if (auto url = str::parse_url(m_room.server_label())) {
        host = url->m_host;
    }
    if (!ice.is_array()) {
        return config;
    }
    for (const auto& entry : ice) {
        auto server = protocol::parse_ice_server(entry);
        if (!server) {
            continue;
        }
        live::ice_server_t out;
        out.m_url = server->m_urls;
        out.m_username = server->m_username;
        out.m_credential = server->m_credential;
        // «stun::порт» — STUN самого сервера комнат: хост тот же, к которому подключён клиент.
        if (out.m_url.starts_with("stun::")) {
            if (host.empty()) {
                continue;
            }
            const std::string bracketed = host.find(':') != std::string::npos ? "[" + host + "]" : host;
            out.m_url = "stun:" + bracketed + ":" + out.m_url.substr(6);
        }
        config.m_ice.push_back(std::move(out));
    }
    return config;
}

json_t live_service_t::decode_caps() const {
    json_t list = json_t::array();
    for (const auto& d : m_caps.m_media.m_decoders) {
        list.push_back(json_t{{"codec", std::string(live::to_string(d.m_codec))}, {"hw", d.m_hardware}});
        if (list.size() >= protocol::limits::k_max_decoders) {
            break;
        }
    }
    return list;
}

bool live_service_t::on_stream_error(int64_t seq, const std::string& code, const std::string& message) {
    if (seq == m_cancelled_start_seq && seq > 0) {
        finish_cancelled_start();
        return true;
    }
    if (m_state == live_state_t::starting && seq == m_start_seq && seq > 0) {
        m_start_seq = 0; // сервер уже отказал, освобождать место не требуется
        stop_local("", false);
        m_notify("Не удалось начать трансляцию: " + message, true);
        return true;
    }
    for (auto& [id, watch] : m_watches) {
        if (watch->m_waiting_session && !watch->m_ended && watch->m_watch_seq == seq) {
            if (code == protocol::error_code::k_stale) {
                watch->m_waiting_session = false;
                watch->m_retry_at_us = time::steady_us() + backoff_us(watch->m_attempts);
            } else {
                fail_watch(*watch, "Не удалось смотреть трансляцию: " + message);
            }
            return true;
        }
    }
    return false;
}

void live_service_t::on_stream_message(const std::string& type, const json_t& message) {
    protocol::field_reader_t r(message);
    if (type == protocol::msg::k_streams) {
        sync_hub();
        // Своей трансляции нет в списке сервера (перезапуск сервера, восстановление после обрыва):
        // объявляем её заново, захват продолжается.
        if (m_state == live_state_t::live && !m_stream_id.empty() && !m_room.stream(m_stream_id)) {
            log::info(k_log, "stream {} is gone on the server, announcing again", m_stream_id);
            m_sink->set(nullptr);
            auto sender = std::move(m_sender);
            m_pool.submit([sender]() mutable { sender.reset(); });
            m_demand = false;
            update_capture_rate();
            announce();
        }
        return;
    }
    const std::string stream = r.string("stream", protocol::limits::k_max_id);
    if (!r.ok()) {
        return;
    }
    if (type == protocol::msg::k_stream_started) {
        const auto seq = r.integer("seq", 1, INT64_MAX);
        if (!r.ok()) {
            return;
        }
        if (m_state != live_state_t::starting || seq != m_start_seq || time::steady_us() >= m_start_deadline_us) {
            if (stream != m_stream_id) {
                m_room.stream_stop(stream);
            }
            if (seq == m_cancelled_start_seq) {
                finish_cancelled_start();
            }
            return;
        }
        m_start_seq = 0;
        m_stream_id = stream;
        m_state = live_state_t::live;
        create_sender();
        log::info(k_log, "streaming as {}", stream);
        return;
    }
    if (type == protocol::msg::k_stream_session) {
        on_session(stream, message);
        return;
    }
    if (type == protocol::msg::k_stream_viewer) {
        if (stream != m_stream_id || !m_sender) {
            return;
        }
        const std::string viewer = r.string("viewer", protocol::limits::k_max_id);
        const bool on = r.boolean("on", false, false);
        if (!r.ok()) {
            return;
        }
        live::viewer_caps_t caps;
        if (on) {
            caps.m_audio_only = r.boolean("audio_only", false, false);
            if (const auto* decode = r.array("decode", protocol::limits::k_max_decoders, false)) {
                for (const auto& entry : *decode) {
                    protocol::field_reader_t fields(entry);
                    const auto codec = live::parse_codec(fields.string("codec", protocol::limits::k_max_stream_codec));
                    const bool hardware = fields.boolean("hw", false);
                    if (!fields.ok()) {
                        return;
                    }
                    if (codec) {
                        caps.m_decoders.push_back({*codec, hardware});
                    }
                }
            }
        }
        if (!r.ok()) {
            return;
        }
        m_sender->remove_viewer(viewer);
        if (on) {
            m_sender->add_viewer(viewer, caps);
        }
        return;
    }
    if (type == protocol::msg::k_stream_signal) {
        const std::string from = r.string("from", protocol::limits::k_max_id);
        const json_t* data = r.object("data");
        if (!r.ok() || !data) {
            return;
        }
        if (stream == m_stream_id && m_sender) {
            m_sender->handle_signal(from, *data);
            return;
        }
        const auto it = m_watches.find(stream);
        const auto* info = m_room.stream(stream);
        if (it != m_watches.end() && it->second->m_receiver && info && info->m_owner == from) {
            it->second->m_receiver->handle_signal(*data);
        }
        return;
    }
    if (type == protocol::msg::k_stream_ended) {
        const std::string reason = message.value("reason", "");
        if (stream == m_stream_id) {
            if (reason != "stopped") {
                m_notify(reason == "permission revoked" ? "Владелец комнаты запретил вам трансляции"
                                                        : "Владелец комнаты остановил вашу трансляцию",
                         true);
            }
            m_stream_id.clear(); // сервер уже знает
            stop_local(reason, false);
            return;
        }
        if (const auto it = m_watches.find(stream); it != m_watches.end()) {
            it->second->m_ended = true;
            if (auto feed = it->second->m_feed.lock()) {
                feed->fail("Трансляция завершена");
            }
            drop_receiver(*it->second);
        }
    }
}

void live_service_t::on_session(const std::string& stream, const json_t& message) {
    protocol::field_reader_t fields(message);
    const auto seq = fields.optional_integer("seq", 1, INT64_MAX);
    const auto* servers = fields.array("ice", 32, false);
    if (!fields.ok()) {
        return;
    }
    const auto ice = servers ? *servers : json_t::array();
    if (stream == m_stream_id) {
        m_transport = transport_from(ice);
        if (m_sender) {
            m_sender->set_transport(m_transport);
        }
        return;
    }
    const auto it = m_watches.find(stream);
    if (it == m_watches.end() || it->second->m_ended || !it->second->m_waiting_session ||
        (seq && *seq != it->second->m_watch_seq)) {
        return;
    }
    auto& watch = *it->second;
    auto feed = watch.m_feed.lock();
    if (!feed) {
        return;
    }
    watch.m_waiting_session = false;
    live::receiver_config_t config;
    config.m_stream_id = stream;
    config.m_transport = transport_from(ice);
    config.m_audio_only = watch.m_audio_only;
    live::receiver_t::callbacks_t callbacks;
    callbacks.m_on_signal = [this, alive = m_alive, &main = m_main, stream](json_t data) {
        main.post([this, alive, stream, data = std::move(data)] {
            if (*alive && m_watches.contains(stream)) {
                m_room.stream_signal(stream, "", data);
            }
        });
    };
    callbacks.m_on_changed = [&main = m_main] { main.post([] {}); };
    watch.m_receiver = std::make_shared<live::receiver_t>(std::move(config), std::move(callbacks));
    feed->attach(watch.m_receiver);
}

// ---- зрители: соединения по запросам плеера ------------------------------------------

void live_service_t::sync_hub() {
    std::lock_guard lock(m_hub->m_mutex);
    m_hub->m_member_id = m_room.in_room() ? m_room.member_id() : std::string();
    m_hub->m_streams = m_room.in_room() ? m_room.streams() : std::vector<protocol::stream_info_t>{};
}

void live_service_t::request_watch(watch_t& watch, int64_t now_us) {
    drop_receiver(watch);
    watch.m_waiting_session = true;
    watch.m_requested_us = now_us;
    watch.m_bad_since_us = 0;
    ++watch.m_attempts;
    watch.m_watch_seq = m_room.stream_watch(watch.m_stream, decode_caps(), watch.m_audio_only);
    ++m_watch_requests;
    log::info(k_log, "stream {}: watch request (attempt {}, {} in total)", watch.m_stream, watch.m_attempts,
              m_watch_requests);
    if (auto feed = watch.m_feed.lock()) {
        feed->attach(nullptr);
    }
}

void live_service_t::drop_receiver(watch_t& watch) {
    if (auto receiver = std::move(watch.m_receiver)) {
        // Немедленно закрываем пайп: libmpv мог читать из него перед остановкой плеера.
        if (auto pipe = receiver->pipe()) {
            pipe->close();
        }
        m_pool.submit([receiver]() mutable { receiver.reset(); });
    }
}

void live_service_t::fail_watch(watch_t& watch, const std::string& reason) {
    watch.m_ended = true;
    watch.m_waiting_session = false;
    if (auto feed = watch.m_feed.lock()) {
        feed->fail(reason);
    }
    drop_receiver(watch);
    const auto* stream = m_room.stream(watch.m_stream);
    if (stream && std::ranges::find(stream->m_viewers, m_room.member_id()) != stream->m_viewers.end()) {
        m_room.stream_unwatch(watch.m_stream);
    }
}

void live_service_t::update_watches(int64_t now_us) {
    // Новые запросы плеера.
    {
        std::lock_guard lock(m_hub->m_mutex);
        for (auto it = m_hub->m_feeds.begin(); it != m_hub->m_feeds.end();) {
            auto feed = it->second.lock();
            if (!feed) {
                it = m_hub->m_feeds.erase(it);
                continue;
            }
            if (!m_watches.contains(it->first)) {
                auto watch = std::make_unique<watch_t>();
                watch->m_stream = it->first;
                watch->m_feed = feed;
                watch->m_audio_only = feed->m_audio_only.load();
                m_watches.emplace(it->first, std::move(watch));
            }
            ++it;
        }
    }
    for (auto it = m_watches.begin(); it != m_watches.end();) {
        auto& watch = *it->second;
        auto feed = watch.m_feed.lock();
        if (!feed) {
            if (!watch.m_ended && m_room.in_room() && m_room.stream(watch.m_stream)) {
                m_room.stream_unwatch(watch.m_stream);
            }
            drop_receiver(watch);
            it = m_watches.erase(it);
            continue;
        }
        ++it;
        if (watch.m_ended) {
            continue;
        }
        if (!m_room.in_room() || !m_room.stream(watch.m_stream)) {
            if (m_room.in_room() && m_room.state() == connection_state_t::connected) {
                watch.m_ended = true;
                feed->fail("Трансляция завершена");
                drop_receiver(watch);
            }
            continue;
        }
        if (m_room.state() != connection_state_t::connected) {
            continue; // после восстановления связи сервер ещё помнит зрителя
        }
        const bool audio_only = feed->m_audio_only.load();
        if (audio_only != watch.m_audio_only) {
            watch.m_audio_only = audio_only;
            if (watch.m_receiver) {
                watch.m_receiver->set_audio_only(audio_only);
            }
        }
        if (!watch.m_receiver && !watch.m_waiting_session) {
            if (watch.m_retry_at_us == 0 || now_us >= watch.m_retry_at_us) {
                watch.m_retry_at_us = 0;
                if (watch.m_attempts >= k_max_attempts) {
                    fail_watch(watch, "Сервер не подтвердил подключение к трансляции");
                } else {
                    request_watch(watch, now_us);
                }
            }
            continue;
        }
        if (watch.m_waiting_session) {
            if (now_us - watch.m_requested_us > k_session_timeout_us) {
                watch.m_waiting_session = false;
                watch.m_retry_at_us = now_us + backoff_us(watch.m_attempts);
            }
            continue;
        }
        watch.m_receiver->tick(now_us);
        const auto state = watch.m_receiver->stats().m_peer.m_state;
        const bool broken = state == live::peer_state_t::failed || state == live::peer_state_t::closed ||
                            state == live::peer_state_t::disconnected ||
                            (state == live::peer_state_t::connecting && now_us - watch.m_requested_us > k_session_timeout_us);
        if (state == live::peer_state_t::connected) {
            watch.m_bad_since_us = 0;
            watch.m_attempts = 0;
        } else if (broken) {
            if (watch.m_bad_since_us == 0) {
                watch.m_bad_since_us = now_us;
            }
            const bool hard = state == live::peer_state_t::failed || state == live::peer_state_t::closed;
            if (hard || now_us - watch.m_bad_since_us > k_broken_after_us) {
                if (watch.m_attempts >= k_max_attempts) {
                    fail_watch(watch, "Не удалось соединиться с автором трансляции. Возможно, прямое соединение "
                                      "блокирует сеть — нужен сервер TURN.");
                    continue;
                }
                log::info(k_log, "stream {}: connection {}, reconnecting", watch.m_stream, live::to_string(state));
                drop_receiver(watch);
                feed->attach(nullptr);
                watch.m_retry_at_us = now_us + backoff_us(watch.m_attempts - 1);
            }
        }
    }
}

void live_service_t::tick(int64_t now_us) {
    m_clock_offset->store(m_room.clock().offset_us());
    // При прямом переключении в другую комнату закрываем прежний эфир и просмотры локально,
    // чтобы stream_stop/stream_unwatch не ушли в новую комнату.
    if (!m_room.in_room()) {
        m_room_id.clear();
    } else if (m_room.room().m_room_id != m_room_id) {
        if (!m_room_id.empty()) {
            m_cancelled_start_seq = 0;
            m_start_seq = 0;
            if (m_state != live_state_t::idle) {
                stop_local("", false);
            }
            for (auto& [key, watch] : m_watches) {
                (void)key;
                watch->m_ended = true;
                drop_receiver(*watch);
                if (auto feed = watch->m_feed.lock()) {
                    feed->attach(nullptr);
                }
            }
        }
        m_room_id = m_room.room().m_room_id;
    }
    sync_hub();
    update_watches(now_us);

    if (!m_room.in_room()) {
        m_cancelled_start_seq = 0;
        if (m_state != live_state_t::idle) {
            stop_local("", false);
        }
    } else {
        if (m_cancelled_start_seq != 0 && now_us >= m_cancelled_start_deadline_us) {
            finish_cancelled_start();
        }
        if (m_state == live_state_t::starting && m_start_seq != 0 && now_us >= m_start_deadline_us) {
            m_start_seq = 0;
            stop_local("", false);
            m_notify("Сервер не подтвердил запуск трансляции", true);
        }
    }
    if (m_sender) {
        m_sender->set_clock_offset(m_clock_offset->load());
        m_sender->tick(now_us);
        if (now_us - m_stats_us >= k_stats_interval_us) {
            m_stats_us = now_us;
            m_sender_stats = m_sender->stats();
            // Фактический размер и кодек — в сведения о трансляции для списка у участников.
            int w = m_sender_stats.m_capture_width;
            int h = m_sender_stats.m_capture_height;
            std::string codec;
            for (const auto& g : m_sender_stats.m_groups) {
                if (g.m_width > 0) {
                    w = g.m_width;
                    h = g.m_height;
                }
                codec = std::string(live::to_string(g.m_codec));
            }
            if (w > 0 && (w != m_announced_w || h != m_announced_h || codec != m_announced_codec) &&
                m_room.state() == connection_state_t::connected) {
                m_announced_w = w;
                m_announced_h = h;
                m_announced_codec = codec;
                json_t fields = {{"w", w}, {"h", h}, {"codec", codec}};
                m_room.stream_update(m_stream_id, fields);
            }
        }
    }
}

int64_t live_service_t::next_wakeup_ms() const {
    if (m_state != live_state_t::idle || m_cancelled_start_seq != 0 || !m_watches.empty()) {
        return k_tick_us / 1000;
    }
    return 1000;
}

std::vector<live_watch_diag_t> live_service_t::watch_diagnostics() const {
    std::vector<live_watch_diag_t> out;
    for (const auto& [id, watch] : m_watches) {
        live_watch_diag_t diag;
        diag.m_stream = id;
        if (auto feed = watch->m_feed.lock()) {
            diag.m_state = feed->state_text();
            std::tie(diag.m_latency_ms, diag.m_speed) = feed->latency();
            diag.m_latency_restarts = feed->latency_restarts();
        }
        if (watch->m_receiver) {
            diag.m_stats = watch->m_receiver->stats();
        } else if (diag.m_state.empty()) {
            diag.m_state = "Подключение…";
        }
        out.push_back(std::move(diag));
    }
    return out;
}

} // namespace ph::client
