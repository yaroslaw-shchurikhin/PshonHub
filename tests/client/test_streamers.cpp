#include "client/room_client.hpp"
#include "client/streamer_service.hpp"
#include "client/transport.hpp"
#include "core/task_queue.hpp"
#include "protocol/codec.hpp"
#include "sources/kick/kick_streamer.hpp"
#include "sources/twitch/twitch_streamer.hpp"
#include "sources/youtube/youtube_streamer.hpp"

#include <doctest/doctest.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace ph;

namespace {

class fake_streamer_provider_t final : public media::streamer_provider_t {
public:
    explicit fake_streamer_provider_t(std::string id = "twitch") : m_id(std::move(id)) {}

    std::string_view id() const override { return m_id; }
    std::string_view display_name() const override { return "Fake"; }
    std::string_view badge_code() const override { return "FK"; }
    uint32_t accent_rgb() const override { return 0xFF9900u; }

    std::optional<media::parsed_channel_t> parse_channel(std::string_view input) const override {
        if (!input.starts_with(m_id + ":")) {
            return std::nullopt;
        }
        const std::string ch(input.substr(m_id.size() + 1));
        return media::parsed_channel_t{m_id, ch, "https://example.org/" + ch, ch};
    }

    bool matches_queue_item(const media::streamer_channel_t& channel, const media::streamer_status_t&,
                            const media_item_t& item) const override {
        return item.m_locator == channel.m_locator;
    }

    void check_batch(std::vector<media::streamer_channel_t> channels, const media::streamer_check_context_t&,
                     cancel_token_t cancel,
                     std::function<void(std::vector<media::streamer_status_t>)> on_done) const override {
        ++m_check_calls;
        m_last_batch = channels;
        m_pending.push_back({std::move(channels), cancel, std::move(on_done)});
    }

    void complete_last(media::streamer_check_state_t state, std::string title = "Live!") const {
        REQUIRE(!m_pending.empty());
        auto req = std::move(m_pending.back());
        m_pending.pop_back();
        if (req.m_cancel.cancelled()) {
            return;
        }
        std::vector<media::streamer_status_t> out;
        for (const auto& ch : req.m_channels) {
            media::streamer_status_t st;
            st.m_streamer_id = ch.m_id;
            st.m_state = state;
            st.m_display_name = ch.m_name;
            if (state == media::streamer_check_state_t::live) {
                st.m_title = title;
                st.m_watch_url = ch.m_locator;
                st.m_viewers = 1234;
            }
            out.push_back(std::move(st));
        }
        req.m_on_done(std::move(out));
    }

    std::string m_id;
    mutable int m_check_calls = 0;
    mutable std::vector<media::streamer_channel_t> m_last_batch;
    struct pending_t {
        std::vector<media::streamer_channel_t> m_channels;
        cancel_token_t m_cancel;
        std::function<void(std::vector<media::streamer_status_t>)> m_on_done;
    };
    mutable std::vector<pending_t> m_pending;
};

class stub_transport_t final : public client::transport_t {
public:
    explicit stub_transport_t(callbacks_t cb) : m_cb(std::move(cb)) {}

    void open() override {
        if (m_cb.m_on_open) {
            m_cb.m_on_open();
        }
    }
    void send(std::string text) override { m_sent.push_back(protocol::json_t::parse(text)); }
    void close() override {}
    bool is_local() const override { return true; }

    callbacks_t m_cb;
    std::vector<protocol::json_t> m_sent;
};

} // namespace

