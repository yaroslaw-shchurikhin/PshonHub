#include "room/service.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "protocol/messages.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <deque>
#include <format>
#include <iterator>
#include <limits>
#include <random>
#include <utility>

namespace ph::room {

using namespace protocol;

namespace {

constexpr std::string_view k_log = "room";
constexpr size_t k_room_id_bytes = 6;   // 12 hex-символов — неугадываемо для приватных комнат
constexpr size_t k_token_bytes = 16;
constexpr size_t k_companion_token_bytes = 32;
constexpr size_t k_pairing_code_chars = 8;
constexpr size_t k_max_recent_requests = 64;
constexpr int64_t k_request_memory_ms = 10 * 60'000;
constexpr int64_t k_companion_save_step_ms = 24LL * 3600 * 1000;
constexpr double k_progress_min_position_s = 15.0;
constexpr double k_progress_rewind_reset_s = 5.0;
constexpr double k_progress_end_ratio = 0.05;
constexpr double k_progress_end_min_s = 15.0;
constexpr double k_progress_end_max_s = 120.0;
constexpr std::string_view k_code_alphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

double progress_end_margin(double duration) {
    return duration > 0.0 ? std::clamp(duration * k_progress_end_ratio, k_progress_end_min_s, k_progress_end_max_s) : 0.0;
}

bool is_position_completed(double pos, double duration) {
    return duration > 0.0 && pos >= duration - progress_end_margin(duration);
}

bool is_position_resumable(double pos, double duration) {
    return pos >= k_progress_min_position_s && !is_position_completed(pos, duration);
}

struct session_t {
    session_id_t m_id = 0;
    std::string m_ip;
    bool m_hello = false;
    std::string m_name;
    std::string m_client; // программа и версия из hello, показывается в списке участников
    std::string m_room_id;
    std::string m_member_id;
    double m_tokens = 0;
    int64_t m_last_refill_ms = 0;
    int64_t m_connected_at_ms = 0;
    int64_t m_violations = 0;
    int64_t m_last_rate_error_ms = 0;
    std::deque<int64_t> m_password_attempts;
};

struct member_rec_t {
    member_t m_info;
    std::string m_token;
    std::optional<session_id_t> m_session;
    int64_t m_disconnected_at_ms = 0;
    member_status_t m_status;
    int64_t m_last_status_broadcast_ms = 0;
    member_state_t m_last_broadcast_state = member_state_t::idle;
    std::string m_companion_token_hash;
    int64_t m_companion_expires_ms = 0;
    int64_t m_companion_saved_expiry_ms = 0;
    std::deque<std::pair<std::string, int64_t>> m_recent_requests;

    bool companion() const { return m_info.m_companion; }
    bool present() const { return m_session.has_value() && !m_info.m_companion; }
};

struct pairing_code_t {
    std::string m_room_id;
    std::string m_issuer_id;
    std::string m_issuer_name;
    permissions_t m_perms;
    int64_t m_expires_ms = 0;
};

struct stream_viewer_t {
    std::string m_member_id;
    json_t m_decode = json_t::array(); // [{codec, hw}] — что зритель декодирует
    bool m_audio_only = false;
};

struct stream_rec_t {
    stream_info_t m_info;
    std::vector<stream_viewer_t> m_viewers;
};

// Что играла комната до показа трансляции всем: после её окончания комната возвращается сюда.
struct live_return_t {
    std::string m_item;
    double m_position = 0;
    bool m_playing = false;
};

struct room_t {
    std::string m_id;
    room_settings_t m_settings;
    std::string m_password_hash;
    std::string m_owner_key_hash; // ключ, по которому участник может стать владельцем
    std::vector<member_rec_t> m_members; // в порядке подключения
    queue_t m_queue;
    playback_t m_playback;
    bool m_resume_playing = false;       // играть ли после снятия удержания
    int64_t m_hold_revision = 0;
    int64_t m_hold_started_ms = 0;
    int64_t m_empty_since_ms = 0;
    uint64_t m_next_item = 1;
    uint64_t m_next_member = 1;
    bool m_persistent = false; // не истекает, когда пустеет
    bool m_dynamic = false;    // создана клиентом, а не через --room
    std::string m_configured_name; // название из --room (для постоянных комнат)
    // Очередь или воспроизведение постоянной комнаты изменились после последнего сохранения.
    // mutable: отмечается в рассылках, которые принимают комнату по константной ссылке.
    mutable bool m_state_dirty = false;
    int64_t m_state_saved_ms = 0;
    std::vector<stream_rec_t> m_streams;
    std::optional<live_return_t> m_live_return;
    std::vector<streamer_t> m_streamers;
    deferred_list_t m_deferred;
    uint64_t m_next_deferred = 1;
    uint64_t m_next_deferred_item = 1;
    // Прогресс недосмотренных видео комнаты по (source, locator), самые свежие — первыми.
    std::vector<watch_progress_t> m_progress;
};

bool is_live_item(const media_item_t& item) {
    return item.m_source == k_live_source;
}

std::string sanitize_name(std::string_view raw, std::string_view fallback, size_t max_bytes) {
    std::string out;
    for (const char c : raw) {
        // Управляющие символы ASCII отбрасываем.
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) {
            out.push_back(c);
        }
    }
    out = std::string(str::trim(out));
    out = str::truncate_utf8(out, max_bytes);
    if (out.empty()) {
        return std::string(fallback);
    }
    return out;
}

// Версия клиента идёт в список участников — оставляем только безобидные символы.
std::string sanitize_client(std::string_view raw) {
    std::string out;
    for (const char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '/' ||
            c == '-' || c == '+' || c == '_') {
            out.push_back(c);
        }
        if (out.size() >= limits::k_max_client) {
            break;
        }
    }
    return out;
}

bool is_ready_state(member_state_t state) {
    return state == member_state_t::ready || state == member_state_t::playing || state == member_state_t::paused ||
           state == member_state_t::ended;
}

} // namespace

struct service_t::impl_t {
    service_config_t m_config;
    crypto_t m_crypto;
    std::unordered_map<session_id_t, session_t> m_sessions;
    std::map<std::string, room_t> m_rooms;
    std::unordered_map<std::string, std::deque<int64_t>> m_room_creations; // ip -> моменты создания
    std::vector<outbound_t> m_outbound;
    std::vector<session_id_t> m_closures;
    int64_t m_now_ms = 0;
    int64_t m_now_us = 0;
    asset_lookup_t m_asset_lookup;
    owner_key_listener_t m_owner_key_listener;
    state_listener_t m_state_listener;
    companion_listener_t m_companion_listener;
    std::unordered_map<std::string, pairing_code_t> m_pairing_codes;
    std::unordered_map<std::string, std::deque<int64_t>> m_pairing_attempts;
    size_t m_errors_sent = 0;
    json_t m_ack;

    impl_t(service_config_t config, crypto_t crypto) : m_config(std::move(config)), m_crypto(std::move(crypto)) {
        if (!m_config.m_web_url.empty()) {
            m_config.m_web_url = protocol::normalize_web_url(m_config.m_web_url).value_or(std::string{});
        }
    }

    // ---- отправка ------------------------------------------------------------

    void send(session_id_t session, const json_t& message) {
        m_outbound.push_back({session, serialize(message)});
    }

    void send_error(session_id_t session, std::string_view code, std::string_view text,
                    std::optional<int64_t> seq) {
        ++m_errors_sent;
        send(session, make_error_message(code, text, seq));
    }

    void broadcast(const room_t& room, const json_t& message, std::optional<session_id_t> except = std::nullopt) {
        const std::string text = serialize(message);
        for (const auto& member : room.m_members) {
            if (member.m_session && member.m_session != except) {
                m_outbound.push_back({*member.m_session, text});
            }
        }
    }

    void broadcast_playback(const room_t& room) {
        room.m_state_dirty = room.m_persistent;
        json_t j = make_message(msg::k_playback);
        j["playback"] = to_json(room.m_playback);
        j["server_time"] = m_now_ms;
        broadcast(room, j);
    }

    void broadcast_queue(const room_t& room) {
        room.m_state_dirty = room.m_persistent;
        json_t j = make_message(msg::k_queue);
        j["queue"] = to_json(room.m_queue);
        broadcast(room, j);
    }

    void broadcast_members(const room_t& room) {
        json_t j = make_message(msg::k_members);
        j["members"] = members_json(room);
        broadcast(room, j);
    }

    void broadcast_settings(room_t& room) {
        json_t j = make_message(msg::k_settings);
        j["settings"] = to_json(room.m_settings);
        broadcast(room, j);
        save_state(room);
    }

    void broadcast_streamers(const room_t& room) {
        json_t j = make_message(msg::k_streamers);
        json_t list = json_t::array();
        for (const auto& s : room.m_streamers) {
            list.push_back(to_json(s));
        }
        j["streamers"] = std::move(list);
        broadcast(room, j);
    }

    void broadcast_deferred(const room_t& room) {
        room.m_state_dirty = room.m_persistent;
        json_t j = make_message(msg::k_deferred);
        j["deferred"] = to_json(room.m_deferred);
        broadcast(room, j);
    }

    void broadcast_progress_update(const room_t& room, const watch_progress_t& entry) {
        room.m_state_dirty = room.m_persistent;
        json_t j = make_message(msg::k_progress_update);
        j["progress"] = to_json(entry);
        broadcast(room, j);
    }

    static watch_progress_t* find_progress(room_t& room, std::string_view source, std::string_view locator) {
        const auto it = std::ranges::find_if(room.m_progress, [&](const watch_progress_t& p) {
            return p.m_source == source && p.m_locator == locator;
        });
        return it == room.m_progress.end() ? nullptr : &*it;
    }

    static const watch_progress_t* find_progress(const room_t& room, std::string_view source, std::string_view locator) {
        const auto it = std::ranges::find_if(room.m_progress, [&](const watch_progress_t& p) {
            return p.m_source == source && p.m_locator == locator;
        });
        return it == room.m_progress.end() ? nullptr : &*it;
    }

    static double progress_position(const room_t& room, const media_item_t& item) {
        if (item.m_is_live || is_live_item(item)) {
            return 0.0;
        }
        const auto* p = find_progress(room, item.m_source, item.m_locator);
        return p ? p->m_position : 0.0;
    }

    static bool update_deferred_position(room_t& room, std::string_view source, std::string_view locator, double pos) {
        bool changed = false;
        for (auto& entry : room.m_deferred.m_entries) {
            if (entry.m_kind != deferred_kind_t::video || entry.m_items.empty()) {
                continue;
            }
            const auto& item = entry.m_items.front();
            if (item.m_source == source && item.m_locator == locator && std::abs(entry.m_position - pos) > 1e-3) {
                entry.m_position = pos;
                changed = true;
            }
        }
        return changed;
    }

    void sync_deferred_position(room_t& room, std::string_view source, std::string_view locator, double pos) {
        if (update_deferred_position(room, source, locator, pos)) {
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        }
    }

    void erase_progress(room_t& room, std::string_view source, std::string_view locator, bool sync_deferred = true) {
        const size_t erased = std::erase_if(room.m_progress, [&](const watch_progress_t& p) {
            return p.m_source == source && p.m_locator == locator;
        });
        if (erased > 0) {
            watch_progress_t cleared;
            cleared.m_source = std::string(source);
            cleared.m_locator = std::string(locator);
            cleared.m_position = 0.0;
            broadcast_progress_update(room, cleared);
        }
        if (sync_deferred) {
            sync_deferred_position(room, source, locator, 0.0);
        }
    }

    void set_progress(room_t& room, std::string_view source, std::string_view locator, double pos, double duration,
                      bool sync_deferred = true) {
        if (source.empty() || locator.empty() || source == k_live_source) {
            return;
        }
        if (pos <= 0.0) {
            erase_progress(room, source, locator, sync_deferred);
            return;
        }
        double dur = duration;
        if (dur <= 0.0) {
            if (const auto* existing = find_progress(room, source, locator)) {
                dur = existing->m_duration;
            }
        }
        if (dur > 1.0) {
            pos = std::min(pos, dur - 1.0);
        }
        if (pos <= 0.0) {
            erase_progress(room, source, locator, sync_deferred);
            return;
        }
        std::erase_if(room.m_progress, [&](const watch_progress_t& p) {
            return p.m_source == source && p.m_locator == locator;
        });
        watch_progress_t entry;
        entry.m_source = std::string(source);
        entry.m_locator = std::string(locator);
        entry.m_position = pos;
        entry.m_duration = std::max(0.0, dur);
        entry.m_updated_at = current_unix_seconds();
        room.m_progress.insert(room.m_progress.begin(), std::move(entry));
        std::vector<watch_progress_t> evicted;
        if (room.m_progress.size() > limits::k_max_watch_progress) {
            evicted.assign(std::make_move_iterator(room.m_progress.begin() + limits::k_max_watch_progress),
                           std::make_move_iterator(room.m_progress.end()));
            room.m_progress.resize(limits::k_max_watch_progress);
        }
        broadcast_progress_update(room, room.m_progress.front());
        bool deferred_changed = false;
        if (sync_deferred) {
            deferred_changed |= update_deferred_position(room, source, locator, pos);
        }
        for (const auto& old : evicted) {
            watch_progress_t cleared;
            cleared.m_source = old.m_source;
            cleared.m_locator = old.m_locator;
            cleared.m_position = 0.0;
            broadcast_progress_update(room, cleared);
            deferred_changed |= update_deferred_position(room, old.m_source, old.m_locator, 0.0);
        }
        if (deferred_changed && sync_deferred) {
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        }
    }

    void record_current_progress(room_t& room, bool allow_rewind_reset = false) {
        const media_item_t* current = find_item(room, room.m_playback.m_timeline.m_item_id);
        if (!current || current->m_is_live || is_live_item(*current)) {
            return;
        }
        const double pos = std::max(0.0, room.m_playback.m_timeline.position_at(m_now_ms));
        const double dur = current->m_duration;
        if (is_position_completed(pos, dur)) {
            erase_progress(room, current->m_source, current->m_locator);
        } else if (is_position_resumable(pos, dur)) {
            set_progress(room, current->m_source, current->m_locator, pos, dur);
        } else if (allow_rewind_reset && pos < k_progress_rewind_reset_s) {
            erase_progress(room, current->m_source, current->m_locator);
        }
    }

    int64_t current_unix_seconds() const {
        return m_config.m_unix_seconds ? m_config.m_unix_seconds() : 0;
    }

    static size_t deferred_item_count(const room_t& room) {
        size_t count = 0;
        for (const auto& entry : room.m_deferred.m_entries) {
            count += entry.m_items.size();
        }
        return count;
    }

    static std::optional<size_t> deferred_index(const room_t& room, std::string_view entry_id) {
        const auto it = std::ranges::find_if(room.m_deferred.m_entries,
                                             [&](const auto& e) { return e.m_id == entry_id; });
        if (it == room.m_deferred.m_entries.end()) {
            return std::nullopt;
        }
        return static_cast<size_t>(it - room.m_deferred.m_entries.begin());
    }

    persistent_state_t persistent_state(const room_t& room) const {
        persistent_state_t state{room.m_settings, room.m_password_hash, room.m_configured_name};
        state.m_queue = room.m_queue;
        state.m_streamers = room.m_streamers;
        state.m_deferred = room.m_deferred;
        state.m_progress = room.m_progress;
        state.m_has_progress = true;
        state.m_dynamic = room.m_dynamic;
        for (auto& item : state.m_queue.m_items) {
            item.m_added_by.clear();
        }
        const auto& tl = room.m_playback.m_timeline;
        if (const auto* item = find_item(room, tl.m_item_id)) {
            state.m_current_item = item->m_id;
            if (!item->m_is_live && !is_live_item(*item)) {
                const double pos = std::max(0.0, tl.position_at(m_now_ms));
                state.m_position = item->m_duration > 0 ? std::min(pos, item->m_duration) : pos;
                if (is_position_completed(state.m_position, item->m_duration)) {
                    std::erase_if(state.m_progress, [&](const watch_progress_t& p) {
                        return p.m_source == item->m_source && p.m_locator == item->m_locator;
                    });
                } else if (is_position_resumable(state.m_position, item->m_duration)) {
                    std::erase_if(state.m_progress, [&](const watch_progress_t& p) {
                        return p.m_source == item->m_source && p.m_locator == item->m_locator;
                    });
                    watch_progress_t entry;
                    entry.m_source = item->m_source;
                    entry.m_locator = item->m_locator;
                    entry.m_position = item->m_duration > 1.0 ? std::min(state.m_position, item->m_duration - 1.0)
                                                              : state.m_position;
                    entry.m_duration = std::max(0.0, item->m_duration);
                    entry.m_updated_at = current_unix_seconds();
                    state.m_progress.insert(state.m_progress.begin(), std::move(entry));
                    if (state.m_progress.size() > limits::k_max_watch_progress) {
                        state.m_progress.resize(limits::k_max_watch_progress);
                    }
                }
            }
            state.m_rate = tl.m_rate;
        }
        for (auto& entry : state.m_deferred.m_entries) {
            if (entry.m_kind != deferred_kind_t::video || entry.m_items.empty()) {
                continue;
            }
            const auto& d_item = entry.m_items.front();
            const auto it = std::ranges::find_if(state.m_progress, [&](const watch_progress_t& p) {
                return p.m_source == d_item.m_source && p.m_locator == d_item.m_locator;
            });
            entry.m_position = it != state.m_progress.end() ? it->m_position : 0.0;
        }
        return state;
    }

    void save_state(room_t& room) {
        if (!room.m_persistent || !m_state_listener) {
            return;
        }
        m_state_listener(room.m_id, persistent_state(room));
        room.m_state_dirty = false;
        room.m_state_saved_ms = m_now_ms;
    }

