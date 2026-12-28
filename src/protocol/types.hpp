#pragma once

#include "core/media_item.hpp"
#include "core/timeline.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::protocol {

// Версия протокола. Мажорная несовместимость — отказ в hello.
inline constexpr int k_protocol_version = 1;
inline constexpr int k_min_protocol_version = 1;

namespace limits {
inline constexpr size_t k_max_message_bytes = 64 * 1024;
inline constexpr size_t k_max_name = 64;
inline constexpr size_t k_max_room_name = 80;
inline constexpr size_t k_max_password = 128;
inline constexpr size_t k_max_id = 64;
inline constexpr size_t k_max_source = 32;
inline constexpr size_t k_max_locator = 2048;
inline constexpr size_t k_max_title = 300;
inline constexpr size_t k_max_group_id = 512;
inline constexpr size_t k_max_thumbnail = 2048;
inline constexpr size_t k_max_items_per_add = 50;
inline constexpr size_t k_max_queue = 500;
// Полный снимок включает до 500 элементов с экранированием JSON (до 6 байт на символ)
// и состояние комнаты. Команды клиента по-прежнему ограничены 64 КиБ.
inline constexpr size_t k_max_server_message_bytes = 20 * 1024 * 1024;
inline constexpr size_t k_max_error_text = 200;
inline constexpr double k_max_duration = 7 * 24 * 3600.0;
inline constexpr double k_min_rate = 0.25;
inline constexpr double k_max_rate = 4.0;
inline constexpr double k_max_dim = 0.95;
inline constexpr size_t k_asset_id = 64;
inline constexpr size_t k_max_origin = 512;
inline constexpr size_t k_max_request_id = 64;
inline constexpr size_t k_max_pairing_code = 32;
inline constexpr size_t k_max_companion_token = 128;
inline constexpr size_t k_max_client = 32;       // «pshonhub/0.4.1» из hello
inline constexpr size_t k_max_status_error = 160; // текст ошибки участника в status
// Прямые трансляции (расширение live).
inline constexpr size_t k_max_stream_name = 80;
inline constexpr size_t k_max_stream_codec = 8;
inline constexpr size_t k_max_decoders = 8;
inline constexpr size_t k_max_signal_bytes = 16 * 1024; // SDP или пачка кандидатов ICE
inline constexpr int64_t k_max_stream_dim = 16384;
inline constexpr double k_max_stream_fps = 1000;
inline constexpr size_t k_max_summary_members = 16;
inline constexpr size_t k_max_summary_streams = 8;
inline constexpr size_t k_max_streamers = 100;
inline constexpr size_t k_max_channel = 256;
inline constexpr size_t k_max_streamer_name = 80;
// Отложенные видео и плейлисты («На потом», расширение deferred).
inline constexpr size_t k_max_deferred_entries = 100;
inline constexpr size_t k_max_deferred_items = 500;
inline constexpr size_t k_max_deferred_items_per_add = 50;
// Сохранённый прогресс недосмотренных видео комнаты (расширение watch_progress).
inline constexpr size_t k_max_watch_progress = 500;
inline constexpr size_t k_max_web_url = 256;
} // namespace limits

enum class visibility_t { public_room, private_room };
enum class buffering_policy_t { pause_all, continue_playback };
enum class role_t { owner, member };
// Повтор: всей очереди (после последнего — снова первый) или текущего элемента.
enum class repeat_t { off, all, one };

// Причина удержания воспроизведения сервером.
enum class hold_t { none, loading, buffering };

enum class member_state_t { idle, loading, ready, playing, paused, buffering, ended, error };

struct permissions_t {
    bool m_control = true; // пауза/воспроизведение/перемотка/скорость
    bool m_queue = true;   // изменение очереди
    bool m_stream = true;  // начинать прямые трансляции (расширение live)
    bool operator==(const permissions_t&) const = default;
};

struct member_t {
    std::string m_id;
    std::string m_name;
    role_t m_role = role_t::member;
    permissions_t m_perms;
    bool m_connected = true;
    bool m_companion = false;
    // Программа и версия из hello («pshonhub/0.4.1»); пусто — сервер старше и не сообщает.
    std::string m_client;
    bool operator==(const member_t&) const = default;
};

