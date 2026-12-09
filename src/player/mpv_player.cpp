#include "player/mpv_player.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#include <mpv/stream_cb.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <vector>

namespace ph::player {

namespace {


constexpr std::string_view k_log = "mpv";

// Поток считается сбоящим, если сетевые ошибки идут не реже раза в k_net_error_gap_us на протяжении
// k_net_error_window_us: разовые сбои mpv переживает сам (повторяет запрос), а здесь — уже нет.
constexpr int64_t k_net_error_window_us = 12'000'000;
constexpr int64_t k_net_error_gap_us = 8'000'000;
constexpr int k_net_error_min_count = 4;

// Источники сообщений mpv, ошибки которых означают недоступность данных потока.
bool is_network_prefix(std::string_view prefix) {
    return prefix == "stream" || prefix == "curl" || prefix == "demux" || prefix == "lavf" ||
           prefix == "ffmpeg/demuxer";
}

enum property_id_t : uint64_t {
    p_time_pos = 1,
    p_duration,
    p_pause,
    p_paused_for_cache,
    p_seeking,
    p_eof_reached,
    p_speed,
    p_volume,
    p_mute,
    p_cache_duration,
    p_buffering_state,
    p_seekable,
    p_hwdec_current,
    p_video_codec,
    p_width,
    p_height,
    p_fps,
    p_frame_drops,
    p_track_list,
    p_aid,
    p_sid,
    p_start_time,
};

constexpr uint64_t k_loadfile_reply = 1000;

std::string node_string(const mpv_node* node, const char* key) {
    if (node->format != MPV_FORMAT_NODE_MAP) {
        return {};
    }
    for (int i = 0; i < node->u.list->num; ++i) {
        if (std::string_view(node->u.list->keys[i]) == key && node->u.list->values[i].format == MPV_FORMAT_STRING) {
            return node->u.list->values[i].u.string;
        }
    }
    return {};
}

int64_t node_int(const mpv_node* node, const char* key) {
    if (node->format != MPV_FORMAT_NODE_MAP) {
        return 0;
    }
    for (int i = 0; i < node->u.list->num; ++i) {
        if (std::string_view(node->u.list->keys[i]) == key) {
            const auto& v = node->u.list->values[i];
            if (v.format == MPV_FORMAT_INT64) {
                return v.u.int64;
            }
            if (v.format == MPV_FORMAT_FLAG) {
                return v.u.flag;
            }
        }
    }
    return 0;
}

// ctx указывает на пару {функция приложения, её контекст}.
void* get_proc_address_mpv(void* ctx, const char* name) {
    auto* pair = static_cast<std::pair<void* (*)(void*, const char*), void*>*>(ctx);
    return pair->first(pair->second, name);
}

std::string edl_escape(const std::string& url) {
    return std::format("%{}%{}", url.size(), url);
}

constexpr std::string_view k_pipe_scheme = "phpipe://";

// Параметры файла для прямой трансляции: без кэша и упреждения, без анализа потока, один поток
// декодирования (у многопоточного программного декодера задержка — несколько кадров).
constexpr std::string_view k_low_latency_options =
    "cache=no,demuxer-readahead-secs=0,demuxer-lavf-probe-info=nostreams,demuxer-lavf-analyzeduration=0.1,"
    "demuxer-lavf-o=fflags=+nobuffer,vd-lavc-threads=1,video-latency-hacks=yes,interpolation=no,"
    "audio-buffer=0.05,stream-buffer-size=4k,cache-pause=no";

constexpr std::string_view k_base_stream_lavf_options =
    "reconnect=1,reconnect_streamed=1,reconnect_on_network_error=1,reconnect_delay_max=5";

struct pipe_cookie_t {
    std::shared_ptr<media::byte_pipe_t> m_pipe;
};

int64_t pipe_read(void* cookie, char* buf, uint64_t size) {
    return static_cast<pipe_cookie_t*>(cookie)->m_pipe->read(reinterpret_cast<uint8_t*>(buf), size);
}

void pipe_close(void* cookie) {
    auto* c = static_cast<pipe_cookie_t*>(cookie);
    c->m_pipe->cancel();
    delete c;
}

void pipe_cancel(void* cookie) {
    static_cast<pipe_cookie_t*>(cookie)->m_pipe->cancel();
}

} // namespace

std::string mpv_player_t::build_url(const media::playback_request_t& request) {
    if (request.m_streams.size() == 1) {
        return request.m_streams.front().m_url;
    }
    // Раздельные видео и аудио склеиваются через EDL — так же, как это делает ytdl_hook mpv.
    std::string url = "edl://";
    bool first = true;
    for (const auto& stream : request.m_streams) {
        if (!first) {
            url += ";!new_stream;";
        }
        first = false;
        url += "!no_clip;!no_chapters;" + edl_escape(stream.m_url);
    }
    return url;
}

std::string mpv_player_t::build_stream_lavf_options(int64_t http_chunk_size) {
    if (http_chunk_size > 0) {
        return std::format("{},request_size={}", k_base_stream_lavf_options, http_chunk_size);
    }
    return std::string(k_base_stream_lavf_options);
}

mpv_player_t::mpv_player_t(mpv_config_t config, std::function<void()> wakeup) : m_wakeup(std::move(wakeup)) {
    m_mpv = mpv_create();
    if (!m_mpv) {
        log::error(k_log, "mpv_create failed");
        return;
    }
    const auto opt = [this](const char* name, const std::string& value) {
        if (mpv_set_option_string(m_mpv, name, value.c_str()) < 0) {
            log::warn(k_log, "option {}={} rejected", name, value);
        }
    };
    opt("config", "no");
    opt("load-scripts", "no");
    opt("terminal", "no");
    opt("osc", "no");
    opt("input-default-bindings", "no");
    opt("input-vo-keyboard", "no");
    opt("ytdl", "no"); // потоки получают модули-источники, mpv только играет
    opt("vo", config.m_vo);
    if (!config.m_ao.empty()) {
        opt("ao", config.m_ao);
    }
    opt("hwdec", config.m_hwdec);
    opt("keep-open", "yes");
    opt("idle", "yes");
    opt("cache", "yes");
    opt("demuxer-max-bytes", std::format("{}MiB", config.m_cache_mib));
    opt("demuxer-max-back-bytes", "50MiB");
    opt("demuxer-readahead-secs", std::format("{}", config.m_readahead_seconds));
    opt("cache-pause-wait", "1");
    opt("network-timeout", "20");
    // Переподключение FFmpeg при обрывах HTTP-потока.
    opt("stream-lavf-o", std::string(k_base_stream_lavf_options));
    // В части сборок libmpv собран без libcurl — проверяем поддержку опции тихо, без предупреждений.
    m_has_curl_max_request_size = mpv_set_option_string(m_mpv, "curl-max-request-size", "0") >= 0;
    opt("hr-seek", "yes");
    opt("sub-auto", "no");
    opt("audio-client-name", "PshonHub");
    opt("audio-display", "no");
    opt("msg-level", std::format("all={}", config.m_log_level));
    if (config.m_render_without_wait) {
        opt("video-timing-offset", "0");
    }

    if (mpv_initialize(m_mpv) < 0) {
        log::error(k_log, "mpv_initialize failed");
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
        return;
    }
    mpv_request_log_messages(m_mpv, "warn");

    struct observed_t {
        uint64_t m_id;
        const char* m_name;
        mpv_format m_format;
    };
    static constexpr observed_t k_observed[] = {
        {p_time_pos, "time-pos", MPV_FORMAT_DOUBLE},
        {p_duration, "duration", MPV_FORMAT_DOUBLE},
        {p_pause, "pause", MPV_FORMAT_FLAG},
        {p_paused_for_cache, "paused-for-cache", MPV_FORMAT_FLAG},
        {p_seeking, "seeking", MPV_FORMAT_FLAG},
        {p_eof_reached, "eof-reached", MPV_FORMAT_FLAG},
        {p_speed, "speed", MPV_FORMAT_DOUBLE},
        {p_volume, "volume", MPV_FORMAT_DOUBLE},
        {p_mute, "mute", MPV_FORMAT_FLAG},
        {p_cache_duration, "demuxer-cache-duration", MPV_FORMAT_DOUBLE},
        {p_buffering_state, "cache-buffering-state", MPV_FORMAT_INT64},
        {p_seekable, "seekable", MPV_FORMAT_FLAG},
        {p_hwdec_current, "hwdec-current", MPV_FORMAT_STRING},
        {p_video_codec, "video-codec", MPV_FORMAT_STRING},
        {p_width, "video-params/w", MPV_FORMAT_INT64},
        {p_height, "video-params/h", MPV_FORMAT_INT64},
        {p_fps, "container-fps", MPV_FORMAT_DOUBLE},
        {p_frame_drops, "frame-drop-count", MPV_FORMAT_INT64},
        {p_track_list, "track-list", MPV_FORMAT_NODE},
        {p_aid, "aid", MPV_FORMAT_INT64},
        {p_sid, "sid", MPV_FORMAT_INT64},
        {p_start_time, "demuxer-start-time", MPV_FORMAT_DOUBLE},
    };
    for (const auto& o : k_observed) {
        mpv_observe_property(m_mpv, o.m_id, o.m_name, o.m_format);
    }
    mpv_set_wakeup_callback(
        m_mpv, [](void* self) { static_cast<mpv_player_t*>(self)->m_wakeup(); }, this);
    if (mpv_stream_cb_add_ro(m_mpv, "phpipe", this, &mpv_player_t::open_pipe) < 0) {
        log::warn(k_log, "cannot register in-process streams");
    }
    log::info(k_log, "libmpv {} initialized (hwdec={})", version(), config.m_hwdec);
}

mpv_player_t::~mpv_player_t() {
    cancel_pipes();
    shutdown();
    if (m_mpv) {
        mpv_set_wakeup_callback(m_mpv, nullptr, nullptr);
        mpv_terminate_destroy(m_mpv);
    }
}

void mpv_player_t::cancel_pipes() {
    std::lock_guard lock(m_pipes_mutex);
    for (auto& [generation, pipe] : m_pipes) {
        pipe->cancel();
    }
    m_pipes.clear();
    for (const auto& weak : m_open_pipes) {
        if (auto pipe = weak.lock()) {
            pipe->cancel();
        }
    }
    m_open_pipes.clear();
}

int mpv_player_t::open_pipe(void* self, char* uri, mpv_stream_cb_info* info) {
    auto* player = static_cast<mpv_player_t*>(self);
    const std::string_view text(uri);
    uint64_t generation = 0;
    const std::string_view number = text.starts_with(k_pipe_scheme) ? text.substr(k_pipe_scheme.size()) : "";
    const auto [end, ec] = std::from_chars(number.data(), number.data() + number.size(), generation);
    if (number.empty() || ec != std::errc() || end != number.data() + number.size()) {
        return MPV_ERROR_LOADING_FAILED;
    }
    std::shared_ptr<media::byte_pipe_t> pipe;
    {
        std::lock_guard lock(player->m_pipes_mutex);
        const auto it = player->m_pipes.find(generation);
        if (it == player->m_pipes.end()) {
            return MPV_ERROR_LOADING_FAILED;
        }
        pipe = std::move(it->second);
        player->m_pipes.erase(it);
        std::erase_if(player->m_open_pipes, [](const auto& w) { return w.expired(); });
        player->m_open_pipes.push_back(pipe);
    }
    info->cookie = new pipe_cookie_t{std::move(pipe)};
    info->read_fn = pipe_read;
    info->close_fn = pipe_close;
    info->cancel_fn = pipe_cancel;
    return 0;
}

std::string mpv_player_t::version() const {
    const unsigned long v = mpv_client_api_version();
    return std::format("{}.{}", v >> 16, v & 0xFFFF);
}

void mpv_player_t::command(std::initializer_list<const char*> args) {
    if (!m_mpv) {
        return;
    }
    std::vector<const char*> argv(args);
    argv.push_back(nullptr);
    mpv_command_async(m_mpv, 0, argv.data());
}

void mpv_player_t::set_string(const char* name, const std::string& value) {
    if (m_mpv) {
        const char* text = value.c_str();
        mpv_set_property_async(m_mpv, 0, name, MPV_FORMAT_STRING, &text);
    }
}

void mpv_player_t::set_flag(const char* name, bool value) {
    if (m_mpv) {
        int flag = value ? 1 : 0;
        mpv_set_property_async(m_mpv, 0, name, MPV_FORMAT_FLAG, &flag);
    }
}

void mpv_player_t::set_double(const char* name, double value) {
    if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, name, MPV_FORMAT_DOUBLE, &value);
    }
}