    void save_state_if_due(room_t& room) {
        if (!room.m_persistent) {
            return;
        }
        const int64_t since = m_now_ms - room.m_state_saved_ms;
        const auto& tl = room.m_playback.m_timeline;
        const bool playing = !tl.m_paused && !tl.m_item_id.empty();
        if ((room.m_state_dirty && since >= m_config.m_state_save_debounce_ms) ||
            (playing && since >= m_config.m_state_save_playing_ms)) {
            save_state(room);
        }
    }

    json_t members_json(const room_t& room) const {
        json_t members = json_t::array();
        for (const auto& member : room.m_members) {
            members.push_back(to_json(member.m_info));
        }
        return members;
    }

    room_snapshot_t snapshot(const room_t& room) const {
        room_snapshot_t s;
        s.m_room_id = room.m_id;
        s.m_settings = room.m_settings;
        for (const auto& member : room.m_members) {
            s.m_members.push_back(member.m_info);
            s.m_statuses.push_back(member.m_status);
        }
        s.m_queue = room.m_queue;
        s.m_playback = room.m_playback;
        s.m_streamers = room.m_streamers;
        s.m_deferred = room.m_deferred;
        s.m_progress = room.m_progress;
        return s;
    }

    // ---- поиск ---------------------------------------------------------------

    room_t* room_of(const session_t& session) {
        if (session.m_room_id.empty()) {
            return nullptr;
        }
        const auto it = m_rooms.find(session.m_room_id);
        return it == m_rooms.end() ? nullptr : &it->second;
    }

    static member_rec_t* find_member(room_t& room, std::string_view member_id) {
        const auto it = std::ranges::find_if(room.m_members, [&](const auto& m) { return m.m_info.m_id == member_id; });
        return it == room.m_members.end() ? nullptr : &*it;
    }

    static const member_rec_t* find_member(const room_t& room, std::string_view member_id) {
        const auto it = std::ranges::find_if(room.m_members, [&](const auto& m) { return m.m_info.m_id == member_id; });
        return it == room.m_members.end() ? nullptr : &*it;
    }

    static const media_item_t* find_item(const room_t& room, std::string_view item_id) {
        const auto it = std::ranges::find_if(room.m_queue.m_items, [&](const auto& i) { return i.m_id == item_id; });
        return it == room.m_queue.m_items.end() ? nullptr : &*it;
    }

    static std::optional<size_t> item_index(const room_t& room, std::string_view item_id) {
        const auto it = std::ranges::find_if(room.m_queue.m_items, [&](const auto& i) { return i.m_id == item_id; });
        if (it == room.m_queue.m_items.end()) {
            return std::nullopt;
        }
        return static_cast<size_t>(it - room.m_queue.m_items.begin());
    }

    static bool can(const member_rec_t& member, bool permissions_t::* flag) {
        return member.m_info.m_role == role_t::owner || member.m_info.m_perms.*flag;
    }

    // ---- воспроизведение ------------------------------------------------------

    void bump_playback(room_t& room) {
        ++room.m_playback.m_revision;
    }

    void enter_hold(room_t& room, hold_t reason, bool resume_playing) {
        auto& tl = room.m_playback.m_timeline;
        tl.rebase(m_now_ms);
        tl.m_paused = true;
        room.m_playback.m_hold = reason;
        room.m_resume_playing = resume_playing;
        bump_playback(room);
        room.m_hold_revision = room.m_playback.m_revision;
        room.m_hold_started_ms = m_now_ms;
    }

    void release_hold(room_t& room) {
        auto& tl = room.m_playback.m_timeline;
        room.m_playback.m_hold = hold_t::none;
        if (room.m_resume_playing) {
            tl.m_paused = false;
            tl.m_reference_time = m_now_ms + m_config.m_start_lead_ms;
        } else {
            tl.m_reference_time = m_now_ms;
        }
        bump_playback(room);
        broadcast_playback(room);
    }

    // Все ли подключённые участники готовы к текущему элементу на текущей ревизии удержания.
    bool all_ready(const room_t& room, int64_t min_revision) const {
        const auto& item_id = room.m_playback.m_timeline.m_item_id;
        for (const auto& member : room.m_members) {
            if (!member.present()) {
                continue;
            }
            const auto& st = member.m_status;
            if (st.m_away) {
                continue; // смотрит трансляцию отдельно от комнаты
            }
            if (st.m_item_id == item_id && st.m_revision >= min_revision && st.m_state == member_state_t::error) {
                continue; // не может воспроизвести — не блокирует остальных
            }
            if (st.m_item_id != item_id || st.m_revision < min_revision || !is_ready_state(st.m_state)) {
                return false;
            }
        }
        return true;
    }

    void check_hold(room_t& room) {
        if (room.m_playback.m_hold == hold_t::none) {
            return;
        }
        const int64_t timeout = room.m_playback.m_hold == hold_t::loading ? m_config.m_loading_hold_timeout_ms
                                                                            : m_config.m_buffering_hold_timeout_ms;
        if (all_ready(room, room.m_hold_revision) || m_now_ms - room.m_hold_started_ms >= timeout) {
            if (m_now_ms - room.m_hold_started_ms >= timeout) {
                log::info(k_log, "room {}: hold timeout, continuing without lagging members", room.m_id);
            }
            release_hold(room);
        }
    }

    void start_item(room_t& room, const media_item_t* item, bool play, double start_position = 0.0,
                    bool from_start = false, bool record_previous = true) {
        auto& pb = room.m_playback;
        if (record_previous && (!item || item->m_id != pb.m_timeline.m_item_id)) {
            record_current_progress(room, false);
        }
        if (item && is_live_item(*item)) {
            const media_item_t* current = find_item(room, pb.m_timeline.m_item_id);
            if (current && !is_live_item(*current)) {
                room.m_live_return = live_return_t{current->m_id, pb.m_timeline.position_at(m_now_ms),
                                                   !pb.m_timeline.m_paused || room.m_resume_playing};
            }
        } else {
            room.m_live_return.reset();
        }
        double pos = start_position;
        if (item && !item->m_is_live && !is_live_item(*item)) {
            if (from_start) {
                erase_progress(room, item->m_source, item->m_locator);
                pos = 0.0;
            } else if (pos <= 0.0) {
                const double saved = progress_position(room, *item);
                if (saved > 0.0 && !is_position_completed(saved, item->m_duration)) {
                    pos = saved;
                }
            }
            pos = std::max(0.0, pos);
            if (item->m_duration > 1.0) {
                pos = std::min(pos, item->m_duration - 1.0);
            }
        } else {
            pos = 0.0;
        }
        pb.m_timeline.m_item_id = item ? item->m_id : std::string();
        pb.m_timeline.m_position = pos;
        pb.m_timeline.m_reference_time = m_now_ms;
        pb.m_timeline.m_paused = true;
        pb.m_is_live = item && item->m_is_live;
        pb.m_shifted = false;
        if (!item) {
            pb.m_hold = hold_t::none;
            room.m_resume_playing = false;
            bump_playback(room);
        } else {
            enter_hold(room, hold_t::loading, play);
        }
        broadcast_playback(room);
    }

    void advance(room_t& room, bool play, bool record_previous = true) {
        const auto index = item_index(room, room.m_playback.m_timeline.m_item_id);
        const size_t next = index ? *index + 1 : 0;
        if (next < room.m_queue.m_items.size()) {
            start_item(room, &room.m_queue.m_items[next], play, 0.0, false, record_previous);
            return;
        }
        if (room.m_settings.m_repeat == repeat_t::all && !room.m_queue.m_items.empty()) {
            start_item(room, &room.m_queue.m_items.front(), play, 0.0, false, record_previous);
            return;
        }
        if (record_previous) {
            record_current_progress(room, false);
        }
        // Очередь закончилась: останавливаемся на конце текущего элемента.
        auto& tl = room.m_playback.m_timeline;
        tl.rebase(m_now_ms);
        tl.m_paused = true;
        room.m_playback.m_hold = hold_t::none;
        bump_playback(room);
        broadcast_playback(room);
    }

    // ---- обработка сообщений --------------------------------------------------

    bool take_token(session_t& session) {
        const double elapsed = static_cast<double>(m_now_ms - session.m_last_refill_ms) / 1000.0;
        session.m_last_refill_ms = m_now_ms;
        session.m_tokens = std::min(m_config.m_message_burst, session.m_tokens + elapsed * m_config.m_message_rate);
        if (session.m_tokens < 1.0) {
            return false;
        }
        session.m_tokens -= 1.0;
        return true;
    }

    void violation(session_t& session) {
        if (++session.m_violations > m_config.m_max_violations) {
            log::warn(k_log, "closing session {} ({}): too many violations", session.m_id, session.m_ip);
            m_closures.push_back(session.m_id);
        }
    }

    void handle(session_t& session, std::string_view text) {
        if (!take_token(session)) {
            violation(session);
            if (m_now_ms - session.m_last_rate_error_ms > 1000) {
                session.m_last_rate_error_ms = m_now_ms;
                send_error(session.m_id, error_code::k_rate_limited, "too many messages", std::nullopt);
            }
            return;
        }
        auto parsed = parse_message(text);
        if (!parsed) {
            violation(session);
            send_error(session.m_id, error_code::k_bad_message, parsed.error().m_message, std::nullopt);
            return;
        }
        const json_t& j = *parsed;
        field_reader_t reader(j);
        const auto seq = reader.optional_integer("seq", 0, std::numeric_limits<int32_t>::max());
        const std::string type = j["type"].get<std::string>();

        if (!session.m_hello) {
            if (type != msg::k_hello) {
                send_error(session.m_id, error_code::k_bad_message, "hello expected", seq);
                m_closures.push_back(session.m_id);
                return;
            }
            on_hello(session, j, seq);
            return;
        }

        if (type == msg::k_ping) {
            on_ping(session, j);
        } else if (type == msg::k_list_rooms) {
            on_list_rooms(session, seq);
        } else if (type == msg::k_create_room) {
            on_create_room(session, j, seq);
        } else if (type == msg::k_join_room) {
            on_join_room(session, j, seq);
        } else if (type == msg::k_resume) {
            on_resume(session, j, seq);
        } else if (type == msg::k_set_name) {
            on_set_name(session, j, seq);
        } else if (type == msg::k_companion_pair) {
            on_companion_pair(session, j, seq);
        } else if (type == msg::k_companion_auth) {
            on_companion_auth(session, j, seq);
        } else {
            room_t* room = room_of(session);
            member_rec_t* member = room ? find_member(*room, session.m_member_id) : nullptr;
            if (!room || !member) {
                send_error(session.m_id, error_code::k_not_in_room, "join a room first", seq);
                return;
            }
            handle_room_message(session, *room, *member, type, j, seq);
        }
    }

    static bool companion_allowed(std::string_view type) {
        return type == msg::k_leave_room || type == msg::k_play || type == msg::k_pause || type == msg::k_seek ||
               type == msg::k_set_rate || type.starts_with("queue_") || type.starts_with("deferred_") ||
               type == msg::k_set_repeat || type == msg::k_companion_revoke;
    }

    void handle_room_message(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                             const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const auto request_id = r.optional_string("request_id", limits::k_max_request_id);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        if (member.companion() && !companion_allowed(type)) {
            send_error(session.m_id, error_code::k_permission_denied, "not available to browser extensions", seq);
            return;
        }
        auto& recent = member.m_recent_requests;
        while (!recent.empty() && m_now_ms - recent.front().second > k_request_memory_ms) {
            recent.pop_front();
        }
        if (request_id && !request_id->empty() &&
            std::ranges::any_of(recent, [&](const auto& entry) { return entry.first == *request_id; })) {
            send_ack(session, *request_id, seq, json_t{{"duplicate", true}});
            return;
        }
        const size_t errors_before = m_errors_sent;
        m_ack = json_t::object();
        dispatch_room_message(session, room, member, type, j, seq);
        if (!request_id || request_id->empty() || m_errors_sent != errors_before) {
            return;
        }
        if (member_rec_t* still = find_member(room, session.m_member_id); still && still == &member) {
            recent.emplace_back(*request_id, m_now_ms);
            if (recent.size() > k_max_recent_requests) {
                recent.pop_front();
            }
        }
        send_ack(session, *request_id, seq, m_ack);
    }

    void send_ack(const session_t& session, const std::string& request_id, std::optional<int64_t> seq,
                  const json_t& extra) {
        json_t ack = make_message(msg::k_ack);
        ack["request_id"] = request_id;
        if (seq) {
            ack["seq"] = *seq;
        }
        for (const auto& [key, value] : extra.items()) {
            ack[key] = value;
        }
        send(session.m_id, ack);
    }

    void dispatch_room_message(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                               const json_t& j, std::optional<int64_t> seq) {
        if (type == msg::k_leave_room && member.companion()) {
            member.m_session.reset();
            session.m_room_id.clear();
            session.m_member_id.clear();
            send(session.m_id, make_message(msg::k_left));
        } else if (type == msg::k_leave_room) {
            remove_member(room, member.m_info.m_id, "left");
            session.m_room_id.clear();
            session.m_member_id.clear();
            send(session.m_id, make_message(msg::k_left));
        } else if (type == msg::k_status) {
            on_status(room, member, j);
        } else if (type == msg::k_play || type == msg::k_pause || type == msg::k_seek || type == msg::k_set_rate) {
            on_playback_command(session, room, member, type, j, seq);
        } else if (type == msg::k_item_ended) {
            on_item_ended(room, member, j);
        } else if (type.starts_with("queue_")) {
            on_queue_command(session, room, member, type, j, seq);
        } else if (type == msg::k_update_settings || type == msg::k_set_permissions ||
                   type == msg::k_transfer_owner || type == msg::k_kick) {
            on_owner_command(session, room, member, type, j, seq);
        } else if (type == msg::k_claim_owner) {
            on_claim_owner(session, room, member, j, seq);
        } else if (type == msg::k_set_repeat) {
            on_set_repeat(session, room, member, j, seq);
        } else if (type == msg::k_companion_code) {
            on_companion_code(session, room, member, seq);
        } else if (type == msg::k_companion_revoke) {
            on_companion_revoke(session, room, member, seq);
        } else if (type == msg::k_reload) {
            on_reload(session, room, member, j, seq);
        } else if (type.starts_with("stream_")) {
            on_stream_command(session, room, member, type, j, seq);
        } else if (type == msg::k_streamer_add) {
            on_streamer_add(session, room, member, j, seq);
        } else if (type == msg::k_streamer_remove) {
            on_streamer_remove(session, room, member, j, seq);
        } else if (type.starts_with("deferred_")) {
            on_deferred_command(session, room, member, type, j, seq);
        } else if (type == msg::k_progress_forget) {
            on_progress_forget(session, room, member, j, seq);
        } else {
            violation(session);
            send_error(session.m_id, error_code::k_bad_message, std::format("unknown type '{}'", type), seq);
        }
    }

