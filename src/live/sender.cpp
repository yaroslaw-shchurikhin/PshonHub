#include "live/sender.hpp"

#include "core/log.hpp"
#include "core/time.hpp"
#include "protocol/codec.hpp"
#include "live/audio_encoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ph::live {

namespace {

constexpr std::string_view k_log = "live";
constexpr int64_t k_min_bitrate = 200'000;
constexpr int64_t k_waiting_keyframe_interval_us = 100'000;
constexpr int64_t k_keyframe_interval_us = 500'000;   // не чаще: опорные кадры дороги
// Статичный экран: новых кадров нет (одинаковые пропущены, ScreenCaptureKit их не шлёт), но зрителю
// раз в 100 мс уходит повтор последнего — крошечный P-кадр. Без него плеер после долгой паузы ждёт
// столько же, сколько длилась пауза, и задержка вырастает на её длину. Реже нельзя: декодер с очередью
// копирования (hwdec *-copy) держит несколько кадров, и задержка растёт на их число × интервал.
constexpr int64_t k_keepalive_us = 100'000;
constexpr int64_t k_reopen_interval_us = 3'000'000;   // перезапуск кодировщика ради битрейта
constexpr int64_t k_restart_after_us = 6'000'000;     // соединение не восстановилось само
constexpr int64_t k_feedback_timeout_us = 5'000'000;
constexpr int64_t k_idle_release_us = 10'000'000;     // без зрителей кодировщик освобождается
constexpr int64_t k_connect_timeout_us = 20'000'000;
constexpr int64_t k_open_retry_us = 2'000'000;       // кодировщик не открылся — повтор не сразу
constexpr int k_max_restarts = 20;

struct rate_window_t {
    int64_t m_start_us = 0;
    int m_frames = 0;
    uint64_t m_bytes = 0;
    double m_fps = 0;
    int64_t m_bps = 0;

    void add(int64_t now_us, size_t bytes) {
        if (m_start_us == 0) {
            m_start_us = now_us;
        }
        ++m_frames;
        m_bytes += bytes;
        roll(now_us);
    }
    void roll(int64_t now_us) {
        const int64_t elapsed = now_us - m_start_us;
        if (m_start_us > 0 && elapsed >= 1'000'000) {
            m_fps = m_frames * 1e6 / static_cast<double>(elapsed);
            m_bps = static_cast<int64_t>(static_cast<double>(m_bytes) * 8e6 / static_cast<double>(elapsed));
            m_start_us = now_us;
            m_frames = 0;
            m_bytes = 0;
        }
    }
};

// Плоскости кадра памяти процесса как список строк: (начало, байт в строке, число строк, шаг).
struct plane_rows_t {
    const uint8_t* m_data = nullptr;
    size_t m_row_bytes = 0;
    size_t m_rows = 0;
    size_t m_stride = 0;
};

int planes_of(const capture::video_frame_t& f, plane_rows_t (&out)[2]) {
    const auto w = static_cast<size_t>(f.m_width);
    const auto h = static_cast<size_t>(f.m_height);
    switch (f.m_cpu.m_format) {
    case capture::pixel_format_t::bgra:
        out[0] = {f.m_cpu.m_planes[0], w * 4, h, static_cast<size_t>(f.m_cpu.m_strides[0])};
        return 1;
    case capture::pixel_format_t::nv12:
    case capture::pixel_format_t::p010: {
        const size_t bytes = f.m_cpu.m_format == capture::pixel_format_t::p010 ? 2 : 1;
        out[0] = {f.m_cpu.m_planes[0], w * bytes, h, static_cast<size_t>(f.m_cpu.m_strides[0])};
        out[1] = {f.m_cpu.m_planes[1], w * bytes, (h + 1) / 2, static_cast<size_t>(f.m_cpu.m_strides[1])};
        return 2;
    }
    }
    return 0;
}

// Совпадают ли пиксели двух кадров памяти процесса. Сравнение начинается со строки, где кадры
// различались в прошлый раз: изменения обычно повторяются в том же месте (видео, часы, курсор),
// поэтому изменившийся кадр распознаётся быстро, а полный проход нужен только неизменному.
bool same_pixels(const capture::video_frame_t& a, const capture::video_frame_t& b, size_t& hint) {
    if (a.m_storage != capture::frame_storage_t::cpu || b.m_storage != capture::frame_storage_t::cpu ||
        a.m_width != b.m_width || a.m_height != b.m_height || a.m_cpu.m_format != b.m_cpu.m_format ||
        a.m_color != b.m_color) {
        return false;
    }
    plane_rows_t pa[2];
    plane_rows_t pb[2];
    const int n = planes_of(a, pa);
    if (n == 0 || planes_of(b, pb) != n) {
        return false;
    }
    size_t total = 0;
    for (int i = 0; i < n; ++i) {
        if (!pa[i].m_data || !pb[i].m_data) {
            return false;
        }
        total += pa[i].m_rows;
    }
    if (total == 0) {
        return false;
    }
    hint %= total;
    for (size_t k = 0; k < total; ++k) {
        size_t row = (hint + k) % total;
        int plane = 0;
        while (row >= pa[plane].m_rows) {
            row -= pa[plane].m_rows;
            ++plane;
        }
        const auto& x = pa[plane];
        const auto& y = pb[plane];
        if (std::memcmp(x.m_data + row * x.m_stride, y.m_data + row * y.m_stride, x.m_row_bytes) != 0) {
            hint = (hint + k) % total;
            return false;
        }
    }
    return true;
}

} // namespace