uint64_t mpv_player_t::load(const media::playback_request_t& request, const load_options_t& options) {
    ++m_status.m_load_generation;
    m_status.m_has_media = false;
    m_status.m_started = false;
    m_status.m_eof = false;
    m_status.m_error.clear();
    m_status.m_position = options.m_start;
    m_status.m_position_time_us = time::steady_us();
    m_status.m_duration = request.m_duration;
    m_status.m_start_time = 0;
    m_status.m_audio_tracks.clear();
    m_status.m_sub_tracks.clear();
    m_last_error_forbidden = false;
    m_last_error_log.clear();
    m_net_errors = 0;
    m_stream_failing_reported = false;
    m_load_pending = true;
    {
        // Неоткрытый поток прошлой загрузки mpv уже не откроет.
        std::lock_guard lock(m_pipes_mutex);
        for (auto& [generation, pipe] : m_pipes) {
            pipe->cancel();
        }
        m_pipes.clear();
        if (request.m_pipe) {
            m_pipes.emplace(m_status.m_load_generation, request.m_pipe);
        }
    }
    if (!m_mpv || (request.m_streams.empty() && !request.m_pipe)) {
        return m_status.m_load_generation;
    }

    // Заголовки передаются списком узлов — без экранирования запятых в значениях.
    std::vector<std::string> header_lines;
    for (const auto& [name, value] : request.m_http_headers) {
        header_lines.push_back(std::format("{}: {}", name, value));
    }
    std::vector<mpv_node> header_nodes(header_lines.size());
    for (size_t i = 0; i < header_lines.size(); ++i) {
        header_nodes[i].format = MPV_FORMAT_STRING;
        header_nodes[i].u.string = header_lines[i].data();
    }
    mpv_node_list header_list{static_cast<int>(header_nodes.size()), header_nodes.data(), nullptr};
    mpv_node headers{};
    headers.format = MPV_FORMAT_NODE_ARRAY;
    headers.u.list = &header_list;
    mpv_set_property_async(m_mpv, 0, "http-header-fields", MPV_FORMAT_NODE, &headers);
    set_string("user-agent", request.m_user_agent.empty() ? std::string("Mozilla/5.0") : request.m_user_agent);
    set_string("http-proxy", options.m_http_proxy);
    const int64_t chunk_size = request.m_pipe ? 0 : std::max<int64_t>(0, request.m_http_chunk_size);
    if (m_has_curl_max_request_size) {
        // Сбрасываем в 0 для потоков без дробления, чтобы ограничение не перетекло на следующий файл.
        set_string("curl-max-request-size", std::to_string(chunk_size));
    }
    set_string("stream-lavf-o", build_stream_lavf_options(chunk_size));
    set_flag("pause", options.m_paused);
    m_status.m_paused = options.m_paused;

    std::string url;
    std::vector<std::string> file_options;
    if (request.m_pipe) {
        url = std::format("{}{}", k_pipe_scheme, m_status.m_load_generation);
        if (!request.m_pipe_format.empty()) {
            file_options.push_back("demuxer-lavf-format=" + request.m_pipe_format);
        }
    } else {
        url = build_url(request);
    }
    if (request.m_low_latency) {
        file_options.emplace_back(k_low_latency_options);
    }
    if (request.m_is_live && request.m_live_seekable && !request.m_pipe) {
        // Позиции — метки времени потока, а не секунды от начала окна в момент открытия: они
        // одинаковы у всех участников, и start/seek принимают их как есть (ADR 0031).
        file_options.emplace_back("rebase-start-time=no");
    }
    if (options.m_start > 0.01 && !request.m_pipe) {
        file_options.push_back(std::format("start={:.3f}", options.m_start));
    }
    std::string file_options_text;
    for (const auto& option : file_options) {
        file_options_text += (file_options_text.empty() ? "" : ",") + option;
    }
    const char* args[] = {"loadfile", url.c_str(), "replace", "-1", file_options_text.c_str(), nullptr};
    mpv_command_async(m_mpv, k_loadfile_reply + m_status.m_load_generation, args);
    log::debug(k_log, "load generation {} (streams: {}, live: {})", m_status.m_load_generation,
               request.m_streams.size(), request.m_is_live);
    return m_status.m_load_generation;
}