    void on_hello(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const int64_t version = r.integer("protocol", 0, 1'000'000);
        const std::string name = r.string("name", limits::k_max_name * 4, false);
        const std::string client = r.string("client", 256, false);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            m_closures.push_back(session.m_id);
            return;
        }
        if (version < k_min_protocol_version) {
            send_error(session.m_id, error_code::k_unsupported_protocol,
                       std::format("server supports protocol {}..{}", k_min_protocol_version, k_protocol_version), seq);
            m_closures.push_back(session.m_id);
            return;
        }
        session.m_hello = true;
        session.m_name = sanitize_name(name, "Гость", limits::k_max_name);
        session.m_client = sanitize_client(client);
        json_t welcome = make_message(msg::k_welcome);
        welcome["protocol"] = std::min<int64_t>(version, k_protocol_version);
        welcome["server_time_us"] = m_now_us;
        welcome["limits"] = {{"max_message", limits::k_max_message_bytes},
                             {"max_queue", limits::k_max_queue},
                             {"max_members", m_config.m_max_members_per_room}};
        // Совместимые расширения протокола 1: клиент включает их, только если сервер их назвал.
        welcome["features"] = {"queue_groups", "queue_update", "queue_shuffle", "repeat", "skip_sponsors", "reload", "companion",
                               "request_id", "live", "live_seek", "persistent_rooms", "streamers", "deferred",
                               "watch_progress"};
        if (!m_config.m_web_url.empty()) {
            welcome["web_url"] = m_config.m_web_url;
        }
        if (seq) {
            welcome["seq"] = *seq;
        }
        send(session.m_id, welcome);
    }

    void on_ping(session_t& session, const json_t& j) {
        field_reader_t r(j);
        const int64_t t0 = r.integer("t0", std::numeric_limits<int64_t>::min() / 2, std::numeric_limits<int64_t>::max() / 2);
        if (!r.ok()) {
            violation(session);
            return;
        }
        json_t pong = make_message(msg::k_pong);
        pong["t0"] = t0;
        pong["server_us"] = m_now_us;
        send(session.m_id, pong);
    }

    void on_list_rooms(session_t& session, std::optional<int64_t> seq) {
        json_t rooms = json_t::array();
        for (const auto& [id, room] : m_rooms) {
            if (room.m_settings.m_visibility != visibility_t::public_room) {
                continue;
            }
            room_summary_t summary;
            summary.m_id = id;
            summary.m_name = room.m_settings.m_name;
            summary.m_has_password = room.m_settings.m_has_password;
            summary.m_persistent = room.m_persistent;
            summary.m_queue_size = room.m_queue.m_items.size();
            for (const auto& m : room.m_members) {
                if (!m.present()) {
                    continue;
                }
                ++summary.m_members;
                if (summary.m_member_names.size() < limits::k_max_summary_members) {
                    summary.m_member_names.push_back(m.m_info.m_name);
                }
            }
            if (const auto* item = find_item(room, room.m_playback.m_timeline.m_item_id)) {
                summary.m_now_playing = item->m_title;
                if (room.m_playback.m_is_live && !room.m_playback.m_timeline.m_paused) {
                    summary.m_playback_state = room_playback_state_t::live;
                } else if (!room.m_playback.m_timeline.m_paused) {
                    summary.m_playback_state = room_playback_state_t::playing;
                } else {
                    summary.m_playback_state = room_playback_state_t::paused;
                }
            }
            for (const auto& s : room.m_streams) {
                if (summary.m_streams.size() >= limits::k_max_summary_streams) {
                    break;
                }
                const member_rec_t* owner = find_member(room, s.m_info.m_owner);
                const std::string owner_name =
                    owner && !owner->m_info.m_name.empty() ? owner->m_info.m_name : std::string("Участник");
                summary.m_streams.push_back({owner_name, s.m_info.m_name});
            }
            rooms.push_back(to_json(summary));
            if (rooms.size() >= 200) {
                break;
            }
        }
        json_t j = make_message(msg::k_room_list);
        j["rooms"] = std::move(rooms);
        if (seq) {
            j["seq"] = *seq;
        }
        send(session.m_id, j);
    }

    bool creation_allowed(const std::string& ip) {
        auto& times = m_room_creations[ip];
        while (!times.empty() && m_now_ms - times.front() > 60'000) {
            times.pop_front();
        }
        if (times.size() >= m_config.m_room_creations_per_ip_per_minute) {
            return false;
        }
        times.push_back(m_now_ms);
        return true;
    }

    // Проверка пароля дорогая (PBKDF2), поэтому число попыток на сессию ограничено.
    bool password_attempt_allowed(session_t& session) {
        auto& attempts = session.m_password_attempts;
        while (!attempts.empty() && m_now_ms - attempts.front() > 60'000) {
            attempts.pop_front();
        }
        if (attempts.size() >= 5) {
            return false;
        }
        attempts.push_back(m_now_ms);
        return true;
    }

    void detach_from_room(session_t& session) {
        if (room_t* room = room_of(session)) {
            remove_member(*room, session.m_member_id, "left");
        }
        session.m_room_id.clear();
        session.m_member_id.clear();
    }

    void on_create_room(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string name = r.string("name", limits::k_max_room_name * 4, false);
        const auto visibility = parse_visibility(r.string("visibility", 16, false, "private"));
        const std::string password = r.string("password", limits::k_max_password, false);
        const auto policy = parse_buffering_policy(r.string("buffering", 24, false, "pause_all"));
        const bool everyone_controls = r.boolean("everyone_controls", false, true);
        const bool persistent = r.boolean("persistent", false, false);
        if (!r.ok() || !visibility || !policy) {
            send_error(session.m_id, error_code::k_bad_message, r.ok() ? "bad enum value" : r.error(), seq);
            return;
        }
        if (m_rooms.size() >= m_config.m_max_rooms) {
            send_error(session.m_id, error_code::k_server_full, "room limit reached", seq);
            return;
        }
        if (persistent) {
            const size_t persistent_count = std::ranges::count_if(m_rooms, [](const auto& entry) {
                return entry.second.m_persistent;
            });
            if (static_cast<size_t>(persistent_count) >= m_config.m_max_persistent_rooms) {
                send_error(session.m_id, error_code::k_server_full, "persistent room limit reached", seq);
                return;
            }
        }
        if (!creation_allowed(session.m_ip)) {
            send_error(session.m_id, error_code::k_rate_limited, "too many rooms created", seq);
            return;
        }
        detach_from_room(session);

        std::string id;
        do {
            id = m_crypto.m_random_hex(k_room_id_bytes);
        } while (m_rooms.contains(id));

        room_t room;
        room.m_id = id;
        room.m_settings.m_name = sanitize_name(name, std::format("Комната {}", session.m_name), limits::k_max_room_name);
        room.m_settings.m_visibility = *visibility;
        room.m_settings.m_buffering_policy = *policy;
        room.m_settings.m_default_perms = permissions_t{everyone_controls, everyone_controls};
        room.m_persistent = persistent;
        room.m_dynamic = persistent;
        if (!password.empty()) {
            room.m_password_hash = m_crypto.m_hash_password(password);
            room.m_settings.m_has_password = true;
        }
        auto [it, inserted] = m_rooms.emplace(id, std::move(room));
        log::info(k_log, "room {} created by session {}{}", id, session.m_id, persistent ? " (persistent)" : "");
        add_member(session, it->second, role_t::owner, seq);
        if (it->second.m_persistent) {
            save_state(it->second);
        }
    }

    void add_member(session_t& session, room_t& room, role_t role, std::optional<int64_t> seq) {
        member_rec_t member;
        member.m_info.m_id = std::format("m{}", room.m_next_member++);
        member.m_info.m_name = session.m_name;
        member.m_info.m_role = role;
        member.m_info.m_perms = role == role_t::owner ? permissions_t{true, true} : room.m_settings.m_default_perms;
        member.m_info.m_connected = true;
        member.m_info.m_client = session.m_client;
        member.m_token = m_crypto.m_random_hex(k_token_bytes);
        member.m_session = session.m_id;
        member.m_status.m_member_id = member.m_info.m_id;
        session.m_room_id = room.m_id;
        session.m_member_id = member.m_info.m_id;
        room.m_members.push_back(std::move(member));
        room.m_empty_since_ms = 0;
        send_joined(session, room, room.m_members.back(), seq);
        broadcast_members(room);
    }

    void send_joined(const session_t& session, const room_t& room, const member_rec_t& member,
                     std::optional<int64_t> seq) {
        json_t j = make_message(msg::k_joined);
        j["member_id"] = member.m_info.m_id;
        j["token"] = member.m_token;
        j["snapshot"] = to_json(snapshot(room));
        j["server_time"] = m_now_ms;
        if (seq) {
            j["seq"] = *seq;
        }
        send(session.m_id, j);
        // Старые клиенты незнакомый тип сообщения пропускают.
        send(session.m_id, streams_message(room));
    }

    void on_join_room(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string room_id = str::to_lower(r.string("room", limits::k_max_id));
        const std::string password = r.string("password", limits::k_max_password, false);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        const auto it = m_rooms.find(room_id);
        if (it == m_rooms.end()) {
            send_error(session.m_id, error_code::k_room_not_found, "room not found", seq);
            return;
        }
        room_t& room = it->second;
        if (room.m_settings.m_has_password && !password_attempt_allowed(session)) {
            send_error(session.m_id, error_code::k_rate_limited, "too many password attempts", seq);
            return;
        }
        if (room.m_settings.m_has_password && !m_crypto.m_verify_password(password, room.m_password_hash)) {
            violation(session);
            send_error(session.m_id, error_code::k_wrong_password, "wrong password", seq);
            return;
        }
        if (room.m_members.size() >= m_config.m_max_members_per_room) {
            send_error(session.m_id, error_code::k_room_full, "room is full", seq);
            return;
        }
        if (session.m_room_id == room_id) {
            if (member_rec_t* existing = find_member(room, session.m_member_id)) {
                send_joined(session, room, *existing, seq);
                return;
            }
        }
        detach_from_room(session);
        // Новичок, подключившийся к воспроизводимому видео, не останавливает остальных:
        // он загрузит поток и догонит шкалу комнаты самостоятельно.
        const bool first = std::ranges::none_of(room.m_members, [](const auto& m) { return !m.companion(); });
        add_member(session, room, first ? role_t::owner : role_t::member, seq);
    }

    void on_resume(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string room_id = str::to_lower(r.string("room", limits::k_max_id));
        const std::string member_id = r.string("member_id", limits::k_max_id);
        const std::string token = r.string("token", 128);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        const auto it = m_rooms.find(room_id);
        member_rec_t* member = it == m_rooms.end() ? nullptr : find_member(it->second, member_id);
        if (!member || member->companion() || !m_crypto.m_constant_time_equal(member->m_token, token)) {
            violation(session);
            send_error(session.m_id, error_code::k_resume_failed, "cannot resume membership", seq);
            return;
        }
        room_t& room = it->second;
        if (session.m_room_id != room_id || session.m_member_id != member_id) {
            detach_from_room(session);
        }
        if (member->m_session && *member->m_session != session.m_id) {
            // Старое соединение ещё не закрыто (полуоткрытый TCP) — вытесняем его.
            if (auto old = m_sessions.find(*member->m_session); old != m_sessions.end()) {
                old->second.m_room_id.clear();
                old->second.m_member_id.clear();
                m_closures.push_back(old->first);
            }
        }
        member->m_session = session.m_id;
        member->m_info.m_connected = true;
        // После обновления участник возвращается в комнату уже новой версией.
        member->m_info.m_client = session.m_client;
        member->m_disconnected_at_ms = 0;
        member->m_status.m_state = member_state_t::loading;
        session.m_room_id = room_id;
        session.m_member_id = member_id;
        room.m_empty_since_ms = 0;
        log::info(k_log, "room {}: member {} resumed", room_id, member_id);
        send_joined(session, room, *member, seq);
        broadcast_members(room);
    }

    void on_set_name(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string name = r.string("name", limits::k_max_name * 4);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        session.m_name = sanitize_name(name, "Гость", limits::k_max_name);
        if (room_t* room = room_of(session)) {
            if (member_rec_t* member = find_member(*room, session.m_member_id); member && !member->companion()) {
                member->m_info.m_name = session.m_name;
                broadcast_members(*room);
            }
        }
    }

    void on_status(room_t& room, member_rec_t& member, const json_t& j) {
        const json_t* body = j.contains("status") ? &j["status"] : nullptr;
        if (!body) {
            return;
        }
        auto parsed = parse_member_status(*body);
        if (!parsed) {
            return;
        }
        member_status_t status = std::move(*parsed);
        status.m_member_id = member.m_info.m_id;
        const member_state_t previous = member.m_status.m_state;
        member.m_status = status;

        auto& pb = room.m_playback;
        const bool current_item = status.m_item_id == pb.m_timeline.m_item_id && !pb.m_timeline.m_item_id.empty();
        if (current_item && !status.m_away && status.m_state == member_state_t::buffering && pb.m_hold == hold_t::none &&
            !pb.m_timeline.m_paused && (!pb.m_is_live || pb.m_shifted) &&
            room.m_settings.m_buffering_policy == buffering_policy_t::pause_all &&
            status.m_revision >= pb.m_revision) {
            log::info(k_log, "room {}: member {} is buffering, holding playback", room.m_id, member.m_info.m_id);
            enter_hold(room, hold_t::buffering, true);
            broadcast_playback(room);
        } else {
            check_hold(room);
        }

        if (status.m_state != previous || status.m_state != member.m_last_broadcast_state ||
            m_now_ms - member.m_last_status_broadcast_ms >= m_config.m_status_broadcast_interval_ms) {
            member.m_last_status_broadcast_ms = m_now_ms;
            member.m_last_broadcast_state = status.m_state;
            json_t message = make_message(msg::k_member_status);
            message["status"] = to_json(status);
            broadcast(room, message, member.m_session);
        }
    }

    void on_playback_command(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                             const json_t& j, std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_control)) {
            send_error(session.m_id, error_code::k_permission_denied, "no playback control permission", seq);
            return;
        }
        field_reader_t r(j);
        const std::string item_id = r.string("item", limits::k_max_id);
        const auto position = r.optional_number("pos", 0, limits::k_max_duration);
        const auto rate = r.optional_number("rate", limits::k_min_rate, limits::k_max_rate);
        const bool to_edge = r.boolean("edge", false, false); // расширение live_seek: «К эфиру» для всех
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        auto& pb = room.m_playback;
        auto& tl = pb.m_timeline;
        // Команда для элемента, который уже сменился, — устарела.
        if (item_id != tl.m_item_id || tl.m_item_id.empty()) {
            send_error(session.m_id, error_code::k_stale, "item changed", seq);
            return;
        }
        const bool live = pb.m_is_live;
        // Позиция в командах применяется к видео и к отмотанному эфиру (метки времени потока);
        // у эфира «в эфире» живой край у каждого свой, позиция не синхронизируется.
        const bool at_edge = live && !pb.m_shifted;
        const auto* item = find_item(room, tl.m_item_id);
        const double duration = item ? item->m_duration : 0.0;
        const auto clamp_pos = [&](double p) { return duration > 0 ? std::clamp(p, 0.0, duration) : std::max(0.0, p); };

        if (type == msg::k_play) {
            if (pb.m_hold != hold_t::none) {
                room.m_resume_playing = true;
                if (position && !at_edge) {
                    tl.m_position = clamp_pos(*position);
                    if (!live && item) {
                        record_current_progress(room, true);
                    }
                }
                bump_playback(room);
                room.m_hold_revision = pb.m_revision;
                broadcast_playback(room);
                return;
            }
            if (!tl.m_paused) {
                return;
            }
            if (position && !at_edge) {
                tl.m_position = clamp_pos(*position);
                if (!live && item) {
                    record_current_progress(room, true);
                }
            }
            if (room.m_settings.m_buffering_policy == buffering_policy_t::pause_all &&
                !all_ready(room, 0)) {
                enter_hold(room, hold_t::buffering, true);
                broadcast_playback(room);
                return;
            }
            tl.m_paused = false;
            tl.m_reference_time = m_now_ms + m_config.m_start_lead_ms;
        } else if (type == msg::k_pause) {
            room.m_resume_playing = false;
            tl.rebase(m_now_ms);
            if (position && !at_edge) {
                tl.m_position = clamp_pos(*position);
            }
            tl.m_paused = true;
            pb.m_hold = hold_t::none;
            if (!live && item) {
                record_current_progress(room, true);
            }
        } else if (type == msg::k_seek) {
            if (to_edge) {
                if (!live) {
                    send_error(session.m_id, error_code::k_bad_message, "not a live stream", seq);
                    return;
                }
                // Все заново открывают поток на живом крае; пауза или воспроизведение не меняются.
                tl.rebase(m_now_ms);
                tl.m_position = 0;
                pb.m_shifted = false;
                bump_playback(room);
                broadcast_playback(room);
                return;
            }
            if (!position) {
                send_error(session.m_id, error_code::k_bad_message, "pos required", seq);
                return;
            }
            const bool was_playing = !tl.m_paused || (pb.m_hold != hold_t::none && room.m_resume_playing);
            pb.m_shifted = live;
            tl.m_position = clamp_pos(*position);
            tl.m_reference_time = m_now_ms;
            if (!live && item) {
                record_current_progress(room, true);
            }
            if (was_playing && room.m_settings.m_buffering_policy == buffering_policy_t::pause_all) {
                // Все перематываются и буферизуют; стартуем вместе, когда готовы.
                enter_hold(room, hold_t::buffering, true);
                broadcast_playback(room);
                return;
            }
            if (was_playing) {
                tl.m_paused = false;
                tl.m_reference_time = m_now_ms + m_config.m_start_lead_ms;
            }
            pb.m_hold = hold_t::none;
        } else if (type == msg::k_set_rate) {
            if (!rate || live) {
                send_error(session.m_id, error_code::k_bad_message, "rate required", seq);
                return;
            }
            tl.rebase(m_now_ms);
            tl.m_rate = *rate;
        }
        bump_playback(room);
        broadcast_playback(room);
    }

    // «Перезагрузить у всех»: каждый клиент заново получает ссылки потока и открывает его с текущей
    // позиции. Комната ждёт загрузки у всех (удержание loading), как при смене элемента, — так все
    // продолжают одновременно. Нужен, когда у участников пропал звук или видео, а сами клиенты сбой
    // не распознали.
    void on_reload(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                   std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_control)) {
            send_error(session.m_id, error_code::k_permission_denied, "no playback control permission", seq);
            return;
        }
        field_reader_t r(j);
        const std::string item_id = r.string("item", limits::k_max_id);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        auto& pb = room.m_playback;
        if (item_id != pb.m_timeline.m_item_id || item_id.empty()) {
            send_error(session.m_id, error_code::k_stale, "item changed", seq);
            return;
        }
        const bool was_playing = !pb.m_timeline.m_paused || (pb.m_hold != hold_t::none && room.m_resume_playing);
        log::info(k_log, "room {}: member {} reloads {} for everyone", room.m_id, member.m_info.m_id, item_id);
        enter_hold(room, hold_t::loading, was_playing);
        json_t message = make_message(msg::k_reload);
        message["item"] = item_id;
        message["by"] = member.m_info.m_id;
        // Сначала reload, затем playback: клиент начинает перезагрузку до того, как сообщит готовность
        // к новой ревизии удержания.
        broadcast(room, message);
        broadcast_playback(room);
    }

    void on_item_ended(room_t& room, member_rec_t& member, const json_t& j) {
        field_reader_t r(j);
        const std::string item_id = r.string("item", limits::k_max_id);
        auto& pb = room.m_playback;
        if (!r.ok() || item_id != pb.m_timeline.m_item_id || pb.m_hold != hold_t::none || pb.m_timeline.m_paused) {
            return;
        }
        const auto* item = find_item(room, item_id);
        if (!item) {
            return;
        }
        if (!item->m_is_live) {
            if (item->m_duration > 0) {
                if (pb.m_timeline.position_at(m_now_ms) < item->m_duration - m_config.m_ended_tolerance) {
                    return; // клиент убежал вперёд или сообщение устарело
                }
            } else if (!can(member, &permissions_t::m_control)) {
                return;
            }
        }
        if (!item->m_is_live && !is_live_item(*item)) {
            erase_progress(room, item->m_source, item->m_locator);
        }
        if (room.m_settings.m_repeat == repeat_t::one) {
            // Повтор элемента: та же шкала с начала, с запасом на перемотку у всех.
            auto& tl = pb.m_timeline;
            tl.m_position = 0;
            tl.m_reference_time = m_now_ms + m_config.m_start_lead_ms;
            tl.m_paused = false;
            pb.m_hold = hold_t::none;
            bump_playback(room);
            broadcast_playback(room);
        } else if (room.m_settings.m_auto_advance) {
            advance(room, true, false);
        } else {
            auto& tl = pb.m_timeline;
            tl.rebase(m_now_ms);
            if (item->m_duration > 0) {
                tl.m_position = item->m_duration;
            }
            tl.m_paused = true;
            bump_playback(room);
            broadcast_playback(room);
        }
    }

    void on_queue_command(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                          const json_t& j, std::optional<int64_t> seq) {
        const bool needs_control = type == msg::k_queue_play || type == msg::k_queue_next;
        if (!can(member, &permissions_t::m_queue) || (needs_control && !can(member, &permissions_t::m_control))) {
            send_error(session.m_id, error_code::k_permission_denied, "no queue permission", seq);
            return;
        }
        field_reader_t r(j);
        auto& items = room.m_queue.m_items;
        const std::string current = room.m_playback.m_timeline.m_item_id;

        if (type == msg::k_queue_add) {
            const json_t* list = r.array("items", limits::k_max_items_per_add);
            const std::string mode = r.string("mode", 8, false, "end");
            const bool unique = r.boolean("unique", false, false);
            if (!r.ok() || !list || (mode != "end" && mode != "next" && mode != "play")) {
                send_error(session.m_id, error_code::k_bad_message, r.ok() ? "bad mode" : r.error(), seq);
                return;
            }
            if (items.size() + list->size() > limits::k_max_queue) {
                send_error(session.m_id, error_code::k_limit, "queue is full", seq);
                return;
            }
            std::vector<media_item_t> added;
            std::vector<std::string> existing;
            for (const auto& entry : *list) {
                auto item = parse_media_item(entry);
                if (!item) {
                    send_error(session.m_id, error_code::k_bad_message, item.error().m_message, seq);
                    return;
                }
                if (is_live_item(*item)) {
                    // Показ трансляции всей комнате: только существующая трансляция этой комнаты.
                    const auto stream_id = parse_live_locator(item->m_locator);
                    const stream_rec_t* stream = stream_id ? find_stream(room, *stream_id) : nullptr;
                    if (!stream) {
                        send_error(session.m_id, error_code::k_not_found, "stream not found", seq);
                        return;
                    }
                    item->m_is_live = true;
                    item->m_duration = 0;
                    if (item->m_title.empty()) {
                        item->m_title = stream->m_info.m_name;
                    }
                }
                if (unique) {
                    const auto same = [&](const media_item_t& other) {
                        return other.m_source == item->m_source && other.m_locator == item->m_locator;
                    };
                    if (const auto it = std::ranges::find_if(items, same); it != items.end()) {
                        existing.push_back(it->m_id);
                        continue;
                    }
                    if (std::ranges::any_of(added, same)) {
                        continue;
                    }
                }
                item->m_id = std::format("i{}", room.m_next_item++);
                item->m_added_by = member.m_info.m_id;
                item->m_title = str::truncate_utf8(item->m_title.empty() ? item->m_locator : item->m_title,
                                                   limits::k_max_title);
                added.push_back(std::move(*item));
            }
            if (added.empty() && !existing.empty()) {
                if (mode == "play" && can(member, &permissions_t::m_control)) {
                    m_ack["items"] = json_t::array();
                    m_ack["existing"] = existing;
                    start_item(room, find_item(room, existing.front()), true);
                    return;
                }
                send_error(session.m_id, error_code::k_duplicate, "already in queue", seq);
                return;
            }
            if (added.empty()) {
                return;
            }
            m_ack["items"] = json_t::array();
            for (const auto& item : added) {
                m_ack["items"].push_back(item.m_id);
            }
            m_ack["existing"] = existing;
            auto insert_at = items.end();
            if (mode != "end") {
                const auto index = item_index(room, current);
                insert_at = index ? items.begin() + static_cast<std::ptrdiff_t>(*index + 1) : items.end();
            }
            const std::string first_id = added.front().m_id;
            items.insert(insert_at, std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
            ++room.m_queue.m_revision;
            broadcast_queue(room);
            const bool nothing_playing = current.empty() || !find_item(room, current) ||
                                         (room.m_playback.m_timeline.m_paused && room.m_playback.m_hold == hold_t::none &&
                                          is_finished(room));
            if ((mode == "play" && can(member, &permissions_t::m_control)) || nothing_playing) {
                start_item(room, find_item(room, first_id), true);
            }
        } else if (type == msg::k_queue_remove) {
            const std::string item_id = r.string("item", limits::k_max_id);
            const auto index = r.ok() ? item_index(room, item_id) : std::nullopt;
            if (!index) {
                send_error(session.m_id, error_code::k_not_found, "item not found", seq);
                return;
            }
            const bool removing_current = item_id == current;
            if (removing_current) {
                record_current_progress(room, false);
            }
            items.erase(items.begin() + static_cast<std::ptrdiff_t>(*index));
            ++room.m_queue.m_revision;
            broadcast_queue(room);
            if (removing_current) {
                const bool was_playing = !room.m_playback.m_timeline.m_paused || room.m_resume_playing;
                start_item(room, *index < items.size() ? &items[*index] : nullptr, was_playing, 0.0, false, false);
            }
        } else if (type == msg::k_queue_defer) {
            on_queue_defer(session, room, member, j, seq);
        } else if (type == msg::k_queue_move) {
            const std::string item_id = r.string("item", limits::k_max_id);
            const auto to = static_cast<size_t>(r.integer("index", 0, static_cast<int64_t>(limits::k_max_queue)));
            const auto index = r.ok() ? item_index(room, item_id) : std::nullopt;
            if (!index) {
                send_error(session.m_id, error_code::k_not_found, "item not found", seq);
                return;
            }
            if (j.contains("group_id")) {
                const auto group = r.string("group_id", limits::k_max_group_id);
                if (!r.ok()) {
                    send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
                    return;
                }
                std::string title;
                if (!group.empty()) {
                    const auto it = std::ranges::find(items, group, &media_item_t::m_group_id);
                    if (it == items.end()) {
                        send_error(session.m_id, error_code::k_not_found, "group not found", seq);
                        return;
                    }
                    title = it->m_group_title;
                }
                items[*index].m_group_id = group;
                items[*index].m_group_title = std::move(title);
            }
            media_item_t item = std::move(items[*index]);
            items.erase(items.begin() + static_cast<std::ptrdiff_t>(*index));
            const size_t target = std::min(to, items.size());
            items.insert(items.begin() + static_cast<std::ptrdiff_t>(target), std::move(item));
            ++room.m_queue.m_revision;
            broadcast_queue(room);
        } else if (type == msg::k_queue_play) {
            const std::string item_id = r.string("item", limits::k_max_id);
            const bool from_start = r.boolean("from_start", false, false);
            const auto* item = r.ok() ? find_item(room, item_id) : nullptr;
            if (!item) {
                send_error(session.m_id, error_code::k_not_found, "item not found", seq);
                return;
            }
            start_item(room, item, true, 0.0, from_start);
        } else if (type == msg::k_queue_next) {
            // Явно указывается текущий элемент: при одновременных «следующий» от двух
            // участников второй запрос окажется устаревшим и не пропустит лишний элемент.
            const std::string from = r.string("from", limits::k_max_id, false);
            if (!r.ok() || from != current) {
                send_error(session.m_id, error_code::k_stale, "current item changed", seq);
                return;
            }
            advance(room, true);
        } else if (type == msg::k_queue_clear) {
            record_current_progress(room, false);
            items.clear();
            ++room.m_queue.m_revision;
            broadcast_queue(room);
            start_item(room, nullptr, false, 0.0, false, false);
        } else if (type == msg::k_queue_update) {
            on_queue_update(session, room, member, r, seq);
        } else if (type == msg::k_queue_shuffle) {
            // Текущий элемент становится первым, остальные идут после него в случайном порядке.
            if (const auto index = item_index(room, current)) {
                std::rotate(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(*index),
                            items.begin() + static_cast<std::ptrdiff_t>(*index + 1));
            }
            const auto first = items.begin() + (find_item(room, current) ? 1 : 0);
            std::mt19937_64 rng(seed_from_hex(m_crypto.m_random_hex(8)));
            std::shuffle(first, items.end(), rng);
            ++room.m_queue.m_revision;
            broadcast_queue(room);
        } else {
            send_error(session.m_id, error_code::k_bad_message, "unknown queue command", seq);
        }
    }

    static uint64_t seed_from_hex(std::string_view hex) {
        uint64_t seed = 0;
        for (const char c : hex) {
            const int digit = c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0);
            seed = seed * 16 + static_cast<uint64_t>(digit);
        }
        return seed;
    }

    // Сведения об элементе, добавленном до их получения (заголовок, длительность и т. п.).
    // Обновить можно только свои элементы: остальным участникам это не нужно.
    void on_queue_update(session_t& session, room_t& room, member_rec_t& member, field_reader_t& r,
                         std::optional<int64_t> seq) {
        const json_t* entry = r.object("item");
        if (!r.ok() || !entry) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        auto update = parse_media_item(*entry);
        if (!update) {
            send_error(session.m_id, error_code::k_bad_message, update.error().m_message, seq);
            return;
        }
        bool changed = false;
        bool current_live_changed = false;
        for (auto& item : room.m_queue.m_items) {
            if (item.m_source != update->m_source || item.m_locator != update->m_locator ||
                item.m_added_by != member.m_info.m_id) {
                continue;
            }
            if (!update->m_title.empty()) {
                item.m_title = str::truncate_utf8(update->m_title, limits::k_max_title);
            }
            item.m_author = update->m_author;
            item.m_thumbnail = update->m_thumbnail;
            item.m_duration = update->m_duration;
            if (!update->m_group_id.empty()) {
                item.m_group_id = update->m_group_id;
            }
            if (!update->m_group_title.empty()) {
                item.m_group_title = str::truncate_utf8(update->m_group_title, limits::k_max_title);
            }
            if (item.m_is_live != update->m_is_live && item.m_id == room.m_playback.m_timeline.m_item_id) {
                current_live_changed = true;
            }
            item.m_is_live = update->m_is_live;
            changed = true;
        }
        if (!changed) {
            send_error(session.m_id, error_code::k_not_found, "item not found", seq);
            return;
        }
        if (update->m_duration > 0.0) {
            if (auto* prog = find_progress(room, update->m_source, update->m_locator); prog && prog->m_duration <= 0.0) {
                if (is_position_completed(prog->m_position, update->m_duration)) {
                    erase_progress(room, update->m_source, update->m_locator);
                } else {
                    prog->m_duration = update->m_duration;
                    broadcast_progress_update(room, *prog);
                }
            }
        }
        ++room.m_queue.m_revision;
        broadcast_queue(room);
        if (current_live_changed) {
            room.m_playback.m_is_live = update->m_is_live;
            room.m_playback.m_shifted = false;
            bump_playback(room);
            broadcast_playback(room);
        }
    }

    void on_set_repeat(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                       std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_control)) {
            send_error(session.m_id, error_code::k_permission_denied, "no control permission", seq);
            return;
        }
        field_reader_t r(j);
        const auto mode = parse_repeat(r.string("mode", 8));
        if (!r.ok() || !mode) {
            send_error(session.m_id, error_code::k_bad_message, r.ok() ? "bad repeat mode" : r.error(), seq);
            return;
        }
        if (room.m_settings.m_repeat != *mode) {
            room.m_settings.m_repeat = *mode;
            broadcast_settings(room);
        }
    }

    void on_streamer_add(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                         std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_queue)) {
            send_error(session.m_id, error_code::k_permission_denied, "no queue permission", seq);
            return;
        }
        field_reader_t r(j);
        const json_t* streamer_json = r.object("streamer");
        if (!r.ok() || !streamer_json) {
            violation(session);
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        auto parsed = parse_streamer(*streamer_json);
        if (!parsed) {
            violation(session);
            send_error(session.m_id, error_code::k_bad_message, parsed.error().m_message, seq);
            return;
        }
        if (room.m_streamers.size() >= limits::k_max_streamers) {
            send_error(session.m_id, error_code::k_limit, "too many streamers", seq);
            return;
        }
        const std::string key_channel = str::to_lower(parsed->m_channel);
        const bool dup = std::ranges::any_of(room.m_streamers, [&](const streamer_t& s) {
            return s.m_platform == parsed->m_platform && str::to_lower(s.m_channel) == key_channel;
        });
        if (dup) {
            send_error(session.m_id, error_code::k_duplicate, "streamer already in room", seq);
            return;
        }
        parsed->m_id = m_crypto.m_random_hex(8);
        parsed->m_name = sanitize_name(parsed->m_name, parsed->m_channel, limits::k_max_streamer_name);
        m_ack["id"] = parsed->m_id;
        room.m_streamers.push_back(std::move(*parsed));
        save_state(room);
        broadcast_streamers(room);
    }

    void on_streamer_remove(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                            std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_queue)) {
            send_error(session.m_id, error_code::k_permission_denied, "no queue permission", seq);
            return;
        }
        field_reader_t r(j);
        const std::string id = r.string("id", limits::k_max_id);
        if (!r.ok() || id.empty()) {
            send_error(session.m_id, error_code::k_bad_message, r.ok() ? "empty id" : r.error(), seq);
            return;
        }
        const auto it = std::ranges::find_if(room.m_streamers, [&](const streamer_t& s) { return s.m_id == id; });
        if (it == room.m_streamers.end()) {
            send_error(session.m_id, error_code::k_not_found, "streamer not found", seq);
            return;
        }
        room.m_streamers.erase(it);
        save_state(room);
        broadcast_streamers(room);
    }

    static bool same_media(const media_item_t& a, const media_item_t& b) {
        return a.m_source == b.m_source && a.m_locator == b.m_locator;
    }

    std::string assign_deferred_item_id(room_t& room) {
        return std::format("di{}", room.m_next_deferred_item++);
    }

    void on_queue_defer(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                        std::optional<int64_t> seq) {
        field_reader_t r(j);
        const auto single_id = r.optional_string("item", limits::k_max_id);
        const json_t* list_json = r.array("items", limits::k_max_queue, false);
        const std::string group_id_arg = r.string("group_id", limits::k_max_group_id, false);
        const std::string group_title_arg = r.string("group_title", limits::k_max_title, false);
        const bool keep_pos = r.boolean("keep_position", false, true);
        if (!r.ok() || (single_id && list_json) || (!single_id && !list_json)) {
            send_error(session.m_id, error_code::k_bad_message,
                       r.ok() ? "provide either item or items" : r.error(), seq);
            return;
        }
        auto& qitems = room.m_queue.m_items;
        const std::string current = room.m_playback.m_timeline.m_item_id;
        const bool was_playing = !room.m_playback.m_timeline.m_paused || room.m_resume_playing;
        auto& entries = room.m_deferred.m_entries;

        if (single_id) {
            const auto index = item_index(room, *single_id);
            if (!index) {
                send_error(session.m_id, error_code::k_not_found, "item not found", seq);
                return;
            }
            const media_item_t& qitem = qitems[*index];
            if (is_live_item(qitem) || qitem.m_is_live) {
                send_error(session.m_id, error_code::k_bad_message, "live items cannot be deferred", seq);
                return;
            }
            const bool removing_current = qitem.m_id == current;
            if (removing_current) {
                if (keep_pos) {
                    record_current_progress(room, false);
                } else {
                    erase_progress(room, qitem.m_source, qitem.m_locator, false);
                }
            }
            const double save_pos = progress_position(room, qitem);

            media_item_t stored = qitem;
            stored.m_id = assign_deferred_item_id(room);
            stored.m_added_by.clear();
            stored.m_group_id.clear();
            stored.m_group_title.clear();

            const auto existing = std::ranges::find_if(entries, [&](const deferred_entry_t& e) {
                return e.m_kind == deferred_kind_t::video && !e.m_items.empty() && same_media(e.m_items.front(), stored);
            });
            std::string entry_id;
            if (existing != entries.end()) {
                existing->m_position = save_pos;
                existing->m_added_by = member.m_info.m_name;
                existing->m_added_at = current_unix_seconds();
                if (!stored.m_title.empty()) {
                    existing->m_title = stored.m_title;
                }
                if (!stored.m_thumbnail.empty()) {
                    existing->m_thumbnail = stored.m_thumbnail;
                }
                entry_id = existing->m_id;
                std::rotate(entries.begin(), existing, existing + 1);
            } else {
                if (entries.size() >= limits::k_max_deferred_entries ||
                    deferred_item_count(room) + 1 > limits::k_max_deferred_items) {
                    send_error(session.m_id, error_code::k_limit, "deferred list is full", seq);
                    return;
                }
                deferred_entry_t entry;
                entry.m_id = std::format("d{}", room.m_next_deferred++);
                entry.m_kind = deferred_kind_t::video;
                entry.m_title = stored.m_title.empty() ? stored.m_locator : stored.m_title;
                entry.m_author = stored.m_author;
                entry.m_thumbnail = stored.m_thumbnail;
                entry.m_added_by = member.m_info.m_name;
                entry.m_added_at = current_unix_seconds();
                entry.m_position = save_pos;
                entry.m_total_items = 1;
                entry.m_items.push_back(std::move(stored));
                entry_id = entry.m_id;
                entries.insert(entries.begin(), std::move(entry));
            }

            qitems.erase(qitems.begin() + static_cast<std::ptrdiff_t>(*index));
            ++room.m_queue.m_revision;
            ++room.m_deferred.m_revision;
            m_ack["entry"] = entry_id;
            broadcast_queue(room);
            broadcast_deferred(room);
            if (removing_current) {
                start_item(room, *index < qitems.size() ? &qitems[*index] : nullptr, was_playing, 0.0, false, false);
            }
            return;
        }

        // Откладывание набора элементов очереди (плейлист / остаток плейлиста).
        std::set<std::string> requested_ids;
        for (const auto& id_json : *list_json) {
            if (!id_json.is_string()) {
                send_error(session.m_id, error_code::k_bad_message, "items must be string ids", seq);
                return;
            }
            const auto& id = id_json.get_ref<const std::string&>();
            if (id.size() > limits::k_max_id) {
                send_error(session.m_id, error_code::k_bad_message, "item id too long", seq);
                return;
            }
            requested_ids.insert(id);
        }
        std::vector<size_t> matched_indices;
        bool had_live = false;
        for (size_t i = 0; i < qitems.size(); ++i) {
            if (!requested_ids.contains(qitems[i].m_id)) {
                continue;
            }
            if (is_live_item(qitems[i]) || qitems[i].m_is_live) {
                had_live = true;
                continue;
            }
            matched_indices.push_back(i);
        }
        if (matched_indices.empty()) {
            send_error(session.m_id, had_live ? error_code::k_bad_message : error_code::k_not_found,
                       had_live ? "live items cannot be deferred" : "items not found", seq);
            return;
        }

        std::string gid = group_id_arg;
        std::string gtitle = group_title_arg;
        for (const size_t idx : matched_indices) {
            if (gid.empty() && !qitems[idx].m_group_id.empty()) {
                gid = qitems[idx].m_group_id;
            }
            if (gtitle.empty() && !qitems[idx].m_group_title.empty()) {
                gtitle = qitems[idx].m_group_title;
            }
        }
        if (gid.empty()) {
            gid = std::format("dg{}", room.m_next_deferred);
        }
        if (gtitle.empty()) {
            const auto& first = qitems[matched_indices.front()];
            gtitle = first.m_title.empty() ? first.m_locator : first.m_title;
        }

        const auto existing_pl = std::ranges::find_if(entries, [&](const deferred_entry_t& e) {
            return e.m_kind == deferred_kind_t::playlist && e.m_group_id == gid;
        });

        std::string entry_id;
        const size_t cur_total = deferred_item_count(room);
        if (existing_pl != entries.end()) {
            std::vector<media_item_t> to_append;
            for (const size_t idx : matched_indices) {
                media_item_t stored = qitems[idx];
                stored.m_added_by.clear();
                stored.m_group_id.clear();
                stored.m_group_title.clear();
                const bool dup_existing = std::ranges::any_of(existing_pl->m_items, [&](const media_item_t& x) {
                    return same_media(x, stored);
                });
                const bool dup_new = std::ranges::any_of(to_append, [&](const media_item_t& x) {
                    return same_media(x, stored);
                });
                if (!dup_existing && !dup_new) {
                    to_append.push_back(std::move(stored));
                }
            }
            if (cur_total + to_append.size() > limits::k_max_deferred_items) {
                send_error(session.m_id, error_code::k_limit, "deferred list is full", seq);
                return;
            }
            for (auto& item : to_append) {
                item.m_id = assign_deferred_item_id(room);
                existing_pl->m_items.push_back(std::move(item));
            }
            existing_pl->m_total_items =
                std::max<uint32_t>(existing_pl->m_total_items, static_cast<uint32_t>(existing_pl->m_items.size()));
            existing_pl->m_added_by = member.m_info.m_name;
            existing_pl->m_added_at = current_unix_seconds();
            entry_id = existing_pl->m_id;
            std::rotate(entries.begin(), existing_pl, existing_pl + 1);
        } else {
            if (entries.size() >= limits::k_max_deferred_entries ||
                cur_total + matched_indices.size() > limits::k_max_deferred_items) {
                send_error(session.m_id, error_code::k_limit, "deferred list is full", seq);
                return;
            }
            deferred_entry_t entry;
            entry.m_id = std::format("d{}", room.m_next_deferred++);
            entry.m_kind = deferred_kind_t::playlist;
            entry.m_group_id = gid;
            entry.m_title = str::truncate_utf8(gtitle, limits::k_max_title);
            entry.m_author = qitems[matched_indices.front()].m_author;
            entry.m_thumbnail = qitems[matched_indices.front()].m_thumbnail;
            entry.m_added_by = member.m_info.m_name;
            entry.m_added_at = current_unix_seconds();
            entry.m_total_items = static_cast<uint32_t>(matched_indices.size());
            entry.m_items.reserve(matched_indices.size());
            for (const size_t idx : matched_indices) {
                media_item_t stored = qitems[idx];
                stored.m_id = assign_deferred_item_id(room);
                stored.m_added_by.clear();
                stored.m_group_id.clear();
                stored.m_group_title.clear();
                entry.m_items.push_back(std::move(stored));
            }
            entry_id = entry.m_id;
            entries.insert(entries.begin(), std::move(entry));
        }

        const auto cur_idx = item_index(room, current);
        const bool cur_removed = cur_idx && std::ranges::binary_search(matched_indices, *cur_idx);
        size_t next_after_removal = 0;
        if (cur_removed) {
            for (const size_t idx : matched_indices) {
                if (idx < *cur_idx) {
                    ++next_after_removal;
                }
            }
            next_after_removal = *cur_idx - next_after_removal;
        }
        std::set<std::string> remove_ids;
        for (const size_t idx : matched_indices) {
            remove_ids.insert(qitems[idx].m_id);
        }
        if (cur_removed && keep_pos) {
            record_current_progress(room, false);
        }
        std::erase_if(qitems, [&](const media_item_t& item) { return remove_ids.contains(item.m_id); });
        ++room.m_queue.m_revision;
        ++room.m_deferred.m_revision;
        m_ack["entry"] = entry_id;
        broadcast_queue(room);
        broadcast_deferred(room);
        if (cur_removed) {
            start_item(room, next_after_removal < qitems.size() ? &qitems[next_after_removal] : nullptr, was_playing,
                       0.0, false, false);
        }
    }

    void on_deferred_command(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                             const json_t& j, std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_queue)) {
            send_error(session.m_id, error_code::k_permission_denied, "no queue permission", seq);
            return;
        }
        field_reader_t r(j);
        auto& entries = room.m_deferred.m_entries;

        if (type == msg::k_deferred_add) {
            const json_t* list = r.array("items", limits::k_max_deferred_items_per_add);
            const std::string group_id = r.string("group_id", limits::k_max_group_id, false);
            const std::string title = r.string("title", limits::k_max_title, false);
            const double pos = r.number("pos", 0, limits::k_max_duration, false, 0.0);
            const auto total_req =
                r.integer("total_items", 0, static_cast<int64_t>(limits::k_max_deferred_items), false, 0);
            const bool merge = r.boolean("merge", false, false);
            if (!r.ok() || !list || list->empty()) {
                send_error(session.m_id, error_code::k_bad_message, r.ok() ? "empty items" : r.error(), seq);
                return;
            }
            std::vector<media_item_t> parsed_items;
            parsed_items.reserve(list->size());
            for (const auto& item_json : *list) {
                auto item = parse_media_item(item_json);
                if (!item) {
                    send_error(session.m_id, error_code::k_bad_message, item.error().m_message, seq);
                    return;
                }
                if (is_live_item(*item) || item->m_is_live) {
                    send_error(session.m_id, error_code::k_bad_message, "live items cannot be deferred", seq);
                    return;
                }
                item->m_added_by.clear();
                item->m_title = str::truncate_utf8(item->m_title.empty() ? item->m_locator : item->m_title,
                                                   limits::k_max_title);
                parsed_items.push_back(std::move(*item));
            }

            const bool is_playlist = !group_id.empty() || parsed_items.size() > 1 ||
                                     (!parsed_items.front().m_group_id.empty() && !title.empty());
            const size_t cur_total = deferred_item_count(room);
            if (!is_playlist) {
                media_item_t& item = parsed_items.front();
                const bool dup = std::ranges::any_of(entries, [&](const deferred_entry_t& e) {
                    return e.m_kind == deferred_kind_t::video && !e.m_items.empty() &&
                           same_media(e.m_items.front(), item);
                });
                if (dup) {
                    send_error(session.m_id, error_code::k_duplicate, "already in deferred", seq);
                    return;
                }
                if (entries.size() >= limits::k_max_deferred_entries ||
                    cur_total + 1 > limits::k_max_deferred_items) {
                    send_error(session.m_id, error_code::k_limit, "deferred list is full", seq);
                    return;
                }
                item.m_id = assign_deferred_item_id(room);
                item.m_group_id.clear();
                item.m_group_title.clear();
                if (pos > 0.0) {
                    set_progress(room, item.m_source, item.m_locator, pos, item.m_duration, false);
                }
                const double effective_pos = progress_position(room, item);
                deferred_entry_t entry;
                entry.m_id = std::format("d{}", room.m_next_deferred++);
                entry.m_kind = deferred_kind_t::video;
                entry.m_title = str::truncate_utf8(title.empty() ? item.m_title : title, limits::k_max_title);
                entry.m_author = item.m_author;
                entry.m_thumbnail = item.m_thumbnail;
                entry.m_added_by = member.m_info.m_name;
                entry.m_added_at = current_unix_seconds();
                entry.m_position = effective_pos;
                entry.m_total_items = 1;
                entry.m_items.push_back(std::move(item));
                m_ack["entry"] = entry.m_id;
                entries.insert(entries.begin(), std::move(entry));
            } else {
                std::string gid = !group_id.empty() ? group_id : parsed_items.front().m_group_id;
                if (gid.empty()) {
                    gid = std::format("dg{}", room.m_next_deferred);
                }
                const auto existing = std::ranges::find_if(entries, [&](const deferred_entry_t& e) {
                    return e.m_kind == deferred_kind_t::playlist && e.m_group_id == gid;
                });
                if (existing != entries.end()) {
                    if (!merge) {
                        send_error(session.m_id, error_code::k_duplicate, "already in deferred", seq);
                        return;
                    }
                    std::vector<media_item_t> to_append;
                    for (auto& item : parsed_items) {
                        item.m_group_id.clear();
                        item.m_group_title.clear();
                        const bool dup_existing = std::ranges::any_of(
                            existing->m_items, [&](const media_item_t& x) { return same_media(x, item); });
                        const bool dup_new =
                            std::ranges::any_of(to_append, [&](const media_item_t& x) { return same_media(x, item); });
                        if (!dup_existing && !dup_new) {
                            to_append.push_back(std::move(item));
                        }
                    }
                    if (cur_total + to_append.size() > limits::k_max_deferred_items) {
                        send_error(session.m_id, error_code::k_limit, "deferred list is full", seq);
                        return;
                    }
                    for (auto& item : to_append) {
                        item.m_id = assign_deferred_item_id(room);
                        existing->m_items.push_back(std::move(item));
                    }
                    existing->m_total_items = static_cast<uint32_t>(std::max<size_t>(
                        {existing->m_total_items, static_cast<size_t>(total_req), existing->m_items.size()}));
                    m_ack["entry"] = existing->m_id;
                } else {
                    if (entries.size() >= limits::k_max_deferred_entries ||
                        cur_total + parsed_items.size() > limits::k_max_deferred_items) {
                        send_error(session.m_id, error_code::k_limit, "deferred list is full", seq);
                        return;
                    }
                    std::string resolved_title = title;
                    if (resolved_title.empty()) {
                        resolved_title = !parsed_items.front().m_group_title.empty()
                                             ? parsed_items.front().m_group_title
                                             : parsed_items.front().m_title;
                    }
                    deferred_entry_t entry;
                    entry.m_id = std::format("d{}", room.m_next_deferred++);
                    entry.m_kind = deferred_kind_t::playlist;
                    entry.m_group_id = gid;
                    entry.m_title = str::truncate_utf8(resolved_title, limits::k_max_title);
                    entry.m_author = parsed_items.front().m_author;
                    entry.m_thumbnail = parsed_items.front().m_thumbnail;
                    entry.m_added_by = member.m_info.m_name;
                    entry.m_added_at = current_unix_seconds();
                    entry.m_total_items = static_cast<uint32_t>(
                        std::max<size_t>(static_cast<size_t>(total_req), parsed_items.size()));
                    for (auto& item : parsed_items) {
                        item.m_id = assign_deferred_item_id(room);
                        item.m_group_id.clear();
                        item.m_group_title.clear();
                        entry.m_items.push_back(std::move(item));
                    }
                    m_ack["entry"] = entry.m_id;
                    entries.insert(entries.begin(), std::move(entry));
                }
            }
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        } else if (type == msg::k_deferred_take) {
            const std::string entry_id = r.string("entry", limits::k_max_id);
            const std::string sub_item_id = r.string("item", limits::k_max_id, false);
            const std::string mode = r.string("mode", 8, false, "end");
            const bool from_start = r.boolean("from_start", false, false);
            if (!r.ok() || (mode != "end" && mode != "next" && mode != "play")) {
                send_error(session.m_id, error_code::k_bad_message, r.ok() ? "bad mode" : r.error(), seq);
                return;
            }
            const auto eidx = deferred_index(room, entry_id);
            if (!eidx) {
                send_error(session.m_id, error_code::k_not_found, "deferred entry not found", seq);
                return;
            }
            deferred_entry_t& entry = entries[*eidx];
            std::vector<media_item_t> taken;
            std::optional<size_t> sub_idx;
            if (!sub_item_id.empty()) {
                const auto it = std::ranges::find_if(entry.m_items,
                                                     [&](const media_item_t& i) { return i.m_id == sub_item_id; });
                if (it == entry.m_items.end()) {
                    send_error(session.m_id, error_code::k_not_found, "deferred item not found", seq);
                    return;
                }
                sub_idx = static_cast<size_t>(it - entry.m_items.begin());
                taken.push_back(*it);
            } else {
                taken = entry.m_items;
            }
            auto& qitems = room.m_queue.m_items;
            if (qitems.size() + taken.size() > limits::k_max_queue) {
                send_error(session.m_id, error_code::k_limit, "queue is full", seq);
                return;
            }
            const bool from_playlist = entry.m_kind == deferred_kind_t::playlist;
            const std::string group_id = from_playlist ? entry.m_group_id : std::string();
            const std::string group_title = from_playlist ? entry.m_title : std::string();

            m_ack["items"] = json_t::array();
            for (auto& item : taken) {
                item.m_id = std::format("i{}", room.m_next_item++);
                item.m_added_by = member.m_info.m_id;
                if (from_playlist) {
                    item.m_group_id = group_id;
                    item.m_group_title = group_title;
                }
                m_ack["items"].push_back(item.m_id);
            }
            const std::string first_id = taken.front().m_id;
            if (from_start && !taken.empty()) {
                erase_progress(room, taken.front().m_source, taken.front().m_locator, false);
            }

            // Удаляем из полки взятое видео или всю запись.
            if (sub_idx) {
                entry.m_items.erase(entry.m_items.begin() + static_cast<std::ptrdiff_t>(*sub_idx));
                if (entry.m_items.empty()) {
                    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(*eidx));
                }
            } else {
                entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(*eidx));
            }

            const std::string current = room.m_playback.m_timeline.m_item_id;
            auto insert_at = qitems.end();
            if (mode != "end") {
                if (const auto cur_idx = item_index(room, current)) {
                    size_t pos_idx = *cur_idx + 1;
                    // «Следующим» не разрывает блок плейлиста, который сейчас играет.
                    if (mode == "next" && !qitems[*cur_idx].m_group_id.empty() &&
                        qitems[*cur_idx].m_group_id != group_id) {
                        while (pos_idx < qitems.size() && qitems[pos_idx].m_group_id == qitems[*cur_idx].m_group_id) {
                            ++pos_idx;
                        }
                    }
                    insert_at = qitems.begin() + static_cast<std::ptrdiff_t>(pos_idx);
                }
            }
            qitems.insert(insert_at, std::make_move_iterator(taken.begin()), std::make_move_iterator(taken.end()));
            ++room.m_deferred.m_revision;
            ++room.m_queue.m_revision;
            broadcast_deferred(room);
            broadcast_queue(room);

            const bool nothing_playing = current.empty() || !find_item(room, current) ||
                                         (room.m_playback.m_timeline.m_paused &&
                                          room.m_playback.m_hold == hold_t::none && is_finished(room));
            if ((mode == "play" && can(member, &permissions_t::m_control)) || nothing_playing) {
                start_item(room, find_item(room, first_id), true, 0.0, from_start);
            }
        } else if (type == msg::k_deferred_remove) {
            const std::string entry_id = r.string("entry", limits::k_max_id);
            const std::string sub_item_id = r.string("item", limits::k_max_id, false);
            const auto eidx = r.ok() ? deferred_index(room, entry_id) : std::nullopt;
            if (!eidx) {
                send_error(session.m_id, error_code::k_not_found, "deferred entry not found", seq);
                return;
            }
            if (!sub_item_id.empty()) {
                auto& sub_items = entries[*eidx].m_items;
                const auto it = std::ranges::find_if(sub_items,
                                                     [&](const media_item_t& i) { return i.m_id == sub_item_id; });
                if (it == sub_items.end()) {
                    send_error(session.m_id, error_code::k_not_found, "deferred item not found", seq);
                    return;
                }
                sub_items.erase(it);
                if (sub_items.empty()) {
                    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(*eidx));
                }
            } else {
                entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(*eidx));
            }
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        } else if (type == msg::k_deferred_move) {
            const std::string entry_id = r.string("entry", limits::k_max_id);
            const auto to =
                static_cast<size_t>(r.integer("index", 0, static_cast<int64_t>(limits::k_max_deferred_entries)));
            const auto eidx = r.ok() ? deferred_index(room, entry_id) : std::nullopt;
            if (!eidx) {
                send_error(session.m_id, error_code::k_not_found, "deferred entry not found", seq);
                return;
            }
            deferred_entry_t moved = std::move(entries[*eidx]);
            entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(*eidx));
            const size_t target = std::min(to, entries.size());
            entries.insert(entries.begin() + static_cast<std::ptrdiff_t>(target), std::move(moved));
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        } else if (type == msg::k_deferred_update) {
            const std::string entry_id = r.string("entry", limits::k_max_id);
            const double pos = r.number("pos", 0, limits::k_max_duration);
            const auto eidx = r.ok() ? deferred_index(room, entry_id) : std::nullopt;
            if (!r.ok()) {
                send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
                return;
            }
            if (!eidx) {
                send_error(session.m_id, error_code::k_not_found, "deferred entry not found", seq);
                return;
            }
            if (entries[*eidx].m_kind != deferred_kind_t::video) {
                send_error(session.m_id, error_code::k_bad_message, "position is only for deferred videos", seq);
                return;
            }
            if (!entries[*eidx].m_items.empty()) {
                const auto& item = entries[*eidx].m_items.front();
                if (pos > 0.0) {
                    set_progress(room, item.m_source, item.m_locator, pos, item.m_duration, false);
                } else {
                    erase_progress(room, item.m_source, item.m_locator, false);
                }
                entries[*eidx].m_position = impl_t::progress_position(room, item);
            } else {
                entries[*eidx].m_position = pos;
            }
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        } else if (type == msg::k_deferred_clear) {
            entries.clear();
            ++room.m_deferred.m_revision;
            broadcast_deferred(room);
        } else {
            send_error(session.m_id, error_code::k_bad_message, "unknown deferred command", seq);
        }
    }

    void on_progress_forget(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                            std::optional<int64_t> seq) {
        if (!can(member, &permissions_t::m_queue)) {
            send_error(session.m_id, error_code::k_permission_denied, "no queue permission", seq);
            return;
        }
        field_reader_t r(j);
        const std::string source = r.string("source", limits::k_max_source);
        const std::string locator = r.string("locator", limits::k_max_locator);
        if (!r.ok() || source.empty() || locator.empty()) {
            send_error(session.m_id, error_code::k_bad_message,
                       r.ok() ? "empty source or locator" : r.error(), seq);
            return;
        }
        erase_progress(room, source, locator, true);
    }

    bool is_finished(const room_t& room) const {
        const auto* item = find_item(room, room.m_playback.m_timeline.m_item_id);
        if (!item || item->m_duration <= 0) {
            return false;
        }
        const auto index = item_index(room, item->m_id);
        const bool last = index && *index + 1 >= room.m_queue.m_items.size();
        return room.m_playback.m_timeline.m_position >= item->m_duration - 0.5 && last;
    }

    void on_owner_command(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                          const json_t& j, std::optional<int64_t> seq) {
        if (member.m_info.m_role != role_t::owner) {
            send_error(session.m_id, error_code::k_permission_denied, "owner only", seq);
            return;
        }
        field_reader_t r(j);
        if (type == msg::k_update_settings) {
            const auto name = r.optional_string("name", limits::k_max_room_name * 4);
            const auto visibility = r.optional_string("visibility", 16);
            const auto password = r.optional_string("password", limits::k_max_password);
            const auto policy = r.optional_string("buffering", 24);
            const auto auto_advance = r.optional_boolean("auto_advance");
            const auto skip_sponsors = r.optional_boolean("skip_sponsors");
            const json_t* default_perms = r.object("default_perms", false);
            const json_t* background_json = r.object("background", false);
            const auto owner_key = r.optional_string("owner_key", limits::k_max_password);
            if (!r.ok()) {
                send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
                return;
            }
            auto& s = room.m_settings;
            if (name) {
                s.m_name = sanitize_name(*name, s.m_name, limits::k_max_room_name);
            }
            if (visibility) {
                const auto v = parse_visibility(*visibility);
                if (!v) {
                    send_error(session.m_id, error_code::k_bad_message, "bad visibility", seq);
                    return;
                }
                s.m_visibility = *v;
            }
            if (policy) {
                const auto p = parse_buffering_policy(*policy);
                if (!p) {
                    send_error(session.m_id, error_code::k_bad_message, "bad buffering policy", seq);
                    return;
                }
                s.m_buffering_policy = *p;
            }
            if (password) {
                room.m_password_hash = password->empty() ? std::string() : m_crypto.m_hash_password(*password);
                s.m_has_password = !password->empty();
            }
            if (skip_sponsors) {
                s.m_skip_sponsors = *skip_sponsors;
            }
            if (auto_advance) {
                s.m_auto_advance = *auto_advance;
            }
            if (owner_key) {
                room.m_owner_key_hash = owner_key->empty() ? std::string() : m_crypto.m_hash_password(*owner_key);
                s.m_has_owner_key = !owner_key->empty();
                if (room.m_persistent && m_owner_key_listener) {
                    m_owner_key_listener(room.m_id, room.m_owner_key_hash);
                }
            }
            if (default_perms) {
                auto perms = parse_permissions(*default_perms);
                if (!perms) {
                    send_error(session.m_id, error_code::k_bad_message, perms.error().m_message, seq);
                    return;
                }
                s.m_default_perms = *perms;
            }
            if (background_json) {
                auto background = parse_background(*background_json);
                if (!background) {
                    send_error(session.m_id, error_code::k_bad_message, background.error().m_message, seq);
                    return;
                }
                if (background->m_kind == background_kind_t::image) {
                    const auto meta = m_asset_lookup ? m_asset_lookup(background->m_asset) : std::nullopt;
                    if (!meta) {
                        send_error(session.m_id, error_code::k_not_found, "background asset not found", seq);
                        return;
                    }
                    // Размеры — из проверенного сервером файла, а не со слов клиента.
                    background->m_width = meta->m_width;
                    background->m_height = meta->m_height;
                    background->m_origin = sanitize_name(background->m_origin, "", limits::k_max_origin);
                } else {
                    background = background_t{};
                }
                s.m_background = std::move(*background);
            }
            broadcast_settings(room);
            return;
        }

        const std::string target_id = r.string("member", limits::k_max_id);
        member_rec_t* target = r.ok() ? find_member(room, target_id) : nullptr;
        if (!target || target == &member) {
            send_error(session.m_id, error_code::k_not_found, "member not found", seq);
            return;
        }
        if (type == msg::k_set_permissions) {
            const json_t* perms_json = r.object("perms");
            auto perms = perms_json ? parse_permissions(*perms_json) : result_t<permissions_t>(make_error(errc_t::parse, r.error()));
            if (!perms) {
                send_error(session.m_id, error_code::k_bad_message, perms.error().m_message, seq);
                return;
            }
            target->m_info.m_perms = *perms;
            if (target->companion()) {
                save_companions(room);
            }
            if (!perms->m_stream && target->m_info.m_role != role_t::owner) {
                end_member_streams(room, target_id, "permission revoked");
            }
        } else if (type == msg::k_transfer_owner) {
            if (target->companion()) {
                send_error(session.m_id, error_code::k_permission_denied, "a browser extension cannot own a room", seq);
                return;
            }
            member.m_info.m_role = role_t::member;
            member.m_info.m_perms = permissions_t{true, true};
            target->m_info.m_role = role_t::owner;
        } else if (type == msg::k_kick) {
            if (target->m_session) {
                json_t kicked = make_message(msg::k_kicked);
                send(*target->m_session, kicked);
                if (auto it = m_sessions.find(*target->m_session); it != m_sessions.end()) {
                    it->second.m_room_id.clear();
                    it->second.m_member_id.clear();
                }
            }
            remove_member(room, target_id, "kicked");
            return;
        }
        broadcast_members(room);
    }

    // Участник, знающий ключ владельца, становится владельцем — например, с другого компьютера.
    void on_claim_owner(session_t& session, room_t& room, member_rec_t& member, const json_t& j,
                        std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string key = r.string("key", limits::k_max_password);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        if (room.m_owner_key_hash.empty()) {
            send_error(session.m_id, error_code::k_not_found, "owner key is not set", seq);
            return;
        }
        if (!password_attempt_allowed(session)) {
            send_error(session.m_id, error_code::k_rate_limited, "too many attempts", seq);
            return;
        }
        if (!m_crypto.m_verify_password(key, room.m_owner_key_hash)) {
            violation(session);
            send_error(session.m_id, error_code::k_wrong_password, "wrong owner key", seq);
            return;
        }
        for (auto& other : room.m_members) {
            if (other.m_info.m_role == role_t::owner) {
                other.m_info.m_role = role_t::member;
                other.m_info.m_perms = permissions_t{true, true};
            }
        }
        member.m_info.m_role = role_t::owner;
        member.m_info.m_perms = permissions_t{true, true};
        log::info(k_log, "room {}: member {} claimed ownership by key", room.m_id, member.m_info.m_id);
        broadcast_members(room);
    }

    std::vector<companion_record_t> companion_records(const room_t& room) const {
        std::vector<companion_record_t> out;
        for (const auto& member : room.m_members) {
            if (member.companion()) {
                out.push_back({member.m_info.m_id, member.m_info.m_name, member.m_info.m_perms,
                               member.m_companion_token_hash, member.m_companion_expires_ms});
            }
        }
        return out;
    }

    void save_companions(room_t& room) {
        for (auto& member : room.m_members) {
            member.m_companion_saved_expiry_ms = member.m_companion_expires_ms;
        }
        if (room.m_persistent && m_companion_listener) {
            m_companion_listener(room.m_id, companion_records(room));
        }
    }

    static size_t companion_count(const room_t& room) {
        return static_cast<size_t>(std::ranges::count_if(room.m_members, [](const auto& m) { return m.companion(); }));
    }

    std::string make_pairing_code() {
        const std::string hex = m_crypto.m_random_hex(k_pairing_code_chars);
        std::string code;
        for (size_t i = 0; i + 1 < hex.size() && code.size() < k_pairing_code_chars; i += 2) {
            int value = 0;
            std::from_chars(hex.data() + i, hex.data() + i + 2, value, 16);
            code.push_back(k_code_alphabet[static_cast<size_t>(value) % k_code_alphabet.size()]);
        }
        return code;
    }

    static std::string normalize_pairing_code(std::string_view text) {
        std::string out;
        for (char c : text) {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            }
            if (c == 'O') {
                c = '0';
            } else if (c == 'I' || c == 'L') {
                c = '1';
            }
            if (k_code_alphabet.find(c) != std::string_view::npos) {
                out.push_back(c);
            } else if (c != '-' && c != ' ') {
                return {};
            }
        }
        return out;
    }

    bool pairing_attempt_allowed(session_t& session) {
        auto& times = m_pairing_attempts[session.m_ip];
        while (!times.empty() && m_now_ms - times.front() > 60'000) {
            times.pop_front();
        }
        if (times.size() >= m_config.m_pairing_attempts_per_ip_per_minute || !password_attempt_allowed(session)) {
            return false;
        }
        times.push_back(m_now_ms);
        return true;
    }

    void on_companion_code(session_t& session, room_t& room, member_rec_t& member, std::optional<int64_t> seq) {
        if (companion_count(room) >= m_config.m_max_companions_per_room) {
            send_error(session.m_id, error_code::k_limit, "too many browser extensions in this room", seq);
            return;
        }
        std::erase_if(m_pairing_codes, [&](const auto& entry) {
            return entry.second.m_room_id == room.m_id && entry.second.m_issuer_id == member.m_info.m_id;
        });
        std::string code;
        do {
            code = make_pairing_code();
        } while (m_pairing_codes.contains(code));
        const permissions_t perms = member.m_info.m_role == role_t::owner ? permissions_t{true, true}
                                                                            : member.m_info.m_perms;
        m_pairing_codes[code] = {room.m_id, member.m_info.m_id, member.m_info.m_name, perms,
                                 m_now_ms + m_config.m_pairing_code_ttl_ms};
        json_t j = make_message(msg::k_companion_code);
        j["code"] = std::format("{}-{}", code.substr(0, 4), code.substr(4));
        j["expires_in"] = m_config.m_pairing_code_ttl_ms / 1000;
        if (seq) {
            j["seq"] = *seq;
        }
        send(session.m_id, j);
    }

    void on_companion_pair(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string code = normalize_pairing_code(r.string("code", limits::k_max_pairing_code));
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        if (!pairing_attempt_allowed(session)) {
            send_error(session.m_id, error_code::k_rate_limited, "too many pairing attempts", seq);
            return;
        }
        const auto it = m_pairing_codes.find(code);
        if (it == m_pairing_codes.end() || m_now_ms > it->second.m_expires_ms) {
            violation(session);
            send_error(session.m_id, error_code::k_unauthorized, "invalid or expired pairing code", seq);
            return;
        }
        const pairing_code_t pairing = it->second;
        m_pairing_codes.erase(it);
        const auto room_it = m_rooms.find(pairing.m_room_id);
        if (room_it == m_rooms.end()) {
            send_error(session.m_id, error_code::k_room_not_found, "room not found", seq);
            return;
        }
        room_t& room = room_it->second;
        if (companion_count(room) >= m_config.m_max_companions_per_room ||
            room.m_members.size() >= m_config.m_max_members_per_room) {
            send_error(session.m_id, error_code::k_room_full, "room is full", seq);
            return;
        }
        const std::string token = m_crypto.m_random_hex(k_companion_token_bytes);
        member_rec_t member;
        member.m_info.m_id = std::format("m{}", room.m_next_member++);
        member.m_info.m_name =
            sanitize_name(std::format("{} (браузер)", pairing.m_issuer_name), "Браузер", limits::k_max_name);
        member.m_info.m_role = role_t::member;
        member.m_info.m_perms = pairing.m_perms;
        member.m_info.m_connected = false;
        member.m_info.m_companion = true;
        member.m_status.m_member_id = member.m_info.m_id;
        member.m_companion_token_hash = m_crypto.m_hash_token(token);
        member.m_companion_expires_ms = m_now_ms + m_config.m_companion_idle_ttl_ms;
        const std::string member_id = member.m_info.m_id;
        const std::string name = member.m_info.m_name;
        room.m_members.push_back(std::move(member));
        log::info(k_log, "room {}: browser extension {} paired by {}", room.m_id, member_id, pairing.m_issuer_id);
        save_companions(room);
        broadcast_members(room);
        json_t reply = make_message(msg::k_companion_token);
        reply["room"] = room.m_id;
        reply["room_name"] = room.m_settings.m_name;
        reply["member_id"] = member_id;
        reply["name"] = name;
        reply["token"] = token;
        reply["expires_in"] = m_config.m_companion_idle_ttl_ms / 1000;
        if (seq) {
            reply["seq"] = *seq;
        }
        send(session.m_id, reply);
    }

    void on_companion_auth(session_t& session, const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        const std::string room_id = str::to_lower(r.string("room", limits::k_max_id));
        const std::string member_id = r.string("member_id", limits::k_max_id);
        const std::string token = r.string("token", limits::k_max_companion_token);
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        const auto it = m_rooms.find(room_id);
        if (it == m_rooms.end()) {
            send_error(session.m_id, error_code::k_room_not_found, "room not found", seq);
            return;
        }
        room_t& room = it->second;
        member_rec_t* member = find_member(room, member_id);
        if (!member || !member->companion() || token.empty() ||
            !m_crypto.m_constant_time_equal(member->m_companion_token_hash, m_crypto.m_hash_token(token))) {
            violation(session);
            send_error(session.m_id, error_code::k_unauthorized, "access is revoked", seq);
            return;
        }
        if (m_now_ms > member->m_companion_expires_ms) {
            remove_member(room, member_id, "access expired");
            send_error(session.m_id, error_code::k_token_expired, "access expired", seq);
            return;
        }
        if (session.m_room_id != room_id || session.m_member_id != member_id) {
            detach_from_room(session);
        }
        if (member->m_session && *member->m_session != session.m_id) {
            if (auto old = m_sessions.find(*member->m_session); old != m_sessions.end()) {
                old->second.m_room_id.clear();
                old->second.m_member_id.clear();
                m_closures.push_back(old->first);
            }
        }
        member->m_session = session.m_id;
        member->m_companion_expires_ms = m_now_ms + m_config.m_companion_idle_ttl_ms;
        session.m_room_id = room_id;
        session.m_member_id = member_id;
        if (member->m_companion_expires_ms - member->m_companion_saved_expiry_ms >= k_companion_save_step_ms) {
            save_companions(room);
        }
        send_joined(session, room, *member, seq);
    }

    void on_companion_revoke(session_t& session, room_t& room, member_rec_t& member, std::optional<int64_t> seq) {
        if (!member.companion()) {
            send_error(session.m_id, error_code::k_bad_message, "not a browser extension", seq);
            return;
        }
        log::info(k_log, "room {}: browser extension {} revoked its access", room.m_id, member.m_info.m_id);
        session.m_room_id.clear();
        session.m_member_id.clear();
        remove_member(room, member.m_info.m_id, "revoked");
        send(session.m_id, make_message(msg::k_left));
    }


    // ---- прямые трансляции (расширение live) -----------------------------------

    static stream_rec_t* find_stream(room_t& room, std::string_view id) {
        const auto it = std::ranges::find_if(room.m_streams, [&](const auto& s) { return s.m_info.m_id == id; });
        return it == room.m_streams.end() ? nullptr : &*it;
    }

    json_t streams_message(const room_t& room) const {
        json_t j = make_message(msg::k_streams);
        j["streams"] = json_t::array();
        for (const auto& stream : room.m_streams) {
            j["streams"].push_back(to_json(stream.m_info));
        }
        return j;
    }

    void broadcast_streams(const room_t& room) {
        broadcast(room, streams_message(room));
    }

    void send_to_member(room_t& room, std::string_view member_id, const json_t& message) {
        if (member_rec_t* member = find_member(room, member_id); member && member->m_session) {
            send(*member->m_session, message);
        }
    }

    // Серверы ICE для соединений участника. Учётные данные TURN временные (TURN REST API):
    // имя — «срок:участник», пароль — HMAC-SHA1(секрет, имя); сервер TURN проверяет их сам.
    json_t ice_servers(const room_t& room, const member_rec_t& member) const {
        json_t list = json_t::array();
        if (m_config.m_stun_port != 0) {
            list.push_back(to_json(ice_server_info_t{std::format("stun::{}", m_config.m_stun_port), {}, {}}));
        }
        if (!m_config.m_turn_urls.empty() && !m_config.m_turn_secret.empty() && m_crypto.m_hmac_sha1_base64 &&
            m_config.m_unix_seconds) {
            const int64_t expires = m_config.m_unix_seconds() + m_config.m_turn_ttl_s;
            const std::string username = std::format("{}:{}-{}", expires, room.m_id, member.m_info.m_id);
            const std::string credential = m_crypto.m_hmac_sha1_base64(m_config.m_turn_secret, username);
            for (const auto& url : m_config.m_turn_urls) {
                list.push_back(to_json(ice_server_info_t{url, username, credential}));
            }
        }
        return list;
    }

    void send_session(const room_t& room, const member_rec_t& member, std::string_view stream_id,
                      std::optional<int64_t> seq = std::nullopt) {
        if (!member.m_session) {
            return;
        }
        json_t j = make_message(msg::k_stream_session);
        j["stream"] = stream_id;
        j["ice"] = ice_servers(room, member);
        j["ttl"] = m_config.m_turn_ttl_s;
        if (seq) {
            j["seq"] = *seq;
        }
        send(*member.m_session, j);
    }

    void on_stream_command(session_t& session, room_t& room, member_rec_t& member, const std::string& type,
                           const json_t& j, std::optional<int64_t> seq) {
        field_reader_t r(j);
        if (type == msg::k_stream_start) {
            if (!can(member, &permissions_t::m_stream)) {
                send_error(session.m_id, error_code::k_permission_denied, "no stream permission", seq);
                return;
            }
            stream_info_t info;
            info.m_name = sanitize_name(r.string("name", limits::k_max_stream_name * 4, false), member.m_info.m_name,
                                        limits::k_max_stream_name);
            read_stream_fields(r, info);
            if (!r.ok()) {
                send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
                return;
            }
            const auto own = std::ranges::count_if(room.m_streams,
                                                   [&](const auto& s) { return s.m_info.m_owner == member.m_info.m_id; });
            if (room.m_streams.size() >= m_config.m_max_streams_per_room ||
                static_cast<size_t>(own) >= m_config.m_max_streams_per_member) {
                send_error(session.m_id, error_code::k_limit, "too many streams", seq);
                return;
            }
            info.m_id = "s" + m_crypto.m_random_hex(4);
            info.m_owner = member.m_info.m_id;
            info.m_started = m_now_ms;
            room.m_streams.push_back(stream_rec_t{info, {}});
            log::info(k_log, "room {}: member {} started stream {}", room.m_id, member.m_info.m_id, info.m_id);
            json_t started = make_message(msg::k_stream_started);
            started["stream"] = info.m_id;
            if (seq) {
                started["seq"] = *seq;
            }
            send(session.m_id, started);
            m_ack["stream"] = info.m_id;
            send_session(room, member, info.m_id);
            broadcast_streams(room);
            return;
        }

        const std::string stream_id = r.string("stream", limits::k_max_id);
        stream_rec_t* stream = r.ok() ? find_stream(room, stream_id) : nullptr;
        if (!r.ok()) {
            send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
            return;
        }
        if (!stream) {
            send_error(session.m_id, error_code::k_not_found, "stream not found", seq);
            return;
        }
        const bool is_owner = stream->m_info.m_owner == member.m_info.m_id;

        if (type == msg::k_stream_update) {
            if (!is_owner) {
                send_error(session.m_id, error_code::k_permission_denied, "not your stream", seq);
                return;
            }
            stream_info_t info = stream->m_info;
            if (const auto name = r.optional_string("name", limits::k_max_stream_name * 4)) {
                info.m_name = sanitize_name(*name, info.m_name, limits::k_max_stream_name);
            }
            read_stream_fields(r, info);
            if (!r.ok()) {
                send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
                return;
            }
            if (info != stream->m_info) {
                stream->m_info = std::move(info);
                broadcast_streams(room);
            }
        } else if (type == msg::k_stream_stop) {
            // Остановить может автор и владелец комнаты (модерация).
            if (!is_owner && member.m_info.m_role != role_t::owner) {
                send_error(session.m_id, error_code::k_permission_denied, "not your stream", seq);
                return;
            }
            end_stream(room, stream_id, is_owner ? "stopped" : "stopped by room owner");
        } else if (type == msg::k_stream_watch) {
            if (is_owner) {
                send_error(session.m_id, error_code::k_bad_message, "cannot watch own stream", seq);
                return;
            }
            stream_viewer_t viewer;
            viewer.m_member_id = member.m_info.m_id;
            viewer.m_audio_only = r.boolean("audio_only", false, false);
            if (const json_t* decode = r.array("decode", limits::k_max_decoders, false)) {
                for (const auto& entry : *decode) {
                    field_reader_t dr(entry);
                    const std::string codec = dr.string("codec", limits::k_max_stream_codec);
                    const bool hw = dr.boolean("hw", false, false);
                    if (!dr.ok() || (codec != "h264" && codec != "hevc" && codec != "av1")) {
                        r.fail("decode: bad codec");
                        break;
                    }
                    viewer.m_decode.push_back(json_t{{"codec", codec}, {"hw", hw}});
                }
            }
            if (!r.ok()) {
                send_error(session.m_id, error_code::k_bad_message, r.error(), seq);
                return;
            }
            auto existing = std::ranges::find_if(stream->m_viewers,
                                                 [&](const auto& v) { return v.m_member_id == member.m_info.m_id; });
            if (existing == stream->m_viewers.end() && stream->m_viewers.size() >= m_config.m_max_viewers_per_stream) {
                send_error(session.m_id, error_code::k_limit, "too many viewers", seq);
                return;
            }
            if (existing != stream->m_viewers.end()) {
                *existing = viewer; // повторный запрос — новое соединение (смена сети, перезапуск)
            } else {
                stream->m_viewers.push_back(viewer);
                stream->m_info.m_viewers.push_back(member.m_info.m_id);
            }
            send_session(room, member, stream_id, seq);
            // Автору — свежие учётные данные TURN для нового соединения со зрителем.
            if (member_rec_t* owner = find_member(room, stream->m_info.m_owner)) {
                send_session(room, *owner, stream_id);
            }
            json_t notice = make_message(msg::k_stream_viewer);
            notice["stream"] = stream_id;
            notice["viewer"] = member.m_info.m_id;
            notice["on"] = true;
            notice["decode"] = viewer.m_decode;
            notice["audio_only"] = viewer.m_audio_only;
            send_to_member(room, stream->m_info.m_owner, notice);
            broadcast_streams(room);
        } else if (type == msg::k_stream_unwatch) {
            if (remove_viewer(room, *stream, member.m_info.m_id)) {
                broadcast_streams(room);
            }
        } else if (type == msg::k_stream_signal) {
            const json_t* data = r.object("data");
            std::string to = r.string("to", limits::k_max_id, false);
            if (!r.ok() || !data) {
                send_error(session.m_id, error_code::k_bad_message, r.ok() ? "data expected" : r.error(), seq);
                return;
            }
            if (serialize(*data).size() > limits::k_max_signal_bytes) {
                send_error(session.m_id, error_code::k_limit, "signal too large", seq);
                return;
            }
            // Сигнализация только между автором и его зрителем: другим участникам её не переслать.
            const bool to_viewer = is_owner && std::ranges::any_of(stream->m_viewers, [&](const auto& v) {
                                       return v.m_member_id == to;
                                   });
            const bool from_viewer = !is_owner && std::ranges::any_of(stream->m_viewers, [&](const auto& v) {
                                         return v.m_member_id == member.m_info.m_id;
                                     });
            if (from_viewer) {
                to = stream->m_info.m_owner;
            }
            if (!to_viewer && !from_viewer) {
                send_error(session.m_id, error_code::k_permission_denied, "not a participant of this stream", seq);
                return;
            }
            json_t forward = make_message(msg::k_stream_signal);
            forward["stream"] = stream_id;
            forward["from"] = member.m_info.m_id;
            forward["data"] = *data;
            send_to_member(room, to, forward);
        } else {
            violation(session);
            send_error(session.m_id, error_code::k_bad_message, std::format("unknown type '{}'", type), seq);
        }
    }

    static void read_stream_fields(field_reader_t& r, stream_info_t& info) {
        if (const auto w = r.optional_integer("w", 0, limits::k_max_stream_dim)) {
            info.m_width = *w;
        }
        if (const auto h = r.optional_integer("h", 0, limits::k_max_stream_dim)) {
            info.m_height = *h;
        }
        if (const auto fps = r.optional_number("fps", 0, limits::k_max_stream_fps)) {
            info.m_fps = *fps;
        }
        if (const auto codec = r.optional_string("codec", limits::k_max_stream_codec)) {
            if (!codec->empty() && *codec != "h264" && *codec != "hevc" && *codec != "av1") {
                r.fail("codec: unknown");
            }
            info.m_codec = *codec;
        }
        if (const auto video = r.optional_boolean("video")) {
            info.m_video = *video;
        }
        if (const auto audio = r.optional_boolean("audio")) {
            info.m_audio = *audio;
        }
        if (const auto hdr = r.optional_boolean("hdr")) {
            info.m_hdr = *hdr;
        }
    }

    bool remove_viewer(room_t& room, stream_rec_t& stream, std::string member_id) {
        const auto it = std::ranges::find_if(stream.m_viewers, [&](const auto& v) { return v.m_member_id == member_id; });
        if (it == stream.m_viewers.end()) {
            return false;
        }
        stream.m_viewers.erase(it);
        std::erase(stream.m_info.m_viewers, member_id);
        json_t notice = make_message(msg::k_stream_viewer);
        notice["stream"] = stream.m_info.m_id;
        notice["viewer"] = member_id;
        notice["on"] = false;
        send_to_member(room, stream.m_info.m_owner, notice);
        return true;
    }

    void remove_viewer_everywhere(room_t& room, std::string member_id) {
        bool changed = false;
        for (auto& stream : room.m_streams) {
            changed = remove_viewer(room, stream, member_id) || changed;
        }
        if (changed) {
            broadcast_streams(room);
        }
    }

    void end_member_streams(room_t& room, std::string_view member_id, const std::string& reason) {
        std::vector<std::string> ids;
        for (const auto& stream : room.m_streams) {
            if (stream.m_info.m_owner == member_id) {
                ids.push_back(stream.m_info.m_id);
            }
        }
        for (const auto& id : ids) {
            end_stream(room, id, reason);
        }
    }

    // Конец трансляции: зрителям и автору — stream_ended, элементы очереди с ней удаляются;
    // если её смотрела вся комната — возврат к тому, что играло до неё.
    void end_stream(room_t& room, std::string stream_id, const std::string& reason) {
        const auto it = std::ranges::find_if(room.m_streams, [&](const auto& s) { return s.m_info.m_id == stream_id; });
        if (it == room.m_streams.end()) {
            return;
        }
        json_t ended = make_message(msg::k_stream_ended);
        ended["stream"] = stream_id;
        ended["reason"] = str::truncate_utf8(reason, limits::k_max_error_text);
        for (const auto& viewer : it->m_viewers) {
            send_to_member(room, viewer.m_member_id, ended);
        }
        send_to_member(room, it->m_info.m_owner, ended);
        log::info(k_log, "room {}: stream {} ended ({})", room.m_id, stream_id, reason);
        room.m_streams.erase(it);

        const std::string locator = live_locator(stream_id);
        auto& items = room.m_queue.m_items;
        const std::string current = room.m_playback.m_timeline.m_item_id;
        const media_item_t* current_item = find_item(room, current);
        const bool was_current = current_item && is_live_item(*current_item) && current_item->m_locator == locator;
        const auto current_index = item_index(room, current);
        const size_t before = items.size();
        std::erase_if(items, [&](const media_item_t& item) { return is_live_item(item) && item.m_locator == locator; });
        if (items.size() != before) {
            ++room.m_queue.m_revision;
            broadcast_queue(room);
        }
        if (was_current) {
            const auto back = room.m_live_return;
            const media_item_t* previous = back ? find_item(room, back->m_item) : nullptr;
            if (previous) {
                start_item(room, previous, back->m_playing, back->m_position);
            } else {
                const size_t next = current_index ? std::min(*current_index, items.size()) : items.size();
                start_item(room, next < items.size() ? &items[next] : nullptr, false);
            }
        }
        broadcast_streams(room);
    }

    // ---- жизненный цикл участников --------------------------------------------

    void remove_member(room_t& room, std::string member_id, std::string_view reason) {
        const auto it = std::ranges::find_if(room.m_members, [&](const auto& m) { return m.m_info.m_id == member_id; });
        if (it == room.m_members.end()) {
            return;
        }
        const bool was_owner = it->m_info.m_role == role_t::owner;
        const bool was_companion = it->companion();
        room.m_members.erase(it);
        end_member_streams(room, member_id, std::string(reason));
        remove_viewer_everywhere(room, member_id);
        log::debug(k_log, "room {}: member {} removed ({})", room.m_id, member_id, reason);
        if (was_owner) {
            promote_new_owner(room);
        }
        if (was_companion) {
            save_companions(room);
        }
        if (std::ranges::none_of(room.m_members, [](const auto& m) { return m.present(); }) &&
            room.m_empty_since_ms == 0) {
            room.m_empty_since_ms = m_now_ms;
        }
        broadcast_members(room);
        check_hold(room);
    }

    void promote_new_owner(room_t& room) {
        // Владельцем становится самый «старый» подключённый участник, иначе — самый старый вообще.
        auto candidate = std::ranges::find_if(room.m_members, [](const auto& m) { return m.present(); });
        if (candidate == room.m_members.end()) {
            candidate = std::ranges::find_if(room.m_members, [](const auto& m) { return !m.companion(); });
        }
        if (candidate != room.m_members.end()) {
            candidate->m_info.m_role = role_t::owner;
            candidate->m_info.m_perms = permissions_t{true, true};
        }
    }

    void on_disconnect(session_t& session) {
        room_t* room = room_of(session);
        if (!room) {
            return;
        }
        member_rec_t* member = find_member(*room, session.m_member_id);
        if (!member || member->m_session != session.m_id) {
            return;
        }
        if (member->companion()) {
            member->m_session.reset();
            return;
        }
        member->m_session.reset();
        member->m_info.m_connected = false;
        member->m_disconnected_at_ms = m_now_ms;
        if (std::ranges::none_of(room->m_members, [](const auto& m) { return m.present(); })) {
            room->m_empty_since_ms = m_now_ms;
        }
        broadcast_members(*room);
        check_hold(*room);
    }

    void on_tick() {
        // Сессии без hello.
        for (auto& [id, session] : m_sessions) {
            if (!session.m_hello && m_now_ms - session.m_connected_at_ms > m_config.m_hello_timeout_ms) {
                m_closures.push_back(id);
            }
        }
        for (auto it = m_rooms.begin(); it != m_rooms.end();) {
            room_t& room = it->second;
            // Истечение окна переподключения.
            std::vector<std::string> expired;
            for (const auto& member : room.m_members) {
                if (member.companion() ? m_now_ms > member.m_companion_expires_ms && !member.m_session
                                       : !member.m_session &&
                                             m_now_ms - member.m_disconnected_at_ms > m_config.m_resume_grace_ms) {
                    expired.push_back(member.m_info.m_id);
                }
            }
            for (const auto& id : expired) {
                remove_member(room, id, "grace expired");
            }
            check_hold(room);
            save_state_if_due(room);
            if (!room.m_persistent && room.m_empty_since_ms != 0 &&
                m_now_ms - room.m_empty_since_ms > m_config.m_empty_room_ttl_ms) {
                log::info(k_log, "room {} expired", room.m_id);
                it = m_rooms.erase(it);
            } else {
                ++it;
            }
        }
        std::erase_if(m_pairing_codes, [this](const auto& entry) {
            return m_now_ms > entry.second.m_expires_ms || !m_rooms.contains(entry.second.m_room_id);
        });
        for (auto it = m_pairing_attempts.begin(); it != m_pairing_attempts.end();) {
            while (!it->second.empty() && m_now_ms - it->second.front() > 60'000) {
                it->second.pop_front();
            }
            it = it->second.empty() ? m_pairing_attempts.erase(it) : std::next(it);
        }
        for (auto it = m_room_creations.begin(); it != m_room_creations.end();) {
            while (!it->second.empty() && m_now_ms - it->second.front() > 60'000) {
                it->second.pop_front();
            }
            it = it->second.empty() ? m_room_creations.erase(it) : std::next(it);
        }
    }

    void set_time(int64_t now_us) {
        m_now_us = now_us;
        m_now_ms = now_us / 1000;
    }
};

