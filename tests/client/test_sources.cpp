#include "app/sources_setup.hpp"
#include "client/media_service.hpp"
#include "core/paths.hpp"
#include "player/mpv_player.hpp"
#include "protocol/codec.hpp"
#include "sources/direct/direct_source.hpp"
#include "sources/kodik/kodik_source.hpp"
#include "sources/queue_groups.hpp"
#include "sources/twitch/twitch_source.hpp"
#include "sources/web/web_source.hpp"
#include "sources/youtube/youtube_source.hpp"
#include "sources/ytdlp_formats.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

using namespace ph;
using namespace ph::sources;
using nlohmann::json;

TEST_CASE("legacy group keys come from the source locator, never the room-local item id") {
    media_item_t item;
    item.m_id = "i1";
    item.m_source = "youtube";
    item.m_locator = "https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=PL1234567890abc";
    CHECK(legacy_group_id(item) == "yt:PL1234567890abc");
    item.m_locator = "https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=RD1234567890abc";
    CHECK(legacy_group_id(item).empty());
    item.m_source = "kodik";
    item.m_locator = "https://example.org/series/42?episode=3";
    CHECK(legacy_group_id(item) == "https://example.org/series/42");
}

TEST_CASE("youtube link parsing") {
    using yt = youtube_source_t;
    CHECK(yt::video_id("https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=10") == "dQw4w9WgXcQ");
    CHECK(yt::video_id("https://youtu.be/dQw4w9WgXcQ?si=abc") == "dQw4w9WgXcQ");
    CHECK(yt::video_id("https://m.youtube.com/shorts/dQw4w9WgXcQ") == "dQw4w9WgXcQ");
    CHECK(yt::video_id("https://www.youtube.com/live/dQw4w9WgXcQ") == "dQw4w9WgXcQ");
    CHECK(yt::video_id("https://music.youtube.com/watch?v=dQw4w9WgXcQ") == "dQw4w9WgXcQ");
    CHECK(yt::video_id("dQw4w9WgXcQ") == "dQw4w9WgXcQ");
    CHECK_FALSE(yt::video_id("https://example.com/watch?v=dQw4w9WgXcQ"));
    CHECK_FALSE(yt::video_id("https://www.youtube.com/watch?v=short"));
    CHECK(yt::playlist_id("https://www.youtube.com/playlist?list=PL1234567890abc") == "PL1234567890abc");
    CHECK_FALSE(yt::playlist_id("https://www.youtube.com/playlist?list=bad$id"));

    auto tool = std::make_shared<tools::ytdlp_t>([] { return tools::ytdlp_config_t{}; });
    youtube_source_t source(tool);
    media_item_t entry;
    entry.m_locator = "https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=PL1234567890abc";
    const auto copied = source.item_url(entry);
    CHECK(copied == "https://www.youtube.com/watch?v=dQw4w9WgXcQ");
    CHECK(source.quick_item(copied).has_value());
    CHECK_FALSE(source.quick_item(entry.m_locator).has_value());
    CHECK(source.accepts("https://www.youtube.com/@channel"));
    CHECK_FALSE(source.accepts("https://vimeo.com/123"));
}

TEST_CASE("Kodik validates explicit episodes and fits translated metadata into the queue") {
    kodik_source_t source;
    kodik_source_t::player_page_t page;
    const std::string url = "https://example.org/serial/123";
    kodik_source_t::serial_episode_t ep;
    ep.m_season = 2;
    ep.m_number = 3;
    for (int i = 0; i < 100; ++i) {
        ep.m_title += "Серия";
        page.m_translation_title += "Студия";
    }
    page.m_episodes.push_back(ep);
    CHECK_FALSE(source.player_items(page, url, 2, 4, "Сериал"));
    CHECK_FALSE(source.player_items(page, url, 1, 3));
    auto single = source.player_items(page, url, 2, 3, "Сериал");
    REQUIRE(single);
    REQUIRE(single->size() == 1);
    CHECK(single->front().m_locator == url + "?season=2&episode=3");
    CHECK(single->front().m_group_id.empty());
    ep.m_number = 4;
    page.m_episodes.push_back(ep);
    CHECK_FALSE(source.player_items(page, url, 2, 5, "Сериал"));
    auto items = source.player_items(page, url, 2, std::nullopt);
    REQUIRE(items);
    REQUIRE(items->size() == 2);
    for (const auto& item : *items) {
        CHECK_FALSE(item.m_group_title.empty());
        CHECK_FALSE(item.m_author.empty());
        CHECK(protocol::parse_media_item(protocol::to_json(item)));
    }
}

TEST_CASE("twitch link parsing") {
    using tw = twitch_source_t;
    CHECK(tw::canonical_url("https://www.twitch.tv/SomeChannel") == "https://www.twitch.tv/somechannel");
    CHECK(tw::canonical_url("https://twitch.tv/videos/123456789") == "https://www.twitch.tv/videos/123456789");
    CHECK(tw::canonical_url("https://www.twitch.tv/chan/clip/FunnyClipSlug-abc") ==
          "https://clips.twitch.tv/FunnyClipSlug-abc");
    CHECK(tw::canonical_url("https://clips.twitch.tv/SlugHere") == "https://clips.twitch.tv/SlugHere");
    CHECK_FALSE(tw::canonical_url("https://www.twitch.tv/directory"));
    CHECK_FALSE(tw::canonical_url("https://www.youtube.com/watch?v=dQw4w9WgXcQ"));
}