void mpv_player_t::stop() {
    cancel_pipes();
    ++m_status.m_load_generation;
    m_status.m_has_media = false;
    m_status.m_started = false;
    m_load_pending = false;
    command({"stop"});
}

void mpv_player_t::set_paused(bool paused) {
    if (m_status.m_paused != paused) {
        m_status.m_paused = paused;
        set_flag("pause", paused);
    }
}

void mpv_player_t::seek(double position) {
    const std::string target = std::format("{:.3f}", position);
    command({"seek", target.c_str(), "absolute+exact"});
    m_status.m_position = position;
    m_status.m_position_time_us = time::steady_us();
    m_status.m_seeking = true;
    m_status.m_started = false;
}

void mpv_player_t::set_speed(double speed) {
    if (std::abs(m_status.m_speed - speed) > 1e-6) {
        m_status.m_speed = speed;
        set_double("speed", speed);
    }
}

void mpv_player_t::set_volume(double volume) {
    set_double("volume", volume);
}

void mpv_player_t::set_muted(bool muted) {
    set_flag("mute", muted);
}

void mpv_player_t::set_video_enabled(bool enabled) {
    if (m_status.m_video_enabled == enabled) {
        return;
    }
    m_status.m_video_enabled = enabled;
    // vid — параметр выбора дорожки: «no» сохраняется и для следующих файлов, «auto» возвращает
    // видео; при возврате mpv сам перематывает видео к текущей позиции звука.
    set_string("vid", enabled ? "auto" : "no");
    log::info(k_log, "video track {}", enabled ? "enabled" : "disabled while hidden");
}

