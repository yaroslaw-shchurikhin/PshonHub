// Проверка прямой трансляции без сервера и окна: захват (испытательный или экран) → кодирование →
// соединение участник↔участник через локальные кандидаты ICE → сборка кадров → поток NUT →
// декодирование FFmpeg или libmpv (vo=null). Печатает измеренные задержку, частоту, битрейт и нагрузку.

#include "core/log.hpp"
#include "core/time.hpp"
#include "live/codec.hpp"
#include "live/rate_control.hpp"
#include "live/receiver.hpp"
#include "live/sender.hpp"
#include "platform/capture/capture.hpp"
#include "player/mpv_player.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace ph;

namespace {

struct options_t {
    double m_seconds = 10;
    std::string m_source = "test";
    std::string m_codec = "auto";
    std::string m_encoder;
    bool m_software = false;
    int m_width = 0;
    int m_height = 0;
    double m_fps = 60;
    int64_t m_bitrate = 0;
    std::string m_mode = "balanced";
    bool m_hdr = false;
    bool m_audio = true;
    std::string m_audio_app; // звук одного приложения (идентификатор из --list)
    int m_viewers = 1;
    std::vector<std::string> m_viewer_decode; // на зрителя: "av1+hevc+h264" или "all"
    double m_loss = 0;
    bool m_mpv = false;
    bool m_audio_only = false;
    double m_leave_at = -1;
    double m_return_after = 2;
    int m_join_cycles = 1;
    double m_video_off_at = -1;
    bool m_vary_bitrate = false;
    bool m_check_offer_replacement = false;
    double m_join_at = -1;   // последний зритель подключается позже
    bool m_list = false;
    bool m_caps = false;
    std::string m_bind = "127.0.0.1";
    std::string m_hwdec = "auto-safe";
    std::string m_ao = "null";
};

void usage() {
    std::puts(
        "pshonhub-live-probe [параметры]\n"
        "  --seconds N            длительность (10)\n"
        "  --source test|ID       источник: испытательный или из --list (test)\n"
        "  --list                 показать источники захвата и выйти\n"
        "  --caps                 показать кодировщики и декодеры и выйти\n"
        "  --codec auto|h264|hevc|av1\n"
        "  --encoder NAME         кодировщик FFmpeg (например libx264)\n"
        "  --software             только программное кодирование\n"
        "  --size WxH  --fps N  --bitrate BPS  --mode latency|balanced|quality  --hdr  --no-audio\n"
        "  --viewers N            число зрителей (1)\n"
        "  --decode LIST          декодеры зрителей через запятую: all,h264,hevc+h264 ...\n"
        "  --loss R               доля пакетов видео, теряемых по пути к зрителям (0..0.5)\n"
        "  --audio-only           зрители только слушают\n"
        "  --leave-at S           зритель 0 уходит в момент S\n"
        "  --return-after S       задержка возврата зрителя (2 с)\n"
        "  --join-cycles N        число циклов ухода и возврата (1)\n"
        "  --check-offer-replacement  проверить отклонение SDP и замену соединения\n"
        "  --vary-bitrate         менять потолок битрейта во время работы\n"
        "  --video-off-at S       все зрители выключают видео на 12 с, затем проверяется восстановление\n"
        "  --join-at S            последний зритель подключается в момент S\n"
        "  --bind ADDR            локальный адрес ICE (127.0.0.1; any — все интерфейсы)\n"
        "  --hwdec MODE           аппаратное декодирование mpv (auto-safe)\n"
        "  --mpv                  воспроизведение через libmpv (vo=null) вместо декодера FFmpeg\n"
        "  --audio-app ID         звук одного приложения (идентификатор из --list)\n"
        "  --ao NAME              вывод звука mpv (null; например coreaudio — задержка устройства)");
}

// std::from_chars для double нет в libc++ Xcode 16 (раннер macos-15), поэтому strtod;
// probe не меняет локаль (остаётся «C»), так что разделитель — точка.
bool parse_double(std::string_view text, double& out) {
    if (text.empty()) {
        return false;
    }
    const std::string copy(text);
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(copy.c_str(), &end);
    if (errno != 0 || end != copy.c_str() + copy.size() || !std::isfinite(value)) {
        return false;
    }
    out = value;
    return true;
}

bool parse_args(int argc, char** argv, options_t& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto next = [&](std::string& out) {
            if (i + 1 >= argc) {
                return false;
            }
            out = argv[++i];
            return true;
        };
        std::string v;
        double d = 0;
        if (arg == "--seconds" && next(v) && parse_double(v, d)) {
            o.m_seconds = d;
        } else if (arg == "--source" && next(v)) {
            o.m_source = v;
        } else if (arg == "--codec" && next(v)) {
            o.m_codec = v;
        } else if (arg == "--encoder" && next(v)) {
            o.m_encoder = v;
        } else if (arg == "--software") {
            o.m_software = true;
        } else if (arg == "--size" && next(v)) {
            if (std::sscanf(v.c_str(), "%dx%d", &o.m_width, &o.m_height) != 2) {
                return false;
            }
        } else if (arg == "--fps" && next(v) && parse_double(v, d)) {
            o.m_fps = d;
        } else if (arg == "--bitrate" && next(v) && parse_double(v, d)) {
            o.m_bitrate = static_cast<int64_t>(d);
        } else if (arg == "--mode" && next(v)) {
            o.m_mode = v;
        } else if (arg == "--hdr") {
            o.m_hdr = true;
        } else if (arg == "--no-audio") {
            o.m_audio = false;
        } else if (arg == "--viewers" && next(v) && parse_double(v, d)) {
            o.m_viewers = std::clamp(static_cast<int>(d), 1, 32);
        } else if (arg == "--decode" && next(v)) {
            size_t start = 0;
            while (start <= v.size()) {
                const size_t comma = v.find(',', start);
                o.m_viewer_decode.push_back(v.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (comma == std::string::npos) {
                    break;
                }
                start = comma + 1;
            }
        } else if (arg == "--loss" && next(v) && parse_double(v, d)) {
            o.m_loss = std::clamp(d, 0.0, 0.5);
        } else if (arg == "--audio-only") {
            o.m_audio_only = true;
        } else if (arg == "--leave-at" && next(v) && parse_double(v, d)) {
            o.m_leave_at = d;
        } else if (arg == "--return-after" && next(v) && parse_double(v, d) && d > 0) {
            o.m_return_after = d;
        } else if (arg == "--join-cycles" && next(v) && parse_double(v, d) && d >= 1 && d <= 100) {
            o.m_join_cycles = static_cast<int>(d);
        } else if (arg == "--check-offer-replacement") {
            o.m_check_offer_replacement = true;
        } else if (arg == "--vary-bitrate") {
            o.m_vary_bitrate = true;
        } else if (arg == "--video-off-at" && next(v) && parse_double(v, d) && d >= 0) {
            o.m_video_off_at = d;
        } else if (arg == "--join-at" && next(v) && parse_double(v, d)) {
            o.m_join_at = d;
        } else if (arg == "--bind" && next(v)) {
            o.m_bind = v == "any" ? "" : v;
        } else if (arg == "--hwdec" && next(v)) {
            o.m_hwdec = v;
        } else if (arg == "--audio-app" && next(v)) {
            o.m_audio_app = v;
        } else if (arg == "--ao" && next(v)) {
            o.m_ao = v;
        } else if (arg == "--mpv") {
            o.m_mpv = true;
        } else if (arg == "--list") {
            o.m_list = true;
        } else if (arg == "--caps") {
            o.m_caps = true;
        } else {
            return false;
        }
    }
    if (o.m_check_offer_replacement &&
        (o.m_seconds < 7 || o.m_viewers != 1 || o.m_mpv || o.m_audio_only || o.m_leave_at >= 0 ||
         o.m_join_at >= 0 || o.m_video_off_at >= 0)) {
        return false;
    }
    return o.m_video_off_at < 0 ||
           (o.m_seconds >= o.m_video_off_at + 14 && !o.m_audio_only && o.m_audio && !o.m_mpv &&
            o.m_leave_at < 0 && o.m_join_at < 0);
}

std::vector<live::decode_cap_t> viewer_decoders(const std::string& spec, const live::media_caps_t& local) {
    if (spec.empty() || spec == "all") {
        return local.m_decoders;
    }
    std::vector<live::decode_cap_t> out;
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t plus = spec.find('+', start);
        const std::string name = spec.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        if (const auto codec = live::parse_codec(name)) {
            const auto* cap = live::find_decoder(local.m_decoders, *codec);
            out.push_back(live::decode_cap_t{*codec, cap ? cap->m_hardware : false});
        }
        if (plus == std::string::npos) {
            break;
        }
        start = plus + 1;
    }
    return out;
}

