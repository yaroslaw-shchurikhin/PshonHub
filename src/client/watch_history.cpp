#include "client/watch_history.hpp"
#include "core/strings.hpp"

#include <algorithm>
#include <cctype>

namespace ph::client {

namespace {

bool same_content(const media_item_t& a, std::string_view source, std::string_view locator) {
    return a.m_source == source && a.m_locator == locator;
}

std::string normalize_search_text(std::string_view text) {
    std::string normalized = str::to_lower_utf8(text);
    // Уравниваем «ё» (D1 91) и «е» (D0 B5): они одинаковой длины в UTF-8.
    for (size_t i = 0; i + 1 < normalized.size(); ++i) {
        if (static_cast<unsigned char>(normalized[i]) == 0xD1 && static_cast<unsigned char>(normalized[i + 1]) == 0x91) {
            normalized[i] = static_cast<char>(0xD0);
            normalized[i + 1] = static_cast<char>(0xB5);
        }
    }
    return normalized;
}

std::vector<std::string> tokenize_query(std::string_view query) {
    const std::string normalized = normalize_search_text(query);
    std::vector<std::string> tokens;
    size_t start = 0;
    while (start < normalized.size()) {
        while (start < normalized.size() && static_cast<unsigned char>(normalized[start]) < 0x80 &&
               std::isspace(static_cast<unsigned char>(normalized[start])) != 0) {
            ++start;
        }
        if (start >= normalized.size()) {
            break;
        }
        size_t end = start;
        while (end < normalized.size() && !(static_cast<unsigned char>(normalized[end]) < 0x80 &&
                                            std::isspace(static_cast<unsigned char>(normalized[end])) != 0)) {
            ++end;
        }
        tokens.push_back(normalized.substr(start, end - start));
        start = end;
    }
    return tokens;
}

bool matches_tokens(const history_entry_t& entry, const std::vector<std::string>& tokens) {
    if (tokens.empty()) {
        return true;
    }
    const std::string title = normalize_search_text(entry.m_item.m_title);
    const std::string author = normalize_search_text(entry.m_item.m_author);
    const std::string locator = normalize_search_text(entry.m_item.m_locator);
    return std::ranges::all_of(tokens, [&](const std::string& token) {
        return title.find(token) != std::string::npos || author.find(token) != std::string::npos ||
               locator.find(token) != std::string::npos;
    });
}

} // namespace

watch_history_t::room_history_t* watch_history_t::find(const std::string& room_id) {
    const auto it = std::ranges::find(m_rooms, room_id, &room_history_t::m_room_id);
    return it == m_rooms.end() ? nullptr : &*it;
}

bool watch_history_t::record(const std::string& room_id, const media_item_t& item, int64_t now_ms) {
    if (room_id.empty() || item.m_source.empty() || item.m_locator.empty() || item.m_title.empty() ||
        item.m_title == item.m_locator) {
        return false;
    }
    auto it = std::ranges::find(m_rooms, room_id, &room_history_t::m_room_id);
    if (it == m_rooms.end()) {
        m_rooms.insert(m_rooms.begin(), room_history_t{room_id, {}});
        if (m_rooms.size() > k_max_rooms) {
            m_rooms.pop_back();
        }
    } else if (it != m_rooms.begin()) {
        std::rotate(m_rooms.begin(), it, it + 1);
    }
    auto& entries = m_rooms.front().m_entries;
    media_item_t stored = item;
    stored.m_id.clear();
    stored.m_added_by.clear();
    if (!entries.empty() && entries.front().m_item == stored) {
        return false;
    }
    std::erase_if(entries, [&](const history_entry_t& e) { return same_content(e.m_item, item.m_source, item.m_locator); });
    entries.insert(entries.begin(), history_entry_t{std::move(stored), now_ms});
    if (entries.size() > k_max_per_room) {
        entries.resize(k_max_per_room);
    }
    return true;
}

void watch_history_t::remove(const std::string& room_id, std::string_view source, std::string_view locator) {
    if (auto* room = find(room_id)) {
        std::erase_if(room->m_entries, [&](const history_entry_t& e) { return same_content(e.m_item, source, locator); });
    }
}

void watch_history_t::clear(const std::string& room_id) {
    std::erase_if(m_rooms, [&](const room_history_t& r) { return r.m_room_id == room_id; });
}

const std::vector<history_entry_t>& watch_history_t::entries(const std::string& room_id) const {
    static const std::vector<history_entry_t> k_empty;
    const auto it = std::ranges::find(m_rooms, room_id, &room_history_t::m_room_id);
    return it == m_rooms.end() ? k_empty : it->m_entries;
}

bool watch_history_t::matches(const history_entry_t& entry, std::string_view query) {
    return matches_tokens(entry, tokenize_query(query));
}

std::vector<history_entry_t> watch_history_t::search(const std::string& room_id, std::string_view query) const {
    const auto& all = entries(room_id);
    const auto tokens = tokenize_query(query);
    if (tokens.empty()) {
        return all;
    }
    std::vector<history_entry_t> result;
    result.reserve(all.size());
    for (const auto& entry : all) {
        if (matches_tokens(entry, tokens)) {
            result.push_back(entry);
        }
    }
    return result;
}

protocol::json_t watch_history_t::to_json() const {
    protocol::json_t rooms = protocol::json_t::array();
    for (const auto& room : m_rooms) {
        protocol::json_t entries = protocol::json_t::array();
        for (const auto& entry : room.m_entries) {
            protocol::json_t item = protocol::to_json(entry.m_item);
            item.erase("id");
            item["watched_at"] = entry.m_watched_at_ms;
            entries.push_back(std::move(item));
        }
        rooms.push_back({{"room", room.m_room_id}, {"entries", std::move(entries)}});
    }
    return {{"version", 1}, {"rooms", std::move(rooms)}};
}

watch_history_t watch_history_t::from_json(const protocol::json_t& value) {
    watch_history_t history;
    if (!value.is_object()) {
        return history;
    }
    protocol::field_reader_t r(value);
    const protocol::json_t* rooms = r.array("rooms", k_max_rooms, false);
    if (!r.ok() || !rooms) {
        return history;
    }
    for (const auto& room_json : *rooms) {
        if (!room_json.is_object()) {
            continue;
        }
        protocol::field_reader_t rr(room_json);
        room_history_t room;
        room.m_room_id = rr.string("room", protocol::limits::k_max_id);
        const protocol::json_t* entries = rr.array("entries", k_max_per_room);
        if (!rr.ok() || !entries || room.m_room_id.empty()) {
            continue;
        }
        for (const auto& entry_json : *entries) {
            auto item = protocol::parse_media_item(entry_json);
            if (!item) {
                continue;
            }
            protocol::field_reader_t er(entry_json);
            const int64_t watched_at = er.integer("watched_at", 0, INT64_MAX, false, 0);
            item->m_id.clear();
            item->m_added_by.clear();
            room.m_entries.push_back(history_entry_t{std::move(*item), er.ok() ? watched_at : 0});
        }
        history.m_rooms.push_back(std::move(room));
    }
    return history;
}

} // namespace ph::client
