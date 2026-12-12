#pragma once

#include "media/source.hpp"
#include "tools/ytdlp.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace ph::sources {

class kodik_source_t;

// Прочие сайты через yt-dlp (X/Twitter, Vimeo, VK, Reddit и ещё сотни): страница с видео
// превращается в поток. Принимает любые http(s)-ссылки, кроме ссылок на медиафайлы
// (их обрабатывает источник прямых ссылок), поэтому регистрируется после специализированных.
// Если yt-dlp не поддерживает сайт, дополнительно проверяет страницу на встроенный плеер Kodik.
class web_source_t final : public media::source_t {
public:
    explicit web_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp, kodik_source_t* kodik = nullptr);

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;
    void invalidate(const media_item_t& item) override;

    // Ссылка без фрагмента или nullopt, если это не страница (не http(s) или медиафайл).
    static std::optional<std::string> page_url(std::string_view input);

private:
    result_t<nlohmann::json> fetch(const std::string& url, const media::source_context_t& ctx);

    media::source_info_t m_info;
    std::shared_ptr<tools::ytdlp_t> m_ytdlp;
    kodik_source_t* m_kodik = nullptr;
    std::mutex m_mutex;
    std::map<std::string, std::pair<nlohmann::json, int64_t>> m_cache;
};

} // namespace ph::sources
