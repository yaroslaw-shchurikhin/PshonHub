#pragma once

#include "media/source.hpp"
#include "net/http_client.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ph::sources {

// Плеер Kodik и сайты, которые его встраивают (AnimeGO и др.): извлечение встроенного
// плеера со страницы, список серий, выбор озвучки/субтитров (как аудиодорожек) и качества
// без сторонних утилит — напрямую через HTTP-клиент приложения.
class kodik_source_t final : public media::source_t {
public:
    struct translation_t {
        std::string m_id;
        std::string m_title;
        std::string m_media_type; // "video", "seria", "serial"
        std::string m_media_id;
        std::string m_media_hash;
        bool m_subtitles = false;
        bool m_selected = false;
    };

    struct serial_episode_t {
        int m_season = 1;
        int m_number = 0;
        std::string m_title;
        std::string m_media_id;
        std::string m_media_hash;
    };

    struct player_page_t {
        std::string m_player_url;
        std::string m_host;
        std::string m_media_type;
        std::string m_media_id;
        std::string m_media_hash;
        std::string m_domain;
        std::string m_d_sign;
        std::string m_pd;
        std::string m_pd_sign;
        std::string m_ref;
        std::string m_ref_sign;
        std::string m_translation_id;
        std::string m_translation_title;
        std::string m_thumbnail;
        std::string m_script_path;
        std::vector<translation_t> m_translations;
        std::vector<serial_episode_t> m_episodes;
        std::vector<media::chapter_t> m_chapters;
    };

    struct animego_episode_t {
        int m_number = 0;
        std::string m_id;
    };

    struct animego_player_t {
        std::string m_embed_url;
        std::vector<animego_episode_t> m_episodes;
    };

    explicit kodik_source_t(net::http_client_t* http = nullptr);

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;
    result_t<std::string> resolve_thumbnail(const media_item_t& item, const media::source_context_t& ctx) override;
    void invalidate(const media_item_t& item) override;

    // Попытка найти встроенный плеер Kodik на произвольной веб-странице (вызывается из web_source_t,
    // когда yt-dlp не знает сайт).
    result_t<std::vector<media_item_t>> resolve_page(std::string_view page_url, const media::source_context_t& ctx);

    // --- Чистые функции разбора (доступны модульным тестам без сети) ---
    static bool is_kodik_host(std::string_view host);
    static bool is_known_site_host(std::string_view host);
    static std::optional<std::string> normalize_embed_url(std::string_view raw, std::string_view base_scheme = "https");
    static std::optional<std::string> extract_embed_url(std::string_view html);
    static std::optional<std::string> decode_stream_url(std::string_view encoded, int shift = 18);
    static result_t<player_page_t> parse_player_page(std::string_view html, std::string_view player_url);
    result_t<std::vector<media_item_t>> player_items(const player_page_t& page, const std::string& url,
                                                     std::optional<int> season, std::optional<int> episode,
                                                     std::string_view site_title = {}) const;
    static animego_player_t parse_animego_player(std::string_view html);
    static std::vector<media::chapter_t> parse_skip_chapters(std::string_view spec);
    static result_t<std::map<int, std::string>> parse_ftor_links(const nlohmann::json& response, int shift = 18);

private:
    struct site_page_cache_t {
        std::string m_base_url;
        std::string m_title;
        std::string m_thumbnail;
        std::string m_direct_embed_url; // плеер на самой странице или серия 1 на AnimeGO
        std::vector<animego_episode_t> m_animego_episodes;
        int64_t m_expires_at_ms = 0;
    };

    struct stream_cache_t {
        player_page_t m_page;
        std::map<int, std::string> m_streams; // высота -> HLS/MP4 URL
        int64_t m_expires_at_ms = 0;
    };

    struct thumb_cache_t {
        std::string m_url;
        int64_t m_expires_at_ms = 0;
    };

    result_t<std::string> http_get(const std::string& url, const std::string& referer,
                                   bool ajax, const media::source_context_t& ctx);
    result_t<std::string> http_post_form(const std::string& url, const std::string& referer,
                                         const std::string& origin,
                                         const std::vector<std::pair<std::string, std::string>>& form,
                                         const media::source_context_t& ctx);

    result_t<site_page_cache_t> fetch_site_page(const std::string& base_url, const media::source_context_t& ctx);
    result_t<std::string> resolve_locator_to_embed(const std::string& locator, std::string& out_referer,
                                                   const media::source_context_t& ctx);
    result_t<player_page_t> fetch_player_page(const std::string& embed_url, const std::string& referer,
                                              const media::source_context_t& ctx);
    result_t<std::map<int, std::string>> fetch_streams(const player_page_t& page, const std::string& target_type,
                                                       const std::string& target_id, const std::string& target_hash,
                                                       const media::source_context_t& ctx);
    void refresh_script_cipher(const player_page_t& page, const media::source_context_t& ctx);

    net::http_client_t* m_http = nullptr;
    media::source_info_t m_info;

    std::mutex m_mutex;
    std::map<std::string, site_page_cache_t> m_site_cache;
    std::map<std::string, stream_cache_t> m_stream_cache;
    std::map<std::string, thumb_cache_t> m_episode_thumbs;
    std::string m_preferred_translation_id;
    std::string m_preferred_translation_title;
    std::string m_ftor_path = "/ftor";
    int m_caesar_shift = 18;
};

} // namespace ph::sources