namespace {

void restore_companions(room_t& room, const std::vector<companion_record_t>& records) {
    for (const auto& record : records) {
        if (std::ranges::any_of(room.m_members, [&](const auto& m) { return m.m_info.m_id == record.m_member_id; })) {
            continue;
        }
        member_rec_t member;
        member.m_info.m_id = record.m_member_id;
        member.m_info.m_name = record.m_name;
        member.m_info.m_role = role_t::member;
        member.m_info.m_perms = record.m_perms;
        member.m_info.m_connected = false;
        member.m_info.m_companion = true;
        member.m_status.m_member_id = record.m_member_id;
        member.m_companion_token_hash = record.m_token_hash;
        member.m_companion_expires_ms = record.m_expires_ms;
        member.m_companion_saved_expiry_ms = record.m_expires_ms;
        room.m_members.push_back(std::move(member));
        uint64_t n = 0;
        const auto& id = record.m_member_id;
        const auto [end, ec] = std::from_chars(id.data() + 1, id.data() + id.size(), n);
        if (ec == std::errc{} && end == id.data() + id.size() && n < (1ULL << 53)) {
            room.m_next_member = std::max(room.m_next_member, n + 1);
        }
    }
}

// Очередь и текущий элемент постоянной комнаты после перезапуска сервера. Элемент стоит на паузе
// в сохранённой позиции: участники вернутся не сразу, и продолжить должен кто-то из них.
void restore_queue(room_t& room, const persistent_state_t& saved) {
    room.m_queue = saved.m_queue;
    room.m_queue.m_revision = std::max<int64_t>(room.m_queue.m_revision, 1);
    // Новые элементы — с номерами после сохранённых (id вида i<N>).
    for (const auto& item : room.m_queue.m_items) {
        if (item.m_id.size() > 1 && item.m_id[0] == 'i') {
            uint64_t n = 0;
            const auto [end, ec] = std::from_chars(item.m_id.data() + 1, item.m_id.data() + item.m_id.size(), n);
            if (ec == std::errc{} && end == item.m_id.data() + item.m_id.size() && n < (1ULL << 53)) {
                room.m_next_item = std::max(room.m_next_item, n + 1);
            }
        }
    }
    // Трансляции не переживают перезапуск сервера: их элементы в очереди уже ни к чему.
    std::erase_if(room.m_queue.m_items, [](const media_item_t& item) { return is_live_item(item); });
    const auto item = std::ranges::find_if(room.m_queue.m_items,
                                           [&](const media_item_t& i) { return i.m_id == saved.m_current_item; });
    if (saved.m_current_item.empty() || item == room.m_queue.m_items.end()) {
        return;
    }
    auto& pb = room.m_playback;
    pb.m_timeline.m_item_id = item->m_id;
    pb.m_timeline.m_paused = true;
    pb.m_timeline.m_position = item->m_is_live ? 0.0 : saved.m_position;
    pb.m_timeline.m_rate = saved.m_rate;
    pb.m_timeline.m_reference_time = 0;
    pb.m_is_live = item->m_is_live;
    pb.m_hold = hold_t::none;
    pb.m_revision = 1;
}

void bump_prefixed_id(std::string_view id, std::string_view prefix, uint64_t& next_counter) {
    if (id.size() <= prefix.size() || !id.starts_with(prefix)) {
        return;
    }
    uint64_t n = 0;
    const char* begin = id.data() + prefix.size();
    const char* end = id.data() + id.size();
    const auto [ptr, ec] = std::from_chars(begin, end, n);
    if (ec == std::errc{} && ptr == end && n < (1ULL << 53)) {
        next_counter = std::max(next_counter, n + 1);
    }
}

void restore_deferred(room_t& room, const persistent_state_t& saved) {
    room.m_deferred = saved.m_deferred;
    if (!room.m_deferred.m_entries.empty()) {
        room.m_deferred.m_revision = std::max<int64_t>(room.m_deferred.m_revision, 1);
    }
    for (const auto& entry : room.m_deferred.m_entries) {
        bump_prefixed_id(entry.m_id, "d", room.m_next_deferred);
        for (const auto& item : entry.m_items) {
            bump_prefixed_id(item.m_id, "di", room.m_next_deferred_item);
        }
    }
}

void restore_progress(room_t& room, const persistent_state_t& saved) {
    room.m_progress = saved.m_progress;
    if (!saved.m_has_progress) {
        // Миграция старого файла состояния (до 1.5.0, без поля progress): переносим
        // сохранённые позиции одиночных видео с полки «На потом» в таблицу прогресса.
        for (auto& entry : room.m_deferred.m_entries) {
            if (entry.m_kind != deferred_kind_t::video || entry.m_position <= 0.0 || entry.m_items.empty()) {
                continue;
            }
            const auto& item = entry.m_items.front();
            const auto it = std::ranges::find_if(room.m_progress, [&](const watch_progress_t& p) {
                return p.m_source == item.m_source && p.m_locator == item.m_locator;
            });
            if (it != room.m_progress.end()) {
                entry.m_position = it->m_position;
            } else if (room.m_progress.size() < limits::k_max_watch_progress) {
                watch_progress_t wp;
                wp.m_source = item.m_source;
                wp.m_locator = item.m_locator;
                wp.m_position = entry.m_position;
                wp.m_duration = item.m_duration;
                wp.m_updated_at = entry.m_added_at;
                room.m_progress.push_back(std::move(wp));
            } else {
                entry.m_position = 0.0;
            }
        }
        return;
    }
    // В современном файле состояния таблица progress — единственный источник правды:
    // вытесненные или сброшенные позиции не возвращаются через deferred.pos.
    for (auto& entry : room.m_deferred.m_entries) {
        if (entry.m_kind != deferred_kind_t::video || entry.m_items.empty()) {
            continue;
        }
        const auto& item = entry.m_items.front();
        const auto it = std::ranges::find_if(room.m_progress, [&](const watch_progress_t& p) {
            return p.m_source == item.m_source && p.m_locator == item.m_locator;
        });
        entry.m_position = it != room.m_progress.end() ? it->m_position : 0.0;
    }
}

} // namespace