TEST_CASE("twitch stream title comes from description while vod and clip keep title") {
    using tw = twitch_source_t;
    // Прямой эфир: yt-dlp кладёт в title имя канала с датой, а название трансляции — в description.
    const json live = {
        {"extractor", "twitch:stream"},
        {"title", "ESLCS (live) 2026-12-09 05:39"},
        {"description", "  LIVE: Voca VS LAG Gaming\n\tESL Challenger League  "},
        {"uploader", "ESLCS"},
        {"uploader_id", "eslcs"},
        {"is_live", true},
        {"live_status", "is_live"},
        {"thumbnail", "https://static-cdn.jtvnw.net/previews-ttv/live_user_eslcs-{width}x{height}.jpg"},
    };
    const auto live_item = tw::make_item(live, "https://www.twitch.tv/eslcs");
    CHECK(live_item.m_title == "ESLCS — LIVE: Voca VS LAG Gaming ESL Challenger League");
    CHECK(live_item.m_author == "ESLCS");
    CHECK(live_item.m_is_live);
    CHECK(live_item.m_duration == 0);
    CHECK(live_item.m_thumbnail == "https://static-cdn.jtvnw.net/previews-ttv/live_user_eslcs-320x180.jpg");

    // Название уже содержит имя канала (без учёта регистра) — канал не дублируется.
    const json with_channel = {
        {"extractor", "twitch:stream"},
        {"title", "ShroomzTV (live) 2026-12-09 05:39"},
        {"description", "Playing with shroomztv tonight"},
        {"uploader", "ShroomzTV"},
        {"is_live", true},
    };
    CHECK(tw::make_item(with_channel, "https://www.twitch.tv/shroomztv").m_title == "Playing with shroomztv tonight");

    // Повтор (rerun) тоже идёт через twitch:stream, хотя is_live == false.
    const json rerun = {
        {"extractor", "twitch:stream"},
        {"title", "ESLCS (rerun)"},
        {"description", "RERUN: Grand Final"},
        {"uploader", "ESLCS"},
        {"is_live", false},
    };
    CHECK(tw::make_item(rerun, "https://www.twitch.tv/eslcs").m_title == "ESLCS — RERUN: Grand Final");

    // Пустое описание: остаётся резервный заголовок yt-dlp, автор берётся из uploader_id.
    const json empty_desc = {
        {"extractor", "twitch:stream"},
        {"title", "somechannel (live) 2026-12-09 05:39"},
        {"description", nullptr},
        {"uploader_id", "somechannel"},
        {"is_live", true},
    };
    const auto fallback_item = tw::make_item(empty_desc, "https://www.twitch.tv/somechannel");
    CHECK(fallback_item.m_title == "somechannel (live) 2026-12-09 05:39");
    CHECK(fallback_item.m_author == "somechannel");

    // VOD (включая запись ещё идущего эфира) и клип сохраняют собственный title.
    const json vod = {
        {"extractor", "twitch:vod"},
        {"title", "LCK Summer Split - Week 6 Day 1"},
        {"description", "Длинное описание записи"},
        {"uploader", "Riot Games"},
        {"is_live", true},
    };
    CHECK(tw::make_item(vod, "https://www.twitch.tv/videos/123456789").m_title == "LCK Summer Split - Week 6 Day 1");

    const json clip = {
        {"extractor", "twitch:clips"},
        {"title", "A day in the life"},
        {"description", "Описание клипа"},
        {"uploader", "curator"},
    };
    CHECK(tw::make_item(clip, "https://clips.twitch.tv/SlugHere").m_title == "A day in the life");
}

TEST_CASE("direct source") {
    direct_source_t source;
    CHECK(source.accepts("https://example.com/movie.mp4"));
    CHECK_FALSE(source.accepts("ftp://example.com/movie.mp4"));
    CHECK(direct_source_t::classify("https://cdn.example.com/live/index.m3u8?token=1") == direct_source_t::kind_t::hls);
    CHECK(direct_source_t::classify("https://cdn.example.com/a/manifest.mpd") == direct_source_t::kind_t::dash);
    CHECK(direct_source_t::title_from_url("https://example.com/videos/My%20Movie.mkv") == "My Movie.mkv");

    auto items = source.resolve_input("https://example.com/a.mp4", {});
    REQUIRE(items);
    REQUIRE(items->size() == 1);
    CHECK((*items)[0].m_source == "direct");
    auto request = source.resolve_playback((*items)[0], {}, {});
    REQUIRE(request);
    CHECK(request->m_streams.size() == 1);
}

namespace {

json fake_youtube_info() {
    const auto fmt = [](std::string id, std::string vcodec, std::string acodec, int height, double fps, double tbr,
                        std::string proto = "https") {
        json f = {{"format_id", id},      {"url", "https://cdn/" + id + "?expire=1900000000"},
                  {"vcodec", vcodec},     {"acodec", acodec},
                  {"protocol", proto},    {"tbr", tbr},
                  {"http_headers", {{"User-Agent", "UA"}, {"Accept", "*/*"}}}};
        if (height) {
            f["height"] = height;
            f["fps"] = fps;
        }
        return f;
    };
    json info = {{"id", "abc"}, {"title", "Test"}, {"duration", 100}, {"live_status", "not_live"}};
    info["formats"] = json::array({
        fmt("sb0", "none", "none", 0, 0, 0, "mhtml"),
        fmt("18", "avc1.42001E", "mp4a.40.2", 360, 30, 500),
        fmt("137", "avc1.640028", "none", 1080, 30, 4000),
        fmt("248", "vp9", "none", 1080, 30, 3000),
        fmt("399", "av01.0.08M.08", "none", 1080, 30, 2000),
        fmt("299", "avc1.64002a", "none", 1080, 60, 6000),
        fmt("136", "avc1.4d401f", "none", 720, 30, 2000),
        fmt("140", "none", "mp4a.40.2", 0, 0, 128),
        fmt("251", "none", "opus", 0, 0, 160),
    });
    info["formats"][7]["language"] = "en";
    info["formats"][7]["format_note"] = "English original, medium";
    info["formats"][7]["language_preference"] = 10;
    info["formats"][8]["language"] = "en";
    info["formats"][8]["language_preference"] = 10;
    json dub = fmt("251-de", "none", "opus", 0, 0, 170);
    dub["language"] = "de";
    dub["format_note"] = "Deutsch, medium";
    info["formats"].push_back(dub);
    info["subtitles"] = {{"en", json::array({{{"ext", "json3"}, {"url", "https://s/en.json3"}},
                                             {{"ext", "vtt"}, {"url", "https://s/en.vtt"}, {"name", "English"}}})}};
    info["automatic_captions"] = {{"en", json::array({{{"ext", "vtt"}, {"url", "https://s/a.vtt"}}})},
                                  {"fr", json::array({{{"ext", "vtt"}, {"url", "https://s/a.vtt&tlang=fr"}}})}};
    return info;
}

} // namespace