// Простые перцентили задержки за окно.
struct latency_window_t {
    std::mutex m_mutex;
    std::vector<double> m_values;
    std::vector<double> m_all;

    void add(double ms) {
        std::lock_guard lock(m_mutex);
        m_values.push_back(ms);
        m_all.push_back(ms);
    }
    static double percentile(std::vector<double> v, double p) {
        if (v.empty()) {
            return -1;
        }
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5))];
    }
    std::pair<double, double> take() {
        std::lock_guard lock(m_mutex);
        auto values = std::move(m_values);
        m_values.clear();
        return {percentile(values, 0.5), percentile(values, 0.95)};
    }
    std::pair<double, double> total() {
        std::lock_guard lock(m_mutex);
        return {percentile(m_all, 0.5), percentile(m_all, 0.95)};
    }
};

// Декодер потока зрителя: читает поток NUT так же, как его читал бы плеер, и измеряет задержку
// от захвата до декодированного кадра.
class decoder_t {
public:
    decoder_t(std::shared_ptr<media::byte_pipe_t> pipe, std::function<std::optional<int64_t>()> origin,
              latency_window_t& latency)
        : m_pipe(std::move(pipe)), m_origin(std::move(origin)), m_latency(latency) {
        m_thread = std::thread([this] { run(); });
    }
    ~decoder_t() {
        m_pipe->cancel();
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }
    uint64_t frames() const { return m_frames.load(); }
    uint64_t audio_frames() const { return m_audio_frames.load(); }
    uint64_t errors() const { return m_errors.load(); }
    std::string codec() const {
        std::lock_guard lock(m_mutex);
        return m_codec;
    }

private:
    static int read_packet(void* opaque, uint8_t* buf, int size) {
        const auto n = static_cast<media::byte_pipe_t*>(opaque)->read(buf, static_cast<size_t>(size));
        if (n == 0) {
            return AVERROR_EOF;
        }
        return n < 0 ? AVERROR_EXIT : static_cast<int>(n);
    }