service_t::service_t(service_config_t config, crypto_t crypto)
    : m_impl(std::make_unique<impl_t>(config, std::move(crypto))) {
    for (const auto& persistent : config.m_persistent_rooms) {
        room_t room;
        room.m_id = persistent.m_id;
        const std::string fallback_name = sanitize_name(persistent.m_name, persistent.m_id, limits::k_max_room_name);
        if (const auto& saved = persistent.m_saved_state) {
            room.m_settings = saved->m_settings;
            room.m_password_hash = saved->m_password_hash;
            if (persistent.m_dynamic) {
                if (room.m_settings.m_name.empty()) {
                    room.m_settings.m_name = fallback_name;
                }
            } else if (saved->m_configured_name != fallback_name || room.m_settings.m_name.empty()) {
                room.m_settings.m_name = fallback_name;
            }
            restore_queue(room, *saved);
            restore_deferred(room, *saved);
            restore_progress(room, *saved);
            room.m_streamers = saved->m_streamers;
        } else {
            room.m_settings.m_name = fallback_name;
        }
        room.m_settings.m_has_password = !room.m_password_hash.empty();
        room.m_configured_name = persistent.m_dynamic ? std::string() : fallback_name;
        room.m_persistent = true;
        room.m_dynamic = persistent.m_dynamic;
        room.m_owner_key_hash = persistent.m_owner_key_hash;
        room.m_settings.m_has_owner_key = !persistent.m_owner_key_hash.empty();
        restore_companions(room, persistent.m_companions);
        log::info(k_log, "persistent room {} ({}){}", persistent.m_id, room.m_settings.m_name,
                  persistent.m_saved_state ? std::format(", state restored ({} in queue)", room.m_queue.m_items.size())
                                           : std::string());
        m_impl->m_rooms.emplace(room.m_id, std::move(room));
    }
}