TEST_CASE("format selection prefers hw-friendly codecs and separate streams") {
    media::playback_preferences_t prefs;
    prefs.m_max_height = 1080;
    auto request = build_playback_request(fake_youtube_info(), prefs);
    REQUIRE(request);
    REQUIRE(request->m_streams.size() == 2);
    // 1080p60 выше по fps — выбирается, несмотря на кодек.
    CHECK(request->m_streams[0].m_url.find("/299?") != std::string::npos);
    CHECK(request->m_streams[1].m_kind == media::stream_kind_t::audio);
    CHECK(request->m_selected_quality == "h1080f60");
    CHECK(request->m_user_agent == "UA");
    CHECK(request->m_expires_at_ms == 1'900'000'000'000);
    CHECK(request->m_qualities.size() == 4); // 1080p60, 1080p, 720p, 360p
    CHECK(request->m_audio_tracks.size() == 2);
    CHECK(request->m_selected_audio == "en");

    prefs.m_quality = "h1080";
    request = build_playback_request(fake_youtube_info(), prefs);
    REQUIRE(request);
    CHECK(request->m_streams[0].m_url.find("/248?") != std::string::npos); // VP9 предпочтительнее AV1/H.264

    prefs.m_prefer_av1 = true;
    request = build_playback_request(fake_youtube_info(), prefs);
    CHECK(request->m_streams[0].m_url.find("/399?") != std::string::npos);

    prefs = {};
    prefs.m_max_height = 720;
    prefs.m_audio_track = "de";
    request = build_playback_request(fake_youtube_info(), prefs);
    REQUIRE(request);
    CHECK(request->m_streams[0].m_url.find("/136?") != std::string::npos);
    CHECK(request->m_streams[1].m_url.find("/251-de?") != std::string::npos);

    // Субтитры: vtt предпочтителен, автоперевод отброшен.
    REQUIRE(request->m_subtitles.size() == 2);
    CHECK(request->m_subtitles[0].m_url == "https://s/en.vtt");
    CHECK(request->m_subtitles[1].m_automatic);
}

TEST_CASE("direct audio wins over HLS audio marked as default") {
    // Так yt-dlp описывает одноязычное видео YouTube: HLS-аудио помечено «Default», прямые — нет.
    json info = {{"title", "Видео"}, {"duration", 2554}, {"live_status", "not_live"}};
    const auto audio = [](std::string id, std::string proto, std::string note, double abr) {
        json f = {{"format_id", id}, {"url", "https://cdn/" + id}, {"protocol", proto}, {"vcodec", "none"},
                  {"language", "ru"}, {"format_note", note}};
        if (proto == "https") {
            f["acodec"] = "mp4a.40.2";
            f["abr"] = abr;
            f["language_preference"] = -1;
        } else {
            f["audio_ext"] = "mp4"; // у HLS-аудио yt-dlp не указывает кодек и битрейт
        }
        return f;
    };
    info["formats"] = json::array({
        audio("233", "m3u8_native", "Default, low", 0),
        audio("234", "m3u8_native", "Default, high", 0),
        audio("139", "https", "low", 48.8),
        audio("140", "https", "medium", 129.5),
        {{"format_id", "137"}, {"url", "https://cdn/137"}, {"protocol", "https"}, {"vcodec", "avc1.640028"},
         {"acodec", "none"}, {"height", 1080}, {"fps", 30}, {"tbr", 4000}},
    });
    auto request = build_playback_request(info, {});
    REQUIRE(request);
    REQUIRE(request->m_streams.size() == 2);
    CHECK(request->m_streams[1].m_kind == media::stream_kind_t::audio);
    CHECK(request->m_streams[1].m_url == "https://cdn/140");
}

TEST_CASE("live info yields combined hls stream") {
    json info = {{"title", "Live"}, {"is_live", true}};
    info["formats"] = json::array({
        {{"format_id", "720p60"}, {"url", "https://hls/720.m3u8"}, {"protocol", "m3u8_native"},
         {"vcodec", "avc1"}, {"acodec", "mp4a"}, {"height", 720}, {"fps", 60}},
        {{"format_id", "audio_only"}, {"url", "https://hls/a.m3u8"}, {"protocol", "m3u8_native"},
         {"vcodec", "none"}, {"acodec", "mp4a"}},
    });
    auto request = build_playback_request(info, {});
    REQUIRE(request);
    CHECK(request->m_is_live);
    CHECK_FALSE(request->m_seekable);
    REQUIRE(request->m_streams.size() == 1);
    CHECK(request->m_streams[0].m_url == "https://hls/720.m3u8");
}

TEST_CASE("item metadata from yt-dlp json") {
    json info = {{"title", "Видео"}, {"uploader", "Канал"}, {"duration", 42.5}};
    info["thumbnails"] = json::array({{{"url", "https://i/1.jpg"}, {"width", 120}},
                                      {{"url", "https://i/2.webp"}, {"width", 336}},
                                      {{"url", "https://i/3.jpg"}, {"width", 480}}});
    const auto item = item_from_info(info, "youtube", "loc");
    CHECK(item.m_title == "Видео");
    CHECK(item.m_author == "Канал");
    CHECK(item.m_duration == doctest::Approx(42.5));
    CHECK(item.m_thumbnail == "https://i/2.webp"); // ближайшая к 320 px; WebP поддерживается
}

TEST_CASE("edl url for separate streams") {
    media::playback_request_t request;
    request.m_streams = {{"https://v/1", media::stream_kind_t::video}, {"https://a/2;x", media::stream_kind_t::audio}};
    CHECK(player::mpv_player_t::build_url(request) ==
          "edl://!no_clip;!no_chapters;%11%https://v/1;!new_stream;!no_clip;!no_chapters;%13%https://a/2;x");
    request.m_streams.resize(1);
    CHECK(player::mpv_player_t::build_url(request) == "https://v/1");
}