struct member_status_t {
    std::string m_member_id;
    member_state_t m_state = member_state_t::idle;
    std::string m_item_id;
    double m_position = 0;
    int64_t m_revision = 0; // ревизия воспроизведения, к которой относится состояние
    int32_t m_rtt_ms = 0;
    double m_drift = 0;     // отклонение от шкалы комнаты, с (диагностика)
    std::string m_error;    // почему не играет (при state = error), для списка участников
    // Участник смотрит трансляцию отдельно от комнаты: его готовность комнату не задерживает.
    bool m_away = false;
    bool operator==(const member_status_t&) const = default;
};

// Прямая трансляция участника (расширение live). Само изображение и звук идут напрямую между
// участниками; сервер знает только описание, список зрителей и пересылает сигнализацию.
struct stream_info_t {
    std::string m_id;
    std::string m_owner;     // id участника
    std::string m_name;
    int64_t m_width = 0;     // 0 — неизвестно
    int64_t m_height = 0;
    double m_fps = 0;
    std::string m_codec;     // h264 | hevc | av1 | пусто
    bool m_video = true;
    bool m_audio = false;
    bool m_hdr = false;
    std::vector<std::string> m_viewers;
    int64_t m_started = 0;   // время сервера, мс
    bool operator==(const stream_info_t&) const = default;
};

// Сервер ICE для соединения участник↔участник. Пустой host в urls ("stun::3478") клиент
// заменяет адресом сервера комнат, к которому подключён.
struct ice_server_info_t {
    std::string m_urls;
    std::string m_username;
    std::string m_credential;
    bool operator==(const ice_server_info_t&) const = default;
};

// Фон комнаты. Вид фона расширяем: новые варианты (анимация, видео, градиент) добавляются
// новыми значениями background_kind_t; клиенты, не знающие вида, показывают стандартный фон.
enum class background_kind_t { none, image };
enum class background_fit_t { cover, contain, stretch };

struct background_t {
    background_kind_t m_kind = background_kind_t::none;
    std::string m_asset;   // SHA-256 содержимого (64 hex), ресурс сервера /assets/<id>
    std::string m_origin;  // подпись: имя файла или исходный URL
    uint32_t m_width = 0;  // размеры изображения (заполняет сервер)
    uint32_t m_height = 0;
    double m_dim = 0.45;   // затемнение 0…0.95
    double m_blur = 0.0;   // размытие 0…1 (относительно размера экрана)
    background_fit_t m_fit = background_fit_t::cover;
    double m_pos_x = 0.5;  // точка привязки при обрезке, 0…1
    double m_pos_y = 0.5;
    bool operator==(const background_t&) const = default;
};

struct room_settings_t {
    std::string m_name;
    visibility_t m_visibility = visibility_t::private_room;
    bool m_has_password = false;
    buffering_policy_t m_buffering_policy = buffering_policy_t::pause_all;
    permissions_t m_default_perms;
    bool m_auto_advance = true;
    bool m_has_owner_key = false; // задан ли ключ владельца (сам ключ не передаётся)
    repeat_t m_repeat = repeat_t::off;
    // Пропускать рекламные вставки и т. п. (отрезки берут клиенты у источника, например SponsorBlock).
    bool m_skip_sponsors = false;
    background_t m_background;
    bool operator==(const room_settings_t&) const = default;
};

struct playback_t {
    timeline_t m_timeline;
    hold_t m_hold = hold_t::none;
    int64_t m_revision = 0;
    bool m_is_live = false;
    // Эфир отмотан назад (расширение live_seek): позиция шкалы — метка времени потока, и комната
    // синхронизирует её как у видео. false — «в эфире»: у каждого свой живой край (ADR 0031).
    bool m_shifted = false;
    bool operator==(const playback_t&) const = default;
};

struct queue_t {
    std::vector<media_item_t> m_items;
    int64_t m_revision = 0;
    bool operator==(const queue_t&) const = default;
};

enum class room_playback_state_t { idle, playing, paused, live };

struct room_stream_summary_t {
    std::string m_owner;
    std::string m_name;
    bool operator==(const room_stream_summary_t&) const = default;
};

struct room_summary_t {
    std::string m_id;
    std::string m_name;
    size_t m_members = 0;
    bool m_has_password = false;
    std::string m_now_playing;
    room_playback_state_t m_playback_state = room_playback_state_t::idle;
    size_t m_queue_size = 0;
    bool m_persistent = false;
    std::vector<std::string> m_member_names;
    std::vector<room_stream_summary_t> m_streams;
    bool operator==(const room_summary_t&) const = default;
};