struct sender_t::group_t {
    video_codec_t m_codec = video_codec_t::h264;
    encoder_desc_t m_desc;
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::optional<capture::video_frame_t> m_pending;
    std::optional<capture::video_frame_t> m_last;
    std::optional<capture::video_frame_t> m_deferred; // прорежен по частоте, ждёт своего времени
    bool m_stop = false;
    bool m_force_key = true;
    int64_t m_key_requested_us = 0;
    int64_t m_last_key_us = 0;
    uint64_t m_dropped = 0;
    std::atomic<int64_t> m_target_bps{0};
    std::atomic<double> m_fps_scale{1.0};
    int64_t m_no_viewers_since_us = 0;
    std::atomic<bool> m_watched{false}; // есть зрители этого кодека

    // Поток кодирования.
    std::unique_ptr<video_encoder_t> m_encoder;
    int64_t m_applied_bps = 0;
    int64_t m_last_reopen_us = 0;
    int64_t m_last_encoded_us = 0;
    int64_t m_next_due_us = 0;
    int64_t m_open_failed_us = 0;

    // Статистика (под m_mutex).
    rate_window_t m_rate;
    double m_encode_ms = 0;
    int m_width = 0;
    int m_height = 0;
    bool m_zero_copy = false;
    bool m_capped = false;
    std::string m_error;
};

struct sender_t::viewer_t {
    std::string m_id;
    viewer_caps_t m_caps;
    std::optional<codec_choice_t> m_choice;
    std::shared_ptr<send_peer_t> m_peer;
    bool m_video = true;
    bool m_waiting_key = true;
    int64_t m_estimate_bps = 0;
    double m_loss = 0;
    double m_jitter_ms = 0;
    double m_latency_ms = -1;
    int64_t m_feedback_us = 0;
    int64_t m_bad_since_us = 0;
    int m_restarts = 0;
    int64_t m_connect_started_us = 0;
};

sender_t::sender_t(sender_config_t config, callbacks_t callbacks)
    : m_config(std::move(config)), m_callbacks(std::move(callbacks)), m_epoch_us(time::steady_us()),
      m_manual_bitrate(m_config.m_bitrate) {}

sender_t::~sender_t() {
    std::vector<std::shared_ptr<send_peer_t>> peers;
    std::vector<std::shared_ptr<group_t>> groups;
    {
        std::lock_guard lock(m_mutex);
        for (auto& [id, viewer] : m_viewers) {
            if (viewer->m_peer) {
                peers.push_back(std::move(viewer->m_peer));
            }
        }
        m_viewers.clear();
        for (auto& [codec, group] : m_groups) {
            groups.push_back(std::move(group));
        }
        m_groups.clear();
    }
    for (auto& group : groups) {
        retire_group(*group);
    }
    m_retirement.shutdown();
    for (auto& peer : peers) {
        peer->close();
    }
}

void sender_t::retire_group(group_t& group) {
    {
        std::lock_guard lock(group.m_mutex);
        group.m_stop = true;
    }
    group.m_cv.notify_all();
    group.m_thread.join();
}

int64_t sender_t::estimate_outgoing(int64_t video_bps, int audio_bps, int viewers) {
    // Накладные расходы RTP/SRTP/UDP/IP и повторы — около 8 %.
    return static_cast<int64_t>(static_cast<double>(video_bps + audio_bps) * 1.08) * std::max(viewers, 0);
}

uint32_t sender_t::video_rtp(int64_t capture_us) const {
    return static_cast<uint32_t>(static_cast<uint64_t>(std::max<int64_t>(0, capture_us - m_epoch_us)) * 90 / 1000);
}

uint32_t sender_t::audio_rtp(int64_t capture_us) const {
    return static_cast<uint32_t>(static_cast<uint64_t>(std::max<int64_t>(0, capture_us - m_epoch_us)) * 48 / 1000);
}

void sender_t::notify_changed() {
    if (m_callbacks.m_on_changed) {
        m_callbacks.m_on_changed();
    }
}

int64_t sender_t::max_bitrate(const group_t& group) const {
    const auto manual_bitrate = m_manual_bitrate.load();
    if (manual_bitrate > 0) {
        return manual_bitrate;
    }
    const int width = group.m_width > 0 ? group.m_width : (m_capture_width > 0 ? m_capture_width : 1920);
    const int height = group.m_height > 0 ? group.m_height : (m_capture_height > 0 ? m_capture_height : 1080);
    return auto_bitrate(group.m_codec, width, height, m_config.m_fps, m_config.m_hdr && group.m_desc.m_ten_bit);
}

