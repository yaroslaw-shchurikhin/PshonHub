#pragma once

#include "protocol/codec.hpp"
#include "protocol/types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ph::room {

using session_id_t = uint64_t;

// Сохраняемое состояние постоянной комнаты: настройки (фон, повтор, политика и т. д.), хеш пароля,
// очередь и позиция текущего элемента. Ключ владельца хранится отдельно (owner_key_listener_t).
struct persistent_state_t {
    protocol::room_settings_t m_settings;
    std::string m_password_hash;
    // Название из --room на момент сохранения: если администратор его сменил, побеждает --room,
    // иначе — название, заданное владельцем.
    std::string m_configured_name;
    // Очередь без added_by: после перезапуска участники получают новые id, и чужие элементы
    // не должны стать «своими» для нового участника с тем же id.
    protocol::queue_t m_queue;
    std::string m_current_item; // пусто — ничего не выбрано
    double m_position = 0;      // позиция текущего элемента на момент сохранения, с
    double m_rate = 1.0;
    std::vector<protocol::streamer_t> m_streamers;
    protocol::deferred_list_t m_deferred;
    std::vector<protocol::watch_progress_t> m_progress;
    bool m_has_progress = false; // true, если состояние сохранено сервером с поддержкой watch_progress
    bool m_dynamic = false;      // создана клиентом, а не через --room
    bool operator==(const persistent_state_t&) const = default;
};

protocol::json_t to_json(const persistent_state_t& state);
// Файл состояния — недоверенные данные: всё проверяется так же, как сообщения протокола.
std::optional<persistent_state_t> parse_persistent_state(const protocol::json_t& value);

struct companion_record_t {
    std::string m_member_id;
    std::string m_name;
    protocol::permissions_t m_perms;
    std::string m_token_hash;
    int64_t m_expires_ms = 0;
    bool operator==(const companion_record_t&) const = default;
};

protocol::json_t to_json(const companion_record_t& record);
std::optional<companion_record_t> parse_companion_record(const protocol::json_t& value);

// Постоянная комната: создаётся при старте сервера, не удаляется, когда пустеет, и сохраняет
// идентификатор (а значит, и ссылку-приглашение), ключ владельца и настройки между перезапусками.
// Владельцем становится первый вошедший участник.
struct persistent_room_t {
    std::string m_id;   // [a-z0-9]{1,64}
    std::string m_name;
    std::string m_owner_key_hash; // сохранённый хеш ключа владельца (пусто — не задан)
    std::optional<persistent_state_t> m_saved_state;
    std::vector<companion_record_t> m_companions;
    bool m_dynamic = false; // загружена с диска, а не задана через --room
};

// Вызывается при смене ключа владельца постоянной комнаты, чтобы транспорт сохранил хеш на диск.
using owner_key_listener_t = std::function<void(const std::string& room_id, const std::string& key_hash)>;
// Вызывается при смене настроек, очереди или воспроизведения постоянной комнаты, чтобы транспорт
// сохранил состояние на диск. Настройки сохраняются сразу, очередь и позиция — не чаще раза в
// k_state_save_debounce_ms и раз в k_state_save_playing_ms во время воспроизведения.
using state_listener_t = std::function<void(const std::string& room_id, const persistent_state_t& state)>;
using companion_listener_t =
    std::function<void(const std::string& room_id, const std::vector<companion_record_t>& companions)>;

