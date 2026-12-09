// pshonhub-probe — диагностика получения и воспроизведения потока без GUI:
// разрешает ссылку модулем-источником, печатает выбранные потоки и проигрывает
// несколько секунд через libmpv (vo=null), при необходимости через SOCKS5-мост.

#include "app/sources_setup.hpp"
#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "net/http_bridge.hpp"
#include "net/http_client.hpp"
#include "net/net_thread.hpp"
#include "player/mpv_player.hpp"
#include "tools/dependencies.hpp"

#include <mpv/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace ph;

int main(int argc, char** argv) {
    log::add_sink(log::stderr_sink());
    std::string url;
    std::optional<net::socks_proxy_t> proxy;
    int seconds = 8;
    bool seconds_set = false;
    bool chat_mode = false;
    int max_height = 1080;
    std::string auth_browser;
    int seek_back = 0;
    std::vector<std::pair<std::string, std::string>> mpv_options; // --mpv имя=значение
    bool from_end = false; // --seek-back отсчитывает от конца записи, а не от текущей позиции
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--chat") {
            chat_mode = true;
        } else if (arg == "--proxy" && i + 1 < argc) {
            proxy = net::socks_proxy_t::parse(argv[++i]);
            if (!proxy) {
                std::fprintf(stderr, "bad proxy\n");
                return 2;
            }
        } else if (arg == "--seconds" && i + 1 < argc) {
            seconds = std::atoi(argv[++i]);
            seconds_set = true;
        } else if (arg == "--max-height" && i + 1 < argc) {
            max_height = std::atoi(argv[++i]);
        } else if (arg == "--auth-browser" && i + 1 < argc) {
            auth_browser = argv[++i];
        } else if (arg == "--seek-back" && i + 1 < argc) {
            seek_back = std::atoi(argv[++i]);
        } else if (arg == "--mpv" && i + 1 < argc) {
            const std::string_view option = argv[++i];
            const auto eq = option.find('=');
            if (eq == std::string_view::npos) {
                std::fprintf(stderr, "--mpv expects name=value\n");
                return 2;
            }
            mpv_options.emplace_back(option.substr(0, eq), option.substr(eq + 1));
        } else if (arg == "--from-end") {
            from_end = true;
        } else if (arg == "--debug") {
            log::set_min_level(log::level_t::debug);
        } else {
            url = std::string(arg);
        }
    }
    if (url.empty()) {
        std::puts("usage: pshonhub-probe <url> [--chat] [--proxy socks5h://127.0.0.1:2080] [--seconds N] [--max-height H] "
                  "[--auth-browser chrome] [--seek-back N [--from-end]] [--mpv name=value]");
        return 2;
    }
    if (chat_mode && !seconds_set) {
        seconds = 20;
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
        return chat_mode ? 2 : 1;
    }
    std::printf("source: %s\n", source->info().m_id.c_str());
    if (chat_mode) {
        media_item_t item;
        if (auto quick = source->quick_item(url)) {
            item = std::move(*quick);
        } else {
            item.m_source = source->info().m_id;
            item.m_locator = url;
        }
        item.m_is_live = true;

        media::chat_registry_t chats;
        app::register_chats(chats);
        media::chat_provider_t* provider = chats.find(item);
        if (!provider) {
            std::fprintf(stderr, "no chat provider for %s\n", url.c_str());
            return 2;
        }
        std::printf("chat provider: %.*s\n", static_cast<int>(provider->display_name().size()),
                    provider->display_name().data());

        net::net_thread_t net;
        net::http_client_t http(net.io());
        std::atomic<bool> ever_connected{false};
        std::atomic<bool> failed{false};
        std::atomic<bool> ended{false};
        std::atomic<int> msg_count{0};

        media::chat_events_t events;
        events.m_on_state = [&](media::chat_state_t st, std::string text) {
            const char* name = st == media::chat_state_t::connecting ? "connecting"
                             : st == media::chat_state_t::connected  ? "connected"
                             : st == media::chat_state_t::ended      ? "ended"
                                                                     : "failed";
            std::printf("[state] %s%s%s\n", name, text.empty() ? "" : ": ", text.c_str());
            std::fflush(stdout);
            if (st == media::chat_state_t::connected) {
                ever_connected = true;
                failed = false;
            } else if (st == media::chat_state_t::failed) {
                failed = true;
            } else if (st == media::chat_state_t::ended) {
                ended = true;
            }
        };
        events.m_on_messages = [&](std::vector<media::chat_message_t> msgs) {
            for (const auto& m : msgs) {
                ++msg_count;
                std::string badges;
                for (const auto b : m.m_badges) {
                    if (!badges.empty()) {
                        badges += ',';
                    }
                    switch (b) {
                    case media::chat_badge_t::broadcaster: badges += "host"; break;
                    case media::chat_badge_t::moderator: badges += "mod"; break;
                    case media::chat_badge_t::vip: badges += "vip"; break;
                    case media::chat_badge_t::subscriber: badges += "sub"; break;
                    case media::chat_badge_t::member: badges += "member"; break;
                    case media::chat_badge_t::founder: badges += "founder"; break;
                    case media::chat_badge_t::verified: badges += "verified"; break;
                    }
                }
                if (m.m_highlight && !m.m_highlight_label.empty()) {
                    std::printf("[%s] (%s) %s: %s\n", badges.c_str(), m.m_highlight_label.c_str(),
                                m.m_author.c_str(), m.m_text.c_str());
                } else {
                    std::printf("[%s] %s: %s\n", badges.c_str(), m.m_author.c_str(), m.m_text.c_str());
                }
            }
            std::fflush(stdout);
        };
        events.m_on_deleted = [](std::vector<std::string> ids) {
            std::printf("[deleted] %zu message(s)\n", ids.size());
            std::fflush(stdout);
        };
        events.m_on_author_cleared = [](std::string author_id) {
            std::printf("[cleared] author %s\n", author_id.c_str());
            std::fflush(stdout);
        };

        media::chat_context_t chat_ctx{&net.io(), &http, proxy};
        auto session = provider->open(item, chat_ctx, std::move(events));
        if (!session) {
            std::fprintf(stderr, "cannot open chat session\n");
            return 1;
        }
        const int64_t deadline = time::steady_ms() + static_cast<int64_t>(std::max(1, seconds)) * 1000;
        while (time::steady_ms() < deadline && !failed.load() && !ended.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        session->close();
        session.reset();
        net.stop();
        std::printf("chat probe done: connected=%d failed=%d messages=%d\n", ever_connected.load() ? 1 : 0,
                    failed.load() ? 1 : 0, msg_count.load());
        return (ever_connected.load() && !failed.load()) ? 0 : 1;
    }
    media::source_context_t ctx;
    ctx.m_proxy = proxy;
    ctx.m_auth_browser = auth_browser; // вход из браузера, как «Вход из браузера» в настройках приложения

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
    std::printf("  quality: %s, streams: %zu, qualities: %zu, audio tracks: %zu, subtitles: %zu",
                request->m_selected_quality.c_str(), request->m_streams.size(), request->m_qualities.size(),
                request->m_audio_tracks.size(), request->m_subtitles.size());
    if (request->m_http_chunk_size > 0) {
        std::printf(", http_chunk: %lld", static_cast<long long>(request->m_http_chunk_size));
    }
    std::printf("\n");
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
    mpv_set_option_string(mpv, "stream-lavf-o",
                          player::mpv_player_t::build_stream_lavf_options(request->m_http_chunk_size).c_str());
    if (request->m_http_chunk_size > 0) {
        mpv_set_option_string(mpv, "curl-max-request-size", std::to_string(request->m_http_chunk_size).c_str());
    }
    for (const auto& [name, value] : mpv_options) {
        if (mpv_set_option_string(mpv, name.c_str(), value.c_str()) < 0) {
            std::fprintf(stderr, "mpv option %s rejected\n", name.c_str());
        }
    }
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
            double duration = -1;
            mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
            std::printf("first frame after %lld ms, duration %.1f s\n", static_cast<long long>(started_at - t0), duration);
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
        // Окно перемотки (у эфиров — есть ли запись с начала): длительность, какой её видит плеер.
        double duration = -1;
        int seekable = 0;
        mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
        mpv_get_property(mpv, "seekable", MPV_FORMAT_FLAG, &seekable);
        double start_time = 0;
        mpv_get_property(mpv, "demuxer-start-time", MPV_FORMAT_DOUBLE, &start_time);
        std::printf("duration %.1f s, seekable=%d, demuxer-start-time %.2f s\n", duration, seekable, start_time);
        if (seek_back > 0) {
            // Перемотка назад (окно эфира): встал ли плеер туда и пошли ли кадры.
            const double before = from_end ? duration : pos;
            const std::string amount = std::to_string(from_end ? duration - seek_back : -seek_back);
            const char* seek_cmd[] = {"seek", amount.c_str(), from_end ? "absolute" : "relative", nullptr};
            const int64_t seek_t0 = time::steady_ms();
            mpv_command(mpv, seek_cmd);
            bool restarted = false;
            while (time::steady_ms() - seek_t0 < 20'000) {
                mpv_event* ev = mpv_wait_event(mpv, 0.5);
                if (ev->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                    restarted = true;
                    break;
                }
                if (ev->event_id == MPV_EVENT_END_FILE) {
                    break;
                }
            }
            const int64_t settle_until = time::steady_ms() + 3000;
            while (restarted && time::steady_ms() < settle_until) {
                mpv_wait_event(mpv, 0.5);
            }
            double after = 0;
            mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &after);
            mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
            std::printf("seek -%d s: %s in %lld ms, position %.2f -> %.2f (expected ~%.2f), duration %.1f s\n", seek_back,
                        restarted ? "restarted" : "NO RESTART", static_cast<long long>(time::steady_ms() - seek_t0 - (restarted ? 3000 : 0)),
                        before, after, before - seek_back + 3, duration);
        }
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