TEST_CASE("streamer channel URL parsing across Twitch, YouTube and Kick") {
    sources::twitch_streamer_t tw;
    sources::youtube_streamer_t yt;
    sources::kick_streamer_t kc;

    // Twitch
    const auto t1 = tw.parse_channel("twitch.tv/Nix");
    REQUIRE(t1);
    CHECK(t1->m_platform == "twitch");
    CHECK(t1->m_channel == "nix");
    CHECK(t1->m_locator == "https://www.twitch.tv/nix");
    CHECK(t1->m_name == "Nix");

    CHECK(tw.parse_channel("https://m.twitch.tv/silvername?ref=1"));
    CHECK_FALSE(tw.parse_channel("https://www.twitch.tv/videos/123456"));
    CHECK_FALSE(tw.parse_channel("https://www.twitch.tv/directory"));
    CHECK_FALSE(tw.parse_channel("https://clips.twitch.tv/SomeClip"));

    // YouTube
    const auto y1 = yt.parse_channel("youtube.com/@kuplinovplay/live");
    REQUIRE(y1);
    CHECK(y1->m_platform == "youtube");
    CHECK(y1->m_channel == "@kuplinovplay");
    CHECK(y1->m_locator == "https://www.youtube.com/@kuplinovplay");
    CHECK(y1->m_name == "kuplinovplay");

    const auto y2 = yt.parse_channel("https://www.youtube.com/channel/UC1234567890abcdef/streams");
    REQUIRE(y2);
    CHECK(y2->m_channel == "channel/UC1234567890abcdef");
    CHECK(y2->m_locator == "https://www.youtube.com/channel/UC1234567890abcdef");

    const auto y3 = yt.parse_channel("https://m.youtube.com/c/SomeCreator");
    REQUIRE(y3);
    CHECK(y3->m_channel == "c/SomeCreator");

    CHECK_FALSE(yt.parse_channel("https://www.youtube.com/watch?v=dQw4w9WgXcQ"));
    CHECK_FALSE(yt.parse_channel("https://youtu.be/dQw4w9WgXcQ"));
    CHECK_FALSE(yt.parse_channel("https://www.youtube.com/shorts/abcdefghijk"));

    // Kick
    const auto k1 = kc.parse_channel("kick.com/xQc?lang=en");
    REQUIRE(k1);
    CHECK(k1->m_platform == "kick");
    CHECK(k1->m_channel == "xqc");
    CHECK(k1->m_locator == "https://kick.com/xqc");
    CHECK(k1->m_name == "xQc");

    CHECK_FALSE(kc.parse_channel("https://kick.com/categories/games"));
    CHECK_FALSE(kc.parse_channel("https://kick.com/xqc/videos/1"));
}

TEST_CASE("Twitch GQL batch response parsing") {
    const std::vector<media::streamer_channel_t> channels = {
        {"1", "twitch", "nix", "https://www.twitch.tv/nix", "Nix"},
        {"2", "twitch", "offline_ch", "https://www.twitch.tv/offline_ch", "offline_ch"},
        {"3", "twitch", "missing", "https://www.twitch.tv/missing", "missing"},
    };
    const std::string body = R"([
        {"data":{"user":{"displayName":"Nix","stream":{"id":"10","title":"Турнир  день 3\nфинал","viewersCount":38400}}}},
        {"data":{"user":{"displayName":"OfflineCh","stream":null}}},
        {"data":{"user":null}}
    ])";

    const auto res = sources::twitch_streamer_t::parse_gql_response(channels, body);
    REQUIRE(res.size() == 3);
    CHECK(res[0].m_state == media::streamer_check_state_t::live);
    CHECK(res[0].m_display_name == "Nix");
    CHECK(res[0].m_title == "Турнир день 3 финал");
    CHECK(res[0].m_viewers == 38400);
    CHECK(res[0].m_watch_url == "https://www.twitch.tv/nix");

    CHECK(res[1].m_state == media::streamer_check_state_t::offline);
    CHECK(res[1].m_display_name == "OfflineCh");

    CHECK(res[2].m_state == media::streamer_check_state_t::offline);

    const auto bad = sources::twitch_streamer_t::parse_gql_response(channels, "not json");
    REQUIRE(bad.size() == 3);
    CHECK(bad[0].m_state == media::streamer_check_state_t::error);
}

