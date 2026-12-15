#pragma once

#include "media/chat.hpp"
#include "media/source.hpp"
#include "media/streamer.hpp"
#include "sources/direct/direct_source.hpp"
#include "sources/kick/kick_chat.hpp"
#include "sources/kick/kick_streamer.hpp"
#include "sources/kodik/kodik_source.hpp"
#include "sources/local/local_source.hpp"
#include "sources/twitch/twitch_chat.hpp"
#include "sources/twitch/twitch_source.hpp"
#include "sources/twitch/twitch_streamer.hpp"
#include "sources/web/web_source.hpp"
#include "sources/youtube/youtube_chat.hpp"
#include "sources/youtube/youtube_source.hpp"
#include "sources/youtube/youtube_streamer.hpp"
#include "tools/ytdlp.hpp"

#include <memory>

namespace ph::app {

// Единственное место, где перечислены модули-источники. Порядок важен: сначала
// специализированные, затем «Другие сайты» (yt-dlp для любых страниц), последним —
// обработчик прямых ссылок на медиафайлы.
// http — для запросов источников помимо yt-dlp (отрезки SponsorBlock); nullptr — без них.
inline void register_sources(media::source_registry_t& registry, const std::shared_ptr<tools::ytdlp_t>& ytdlp,
                             net::http_client_t* http = nullptr) {
    registry.add(std::make_unique<sources::youtube_source_t>(ytdlp, http));
    registry.add(std::make_unique<sources::twitch_source_t>(ytdlp));
    auto kodik = std::make_unique<sources::kodik_source_t>(http);
    sources::kodik_source_t* kodik_ptr = kodik.get();
    registry.add(std::move(kodik));
    registry.add(std::make_unique<sources::local_source_t>());
    registry.add(std::make_unique<sources::web_source_t>(ytdlp, kodik_ptr));
    registry.add(std::make_unique<sources::direct_source_t>());
}

// Единственное место, где перечислены провайдеры чата прямых эфиров.
inline void register_chats(media::chat_registry_t& chats) {
    chats.add(std::make_unique<sources::twitch_chat_t>());
    chats.add(std::make_unique<sources::youtube_chat_t>());
    chats.add(std::make_unique<sources::kick_chat_t>());
}

// Единственное место, где перечислены провайдеры списка стримеров комнаты.
inline void register_streamers(media::streamer_registry_t& streamers) {
    streamers.add(std::make_unique<sources::twitch_streamer_t>());
    streamers.add(std::make_unique<sources::youtube_streamer_t>());
    streamers.add(std::make_unique<sources::kick_streamer_t>());
}

} // namespace ph::app
