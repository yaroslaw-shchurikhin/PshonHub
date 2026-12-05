#pragma once

#include "media/source.hpp"

#include <memory>
#include <string_view>

namespace ph::sources {

// Трансляции участников комнаты: поток для плеера даёт клиент (соединение с автором), источник
// только переводит элемент очереди «stream:<id>» в запрос к нему. Методы — из рабочих потоков.
class live_hub_t {
public:
    virtual ~live_hub_t() = default;
    virtual result_t<media::playback_request_t> open(std::string_view stream_id, const cancel_token_t& cancel) = 0;
};

class live_source_t final : public media::source_t {
public:
    explicit live_source_t(std::shared_ptr<live_hub_t> hub);

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input, const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;

private:
    std::shared_ptr<live_hub_t> m_hub;
    media::source_info_t m_info;
};

} // namespace ph::sources
