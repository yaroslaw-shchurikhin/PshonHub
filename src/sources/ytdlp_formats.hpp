#pragma once

#include "core/result.hpp"
#include "media/source.hpp"

#include <nlohmann/json.hpp>

namespace ph::sources {

// Разбор JSON yt-dlp (-J) в запрос воспроизведения: выбор видео- и аудиопотока по
// предпочтениям, списки качеств, аудиодорожек и субтитров. Используется модулями,
// которые получают данные через yt-dlp (YouTube, Twitch), но не содержит
// специфики конкретного сайта.
result_t<media::playback_request_t> build_playback_request(const nlohmann::json& info,
                                                           const media::playback_preferences_t& prefs);

// Метаданные элемента очереди из JSON yt-dlp.
// Главы из сведений yt-dlp (поле chapters): проверенные и отсортированные; меньше двух — пусто.
std::vector<media::chapter_t> parse_chapters(const nlohmann::json& info, double duration);

media_item_t item_from_info(const nlohmann::json& info, std::string source, std::string locator);

// Время истечения ссылки по параметру expire=<unix> (googlevideo и подобные), мс; 0 — нет.
int64_t url_expiry_ms(std::string_view url);

std::string json_string(const nlohmann::json& j, std::string_view key);
double json_number(const nlohmann::json& j, std::string_view key);

} // namespace ph::sources
