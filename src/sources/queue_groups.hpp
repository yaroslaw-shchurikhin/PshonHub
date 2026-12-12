#pragma once

#include "core/media_item.hpp"
#include "core/strings.hpp"

#include <span>

namespace ph::sources {

// Серверы без поддержки групп сохраняют только канонические локаторы.
inline std::string legacy_group_id(const media_item_t& item) {
    const auto url = str::parse_url(item.m_locator);
    if (!url) {
        return {};
    }
    if (item.m_source == "youtube") {
        if (const auto list = str::query_param(url->m_target, "list");
            list && !list->empty() && !list->starts_with("RD") && !list->starts_with("LM")) {
            return "yt:" + *list;
        }
    } else if (item.m_source == "kodik") {
        if (str::query_param(url->m_target, "episode").has_value()) {
            const size_t q = item.m_locator.find('?');
            return q == std::string::npos ? item.m_locator : item.m_locator.substr(0, q);
        }
    }
    return {};
}

inline std::string fallback_group_title(std::span<const media_item_t> group_items) {
    for (const auto& item : group_items) {
        if (item.m_source == "kodik") {
            if (const size_t sep = item.m_title.find(" — "); sep != std::string::npos && sep + 5 < item.m_title.size()) {
                return item.m_title.substr(sep + 5);
            }
        }
    }
    for (const auto& item : group_items) {
        if (item.m_source == "youtube") {
            return "Плейлист YouTube";
        }
    }
    const auto& first = group_items.front();
    return first.m_title.empty() ? first.m_locator : first.m_title;
}

} // namespace ph::sources