void sender_t::push_video(const capture::video_frame_t& frame) {
    // Опрашивающий захват (X11, PrintWindow, испытательный источник) отдаёт кадры с заданной частотой,
    // даже если экран не менялся. Такой кадр не кодируется и не отправляется: на статичном экране
    // частота падает почти до нуля. Новому зрителю опорный кадр даст повтор последнего (group_loop).
    std::lock_guard previous_lock(m_previous_mutex);
    const bool cpu = frame.m_storage == capture::frame_storage_t::cpu;
    const bool unchanged = cpu && m_previous && same_pixels(frame, *m_previous, m_diff_row);
    std::lock_guard lock(m_mutex);
    if (!unchanged) {
        if (cpu) {
            m_previous = frame;
        } else {
            m_previous.reset(); // кадры GPU не держим: их пул у ОС мал
        }
    }
    const int64_t now = frame.m_capture_us;
    if (m_capture_window_start_us == 0) {
        m_capture_window_start_us = now;
    }
    ++m_capture_frames;
    if (unchanged) {
        ++m_unchanged_frames;
    }
    if (now - m_capture_window_start_us >= 1'000'000) {
        const double elapsed = static_cast<double>(now - m_capture_window_start_us);
        m_capture_fps = m_capture_frames * 1e6 / elapsed;
        m_unchanged_fps = m_unchanged_frames * 1e6 / elapsed;
        m_capture_fps_now = m_capture_fps - m_unchanged_fps;
        m_capture_frames = 0;
        m_unchanged_frames = 0;
        m_capture_window_start_us = now;
    }
    if (unchanged) {
        return;
    }
    m_capture_width = frame.m_width;
    m_capture_height = frame.m_height;
    for (auto& [codec, group] : m_groups) {
        {
            std::lock_guard group_lock(group->m_mutex);
            if (group->m_pending) {
                ++group->m_dropped; // кодировщик не успел за захватом — устаревший кадр выбрасывается
            }
            group->m_pending = frame;
        }
        group->m_cv.notify_one();
    }
}

void sender_t::push_audio(const capture::audio_frame_t& frame) {
    if (!m_config.m_audio) {
        return;
    }
    std::vector<std::shared_ptr<send_peer_t>> peers;
    {
        std::lock_guard lock(m_mutex);
        for (auto& [id, viewer] : m_viewers) {
            if (viewer->m_peer && viewer->m_peer->audio_open()) {
                peers.push_back(viewer->m_peer);
            }
        }
    }
    if (peers.empty()) {
        return;
    }
    std::vector<encoded_audio_t> out;
    {
        std::lock_guard lock(m_audio_mutex);
        if (!m_audio) {
            auto encoder = audio_encoder_t::open(m_config.m_audio_bitrate);
            if (!encoder) {
                if (m_audio_error.empty()) {
                    m_audio_error = encoder.error().m_message;
                    log::warn(k_log, "audio disabled: {}", m_audio_error);
                }
                return;
            }
            m_audio = std::move(*encoder);
        }
        if (auto status = m_audio->encode(frame, out); !status) {
            log::debug(k_log, "audio encode: {}", status.error().m_message);
            return;
        }
        for (const auto& packet : out) {
            m_audio_bytes += packet.m_data->size();
        }
    }
    for (const auto& packet : out) {
        const uint32_t rtp = audio_rtp(packet.m_capture_us);
        for (auto& peer : peers) {
            peer->send_audio(packet, rtp);
        }
    }
}

void sender_t::ensure_group(video_codec_t codec, const encoder_desc_t& encoder) {
    if (m_groups.contains(codec)) {
        return;
    }
    auto group = std::make_shared<group_t>();
    group->m_codec = codec;
    group->m_desc = encoder;
    group->m_target_bps = max_bitrate(*group);
    if (m_previous) {
        group->m_pending = *m_previous;
        group->m_pending->m_capture_us = time::steady_us();
    } else {
        m_refresh_capture = true;
    }
    auto* raw = group.get();
    group->m_thread = std::thread([this, raw] { group_loop(*raw); });
    m_groups.emplace(codec, std::move(group));
    log::info(k_log, "stream {}: encoder group {} ({})", m_config.m_stream_id, to_string(codec), encoder.m_name);
}