TEST_CASE("yt-dlp errors are explained, including browser sign-in problems") {
    using tools::explain_ytdlp_error;
    CHECK(explain_ytdlp_error("ERROR: [youtube] x: Sign in to confirm your age. This video may be inappropriate")
              .find("18+") != std::string::npos);
    CHECK(explain_ytdlp_error("ERROR: [Errno 1] Operation not permitted: '/Users/u/Library/Containers/com.apple.Safari/"
                              "Data/Library/Cookies/Cookies.binarycookies'")
              .find("Полный доступ к диску") != std::string::npos);
    CHECK(explain_ytdlp_error("ERROR: could not find chrome cookies database in \"/Users/u/Library\"")
              .find("профиль") != std::string::npos);
    CHECK(explain_ytdlp_error("ERROR: [youtube] x: Sign in to confirm you're not a bot").find("бот") != std::string::npos);
    // Сообщение yt-dlp на Windows, когда Chrome запущен и держит базу cookies.
    const std::string locked = explain_ytdlp_error(
        "ERROR: Could not copy Chrome cookie database. See  https://github.com/yt-dlp/yt-dlp/issues/7271  for more info");
    CHECK(locked.find("закройте") != std::string::npos);
    CHECK(locked.find("Zen") != std::string::npos);
    CHECK(tools::ytdlp_cookies_error("ERROR: Could not copy Chrome cookie database"));
    CHECK(tools::ytdlp_cookies_error("ERROR: [twitch:stream] x: Unable to download JSON metadata: HTTP Error 401: Unauthorized"));
    CHECK_FALSE(tools::ytdlp_cookies_error("ERROR: [twitch:stream] x: The channel is not currently live"));
    CHECK(explain_ytdlp_error("ERROR: [twitch:vod] 1: You must be logged into an account that has access to this "
                              "subscriber-only content")
              .find("подписчикам") != std::string::npos);
    CHECK(explain_ytdlp_error("ERROR: [twitch:vod] 1: Your account does not have access to this subscriber-only content")
              .find("нет подписки") != std::string::npos);

    // Многострочный stderr с предупреждениями: первопричина (403/429/таймаут/EJS/deno) важнее
    // итогового «Requested format is not available».
    const std::string blocked_403 = explain_ytdlp_error(
        "WARNING: [youtube] f_U21TMP6zQ: Unable to download API page: HTTP Error 403: Forbidden\n"
        "WARNING: Only images are available for download. use --list-formats to see them\n"
        "ERROR: [youtube] f_U21TMP6zQ: Requested format is not available. Use --list-formats for a list of available formats\n");
    CHECK(blocked_403.find("HTTP 403") != std::string::npos);
    CHECK(blocked_403.find("VPN") != std::string::npos);
    CHECK(blocked_403.find("качество") == std::string::npos);

    const std::string timeout_then_403 = explain_ytdlp_error(
        "WARNING: [youtube] f_U21TMP6zQ: Unable to download API page: Read timed out. (read timeout=8.0)\n"
        "WARNING: [youtube] f_U21TMP6zQ: Unable to download API page: HTTP Error 403: Forbidden\n"
        "ERROR: [youtube] f_U21TMP6zQ: Requested format is not available.\n");
    CHECK(timeout_then_403.find("HTTP 403") != std::string::npos);

    const std::string rate_429 = explain_ytdlp_error(
        "WARNING: [youtube] x: Unable to download API page: HTTP Error 429: Too Many Requests\n"
        "ERROR: [youtube] x: Requested format is not available.\n");
    CHECK(rate_429.find("HTTP 429") != std::string::npos);

    const std::string api_timeout = explain_ytdlp_error(
        "WARNING: [youtube] x: Unable to download API page: Read timed out. (read timeout=8.0)\n"
        "ERROR: [youtube] x: Requested format is not available.\n");
    CHECK(api_timeout.find("Сетевая ошибка") != std::string::npos);
    CHECK(api_timeout.find("Read timed out") != std::string::npos);
    CHECK(api_timeout.find("Requested format") == std::string::npos);

    const std::string ejs_failed = explain_ytdlp_error(
        "WARNING: [youtube] x: n challenge solving failed: Some formats may be missing. "
        "Ensure you have a supported JavaScript runtime and challenge solver script distribution\n"
        "ERROR: [youtube] x: Requested format is not available.\n");
    CHECK(ejs_failed.find("EJS") != std::string::npos);
    CHECK(ejs_failed.find("JS-задачу") != std::string::npos);
    CHECK(ejs_failed.find("Установите deno") == std::string::npos);

    const std::string no_deno = explain_ytdlp_error(
        "WARNING: [youtube] No supported JavaScript runtime could be found\n"
        "WARNING: [youtube] x: n challenge solving failed: Some formats may be missing\n"
        "ERROR: [youtube] x: Requested format is not available.\n");
    CHECK(no_deno.find("deno") != std::string::npos);

    const std::string bare_no_formats = explain_ytdlp_error(
        "ERROR: [youtube] x: Requested format is not available. Use --list-formats for a list of available formats\n");
    CHECK(bare_no_formats.find("видеопотоков") != std::string::npos);
    CHECK(bare_no_formats.find("Выбранное качество") == std::string::npos);
}

#if !defined(_WIN32)
TEST_CASE("browser sign-in is used only when YouTube requires it") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "pshonhub_fake_ytdlp";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path script = dir / "yt-dlp";
    const fs::path log_file = dir / "calls.txt";
    {
        // Имитация yt-dlp: видео 18+ (id AgeLimited1) без cookies отвечает требованием входа.
        std::ofstream out(script);
        out << "#!/bin/sh\n"
            << "echo \"$*\" >> '" << log_file.string() << "'\n"
            << "case \"$*\" in *IpBlocked01*)\n"
            << "  echo 'WARNING: [youtube] IpBlocked01: Unable to download API page: HTTP Error 403: Forbidden' >&2;\n"
            << "  echo 'ERROR: [youtube] IpBlocked01: Requested format is not available' >&2;\n"
            << "  exit 1;; esac\n"
            << "case \"$*\" in *NoSession01*)\n"
            << "  echo 'ERROR: [youtube] NoSession01: Sign in to confirm your age. This video may be inappropriate' >&2;"
            << " exit 1;; esac\n"
            << "case \"$*\" in *AgeLimited1*) case \"$*\" in *--cookies-from-browser*) ;; *)\n"
            << "  echo 'ERROR: [youtube] AgeLimited1: Sign in to confirm your age. This video may be inappropriate' >&2;"
            << " exit 1;; esac;; esac\n"
            << "echo '{\"id\":\"dQw4w9WgXcQ\",\"title\":\"T\",\"duration\":1}'\n";
    }
    fs::permissions(script, fs::perms::owner_all);
    auto tool = std::make_shared<tools::ytdlp_t>([&] {
        tools::ytdlp_config_t config;
        config.m_executable = script;
        return config;
    });
    youtube_source_t source(tool);
    const auto calls = [&] {
        std::ifstream in(log_file);
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);) {
            lines.push_back(line);
        }
        fs::remove(log_file);
        return lines;
    };
    media::source_context_t ctx;
    ctx.m_auth_browser = "firefox";

    // Обычное видео: вход не нужен — cookies не передаются, даже если браузер выбран.
    REQUIRE(source.resolve_input("https://youtu.be/dQw4w9WgXcQ", ctx));
    auto c = calls();
    REQUIRE(c.size() == 1);
    CHECK(c[0].find("--cookies-from-browser") == std::string::npos);
    CHECK(c[0].find("--no-warnings") == std::string::npos);

    // Отказ YouTube по IP (HTTP 403 в WARNING + Requested format в ERROR) не скрывается за
    // ошибкой качества и не вызывает повтор с cookies браузера.
    auto ip_blocked = source.resolve_input("https://youtu.be/IpBlocked01", ctx);
    REQUIRE_FALSE(ip_blocked);
    CHECK(ip_blocked.error().m_message.find("HTTP 403") != std::string::npos);
    CHECK(calls().size() == 1);

    // Видео 18+: сначала без входа, затем с cookies выбранного браузера.
    REQUIRE(source.resolve_input("https://youtu.be/AgeLimited1", ctx));
    c = calls();
    REQUIRE(c.size() == 2);
    CHECK(c[0].find("--cookies-from-browser") == std::string::npos);
    CHECK(c[1].find("--cookies-from-browser firefox") != std::string::npos);
    // Повторно — из кэша варианта со входом, без запусков yt-dlp.
    (void)source.resolve_playback({.m_source = "youtube", .m_locator = "https://youtu.be/AgeLimited1"}, {}, ctx);
    CHECK(calls().empty());

    // Zen: cookies как у Firefox, из каталога Zen; со входом из другого профиля кэш не общий.
    ctx.m_auth_profile = "/Users/u/Library/Application Support/zen";
    REQUIRE(source.resolve_input("https://youtu.be/AgeLimited1", ctx));
    c = calls();
    REQUIRE_FALSE(c.empty());
    CHECK(c.back().find("--cookies-from-browser firefox:/Users/u/Library/Application Support/zen") != std::string::npos);
    ctx.m_auth_profile.clear();

    // Вход включён, но YouTube его не принял (в браузере нет сессии или её не расшифровать) —
    // не советуем «включить вход», а объясняем, что делать.
    auto rejected = source.resolve_input("https://youtu.be/NoSession01", ctx);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().m_message.find("не принял вход") != std::string::npos);
    CHECK(calls().size() == 2);

    // Без выбранного браузера видео 18+ даёт понятную ошибку.
    ctx.m_auth_browser.clear();
    source.invalidate({.m_source = "youtube", .m_locator = "https://youtu.be/AgeLimited1"});
    auto denied = source.resolve_input("https://youtu.be/AgeLimited1", ctx);
    REQUIRE_FALSE(denied);
    CHECK(denied.error().m_code == errc_t::permission_denied);
    CHECK(denied.error().m_message.find("18+") != std::string::npos);
    CHECK(source.info().m_caps.has(media::capability_t::auth));
    fs::remove_all(dir);
}

