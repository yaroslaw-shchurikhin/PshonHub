#include "protocol/codec.hpp"

#include "core/strings.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

namespace ph::protocol {

namespace {

constexpr int k_max_depth = 16;

// Предварительная проверка вложенности до разбора, чтобы ограничить работу парсера
// на враждебных входных данных.
bool depth_within_limit(std::string_view text) {
    int depth = 0;
    bool in_string = false;
    bool escape = false;
    for (const char c : text) {
        if (in_string) {
            if (escape) {
                escape = false;
            } else if (c == '\\') {
                escape = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > k_max_depth) {
                return false;
            }
        } else if (c == '}' || c == ']') {
            --depth;
        }
    }
    return true;
}

template <typename T>
error_t parse_error(std::string_view what, const std::string& detail) {
    return make_error(errc_t::parse, std::format("{}: {}", what, detail));
}

} // namespace

result_t<json_t> parse_message(std::string_view text, size_t max_bytes) {
    if (text.size() > max_bytes) {
        return make_error(errc_t::limit_exceeded, "message too large");
    }
    if (!depth_within_limit(text)) {
        return make_error(errc_t::limit_exceeded, "message nested too deeply");
    }
    json_t value = json_t::parse(text, nullptr, false);
    if (value.is_discarded() || !value.is_object()) {
        return make_error(errc_t::parse, "malformed json");
    }
    const auto it = value.find("type");
    if (it == value.end() || !it->is_string()) {
        return make_error(errc_t::parse, "missing type");
    }
    return value;
}

std::string serialize(const json_t& message) {
    // replace: некорректный UTF-8 не должен ронять сериализацию.
    return message.dump(-1, ' ', false, json_t::error_handler_t::replace);
}

// ---- field_reader_t ----------------------------------------------------------

void field_reader_t::fail(std::string message) {
    if (m_error.empty()) {
        m_error = std::move(message);
    }
}

const json_t* field_reader_t::find(std::string_view key, bool required) {
    if (!m_error.empty()) {
        return nullptr;
    }
    if (!m_object.is_object()) {
        fail("expected object");
        return nullptr;
    }
    const auto it = m_object.find(key);
    if (it == m_object.end() || it->is_null()) {
        if (required) {
            fail(std::format("missing field '{}'", key));
        }
        return nullptr;
    }
    return &*it;
}

std::string field_reader_t::string(std::string_view key, size_t max_bytes, bool required, std::string fallback) {
    auto value = optional_string(key, max_bytes);
    if (!value) {
        if (required) {
            fail(std::format("missing field '{}'", key));
        }
        return fallback;
    }
    return std::move(*value);
}

std::optional<std::string> field_reader_t::optional_string(std::string_view key, size_t max_bytes) {
    const json_t* value = find(key, false);
    if (!value) {
        return std::nullopt;
    }
    if (!value->is_string()) {
        fail(std::format("field '{}' must be a string", key));
        return std::nullopt;
    }
    const auto& text = value->get_ref<const std::string&>();
    if (text.size() > max_bytes) {
        fail(std::format("field '{}' is too long", key));
        return std::nullopt;
    }
    if (!str::is_valid_utf8(text)) {
        fail(std::format("field '{}' is not valid utf-8", key));
        return std::nullopt;
    }
    return text;
}

double field_reader_t::number(std::string_view key, double min, double max, bool required, double fallback) {
    auto value = optional_number(key, min, max);
    if (!value) {
        if (required) {
            fail(std::format("missing field '{}'", key));
        }
        return fallback;
    }
    return *value;
}

std::optional<double> field_reader_t::optional_number(std::string_view key, double min, double max) {
    const json_t* value = find(key, false);
    if (!value) {
        return std::nullopt;
    }
    if (!value->is_number()) {
        fail(std::format("field '{}' must be a number", key));
        return std::nullopt;
    }
    const double number = value->get<double>();
    if (!std::isfinite(number) || number < min || number > max) {
        fail(std::format("field '{}' is out of range", key));
        return std::nullopt;
    }
    return number;
}

int64_t field_reader_t::integer(std::string_view key, int64_t min, int64_t max, bool required, int64_t fallback) {
    auto value = optional_integer(key, min, max);
    if (!value) {
        if (required) {
            fail(std::format("missing field '{}'", key));
        }
        return fallback;
    }
    return *value;
}

std::optional<int64_t> field_reader_t::optional_integer(std::string_view key, int64_t min, int64_t max) {
    const json_t* value = find(key, false);
    if (!value) {
        return std::nullopt;
    }
    if (!value->is_number_integer()) {
        fail(std::format("field '{}' must be an integer", key));
        return std::nullopt;
    }
    int64_t number = 0;
    if (value->is_number_unsigned()) {
        const auto u = value->get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            fail(std::format("field '{}' is out of range", key));
            return std::nullopt;
        }
        number = static_cast<int64_t>(u);
    } else {
        number = value->get<int64_t>();
    }
    if (number < min || number > max) {
        fail(std::format("field '{}' is out of range", key));
        return std::nullopt;
    }
    return number;
}

bool field_reader_t::boolean(std::string_view key, bool required, bool fallback) {
    auto value = optional_boolean(key);
    if (!value) {
        if (required) {
            fail(std::format("missing field '{}'", key));
        }
        return fallback;
    }
    return *value;
}