json_t to_json(const persistent_state_t& state) {
    json_t j = {{"version", 2},
                {"settings", to_json(state.m_settings)},
                {"password_hash", state.m_password_hash},
                {"configured_name", state.m_configured_name},
                {"queue", to_json(state.m_queue)}};
    if (!state.m_current_item.empty()) {
        j["playback"] = {{"item", state.m_current_item}, {"pos", state.m_position}, {"rate", state.m_rate}};
    }
    if (!state.m_streamers.empty()) {
        json_t streamers = json_t::array();
        for (const auto& s : state.m_streamers) {
            streamers.push_back(to_json(s));
        }
        j["streamers"] = std::move(streamers);
    }
    if (!state.m_deferred.m_entries.empty()) {
        j["deferred"] = to_json(state.m_deferred);
    }
    if (state.m_has_progress || !state.m_progress.empty()) {
        json_t progress = json_t::array();
        for (const auto& entry : state.m_progress) {
            progress.push_back(to_json(entry));
        }
        j["progress"] = std::move(progress);
    }
    if (state.m_dynamic) {
        j["dynamic"] = true;
    }
    return j;
}

std::optional<persistent_state_t> parse_persistent_state(const json_t& value) {
    if (!value.is_object()) {
        return std::nullopt;
    }
    field_reader_t r(value);
    const json_t* settings_json = r.object("settings");
    persistent_state_t state;
    state.m_password_hash = r.string("password_hash", 512, false);
    state.m_configured_name = r.string("configured_name", limits::k_max_room_name * 4, false);
    if (!r.ok() || !settings_json) {
        return std::nullopt;
    }
    auto settings = parse_room_settings(*settings_json);
    if (!settings) {
        return std::nullopt;
    }
    state.m_settings = std::move(*settings);
    // Очередь и позиция — с версии 2; файл версии 1 (только настройки) читается как раньше.
    // Испорченная очередь не мешает восстановить настройки.
    if (const auto it = value.find("queue"); it != value.end()) {
        if (auto queue = parse_queue(*it)) {
            std::set<std::string> ids;
            const bool valid = std::ranges::all_of(queue->m_items, [&](const media_item_t& item) {
                return !item.m_id.empty() && ids.insert(item.m_id).second;
            });
            if (valid) {
                state.m_queue = std::move(*queue);
                for (auto& item : state.m_queue.m_items) {
                    item.m_added_by.clear();
                }
            }
        }
    }
    if (const auto it = value.find("playback"); it != value.end() && it->is_object()) {
        field_reader_t p(*it);
        const std::string item = p.string("item", limits::k_max_id);
        const double pos = p.number("pos", 0, limits::k_max_duration, false, 0);
        const double rate = p.number("rate", limits::k_min_rate, limits::k_max_rate, false, 1.0);
        if (p.ok()) {
            state.m_current_item = item;
            state.m_position = pos;
            state.m_rate = rate;
        }
    }
    state.m_settings.m_name = sanitize_name(state.m_settings.m_name, "", limits::k_max_room_name);
    state.m_settings.m_background.m_origin =
        sanitize_name(state.m_settings.m_background.m_origin, "", limits::k_max_origin);
    if (const auto it = value.find("streamers"); it != value.end() && it->is_array() &&
        it->size() <= limits::k_max_streamers) {
        std::vector<streamer_t> loaded;
        std::set<std::string> ids;
        std::set<std::pair<std::string, std::string>> keys;
        bool valid = true;
        for (const auto& entry : *it) {
            auto s = parse_streamer(entry);
            if (!s || s->m_id.empty() || !ids.insert(s->m_id).second ||
                !keys.emplace(s->m_platform, str::to_lower(s->m_channel)).second) {
                valid = false;
                break;
            }
            s->m_name = sanitize_name(s->m_name, s->m_channel, limits::k_max_streamer_name);
            loaded.push_back(std::move(*s));
        }
        if (valid) {
            state.m_streamers = std::move(loaded);
        }
    }
    if (const auto it = value.find("deferred"); it != value.end()) {
        if (auto deferred = parse_deferred_list(*it)) {
            std::set<std::string> entry_ids;
            std::set<std::string> item_ids;
            const bool valid = std::ranges::all_of(deferred->m_entries, [&](const deferred_entry_t& entry) {
                if (entry.m_id.empty() || !entry_ids.insert(entry.m_id).second) {
                    return false;
                }
                return std::ranges::all_of(entry.m_items, [&](const media_item_t& item) {
                    return !item.m_id.empty() && item_ids.insert(item.m_id).second && !is_live_item(item) &&
                           !item.m_is_live;
                });
            });
            if (valid) {
                for (auto& entry : deferred->m_entries) {
                    entry.m_added_by = sanitize_name(entry.m_added_by, "", limits::k_max_name);
                    for (auto& item : entry.m_items) {
                        item.m_added_by.clear();
                    }
                }
                state.m_deferred = std::move(*deferred);
            }
        }
    }
    if (const auto it = value.find("progress"); it != value.end() && it->is_array() &&
        it->size() <= limits::k_max_watch_progress) {
        std::vector<watch_progress_t> loaded;
        std::set<std::pair<std::string, std::string>> keys;
        bool valid = true;
        for (const auto& entry : *it) {
            auto parsed = parse_watch_progress(entry);
            if (!parsed || parsed->m_position <= 0.0 ||
                !keys.emplace(parsed->m_source, parsed->m_locator).second) {
                valid = false;
                break;
            }
            loaded.push_back(std::move(*parsed));
        }
        if (valid) {
            state.m_progress = std::move(loaded);
            state.m_has_progress = true;
        }
    }
    state.m_dynamic = r.boolean("dynamic", false, false);
    return state;
}

