#pragma once

#include "media/source.hpp"

namespace ph::sources {

// Прямые ссылки на медиафайлы и манифесты HLS (.m3u8) / DASH (.mpd).
// Воспроизводятся плеером напрямую, без внешних инструментов. Регистрируется
// последним как универсальный обработчик http(s)-ссылок.
class direct_source_t final : public media::source_t {
public:
    direct_source_t();

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;

    enum class kind_t { file, hls, dash };
    static kind_t classify(std::string_view url);
    static std::string title_from_url(std::string_view url);

private:
    media::source_info_t m_info;
};

} // namespace ph::sources