    void run() {
        AVFormatContext* format = avformat_alloc_context();
        auto* buffer = static_cast<uint8_t*>(av_malloc(32 * 1024));
        AVIOContext* io = avio_alloc_context(buffer, 32 * 1024, 0, m_pipe.get(), read_packet, nullptr, nullptr);
        format->pb = io;
        format->flags |= AVFMT_FLAG_NOBUFFER;
        const AVInputFormat* nut = av_find_input_format("nut");
        if (avformat_open_input(&format, nullptr, nut, nullptr) < 0) {
            av_freep(&io->buffer);
            avio_context_free(&io);
            return;
        }
        AVCodecContext* video = nullptr;
        AVCodecContext* audio = nullptr;
        int video_index = -1;
        int audio_index = -1;
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            const AVCodecParameters* par = format->streams[i]->codecpar;
            const AVCodec* codec = par->codec_id == AV_CODEC_ID_AV1 ? avcodec_find_decoder_by_name("libdav1d") : nullptr;
            if (!codec) {
                codec = avcodec_find_decoder(par->codec_id);
            }
            if (!codec) {
                continue;
            }
            AVCodecContext* ctx = avcodec_alloc_context3(codec);
            avcodec_parameters_to_context(ctx, par);
            ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
            ctx->pkt_timebase = format->streams[i]->time_base;
            if (avcodec_open2(ctx, codec, nullptr) < 0) {
                avcodec_free_context(&ctx);
                continue;
            }
            if (par->codec_type == AVMEDIA_TYPE_VIDEO && !video) {
                video = ctx;
                video_index = static_cast<int>(i);
                std::lock_guard lock(m_mutex);
                m_codec = codec->name;
            } else if (par->codec_type == AVMEDIA_TYPE_AUDIO && !audio) {
                audio = ctx;
                audio_index = static_cast<int>(i);
            } else {
                avcodec_free_context(&ctx);
            }
        }
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        while (av_read_frame(format, packet) >= 0) {
            AVCodecContext* ctx = packet->stream_index == video_index   ? video
                                  : packet->stream_index == audio_index ? audio
                                                                        : nullptr;
            if (ctx && avcodec_send_packet(ctx, packet) < 0) {
                ++m_errors;
            }
            av_packet_unref(packet);
            while (ctx && avcodec_receive_frame(ctx, frame) == 0) {
                if (ctx == video) {
                    ++m_frames;
                    const auto origin = m_origin();
                    if (origin && frame->pts != AV_NOPTS_VALUE) {
                        const int64_t pts_us = av_rescale_q(frame->pts, format->streams[video_index]->time_base,
                                                            AVRational{1, 1'000'000});
                        m_latency.add(static_cast<double>(time::steady_us() - (*origin + pts_us)) / 1000.0);
                    }
                } else {
                    ++m_audio_frames;
                }
                av_frame_unref(frame);
            }
        }
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&video);
        avcodec_free_context(&audio);
        avformat_close_input(&format);
        av_freep(&io->buffer);
        avio_context_free(&io);
    }

    std::shared_ptr<media::byte_pipe_t> m_pipe;
    std::function<std::optional<int64_t>()> m_origin;
    latency_window_t& m_latency;
    std::thread m_thread;
    std::atomic<uint64_t> m_frames{0};
    std::atomic<uint64_t> m_audio_frames{0};
    std::atomic<uint64_t> m_errors{0};
    mutable std::mutex m_mutex;
    std::string m_codec;
};

struct viewer_t {
    std::string m_id;
    std::unique_ptr<live::receiver_t> m_receiver;
    std::unique_ptr<decoder_t> m_decoder;
    std::unique_ptr<player::mpv_player_t> m_player;
    uint64_t m_generation = 0;
    latency_window_t m_latency;
    live::latency_controller_t m_controller;
    uint64_t m_idle_samples = 0; // плеер ждал данных (статичный экран автора)
    double m_speed = 1.0;
    int64_t m_last_control_us = 0;
    uint64_t m_prev_frames = 0;
    uint64_t m_total_frames = 0;
    uint64_t m_restarts = 0;
    bool m_joined = false;
};