void mpv_player_t::set_audio_track(int64_t id) {
    if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "aid", MPV_FORMAT_INT64, &id);
    }
}

void mpv_player_t::set_subtitle_track(int64_t id) {
    if (id <= 0) {
        set_string("sid", "no");
    } else if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "sid", MPV_FORMAT_INT64, &id);
    }
}

void mpv_player_t::add_subtitle(const media::subtitle_option_t& subtitle) {
    command({"sub-add", subtitle.m_url.c_str(), "select", subtitle.m_label.c_str(), subtitle.m_language.c_str()});
}

std::vector<player_event_t> mpv_player_t::take_events() {
    return std::exchange(m_events, {});
}

void mpv_player_t::note_network_error(const std::string& text) {
    const int64_t now = time::steady_us();
    if (m_net_errors == 0 || now - m_net_errors_last_us > k_net_error_gap_us) {
        m_net_errors = 0;
        m_net_errors_first_us = now;
    }
    ++m_net_errors;
    m_net_errors_last_us = now;
    if (!m_stream_failing_reported && m_net_errors >= k_net_error_min_count &&
        now - m_net_errors_first_us >= k_net_error_window_us) {
        m_stream_failing_reported = true;
        const std::string message = str::truncate_utf8(str::shorten_urls(text), 200);
        log::warn(k_log, "stream keeps failing while playing ({} errors): {}", m_net_errors, message);
        m_events.push_back({player_event_kind_t::stream_failing, m_status.m_load_generation, message, m_last_error_forbidden});
    }
}