void sender_t::group_loop(group_t& group) {
    std::vector<encoded_frame_t> out;
    while (true) {
        capture::video_frame_t frame;
        bool force_key = false;
        {
            std::unique_lock lock(group.m_mutex);
            const double fps = m_config.m_fps * group.m_fps_scale.load();
            const int64_t interval = fps > 0 ? static_cast<int64_t>(1e6 / fps) : 0;
            int64_t wait_us = k_keepalive_us;
            if (group.m_deferred) {
                wait_us = std::clamp<int64_t>(group.m_next_due_us - interval / 4 - time::steady_us(), 0, wait_us);
            }
            const bool woke = group.m_cv.wait_for(lock, std::chrono::microseconds(wait_us), [&] {
                return group.m_stop || group.m_pending.has_value();
            });
            if (group.m_stop) {
                break;
            }
            bool deferred = false;
            if (woke && group.m_pending) {
                frame = std::move(*group.m_pending);
                group.m_pending.reset();
                group.m_deferred.reset(); // новее отложенного
            } else if (group.m_deferred && time::steady_us() >= group.m_next_due_us - interval / 4) {
                frame = std::move(*group.m_deferred);
                group.m_deferred.reset();
                deferred = true;
            } else if (group.m_last && (group.m_force_key ||
                                        (group.m_watched && time::steady_us() - group.m_last_encoded_us >= k_keepalive_us))) {
                // Экран не меняется, новых кадров нет, а нужен опорный кадр или повтор — берём последний.
                frame = *group.m_last;
                frame.m_capture_us = time::steady_us();
            } else {
                continue;
            }
            force_key = group.m_force_key;
            // Прореживание только если захват заметно чаще нужного: иначе неровные метки захвата
            // приводили бы к потере кадров. Расписание накапливается, средняя частота сохраняется.
            const bool throttle = interval > 0 && fps < m_capture_fps_now.load() * 0.95;
            if (throttle && !force_key && !deferred && group.m_next_due_us > 0 &&
                frame.m_capture_us < group.m_next_due_us - interval / 4) {
                // Не выбрасываем: следом могут идти только одинаковые кадры (они не доходят сюда),
                // и последнее изменение экрана иначе не дошло бы до зрителя.
                group.m_deferred = std::move(frame);
                continue;
            }
            if (interval > 0) {
                group.m_next_due_us = std::max(group.m_next_due_us, frame.m_capture_us - interval) + interval;
            }
            group.m_force_key = false;
            group.m_last = frame;
        }

        const int64_t now = time::steady_us();
        const int64_t target = group.m_target_bps.load();
        if (group.m_encoder && !group.m_encoder->accepts(frame)) {
            group.m_encoder.reset(); // размер или формат кадра сменился (окно, дисплей)
        }
        if (group.m_encoder && target != group.m_applied_bps) {
            const double change = std::abs(static_cast<double>(target - group.m_applied_bps)) /
                                  static_cast<double>(std::max<int64_t>(group.m_applied_bps, 1));
            if (group.m_encoder->set_bitrate(target)) {
                group.m_applied_bps = target;
            } else if ((change > 0.25 && now - group.m_last_reopen_us > k_reopen_interval_us) ||
                       (target < group.m_applied_bps * 6 / 10 && now - group.m_last_reopen_us > 1'000'000)) {
                group.m_encoder.reset();
            }
        }
        if (!group.m_encoder && group.m_open_failed_us > 0 && now - group.m_open_failed_us < k_open_retry_us) {
            continue;
        }
        if (!group.m_encoder) {
            encoder_config_t config;
            config.m_encoder = group.m_desc;
            config.m_width = m_config.m_width;
            config.m_height = m_config.m_height;
            config.m_fps = m_config.m_fps;
            config.m_bitrate = target;
            if (m_manual_bitrate.load() <= 0) {
                // До первого кадра размер был неизвестен: потолок по фактическому размеру.
                int w = frame.m_width;
                int h = frame.m_height;
                if (m_config.m_width > 0 && m_config.m_height > 0 && (w > m_config.m_width || h > m_config.m_height)) {
                    const double scale = std::min(static_cast<double>(m_config.m_width) / w,
                                                  static_cast<double>(m_config.m_height) / h);
                    w = static_cast<int>(w * scale);
                    h = static_cast<int>(h * scale);
                }
                config.m_bitrate = std::min(target, auto_bitrate(group.m_codec, w, h, m_config.m_fps,
                                                                 m_config.m_hdr && group.m_desc.m_ten_bit));
            }
            config.m_mode = m_config.m_mode;
            config.m_hdr = m_config.m_hdr && group.m_desc.m_ten_bit && frame.m_format == capture::pixel_format_t::p010;
            auto encoder = video_encoder_t::open(config, frame);
            if (!encoder && config.m_hdr) {
                config.m_hdr = false;
                encoder = video_encoder_t::open(config, frame);
            }
            std::lock_guard lock(group.m_mutex);
            if (!encoder) {
                group.m_open_failed_us = now;
                group.m_force_key = true;
                if (group.m_error != encoder.error().m_message) {
                    group.m_error = encoder.error().m_message;
                    log::error(k_log, "encoder {}: {}", group.m_desc.m_name, group.m_error);
                }
                continue;
            }
            group.m_error.clear();
            group.m_open_failed_us = 0;
            group.m_encoder = std::move(*encoder);
            group.m_applied_bps = config.m_bitrate;
            group.m_last_reopen_us = now;
            group.m_width = group.m_encoder->width();
            group.m_height = group.m_encoder->height();
            group.m_zero_copy = frame.m_storage != capture::frame_storage_t::cpu &&
                                group.m_desc.m_input == encoder_input_t::videotoolbox;
            group.m_capped = group.m_encoder->capped_quality();
            force_key = true;
        }
        out.clear();
        if (auto status = group.m_encoder->encode(frame, force_key, out); !status) {
            std::lock_guard lock(group.m_mutex);
            group.m_error = status.error().m_message;
            log::warn(k_log, "encode: {}", group.m_error);
            // Аппаратный кодировщик мог потерять устройство (смена GPU, сон): откроем заново.
            group.m_encoder.reset();
            group.m_force_key = true;
            continue;
        }
        {
            std::lock_guard lock(group.m_mutex);
            group.m_last_encoded_us = frame.m_capture_us;
            group.m_encode_ms = group.m_encode_ms * 0.9 + group.m_encoder->last_encode_ms() * 0.1;
            for (const auto& encoded : out) {
                group.m_rate.add(time::steady_us(), encoded.m_data->size());
                if (encoded.m_key) {
                    group.m_last_key_us = now;
                }
            }
        }
        for (const auto& encoded : out) {
            std::vector<std::shared_ptr<send_peer_t>> peers;
            bool need_key = false;
            {
                std::lock_guard lock(m_mutex);
                const auto active = m_groups.find(group.m_codec);
                if (active == m_groups.end() || active->second.get() != &group) {
                    break;
                }
                for (auto& [id, viewer] : m_viewers) {
                    if (!viewer->m_peer || !viewer->m_video || !viewer->m_choice ||
                        viewer->m_choice->m_codec != group.m_codec || !viewer->m_peer->video_open()) {
                        continue;
                    }
                    if (viewer->m_waiting_key && !encoded.m_key) {
                        need_key = true; // новый зритель начинает только с опорного кадра
                        continue;
                    }
                    viewer->m_waiting_key = false;
                    peers.push_back(viewer->m_peer);
                }
            }
            const uint32_t rtp = video_rtp(encoded.m_capture_us);
            for (auto& peer : peers) {
                peer->send_video(encoded, rtp);
            }
            if (need_key) {
                // Новый зритель ждёт: опорный кадр сразу, а не через общий интервал защиты от лавины запросов.
                request_keyframe(group.m_codec, true);
            }
        }
    }
    group.m_encoder.reset();
    std::lock_guard lock(group.m_mutex);
    group.m_last.reset();
    group.m_pending.reset();
    group.m_deferred.reset();
}

