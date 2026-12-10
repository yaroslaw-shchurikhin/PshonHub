#include "client/chat_service.hpp"
#include "core/task_queue.hpp"
#include "sources/chat_common.hpp"
#include "sources/kick/kick_chat.hpp"
#include "sources/twitch/twitch_chat.hpp"
#include "sources/youtube/youtube_chat.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

using namespace ph;

namespace {

class fake_session_t final : public media::chat_session_t {
public:
    explicit fake_session_t(int* close_count) : m_close_count(close_count) {}
    ~fake_session_t() override { close(); }

    void close() override {
        if (!m_closed) {
            m_closed = true;
            ++(*m_close_count);
        }
    }

private:
    int* m_close_count = nullptr;
    bool m_closed = false;
};

class fake_provider_t final : public media::chat_provider_t {
public:
    std::string_view display_name() const override { return "Fake"; }

    bool supports(const media_item_t& item) const override {
        return item.m_source == "twitch" || item.m_source == "youtube";
    }

    std::unique_ptr<media::chat_session_t> open(const media_item_t& item, const media::chat_context_t&,
                                                 media::chat_events_t events) override {
        ++m_open_count;
        m_last_locator = item.m_locator;
        m_events.push_back(std::move(events));
        return std::make_unique<fake_session_t>(&m_close_count);
    }

    int m_open_count = 0;
    int m_close_count = 0;
    std::string m_last_locator;
    std::vector<media::chat_events_t> m_events;
};

} // namespace

TEST_CASE("twitch chat channel_login and IRC parsing") {
    using tc = sources::twitch_chat_t;
    CHECK(tc::channel_login("https://www.twitch.tv/Monstercat") == std::optional<std::string>("monstercat"));
    CHECK(tc::channel_login("https://twitch.tv/some_user_1") == std::optional<std::string>("some_user_1"));
    CHECK(tc::channel_login("https://m.twitch.tv/TestUser?tt_content=foo") == std::optional<std::string>("testuser"));
    CHECK_FALSE(tc::channel_login("https://www.twitch.tv/videos/123456"));
    CHECK_FALSE(tc::channel_login("https://clips.twitch.tv/FunnyClip"));
    CHECK_FALSE(tc::channel_login("https://www.twitch.tv/some_user/clip/FunnyClip"));
    CHECK_FALSE(tc::channel_login("https://example.com/monstercat"));

    const auto priv = tc::parse_irc_line(
        "@badge-info=;badges=broadcaster/1,subscriber/12,partner/1;bits=100;color=#FF0000;"
        "display-name=Foo\\sBar;id=msg-1;user-id=42 "
        ":foobar!foobar@foobar.tmi.twitch.tv PRIVMSG #monstercat :Hello\\sworld!");
    REQUIRE(priv);
    const auto* msg = std::get_if<sources::twitch_irc_message_t>(&*priv);
    REQUIRE(msg);
    CHECK(msg->m_message.m_id == "msg-1");
    CHECK(msg->m_message.m_author == "Foo Bar");
    CHECK(msg->m_message.m_author_id == "42");
    REQUIRE(msg->m_message.m_color.has_value());
    CHECK(*msg->m_message.m_color == 0xFF0000u);
    CHECK(msg->m_message.m_badges == std::vector<media::chat_badge_t>{
                                        media::chat_badge_t::broadcaster,
                                        media::chat_badge_t::subscriber,
                                        media::chat_badge_t::verified,
                                    });
    CHECK(msg->m_message.m_highlight);
    CHECK(msg->m_message.m_highlight_label == "Bits · 100");
    CHECK(msg->m_message.m_text == "Hello\\sworld!");

    // Длинный текст > 500 байт обрезается без обрыва UTF-8.
    const std::string long_text(700, 'a');
    const auto long_ev = tc::parse_irc_line(":u!u@u.tmi.twitch.tv PRIVMSG #c :" + long_text);
    REQUIRE(long_ev);
    const auto* long_msg = std::get_if<sources::twitch_irc_message_t>(&*long_ev);
    REQUIRE(long_msg);
    CHECK(long_msg->m_message.m_text.size() == sources::k_chat_max_text_bytes);

    const auto ping = tc::parse_irc_line("PING :tmi.twitch.tv");
    REQUIRE(ping);
    REQUIRE(std::holds_alternative<sources::twitch_irc_ping_t>(*ping));
    CHECK(std::get<sources::twitch_irc_ping_t>(*ping).m_payload == "tmi.twitch.tv");

    const auto clr_msg = tc::parse_irc_line("@target-msg-id=msg-1 :tmi.twitch.tv CLEARMSG #c :bad");
    REQUIRE(clr_msg);
    REQUIRE(std::holds_alternative<sources::twitch_irc_deleted_t>(*clr_msg));
    CHECK(std::get<sources::twitch_irc_deleted_t>(*clr_msg).m_id == "msg-1");

    const auto clr_user = tc::parse_irc_line("@target-user-id=42 :tmi.twitch.tv CLEARCHAT #c :foobar");
    REQUIRE(clr_user);
    REQUIRE(std::holds_alternative<sources::twitch_irc_author_cleared_t>(*clr_user));
    CHECK(std::get<sources::twitch_irc_author_cleared_t>(*clr_user).m_author_id == "42");

    const auto roomstate = tc::parse_irc_line("@room-id=99 :tmi.twitch.tv ROOMSTATE #c");
    REQUIRE(roomstate);
    CHECK(std::holds_alternative<sources::twitch_irc_joined_t>(*roomstate));

    CHECK_FALSE(tc::parse_irc_line("@only-tags"));
    CHECK_FALSE(tc::parse_irc_line("INVALID_CMD #c"));
}

