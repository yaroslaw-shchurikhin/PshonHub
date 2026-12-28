#include "client/room_client.hpp"

#include "core/log.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "protocol/messages.hpp"

#include <algorithm>
#include <format>
#include <random>

namespace ph::client {

using namespace protocol;

namespace {

constexpr std::string_view k_log = "room-client";
constexpr int64_t k_ping_interval_us = 2'000'000;
constexpr int64_t k_burst_interval_us = 150'000;
constexpr int k_burst_count = 6;

std::string url_encode(std::string_view text) {
    std::string out;
    for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out += std::format("%{:02X}", c);
        }
    }
    return out;
}

bool valid_room_id(std::string_view id) {
    return !id.empty() && id.size() <= limits::k_max_id &&
           std::ranges::all_of(id, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; });
}

} // namespace

const char* to_string(connection_state_t state) {
    switch (state) {
    case connection_state_t::offline: return "не подключено";
    case connection_state_t::connecting: return "подключение…";
    case connection_state_t::connected: return "подключено";
    case connection_state_t::reconnecting: return "переподключение…";
    }
    return "?";
}

std::optional<join_target_t> parse_join_target(std::string_view text) {
    text = str::trim(text);
    if (valid_room_id(text)) {
        return join_target_t{{}, str::to_lower(text)};
    }
    const auto url = str::parse_url(text);
    if (!url) {
        return std::nullopt;
    }
    join_target_t target;
    if (url->m_scheme == "pshonhub") {
        auto server = str::query_param(url->m_target, "server");
        auto room = str::query_param(url->m_target, "room");
        if (!room || !valid_room_id(*room)) {
            return std::nullopt;
        }
        target.m_server = server.value_or("");
        target.m_room = str::to_lower(*room);
        return target;
    }
    if (url->m_scheme == "ws" || url->m_scheme == "wss") {
        auto room = str::query_param(url->m_target, "room");
        if (!room || !valid_room_id(*room)) {
            return std::nullopt;
        }
        std::string server(text.substr(0, text.find('?')));
        target.m_server = server;
        target.m_room = str::to_lower(*room);
        return target;
    }
    if ((url->m_scheme == "https" || url->m_scheme == "http") && url->m_user.empty() && url->m_password.empty()) {
        if (text.find('?') != std::string_view::npos || text.find('#') != std::string_view::npos) {
            return std::nullopt;
        }
        const std::string host = str::to_lower(url->m_host);
        const bool is_loopback = host == "localhost" || host == "127.0.0.1" || host == "::1";
        if (url->m_scheme == "http" && !is_loopback) {
            return std::nullopt;
        }
        std::string_view path = url->m_target;
        if (!path.starts_with("/r/")) {
            return std::nullopt;
        }
        path.remove_prefix(3);
        if (path.ends_with('/')) {
            path.remove_suffix(1);
        }
        if (!valid_room_id(path)) {
            return std::nullopt;
        }
        const std::string ws_scheme = url->m_scheme == "https" ? "wss" : "ws";
        const uint16_t default_port = url->m_scheme == "https" ? 443 : 80;
        const bool ipv6 = host.find(':') != std::string::npos;
        std::string server = std::format("{}://{}{}{}", ws_scheme, ipv6 ? "[" : "", host, ipv6 ? "]" : "");
        if (url->m_port != 0 && url->m_port != default_port) {
            server += std::format(":{}", url->m_port);
        }
        server += "/ws";
        target.m_server = std::move(server);
        target.m_room = str::to_lower(path);
        return target;
    }
    return std::nullopt;
}

std::string make_invite_link(std::string_view server, std::string_view room) {
    return std::format("pshonhub://join?server={}&room={}", url_encode(server), room);
}

std::string make_web_invite_link(std::string_view web_url, std::string_view room) {
    const auto origin = normalize_web_url(web_url);
    if (!origin || !valid_room_id(room)) {
        return {};
    }
    return std::format("{}/r/{}", *origin, str::to_lower(room));
}

std::string make_companion_link(std::string_view server, std::string_view code) {
    return std::format("pshonhub://pair?server={}&code={}", url_encode(server), url_encode(code));
}

room_client_t::room_client_t(callbacks_t callbacks) : m_callbacks(std::move(callbacks)) {}

room_client_t::~room_client_t() {
    if (m_transport) {
        m_transport->close();
    }
}

void room_client_t::changed() {
    if (m_callbacks.m_on_changed) {
        m_callbacks.m_on_changed();
    }
}

void room_client_t::connect(std::string server_label, transport_factory_t factory, std::string display_name) {
    disconnect();
    m_server_label = std::move(server_label);
    m_factory = std::move(factory);
    m_display_name = std::move(display_name);
    m_want_connected = true;
    m_reconnect_attempt = 0;
    m_state = connection_state_t::connecting;
    open_transport();
    changed();
}