void mpv_player_t::process_events() {
    if (!m_mpv) {
        return;
    }
    while (true) {
        mpv_event* event = mpv_wait_event(m_mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) {
            break;
        }
        auto& s = m_status;
        switch (event->event_id) {
        case MPV_EVENT_PROPERTY_CHANGE: {
            const auto* prop = static_cast<mpv_event_property*>(event->data);
            const bool has = prop->format != MPV_FORMAT_NONE && prop->data;
            const double d = has && prop->format == MPV_FORMAT_DOUBLE ? *static_cast<double*>(prop->data) : 0.0;
            const bool f = has && prop->format == MPV_FORMAT_FLAG && *static_cast<int*>(prop->data) != 0;
            const int64_t i = has && prop->format == MPV_FORMAT_INT64 ? *static_cast<int64_t*>(prop->data) : 0;
            const std::string str =
                has && prop->format == MPV_FORMAT_STRING ? std::string(*static_cast<char**>(prop->data)) : std::string();
            switch (event->reply_userdata) {
            case p_time_pos:
                if (has) {
                    s.m_position = d;
                    s.m_position_time_us = time::steady_us();
                }
                break;
            case p_duration: s.m_duration = has ? d : s.m_duration; break;
            case p_pause:
                s.m_paused = f;
                s.m_position_time_us = time::steady_us();
                break;
            case p_paused_for_cache: s.m_buffering = f; break;
            case p_seeking: s.m_seeking = f; break;
            case p_eof_reached:
                if (f && !s.m_eof && s.m_has_media) {
                    m_events.push_back({player_event_kind_t::ended, s.m_load_generation, {}, false});
                }
                s.m_eof = f;
                break;
            case p_speed: s.m_speed = has ? d : 1.0; break;
            case p_volume: s.m_volume = d; break;
            case p_mute: s.m_muted = f; break;
            case p_cache_duration: s.m_cache_seconds = d; break;
            case p_buffering_state: s.m_buffering_percent = static_cast<int>(i); break;
            case p_seekable: s.m_seekable = f; break;
            case p_hwdec_current: s.m_hwdec = str; break;
            case p_video_codec: s.m_video_codec = str; break;
            case p_width: s.m_width = static_cast<int>(i); break;
            case p_height: s.m_height = static_cast<int>(i); break;
            case p_fps: s.m_fps = d; break;
            case p_frame_drops: s.m_dropped_frames = i; break;
            case p_aid: s.m_audio_id = i; break;
            case p_sid: s.m_sub_id = i; break;
            case p_start_time: s.m_start_time = has ? d : 0.0; break;
            case p_track_list:
                s.m_audio_tracks.clear();
                s.m_sub_tracks.clear();
                if (has && prop->format == MPV_FORMAT_NODE) {
                    const auto* node = static_cast<mpv_node*>(prop->data);
                    if (node->format == MPV_FORMAT_NODE_ARRAY) {
                        for (int k = 0; k < node->u.list->num; ++k) {
                            const mpv_node* t = &node->u.list->values[k];
                            track_t track;
                            track.m_id = node_int(t, "id");
                            track.m_title = node_string(t, "title");
                            track.m_language = node_string(t, "lang");
                            track.m_external = node_int(t, "external") != 0;
                            const std::string type = node_string(t, "type");
                            if (type == "audio") {
                                s.m_audio_tracks.push_back(std::move(track));
                            } else if (type == "sub") {
                                s.m_sub_tracks.push_back(std::move(track));
                            }
                        }
                    }
                }
                break;
            default: break;
            }
            break;
        }
        case MPV_EVENT_FILE_LOADED:
            if (m_load_pending) {
                s.m_has_media = true;
                m_load_pending = false;
                m_events.push_back({player_event_kind_t::loaded, s.m_load_generation, {}, false});
            }
            break;
        case MPV_EVENT_PLAYBACK_RESTART:
            if (s.m_has_media) {
                s.m_started = true;
                s.m_seeking = false;
                s.m_position_time_us = time::steady_us();
                m_events.push_back({player_event_kind_t::restarted, s.m_load_generation, {}, false});
            }
            break;
        case MPV_EVENT_END_FILE: {
            const auto* end = static_cast<mpv_event_end_file*>(event->data);
            if (end->reason == MPV_END_FILE_REASON_ERROR && (m_load_pending || s.m_has_media)) {
                // Ошибка относится к текущей загрузке, если мы её ещё ждём или играем.
                const std::string message = std::format("{}{}{}", mpv_error_string(end->error),
                                                        m_last_error_log.empty() ? "" : ": ", m_last_error_log);
                s.m_error = message;
                s.m_has_media = false;
                s.m_started = false;
                m_load_pending = false;
                log::warn(k_log, "playback failed: {}", message);
                m_events.push_back({player_event_kind_t::failed, s.m_load_generation, message, m_last_error_forbidden});
            }
            break;
        }
        case MPV_EVENT_LOG_MESSAGE: {
            const auto* msg = static_cast<mpv_event_log_message*>(event->data);
            std::string text(str::trim(msg->text));
            if (text.find("403") != std::string::npos || text.find("410") != std::string::npos ||
                text.find("Forbidden") != std::string::npos) {
                m_last_error_forbidden = true;
            }
            if (msg->log_level <= MPV_LOG_LEVEL_ERROR) {
                m_last_error_log = str::truncate_utf8(str::shorten_urls(text), 200);
                if (s.m_has_media && is_network_prefix(msg->prefix)) {
                    note_network_error(text);
                }
            }
            log::write(msg->log_level <= MPV_LOG_LEVEL_ERROR ? log::level_t::warn : log::level_t::debug,
                       std::format("mpv/{}", msg->prefix), std::move(text));
            break;
        }
        case MPV_EVENT_COMMAND_REPLY:
            if (event->reply_userdata > k_loadfile_reply && event->error < 0 &&
                event->reply_userdata - k_loadfile_reply == s.m_load_generation) {
                s.m_error = mpv_error_string(event->error);
                m_load_pending = false;
                m_events.push_back({player_event_kind_t::failed, s.m_load_generation, s.m_error, false});
            }
            break;
        default: break;
        }
    }
}