TEST_CASE("youtube chat bootstrap and response parsing") {
    using yc = sources::youtube_chat_t;

    const std::string html_submenu = R"HTML(
        <script>ytcfg.set({"INNERTUBE_API_KEY":"TEST_KEY_123","INNERTUBE_CONTEXT_CLIENT_VERSION":"2.20261201.00.00"});</script>
        <script>var ytInitialData = {"contents":{"liveChatRenderer":{
            "header":{"liveChatHeaderRenderer":{"viewSelector":{"sortFilterSubMenuRenderer":{"subMenuItems":[
                {"title":"Топ чата","continuation":{"reloadContinuationData":{"continuation":"TOP_CONT"}}},
                {"title":"Чат","continuation":{"reloadContinuationData":{"continuation":"ALL_CONT"}}}
            ]}}}},
            "continuations":[{"invalidationContinuationData":{"continuation":"FALLBACK_CONT"}}]
        }}};</script>
    )HTML";
    const auto boot = yc::parse_bootstrap(html_submenu);
    REQUIRE(boot);
    CHECK(boot->m_api_key == "TEST_KEY_123");
    CHECK(boot->m_client_version == "2.20261201.00.00");
    CHECK(boot->m_continuation == "ALL_CONT");

    const std::string html_fallback = R"HTML(
        <script>{"INNERTUBE_API_KEY":"KEY2","INNERTUBE_CONTEXT_CLIENT_VERSION":"2.0"}</script>
        <script>window["ytInitialData"] = {"contents":{"liveChatRenderer":{
            "continuations":[{"timedContinuationData":{"continuation":"ONLY_CONT","timeoutMs":3000}}]
        }}};</script>
    )HTML";
    const auto boot_fb = yc::parse_bootstrap(html_fallback);
    REQUIRE(boot_fb);
    CHECK(boot_fb->m_continuation == "ONLY_CONT");

    const std::string html_no_chat = R"HTML(
        <script>{"INNERTUBE_API_KEY":"KEY2","INNERTUBE_CONTEXT_CLIENT_VERSION":"2.0"}</script>
        <script>var ytInitialData = {"contents":{}};</script>
    )HTML";
    CHECK_FALSE(yc::parse_bootstrap(html_no_chat));

    const std::string batch_json = R"JSON({
        "continuationContents": {
            "liveChatContinuation": {
                "actions": [
                    {
                        "addChatItemAction": {
                            "item": {
                                "liveChatTextMessageRenderer": {
                                    "id": "yt-1",
                                    "authorName": {"simpleText": "Streamer"},
                                    "authorExternalChannelId": "UC_1",
                                    "authorBadges": [
                                        {"liveChatAuthorBadgeRenderer": {"icon": {"iconType": "OWNER"}}},
                                        {"liveChatAuthorBadgeRenderer": {"icon": {"iconType": "MODERATOR"}}},
                                        {"liveChatAuthorBadgeRenderer": {"customThumbnail": {"thumbnails": []}}}
                                    ],
                                    "message": {
                                        "runs": [
                                            {"text": "hi "},
                                            {"emoji": {"isCustomEmoji": true, "shortcuts": [":cat:"], "emojiId": "UC/1"}},
                                            {"text": " "},
                                            {"emoji": {"isCustomEmoji": false, "emojiId": "🔥"}}
                                        ]
                                    }
                                }
                            }
                        }
                    },
                    {
                        "addChatItemAction": {
                            "item": {
                                "liveChatPaidMessageRenderer": {
                                    "id": "yt-2",
                                    "authorName": {"simpleText": "Donor"},
                                    "authorExternalChannelId": "UC_2",
                                    "purchaseAmountText": {"simpleText": "100 ₽"},
                                    "message": {"runs": [{"text": "спасибо"}]}
                                }
                            }
                        }
                    },
                    {"markChatItemAsDeletedAction": {"targetItemId": "yt-1"}},
                    {"markChatItemsByAuthorAsDeletedAction": {"externalChannelId": "UC_2"}}
                ],
                "continuations": [
                    {"timedContinuationData": {"continuation": "NEXT_CONT", "timeoutMs": 2500}}
                ]
            }
        }
    })JSON";
    const auto batch = yc::parse_chat_response(batch_json);
    REQUIRE(batch);
    CHECK_FALSE(batch->m_ended);
    CHECK(batch->m_continuation == "NEXT_CONT");
    CHECK(batch->m_timeout_ms == 2500);
    REQUIRE(batch->m_messages.size() == 2);
    CHECK(batch->m_messages[0].m_id == "yt-1");
    CHECK(batch->m_messages[0].m_text == "hi :cat: 🔥");
    CHECK(batch->m_messages[0].m_badges == std::vector<media::chat_badge_t>{
                                               media::chat_badge_t::broadcaster,
                                               media::chat_badge_t::moderator,
                                               media::chat_badge_t::member,
                                           });
    CHECK(batch->m_messages[1].m_highlight);
    CHECK(batch->m_messages[1].m_highlight_label == "Super Chat · 100 ₽");
    CHECK(batch->m_deleted == std::vector<std::string>{"yt-1"});
    CHECK(batch->m_cleared_authors == std::vector<std::string>{"UC_2"});

    const std::string ended_json = R"JSON({"continuationContents":{"liveChatContinuation":{"actions":[]}}})JSON";
    const auto ended = yc::parse_chat_response(ended_json);
    REQUIRE(ended);
    CHECK(ended->m_ended);
}