void sender_t::request_keyframe(video_codec_t codec, bool viewer_waiting) {
    std::lock_guard lock(m_mutex);
    const auto it = m_groups.find(codec);
    if (it == m_groups.end()) {
        return;
    }
    auto& group = *it->second;
    const int64_t now = time::steady_us();
    std::lock_guard group_lock(group.m_mutex);
    const int64_t min_interval = viewer_waiting ? k_waiting_keyframe_interval_us : k_keyframe_interval_us;
    if (group.m_force_key || now - group.m_key_requested_us < min_interval) {
        return;
    }
    group.m_key_requested_us = now;
    group.m_force_key = true;
    group.m_cv.notify_one();
}

void sender_t::add_viewer(const std::string& id, const viewer_caps_t& caps) {
    {
        std::lock_guard lock(m_mutex);
        if (m_viewers.contains(id)) {
            auto& viewer = *m_viewers[id];
            viewer.m_caps = caps;
            viewer.m_video = !caps.m_audio_only && viewer.m_choice.has_value();
            if (viewer.m_video) {
                ensure_group(viewer.m_choice->m_codec, viewer.m_choice->m_encoder);
            }
            return;
        }
        auto viewer = std::make_unique<viewer_t>();
        viewer->m_id = id;
        viewer->m_caps = caps;
        viewer->m_video = !caps.m_audio_only;
        std::vector<video_codec_t> running;
        for (const auto& [codec, group] : m_groups) {
            running.push_back(codec);
        }
        viewer->m_choice = choose_codec(m_config.m_codec, m_config.m_encoder, true, m_config.m_caps.m_encoders,
                                        caps.m_decoders, running);
        if (!m_config.m_hardware && viewer->m_choice && viewer->m_choice->m_encoder.m_hardware) {
            // Аппаратное ускорение выключено пользователем: тот же кодек программно, иначе H.264 программно.
            std::vector<encoder_desc_t> software;
            for (const auto& e : m_config.m_caps.m_encoders) {
                if (!e.m_hardware) {
                    software.push_back(e);
                }
            }
            viewer->m_choice = choose_codec(m_config.m_codec, "", true, software, caps.m_decoders, running);
        }
        if (viewer->m_choice) {
            if (viewer->m_video) {
                ensure_group(viewer->m_choice->m_codec, viewer->m_choice->m_encoder);
            }
            log::info(k_log, "stream {}: viewer {} gets {} via {}", m_config.m_stream_id, id,
                      to_string(viewer->m_choice->m_codec), viewer->m_choice->m_encoder.m_name);
        } else {
            log::warn(k_log, "stream {}: no common video codec with viewer {}, audio only", m_config.m_stream_id, id);
            viewer->m_video = false;
        }
        m_viewers.emplace(id, std::move(viewer));
    }
    connect_viewer(id);
    notify_changed();
}