bool mpv_player_t::init(void* (*get_proc_address)(void* ctx, const char* name), void* ctx) {
    if (!m_mpv || m_render) {
        return m_render != nullptr;
    }
    m_proc_address = {get_proc_address, ctx};
    mpv_opengl_init_params gl_params{};
    gl_params.get_proc_address = get_proc_address_mpv;
    gl_params.get_proc_address_ctx = &m_proc_address;
    const char* api = MPV_RENDER_API_TYPE_OPENGL;
    std::vector<mpv_render_param> params = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(api)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_params},
    };
    if (m_x11_display) {
        params.push_back({MPV_RENDER_PARAM_X11_DISPLAY, m_x11_display});
    }
    if (m_wl_display) {
        params.push_back({MPV_RENDER_PARAM_WL_DISPLAY, m_wl_display});
    }
    params.push_back({MPV_RENDER_PARAM_INVALID, nullptr});
    if (const int err = mpv_render_context_create(&m_render, m_mpv, params.data()); err < 0) {
        log::error(k_log, "render context: {}", mpv_error_string(err));
        m_render = nullptr;
        return false;
    }
    mpv_render_context_set_update_callback(
        m_render, [](void* self) { static_cast<mpv_player_t*>(self)->m_wakeup(); }, this);
    return true;
}