std::optional<bool> field_reader_t::optional_boolean(std::string_view key) {
    const json_t* value = find(key, false);
    if (!value) {
        return std::nullopt;
    }
    if (!value->is_boolean()) {
        fail(std::format("field '{}' must be a boolean", key));
        return std::nullopt;
    }
    return value->get<bool>();
}

const json_t* field_reader_t::array(std::string_view key, size_t max_items, bool required) {
    const json_t* value = find(key, required);
    if (!value) {
        return nullptr;
    }
    if (!value->is_array()) {
        fail(std::format("field '{}' must be an array", key));
        return nullptr;
    }
    if (value->size() > max_items) {
        fail(std::format("field '{}' has too many items", key));
        return nullptr;
    }
    return value;
}

const json_t* field_reader_t::object(std::string_view key, bool required) {
    const json_t* value = find(key, required);
    if (!value) {
        return nullptr;
    }
    if (!value->is_object()) {
        fail(std::format("field '{}' must be an object", key));
        return nullptr;
    }
    return value;
}

// ---- сериализация --------------------------------------------------------------

json_t to_json(const media_item_t& item) {
    json_t j = {
        {"id", item.m_id},
        {"source", item.m_source},
        {"locator", item.m_locator},
        {"title", item.m_title},
        {"duration", item.m_duration},
        {"live", item.m_is_live},
    };
    if (!item.m_author.empty()) {
        j["author"] = item.m_author;
    }
    if (!item.m_thumbnail.empty()) {
        j["thumbnail"] = item.m_thumbnail;
    }
    if (!item.m_added_by.empty()) {
        j["added_by"] = item.m_added_by;
    }
    if (!item.m_group_id.empty()) {
        j["group_id"] = item.m_group_id;
    }
    if (!item.m_group_title.empty()) {
        j["group_title"] = item.m_group_title;
    }
    return j;
}

json_t to_json(const permissions_t& perms) {
    return {{"control", perms.m_control}, {"queue", perms.m_queue}, {"stream", perms.m_stream}};
}

json_t to_json(const member_t& member) {
    json_t j = {
        {"id", member.m_id},
        {"name", member.m_name},
        {"role", to_string(member.m_role)},
        {"perms", to_json(member.m_perms)},
        {"connected", member.m_connected},
    };
    if (member.m_companion) {
        j["companion"] = true;
    }
    if (!member.m_client.empty()) {
        j["client"] = member.m_client;
    }
    return j;
}

json_t to_json(const member_status_t& status) {
    json_t j = {
        {"member", status.m_member_id},
        {"state", to_string(status.m_state)},
        {"item", status.m_item_id},
        {"pos", status.m_position},
        {"rev", status.m_revision},
        {"rtt", status.m_rtt_ms},
        {"drift", status.m_drift},
    };
    if (!status.m_error.empty()) {
        j["error"] = status.m_error;
    }
    if (status.m_away) {
        j["away"] = true;
    }
    return j;
}

json_t to_json(const background_t& b) {
    json_t j = {{"kind", to_string(b.m_kind)}};
    if (b.m_kind == background_kind_t::none) {
        return j;
    }
    j["asset"] = b.m_asset;
    j["origin"] = b.m_origin;
    j["w"] = b.m_width;
    j["h"] = b.m_height;
    j["dim"] = b.m_dim;
    j["blur"] = b.m_blur;
    j["fit"] = to_string(b.m_fit);
    j["x"] = b.m_pos_x;
    j["y"] = b.m_pos_y;
    return j;
}

json_t to_json(const room_settings_t& settings) {
    return {
        {"background", to_json(settings.m_background)},
        {"name", settings.m_name},
        {"visibility", to_string(settings.m_visibility)},
        {"has_password", settings.m_has_password},
        {"has_owner_key", settings.m_has_owner_key},
        {"buffering", to_string(settings.m_buffering_policy)},
        {"default_perms", to_json(settings.m_default_perms)},
        {"auto_advance", settings.m_auto_advance},
        {"repeat", to_string(settings.m_repeat)},
        {"skip_sponsors", settings.m_skip_sponsors},
    };
}

json_t to_json(const timeline_t& timeline) {
    return {
        {"item", timeline.m_item_id},
        {"paused", timeline.m_paused},
        {"pos", timeline.m_position},
        {"ref", timeline.m_reference_time},
        {"rate", timeline.m_rate},
    };
}

json_t to_json(const playback_t& playback) {
    json_t j = {
        {"timeline", to_json(playback.m_timeline)},
        {"hold", to_string(playback.m_hold)},
        {"rev", playback.m_revision},
        {"live", playback.m_is_live},
    };
    if (playback.m_shifted) {
        j["shifted"] = true; // расширение live_seek: без него поле не нужно и старым клиентам
    }
    return j;
}

json_t to_json(const queue_t& queue) {
    json_t items = json_t::array();
    for (const auto& item : queue.m_items) {
        items.push_back(to_json(item));
    }
    return {{"items", std::move(items)}, {"rev", queue.m_revision}};
}

json_t to_json(const room_summary_t& summary) {
    json_t names = json_t::array();
    for (const auto& name : summary.m_member_names) {
        names.push_back(name);
    }
    json_t streams = json_t::array();
    for (const auto& stream : summary.m_streams) {
        streams.push_back({{"owner", stream.m_owner}, {"name", stream.m_name}});
    }
    return {
        {"id", summary.m_id},
        {"name", summary.m_name},
        {"members", summary.m_members},
        {"has_password", summary.m_has_password},
        {"now_playing", summary.m_now_playing},
        {"playback_state", to_string(summary.m_playback_state)},
        {"queue_size", summary.m_queue_size},
        {"persistent", summary.m_persistent},
        {"member_names", std::move(names)},
        {"streams", std::move(streams)},
    };
}

