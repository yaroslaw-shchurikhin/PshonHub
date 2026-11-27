#pragma once

#include "media/source.hpp"
#include "sources/direct/direct_source.hpp"
#include "sources/local/local_source.hpp"
#include "sources/twitch/twitch_source.hpp"
#include "sources/web/web_source.hpp"
#include "sources/youtube/youtube_source.hpp"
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
    registry.add(std::make_unique<sources::local_source_t>());
    registry.add(std::make_unique<sources::web_source_t>(ytdlp));
    registry.add(std::make_unique<sources::direct_source_t>());
}

} // namespace ph::app