json_t to_json(const companion_record_t& record) {
    return {{"member_id", record.m_member_id},
            {"name", record.m_name},
            {"perms", to_json(record.m_perms)},
            {"token_hash", record.m_token_hash},
            {"expires", record.m_expires_ms}};
}

std::optional<companion_record_t> parse_companion_record(const json_t& value) {
    if (!value.is_object()) {
        return std::nullopt;
    }
    field_reader_t r(value);
    companion_record_t record;
    record.m_member_id = r.string("member_id", limits::k_max_id);
    record.m_name = sanitize_name(r.string("name", limits::k_max_name * 4), "Браузер", limits::k_max_name);
    record.m_token_hash = r.string("token_hash", 64);
    record.m_expires_ms = r.integer("expires", std::numeric_limits<int64_t>::min() / 4,
                                    std::numeric_limits<int64_t>::max() / 4);
    const json_t* perms = r.object("perms");
    if (!r.ok() || !perms || record.m_token_hash.size() != 64 || record.m_member_id.size() < 2 ||
        record.m_member_id[0] != 'm') {
        return std::nullopt;
    }
    auto parsed = parse_permissions(*perms);
    if (!parsed) {
        return std::nullopt;
    }
    record.m_perms = *parsed;
    return record;
}

std::optional<persistent_room_t> parse_persistent_room(std::string_view text) {
    const size_t colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon > limits::k_max_id) {
        return std::nullopt;
    }
    const std::string id = str::to_lower(text.substr(0, colon));
    if (!std::ranges::all_of(id, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); })) {
        return std::nullopt;
    }
    const std::string name(str::trim(text.substr(colon + 1)));
    if (name.empty() || !str::is_valid_utf8(name)) {
        return std::nullopt;
    }
    return persistent_room_t{id, name};
}

