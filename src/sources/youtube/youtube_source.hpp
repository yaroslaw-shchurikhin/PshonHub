#pragma once

#include "media/source.hpp"
#include "tools/ytdlp.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace ph::sources {

// YouTube через yt-dlp. Локатор элемента — каноническая ссылка
// https://www.youtube.com/watch?v=<id>; плейлисты разворачиваются в отдельные элементы.
class youtube_source_t final : public media::source_t {
public:
    explicit youtube_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp);

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<std::vector<media_item_t>> search(std::string_view query, size_t limit,
                                               const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;
    void invalidate(const media_item_t& item) override;

    // Разбор ссылок — открыт для тестов.
    static std::optional<std::string> video_id(std::string_view input);
    static std::optional<std::string> playlist_id(std::string_view input);
    static std::string canonical_url(std::string_view id);

private:
    // Сведения о видео: сначала без входа, с cookies браузера — только если YouTube требует вход.
    result_t<nlohmann::json> fetch_info(const std::string& id, const media::source_context_t& ctx);
    result_t<nlohmann::json> fetch_info_as(const std::string& id, const media::source_context_t& ctx, bool signed_in);
    // Запрос к yt-dlp с тем же правилом входа (плейлисты и каналы).
    result_t<nlohmann::json> dump_with_sign_in_fallback(const std::string& url, std::vector<std::string> args,
                                                        const media::source_context_t& ctx);

    struct cached_t {
        nlohmann::json m_info;
        int64_t m_valid_until_ms = 0;
    };

    media::source_info_t m_info;
    std::shared_ptr<tools::ytdlp_t> m_ytdlp;
    std::mutex m_mutex;
    std::map<std::string, cached_t> m_cache;
};

} // namespace ph::sources