TEST_CASE("twitch passes browser cookies upfront and falls back when cookies cannot be read") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "pshonhub_fake_ytdlp_twitch";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path script = dir / "yt-dlp";
    const fs::path log_file = dir / "calls.txt";
    {
        std::ofstream out(script);
        out << "#!/bin/sh\n"
            << "echo \"$*\" >> '" << log_file.string() << "'\n"
            << "case \"$*\" in *--cookies-from-browser\\ chrome*)\n"
            << "  echo 'ERROR: Could not copy Chrome cookie database' >&2; exit 1;; esac\n"
            << "case \"$*\" in *offlinechan*)\n"
            << "  echo 'ERROR: [twitch:stream] offlinechan: The channel is not currently live' >&2; exit 1;; esac\n"
            << "case \"$*\" in */videos/999*) case \"$*\" in *--cookies-from-browser*) ;; *)\n"
            << "  echo 'ERROR: [twitch:vod] 999: You must be logged into an account that has access to this "
               "subscriber-only content. Use --cookies-from-browser' >&2; exit 1;; esac;; esac\n"
            << "echo '{\"extractor\":\"twitch:stream\",\"title\":\"eslcs (live) 2026-12-09 05:39\","
               "\"description\":\"Grand Final\",\"uploader\":\"ESLCS\",\"is_live\":true,"
               "\"formats\":[{\"format_id\":\"1080p60\",\"url\":\"https://hls/1080.m3u8\","
               "\"protocol\":\"m3u8_native\",\"vcodec\":\"avc1\",\"acodec\":\"mp4a\",\"height\":1080,\"fps\":60}]}'\n";
    }
    fs::permissions(script, fs::perms::owner_all);
    auto tool = std::make_shared<tools::ytdlp_t>([&] {
        tools::ytdlp_config_t config;
        config.m_executable = script;
        return config;
    });
    twitch_source_t source(tool);
    CHECK(source.info().m_caps.has(media::capability_t::auth));
    const auto calls = [&] {
        std::ifstream in(log_file);
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);) {
            lines.push_back(line);
        }
        fs::remove(log_file);
        return lines;
    };

    media::source_context_t ctx;
    // Без выбранного браузера cookies не передаются.
    auto anon = source.resolve_input("https://www.twitch.tv/eslcs", ctx);
    REQUIRE(anon);
    CHECK((*anon)[0].m_title == "ESLCS — Grand Final");
    auto c = calls();
    REQUIRE(c.size() == 1);
    CHECK(c[0].find("--cookies-from-browser") == std::string::npos);

    // С выбранным браузером cookies передаются сразу, кэш отделён от анонимного.
    ctx.m_auth_browser = "firefox";
    auto authed = source.resolve_input("https://www.twitch.tv/eslcs", ctx);
    REQUIRE(authed);
    c = calls();
    REQUIRE(c.size() == 1);
    CHECK(c[0].find("--cookies-from-browser firefox") != std::string::npos);

    // Повторный resolve_playback берётся из кэша со входом и сохраняет название трансляции.
    auto playback = source.resolve_playback((*authed)[0], {}, ctx);
    REQUIRE(playback);
    CHECK(playback->m_title == "ESLCS — Grand Final");
    CHECK(calls().empty());

    // Zen: отдельный кэш и передача пути профиля.
    ctx.m_auth_profile = "/Users/u/Library/Application Support/zen";
    REQUIRE(source.resolve_input("https://www.twitch.tv/eslcs", ctx));
    c = calls();
    REQUIRE(c.size() == 1);
    CHECK(c[0].find("--cookies-from-browser firefox:/Users/u/Library/Application Support/zen") != std::string::npos);
    ctx.m_auth_profile.clear();

    // Офлайн-канал с рабочими cookies: второй запрос без cookies не делается.
    auto offline = source.resolve_input("https://www.twitch.tv/offlinechan", ctx);
    REQUIRE_FALSE(offline);
    CHECK(calls().size() == 1);

    // База cookies недоступна (Chrome занят) — публичный эфир всё равно открывается без входа.
    ctx.m_auth_browser = "chrome";
    source.invalidate((*authed)[0]);
    REQUIRE(source.resolve_input("https://www.twitch.tv/eslcs", ctx));
    c = calls();
    REQUIRE(c.size() == 2);
    CHECK(c[0].find("--cookies-from-browser chrome") != std::string::npos);
    CHECK(c[1].find("--cookies-from-browser") == std::string::npos);

    // Запись только для подписчиков при недоступных cookies — возвращаем ошибку чтения cookies.
    auto sub_only = source.resolve_input("https://www.twitch.tv/videos/999", ctx);
    REQUIRE_FALSE(sub_only);
    CHECK(sub_only.error().m_message.find("закройте") != std::string::npos);
    CHECK(calls().size() == 2);

    fs::remove_all(dir);
}
#endif

