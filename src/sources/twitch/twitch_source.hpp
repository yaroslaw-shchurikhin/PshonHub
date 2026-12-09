#pragma once

#include "media/source.hpp"
#include "tools/ytdlp.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace ph::sources {

// Twitch через yt-dlp: прямые эфиры каналов, записи (VOD) и клипы.
// В отличие от YouTube, эфир не перематывается и синхронизируется по-другому
// (см. docs/sync.md), а поиск недоступен без авторизованного API Twitch.
class twitch_source_t final : public media::source_t {
public:
    explicit twitch_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp);

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;
    void invalidate(const media_item_t& item) override;

    // Каноническая ссылка или nullopt, если строка не похожа на Twitch.
    static std::optional<std::string> canonical_url(std::string_view input);
    // Элемент очереди из JSON yt-dlp — открыт для тестов.
    static media_item_t make_item(const nlohmann::json& info, const std::string& url);

private:
    result_t<nlohmann::json> fetch(const std::string& url, const media::source_context_t& ctx);

    media::source_info_t m_info;
    std::shared_ptr<tools::ytdlp_t> m_ytdlp;
    std::mutex m_mutex;
    std::map<std::string, std::pair<nlohmann::json, int64_t>> m_cache;
};

} // namespace ph::sources
