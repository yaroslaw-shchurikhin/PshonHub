#include "client/live_service.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "live/rate_control.hpp"
#include "protocol/messages.hpp"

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

// ---- сервис ------------------------------------------------------------------------------

live_service_t::live_service_t(room_client_t& room, worker_pool_t& pool, task_queue_t& main, notify_t notify,
                               backend_factory_t backend_factory)
    : m_room(room), m_pool(pool), m_main(main), m_notify(std::move(notify)),
      m_backend_factory(std::move(backend_factory)), m_hub(std::make_shared<hub_state_t>()) {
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
    {
        std::lock_guard lock(m_hub->m_mutex);
        m_hub->m_main = nullptr;
    }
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

void live_service_t::start(const live_start_options_t& options) {
    if (m_state != live_state_t::idle || !m_room.in_room() || !m_room.can_stream()) {
        return;
    }
    const bool test = options.m_source_id.starts_with(k_test_source);
    if (!test && !m_backend) {
        m_notify("Захват экрана недоступен", true);
        return;
    }
    auto backend = test ? std::shared_ptr<capture::backend_t>(capture::make_test_backend()) : m_backend;
    const bool exclude_own_audio = !test && options.m_audio == capture::audio_mode_t::system &&
                                   !options.m_include_own_audio;
    if (exclude_own_audio && !backend->caps().m_exclude_own_audio) {
        m_notify("Захват системы без звука PshonHub недоступен. Разрешите включать звук PshonHub или выберите другой источник звука.", true);
        return;
    }
    m_options = options;
    m_state = live_state_t::preparing;
    m_started_us = time::steady_us();
    const uint64_t serial = ++m_start_serial;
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
    callbacks.m_on_video = [sink = m_sink](const capture::video_frame_t& frame) {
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
                   callbacks = std::move(callbacks), need_encoders]() mutable {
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
            shared->set_frame_rate(0); // кадры не нужны, пока нет зрителей с видео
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
                m_capture->set_frame_rate(needed ? m_options.m_fps : 0);
            }
            if (needed) {
                m_capture->repeat_last_frame();
            }
        });
    };
    m_sender = std::make_shared<live::sender_t>(std::move(config), std::move(callbacks));
    m_sender->set_clock_offset(m_clock_offset->load());
    m_sink->set(m_sender);
    m_demand = false;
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
            if (m_capture) {
                m_capture->set_frame_rate(0);
            }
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