TEST_CASE("kick chat slug, channel info, realtime auth and events") {
    using kc = sources::kick_chat_t;

    CHECK(kc::channel_slug("https://kick.com/xQc") == std::optional<std::string>("xqc"));
    CHECK(kc::channel_slug("http://kick.com/xQc") == std::optional<std::string>("xqc"));
    CHECK(kc::channel_slug("https://www.kick.com/test_user-1/") == std::optional<std::string>("test_user-1"));
    CHECK_FALSE(kc::channel_slug("https://kick.com/categories"));
    CHECK_FALSE(kc::channel_slug("https://kick.com/xqc/videos/123"));
    CHECK_FALSE(kc::channel_slug("https://twitch.tv/xqc"));

    CHECK(kc::parse_chatroom_id(R"({"id":1,"chatroom":{"id":778899}})") == std::optional<int64_t>(778899));
    CHECK_FALSE(kc::parse_chatroom_id(R"({"id":1})"));

    const auto ch_distinct = kc::parse_channel_info(R"({"id":3150403,"chatroom":{"id":3142359}})");
    REQUIRE(ch_distinct);
    CHECK(ch_distinct->m_channel_id == 3150403);
    CHECK(ch_distinct->m_chatroom_id == 3142359);

    const auto ch_fallback = kc::parse_channel_info(R"({"chatroom":{"id":778899,"channel_id":665544}})");
    REQUIRE(ch_fallback);
    CHECK(ch_fallback->m_channel_id == 665544);
    CHECK(ch_fallback->m_chatroom_id == 778899);

    CHECK_FALSE(kc::parse_channel_info(R"({"id":1})"));
    CHECK_FALSE(kc::parse_channel_info(R"({"chatroom":{"id":778899}})"));
    CHECK_FALSE(kc::parse_channel_info("{broken json"));

    const auto conn_centrifugo = kc::parse_realtime_connection(
        R"JSON({"data":{"connections":[{"credentials":{"url":"wss://ws-us2.pusher.com/app/abc"},"provider":"pusher"},{"credentials":{"url":"wss://realtime.us-west-2.platform.kick.com/connection/websocket"},"provider":"centrifugo"}],"mode":"websocket"},"message":"success"})JSON");
    REQUIRE(conn_centrifugo);
    CHECK(conn_centrifugo->m_transport == sources::kick_transport_t::centrifugo);
    CHECK(conn_centrifugo->m_ws_url == "wss://realtime.us-west-2.platform.kick.com/connection/websocket");

    const auto conn_pusher = kc::parse_realtime_connection(
        R"JSON({"data":{"connections":[{"credentials":{"url":"wss://ws-us2.pusher.com/app/abc"},"provider":"pusher"}]}})JSON");
    REQUIRE(conn_pusher);
    CHECK(conn_pusher->m_transport == sources::kick_transport_t::pusher);
    CHECK(conn_pusher->m_ws_url == "wss://ws-us2.pusher.com/app/abc");

    CHECK_FALSE(kc::parse_realtime_connection(
        R"JSON({"data":{"connections":[{"credentials":{"url":"ws://realtime.kick.com/ws"},"provider":"centrifugo"}]}})JSON"));
    CHECK_FALSE(kc::parse_realtime_connection(R"JSON({"data":{"connections":[]}})JSON"));

    CHECK(kc::parse_realtime_token(R"JSON({"data":{"token":"jwt.tok.123"},"message":"success"})JSON") ==
          std::optional<std::string>("jwt.tok.123"));
    CHECK_FALSE(kc::parse_realtime_token(R"JSON({"data":{"token":""}})JSON"));
    CHECK_FALSE(kc::parse_realtime_token(R"JSON({"data":{}})JSON"));

    // Centrifugo: одиночные кадры и NDJSON-пакеты.
    CHECK_FALSE(kc::parse_centrifugo_frame("{broken json"));
    const auto cf_frames = kc::parse_centrifugo_frames(
        "{}\n"
        R"({"id":1,"connect":{"client":"c1","expires":true,"ttl":2699,"ping":25,"pong":true}})"
        "\n"
        R"({"id":2,"subscribe":{}})"
        "\n"
        R"({"id":3,"refresh":{"expires":true,"ttl":1800}})"
        "\n"
        R"JSON({"push":{"channel":"chatrooms.3142359.v2","pub":{"data":{"event":"App\\Events\\ChatMessageEvent","data":"{\"id\":\"c1\",\"type\":\"reply\",\"content\":\"ok [emote:321:KEKW]\",\"sender\":{\"id\":77,\"username\":\"Replier\",\"identity\":{\"color\":\"#FF4117\",\"badges\":[{\"type\":\"broadcaster\"},{\"type\":\"vip\"}]}}}"}}}})JSON"
        "\n"
        R"JSON({"push":{"channel":"chatrooms.3142359.v2","pub":{"data":{"event":"App\\Events\\MessageDeletedEvent","data":"{\"message\":{\"id\":\"c1\"}}"}}}})JSON"
        "\n"
        R"JSON({"push":{"channel":"chatrooms.3142359.v2","pub":{"data":{"event":"App\\Events\\UserBannedEvent","data":"{\"user\":{\"id\":77}}"}}}})JSON"
        "\n"
        R"({"push":{"disconnect":{"code":3000,"reason":"shutdown","reconnect":false}}})"
        "\n"
        R"({"push":{"disconnect":{"code":3501,"reason":"slow","reconnect":true}}})"
        "\n"
        R"({"id":4,"error":{"code":109,"message":"token expired","temporary":false}})"
        "\n"
        R"({"id":5,"error":{"code":100,"message":"internal","temporary":true}})");
    REQUIRE(cf_frames.size() == 11);
    CHECK(std::holds_alternative<sources::kick_ping_t>(cf_frames[0]));
    REQUIRE(std::holds_alternative<sources::kick_connected_t>(cf_frames[1]));
    CHECK(std::get<sources::kick_connected_t>(cf_frames[1]).m_ttl_s == 2699);
    CHECK(std::holds_alternative<sources::kick_subscribed_t>(cf_frames[2]));
    REQUIRE(std::holds_alternative<sources::kick_refreshed_t>(cf_frames[3]));
    CHECK(std::get<sources::kick_refreshed_t>(cf_frames[3]).m_ttl_s == 1800);

    const auto* cf_msg = std::get_if<sources::kick_message_t>(&cf_frames[4]);
    REQUIRE(cf_msg);
    CHECK(cf_msg->m_message.m_id == "c1");
    CHECK(cf_msg->m_message.m_author == "Replier");
    CHECK(cf_msg->m_message.m_author_id == "77");
    REQUIRE(cf_msg->m_message.m_color.has_value());
    CHECK(*cf_msg->m_message.m_color == 0xFF4117u);
    CHECK(cf_msg->m_message.m_badges == std::vector<media::chat_badge_t>{
                                            media::chat_badge_t::broadcaster,
                                            media::chat_badge_t::vip,
                                        });
    CHECK(cf_msg->m_message.m_text == "ok KEKW");

    REQUIRE(std::holds_alternative<sources::kick_deleted_t>(cf_frames[5]));
    CHECK(std::get<sources::kick_deleted_t>(cf_frames[5]).m_id == "c1");
    REQUIRE(std::holds_alternative<sources::kick_author_cleared_t>(cf_frames[6]));
    CHECK(std::get<sources::kick_author_cleared_t>(cf_frames[6]).m_author_id == "77");

    REQUIRE(std::holds_alternative<sources::kick_disconnect_t>(cf_frames[7]));
    CHECK(std::get<sources::kick_disconnect_t>(cf_frames[7]).m_code == 3000);
    CHECK_FALSE(std::get<sources::kick_disconnect_t>(cf_frames[7]).m_reconnect);

    REQUIRE(std::holds_alternative<sources::kick_disconnect_t>(cf_frames[8]));
    CHECK(std::get<sources::kick_disconnect_t>(cf_frames[8]).m_code == 3501);
    CHECK(std::get<sources::kick_disconnect_t>(cf_frames[8]).m_reconnect);

    REQUIRE(std::holds_alternative<sources::kick_error_t>(cf_frames[9]));
    CHECK(std::get<sources::kick_error_t>(cf_frames[9]).m_code == 109);
    CHECK_FALSE(std::get<sources::kick_error_t>(cf_frames[9]).m_temporary);

    REQUIRE(std::holds_alternative<sources::kick_error_t>(cf_frames[10]));
    CHECK(std::get<sources::kick_error_t>(cf_frames[10]).m_code == 100);
    CHECK(std::get<sources::kick_error_t>(cf_frames[10]).m_temporary);

    // Запасной разбор Pusher.
    const auto msg_ev = kc::parse_pusher_event(
        R"JSON({"event":"App\\Events\\ChatMessageEvent","data":"{\"id\":\"k1\",\"content\":\"lol [emote:37226:KEKW]\",\"sender\":{\"id\":55,\"username\":\"KickUser\",\"identity\":{\"color\":\"#00FF88\",\"badges\":[{\"type\":\"moderator\"},{\"type\":\"og\"}]}}}"})JSON");
    REQUIRE(msg_ev);
    const auto* km = std::get_if<sources::kick_message_t>(&*msg_ev);
    REQUIRE(km);
    CHECK(km->m_message.m_id == "k1");
    CHECK(km->m_message.m_author == "KickUser");
    CHECK(km->m_message.m_author_id == "55");
    REQUIRE(km->m_message.m_color.has_value());
    CHECK(*km->m_message.m_color == 0x00FF88u);
    CHECK(km->m_message.m_badges == std::vector<media::chat_badge_t>{
                                        media::chat_badge_t::moderator,
                                        media::chat_badge_t::founder,
                                    });
    CHECK(km->m_message.m_text == "lol KEKW");

    const auto del_ev = kc::parse_pusher_event(
        R"JSON({"event":"App\\Events\\MessageDeletedEvent","data":"{\"message\":{\"id\":\"k1\"}}"})JSON");
    REQUIRE(del_ev);
    REQUIRE(std::holds_alternative<sources::kick_deleted_t>(*del_ev));
    CHECK(std::get<sources::kick_deleted_t>(*del_ev).m_id == "k1");

    const auto ban_ev = kc::parse_pusher_event(
        R"JSON({"event":"App\\Events\\UserBannedEvent","data":"{\"user\":{\"id\":55}}"})JSON");
    REQUIRE(ban_ev);
    REQUIRE(std::holds_alternative<sources::kick_author_cleared_t>(*ban_ev));
    CHECK(std::get<sources::kick_author_cleared_t>(*ban_ev).m_author_id == "55");

    const auto ping = kc::parse_pusher_event(R"({"event":"pusher:ping","data":"{}"})");
    REQUIRE(ping);
    CHECK(std::holds_alternative<sources::kick_ping_t>(*ping));

    const auto sub = kc::parse_pusher_event(R"({"event":"pusher_internal:subscription_succeeded","data":"{}"})");
    REQUIRE(sub);
    CHECK(std::holds_alternative<sources::kick_subscribed_t>(*sub));

    const auto err = kc::parse_pusher_event(
        R"({"event":"pusher:error","data":{"code":4001,"message":"App key not in this cluster"}})");
    REQUIRE(err);
    const auto* ke = std::get_if<sources::kick_error_t>(&*err);
    REQUIRE(ke);
    CHECK(ke->m_code == 4001);
    CHECK(ke->m_message == "App key not in this cluster");

    CHECK_FALSE(kc::parse_pusher_event("{broken json"));
}