void room_client_t::open_transport() {
    m_welcomed = false;
    m_web_url.clear();
    m_clock.reset();
    transport_t::callbacks_t cb;
    cb.m_on_open = [this] { on_open(); };
    cb.m_on_message = [this](std::string text) { handle_message(text); };
    cb.m_on_close = [this](std::string reason) { on_close(reason); };
    m_transport = m_factory(std::move(cb));
    m_transport->open();
}

void room_client_t::disconnect() {
    m_want_connected = false;
    if (m_transport) {
        if (m_in_room) {
            send(make_message(msg::k_leave_room));
        }
        m_transport->close();
        m_transport.reset();
    }
    const bool was_in_room = m_in_room;
    reset_room();
    m_pending_room_request.reset();
    m_pending_list_rooms = false;
    m_state = connection_state_t::offline;
    m_welcomed = false;
    m_web_url.clear();
    if (was_in_room && m_callbacks.m_on_left) {
        m_callbacks.m_on_left("disconnected");
    }
    changed();
}

void room_client_t::reconnect_now() {
    if (!m_want_connected || !m_factory || is_local()) {
        return;
    }
    if (m_transport) {
        // Уничтожение транспорта гасит его отложенные обратные вызовы (в том числе on_close).
        m_transport->close();
        m_transport.reset();
    }
    m_reconnect_attempt = 0;
    m_state = connection_state_t::connecting;
    m_pending_edits.clear();
    log::info(k_log, "reconnecting now by user request");
    open_transport();
    changed();
}

void room_client_t::reset_room() {
    m_pending_edits.clear();
    m_in_room = false;
    m_member_id.clear();
    m_token.clear();
    m_room = {};
    m_streams.clear();
}

void room_client_t::on_open() {
    json_t hello = make_message(msg::k_hello);
    hello["protocol"] = k_protocol_version;
    // Версия видна в списке участников: владелец замечает тех, кто не обновился.
    hello["client"] = "pshonhub/" PH_APP_VERSION;
    hello["name"] = m_display_name;
    m_transport->send(serialize(hello));
}