TEST_CASE("YouTube /live HTML parsing distinguishes live from upcoming and offline") {
    const media::streamer_channel_t ch{"1", "youtube", "@kuplinovplay", "https://www.youtube.com/@kuplinovplay",
                                       "kuplinovplay"};

    const std::string live_html = R"(
        <html><script>
        var ytInitialPlayerResponse = {
            "playabilityStatus": {"status": "OK"},
            "videoDetails": {"videoId": "abc123DEF45", "title": "Вечерний стрим", "author": "Kuplinov Play", "isLive": true},
            "microformat": {"playerMicroformatRenderer": {"liveBroadcastDetails": {"isLiveNow": true}}}
        };
        var ytInitialData = {"viewCount":{"videoViewCountRenderer":{"originalViewCount":"14200"}}};
        </script></html>
    )";
    const auto live_st = sources::youtube_streamer_t::parse_live_page(ch, live_html);
    CHECK(live_st.m_state == media::streamer_check_state_t::live);
    CHECK(live_st.m_display_name == "Kuplinov Play");
    CHECK(live_st.m_title == "Вечерний стрим");
    CHECK(live_st.m_watch_url == "https://www.youtube.com/watch?v=abc123DEF45");
    CHECK(live_st.m_viewers == 14200);

    sources::youtube_streamer_t yt;
    media_item_t matched_item;
    matched_item.m_locator = "https://youtu.be/abc123DEF45";
    CHECK(yt.matches_queue_item(ch, live_st, matched_item));
    media_item_t other_item;
    other_item.m_locator = "https://www.youtube.com/watch?v=zzzzzzzzzzz";
    CHECK_FALSE(yt.matches_queue_item(ch, live_st, other_item));

    // Запланированная премьера/стрим с isLiveNow: false не считается лайвом.
    const std::string upcoming_html = R"(
        <html><script>
        var ytInitialPlayerResponse = {
            "playabilityStatus": {"status": "OK"},
            "videoDetails": {"videoId": "up123DEF456", "title": "Скоро старт", "author": "Kuplinov", "isLive": true},
            "microformat": {"playerMicroformatRenderer": {"liveBroadcastDetails": {"isLiveNow": false}}}
        };
        </script></html>
    )";
    CHECK(sources::youtube_streamer_t::parse_live_page(ch, upcoming_html).m_state ==
          media::streamer_check_state_t::offline);

    // Страница канала без playerResponse — оффлайн, но реальное имя канала извлекается из ytInitialData / og:title.
    const std::string offline_channel_html = R"(
        <html><script>
        var ytInitialData={"metadata":{"channelMetadataRenderer":{"title":"KorbenDallas Топ Стрелок"}}};
        </script></html>
    )";
    const auto off_meta = sources::youtube_streamer_t::parse_live_page(ch, offline_channel_html);
    CHECK(off_meta.m_state == media::streamer_check_state_t::offline);
    CHECK(off_meta.m_display_name == "KorbenDallas Топ Стрелок");

    const std::string offline_og_html = R"(<html><head><meta property="og:title" content="Channel &amp; Co"></head></html>)";
    const auto off_og = sources::youtube_streamer_t::parse_live_page(ch, offline_og_html);
    CHECK(off_og.m_state == media::streamer_check_state_t::offline);
    CHECK(off_og.m_display_name == "Channel & Co");

    CHECK(sources::youtube_streamer_t::parse_live_page(ch, "<html><body>channel home</body></html>").m_state ==
          media::streamer_check_state_t::offline);
}

TEST_CASE("Kick channel API response parsing") {
    const media::streamer_channel_t ch{"1", "kick", "xqc", "https://kick.com/xqc", "xQc"};

    const std::string live_json =
        R"({"slug":"xqc","user":{"username":"xQc"},"livestream":{"is_live":true,"session_title":"Variety Stream","viewer_count":24500}})";
    const auto live_st = sources::kick_streamer_t::parse_channel_response(ch, live_json);
    CHECK(live_st.m_state == media::streamer_check_state_t::live);
    CHECK(live_st.m_display_name == "xQc");
    CHECK(live_st.m_title == "Variety Stream");
    CHECK(live_st.m_viewers == 24500);
    CHECK(live_st.m_watch_url == "https://kick.com/xqc");

    const std::string off_json = R"({"slug":"xqc","user":{"username":"xQc"},"livestream":null})";
    const auto off_st = sources::kick_streamer_t::parse_channel_response(ch, off_json);
    CHECK(off_st.m_state == media::streamer_check_state_t::offline);
    CHECK(off_st.m_display_name == "xQc");

    CHECK(sources::kick_streamer_t::parse_channel_response(ch, "<html>cf</html>").m_state ==
          media::streamer_check_state_t::error);
}