json_t to_json(const room_snapshot_t& snapshot) {
    json_t members = json_t::array();
    for (const auto& member : snapshot.m_members) {
        members.push_back(to_json(member));
    }
    json_t statuses = json_t::array();
    for (const auto& status : snapshot.m_statuses) {
        statuses.push_back(to_json(status));
    }
    json_t streamers = json_t::array();
    for (const auto& streamer : snapshot.m_streamers) {
        streamers.push_back(to_json(streamer));
    }
    json_t j = {
        {"room", snapshot.m_room_id},
        {"settings", to_json(snapshot.m_settings)},
        {"members", std::move(members)},
        {"statuses", std::move(statuses)},
        {"queue", to_json(snapshot.m_queue)},
        {"playback", to_json(snapshot.m_playback)},
        {"streamers", std::move(streamers)},
    };
    if (!snapshot.m_deferred.m_entries.empty() || snapshot.m_deferred.m_revision > 0) {
        j["deferred"] = to_json(snapshot.m_deferred);
    }
    if (!snapshot.m_progress.empty()) {
        json_t progress = json_t::array();
        for (const auto& entry : snapshot.m_progress) {
            progress.push_back(to_json(entry));
        }
        j["progress"] = std::move(progress);
    }
    return j;
}

// ---- разбор -------------------------------------------------------------------

namespace {

template <typename T>
result_t<T> finish(field_reader_t& reader, T value, std::string_view what) {
    if (!reader.ok()) {
        return make_error(errc_t::parse, std::format("{}: {}", what, reader.error()));
    }
    return value;
}

} // namespace

result_t<media_item_t> parse_media_item(const json_t& value) {
    field_reader_t r(value);
    media_item_t item;
    item.m_id = r.string("id", limits::k_max_id, false);
    item.m_source = r.string("source", limits::k_max_source);
    item.m_locator = r.string("locator", limits::k_max_locator);
    item.m_title = r.string("title", limits::k_max_title, false);
    item.m_author = r.string("author", limits::k_max_name * 2, false);
    item.m_thumbnail = r.string("thumbnail", limits::k_max_thumbnail, false);
    item.m_duration = r.number("duration", 0, limits::k_max_duration, false, 0);
    item.m_is_live = r.boolean("live", false, false);
    item.m_added_by = r.string("added_by", limits::k_max_id, false);
    item.m_group_id = r.string("group_id", limits::k_max_group_id, false);
    item.m_group_title = r.string("group_title", limits::k_max_title, false);
    if (r.ok() && (item.m_source.empty() || item.m_locator.empty())) {
        r.fail("empty source or locator");
    }
    if (r.ok() && !item.m_thumbnail.empty() && !str::istarts_with(item.m_thumbnail, "https://") &&
        !str::istarts_with(item.m_thumbnail, "http://")) {
        r.fail("thumbnail must be http(s) url");
    }
    return finish(r, std::move(item), "media item");
}

result_t<permissions_t> parse_permissions(const json_t& value) {
    field_reader_t r(value);
    permissions_t perms;
    perms.m_control = r.boolean("control");
    perms.m_queue = r.boolean("queue");
    // Поля нет у старых клиентов и серверов: по умолчанию трансляции разрешены.
    perms.m_stream = r.boolean("stream", false, true);
    return finish(r, perms, "permissions");
}

result_t<member_t> parse_member(const json_t& value) {
    field_reader_t r(value);
    member_t member;
    member.m_id = r.string("id", limits::k_max_id);
    member.m_name = r.string("name", limits::k_max_name * 4);
    const auto role = parse_role(r.string("role", 16));
    member.m_connected = r.boolean("connected", false, true);
    member.m_companion = r.boolean("companion", false, false);
    member.m_client = r.string("client", limits::k_max_client, false);
    if (const json_t* perms = r.object("perms")) {
        auto parsed = parse_permissions(*perms);
        if (!parsed) {
            r.fail(parsed.error().m_message);
        } else {
            member.m_perms = *parsed;
        }
    }
    if (r.ok() && !role) {
        r.fail("unknown role");
    }
    member.m_role = role.value_or(role_t::member);
    return finish(r, std::move(member), "member");
}