struct service_config_t {
    std::vector<persistent_room_t> m_persistent_rooms;
    size_t m_max_rooms = 1000;
    size_t m_max_persistent_rooms = 100;
    size_t m_max_sessions = 5000;
    size_t m_max_members_per_room = 50;
    size_t m_max_sessions_per_ip = 20;
    size_t m_room_creations_per_ip_per_minute = 6;
    double m_message_rate = 20.0;  // сообщений в секунду (token bucket)
    double m_message_burst = 60.0;
    int64_t m_max_violations = 200; // после этого сессия закрывается
    int64_t m_hello_timeout_ms = 10'000;
    int64_t m_resume_grace_ms = 120'000;
    int64_t m_empty_room_ttl_ms = 10 * 60'000;
    int64_t m_loading_hold_timeout_ms = 15'000;
    int64_t m_buffering_hold_timeout_ms = 20'000;
    int64_t m_start_lead_ms = 400;  // запланированный старт с упреждением, чтобы все начали одновременно
    int64_t m_status_broadcast_interval_ms = 2000;
    int64_t m_state_save_debounce_ms = 2000;    // очередь/воспроизведение постоянной комнаты изменились
    int64_t m_state_save_playing_ms = 30'000;   // позиция идёт — сохраняем и без изменений
    double m_ended_tolerance = 5.0; // сек: отчёт о конце принимается, если ожидаемая позиция близка к концу
    int64_t m_pairing_code_ttl_ms = 5 * 60'000;
    int64_t m_companion_idle_ttl_ms = 30LL * 24 * 3600 * 1000;
    size_t m_max_companions_per_room = 20;
    size_t m_pairing_attempts_per_ip_per_minute = 10;
    // Прямые трансляции (расширение live): сервер ведёт список, проверяет права и пересылает
    // сигнализацию; изображение и звук идут напрямую между участниками.
    size_t m_max_streams_per_room = 8;
    size_t m_max_streams_per_member = 2;
    size_t m_max_viewers_per_stream = 16;
    uint16_t m_stun_port = 0; // встроенный STUN-ответчик сервера (UDP); 0 — нет
    std::vector<std::string> m_turn_urls; // turn:host:port?transport=udp
    std::string m_turn_secret;            // общий секрет TURN REST API (coturn static-auth-secret)
    int64_t m_turn_ttl_s = 6 * 3600;
    std::function<int64_t()> m_unix_seconds; // время для срока действия учётных данных TURN
    std::string m_web_url;                   // канонический origin веб-клиента (опционально)
};

// Внедряемые зависимости, чтобы логику можно было тестировать детерминированно.
struct crypto_t {
    std::function<std::string(size_t bytes)> m_random_hex;
    std::function<std::string(std::string_view password)> m_hash_password;
    std::function<bool(std::string_view password, std::string_view stored_hash)> m_verify_password;
    std::function<bool(std::string_view a, std::string_view b)> m_constant_time_equal;
    std::function<std::string(std::string_view token)> m_hash_token;
    // HMAC-SHA1 в base64 — пароль TURN REST API; пусто — TURN без учётных данных не выдаётся.
    std::function<std::string(std::string_view key, std::string_view data)> m_hmac_sha1_base64;
};

crypto_t make_openssl_crypto();

// Разбор "<id>:<название>" для --room; nullopt — некорректная запись.
std::optional<persistent_room_t> parse_persistent_room(std::string_view text);

// Метаданные загруженного на сервер ресурса (изображения фона).
struct asset_meta_t {
    uint32_t m_width = 0;
    uint32_t m_height = 0;
};
using asset_lookup_t = std::function<std::optional<asset_meta_t>(std::string_view id)>;

enum class auth_result_t { ok, unknown_member, forbidden };

struct outbound_t {
    session_id_t m_session = 0;
    std::string m_text;
};

// Однопоточная логика сервера комнат. Транспорт вызывает connect/message/disconnect/tick
// и забирает исходящие сообщения и список сессий, которые нужно закрыть.
class service_t {
public:
    service_t(service_config_t config, crypto_t crypto);
    ~service_t();

    service_t(const service_t&) = delete;
    service_t& operator=(const service_t&) = delete;

    // Возвращает false, если соединение следует сразу отклонить (лимиты).
    bool connect(session_id_t session, std::string remote_ip, int64_t now_us);
    void message(session_id_t session, std::string_view text, int64_t now_us);
    void disconnect(session_id_t session, int64_t now_us);
    void tick(int64_t now_us);

    std::vector<outbound_t> take_outbound();
    std::vector<session_id_t> take_closures();
    // Сохранить состояние всех постоянных комнат сейчас (при остановке сервера).
    void flush_state(int64_t now_us);

    // Хранилище ресурсов внедряется: на сервере — файлы на диске, в локальном режиме — кэш клиента.
    // Восстановленный фон постоянной комнаты, файла которого больше нет, сбрасывается здесь же.
    void set_asset_lookup(asset_lookup_t lookup);
    void set_owner_key_listener(owner_key_listener_t listener);
    void set_state_listener(state_listener_t listener);
    void set_companion_listener(companion_listener_t listener);
    // Может ли участник управлять ресурсами комнаты (загружать фон) — только владелец.
    auth_result_t authorize_owner(std::string_view room, std::string_view member_id, std::string_view token) const;
    // Ресурсы, на которые ссылаются существующие комнаты (для удаления неиспользуемых файлов).
    std::set<std::string> referenced_assets() const;

    size_t room_count() const;
    size_t session_count() const;

private:
    struct impl_t;
    std::unique_ptr<impl_t> m_impl;
};

} // namespace ph::room