void sender_t::connect_viewer(const std::string& id) {
    send_peer_config_t media;
    transport_config_t transport;
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_viewers.find(id);
        if (it == m_viewers.end()) {
            return;
        }
        if (it->second->m_choice) {
            media.m_video = it->second->m_choice->m_codec;
        }
        it->second->m_connect_started_us = time::steady_us();
        transport = m_config.m_transport;
    }
    media.m_audio = m_config.m_audio;
    media.m_cname = m_config.m_stream_id;
    peer_base_t::callbacks_t callbacks;
    callbacks.m_on_signal = [this, id](json_t message) {
        if (m_callbacks.m_on_signal) {
            m_callbacks.m_on_signal(id, std::move(message));
        }
    };
    callbacks.m_on_state = [this, id](peer_state_t state) {
        log::info(k_log, "stream {}: viewer {} {}", m_config.m_stream_id, id, to_string(state));
        notify_changed();
    };
    callbacks.m_on_control = [this, id](const json_t& message) { on_control(id, message); };
    callbacks.m_on_control_open = [this, id] {
        std::shared_ptr<send_peer_t> peer;
        json_t info;
        {
            std::lock_guard lock(m_mutex);
            if (const auto it = m_viewers.find(id); it != m_viewers.end()) {
                peer = it->second->m_peer;
                info = viewer_info(*it->second);
            }
        }
        if (peer) {
            peer->send_control(info);
        }
    };
    std::optional<video_codec_t> codec = media.m_video;
    auto peer = std::make_shared<send_peer_t>(transport, media, std::move(callbacks), [this, codec] {
        if (codec) {
            request_keyframe(*codec);
        }
    });
    std::shared_ptr<send_peer_t> old;
    int64_t pacing_bps = 0;
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_viewers.find(id);
        if (it == m_viewers.end()) {
            return;
        }
        old = std::exchange(it->second->m_peer, peer);
        it->second->m_waiting_key = true;
        it->second->m_bad_since_us = 0;
        if (const auto group = codec ? m_groups.find(*codec) : m_groups.end(); group != m_groups.end()) {
            pacing_bps = group->second->m_target_bps.load();
        }
    }
    if (old) {
        old->close();
    }
    if (pacing_bps > 0) {
        peer->set_pacing(pacing_bps);
    }
    peer->start();
    if (codec) {
        request_keyframe(*codec);
    }
}

json_t sender_t::viewer_info(const viewer_t& viewer) {
    json_t info{{"t", "info"},
                {"epoch", m_epoch_us + m_clock_offset_us.load()},
                {"audio", m_config.m_audio}};
    if (viewer.m_choice) {
        info["codec"] = to_string(viewer.m_choice->m_codec);
        info["enc"] = viewer.m_choice->m_encoder.m_label;
        info["hw"] = viewer.m_choice->m_encoder.m_hardware;
        if (const auto it = m_groups.find(viewer.m_choice->m_codec); it != m_groups.end()) {
            std::lock_guard lock(it->second->m_mutex);
            info["w"] = it->second->m_width;
            info["h"] = it->second->m_height;
        }
    }
    info["fps"] = m_config.m_fps;
    return info;
}

void sender_t::send_stats() {
    std::vector<std::pair<std::shared_ptr<send_peer_t>, json_t>> messages;
    {
        std::lock_guard lock(m_mutex);
        const int64_t now = time::steady_us();
        for (auto& [id, viewer] : m_viewers) {
            if (!viewer->m_peer || !viewer->m_choice) {
                continue;
            }
            const auto it = m_groups.find(viewer->m_choice->m_codec);
            if (it == m_groups.end()) {
                continue;
            }
            auto& group = *it->second;
            std::lock_guard group_lock(group.m_mutex);
            auto rate = group.m_rate;
            rate.roll(now);
            messages.emplace_back(viewer->m_peer, json_t{{"t", "st"},
                                                         {"cap", m_capture_fps},
                                                         {"enc_fps", rate.m_fps},
                                                         {"enc_ms", group.m_encode_ms},
                                                         {"bps", group.m_target_bps.load()},
                                                         {"w", group.m_width},
                                                         {"h", group.m_height}});
        }
    }
    for (auto& [peer, message] : messages) {
        peer->send_control(message);
    }
}

void sender_t::remove_viewer(const std::string& id) {
    std::shared_ptr<send_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_viewers.find(id);
        if (it == m_viewers.end()) {
            return;
        }
        peer = std::move(it->second->m_peer);
        m_viewers.erase(it);
    }
    if (peer) {
        peer->close();
    }
    log::info(k_log, "stream {}: viewer {} removed", m_config.m_stream_id, id);
    notify_changed();
}

void sender_t::handle_signal(const std::string& viewer, const json_t& message) {
    std::shared_ptr<send_peer_t> peer;
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_viewers.find(viewer); it != m_viewers.end()) {
            peer = it->second->m_peer;
        }
    }
    if (peer) {
        (void)peer->handle_signal(message);
    }
}

