#pragma once

#include <string_view>

// Имена типов сообщений. Полное описание полей — docs/protocol.md.
namespace ph::protocol::msg {

// клиент -> сервер
inline constexpr std::string_view k_hello = "hello";
inline constexpr std::string_view k_ping = "ping";
inline constexpr std::string_view k_list_rooms = "list_rooms";
inline constexpr std::string_view k_create_room = "create_room";
inline constexpr std::string_view k_join_room = "join_room";
inline constexpr std::string_view k_resume = "resume";
inline constexpr std::string_view k_leave_room = "leave_room";
inline constexpr std::string_view k_set_name = "set_name";
inline constexpr std::string_view k_play = "play";
inline constexpr std::string_view k_pause = "pause";
inline constexpr std::string_view k_seek = "seek";
inline constexpr std::string_view k_set_rate = "set_rate";
inline constexpr std::string_view k_queue_add = "queue_add";
inline constexpr std::string_view k_queue_remove = "queue_remove";
inline constexpr std::string_view k_queue_move = "queue_move";
inline constexpr std::string_view k_queue_play = "queue_play";
inline constexpr std::string_view k_queue_next = "queue_next";
inline constexpr std::string_view k_queue_clear = "queue_clear";
inline constexpr std::string_view k_queue_update = "queue_update";
inline constexpr std::string_view k_queue_shuffle = "queue_shuffle";
inline constexpr std::string_view k_set_repeat = "set_repeat";
inline constexpr std::string_view k_item_ended = "item_ended";
inline constexpr std::string_view k_status = "status";
inline constexpr std::string_view k_update_settings = "update_settings";
inline constexpr std::string_view k_set_permissions = "set_permissions";
inline constexpr std::string_view k_transfer_owner = "transfer_owner";
inline constexpr std::string_view k_kick = "kick";
inline constexpr std::string_view k_claim_owner = "claim_owner";
inline constexpr std::string_view k_companion_code = "companion_code";
inline constexpr std::string_view k_companion_pair = "companion_pair";
inline constexpr std::string_view k_companion_auth = "companion_auth";
inline constexpr std::string_view k_companion_revoke = "companion_revoke";
inline constexpr std::string_view k_reload = "reload"; // и клиент -> сервер, и сервер -> клиент
inline constexpr std::string_view k_stream_start = "stream_start";
inline constexpr std::string_view k_stream_update = "stream_update";
inline constexpr std::string_view k_stream_stop = "stream_stop";
inline constexpr std::string_view k_stream_watch = "stream_watch";
inline constexpr std::string_view k_stream_unwatch = "stream_unwatch";
inline constexpr std::string_view k_stream_signal = "stream_signal"; // в обе стороны
inline constexpr std::string_view k_streamer_add = "streamer_add";
inline constexpr std::string_view k_streamer_remove = "streamer_remove";
inline constexpr std::string_view k_deferred_add = "deferred_add";
inline constexpr std::string_view k_queue_defer = "queue_defer";
inline constexpr std::string_view k_deferred_take = "deferred_take";
inline constexpr std::string_view k_deferred_remove = "deferred_remove";
inline constexpr std::string_view k_deferred_move = "deferred_move";
inline constexpr std::string_view k_deferred_update = "deferred_update";
inline constexpr std::string_view k_deferred_clear = "deferred_clear";
inline constexpr std::string_view k_progress_forget = "progress_forget";

// сервер -> клиент
inline constexpr std::string_view k_welcome = "welcome";
inline constexpr std::string_view k_pong = "pong";
inline constexpr std::string_view k_error = "error";
inline constexpr std::string_view k_ack = "ack";
inline constexpr std::string_view k_room_list = "room_list";
inline constexpr std::string_view k_joined = "joined";
inline constexpr std::string_view k_left = "left";
inline constexpr std::string_view k_playback = "playback";
inline constexpr std::string_view k_queue = "queue";
inline constexpr std::string_view k_members = "members";
inline constexpr std::string_view k_member_status = "member_status";
inline constexpr std::string_view k_settings = "settings";
inline constexpr std::string_view k_kicked = "kicked";
inline constexpr std::string_view k_companion_token = "companion_token";
inline constexpr std::string_view k_streams = "streams";
inline constexpr std::string_view k_stream_started = "stream_started";
inline constexpr std::string_view k_stream_viewer = "stream_viewer";
inline constexpr std::string_view k_stream_session = "stream_session";
inline constexpr std::string_view k_stream_ended = "stream_ended";
inline constexpr std::string_view k_streamers = "streamers";
inline constexpr std::string_view k_deferred = "deferred";
inline constexpr std::string_view k_progress_update = "progress_update";

} // namespace ph::protocol::msg