// Сигнализация между отправителем и зрителями: в приложении её пересылает сервер, здесь — очередь
// в основном потоке (обработчики libdatachannel не вызываются из его же потоков).
class signal_bus_t {
public:
    void post(std::function<void()> fn) {
        std::lock_guard lock(m_mutex);
        m_queue.push_back(std::move(fn));
    }
    void drain() {
        std::deque<std::function<void()>> queue;
        {
            std::lock_guard lock(m_mutex);
            queue.swap(m_queue);
        }
        for (auto& fn : queue) {
            fn();
        }
    }

private:
    std::mutex m_mutex;
    std::deque<std::function<void()>> m_queue;
};

std::string format_bps(int64_t bps) {
    char buf[32];
    if (bps >= 1'000'000) {
        std::snprintf(buf, sizeof(buf), "%.2f Мбит/с", static_cast<double>(bps) / 1e6);
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f кбит/с", static_cast<double>(bps) / 1e3);
    }
    return buf;
}

} // namespace

int main(int argc, char** argv) {
    options_t options;
    if (!parse_args(argc, argv, options)) {
        usage();
        return 2;
    }
    log::set_min_level(log::level_t::info);
    log::add_sink([](const log::record_t& record) {
        if (record.m_level >= log::level_t::warn || record.m_channel == "live" || record.m_channel == "rtc") {
            std::fprintf(stderr, "[%s] %s\n", record.m_channel.c_str(), record.m_text.c_str());
        }
    });

    const auto hw = capture::query_hw_decode();
    std::printf("аппаратное декодирование ОС: H.264=%d HEVC=%d HEVC10=%d AV1=%d\n", hw.m_h264, hw.m_hevc, hw.m_hevc10,
                hw.m_av1);
    const auto caps = live::probe_media_caps(hw, true);
    std::printf("кодировщики:\n");
    for (const auto& e : caps.m_encoders) {
        std::printf("  %-18s %-5s %s%s%s\n", e.m_name.c_str(), std::string(live::to_string(e.m_codec)).c_str(),
                    e.m_hardware ? "аппаратный" : "программный", e.m_ten_bit ? ", 10 бит" : "",
                    e.m_dynamic_bitrate ? ", битрейт на лету" : "");
    }
    std::printf("декодеры:");
    for (const auto& d : caps.m_decoders) {
        std::printf(" %s(%s)", std::string(live::to_string(d.m_codec)).c_str(), d.m_hardware ? "аппаратный" : "программный");
    }
    std::printf("\nOpus: %s\n", caps.m_opus ? "да" : "нет");
    if (options.m_caps) {
        return caps.m_encoders.empty() ? 1 : 0;
    }

    std::unique_ptr<capture::backend_t> backend =
        options.m_source.starts_with("test") && !options.m_list ? capture::make_test_backend() : capture::make_backend();
    if (!backend) {
        std::puts("захват не поддерживается на этой системе");
        return 1;
    }
    if (options.m_list) {
        const auto bc = backend->caps();
        std::printf("захват: %s (окна=%d приложения=%d звук=%d звук приложения=%d HDR=%d без копирования=%d)\n",
                    bc.m_name.c_str(), bc.m_windows, bc.m_applications, bc.m_system_audio, bc.m_application_audio,
                    bc.m_hdr, bc.m_zero_copy);
        auto sources = backend->list_sources();
        if (!sources) {
            std::printf("ошибка: %s\n", sources.error().m_message.c_str());
            return 1;
        }
        for (const auto& s : *sources) {
            std::printf("  %-12s %s%s%s %dx%d %.0f Гц\n", s.m_id.c_str(), s.m_title.c_str(), s.m_app.empty() ? "" : " — ",
                        s.m_app.c_str(), s.m_width, s.m_height, s.m_refresh);
        }
        return 0;
    }

    live::sender_config_t config;
    config.m_stream_id = "probe";
    config.m_codec = live::parse_codec_preference(options.m_codec).value_or(live::codec_preference_t::automatic);
    config.m_encoder = options.m_encoder;
    config.m_hardware = !options.m_software;
    config.m_width = options.m_width;
    config.m_height = options.m_height;
    config.m_fps = options.m_fps;
    config.m_bitrate = options.m_bitrate;
    config.m_mode = live::parse_quality_mode(options.m_mode).value_or(live::quality_mode_t::balanced);
    config.m_hdr = options.m_hdr;
    config.m_audio = options.m_audio;
    config.m_caps = caps;
    config.m_transport.m_bind_address = options.m_bind;
    config.m_transport.m_debug_loss = options.m_loss;

    signal_bus_t bus;
    std::map<std::string, std::unique_ptr<viewer_t>> viewers;
    std::unique_ptr<capture::session_t> session;
    std::atomic<bool> demand{false};

    live::sender_t::callbacks_t sender_callbacks;
    const bool trace_signals = std::getenv("PH_PROBE_SIGNALS") != nullptr;
    sender_callbacks.m_on_signal = [&](const std::string& viewer, live::json_t message) {
        if (trace_signals) {
            std::fprintf(stderr, "signal -> %s: %s\n", viewer.c_str(), message.dump().substr(0, 160).c_str());
        }
        bus.post([&, viewer, message = std::move(message)] {
            const auto it = viewers.find(viewer);
            if (it != viewers.end() && it->second->m_receiver) {
                it->second->m_receiver->handle_signal(message);
            }
        });
    };
    sender_callbacks.m_on_demand = [&](bool needed) {
        demand = needed;
        bus.post([&, needed] {
            if (session) {
                session->set_frame_rate(needed ? options.m_fps : 0);
                if (needed) {
                    session->repeat_last_frame();
                }
            }
        });
    };
    live::sender_t sender(config, sender_callbacks);
    sender.set_clock_offset(0);

    capture::options_t capture_options;
    capture_options.m_source_id = options.m_source;
    capture_options.m_width = options.m_width;
    capture_options.m_height = options.m_height;
    capture_options.m_fps = options.m_fps;
    capture_options.m_audio = !options.m_audio                ? capture::audio_mode_t::none
                              : options.m_audio_app.empty() ? capture::audio_mode_t::system
                                                            : capture::audio_mode_t::application;
    capture_options.m_audio_app = options.m_audio_app;
    capture_options.m_exclude_own_audio = backend->caps().m_exclude_own_audio;
    capture_options.m_hdr = options.m_hdr;
    capture::callbacks_t capture_callbacks;
    capture_callbacks.m_on_video = [&](const capture::video_frame_t& frame) { sender.push_video(frame); };
    capture_callbacks.m_on_audio = [&](const capture::audio_frame_t& frame) { sender.push_audio(frame); };
    capture_callbacks.m_on_stopped = [](std::string reason) { std::printf("захват остановлен: %s\n", reason.c_str()); };
    auto started = backend->start(capture_options, capture_callbacks);
    if (!started) {
        std::printf("захват не запущен: %s\n", started.error().m_message.c_str());
        return 1;
    }
    session = std::move(*started);
    session->set_frame_rate(0);

    std::atomic<bool> player_wakeup{false};
    auto join = [&](viewer_t& viewer, int index) {
        live::receiver_config_t rc;
        rc.m_stream_id = "probe";
        rc.m_audio_only = options.m_audio_only;
        rc.m_transport.m_bind_address = options.m_bind;
        live::receiver_t::callbacks_t callbacks;
        const std::string id = viewer.m_id;
        callbacks.m_on_signal = [&, id](live::json_t message) {
            if (trace_signals) {
                std::fprintf(stderr, "signal <- %s: %s\n", id.c_str(), message.dump().substr(0, 160).c_str());
            }
            bus.post([&, id, message = std::move(message)] { sender.handle_signal(id, message); });
        };
        if (!viewer.m_receiver) {
            viewer.m_receiver = std::make_unique<live::receiver_t>(rc, callbacks);
            viewer.m_generation = 0;
        }
        live::viewer_caps_t vc;
        vc.m_decoders = viewer_decoders(
            index < static_cast<int>(options.m_viewer_decode.size()) ? options.m_viewer_decode[static_cast<size_t>(index)]
                                                                     : "all",
            caps);
        vc.m_audio_only = options.m_audio_only;
        sender.add_viewer(viewer.m_id, vc);
        viewer.m_joined = true;
    };
    auto leave = [&](viewer_t& viewer) {
        sender.remove_viewer(viewer.m_id);
        viewer.m_decoder.reset();
        if (viewer.m_player) {
            viewer.m_player->stop();
        }
        viewer.m_receiver.reset();
        viewer.m_joined = false;
    };

    for (int i = 0; i < options.m_viewers; ++i) {
        auto viewer = std::make_unique<viewer_t>();
        viewer->m_id = "v" + std::to_string(i);
        if (options.m_mpv) {
            player::mpv_config_t mc;
            mc.m_vo = "null";
            mc.m_ao = options.m_ao;
            mc.m_hwdec = options.m_hwdec;
            viewer->m_player = std::make_unique<player::mpv_player_t>(mc, [&] { player_wakeup = true; });
        }
        viewers.emplace(viewer->m_id, std::move(viewer));
    }
    int index = 0;
    for (auto& [id, viewer] : viewers) {
        const bool late = options.m_join_at >= 0 && index == options.m_viewers - 1;
        if (!late) {
            join(*viewer, index);
        }
        ++index;
    }

    const int64_t start_us = time::steady_us();
    int64_t last_report_us = start_us;
    int64_t last_bitrate_change_us = start_us;
    bool automatic_bitrate = true;
    int64_t cpu_prev = capture::process_cpu_time_us();
    bool left = false;
    int join_cycles = 0;
    double next_leave = options.m_leave_at;
    bool video_off = false;
    bool video_restored = false;
    bool recovery_ok = true;
    bool offer_preserved = false;
    bool replacement_sent = false;
    uint64_t original_generation = 0;
    uint64_t original_frames = 0;
    std::shared_ptr<media::byte_pipe_t> original_pipe;
    std::optional<int64_t> original_clock;
    std::map<std::string, std::pair<uint64_t, uint64_t>> before_resume;
    bool late_joined = options.m_join_at < 0;
    int64_t worst_first_frame_ms = -1;
    std::map<std::string, int64_t> join_time_us;
    for (auto& [id, viewer] : viewers) {
        if (viewer->m_joined) {
            join_time_us[id] = start_us;
        }
    }

    while (true) {
        const int64_t now = time::steady_us();
        const double t = static_cast<double>(now - start_us) / 1e6;
        if (t >= options.m_seconds) {
            break;
        }
        bus.drain();
        if (options.m_vary_bitrate && now - last_bitrate_change_us >= 100'000) {
            automatic_bitrate = !automatic_bitrate;
            sender.set_bitrate(automatic_bitrate ? 0 : 2'000'000);
            last_bitrate_change_us = now;
        }
        sender.tick(now);
        if (!left && join_cycles < options.m_join_cycles && next_leave >= 0 && t >= next_leave) {
            left = true;
            std::printf("--- %.1f с: зритель v0 уходит\n", t);
            leave(*viewers.at("v0"));
        }
        if (left && t >= next_leave + options.m_return_after) {
            left = false;
            ++join_cycles;
            next_leave = t + options.m_leave_at;
            std::printf("--- %.1f с: зритель v0 возвращается\n", t);
            join(*viewers.at("v0"), 0);
            join_time_us["v0"] = now;
        }
        if (options.m_check_offer_replacement && !replacement_sent) {
            auto& viewer = *viewers.at("v0");
            auto& receiver = *viewer.m_receiver;
            if (!original_pipe && receiver.origin_server_us() && viewer.m_decoder && viewer.m_decoder->frames() > 0) {
                original_pipe = receiver.pipe();
                original_generation = receiver.pipe_generation();
                original_clock = receiver.origin_server_us();
                original_frames = viewer.m_decoder->frames();
                receiver.handle_signal({{"type", "offer"}, {"sdp", "invalid SDP"}});
                offer_preserved = receiver.pipe() == original_pipe && receiver.pipe_generation() == original_generation &&
                                  receiver.origin_server_us() == original_clock &&
                                  receiver.stats().m_peer.m_state == live::peer_state_t::connected;
            }
            if (offer_preserved && viewer.m_decoder && viewer.m_decoder->frames() >= original_frames + 20) {
                offer_preserved = receiver.pipe() == original_pipe && receiver.pipe_generation() == original_generation &&
                                  receiver.origin_server_us() == original_clock &&
                                  receiver.stats().m_peer.m_state == live::peer_state_t::connected;
                if (offer_preserved) {
                    sender.remove_viewer(viewer.m_id);
                    join(viewer, 0);
                    replacement_sent = true;
                }
            }
        }
        if (options.m_video_off_at >= 0 && !video_off && t >= options.m_video_off_at) {
            video_off = true;
            for (auto& [id, viewer] : viewers) {
                const auto stats = viewer->m_receiver->stats();
                recovery_ok &= stats.m_peer.m_state == live::peer_state_t::connected && stats.m_video.m_frames > 0;
                before_resume[id].first = stats.m_audio.m_frames;
                viewer->m_receiver->set_audio_only(true);
            }
        }
        if (video_off && !video_restored && t >= options.m_video_off_at + 12) {
            video_restored = true;
            const auto group_count = sender.stats().m_groups.size();
            recovery_ok &= group_count == 0;
            std::printf("--- %.1f с: групп после паузы: %zu\n", t, group_count);
            for (auto& [id, viewer] : viewers) {
                const auto stats = viewer->m_receiver->stats();
                const auto prior_audio = before_resume[id].first;
                const auto audio_during_pause = stats.m_audio.m_frames - std::min(stats.m_audio.m_frames, prior_audio);
                recovery_ok &= audio_during_pause >= 1100 && stats.m_peer.m_state == live::peer_state_t::connected;
                std::printf("--- %s: звук в паузе: %llu кадров\n", id.c_str(),
                            static_cast<unsigned long long>(audio_during_pause));
                before_resume[id] = {stats.m_audio.m_frames, stats.m_video.m_frames};
                viewer->m_receiver->set_audio_only(false);
            }
        }
        if (!late_joined && t >= options.m_join_at) {
            late_joined = true;
            auto& viewer = *viewers.rbegin()->second;
            std::printf("--- %.1f с: зритель %s подключается\n", t, viewer.m_id.c_str());
            join(viewer, options.m_viewers - 1);
            join_time_us[viewer.m_id] = now;
        }
        for (auto& [id, viewer] : viewers) {
            if (!viewer->m_receiver) {
                continue;
            }
            auto& receiver = *viewer->m_receiver;
            receiver.tick(now);
            const uint64_t generation = receiver.pipe_generation();
            if (receiver.started() && generation != viewer->m_generation) {
                if (viewer->m_generation != 0) {
                    ++viewer->m_restarts;
                }
                viewer->m_generation = generation;
                auto* raw = &receiver;
                if (viewer->m_player) {
                    media::playback_request_t request;
                    request.m_pipe = receiver.pipe();
                    request.m_pipe_format = "nut";
                    request.m_low_latency = true;
                    request.m_title = "live";
                    player::load_options_t load;
                    load.m_paused = false;
                    viewer->m_player->load(request, load);
                } else {
                    viewer->m_decoder.reset();
                    viewer->m_decoder = std::make_unique<decoder_t>(
                        receiver.pipe(), [raw] { return raw->origin_server_us(); }, viewer->m_latency);
                }
                const auto jt = join_time_us.find(id);
                if (jt != join_time_us.end() && jt->second > 0) {
                    const int64_t ms = (now - jt->second) / 1000;
                    std::printf("--- %s: поток начался через %lld мс после подключения\n", id.c_str(),
                                static_cast<long long>(ms));
                    worst_first_frame_ms = std::max(worst_first_frame_ms, ms);
                    jt->second = 0;
                }
            }
            if (viewer->m_player) {
                viewer->m_player->process_events();
                (void)viewer->m_player->take_events();
                const auto& status = viewer->m_player->status();
                const auto origin = receiver.origin_server_us();
                if (status.m_started && origin && !status.m_paused &&
                    receiver.waiting_for_data(status.position_now(now), now)) {
                    if (now - viewer->m_last_control_us >= 100'000) {
                        viewer->m_last_control_us = now;
                        ++viewer->m_idle_samples; // по 100 мс
                    }
                    if (viewer->m_speed != 1.0) {
                        viewer->m_speed = 1.0;
                        viewer->m_player->set_speed(1.0);
                    }
                    viewer->m_controller.hold();
                } else if (status.m_started && origin && !status.m_paused) {
                    const double pos = status.position_now(now);
                    const double latency = static_cast<double>(now - (*origin + static_cast<int64_t>(pos * 1e6))) / 1000.0;
                    receiver.report_latency(latency);
                    viewer->m_latency.add(latency);
                    // Так же, как в приложении: удержание задержки скоростью воспроизведения.
                    if (now - viewer->m_last_control_us >= 100'000) {
                        viewer->m_last_control_us = now;
                        const auto rs = receiver.stats();
                        const auto decision = viewer->m_controller.update(
                            now, latency, static_cast<double>(std::max<int64_t>(rs.m_peer.m_rtt_ms, 0)),
                            rs.m_video.m_jitter_ms);
                        if (decision.m_resync) {
                            receiver.resync();
                        } else if (std::abs(decision.m_speed - viewer->m_speed) > 0.001) {
                            viewer->m_speed = decision.m_speed;
                            viewer->m_player->set_speed(decision.m_speed);
                        }
                    }
                }
            }
        }
        if (now - last_report_us >= 1'000'000) {
            const double wall = static_cast<double>(now - last_report_us);
            last_report_us = now;
            const int64_t cpu = capture::process_cpu_time_us();
            const double cpu_pct = cpu >= 0 && cpu_prev >= 0 ? static_cast<double>(cpu - cpu_prev) * 100.0 / wall : -1;
            cpu_prev = cpu;
            const auto ss = sender.stats();
            std::printf("[%4.1f с] захват %.1f к/с %dx%d, исходящий %s, звук %s, ЦП процесса %.0f%%\n", t,
                        ss.m_capture_fps, ss.m_capture_width, ss.m_capture_height, format_bps(ss.m_outgoing_bps).c_str(),
                        format_bps(ss.m_audio_bps).c_str(), cpu_pct);
            for (const auto& g : ss.m_groups) {
                std::printf("  кодировщик %s (%s%s) %dx%d %.1f к/с, %.1f мс/кадр, цель %s, факт %s, пропущено %llu%s%s\n",
                            g.m_encoder_name.c_str(), g.m_hardware ? "аппаратный" : "программный",
                            g.m_zero_copy ? ", без копирования" : "", g.m_width, g.m_height, g.m_encoded_fps,
                            g.m_encode_ms, format_bps(g.m_target_bps).c_str(), format_bps(g.m_actual_bps).c_str(),
                            static_cast<unsigned long long>(g.m_dropped_frames), g.m_error.empty() ? "" : " ошибка: ",
                            g.m_error.c_str());
            }
            for (auto& [id, viewer] : viewers) {
                if (!viewer->m_receiver) {
                    continue;
                }
                const auto rs = viewer->m_receiver->stats();
                uint64_t frames = 0;
                std::string decoder = "-";
                if (viewer->m_decoder) {
                    frames = viewer->m_decoder->frames();
                    decoder = viewer->m_decoder->codec();
                } else if (viewer->m_player) {
                    decoder = viewer->m_player->status().m_video_codec + "/" + viewer->m_player->status().m_hwdec;
                }
                const uint64_t delta = frames >= viewer->m_prev_frames ? frames - viewer->m_prev_frames : frames;
                viewer->m_prev_frames = frames;
                viewer->m_total_frames += delta;
                const auto [p50, p95] = viewer->m_latency.take();
                std::printf("  %s: %s %s/%s, rtt %lld мс, приём %s, оценка %s, потери %.1f%% (восстановлено %llu), "
                            "кадры %.1f/с, декодер %s %llu к/с, задержка p50 %.0f мс p95 %.0f мс, перезапусков %llu\n",
                            id.c_str(), live::to_string(rs.m_peer.m_state), rs.m_peer.m_local_type.c_str(),
                            rs.m_peer.m_remote_type.c_str(), static_cast<long long>(rs.m_peer.m_rtt_ms),
                            format_bps(rs.m_receive_bps).c_str(), format_bps(rs.m_estimate_bps).c_str(), rs.m_loss * 100,
                            static_cast<unsigned long long>(rs.m_video.m_recovered), rs.m_received_fps, decoder.c_str(),
                            static_cast<unsigned long long>(delta), p50, p95,
                            static_cast<unsigned long long>(viewer->m_restarts));
                std::printf("      пакеты %llu, запрошено повторов %llu, потеряно %llu, восстановлено %llu, кадров собрано %llu, "
                            "отброшено %llu\n",
                            static_cast<unsigned long long>(rs.m_video.m_packets),
                            static_cast<unsigned long long>(rs.m_video.m_nacked),
                            static_cast<unsigned long long>(rs.m_video.m_lost),
                            static_cast<unsigned long long>(rs.m_video.m_recovered),
                            static_cast<unsigned long long>(rs.m_video.m_frames),
                            static_cast<unsigned long long>(rs.m_video.m_dropped_frames));
                std::printf("      звук: пакеты %llu, потеряно %llu, кадров %llu, в потоке плеера %zu Б\n",
                            static_cast<unsigned long long>(rs.m_audio.m_packets),
                            static_cast<unsigned long long>(rs.m_audio.m_lost),
                            static_cast<unsigned long long>(rs.m_audio.m_frames), rs.m_pipe_bytes);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::puts("=== итог ===");
    bool ok = recovery_ok && (options.m_video_off_at < 0 || video_restored);
    if (options.m_check_offer_replacement) {
        const auto& viewer = *viewers.at("v0");
        const auto& receiver = *viewer.m_receiver;
        const bool replaced = replacement_sent && receiver.pipe() != original_pipe &&
                              receiver.pipe_generation() == original_generation + 1 &&
                              receiver.stats().m_peer.m_state == live::peer_state_t::connected &&
                              viewer.m_decoder && viewer.m_decoder->frames() > 0;
        std::printf("SDP: сохранено воспроизведение после отказа: %s, замена: %s\n",
                    offer_preserved ? "да" : "нет", replaced ? "да" : "нет");
        ok &= offer_preserved && replaced;
    }
    for (auto& [id, viewer] : viewers) {
        const auto [p50, p95] = viewer->m_latency.total();
        uint64_t audio = viewer->m_decoder ? viewer->m_decoder->audio_frames() : 0;
        std::printf("%s: видеокадров %llu, звуковых кадров %llu, задержка p50 %.0f мс p95 %.0f мс, плеер ждал "
                    "данных %.1f с, перезапусков потока %d\n",
                    id.c_str(), static_cast<unsigned long long>(viewer->m_total_frames),
                    static_cast<unsigned long long>(audio), p50, p95, static_cast<double>(viewer->m_idle_samples) / 10.0,
                    viewer->m_receiver ? viewer->m_receiver->stats().m_resyncs : 0);
        if (video_restored) {
            const auto stats = viewer->m_receiver->stats();
            const auto [prior_audio, prior_video] = before_resume.at(id);
            ok &= stats.m_audio.m_frames > prior_audio && stats.m_video.m_frames > prior_video &&
                  stats.m_peer.m_state == live::peer_state_t::connected && viewer->m_decoder &&
                  viewer->m_decoder->frames() > 0;
        }
        if (!options.m_audio_only && !options.m_mpv && viewer->m_total_frames == 0) {
            ok = false;
        }
        if (options.m_audio_only && options.m_audio && !options.m_mpv && audio == 0) {
            ok = false;
        }
        if (options.m_mpv && !(viewer->m_player && viewer->m_player->status().m_started)) {
            ok = false;
        }
    }
    if (worst_first_frame_ms >= 0) {
        std::printf("наибольшее время до первого кадра: %lld мс\n", static_cast<long long>(worst_first_frame_ms));
    }
    for (auto& [id, viewer] : viewers) {
        viewer->m_decoder.reset();
        viewer->m_receiver.reset();
        viewer->m_player.reset();
    }
    session->stop();
    std::puts(ok ? "РЕЗУЛЬТАТ: OK" : "РЕЗУЛЬТАТ: ОШИБКА");
    return ok ? 0 : 1;
}