void sender_t::on_control(const std::string& id, const json_t& message) {
    protocol::field_reader_t fields(message);
    const auto type = fields.string("t", 16);
    const auto bw = type == "fb" ? fields.integer("bw", 0, 10'000'000'000, false) : 0;
    const auto loss = type == "fb" ? fields.number("loss", 0, 1, false) : 0;
    const auto jitter = type == "fb" ? fields.number("jit", 0, 10'000, false) : 0;
    const auto latency = type == "fb" ? fields.number("lat", -1, 100'000, false, -1) : -1;
    const bool video = type == "video" && fields.boolean("on", false, true);
    if (!fields.ok()) {
        return;
    }
    std::optional<video_codec_t> key_for;
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_viewers.find(id);
        if (it == m_viewers.end()) {
            return;
        }
        auto& viewer = *it->second;
        if (type == "fb") {
            viewer.m_estimate_bps = bw;
            viewer.m_loss = loss;
            viewer.m_jitter_ms = jitter;
            viewer.m_latency_ms = latency;
            viewer.m_feedback_us = time::steady_us();
        } else if (type == "video") {
            if (video && !viewer.m_video && viewer.m_choice) {
                ensure_group(viewer.m_choice->m_codec, viewer.m_choice->m_encoder);
                viewer.m_waiting_key = true;
                key_for = viewer.m_choice->m_codec;
            }
            viewer.m_video = video && viewer.m_choice.has_value();
            log::info(k_log, "stream {}: viewer {} video {}", m_config.m_stream_id, id, viewer.m_video ? "on" : "off");
        } else if (type == "key" && viewer.m_choice) {
            key_for = viewer.m_choice->m_codec;
        }
    }
    if (key_for) {
        request_keyframe(*key_for);
    }
}

void sender_t::set_clock_offset(int64_t server_minus_steady_us) {
    m_clock_offset_us = server_minus_steady_us;
}

void sender_t::set_bitrate(int64_t bitrate) {
    m_manual_bitrate = std::max<int64_t>(0, bitrate);
}

void sender_t::set_transport(const transport_config_t& transport) {
    std::lock_guard lock(m_mutex);
    m_config.m_transport = transport;
}

void sender_t::update_rates(int64_t now_us,
                            std::vector<std::pair<std::shared_ptr<send_peer_t>, int64_t>>& pacing) {
    for (auto& [codec, group] : m_groups) {
        int64_t max;
        {
            std::lock_guard lock(group->m_mutex);
            max = max_bitrate(*group);
        }
        int64_t target = max;
        int viewers = 0;
        for (auto& [id, viewer] : m_viewers) {
            if (!viewer->m_choice || viewer->m_choice->m_codec != codec || !viewer->m_video) {
                continue;
            }
            ++viewers;
            if (viewer->m_feedback_us > 0 && now_us - viewer->m_feedback_us < k_feedback_timeout_us &&
                viewer->m_estimate_bps > 0) {
                // Чуть ниже оценки зрителя: запас на звук, повторы и заголовки.
                target = std::min(target, viewer->m_estimate_bps * 85 / 100);
            }
        }
        target = std::clamp(target, std::min(k_min_bitrate, max), max);
        group->m_target_bps = target;
        // Мало битрейта для заданного качества: реже кадры (режим «качество»), чтобы каждый кадр был чётким.
        const double ratio = static_cast<double>(target) / static_cast<double>(std::max<int64_t>(max, 1));
        double scale = 1.0;
        if (m_config.m_mode == quality_mode_t::quality && ratio < 0.35) {
            scale = 0.5;
        } else if (m_config.m_mode == quality_mode_t::balanced && ratio < 0.3) {
            scale = 2.0 / 3.0;
        }
        group->m_fps_scale = scale;
        for (auto& [id, viewer] : m_viewers) {
            if (viewer->m_peer && viewer->m_choice && viewer->m_choice->m_codec == codec) {
                pacing.emplace_back(viewer->m_peer, target);
            }
        }
        group->m_watched = viewers > 0;
        if (viewers == 0) {
            if (group->m_no_viewers_since_us == 0) {
                group->m_no_viewers_since_us = now_us;
            }
        } else {
            group->m_no_viewers_since_us = 0;
        }
    }
}

void sender_t::tick(int64_t now_us) {
    std::vector<std::shared_ptr<send_peer_t>> peers;
    std::vector<std::string> restart;
    std::vector<std::pair<std::shared_ptr<send_peer_t>, int64_t>> pacing;
    std::vector<std::shared_ptr<group_t>> released;
    bool demand = false;
    bool refresh = false;
    {
        std::lock_guard lock(m_mutex);
        update_rates(now_us, pacing);
        for (auto& [id, viewer] : m_viewers) {
            if (!viewer->m_peer) {
                continue;
            }
            peers.push_back(viewer->m_peer);
            const auto state = viewer->m_peer->state();
            const bool bad = state == peer_state_t::failed || state == peer_state_t::disconnected ||
                             state == peer_state_t::closed;
            if (bad && viewer->m_bad_since_us == 0) {
                viewer->m_bad_since_us = now_us;
            } else if (!bad) {
                viewer->m_bad_since_us = 0;
            }
            // Смена сети, сон ноутбука: ICE не восстановился — новое соединение с новыми кандидатами.
            const bool stuck_connecting = state == peer_state_t::connecting &&
                                          now_us - viewer->m_connect_started_us > k_connect_timeout_us;
            const int64_t bad_limit = state == peer_state_t::failed ? 1'000'000 : k_restart_after_us;
            if (((bad && now_us - viewer->m_bad_since_us > bad_limit) || stuck_connecting) &&
                viewer->m_restarts < k_max_restarts) {
                ++viewer->m_restarts;
                viewer->m_bad_since_us = 0;
                restart.push_back(id);
            }
            if (viewer->m_video) {
                demand = true;
            }
        }
        refresh = demand && std::exchange(m_refresh_capture, false);
        for (auto it = m_groups.begin(); it != m_groups.end();) {
            auto& group = it->second;
            if (group->m_no_viewers_since_us > 0 && now_us - group->m_no_viewers_since_us > k_idle_release_us) {
                log::info(k_log, "stream {}: encoder {} released (no viewers)", m_config.m_stream_id, group->m_desc.m_name);
                released.push_back(std::move(group));
                it = m_groups.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& [peer, bitrate] : pacing) {
        peer->set_pacing(bitrate);
    }
    if (m_bytes_sent_prev_us == 0 || now_us - m_bytes_sent_prev_us >= 1'000'000) {
        uint64_t sent = 0;
        for (auto& peer : peers) {
            sent += peer->stats().m_bytes_sent;
        }
        std::lock_guard lock(m_mutex);
        if (m_bytes_sent_prev_us > 0 && sent >= m_bytes_sent_prev) {
            m_outgoing_bps = static_cast<int64_t>(static_cast<double>(sent - m_bytes_sent_prev) * 8e6 /
                                                  static_cast<double>(now_us - m_bytes_sent_prev_us));
        }
        m_bytes_sent_prev = sent;
        m_bytes_sent_prev_us = now_us;
        std::lock_guard audio_lock(m_audio_mutex);
        m_audio_bps = static_cast<int64_t>(m_audio_bytes * 8);
        m_audio_bytes = 0;
    }
    for (auto& group : released) {
        m_retirement.submit([group = std::move(group)] { retire_group(*group); });
    }
    for (auto& peer : peers) {
        peer->flush_signals();
    }
    if (now_us - m_last_stats_us >= 1'000'000) {
        m_last_stats_us = now_us;
        send_stats();
    }
    for (const auto& id : restart) {
        log::info(k_log, "stream {}: reconnecting viewer {}", m_config.m_stream_id, id);
        connect_viewer(id);
    }
    if (m_demand.exchange(demand) != demand || refresh) {
        if (m_callbacks.m_on_demand) {
            m_callbacks.m_on_demand(demand);
        }
    }
}

size_t sender_t::viewer_count() const {
    std::lock_guard lock(m_mutex);
    return m_viewers.size();
}

sender_stats_t sender_t::stats() const {
    sender_stats_t stats;
    std::vector<std::shared_ptr<send_peer_t>> peers;
    {
        std::lock_guard lock(m_mutex);
        stats.m_capture_fps = m_capture_fps;
        stats.m_unchanged_fps = m_unchanged_fps;
        stats.m_capture_width = m_capture_width;
        stats.m_capture_height = m_capture_height;
        stats.m_outgoing_bps = m_outgoing_bps;
        stats.m_audio_bps = m_audio_bps;
        stats.m_active = m_demand.load();
        const int64_t now = time::steady_us();
        for (const auto& [codec, group] : m_groups) {
            sender_group_stats_t g;
            g.m_codec = codec;
            g.m_encoder_label = group->m_desc.m_label;
            g.m_encoder_name = group->m_desc.m_name;
            g.m_hardware = group->m_desc.m_hardware;
            g.m_target_bps = group->m_target_bps.load();
            {
                std::lock_guard group_lock(group->m_mutex);
                g.m_max_bps = max_bitrate(*group);
                auto rate = group->m_rate;
                rate.roll(now);
                g.m_encoded_fps = now - group->m_last_encoded_us > 2'000'000 ? 0.0 : rate.m_fps;
                g.m_actual_bps = rate.m_bps;
                g.m_encode_ms = group->m_encode_ms;
                g.m_width = group->m_width;
                g.m_height = group->m_height;
                g.m_zero_copy = group->m_zero_copy;
                g.m_capped = group->m_capped;
                g.m_dropped_frames = group->m_dropped;
                g.m_error = group->m_error;
            }
            for (const auto& [id, viewer] : m_viewers) {
                if (viewer->m_choice && viewer->m_choice->m_codec == codec && viewer->m_video) {
                    ++g.m_viewers;
                }
            }
            stats.m_groups.push_back(std::move(g));
        }
        for (const auto& [id, viewer] : m_viewers) {
            sender_viewer_stats_t v;
            v.m_id = id;
            peers.push_back(viewer->m_peer);
            v.m_codec = viewer->m_choice ? std::string(to_string(viewer->m_choice->m_codec)) : std::string();
            v.m_video = viewer->m_video;
            v.m_estimate_bps = viewer->m_estimate_bps;
            v.m_loss = viewer->m_loss;
            v.m_jitter_ms = viewer->m_jitter_ms;
            v.m_latency_ms = viewer->m_latency_ms;
            v.m_restarts = viewer->m_restarts;
            stats.m_viewers.push_back(std::move(v));
        }
    }
    for (size_t i = 0; i < peers.size(); ++i) {
        if (peers[i]) {
            stats.m_viewers[i].m_peer = peers[i]->stats();
        }
    }
    return stats;
}

} // namespace ph::live