void mpv_player_t::shutdown() {
    cancel_pipes();
    if (m_render) {
        // Останавливаем воспроизведение до mpv_render_context_free: иначе освобождение VO
        // может ждать ядро mpv, занятое чтением потока.
        command({"stop"});
        mpv_render_context_set_update_callback(m_render, nullptr, nullptr);
        mpv_render_context_free(m_render);
        m_render = nullptr;
    }
}

bool mpv_player_t::frame_pending() {
    return m_render && (mpv_render_context_update(m_render) & MPV_RENDER_UPDATE_FRAME) != 0;
}

void mpv_player_t::render(int fbo, int width, int height, bool wait_for_display_time) {
    if (!m_render) {
        return;
    }
    mpv_opengl_fbo target{fbo, width, height, 0};
    int flip = 0;
    int block = wait_for_display_time ? 1 : 0;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &target},
        {MPV_RENDER_PARAM_FLIP_Y, &flip},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context_render(m_render, params);
}

void mpv_player_t::skip_frame() {
    if (!m_render) {
        return;
    }
    int skip = 1;
    int block = 0; // кадр не показывается: ждать времени его показа незачем
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_SKIP_RENDERING, &skip},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context_render(m_render, params);
}

void mpv_player_t::report_swap() {
    if (m_render) {
        mpv_render_context_report_swap(m_render);
    }
}

} // namespace ph::player
