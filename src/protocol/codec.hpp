#pragma once

#include "core/result.hpp"
#include "protocol/types.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace ph::protocol {

using json_t = nlohmann::json;

// Разбор входящего текста: проверка размера, корректности JSON и наличия поля type.
// Сервер использует строгий предел по умолчанию (64 КиБ), клиент для снимков большой очереди — выше.
result_t<json_t> parse_message(std::string_view text, size_t max_bytes = limits::k_max_message_bytes);
std::string serialize(const json_t& message);

// Строгое чтение полей из недоверенного JSON. Первая ошибка запоминается,
// последующие чтения возвращают значения по умолчанию.
class field_reader_t {
public:
    explicit field_reader_t(const json_t& object) : m_object(object) {}

    std::string string(std::string_view key, size_t max_bytes, bool required = true, std::string fallback = {});
    std::optional<std::string> optional_string(std::string_view key, size_t max_bytes);
    double number(std::string_view key, double min, double max, bool required = true, double fallback = 0);
    std::optional<double> optional_number(std::string_view key, double min, double max);
    int64_t integer(std::string_view key, int64_t min, int64_t max, bool required = true, int64_t fallback = 0);
    std::optional<int64_t> optional_integer(std::string_view key, int64_t min, int64_t max);
    bool boolean(std::string_view key, bool required = true, bool fallback = false);
    std::optional<bool> optional_boolean(std::string_view key);
    const json_t* array(std::string_view key, size_t max_items, bool required = true);
    const json_t* object(std::string_view key, bool required = true);

    bool ok() const noexcept { return m_error.empty(); }
    const std::string& error() const noexcept { return m_error; }
    void fail(std::string message);

private:
    const json_t* find(std::string_view key, bool required);

    const json_t& m_object;
    std::string m_error;
};

json_t to_json(const media_item_t& item);
json_t to_json(const permissions_t& perms);
json_t to_json(const member_t& member);
json_t to_json(const member_status_t& status);
json_t to_json(const background_t& background);
json_t to_json(const room_settings_t& settings);
json_t to_json(const timeline_t& timeline);
json_t to_json(const playback_t& playback);
json_t to_json(const queue_t& queue);
json_t to_json(const room_summary_t& summary);
json_t to_json(const room_snapshot_t& snapshot);
json_t to_json(const stream_info_t& stream);
json_t to_json(const ice_server_info_t& server);
json_t to_json(const streamer_t& streamer);
json_t to_json(const deferred_entry_t& entry);
json_t to_json(const deferred_list_t& list);
json_t to_json(const watch_progress_t& progress);

// Валидация media_item: строки с ограничениями длины и корректным UTF-8.
// Поля m_id и m_added_by при разборе от клиента игнорируются (назначает сервер).
result_t<media_item_t> parse_media_item(const json_t& value);
result_t<permissions_t> parse_permissions(const json_t& value);
result_t<member_t> parse_member(const json_t& value);
result_t<member_status_t> parse_member_status(const json_t& value);
result_t<background_t> parse_background(const json_t& value);
result_t<room_settings_t> parse_room_settings(const json_t& value);
result_t<timeline_t> parse_timeline(const json_t& value);
result_t<playback_t> parse_playback(const json_t& value);
result_t<queue_t> parse_queue(const json_t& value);
result_t<room_summary_t> parse_room_summary(const json_t& value);
result_t<room_snapshot_t> parse_room_snapshot(const json_t& value);
result_t<stream_info_t> parse_stream_info(const json_t& value);
result_t<ice_server_info_t> parse_ice_server(const json_t& value);
result_t<streamer_t> parse_streamer(const json_t& value);
result_t<deferred_entry_t> parse_deferred_entry(const json_t& value);
result_t<deferred_list_t> parse_deferred_list(const json_t& value);
result_t<watch_progress_t> parse_watch_progress(const json_t& value);
// Локатор элемента очереди «трансляция для всей комнаты»: source = "live", locator = "stream:<id>".
inline constexpr std::string_view k_live_source = "live";
std::string live_locator(std::string_view stream_id);
std::optional<std::string> parse_live_locator(std::string_view locator);

json_t make_message(std::string_view type);
json_t make_error_message(std::string_view code, std::string_view text, std::optional<int64_t> ref_seq = std::nullopt);

// Проверка и канонизация базового веб-адреса сервера (только origin: https://... или loopback http://...).
std::optional<std::string> normalize_web_url(std::string_view raw);

} // namespace ph::protocol
