#pragma once

#include "media/source.hpp"
#include "net/http_client.hpp"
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
    // http — для отрезков SponsorBlock (nullptr — без них).
    explicit youtube_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp, net::http_client_t* http = nullptr);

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
    // Рекламные вставки и прочее из SponsorBlock. Запрос по 4 первым символам SHA-256 от id видео:
    // сервис не узнаёт, какое именно видео смотрят.
    result_t<std::vector<media::skip_segment_t>> skip_segments(const media_item_t& item,
                                                               const media::source_context_t& ctx) override;
    // Разбор ответа SponsorBlock — открыт для тестов.
    static std::vector<media::skip_segment_t> parse_sponsorblock(std::string_view body, std::string_view video_id);
    std::string item_url(const media_item_t& item) const override;
    std::optional<media_item_t> quick_item(std::string_view input) const override;

    // Разбор ссылок — открыт для тестов.
    static std::optional<std::string> video_id(std::string_view input);
    static std::optional<std::string> playlist_id(std::string_view input);
    static std::string canonical_url(std::string_view id);
    // Эфир с окном перемотки: все потоки — HLS с playlist_type/DVR в адресе; длина окна — из
    // playlist_duration (ADR 0031). Открыт для тестов.
    static void mark_live_window(media::playback_request_t& request);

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
    net::http_client_t* m_http = nullptr;
    struct cached_segments_t {
        std::vector<media::skip_segment_t> m_segments;
        int64_t m_valid_until_ms = 0;
    };
    std::map<std::string, cached_segments_t> m_segments_cache;
};

} // namespace ph::sources