TEST_CASE("chat_service lifecycle, delay, limits, deletions and stale events") {
    media::chat_registry_t reg;
    auto provider_ptr = std::make_unique<fake_provider_t>();
    fake_provider_t* fake = provider_ptr.get();
    reg.add(std::move(provider_ptr));

    task_queue_t queue;
    int64_t now_ms = 1000;
    client::chat_service_t svc(
        reg, queue, [](const media_item_t&) { return media::chat_context_t{}; }, [&now_ms] { return now_ms; });

    media_item_t live_item{"1", "twitch", "https://www.twitch.tv/ch1", "Stream", "", "", 0, true, ""};
    media_item_t vod_item{"2", "twitch", "https://www.twitch.tv/ch1", "VOD", "", "", 600, false, ""};
    CHECK(svc.supports(live_item, true));
    CHECK_FALSE(svc.supports(vod_item, false));

    // Открытие только один раз на один и тот же элемент.
    svc.follow(&live_item, true, true);
    svc.follow(&live_item, true, true);
    CHECK(svc.active());
    CHECK(fake->m_open_count == 1);
    CHECK(svc.state() == client::chat_view_state_t::connecting);

    // live -> false для того же элемента не закрывает чат.
    svc.follow(&live_item, false, true);
    CHECK(svc.active());
    CHECK(fake->m_close_count == 0);

    // Задержка и next_wakeup_ms.
    svc.set_delay_ms(5000);
    fake->m_events[0].m_on_state(media::chat_state_t::connected, {});
    fake->m_events[0].m_on_messages({
        {"m1", "Alice", "u1", std::nullopt, {}, "hello", false, ""},
        {"m2", "Bob", "u2", std::nullopt, {}, "world", false, ""},
    });
    queue.drain();
    CHECK(svc.state() == client::chat_view_state_t::connected);
    CHECK(svc.visible_count(now_ms) == 0);
    CHECK(svc.next_wakeup_ms(now_ms) == 5000);
    now_ms += 4999;
    CHECK(svc.visible_count(now_ms) == 0);
    CHECK(svc.next_wakeup_ms(now_ms) == 1);
    now_ms += 1;
    CHECK(svc.visible_count(now_ms) == 2);
    CHECK(svc.next_wakeup_ms(now_ms) == std::numeric_limits<int64_t>::max());

    // Удаление по id и по автору.
    fake->m_events[0].m_on_deleted({"m1"});
    fake->m_events[0].m_on_author_cleared("u2");
    queue.drain();
    REQUIRE(svc.entries().size() == 2);
    CHECK(svc.entries()[0].m_deleted);
    CHECK(svc.entries()[1].m_deleted);

    // Устаревшее поколение после смены элемента отбрасывается.
    media_item_t next_item{"3", "youtube", "https://www.youtube.com/watch?v=abcdefghijk", "Next", "", "", 0, true, ""};
    svc.follow(&next_item, true, true);
    CHECK(fake->m_open_count == 2);
    CHECK(fake->m_close_count == 1);
    CHECK(svc.entries().empty());
    fake->m_events[0].m_on_messages({{"old", "Old", "u0", std::nullopt, {}, "stale", false, ""}});
    queue.drain();
    CHECK(svc.entries().empty());

    // Лимит 1000 записей.
    std::vector<media::chat_message_t> many;
    many.reserve(1200);
    for (int i = 0; i < 1200; ++i) {
        many.push_back({std::to_string(i), "User", "u", std::nullopt, {}, "msg", false, ""});
    }
    fake->m_events[1].m_on_messages(std::move(many));
    queue.drain();
    CHECK(svc.entries().size() == 1000);
    CHECK(svc.entries().front().m_message.m_id == "200");
    CHECK(svc.entries().back().m_message.m_id == "1199");

    // Закрытие при отключении в настройках и при nullptr.
    svc.follow(&next_item, true, false);
    CHECK_FALSE(svc.active());
    CHECK(fake->m_close_count == 2);

    svc.follow(&next_item, true, true);
    CHECK(fake->m_open_count == 3);
    svc.follow(nullptr, false, true);
    CHECK_FALSE(svc.active());
    CHECK(fake->m_close_count == 3);

    // Тестовая лента.
    svc.set_test_feed({{{"t1", "Tester", "tu", 0x00FF00, {media::chat_badge_t::broadcaster}, "hi", false, ""}}},
                      client::chat_view_state_t::connected, "Twitch");
    CHECK(svc.active());
    CHECK(svc.provider_name() == "Twitch");
    REQUIRE(svc.entries().size() == 1);
    svc.set_test_feed(std::nullopt, client::chat_view_state_t::off);
    CHECK_FALSE(svc.active());
}