TEST_CASE("pages of other sites go to yt-dlp, media files go to the direct source") {
    using web = web_source_t;
    CHECK(web::page_url("https://x.com/user/status/2126020382868337085/video/1") ==
          "https://x.com/user/status/2126020382868337085/video/1");
    CHECK(web::page_url("https://vimeo.com/123#t=5") == "https://vimeo.com/123");
    CHECK_FALSE(web::page_url("https://cdn.example.com/movie.MP4?token=1"));
    CHECK_FALSE(web::page_url("https://cdn.example.com/live/index.m3u8"));
    CHECK_FALSE(web::page_url("ftp://example.com/page"));

    auto tool = std::make_shared<tools::ytdlp_t>([] { return tools::ytdlp_config_t{}; });
    media::source_registry_t registry;
    app::register_sources(registry, tool);
    const auto source_of = [&](std::string_view input) {
        const auto* source = registry.match(client::normalize_link(input));
        return source ? source->info().m_id : std::string("none");
    };
    CHECK(source_of("https://x.com/user/status/1/video/1") == "web");
    CHECK(source_of("https://twitter.com/user/status/1") == "web");
    CHECK(source_of("https://example.com/movie.mp4") == "direct");
    CHECK(source_of("https://www.youtube.com/watch?v=dQw4w9WgXcQ") == "youtube");
    CHECK(source_of("https://www.twitch.tv/somechannel") == "twitch");
    CHECK(source_of("https://animego.me/anime/o-moyem-pererozhdenii-v-mech-2-3805") == "kodik");
    CHECK(source_of("https://kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p") == "kodik");
    // Ссылки, скопированные из адресной строки без схемы, в кавычках или с пробелами.
    CHECK(source_of("www.youtube.com/watch?v=dQw4w9WgXcQ&list=RDdQw4w9WgXcQ&start_radio=1") == "youtube");
    CHECK(source_of("youtube.com/watch?v=dQw4w9WgXcQ") == "youtube");
    CHECK(source_of("  <https://youtu.be/dQw4w9WgXcQ?si=x>  ") == "youtube");
    CHECK(source_of("x.com/user/status/1") == "web");
    CHECK(source_of("dQw4w9WgXcQ") == "youtube");
}

TEST_CASE("link normalization keeps paths and ids intact") {
    using client::normalize_link;
    CHECK(normalize_link("youtube.com/watch?v=dQw4w9WgXcQ") == "https://youtube.com/watch?v=dQw4w9WgXcQ");
    CHECK(normalize_link("m.vk.ru/video-1_2") == "https://m.vk.ru/video-1_2");
    CHECK(normalize_link("\"https://a.com/b\"") == "https://a.com/b");
    CHECK(normalize_link("dQw4w9WgXcQ") == "dQw4w9WgXcQ");
    CHECK(normalize_link("/Users/me/Movies/film.mkv") == "/Users/me/Movies/film.mkv");
    CHECK(normalize_link("C:\\Video\\film.mkv") == "C:\\Video\\film.mkv");
    CHECK(normalize_link("просто текст") == "просто текст");
    CHECK(normalize_link("192.168.1.10/video") == "192.168.1.10/video");
}

#if !defined(_WIN32)
TEST_CASE("unreadable browser profile folder is explained as a missing system permission") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "pshonhub_locked_browser";
    fs::create_directories(dir);
    fs::permissions(dir, fs::perms::none);
    std::error_code ec;
    fs::directory_iterator probe(dir, ec);
    const bool really_locked = static_cast<bool>(ec); // под root права не мешают — тогда проверять нечего
    const std::string message = tools::explain_ytdlp_error(
        "ERROR: could not find chrome cookies database in \"" + dir.string() + "\"");
    if (really_locked) {
        CHECK(message.find("Полный доступ к диску") != std::string::npos);
    }
    fs::permissions(dir, fs::perms::owner_all);
    fs::remove_all(dir);
    CHECK(tools::explain_ytdlp_error("ERROR: could not find firefox cookies database in '/nonexistent/Profiles'")
              .find("профиль") != std::string::npos);
}
#endif

TEST_CASE("youtube quick item: instant placeholder for single videos only") {
    auto tool = std::make_shared<tools::ytdlp_t>([] { return tools::ytdlp_config_t{}; });
    youtube_source_t source(tool);
    const auto item = source.quick_item("https://youtu.be/dQw4w9WgXcQ?si=abc");
    REQUIRE(item);
    CHECK(item->m_source == "youtube");
    CHECK(item->m_locator == "https://www.youtube.com/watch?v=dQw4w9WgXcQ");
    CHECK(item->m_thumbnail == "https://i.ytimg.com/vi/dQw4w9WgXcQ/mqdefault.jpg");
    CHECK(item->m_title.empty());
    CHECK_FALSE(source.quick_item("https://www.youtube.com/playlist?list=PL1234567890abc"));
    CHECK_FALSE(source.quick_item("https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=PL1234567890abc"));
    CHECK(source.quick_item("https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=RDdQw4w9WgXcQ&start_radio=1"));
    CHECK_FALSE(source.quick_item("https://www.youtube.com/@channel"));
    // Без HTTP-клиента источник не обещает отрезков SponsorBlock.
    CHECK_FALSE(source.info().m_caps.has(media::capability_t::skip_segments));
}

TEST_CASE("sponsorblock response parsing") {
    const std::string body = R"([
        {"videoID": "other000000", "segments": [{"category": "sponsor", "actionType": "skip", "segment": [1, 50]}]},
        {"videoID": "dQw4w9WgXcQ", "segments": [
            {"category": "selfpromo", "actionType": "skip", "segment": [120.5, 140]},
            {"category": "sponsor", "actionType": "skip", "segment": [10, 40.25]},
            {"category": "sponsor", "actionType": "mute", "segment": [60, 70]},
            {"category": "music_offtopic", "actionType": "skip", "segment": [80, 90]},
            {"category": "interaction", "actionType": "skip", "segment": [200, 200.4]},
            {"category": "sponsor", "actionType": "skip", "segment": ["a", 5]},
            {"category": "sponsor", "actionType": "skip", "segment": [300]}
        ]}
    ])";
    const auto segments = youtube_source_t::parse_sponsorblock(body, "dQw4w9WgXcQ");
    REQUIRE(segments.size() == 2);
    CHECK(segments[0].m_category == "sponsor");
    CHECK(segments[0].m_start == doctest::Approx(10));
    CHECK(segments[0].m_end == doctest::Approx(40.25));
    CHECK(segments[1].m_category == "selfpromo");
    CHECK(youtube_source_t::parse_sponsorblock("not json", "dQw4w9WgXcQ").empty());
    CHECK(youtube_source_t::parse_sponsorblock("{}", "dQw4w9WgXcQ").empty());
}