TEST_CASE("streamer_service_t sync, polling cadence, cancellation and room_client_t integration") {
    task_queue_t queue;
    media::streamer_registry_t reg;
    auto* prov = new fake_streamer_provider_t("twitch");
    reg.add(std::unique_ptr<media::streamer_provider_t>(prov));

    int64_t now_ms = 10'000;
    client::streamer_service_t service(
        reg, queue, [](std::string_view) { return media::streamer_check_context_t{}; }, [&] { return now_ms; });

    const std::vector<protocol::streamer_t> list = {
        {"s1", "twitch", "nix", "https://example.org/nix", "Nix"},
    };
    service.sync(list, true, true);
    CHECK(service.checking());
    REQUIRE(service.status("s1"));
    CHECK(service.status("s1")->m_state == media::streamer_check_state_t::checking);
    CHECK(prov->m_check_calls == 1);

    prov->complete_last(media::streamer_check_state_t::live, "Playoffs");
    queue.drain();
    CHECK_FALSE(service.checking());
    CHECK(service.live_count() == 1);
    CHECK(service.status("s1")->m_title == "Playoffs");

    // Следующая проверка на активном экране — через 60 с; в фоне — через 120 с.
    CHECK(service.next_wakeup_ms(now_ms) == 60'000);
    service.sync(list, false, true);
    CHECK(service.next_wakeup_ms(now_ms) == 120'000);

    now_ms += 60'000;
    service.sync(list, false, true);
    CHECK(prov->m_check_calls == 1); // в фоне ещё рано

    service.sync(list, true, true);
    CHECK(prov->m_check_calls == 2); // открыли вкладку — сразу обновилось
    service.clear();                 // отмена текущего батча
    prov->complete_last(media::streamer_check_state_t::offline);
    queue.drain();
    CHECK_FALSE(service.status("s1"));
    CHECK(service.live_count() == 0);

    // Интеграция с room_client_t: отправка streamer_add/remove и получение msg::k_streamers.
    stub_transport_t* tr = nullptr;
    client::room_client_t room({});
    room.connect(
        "local",
        [&](client::transport_t::callbacks_t cb) {
            auto t = std::make_unique<stub_transport_t>(std::move(cb));
            tr = t.get();
            return t;
        },
        "Аня");
    REQUIRE(tr);
    room.handle_message(protocol::serialize(
        {{"type", "welcome"}, {"protocol", 1}, {"server_time_us", 1000}, {"features", {"streamers"}}}));
    room.handle_message(protocol::serialize({
        {"type", "joined"},
        {"member_id", "m1"},
        {"token", "t1"},
        {"server_time", 1000},
        {"snapshot",
         {
             {"room", "r1"},
             {"settings", protocol::to_json(protocol::room_settings_t{})},
             {"members", protocol::json_t::array()},
             {"queue", protocol::to_json(protocol::queue_t{})},
             {"playback", protocol::to_json(protocol::playback_t{})},
             {"streamers",
              {protocol::to_json(protocol::streamer_t{"s1", "twitch", "nix", "https://www.twitch.tv/nix", "Nix"})}},
         }},
    }));
    REQUIRE(room.streamers().size() == 1);
    CHECK(room.streamers()[0].m_channel == "nix");

    room.streamer_add({"", "kick", "xqc", "https://kick.com/xqc", "xQc"});
    room.streamer_remove("s1");
    REQUIRE(tr->m_sent.size() >= 3);
    CHECK(tr->m_sent[tr->m_sent.size() - 2]["type"] == "streamer_add");
    CHECK(tr->m_sent.back()["type"] == "streamer_remove");
    CHECK(tr->m_sent.back()["id"] == "s1");

    room.handle_message(protocol::serialize({
        {"type", "streamers"},
        {"streamers",
         {protocol::to_json(protocol::streamer_t{"s2", "kick", "xqc", "https://kick.com/xqc", "xQc"})}},
    }));
    REQUIRE(room.streamers().size() == 1);
    CHECK(room.streamers()[0].m_id == "s2");
}