struct streamer_t {
    std::string m_id;       // назначает сервер
    std::string m_platform; // идентификатор провайдера ("twitch", "youtube", "kick")
    std::string m_channel;  // канонический идентификатор канала (логин/@handle/channel/UC...)
    std::string m_locator;  // канонический URL канала
    std::string m_name;     // отображаемое имя
    bool operator==(const streamer_t&) const = default;
};

enum class deferred_kind_t { video, playlist };

// Запись полки «На потом»: одиночное видео или плейлист целиком.
struct deferred_entry_t {
    std::string m_id;        // назначает сервер ("d1", "d2", ...)
    deferred_kind_t m_kind = deferred_kind_t::video;
    std::string m_group_id;  // исходный group_id плейлиста; пусто для одиночного видео
    std::string m_title;
    std::string m_author;
    std::string m_thumbnail; // публичный URL миниатюры http(s)
    std::string m_added_by;  // отображаемое имя добавившего (переживает перезапуск)
    int64_t m_added_at = 0;  // unix-время добавления, с (0 — неизвестно)
    double m_position = 0.0; // сохранённая позиция «продолжить с», с (только для video)
    uint32_t m_total_items = 0;
    std::vector<media_item_t> m_items; // 1 элемент для video, >= 1 для playlist ("di1", ...)
    bool operator==(const deferred_entry_t&) const = default;
};

struct deferred_list_t {
    std::vector<deferred_entry_t> m_entries;
    int64_t m_revision = 0;
    bool operator==(const deferred_list_t&) const = default;
};

// Прогресс просмотра недосмотренного видео в комнате (расширение watch_progress).
struct watch_progress_t {
    std::string m_source;
    std::string m_locator;
    double m_position = 0.0;
    double m_duration = 0.0;
    int64_t m_updated_at = 0;
    bool operator==(const watch_progress_t&) const = default;
};

struct room_snapshot_t {
    std::string m_room_id;
    room_settings_t m_settings;
    std::vector<member_t> m_members;
    std::vector<member_status_t> m_statuses;
    queue_t m_queue;
    playback_t m_playback;
    std::vector<streamer_t> m_streamers;
    deferred_list_t m_deferred;
    std::vector<watch_progress_t> m_progress;
};

const char* to_string(visibility_t value);
const char* to_string(buffering_policy_t value);
const char* to_string(role_t value);
const char* to_string(repeat_t value);
const char* to_string(hold_t value);
const char* to_string(member_state_t value);
const char* to_string(background_kind_t value);
const char* to_string(background_fit_t value);
const char* to_string(room_playback_state_t value);
const char* to_string(deferred_kind_t value);
std::optional<background_fit_t> parse_background_fit(std::string_view text);
std::optional<room_playback_state_t> parse_room_playback_state(std::string_view text);
std::optional<deferred_kind_t> parse_deferred_kind(std::string_view text);

// Идентификатор ресурса — ровно 64 символа [0-9a-f] (SHA-256): исключает обход путей.
bool is_asset_id(std::string_view id);

std::optional<visibility_t> parse_visibility(std::string_view text);
std::optional<buffering_policy_t> parse_buffering_policy(std::string_view text);
std::optional<role_t> parse_role(std::string_view text);
std::optional<repeat_t> parse_repeat(std::string_view text);
std::optional<hold_t> parse_hold(std::string_view text);
std::optional<member_state_t> parse_member_state(std::string_view text);

// Коды ошибок протокола (строки стабильны и являются частью протокола).
namespace error_code {
inline constexpr std::string_view k_bad_message = "bad_message";
inline constexpr std::string_view k_unsupported_protocol = "unsupported_protocol";
inline constexpr std::string_view k_not_in_room = "not_in_room";
inline constexpr std::string_view k_room_not_found = "room_not_found";
inline constexpr std::string_view k_wrong_password = "wrong_password";
inline constexpr std::string_view k_room_full = "room_full";
inline constexpr std::string_view k_permission_denied = "permission_denied";
inline constexpr std::string_view k_stale = "stale";
inline constexpr std::string_view k_rate_limited = "rate_limited";
inline constexpr std::string_view k_limit = "limit";
inline constexpr std::string_view k_resume_failed = "resume_failed";
inline constexpr std::string_view k_server_full = "server_full";
inline constexpr std::string_view k_not_found = "not_found";
inline constexpr std::string_view k_unauthorized = "unauthorized";
inline constexpr std::string_view k_token_expired = "token_expired";
inline constexpr std::string_view k_duplicate = "duplicate";
} // namespace error_code

} // namespace ph::protocol