TEST_CASE("YouTube live with a DVR playlist is seekable within its window") {
    const auto hls = [](std::string_view itag, std::string_view tail) {
        return std::format("https://manifest.googlevideo.com/api/manifest/hls_playlist/expire/1/id/x.5/itag/{}"
                           "/source/yt_live_broadcast/live/1/playlist_duration/3600/manifest_duration/3600{}"
                           "/playlist/index.m3u8",
                           itag, tail);
    };
    media::playback_request_t request;
    request.m_is_live = true;
    request.m_streams = {{hls("270", "/playlist_type/DVR/sig/a"), media::stream_kind_t::video},
                         {hls("233", "/playlist_type/DVR/sig/b"), media::stream_kind_t::audio}};
    youtube_source_t::mark_live_window(request);
    CHECK(request.m_live_seekable);
    CHECK(request.m_live_window == doctest::Approx(3600));

    // Поток без окна перемотки (или запись, а не эфир) — не перематывается как эфир.
    media::playback_request_t partial = request;
    partial.m_live_seekable = false;
    partial.m_streams[1].m_url = hls("233", "/sig/b");
    youtube_source_t::mark_live_window(partial);
    CHECK_FALSE(partial.m_live_seekable);
    media::playback_request_t vod = request;
    vod.m_is_live = false;
    vod.m_live_seekable = false;
    youtube_source_t::mark_live_window(vod);
    CHECK_FALSE(vod.m_live_seekable);
}

TEST_CASE("chapters from yt-dlp info are validated and sorted") {
    const json info = json::parse(R"({
        "duration": 600,
        "chapters": [
            {"start_time": 300, "end_time": 600, "title": "Финал"},
            {"start_time": 0, "end_time": 120, "title": "Вступление"},
            {"start_time": 120, "end_time": 300, "title": "Середина"},
            {"start_time": 700, "end_time": 800, "title": "За концом"},
            {"start_time": 50, "end_time": 40, "title": "Наоборот"},
            "мусор"
        ]
    })");
    const auto chapters = parse_chapters(info, 600);
    REQUIRE(chapters.size() == 3);
    CHECK(chapters[0].m_title == "Вступление");
    CHECK(chapters[2].m_start == doctest::Approx(300));
    // Одна глава — не разметка.
    CHECK(parse_chapters(json::parse(R"({"chapters":[{"start_time":0,"end_time":10,"title":"x"}]})"), 10).empty());
    CHECK(parse_chapters(json::parse(R"({"chapters":"x"})"), 10).empty());
}

TEST_CASE("http_chunk_size is taken for direct streams, clamped, and wired to lavf") {
    const auto make_info = [](json formats) {
        return json{{"title", "Long video"}, {"duration", 360000}, {"live_status", "not_live"}, {"formats", std::move(formats)}};
    };

    // Берётся минимальный положительный размер чанка среди выбранных прямых потоков.
    auto req = build_playback_request(
        make_info(json::array({
            {{"format_id", "244"},
             {"url", "https://cdn/244"},
             {"protocol", "https"},
             {"vcodec", "vp9"},
             {"acodec", "none"},
             {"height", 480},
             {"fps", 30},
             {"tbr", 40},
             {"downloader_options", {{"http_chunk_size", 10485760}}}},
            {{"format_id", "140"},
             {"url", "https://cdn/140"},
             {"protocol", "https"},
             {"vcodec", "none"},
             {"acodec", "mp4a.40.2"},
             {"abr", 128},
             {"downloader_options", {{"http_chunk_size", 4194304}}}},
        })),
        {});
    REQUIRE(req);
    CHECK(req->m_http_chunk_size == 4194304);

    // Ограничение диапазона [64 KiB, 64 MiB] и пропуск неположительных/отсутствующих значений.
    req = build_playback_request(
        make_info(json::array({
            {{"format_id", "244"},
             {"url", "https://cdn/244"},
             {"protocol", "https"},
             {"vcodec", "vp9"},
             {"acodec", "none"},
             {"height", 480},
             {"fps", 30},
             {"tbr", 40},
             {"downloader_options", {{"http_chunk_size", 1024}}}},
            {{"format_id", "140"},
             {"url", "https://cdn/140"},
             {"protocol", "https"},
             {"vcodec", "none"},
             {"acodec", "mp4a.40.2"},
             {"abr", 128},
             {"downloader_options", {{"http_chunk_size", 0}}}},
        })),
        {});
    REQUIRE(req);
    CHECK(req->m_http_chunk_size == 65536);

    req = build_playback_request(
        make_info(json::array({
            {{"format_id", "18"},
             {"url", "https://cdn/18"},
             {"protocol", "http"},
             {"vcodec", "avc1"},
             {"acodec", "mp4a"},
             {"height", 360},
             {"fps", 30},
             {"tbr", 500},
             {"downloader_options", {{"http_chunk_size", 1e12}}}},
        })),
        {});
    REQUIRE(req);
    CHECK(req->m_http_chunk_size == 67108864);

    // Для HLS размер чанка игнорируется.
    req = build_playback_request(
        make_info(json::array({
            {{"format_id", "606"},
             {"url", "https://cdn/606.m3u8"},
             {"protocol", "m3u8_native"},
             {"vcodec", "vp09"},
             {"acodec", "mp4a"},
             {"height", 480},
             {"fps", 30},
             {"tbr", 500},
             {"downloader_options", {{"http_chunk_size", 10485760}}}},
        })),
        {});
    REQUIRE(req);
    CHECK(req->m_http_chunk_size == 0);

    // Опции stream-lavf-o для mpv.
    const std::string base = player::mpv_player_t::build_stream_lavf_options(0);
    CHECK(base.find("request_size=") == std::string::npos);
    CHECK(base.find("reconnect=1") != std::string::npos);
    CHECK(player::mpv_player_t::build_stream_lavf_options(10485760) == base + ",request_size=10485760");
}

