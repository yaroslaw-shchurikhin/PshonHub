// pshonhub-probe — диагностика получения и воспроизведения потока без GUI:
// разрешает ссылку модулем-источником, печатает выбранные потоки и проигрывает
// несколько секунд через libmpv (vo=null), при необходимости через SOCKS5-мост.

#include "app/sources_setup.hpp"
#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "net/http_bridge.hpp"
#include "net/net_thread.hpp"
#include "player/mpv_player.hpp"
#include "tools/dependencies.hpp"

#include <mpv/client.h>

#include <cstdio>
#include <filesystem>
#include <string>

using namespace ph;

int main(int argc, char** argv) {
    log::add_sink(log::stderr_sink());
    std::string url;
    std::optional<net::socks_proxy_t> proxy;
    int seconds = 8;
    int max_height = 1080;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--proxy" && i + 1 < argc) {
            proxy = net::socks_proxy_t::parse(argv[++i]);
            if (!proxy) {
                std::fprintf(stderr, "bad proxy\n");
                return 2;
            }
        } else if (arg == "--seconds" && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
        } else if (arg == "--max-height" && i + 1 < argc) {
            max_height = std::atoi(argv[++i]);
        } else if (arg == "--debug") {
            log::set_min_level(log::level_t::debug);
        } else {
            url = std::string(arg);
        }
    }
    if (url.empty()) {
        std::puts("usage: pshonhub-probe <url> [--proxy socks5h://127.0.0.1:2080] [--seconds N] [--max-height H]");
        return 2;
    }

    tools::dependency_manager_t deps(std::filesystem::temp_directory_path() / "pshonhub-probe", {});
    const auto ytdlp_status = deps.check_ytdlp({});
    const auto js_status = deps.check_js_runtime({});
    std::printf("yt-dlp: %s %s (%s)\n", ytdlp_status.m_working ? "ok" : "MISSING", ytdlp_status.m_version.c_str(),
                ytdlp_status.m_path.string().c_str());
    std::printf("js runtime: %s %s %s\n", js_status.m_name.c_str(), js_status.m_working ? "ok" : "MISSING",
                js_status.m_version.c_str());

    auto ytdlp = std::make_shared<tools::ytdlp_t>([&deps] { return deps.ytdlp_config(); });
    media::source_registry_t registry;
    app::register_sources(registry, ytdlp);
    media::source_t* source = registry.match(url);
    if (!source) {
        std::fprintf(stderr, "no source accepts this input\n");
        return 1;
    }
    std::printf("source: %s\n", source->info().m_id.c_str());
    media::source_context_t ctx;
    ctx.m_proxy = proxy;

    int64_t t0 = time::steady_ms();
    auto items = source->resolve_input(url, ctx);
    if (!items) {
        std::fprintf(stderr, "resolve_input failed: %s\n", items.error().m_message.c_str());
        return 1;
    }
    std::printf("resolve_input: %zu item(s) in %lld ms\n", items->size(), static_cast<long long>(time::steady_ms() - t0));
    const media_item_t& item = items->front();
    std::printf("  title: %s\n  author: %s\n  duration: %.1f live: %d\n  thumb: %s\n", item.m_title.c_str(),
                item.m_author.c_str(), item.m_duration, item.m_is_live, item.m_thumbnail.c_str());

    media::playback_preferences_t prefs;
    prefs.m_max_height = max_height;
    t0 = time::steady_ms();
    auto request = source->resolve_playback(item, prefs, ctx);
    if (!request) {
        std::fprintf(stderr, "resolve_playback failed: %s\n", request.error().m_message.c_str());
        return 1;
    }
    std::printf("resolve_playback: %lld ms (cached metadata reused)\n", static_cast<long long>(time::steady_ms() - t0));
    std::printf("  quality: %s, streams: %zu, qualities: %zu, audio tracks: %zu, subtitles: %zu\n",
                request->m_selected_quality.c_str(), request->m_streams.size(), request->m_qualities.size(),
                request->m_audio_tracks.size(), request->m_subtitles.size());
    // Какие именно потоки выбраны: по itag и протоколу видно, не попала ли дорожка в HLS.
    for (const auto& stream : request->m_streams) {
        const char* kind = stream.m_kind == media::stream_kind_t::video   ? "video"
                           : stream.m_kind == media::stream_kind_t::audio ? "audio"
                                                                          : "combined";
        std::string itag = "?";
        for (std::string_view key : {"itag=", "itag/"}) {
            if (const auto pos = stream.m_url.find(key); pos != std::string::npos) {
                const auto begin = pos + key.size();
                itag = stream.m_url.substr(begin, stream.m_url.find_first_not_of("0123456789", begin) - begin);
                break;
            }
        }
        const bool hls = stream.m_url.find("m3u8") != std::string::npos ||
                         stream.m_url.find("hls_playlist") != std::string::npos;
        std::printf("  %s: itag %s, %s\n", kind, itag.c_str(), hls ? "HLS" : "direct");
    }

    net::net_thread_t net;
    std::unique_ptr<net::http_socks_bridge_t> bridge;
    std::string http_proxy;
    if (proxy && request->m_use_proxy) {
        bridge = std::make_unique<net::http_socks_bridge_t>(net.io(), *proxy, "probe");
        bridge->start();
        http_proxy = bridge->proxy_url();
        std::printf("bridge: %s\n", http_proxy.c_str());
    }

    mpv_handle* mpv = mpv_create();
    mpv_set_option_string(mpv, "vo", "null");
    mpv_set_option_string(mpv, "ao", "null");
    mpv_set_option_string(mpv, "config", "no");
    mpv_set_option_string(mpv, "ytdl", "no");
    mpv_set_option_string(mpv, "hwdec", "auto-safe");
    mpv_set_option_string(mpv, "terminal", "no");
    mpv_set_option_string(mpv, "msg-level", "all=warn");
    mpv_set_option_string(mpv, "http-proxy", http_proxy.c_str());
    mpv_set_option_string(mpv, "user-agent", request->m_user_agent.empty() ? "Mozilla/5.0" : request->m_user_agent.c_str());
    mpv_initialize(mpv);
    mpv_request_log_messages(mpv, "warn");
    const std::string media_url = player::mpv_player_t::build_url(*request);
    const char* cmd[] = {"loadfile", media_url.c_str(), nullptr};
    t0 = time::steady_ms();
    mpv_command(mpv, cmd);
    bool started = false;
    int exit_code = 0;
    const int64_t deadline = time::steady_ms() + 30'000 + seconds * 1000;
    int64_t started_at = 0;
    while (time::steady_ms() < deadline) {
        mpv_event* ev = mpv_wait_event(mpv, 0.5);
        if (ev->event_id == MPV_EVENT_PLAYBACK_RESTART && !started) {
            started = true;
            started_at = time::steady_ms();
            std::printf("first frame after %lld ms\n", static_cast<long long>(started_at - t0));
        } else if (ev->event_id == MPV_EVENT_LOG_MESSAGE) {
            const auto* m = static_cast<mpv_event_log_message*>(ev->data);
            std::printf("  mpv[%s]: %s", m->prefix, m->text);
        } else if (ev->event_id == MPV_EVENT_END_FILE) {
            const auto* e = static_cast<mpv_event_end_file*>(ev->data);
            if (e->reason == MPV_END_FILE_REASON_ERROR) {
                std::printf("playback error: %s\n", mpv_error_string(e->error));
                exit_code = 1;
            }
            break;
        }
        if (started && time::steady_ms() - started_at > seconds * 1000) {
            break;
        }
    }
    if (started) {
        double pos = 0;
        double cache = 0;
        mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &pos);
        mpv_get_property(mpv, "demuxer-cache-duration", MPV_FORMAT_DOUBLE, &cache);
        char* hwdec = mpv_get_property_string(mpv, "hwdec-current");
        char* codec = mpv_get_property_string(mpv, "video-codec");
        std::printf("position %.2f s, cache %.1f s, hwdec=%s, video=%s\n", pos, cache, hwdec ? hwdec : "-",
                    codec ? codec : "-");
        mpv_free(hwdec);
        mpv_free(codec);
    } else if (exit_code == 0) {
        std::printf("playback did not start\n");
        exit_code = 1;
    }
    mpv_terminate_destroy(mpv);
    if (bridge) {
        bridge->stop();
    }
    return exit_code;
}