service_t::~service_t() = default;

bool service_t::connect(session_id_t session, std::string remote_ip, int64_t now_us) {
    m_impl->set_time(now_us);
    if (m_impl->m_sessions.size() >= m_impl->m_config.m_max_sessions) {
        return false;
    }
    const auto per_ip = std::ranges::count_if(m_impl->m_sessions, [&](const auto& entry) {
        return entry.second.m_ip == remote_ip;
    });
    if (static_cast<size_t>(per_ip) >= m_impl->m_config.m_max_sessions_per_ip) {
        return false;
    }
    session_t s;
    s.m_id = session;
    s.m_ip = std::move(remote_ip);
    s.m_tokens = m_impl->m_config.m_message_burst;
    s.m_last_refill_ms = m_impl->m_now_ms;
    s.m_connected_at_ms = m_impl->m_now_ms;
    m_impl->m_sessions.emplace(session, std::move(s));
    return true;
}

void service_t::message(session_id_t session, std::string_view text, int64_t now_us) {
    m_impl->set_time(now_us);
    const auto it = m_impl->m_sessions.find(session);
    if (it == m_impl->m_sessions.end()) {
        return;
    }
    m_impl->handle(it->second, text);
}

void service_t::disconnect(session_id_t session, int64_t now_us) {
    m_impl->set_time(now_us);
    const auto it = m_impl->m_sessions.find(session);
    if (it == m_impl->m_sessions.end()) {
        return;
    }
    m_impl->on_disconnect(it->second);
    m_impl->m_sessions.erase(it);
}

void service_t::tick(int64_t now_us) {
    m_impl->set_time(now_us);
    m_impl->on_tick();
}

std::vector<outbound_t> service_t::take_outbound() {
    return std::exchange(m_impl->m_outbound, {});
}

void service_t::flush_state(int64_t now_us) {
    m_impl->set_time(now_us);
    for (auto& [id, room] : m_impl->m_rooms) {
        m_impl->save_state(room);
    }
}

std::vector<session_id_t> service_t::take_closures() {
    auto closures = std::exchange(m_impl->m_closures, {});
    std::ranges::sort(closures);
    const auto [first, last] = std::ranges::unique(closures);
    closures.erase(first, last);
    return closures;
}

void service_t::set_owner_key_listener(owner_key_listener_t listener) {
    m_impl->m_owner_key_listener = std::move(listener);
}

void service_t::set_asset_lookup(asset_lookup_t lookup) {
    m_impl->m_asset_lookup = std::move(lookup);
    for (auto& [id, room] : m_impl->m_rooms) {
        auto& background = room.m_settings.m_background;
        if (!room.m_persistent || background.m_kind != background_kind_t::image) {
            continue;
        }
        const auto meta = m_impl->m_asset_lookup ? m_impl->m_asset_lookup(background.m_asset) : std::nullopt;
        if (!meta) {
            log::warn(k_log, "room {}: saved background {} is gone, reset", id, background.m_asset);
            background = background_t{};
            continue;
        }
        // Размеры — из файла хранилища, как и при установке фона.
        background.m_width = meta->m_width;
        background.m_height = meta->m_height;
    }
}

void service_t::set_companion_listener(companion_listener_t listener) {
    m_impl->m_companion_listener = std::move(listener);
}

void service_t::set_state_listener(state_listener_t listener) {
    m_impl->m_state_listener = std::move(listener);
}

auth_result_t service_t::authorize_owner(std::string_view room_id, std::string_view member_id,
                                         std::string_view token) const {
    const auto it = m_impl->m_rooms.find(std::string(room_id));
    if (it == m_impl->m_rooms.end()) {
        return auth_result_t::unknown_member;
    }
    const auto& members = it->second.m_members;
    const auto member = std::ranges::find_if(members, [&](const auto& m) { return m.m_info.m_id == member_id; });
    if (member == members.end() || member->companion() ||
        !m_impl->m_crypto.m_constant_time_equal(member->m_token, token)) {
        return auth_result_t::unknown_member;
    }
    return member->m_info.m_role == role_t::owner ? auth_result_t::ok : auth_result_t::forbidden;
}

std::set<std::string> service_t::referenced_assets() const {
    std::set<std::string> out;
    for (const auto& [id, room] : m_impl->m_rooms) {
        const auto& b = room.m_settings.m_background;
        if (b.m_kind != background_kind_t::none && !b.m_asset.empty()) {
            out.insert(b.m_asset);
        }
    }
    return out;
}

size_t service_t::room_count() const {
    return m_impl->m_rooms.size();
}

size_t service_t::session_count() const {
    return m_impl->m_sessions.size();
}

} // namespace ph::room