TEST_CASE("kodik embed extraction, cipher decoding, translations and episodes") {
    // Извлечение и нормализация iframe-ссылок Kodik (включая удаление translations=false и экранирование JSON).
    const auto norm = kodik_source_t::normalize_embed_url(
        "//kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p?translations=false&amp;min_age=16");
    REQUIRE(norm);
    CHECK(*norm == "https://kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p?min_age=16");

    const auto from_html = kodik_source_t::extract_embed_url(
        R"(<div class="box"><iframe src="\/\/kodik.info\/serial\/59123\/0123456789abcdef0123456789abcdef\/720p?translations=false" allowfullscreen></iframe></div>)");
    REQUIRE(from_html);
    CHECK(*from_html == "https://kodik.info/serial/59123/0123456789abcdef0123456789abcdef/720p");

    // Декодирование шифра Kodik (ROT18 -> Base64): "//cloud2.solodcdn.com/stream/720.mp4:hls:manifest.m3u8"
    // Base64("//cloud2.solodcdn.com/stream/720.mp4:hls:manifest.m3u8") =
    // "Ly9jbG91ZDIuc29sb2RjZG4uY29tL3N0cmVhbS83MjAubXA0OmhsczptYW5pZmVzdC5tM3U4"
    // Обратный сдвиг -18 (+8) даёт входную строку Kodik:
    const std::string b64 = "Ly9jbG91ZDIuc29sb2RjZG4uY29tL3N0cmVhbS83MjAubXA0OmhsczptYW5pZmVzdC5tM3U4";
    std::string encoded;
    for (const char ch : b64) {
        if (ch >= 'A' && ch <= 'Z') {
            encoded.push_back(static_cast<char>('A' + (ch - 'A' + 8) % 26));
        } else if (ch >= 'a' && ch <= 'z') {
            encoded.push_back(static_cast<char>('a' + (ch - 'a' + 8) % 26));
        } else {
            encoded.push_back(ch);
        }
    }
    const auto decoded = kodik_source_t::decode_stream_url(encoded, 18);
    REQUIRE(decoded);
    CHECK(*decoded == "https://cloud2.solodcdn.com/stream/720.mp4:hls:manifest.m3u8");

    const json ftor_json = {
        {"links",
         {
             {"360", json::array({{{"src", "//cloud2.solodcdn.com/stream/360.mp4:hls:manifest.m3u8"}}})},
             {"720", json::array({{{"src", encoded}}})},
         }},
    };
    const auto streams = kodik_source_t::parse_ftor_links(ftor_json, 18);
    REQUIRE(streams);
    REQUIRE(streams->size() == 2);
    CHECK(streams->at(360) == "https://cloud2.solodcdn.com/stream/360.mp4:hls:manifest.m3u8");
    CHECK(streams->at(720) == "https://cloud2.solodcdn.com/stream/720.mp4:hls:manifest.m3u8");

    // Разбор HTML страницы плеера Kodik: параметры подписи, озвучки, превью и главы опенинга/эндинга.
    const std::string player_html = R"HTML(
        <script>
          var urlParams = '{"d":"animego.me","d_sign":"sig_d","pd":"kodikplayer.com","pd_sign":"sig_pd","ref":"https%3A%2F%2Fanimego.me%2F","ref_sign":"sig_ref"}';
          var translationId = 557;
          var translationTitle = "JAM";
          playerSettings.skipButton = parseSkipButton("01:50-03:22,22:25-24:04", "anime");
          var vInfo = {};
          vInfo.type = 'seria';
          vInfo.hash = '8f5ae48e42bf98760ed65f5d0ee3d8c3';
          vInfo.id = '1675444';
          var thumbnails = ["//cloud2.solodcdn.com/thumb001.jpg"];
        </script>
        <div class="movie-translations-box">
          <select>
            <option value="3861" data-id="3861" data-translation-type="voice" data-media-id="1673609" data-media-hash="aeca7c6eb39c7789ef94dec1bf1787a9" data-media-type="seria" data-title="AniLiberty">AniLiberty</option>
            <option value="557" data-id="557" data-translation-type="voice" data-media-id="1675444" data-media-hash="8f5ae48e42bf98760ed65f5d0ee3d8c3" data-media-type="seria" data-title="JAM" selected="selected">JAM</option>
            <option value="999" data-id="999" data-translation-type="subtitles" data-media-id="1675999" data-media-hash="11112222333344445555666677778888" data-media-type="seria" data-title="Crunchyroll">Crunchyroll</option>
          </select>
        </div>
    )HTML";
    const auto page = kodik_source_t::parse_player_page(
        player_html, "https://kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p");
    REQUIRE(page);
    CHECK(page->m_media_type == "seria");
    CHECK(page->m_media_id == "1675444");
    CHECK(page->m_domain == "animego.me");
    CHECK(page->m_d_sign == "sig_d");
    CHECK(page->m_ref == "https://animego.me/");
    CHECK(page->m_thumbnail == "https://cloud2.solodcdn.com/thumb001.jpg");
    REQUIRE(page->m_translations.size() == 3);
    CHECK(page->m_translations[0].m_title == "AniLiberty");
    CHECK(page->m_translations[1].m_selected);
    CHECK(page->m_translations[2].m_subtitles);
    REQUIRE(page->m_chapters.size() == 4);
    CHECK(page->m_chapters[1].m_title == "Опенинг");
    CHECK(page->m_chapters[1].m_start == doctest::Approx(110.0));
    CHECK(page->m_chapters[1].m_end == doctest::Approx(202.0));
    CHECK(page->m_chapters[3].m_title == "Эндинг");

    // Если у серии размечен только опенинг после вступления, следом должна добавляться глава «Серия».
    const auto op_only = kodik_source_t::parse_skip_chapters("01:15-02:45");
    REQUIRE(op_only.size() == 3);
    CHECK(op_only[0].m_title == "Вступление");
    CHECK(op_only[1].m_title == "Опенинг");
    CHECK(op_only[2].m_title == "Серия");

    // Разбор блока плеера AnimeGO: серии и провайдер Kodik среди других плееров.
    const std::string animego_html = R"HTML(
        <div class="player-video-bar__item" data-episode-number="2" data-episode="54406"></div>
        <div class="player-video-bar__item" data-episode-number="1" data-episode="48810"></div>
        <div class="player-video-bar__item" data-episode-number="1" data-episode="48810"></div>
        <span data-player="//aniboom.one/embed/mkPdyWnMOQA?episode=1" data-provider-slug="aniboom"></span>
        <span data-player="//kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p?translations=false&amp;min_age=16" data-provider-slug="kodik"></span>
    )HTML";
    const auto ag = kodik_source_t::parse_animego_player(animego_html);
    CHECK(ag.m_embed_url == "https://kodikplayer.com/seria/1675444/8f5ae48e42bf98760ed65f5d0ee3d8c3/720p?min_age=16");
    REQUIRE(ag.m_episodes.size() == 2);
    CHECK(ag.m_episodes[0].m_number == 1);
    CHECK(ag.m_episodes[0].m_id == "48810");
    CHECK(ag.m_episodes[1].m_number == 2);
    CHECK(ag.m_episodes[1].m_id == "54406");
}