result_t<member_status_t> parse_member_status(const json_t& value) {
    field_reader_t r(value);
    member_status_t status;
    status.m_member_id = r.string("member", limits::k_max_id, false);
    const auto state = parse_member_state(r.string("state", 16));
    status.m_item_id = r.string("item", limits::k_max_id, false);
    status.m_position = r.number("pos", 0, limits::k_max_duration, false, 0);
    status.m_revision = r.integer("rev", 0, std::numeric_limits<int64_t>::max(), false, 0);
    status.m_rtt_ms = static_cast<int32_t>(r.integer("rtt", 0, 600'000, false, 0));
    status.m_drift = r.number("drift", -limits::k_max_duration, limits::k_max_duration, false, 0);
    status.m_error = r.string("error", limits::k_max_status_error, false);
    status.m_away = r.boolean("away", false, false);
    if (r.ok() && !state) {
        r.fail("unknown state");
    }
    status.m_state = state.value_or(member_state_t::idle);
    return finish(r, std::move(status), "member status");
}

result_t<background_t> parse_background(const json_t& value) {
    field_reader_t r(value);
    background_t b;
    const std::string kind = r.string("kind", 32);
    if (!r.ok()) {
        return make_error(errc_t::parse, "background: " + r.error());
    }
    if (kind != "image") {
        // Неизвестный (более новый) вид фона — стандартный фон, а не ошибка.
        return b;
    }
    b.m_kind = background_kind_t::image;
    b.m_asset = r.string("asset", limits::k_asset_id);
    b.m_origin = r.string("origin", limits::k_max_origin, false);
    b.m_width = static_cast<uint32_t>(r.integer("w", 0, 65535, false, 0));
    b.m_height = static_cast<uint32_t>(r.integer("h", 0, 65535, false, 0));
    b.m_dim = r.number("dim", 0.0, limits::k_max_dim, false, b.m_dim);
    b.m_blur = r.number("blur", 0.0, 1.0, false, 0.0);
    const auto fit = parse_background_fit(r.string("fit", 16, false, "cover"));
    b.m_pos_x = r.number("x", 0.0, 1.0, false, 0.5);
    b.m_pos_y = r.number("y", 0.0, 1.0, false, 0.5);
    if (r.ok() && !is_asset_id(b.m_asset)) {
        r.fail("bad asset id");
    }
    if (r.ok() && !fit) {
        r.fail("bad fit");
    }
    b.m_fit = fit.value_or(background_fit_t::cover);
    return finish(r, std::move(b), "background");
}

result_t<room_settings_t> parse_room_settings(const json_t& value) {
    field_reader_t r(value);
    room_settings_t settings;
    settings.m_name = r.string("name", limits::k_max_room_name * 4);
    const auto visibility = parse_visibility(r.string("visibility", 16));
    settings.m_has_password = r.boolean("has_password", false, false);
    settings.m_has_owner_key = r.boolean("has_owner_key", false, false);
    const auto policy = parse_buffering_policy(r.string("buffering", 24));
    if (const json_t* perms = r.object("default_perms")) {
        auto parsed = parse_permissions(*perms);
        if (parsed) {
            settings.m_default_perms = *parsed;
        } else {
            r.fail(parsed.error().m_message);
        }
    }
    settings.m_auto_advance = r.boolean("auto_advance", false, true);
    // Необязательное поле: серверы до 0.3.1 его не присылают.
    const auto repeat = parse_repeat(r.string("repeat", 8, false, "off"));
    if (r.ok() && !repeat) {
        r.fail("unknown repeat mode");
    }
    settings.m_repeat = repeat.value_or(repeat_t::off);
    settings.m_skip_sponsors = r.boolean("skip_sponsors", false, false);
    if (const json_t* background = r.object("background", false)) {
        auto parsed = parse_background(*background);
        if (parsed) {
            settings.m_background = std::move(*parsed);
        } else {
            r.fail(parsed.error().m_message);
        }
    }
    if (r.ok() && (!visibility || !policy)) {
        r.fail("unknown enum value");
    }
    settings.m_visibility = visibility.value_or(visibility_t::private_room);
    settings.m_buffering_policy = policy.value_or(buffering_policy_t::pause_all);
    return finish(r, std::move(settings), "settings");
}

result_t<timeline_t> parse_timeline(const json_t& value) {
    field_reader_t r(value);
    timeline_t timeline;
    timeline.m_item_id = r.string("item", limits::k_max_id, false);
    timeline.m_paused = r.boolean("paused");
    timeline.m_position = r.number("pos", 0, limits::k_max_duration);
    timeline.m_reference_time = r.integer("ref", std::numeric_limits<int64_t>::min() / 2,
                                          std::numeric_limits<int64_t>::max() / 2);
    timeline.m_rate = r.number("rate", limits::k_min_rate, limits::k_max_rate);
    return finish(r, std::move(timeline), "timeline");
}

result_t<playback_t> parse_playback(const json_t& value) {
    field_reader_t r(value);
    playback_t playback;
    if (const json_t* timeline = r.object("timeline")) {
        auto parsed = parse_timeline(*timeline);
        if (parsed) {
            playback.m_timeline = std::move(*parsed);
        } else {
            r.fail(parsed.error().m_message);
        }
    }
    const auto hold = parse_hold(r.string("hold", 16));
    playback.m_revision = r.integer("rev", 0, std::numeric_limits<int64_t>::max());
    playback.m_is_live = r.boolean("live", false, false);
    playback.m_shifted = playback.m_is_live && r.boolean("shifted", false, false);
    if (r.ok() && !hold) {
        r.fail("unknown hold");
    }
    playback.m_hold = hold.value_or(hold_t::none);
    return finish(r, std::move(playback), "playback");
}

result_t<queue_t> parse_queue(const json_t& value) {
    field_reader_t r(value);
    queue_t queue;
    queue.m_revision = r.integer("rev", 0, std::numeric_limits<int64_t>::max());
    if (const json_t* items = r.array("items", limits::k_max_queue)) {
        for (const auto& entry : *items) {
            auto item = parse_media_item(entry);
            if (!item) {
                r.fail(item.error().m_message);
                break;
            }
            queue.m_items.push_back(std::move(*item));
        }
    }
    return finish(r, std::move(queue), "queue");
}

result_t<room_summary_t> parse_room_summary(const json_t& value) {
    field_reader_t r(value);
    room_summary_t summary;
    summary.m_id = r.string("id", limits::k_max_id);
    summary.m_name = r.string("name", limits::k_max_room_name * 4, false);
    summary.m_members = static_cast<size_t>(r.integer("members", 0, 100'000, false, 0));
    summary.m_has_password = r.boolean("has_password", false, false);
    summary.m_now_playing = r.string("now_playing", limits::k_max_title, false);
    const std::string state = r.string("playback_state", 32, false);
    if (!state.empty()) {
        if (const auto parsed = parse_room_playback_state(state)) {
            summary.m_playback_state = *parsed;
        }
    }
    summary.m_queue_size = static_cast<size_t>(r.integer("queue_size", 0, static_cast<int64_t>(limits::k_max_queue), false, 0));
    summary.m_persistent = r.boolean("persistent", false, false);
    if (const json_t* names = r.array("member_names", limits::k_max_summary_members, false)) {
        for (const auto& entry : *names) {
            if (!entry.is_string()) {
                r.fail("member_names entry must be a string");
                break;
            }
            const auto& text = entry.get_ref<const std::string&>();
            if (text.size() > limits::k_max_name * 4 || !str::is_valid_utf8(text)) {
                r.fail("invalid member_names entry");
                break;
            }
            summary.m_member_names.push_back(text);
        }
    }
    if (const json_t* streams = r.array("streams", limits::k_max_summary_streams, false)) {
        for (const auto& entry : *streams) {
            field_reader_t sr(entry);
            room_stream_summary_t s;
            s.m_owner = sr.string("owner", limits::k_max_name * 4, false);
            s.m_name = sr.string("name", limits::k_max_stream_name * 4, false);
            if (!sr.ok()) {
                r.fail(sr.error());
                break;
            }
            summary.m_streams.push_back(std::move(s));
        }
    }
    return finish(r, std::move(summary), "room summary");
}

result_t<room_snapshot_t> parse_room_snapshot(const json_t& value) {
    field_reader_t r(value);
    room_snapshot_t snapshot;
    snapshot.m_room_id = r.string("room", limits::k_max_id);
    if (const json_t* settings = r.object("settings")) {
        auto parsed = parse_room_settings(*settings);
        parsed ? void(snapshot.m_settings = std::move(*parsed)) : r.fail(parsed.error().m_message);
    }
    if (const json_t* members = r.array("members", 1000)) {
        for (const auto& entry : *members) {
            auto member = parse_member(entry);
            if (!member) {
                r.fail(member.error().m_message);
                break;
            }
            snapshot.m_members.push_back(std::move(*member));
        }
    }
    if (const json_t* statuses = r.array("statuses", 1000, false)) {
        for (const auto& entry : *statuses) {
            auto status = parse_member_status(entry);
            if (!status) {
                r.fail(status.error().m_message);
                break;
            }
            snapshot.m_statuses.push_back(std::move(*status));
        }
    }
    if (const json_t* queue = r.object("queue")) {
        auto parsed = parse_queue(*queue);
        parsed ? void(snapshot.m_queue = std::move(*parsed)) : r.fail(parsed.error().m_message);
    }
    if (const json_t* playback = r.object("playback")) {
        auto parsed = parse_playback(*playback);
        parsed ? void(snapshot.m_playback = std::move(*parsed)) : r.fail(parsed.error().m_message);
    }
    if (const json_t* streamers = r.array("streamers", limits::k_max_streamers, false)) {
        for (const auto& entry : *streamers) {
            auto streamer = parse_streamer(entry);
            if (!streamer) {
                r.fail(streamer.error().m_message);
                break;
            }
            snapshot.m_streamers.push_back(std::move(*streamer));
        }
    }
    if (const json_t* deferred = r.object("deferred", false)) {
        auto parsed = parse_deferred_list(*deferred);
        parsed ? void(snapshot.m_deferred = std::move(*parsed)) : r.fail(parsed.error().m_message);
    }
    if (const json_t* progress = r.array("progress", limits::k_max_watch_progress, false)) {
        for (const auto& entry : *progress) {
            auto parsed = parse_watch_progress(entry);
            if (!parsed) {
                r.fail(parsed.error().m_message);
                break;
            }
            if (parsed->m_position <= 0.0) {
                r.fail("snapshot progress entry must have positive pos");
                break;
            }
            snapshot.m_progress.push_back(std::move(*parsed));
        }
    }
    return finish(r, std::move(snapshot), "room snapshot");
}

json_t to_json(const streamer_t& streamer) {
    json_t j = {
        {"id", streamer.m_id},
        {"platform", streamer.m_platform},
        {"channel", streamer.m_channel},
        {"locator", streamer.m_locator},
    };
    if (!streamer.m_name.empty()) {
        j["name"] = streamer.m_name;
    }
    return j;
}

result_t<streamer_t> parse_streamer(const json_t& value) {
    field_reader_t r(value);
    streamer_t streamer;
    streamer.m_id = r.string("id", limits::k_max_id, false);
    streamer.m_platform = r.string("platform", limits::k_max_source);
    streamer.m_channel = r.string("channel", limits::k_max_channel);
    streamer.m_locator = r.string("locator", limits::k_max_locator);
    std::string raw_name = r.string("name", limits::k_max_streamer_name * 4, false);
    std::string clean_name;
    clean_name.reserve(raw_name.size());
    for (const char c : raw_name) {
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) {
            clean_name.push_back(c);
        }
    }
    streamer.m_name = str::truncate_utf8(str::trim(clean_name), limits::k_max_streamer_name);
    if (r.ok() && (streamer.m_platform.empty() || streamer.m_channel.empty() || streamer.m_locator.empty())) {
        r.fail("empty platform, channel or locator");
    }
    if (r.ok()) {
        const bool valid_platform = std::ranges::all_of(streamer.m_platform, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
        if (!valid_platform) {
            r.fail("invalid platform");
        }
    }
    return finish(r, std::move(streamer), "streamer");
}

json_t to_json(const deferred_entry_t& entry) {
    json_t items = json_t::array();
    for (const auto& item : entry.m_items) {
        items.push_back(to_json(item));
    }
    json_t j = {
        {"id", entry.m_id},
        {"kind", to_string(entry.m_kind)},
        {"title", entry.m_title},
        {"items", std::move(items)},
    };
    if (!entry.m_group_id.empty()) {
        j["group_id"] = entry.m_group_id;
    }
    if (!entry.m_author.empty()) {
        j["author"] = entry.m_author;
    }
    if (!entry.m_thumbnail.empty()) {
        j["thumbnail"] = entry.m_thumbnail;
    }
    if (!entry.m_added_by.empty()) {
        j["added_by"] = entry.m_added_by;
    }
    if (entry.m_added_at > 0) {
        j["added_at"] = entry.m_added_at;
    }
    if (entry.m_kind == deferred_kind_t::video && entry.m_position > 0) {
        j["pos"] = entry.m_position;
    }
    if (entry.m_total_items > 0) {
        j["total_items"] = entry.m_total_items;
    }
    return j;
}

json_t to_json(const deferred_list_t& list) {
    json_t entries = json_t::array();
    for (const auto& entry : list.m_entries) {
        entries.push_back(to_json(entry));
    }
    return {{"entries", std::move(entries)}, {"rev", list.m_revision}};
}

result_t<deferred_entry_t> parse_deferred_entry(const json_t& value) {
    field_reader_t r(value);
    deferred_entry_t entry;
    entry.m_id = r.string("id", limits::k_max_id, false);
    const auto kind = parse_deferred_kind(r.string("kind", 16));
    entry.m_group_id = r.string("group_id", limits::k_max_group_id, false);
    entry.m_title = r.string("title", limits::k_max_title, false);
    entry.m_author = r.string("author", limits::k_max_name * 2, false);
    entry.m_thumbnail = r.string("thumbnail", limits::k_max_thumbnail, false);
    std::string raw_added_by = r.string("added_by", limits::k_max_name * 4, false);
    std::string clean_added_by;
    clean_added_by.reserve(raw_added_by.size());
    for (const char c : raw_added_by) {
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) {
            clean_added_by.push_back(c);
        }
    }
    entry.m_added_by = str::truncate_utf8(str::trim(clean_added_by), limits::k_max_name);
    entry.m_added_at = r.integer("added_at", 0, std::numeric_limits<int64_t>::max() / 2, false, 0);
    entry.m_position = r.number("pos", 0, limits::k_max_duration, false, 0.0);
    const auto total_raw = r.integer("total_items", 0, static_cast<int64_t>(limits::k_max_deferred_items), false, 0);
    if (const json_t* items = r.array("items", limits::k_max_deferred_items)) {
        for (const auto& item_json : *items) {
            auto item = parse_media_item(item_json);
            if (!item) {
                r.fail(item.error().m_message);
                break;
            }
            if (item->m_is_live || item->m_source == k_live_source) {
                r.fail("live items cannot be deferred");
                break;
            }
            entry.m_items.push_back(std::move(*item));
        }
    }
    if (r.ok() && !kind) {
        r.fail("unknown deferred kind");
    }
    if (r.ok() && !entry.m_thumbnail.empty() && !str::istarts_with(entry.m_thumbnail, "https://") &&
        !str::istarts_with(entry.m_thumbnail, "http://")) {
        r.fail("thumbnail must be http(s) url");
    }
    if (r.ok() && entry.m_items.empty()) {
        r.fail("deferred entry has no items");
    }
    if (r.ok() && kind == deferred_kind_t::video && entry.m_items.size() != 1) {
        r.fail("deferred video must have exactly one item");
    }
    entry.m_kind = kind.value_or(deferred_kind_t::video);
    if (entry.m_kind == deferred_kind_t::playlist) {
        entry.m_position = 0.0;
    }
    entry.m_total_items = static_cast<uint32_t>(
        std::max<int64_t>(total_raw, static_cast<int64_t>(entry.m_items.size())));
    return finish(r, std::move(entry), "deferred entry");
}

result_t<deferred_list_t> parse_deferred_list(const json_t& value) {
    field_reader_t r(value);
    deferred_list_t list;
    list.m_revision = r.integer("rev", 0, std::numeric_limits<int64_t>::max());
    size_t total_items = 0;
    if (const json_t* entries = r.array("entries", limits::k_max_deferred_entries)) {
        for (const auto& entry_json : *entries) {
            auto entry = parse_deferred_entry(entry_json);
            if (!entry) {
                r.fail(entry.error().m_message);
                break;
            }
            total_items += entry->m_items.size();
            if (total_items > limits::k_max_deferred_items) {
                r.fail("too many deferred items");
                break;
            }
            list.m_entries.push_back(std::move(*entry));
        }
    }
    return finish(r, std::move(list), "deferred list");
}

json_t to_json(const watch_progress_t& progress) {
    json_t j = {
        {"source", progress.m_source},
        {"locator", progress.m_locator},
        {"pos", progress.m_position},
    };
    if (progress.m_duration > 0.0) {
        j["dur"] = progress.m_duration;
    }
    if (progress.m_updated_at > 0) {
        j["updated_at"] = progress.m_updated_at;
    }
    return j;
}

result_t<watch_progress_t> parse_watch_progress(const json_t& value) {
    field_reader_t r(value);
    watch_progress_t progress;
    progress.m_source = r.string("source", limits::k_max_source);
    progress.m_locator = r.string("locator", limits::k_max_locator);
    progress.m_position = r.number("pos", 0.0, limits::k_max_duration);
    progress.m_duration = r.number("dur", 0.0, limits::k_max_duration, false, 0.0);
    progress.m_updated_at = r.integer("updated_at", 0, std::numeric_limits<int64_t>::max() / 2, false, 0);
    if (r.ok() && (progress.m_source.empty() || progress.m_locator.empty())) {
        r.fail("empty source or locator");
    }
    if (r.ok() && progress.m_source == k_live_source) {
        r.fail("live items cannot have watch progress");
    }
    return finish(r, std::move(progress), "watch progress");
}

json_t to_json(const stream_info_t& stream) {
    json_t j = {{"id", stream.m_id},       {"owner", stream.m_owner}, {"name", stream.m_name},
                {"w", stream.m_width},      {"h", stream.m_height},    {"fps", stream.m_fps},
                {"codec", stream.m_codec},  {"video", stream.m_video}, {"audio", stream.m_audio},
                {"hdr", stream.m_hdr},      {"viewers", stream.m_viewers}, {"started", stream.m_started}};
    return j;
}

json_t to_json(const ice_server_info_t& server) {
    json_t j = {{"urls", server.m_urls}};
    if (!server.m_username.empty()) {
        j["username"] = server.m_username;
        j["credential"] = server.m_credential;
    }
    return j;
}

result_t<stream_info_t> parse_stream_info(const json_t& value) {
    field_reader_t r(value);
    stream_info_t stream;
    stream.m_id = r.string("id", limits::k_max_id);
    stream.m_owner = r.string("owner", limits::k_max_id);
    stream.m_name = r.string("name", limits::k_max_stream_name, false);
    stream.m_width = r.integer("w", 0, limits::k_max_stream_dim, false, 0);
    stream.m_height = r.integer("h", 0, limits::k_max_stream_dim, false, 0);
    stream.m_fps = r.number("fps", 0, limits::k_max_stream_fps, false, 0);
    stream.m_codec = r.string("codec", limits::k_max_stream_codec, false);
    stream.m_video = r.boolean("video", false, true);
    stream.m_audio = r.boolean("audio", false, false);
    stream.m_hdr = r.boolean("hdr", false, false);
    stream.m_started = r.integer("started", 0, std::numeric_limits<int64_t>::max(), false, 0);
    if (const json_t* viewers = r.array("viewers", 1000, false)) {
        for (const auto& viewer : *viewers) {
            if (!viewer.is_string() || viewer.get_ref<const std::string&>().size() > limits::k_max_id) {
                r.fail("viewers: bad member id");
                break;
            }
            stream.m_viewers.push_back(viewer.get<std::string>());
        }
    }
    return finish(r, std::move(stream), "stream");
}

result_t<ice_server_info_t> parse_ice_server(const json_t& value) {
    field_reader_t r(value);
    ice_server_info_t server;
    server.m_urls = r.string("urls", 256);
    server.m_username = r.string("username", 256, false);
    server.m_credential = r.string("credential", 256, false);
    if (r.ok() && !server.m_urls.starts_with("stun:") && !server.m_urls.starts_with("turn:") &&
        !server.m_urls.starts_with("turns:")) {
        r.fail("ice server: unsupported scheme");
    }
    return finish(r, std::move(server), "ice server");
}

std::string live_locator(std::string_view stream_id) {
    return "stream:" + std::string(stream_id);
}

std::optional<std::string> parse_live_locator(std::string_view locator) {
    constexpr std::string_view prefix = "stream:";
    if (!locator.starts_with(prefix) || locator.size() == prefix.size() ||
        locator.size() > prefix.size() + limits::k_max_id) {
        return std::nullopt;
    }
    const std::string_view id = locator.substr(prefix.size());
    if (!std::ranges::all_of(id, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); })) {
        return std::nullopt;
    }
    return std::string(id);
}

json_t make_message(std::string_view type) {
    return json_t{{"type", type}};
}

json_t make_error_message(std::string_view code, std::string_view text, std::optional<int64_t> ref_seq) {
    json_t j = make_message("error");
    j["code"] = code;
    j["message"] = str::truncate_utf8(text, limits::k_max_error_text);
    if (ref_seq) {
        j["seq"] = *ref_seq;
    }
    return j;
}

// ---- перечисления -------------------------------------------------------------

const char* to_string(visibility_t value) {
    return value == visibility_t::public_room ? "public" : "private";
}

const char* to_string(buffering_policy_t value) {
    return value == buffering_policy_t::pause_all ? "pause_all" : "continue";
}

const char* to_string(role_t value) {
    return value == role_t::owner ? "owner" : "member";
}

const char* to_string(repeat_t value) {
    switch (value) {
    case repeat_t::off: return "off";
    case repeat_t::all: return "all";
    case repeat_t::one: return "one";
    }
    return "off";
}

const char* to_string(hold_t value) {
    switch (value) {
    case hold_t::none: return "none";
    case hold_t::loading: return "loading";
    case hold_t::buffering: return "buffering";
    }
    return "none";
}

const char* to_string(member_state_t value) {
    switch (value) {
    case member_state_t::idle: return "idle";
    case member_state_t::loading: return "loading";
    case member_state_t::ready: return "ready";
    case member_state_t::playing: return "playing";
    case member_state_t::paused: return "paused";
    case member_state_t::buffering: return "buffering";
    case member_state_t::ended: return "ended";
    case member_state_t::error: return "error";
    }
    return "idle";
}

const char* to_string(background_kind_t value) {
    return value == background_kind_t::image ? "image" : "none";
}

const char* to_string(background_fit_t value) {
    switch (value) {
    case background_fit_t::cover: return "cover";
    case background_fit_t::contain: return "contain";
    case background_fit_t::stretch: return "stretch";
    }
    return "cover";
}

const char* to_string(room_playback_state_t value) {
    switch (value) {
    case room_playback_state_t::idle: return "idle";
    case room_playback_state_t::playing: return "playing";
    case room_playback_state_t::paused: return "paused";
    case room_playback_state_t::live: return "live";
    }
    return "idle";
}

const char* to_string(deferred_kind_t value) {
    return value == deferred_kind_t::playlist ? "playlist" : "video";
}

std::optional<background_fit_t> parse_background_fit(std::string_view text) {
    if (text == "cover") {
        return background_fit_t::cover;
    }
    if (text == "contain") {
        return background_fit_t::contain;
    }
    if (text == "stretch") {
        return background_fit_t::stretch;
    }
    return std::nullopt;
}

std::optional<room_playback_state_t> parse_room_playback_state(std::string_view text) {
    if (text == "idle") {
        return room_playback_state_t::idle;
    }
    if (text == "playing") {
        return room_playback_state_t::playing;
    }
    if (text == "paused") {
        return room_playback_state_t::paused;
    }
    if (text == "live") {
        return room_playback_state_t::live;
    }
    return std::nullopt;
}

std::optional<deferred_kind_t> parse_deferred_kind(std::string_view text) {
    if (text == "video") {
        return deferred_kind_t::video;
    }
    if (text == "playlist") {
        return deferred_kind_t::playlist;
    }
    return std::nullopt;
}

bool is_asset_id(std::string_view id) {
    return id.size() == limits::k_asset_id &&
           std::ranges::all_of(id, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::optional<visibility_t> parse_visibility(std::string_view text) {
    if (text == "public") {
        return visibility_t::public_room;
    }
    if (text == "private") {
        return visibility_t::private_room;
    }
    return std::nullopt;
}

std::optional<repeat_t> parse_repeat(std::string_view text) {
    if (text == "off") {
        return repeat_t::off;
    }
    if (text == "all") {
        return repeat_t::all;
    }
    if (text == "one") {
        return repeat_t::one;
    }
    return std::nullopt;
}

std::optional<buffering_policy_t> parse_buffering_policy(std::string_view text) {
    if (text == "pause_all") {
        return buffering_policy_t::pause_all;
    }
    if (text == "continue") {
        return buffering_policy_t::continue_playback;
    }
    return std::nullopt;
}

std::optional<role_t> parse_role(std::string_view text) {
    if (text == "owner") {
        return role_t::owner;
    }
    if (text == "member") {
        return role_t::member;
    }
    return std::nullopt;
}

std::optional<hold_t> parse_hold(std::string_view text) {
    if (text == "none") {
        return hold_t::none;
    }
    if (text == "loading") {
        return hold_t::loading;
    }
    if (text == "buffering") {
        return hold_t::buffering;
    }
    return std::nullopt;
}

std::optional<member_state_t> parse_member_state(std::string_view text) {
    static constexpr std::pair<std::string_view, member_state_t> k_states[] = {
        {"idle", member_state_t::idle},       {"loading", member_state_t::loading},
        {"ready", member_state_t::ready},     {"playing", member_state_t::playing},
        {"paused", member_state_t::paused},   {"buffering", member_state_t::buffering},
        {"ended", member_state_t::ended},     {"error", member_state_t::error},
    };
    for (const auto& [name, state] : k_states) {
        if (name == text) {
            return state;
        }
    }
    return std::nullopt;
}

std::optional<std::string> normalize_web_url(std::string_view raw) {
    const std::string_view trimmed = str::trim(raw);
    if (trimmed.empty() || trimmed.size() > limits::k_max_web_url || !str::is_valid_utf8(trimmed)) {
        return std::nullopt;
    }
    for (const unsigned char c : trimmed) {
        if (c <= 0x20 || c == 0x7F || c == '?' || c == '#' || c == '@') {
            return std::nullopt;
        }
    }
    const auto url = str::parse_url(trimmed);
    if (!url || !url->m_user.empty() || !url->m_password.empty() || url->m_host.empty() || url->m_target != "/") {
        return std::nullopt;
    }
    const std::string host = str::to_lower(url->m_host);
    const bool is_loopback = host == "localhost" || host == "127.0.0.1" || host == "::1";
    if (url->m_scheme != "https" && !(url->m_scheme == "http" && is_loopback)) {
        return std::nullopt;
    }
    const uint16_t default_port = url->m_scheme == "https" ? 443 : 80;
    const bool ipv6 = host.find(':') != std::string::npos;
    std::string out = std::format("{}://{}{}{}", url->m_scheme, ipv6 ? "[" : "", host, ipv6 ? "]" : "");
    if (url->m_port != 0 && url->m_port != default_port) {
        out += std::format(":{}", url->m_port);
    }
    return out;
}

} // namespace ph::protocol
