#include "sources/live/live_source.hpp"

namespace ph::sources {

namespace {

constexpr std::string_view k_prefix = "stream:";

} // namespace

live_source_t::live_source_t(std::shared_ptr<live_hub_t> hub) : m_hub(std::move(hub)) {
    m_info.m_id = "live";
    m_info.m_display_name = "Трансляция участника";
    m_info.m_caps = {media::capability_t::live};
}

bool live_source_t::accepts(std::string_view input) const {
    (void)input;
    return false; // элементы создаёт клиент из списка трансляций, а не из введённой ссылки
}

result_t<std::vector<media_item_t>> live_source_t::resolve_input(std::string_view input,
                                                                 const media::source_context_t& ctx) {
    (void)input;
    (void)ctx;
    return make_error(errc_t::unsupported, "трансляцию добавляют из списка трансляций комнаты");
}

result_t<media::playback_request_t> live_source_t::resolve_playback(const media_item_t& item,
                                                                    const media::playback_preferences_t& prefs,
                                                                    const media::source_context_t& ctx) {
    (void)prefs;
    if (!item.m_locator.starts_with(k_prefix) || item.m_locator.size() == k_prefix.size()) {
        return make_error(errc_t::invalid_argument, "неверный адрес трансляции");
    }
    if (!m_hub) {
        return make_error(errc_t::unsupported, "эта сборка не поддерживает трансляции");
    }
    return m_hub->open(std::string_view(item.m_locator).substr(k_prefix.size()), ctx.m_cancel);
}

} // namespace ph::sources