void room_client_t::on_close(const std::string& reason) {
    m_pending_edits.clear();
    m_last_close_reason = reason;
    m_welcomed = false;
    if (!m_want_connected) {
        return;
    }
    // Экспоненциальная задержка с джиттером: 0.5, 1, 2, 4, 8, 15 с.
    static thread_local std::mt19937 rng{std::random_device{}()};
    const int64_t base = std::min<int64_t>(15'000'000, 500'000LL << std::min(m_reconnect_attempt, 5));
    const int64_t jitter = std::uniform_int_distribution<int64_t>(0, base / 4)(rng);
    m_reconnect_at_us = time::steady_us() + base + jitter;
    ++m_reconnect_attempt;
    m_state = connection_state_t::reconnecting;
    log::info(k_log, "connection lost ({}), reconnecting in {} ms", reason, (base + jitter) / 1000);
    changed();
}

void room_client_t::tick(int64_t now_us) {
    if (m_transport) {
        m_transport->tick(now_us);
    }
    if (m_state == connection_state_t::reconnecting && m_want_connected && now_us >= m_reconnect_at_us) {
        m_state = connection_state_t::connecting;
        open_transport();
        changed();
        return;
    }
    if (m_welcomed && now_us >= m_next_ping_us) {
        send_ping(now_us);
    }
    if (!m_pending_edits.empty() && now_us / 1000 >= m_next_edit_ms) {
        if (!m_welcomed || !m_in_room || !can_edit_queue()) {
            m_pending_edits.clear();
            return;
        }
        // Оставляем запас для статусов и пингов при лимите 20 команд в секунду.
        for (int n = 0; n < 10 && !m_pending_edits.empty(); ++n) {
            auto edit = std::move(m_pending_edits.front());
            m_pending_edits.pop_front();
            if (edit.m_destination) {
                queue_move(edit.m_item_id, *edit.m_destination);
            } else {
                queue_remove(edit.m_item_id);
            }
        }
        m_next_edit_ms = now_us / 1000 + 600;
    }
}

int64_t room_client_t::reconnect_in_ms(int64_t now_us) const {
    return m_state == connection_state_t::reconnecting ? std::max<int64_t>(0, (m_reconnect_at_us - now_us) / 1000) : 0;
}

void room_client_t::send_ping(int64_t now_us) {
    json_t ping = make_message(msg::k_ping);
    ping["t0"] = now_us;
    m_transport->send(serialize(ping));
    if (m_burst_pings > 0) {
        --m_burst_pings;
        m_next_ping_us = now_us + k_burst_interval_us;
    } else {
        m_next_ping_us = now_us + k_ping_interval_us;
    }
}

int64_t room_client_t::server_now_ms() const {
    return m_clock.to_server_ms(time::steady_us());
}

void room_client_t::send(json_t message) {
    if (!m_transport || !m_welcomed) {
        return;
    }
    m_transport->send(serialize(message));
}

void room_client_t::handle_message(const std::string& text) {
    auto parsed = parse_message(text, limits::k_max_server_message_bytes);
    if (!parsed) {
        log::warn(k_log, "bad message from server: {}", parsed.error().m_message);
        return;
    }
    const json_t& j = *parsed;
    const std::string type = j["type"].get<std::string>();

    if (type == msg::k_pong) {
        field_reader_t r(j);
        const int64_t t0 = r.integer("t0", INT64_MIN / 2, INT64_MAX / 2);
        const int64_t server_us = r.integer("server_us", INT64_MIN / 2, INT64_MAX / 2);
        if (r.ok()) {
            m_clock.add_sample(t0, server_us, time::steady_us());
        }
        return;
    }
    if (type == msg::k_welcome) {
        m_welcomed = true;
        m_server_features.clear();
        m_web_url.clear();
        field_reader_t r(j);
        if (const json_t* features = r.array("features", 32, false)) {
            for (const auto& feature : *features) {
                if (feature.is_string() && feature.get_ref<const std::string&>().size() <= 32) {
                    m_server_features.push_back(feature.get<std::string>());
                }
            }
        }
        if (const auto web_url = r.optional_string("web_url", limits::k_max_web_url)) {
            m_web_url = normalize_web_url(*web_url).value_or(std::string{});
        }
        m_state = connection_state_t::connected;
        m_reconnect_attempt = 0;
        m_burst_pings = k_burst_count;
        m_next_ping_us = 0;
        send_ping(time::steady_us());
        log::info(k_log, "connected to {}", m_server_label);
        // Восстановление членства после обрыва либо отложенный запрос входа.
        if (m_in_room && !m_token.empty()) {
            json_t resume = make_message(msg::k_resume);
            resume["room"] = m_room.m_room_id;
            resume["member_id"] = m_member_id;
            resume["token"] = m_token;
            send(resume);
        } else if (m_pending_room_request) {
            send(*m_pending_room_request);
            m_pending_room_request.reset();
        }
        if (m_callbacks.m_on_connected) {
            m_callbacks.m_on_connected();
        }
        if (m_pending_list_rooms) {
            m_pending_list_rooms = false;
            send(make_message(msg::k_list_rooms));
        }
        changed();
        return;
    }
    if (type == msg::k_error) {
        field_reader_t fields(j);
        const auto code = fields.string("code", 128);
        const auto message = fields.string("message", limits::k_max_message_bytes, false);
        const auto seq = fields.optional_integer("seq", 0, INT64_MAX);
        if (!fields.ok()) {
            return;
        }
        if (seq && m_callbacks.m_on_stream_error && m_callbacks.m_on_stream_error(*seq, code, message)) {
            changed();
            return;
        }
        if (code == error_code::k_resume_failed) {
            // Комната истекла или нас удалили, пока не было связи.
            const bool was = m_in_room;
            reset_room();
            if (was && m_callbacks.m_on_left) {
                m_callbacks.m_on_left("membership expired");
            }
        }
        if (m_callbacks.m_on_error) {
            m_callbacks.m_on_error(code, message);
        }
        changed();
        return;
    }
    if (type == msg::k_room_list) {
        std::vector<room_summary_t> rooms;
        if (j.contains("rooms") && j["rooms"].is_array()) {
            for (const auto& entry : j["rooms"]) {
                if (auto summary = parse_room_summary(entry)) {
                    rooms.push_back(std::move(*summary));
                }
            }
        }
        if (m_callbacks.m_on_room_list) {
            m_callbacks.m_on_room_list(std::move(rooms));
        }
        changed();
        return;
    }
    if (type == msg::k_joined) {
        field_reader_t r(j);
        const std::string member_id = r.string("member_id", limits::k_max_id);
        const std::string token = r.string("token", 128);
        const json_t* snapshot_json = r.object("snapshot");
        if (!r.ok() || !snapshot_json) {
            return;
        }
        auto snapshot = parse_room_snapshot(*snapshot_json);
        if (!snapshot) {
            log::warn(k_log, "bad snapshot: {}", snapshot.error().m_message);
            return;
        }
        m_pending_edits.clear();
        m_member_id = member_id;
        m_token = token;
        m_in_room = true;
        m_streams.clear(); // актуальный список придёт сразу после joined
        apply_snapshot(*snapshot);
        if (m_callbacks.m_on_membership && !is_local()) {
            m_callbacks.m_on_membership(m_server_label, m_room.m_room_id, m_member_id, m_token);
        }
        if (m_callbacks.m_on_joined) {
            m_callbacks.m_on_joined();
        }
        changed();
        return;
    }
    if (!m_in_room) {
        return;
    }
    if (type == msg::k_playback) {
        if (j.contains("playback")) {
            if (auto pb = parse_playback(j["playback"])) {
                // Ревизии монотонны: опоздавшее сообщение не откатывает состояние.
                if (pb->m_revision >= m_room.m_playback.m_revision) {
                    m_room.m_playback = std::move(*pb);
                }
            }
        }
    } else if (type == msg::k_queue) {
        if (j.contains("queue")) {
            if (auto q = parse_queue(j["queue"]); q && q->m_revision >= m_room.m_queue.m_revision) {
                m_room.m_queue = std::move(*q);
            }
        }
    } else if (type == msg::k_members) {
        if (j.contains("members") && j["members"].is_array()) {
            std::vector<member_t> members;
            for (const auto& entry : j["members"]) {
                if (auto m = parse_member(entry)) {
                    members.push_back(std::move(*m));
                }
            }
            m_room.m_members = std::move(members);
            std::erase_if(m_room.m_statuses, [this](const member_status_t& s) { return !member(s.m_member_id); });
        }
    } else if (type == msg::k_member_status) {
        if (j.contains("status")) {
            if (auto st = parse_member_status(j["status"])) {
                auto it = std::ranges::find_if(m_room.m_statuses,
                                               [&](const auto& s) { return s.m_member_id == st->m_member_id; });
                if (it != m_room.m_statuses.end()) {
                    *it = std::move(*st);
                } else {
                    m_room.m_statuses.push_back(std::move(*st));
                }
            }
        }
    } else if (type == msg::k_settings) {
        if (j.contains("settings")) {
            if (auto s = parse_room_settings(j["settings"])) {
                m_room.m_settings = std::move(*s);
            }
        }
    } else if (type == msg::k_companion_code) {
        field_reader_t r(j);
        const std::string code = r.string("code", limits::k_max_pairing_code);
        const int64_t expires_in = r.integer("expires_in", 1, 24 * 3600);
        if (r.ok()) {
            m_companion_code = {code, time::steady_us() + expires_in * 1'000'000};
        }
    } else if (type == msg::k_reload) {
        field_reader_t r(j);
        const std::string item = r.string("item", limits::k_max_id);
        const std::string by = r.string("by", limits::k_max_id, false);
        if (r.ok()) {
            m_reload = {m_reload.m_serial + 1, item, by};
        }
    } else if (type == msg::k_streams) {
        std::vector<stream_info_t> streams;
        if (j.contains("streams") && j["streams"].is_array()) {
            for (const auto& entry : j["streams"]) {
                if (streams.size() >= 64) {
                    break;
                }
                if (auto info = parse_stream_info(entry)) {
                    streams.push_back(std::move(*info));
                }
            }
        }
        m_streams = std::move(streams);
        if (m_callbacks.m_on_stream) {
            m_callbacks.m_on_stream(type, j);
        }
    } else if (type == msg::k_streamers) {
        std::vector<streamer_t> list;
        if (j.contains("streamers") && j["streamers"].is_array()) {
            for (const auto& entry : j["streamers"]) {
                if (list.size() >= limits::k_max_streamers) {
                    break;
                }
                if (auto parsed = parse_streamer(entry)) {
                    list.push_back(std::move(*parsed));
                }
            }
        }
        m_room.m_streamers = std::move(list);
    } else if (type == msg::k_deferred) {
        if (j.contains("deferred")) {
            if (auto d = parse_deferred_list(j["deferred"]); d && d->m_revision >= m_room.m_deferred.m_revision) {
                m_room.m_deferred = std::move(*d);
            }
        }
    } else if (type == msg::k_progress_update) {
        if (j.contains("progress")) {
            if (auto wp = parse_watch_progress(j["progress"])) {
                std::erase_if(m_room.m_progress, [&](const watch_progress_t& p) {
                    return p.m_source == wp->m_source && p.m_locator == wp->m_locator;
                });
                if (wp->m_position > 0.0) {
                    m_room.m_progress.insert(m_room.m_progress.begin(), std::move(*wp));
                    if (m_room.m_progress.size() > limits::k_max_watch_progress) {
                        m_room.m_progress.resize(limits::k_max_watch_progress);
                    }
                }
            }
        }
    } else if (type.starts_with("stream_")) {
        if (m_callbacks.m_on_stream) {
            m_callbacks.m_on_stream(type, j);
        }
        return; // сигнализация частая, перерисовка интерфейса не нужна
    } else if (type == msg::k_kicked || type == msg::k_left) {
        m_companion_code = {};
        reset_room();
        if (m_callbacks.m_on_left) {
            m_callbacks.m_on_left(type == msg::k_kicked ? "kicked" : "left");
        }
    }
    changed();
}

void room_client_t::apply_snapshot(const room_snapshot_t& snapshot) {
    m_room = snapshot;
}

const member_t* room_client_t::member(const std::string& id) const {
    const auto it = std::ranges::find_if(m_room.m_members, [&](const auto& m) { return m.m_id == id; });
    return it == m_room.m_members.end() ? nullptr : &*it;
}

const member_t* room_client_t::me() const {
    return member(m_member_id);
}

const member_status_t* room_client_t::status_of(const std::string& id) const {
    const auto it = std::ranges::find_if(m_room.m_statuses, [&](const auto& s) { return s.m_member_id == id; });
    return it == m_room.m_statuses.end() ? nullptr : &*it;
}

const media_item_t* room_client_t::current_item() const {
    const auto& id = m_room.m_playback.m_timeline.m_item_id;
    if (id.empty()) {
        return nullptr;
    }
    const auto it = std::ranges::find_if(m_room.m_queue.m_items, [&](const auto& i) { return i.m_id == id; });
    return it == m_room.m_queue.m_items.end() ? nullptr : &*it;
}

const watch_progress_t* room_client_t::progress_for(std::string_view source, std::string_view locator) const {
    const auto it = std::ranges::find_if(m_room.m_progress, [&](const watch_progress_t& p) {
        return p.m_source == source && p.m_locator == locator;
    });
    return it == m_room.m_progress.end() ? nullptr : &*it;
}

const stream_info_t* room_client_t::stream(const std::string& id) const {
    const auto it = std::ranges::find_if(m_streams, [&](const auto& s) { return s.m_id == id; });
    return it == m_streams.end() ? nullptr : &*it;
}

bool room_client_t::can_stream() const {
    const auto* m = me();
    return server_supports("live") && m && (m->m_role == role_t::owner || m->m_perms.m_stream);
}

bool room_client_t::is_owner() const {
    const auto* m = me();
    return m && m->m_role == role_t::owner;
}

bool room_client_t::can_control() const {
    const auto* m = me();
    return m && (m->m_role == role_t::owner || m->m_perms.m_control);
}

bool room_client_t::can_edit_queue() const {
    const auto* m = me();
    return m && (m->m_role == role_t::owner || m->m_perms.m_queue);
}

// ---- запросы -------------------------------------------------------------------

void room_client_t::list_rooms() {
    if (m_welcomed) {
        m_pending_list_rooms = false;
        send(make_message(msg::k_list_rooms));
    } else if (m_want_connected) {
        m_pending_list_rooms = true;
    }
}

void room_client_t::create_room(const create_room_options_t& options) {
    m_pending_edits.clear();
    json_t m = make_message(msg::k_create_room);
    m["name"] = options.m_name;
    m["visibility"] = to_string(options.m_visibility);
    m["buffering"] = to_string(options.m_buffering);
    m["everyone_controls"] = options.m_everyone_controls;
    if (options.m_persistent) {
        m["persistent"] = true;
    }
    if (!options.m_password.empty()) {
        m["password"] = options.m_password;
    }
    m["seq"] = next_seq();
    if (m_welcomed) {
        send(m);
    } else {
        m_pending_room_request = m;
    }
}

void room_client_t::join_room(const std::string& room, const std::string& password) {
    m_pending_edits.clear();
    json_t m = make_message(msg::k_join_room);
    m["room"] = room;
    if (!password.empty()) {
        m["password"] = password;
    }
    m["seq"] = next_seq();
    if (m_welcomed) {
        send(m);
    } else {
        m_pending_room_request = m;
    }
}

void room_client_t::resume_room(const std::string& room, const std::string& member_id, const std::string& token) {
    m_pending_edits.clear();
    json_t m = make_message(msg::k_resume);
    m["room"] = room;
    m["member_id"] = member_id;
    m["token"] = token;
    if (m_welcomed) {
        send(m);
    } else {
        m_pending_room_request = m;
    }
}

void room_client_t::leave_room() {
    send(make_message(msg::k_leave_room));
    const bool was = m_in_room;
    reset_room();
    if (was && m_callbacks.m_on_left) {
        m_callbacks.m_on_left("left");
    }
    changed();
}

void room_client_t::set_name(const std::string& name) {
    m_display_name = name;
    json_t m = make_message(msg::k_set_name);
    m["name"] = name;
    send(m);
}

namespace {

json_t playback_command(std::string_view type, const std::string& item) {
    json_t m = make_message(type);
    m["item"] = item;
    return m;
}

} // namespace

void room_client_t::play(std::optional<double> position) {
    json_t m = playback_command(msg::k_play, m_room.m_playback.m_timeline.m_item_id);
    if (position) {
        m["pos"] = std::max(0.0, *position);
    }
    send(m);
}

void room_client_t::pause(double position) {
    json_t m = playback_command(msg::k_pause, m_room.m_playback.m_timeline.m_item_id);
    m["pos"] = std::max(0.0, position);
    send(m);
}

void room_client_t::seek(double position) {
    json_t m = playback_command(msg::k_seek, m_room.m_playback.m_timeline.m_item_id);
    m["pos"] = std::max(0.0, position);
    send(m);
}

void room_client_t::seek_live_edge() {
    json_t m = playback_command(msg::k_seek, m_room.m_playback.m_timeline.m_item_id);
    m["edge"] = true;
    send(m);
}

void room_client_t::set_rate(double rate) {
    json_t m = playback_command(msg::k_set_rate, m_room.m_playback.m_timeline.m_item_id);
    m["rate"] = std::clamp(rate, limits::k_min_rate, limits::k_max_rate);
    send(m);
}

void room_client_t::item_ended(const std::string& item_id) {
    json_t m = make_message(msg::k_item_ended);
    m["item"] = item_id;
    send(m);
}

void room_client_t::send_status(const member_status_t& status) {
    json_t m = make_message(msg::k_status);
    m["status"] = to_json(status);
    send(m);
}

void room_client_t::defer_queue_edit(std::string item_id, std::optional<size_t> destination) {
    if (m_pending_edits.empty()) {
        m_next_edit_ms = time::steady_ms();
    }
    m_pending_edits.push_back({std::move(item_id), destination});
}

bool room_client_t::queue_add(const std::vector<media_item_t>& items, std::string_view mode) {
    const size_t available = limits::k_max_queue - m_room.m_queue.m_items.size();
    if (items.size() > available) {
        if (m_callbacks.m_on_error) {
            m_callbacks.m_on_error(std::string(error_code::k_limit), "queue is full");
        }
        return false;
    }
    json_t envelope = make_message(msg::k_queue_add);
    envelope["mode"] = mode;
    envelope["items"] = json_t::array();
    const size_t overhead = serialize(envelope).size();
    std::vector<json_t> batches;
    size_t bytes = overhead;
    for (const auto& entry : items) {
        json_t item = to_json(entry);
        item.erase("id");
        item.erase("added_by");
        const size_t size = serialize(item).size();
        if (overhead + size > limits::k_max_message_bytes) {
            return false;
        }
        if (batches.empty() || batches.back().size() == limits::k_max_items_per_add ||
            bytes + 1 + size > limits::k_max_message_bytes) {
            batches.push_back(json_t::array());
            bytes = overhead;
        }
        bytes += size + (batches.back().empty() ? 0 : 1);
        batches.back().push_back(std::move(item));
    }
    const auto submit = [&](json_t list, std::string_view operation) {
        json_t message = make_message(msg::k_queue_add);
        message["mode"] = operation;
        message["items"] = std::move(list);
        send(std::move(message));
    };
    if (mode == "end" || batches.size() <= 1) {
        for (auto& batch : batches) {
            submit(std::move(batch), mode);
        }
        return true;
    }
    // next всегда вставляет сразу после текущего. При автозапуске сначала
    // закрепляем первый элемент, затем вставляем остальные порции с конца.
    if (!current_item() || (mode == "play" && can_control())) {
        auto& first = batches.front();
        submit(json_t::array({first.front()}), mode);
        first.erase(first.begin());
    }
    for (auto it = batches.rbegin(); it != batches.rend(); ++it) {
        if (!it->empty()) {
            submit(std::move(*it), "next");
        }
    }
    return true;
}

void room_client_t::queue_remove(const std::string& item_id) {
    json_t m = make_message(msg::k_queue_remove);
    m["item"] = item_id;
    send(m);
}

void room_client_t::queue_move(const std::string& item_id, size_t index,
                               std::optional<std::string_view> group_id) {
    json_t m = make_message(msg::k_queue_move);
    m["item"] = item_id;
    m["index"] = index;
    if (group_id && server_supports("queue_groups")) {
        m["group_id"] = *group_id;
    }
    send(m);
}

void room_client_t::queue_play(const std::string& item_id, bool from_start) {
    json_t m = make_message(msg::k_queue_play);
    m["item"] = item_id;
    if (from_start && server_supports("watch_progress")) {
        m["from_start"] = true;
    }
    send(m);
}

void room_client_t::queue_next() {
    json_t m = make_message(msg::k_queue_next);
    m["from"] = m_room.m_playback.m_timeline.m_item_id;
    send(m);
}

void room_client_t::queue_clear() {
    m_pending_edits.clear();
    send(make_message(msg::k_queue_clear));
}

void room_client_t::queue_update(const media_item_t& item) {
    json_t m = make_message(msg::k_queue_update);
    m["item"] = to_json(item);
    send(m);
}

void room_client_t::queue_shuffle() {
    send(make_message(msg::k_queue_shuffle));
}

void room_client_t::set_repeat(repeat_t mode) {
    json_t m = make_message(msg::k_set_repeat);
    m["mode"] = to_string(mode);
    send(m);
}

void room_client_t::reload_all() {
    if (m_room.m_playback.m_timeline.m_item_id.empty()) {
        return;
    }
    json_t m = make_message(msg::k_reload);
    m["item"] = m_room.m_playback.m_timeline.m_item_id;
    send(std::move(m));
}

void room_client_t::streamer_add(const streamer_t& streamer) {
    json_t m = make_message(msg::k_streamer_add);
    m["streamer"] = to_json(streamer);
    send(std::move(m));
}

void room_client_t::streamer_remove(const std::string& id) {
    json_t m = make_message(msg::k_streamer_remove);
    m["id"] = id;
    send(std::move(m));
}

bool room_client_t::deferred_add(const std::vector<media_item_t>& items, std::string_view group_id,
                                 std::string_view title, double position, uint32_t total_items, bool merge) {
    if (items.empty()) {
        return false;
    }
    size_t cur_items = 0;
    for (const auto& entry : m_room.m_deferred.m_entries) {
        cur_items += entry.m_items.size();
    }
    if ((!merge && m_room.m_deferred.m_entries.size() >= limits::k_max_deferred_entries) ||
        cur_items + items.size() > limits::k_max_deferred_items) {
        if (m_callbacks.m_on_error) {
            m_callbacks.m_on_error(std::string(error_code::k_limit), "deferred list is full");
        }
        return false;
    }

    std::string effective_group(group_id);
    if (effective_group.empty()) {
        effective_group = items.front().m_group_id;
    }
    if (effective_group.empty() && items.size() > limits::k_max_deferred_items_per_add) {
        effective_group = std::format("dg-c-{:x}", static_cast<uint64_t>(time::steady_us()));
    }
    const uint32_t effective_total =
        total_items > 0 ? total_items : static_cast<uint32_t>(items.size());

    json_t envelope = make_message(msg::k_deferred_add);
    envelope["items"] = json_t::array();
    if (!effective_group.empty()) {
        envelope["group_id"] = effective_group;
    }
    if (!title.empty()) {
        envelope["title"] = title;
    }
    if (effective_group.empty() && items.size() == 1 && position > 0.0) {
        envelope["pos"] = position;
    }
    if (effective_total > 0) {
        envelope["total_items"] = effective_total;
    }
    envelope["merge"] = true;
    const size_t overhead = serialize(envelope).size();

    std::vector<json_t> batches;
    size_t bytes = overhead;
    for (const auto& entry : items) {
        json_t item = to_json(entry);
        item.erase("id");
        item.erase("added_by");
        const size_t size = serialize(item).size();
        if (overhead + size > limits::k_max_message_bytes) {
            return false;
        }
        if (batches.empty() || batches.back().size() == limits::k_max_deferred_items_per_add ||
            bytes + 1 + size > limits::k_max_message_bytes) {
            batches.push_back(json_t::array());
            bytes = overhead;
        }
        bytes += size + (batches.back().empty() ? 0 : 1);
        batches.back().push_back(std::move(item));
    }

    for (size_t i = 0; i < batches.size(); ++i) {
        json_t msg_json = make_message(msg::k_deferred_add);
        msg_json["items"] = std::move(batches[i]);
        if (!effective_group.empty()) {
            msg_json["group_id"] = effective_group;
        }
        if (!title.empty()) {
            msg_json["title"] = title;
        }
        if (effective_group.empty() && items.size() == 1 && position > 0.0 && i == 0) {
            msg_json["pos"] = position;
        }
        if (effective_total > 1 || !effective_group.empty()) {
            msg_json["total_items"] = effective_total;
        }
        if (i > 0 || merge) {
            msg_json["merge"] = true;
        }
        send(std::move(msg_json));
    }
    return true;
}

void room_client_t::queue_defer_item(const std::string& item_id, bool keep_position) {
    json_t m = make_message(msg::k_queue_defer);
    m["item"] = item_id;
    m["keep_position"] = keep_position;
    send(std::move(m));
}

void room_client_t::queue_defer_items(const std::vector<std::string>& item_ids, std::string_view group_id,
                                      std::string_view group_title) {
    if (item_ids.empty()) {
        return;
    }
    json_t m = make_message(msg::k_queue_defer);
    json_t arr = json_t::array();
    for (const auto& id : item_ids) {
        arr.push_back(id);
    }
    m["items"] = std::move(arr);
    if (!group_id.empty()) {
        m["group_id"] = group_id;
    }
    if (!group_title.empty()) {
        m["group_title"] = group_title;
    }
    send(std::move(m));
}

void room_client_t::deferred_take(const std::string& entry_id, std::string_view sub_item_id, std::string_view mode,
                                  bool from_start) {
    json_t m = make_message(msg::k_deferred_take);
    m["entry"] = entry_id;
    if (!sub_item_id.empty()) {
        m["item"] = sub_item_id;
    }
    m["mode"] = mode;
    if (from_start && server_supports("watch_progress")) {
        m["from_start"] = true;
    }
    send(std::move(m));
}

void room_client_t::deferred_remove(const std::string& entry_id, std::string_view sub_item_id) {
    json_t m = make_message(msg::k_deferred_remove);
    m["entry"] = entry_id;
    if (!sub_item_id.empty()) {
        m["item"] = sub_item_id;
    }
    send(std::move(m));
}

void room_client_t::deferred_move(const std::string& entry_id, size_t index) {
    json_t m = make_message(msg::k_deferred_move);
    m["entry"] = entry_id;
    m["index"] = index;
    send(std::move(m));
}

void room_client_t::deferred_set_position(const std::string& entry_id, double position) {
    json_t m = make_message(msg::k_deferred_update);
    m["entry"] = entry_id;
    m["pos"] = std::max(0.0, position);
    send(std::move(m));
}

void room_client_t::deferred_clear() {
    send(make_message(msg::k_deferred_clear));
}

void room_client_t::progress_forget(std::string_view source, std::string_view locator) {
    if (!server_supports("watch_progress") || source.empty() || locator.empty()) {
        return;
    }
    json_t m = make_message(msg::k_progress_forget);
    m["source"] = source;
    m["locator"] = locator;
    send(std::move(m));
}

bool room_client_t::server_supports(std::string_view feature) const {
    return m_welcomed && std::ranges::find(m_server_features, feature) != m_server_features.end();
}

void room_client_t::update_settings(const json_t& changes) {
    json_t m = make_message(msg::k_update_settings);
    for (const auto& [key, value] : changes.items()) {
        m[key] = value;
    }
    send(m);
}

void room_client_t::set_permissions(const std::string& member_id, const permissions_t& perms) {
    json_t m = make_message(msg::k_set_permissions);
    m["member"] = member_id;
    m["perms"] = to_json(perms);
    send(m);
}

void room_client_t::transfer_owner(const std::string& member_id) {
    json_t m = make_message(msg::k_transfer_owner);
    m["member"] = member_id;
    send(m);
}

void room_client_t::claim_owner(const std::string& key) {
    json_t m = make_message(msg::k_claim_owner);
    m["key"] = key;
    send(m);
}

void room_client_t::request_companion_code() {
    m_companion_code = {};
    json_t j = make_message(msg::k_companion_code);
    j["seq"] = next_seq();
    send(std::move(j));
}

void room_client_t::kick(const std::string& member_id) {
    json_t m = make_message(msg::k_kick);
    m["member"] = member_id;
    send(m);
}

int64_t room_client_t::stream_start(const json_t& fields) {
    json_t m = make_message(msg::k_stream_start);
    m.update(fields);
    const auto seq = next_seq();
    m["seq"] = seq;
    send(m);
    return seq;
}

void room_client_t::stream_update(const std::string& stream_id, const json_t& fields) {
    json_t m = make_message(msg::k_stream_update);
    m.update(fields);
    m["stream"] = stream_id;
    send(m);
}

void room_client_t::stream_stop(const std::string& stream_id) {
    json_t m = make_message(msg::k_stream_stop);
    m["stream"] = stream_id;
    send(m);
}

int64_t room_client_t::stream_watch(const std::string& stream_id, const json_t& decode, bool audio_only) {
    json_t m = make_message(msg::k_stream_watch);
    m["stream"] = stream_id;
    m["decode"] = decode;
    m["audio_only"] = audio_only;
    const auto seq = next_seq();
    m["seq"] = seq;
    send(m);
    return seq;
}

void room_client_t::stream_unwatch(const std::string& stream_id) {
    json_t m = make_message(msg::k_stream_unwatch);
    m["stream"] = stream_id;
    send(m);
}

void room_client_t::stream_signal(const std::string& stream_id, const std::string& to, const json_t& data) {
    json_t m = make_message(msg::k_stream_signal);
    m["stream"] = stream_id;
    if (!to.empty()) {
        m["to"] = to;
    }
    m["data"] = data;
    send(m);
}

} // namespace ph::client
