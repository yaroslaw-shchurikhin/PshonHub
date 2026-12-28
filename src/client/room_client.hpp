#pragma once

#include "client/transport.hpp"
#include "core/media_item.hpp"
#include "protocol/codec.hpp"
#include "protocol/types.hpp"
#include "sync/clock_sync.hpp"

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::client {

enum class connection_state_t { offline, connecting, connected, reconnecting };

const char* to_string(connection_state_t state);

struct create_room_options_t {
    std::string m_name;
    protocol::visibility_t m_visibility = protocol::visibility_t::private_room;
    std::string m_password;
    protocol::buffering_policy_t m_buffering = protocol::buffering_policy_t::pause_all;
    bool m_everyone_controls = true;
    bool m_persistent = false;
};

struct join_target_t {
    std::string m_server; // пусто — текущий сервер
    std::string m_room;
};

// Разбор ссылки-приглашения: pshonhub://join?server=...&room=..., ws(s)://host/ws?room=..., или id.
std::optional<join_target_t> parse_join_target(std::string_view text);
std::string make_invite_link(std::string_view server, std::string_view room);
std::string make_web_invite_link(std::string_view web_url, std::string_view room);
std::string make_companion_link(std::string_view server, std::string_view code);

struct companion_code_t {
    std::string m_code;
    int64_t m_expires_us = 0;
};

// Клиент протокола комнат. Однопоточный (GUI-поток). Держит зеркало состояния комнаты,
// оценку часов сервера и автоматически переподключается с восстановлением членства.
class room_client_t {
public:
    struct callbacks_t {
        std::function<void(std::string code, std::string message)> m_on_error;
        std::function<void()> m_on_changed;                 // любое изменение состояния
        std::function<void()> m_on_connected;               // получен welcome (первый вход и переподключение)
        std::function<void()> m_on_joined;
        std::function<void(std::string reason)> m_on_left;
        std::function<void(std::vector<protocol::room_summary_t>)> m_on_room_list;
        std::function<void(const std::string& server, const std::string& room, const std::string& member_id,
                           const std::string& token)>
            m_on_membership; // для сохранения в недавних комнатах
        // Сообщения трансляций для владельца соединений (stream_started, stream_session,
        // stream_viewer, stream_signal, stream_ended). Список трансляций — streams().
        std::function<void(const std::string& type, const protocol::json_t& message)> m_on_stream;
        std::function<bool(int64_t seq, const std::string& code, const std::string& message)> m_on_stream_error;
    };

    using transport_factory_t = std::function<std::unique_ptr<transport_t>(transport_t::callbacks_t)>;

    explicit room_client_t(callbacks_t callbacks);
    ~room_client_t();

    // Подключение. Фабрика создаёт транспорт заново при каждом переподключении.
    void connect(std::string server_label, transport_factory_t factory, std::string display_name);
    void disconnect();
    // Переподключиться сразу, не дожидаясь паузы между попытками. Членство в комнате
    // сохраняется и восстанавливается после подключения.
    void reconnect_now();
    void tick(int64_t now_us);

    void list_rooms();
    void create_room(const create_room_options_t& options);
    void join_room(const std::string& room, const std::string& password);
    void resume_room(const std::string& room, const std::string& member_id, const std::string& token);
    void leave_room();
    void set_name(const std::string& name);

    // Команды воспроизведения относятся к текущему элементу (сервер отбросит устаревшие).
    void play(std::optional<double> position);
    void pause(double position);
    void seek(double position);
    // «К эфиру» для всей комнаты: отмотанный эфир снова идёт с живого края (расширение live_seek).
    void seek_live_edge();
    void set_rate(double rate);
    void item_ended(const std::string& item_id);
    void send_status(const protocol::member_status_t& status);

    bool queue_add(const std::vector<media_item_t>& items, std::string_view mode);
    void queue_remove(const std::string& item_id);
    void queue_move(const std::string& item_id, size_t index, std::optional<std::string_view> group_id = {});
    void defer_queue_edit(std::string item_id, std::optional<size_t> destination = {});
    int64_t next_queue_edit_ms() const { return m_pending_edits.empty() ? 0 : m_next_edit_ms; }
    void queue_play(const std::string& item_id, bool from_start = false);
    void queue_next();
    void queue_clear();
    // Сведения о своём элементе, добавленном до их получения (по source + locator).
    void queue_update(const media_item_t& item);
    void queue_shuffle();
    void set_repeat(protocol::repeat_t mode);
    // Совместимое расширение протокола, которое назвал сервер в welcome ("queue_update", ...).
    bool server_supports(std::string_view feature) const;
    // Перезагрузить текущий элемент у всех участников (расширение "reload"; право управления).
    void reload_all();

    // Постоянный список стримеров комнаты (расширение "streamers").
    const std::vector<protocol::streamer_t>& streamers() const { return m_room.m_streamers; }
    void streamer_add(const protocol::streamer_t& streamer);
    void streamer_remove(const std::string& id);

    // Отложенные видео и плейлисты («На потом», расширение "deferred").
    const protocol::deferred_list_t& deferred() const { return m_room.m_deferred; }
    bool deferred_add(const std::vector<media_item_t>& items, std::string_view group_id = {},
                      std::string_view title = {}, double position = 0.0, uint32_t total_items = 0,
                      bool merge = false);
    void queue_defer_item(const std::string& item_id, bool keep_position = true);
    void queue_defer_items(const std::vector<std::string>& item_ids, std::string_view group_id = {},
                           std::string_view group_title = {});
    void deferred_take(const std::string& entry_id, std::string_view sub_item_id = {},
                       std::string_view mode = "end", bool from_start = false);
    void deferred_remove(const std::string& entry_id, std::string_view sub_item_id = {});
    void deferred_move(const std::string& entry_id, size_t index);
    void deferred_set_position(const std::string& entry_id, double position);
    void deferred_clear();

    // Прогресс недосмотренных видео комнаты (расширение "watch_progress").
    const std::vector<protocol::watch_progress_t>& progress() const { return m_room.m_progress; }
    const protocol::watch_progress_t* progress_for(std::string_view source, std::string_view locator) const;
    void progress_forget(std::string_view source, std::string_view locator);

    // Последний запрос перезагрузки от сервера: номер растёт с каждым запросом, контроллер
    // воспроизведения сравнивает его с обработанным.
    struct reload_request_t {
        uint64_t m_serial = 0;
        std::string m_item_id;
        std::string m_by; // id участника, который нажал «Перезагрузить у всех»
    };
    const reload_request_t& reload_request() const { return m_reload; }

    // Прямые трансляции (расширение "live"). fields — name, w, h, fps, codec, video, audio, hdr.
    int64_t stream_start(const protocol::json_t& fields);
    void stream_update(const std::string& stream_id, const protocol::json_t& fields);
    void stream_stop(const std::string& stream_id);
    int64_t stream_watch(const std::string& stream_id, const protocol::json_t& decode, bool audio_only);
    void stream_unwatch(const std::string& stream_id);
    void stream_signal(const std::string& stream_id, const std::string& to, const protocol::json_t& data);
    const std::vector<protocol::stream_info_t>& streams() const { return m_streams; }
    const protocol::stream_info_t* stream(const std::string& id) const;
    bool can_stream() const;

    void update_settings(const protocol::json_t& changes);
    void set_permissions(const std::string& member_id, const protocol::permissions_t& perms);
    void transfer_owner(const std::string& member_id);
    void kick(const std::string& member_id);
    // Стать владельцем по ключу владельца комнаты (например, с другого компьютера).
    void claim_owner(const std::string& key);
    void request_companion_code();
    const companion_code_t& companion_code() const { return m_companion_code; }

    connection_state_t state() const { return m_state; }
    bool in_room() const { return m_in_room; }
    bool is_local() const { return m_transport && m_transport->is_local(); }
    const std::string& server_label() const { return m_server_label; }
    const std::string& web_url() const { return m_web_url; }
    const std::string& last_error() const { return m_last_close_reason; }
    const protocol::room_snapshot_t& room() const { return m_room; }
    const std::string& member_id() const { return m_member_id; }
    // Токен членства — для авторизации HTTP-запросов к серверу (загрузка фона).
    const std::string& member_token() const { return m_token; }
    const protocol::member_t* me() const;
    const protocol::member_t* member(const std::string& id) const;
    const protocol::member_status_t* status_of(const std::string& id) const;
    const media_item_t* current_item() const;
    bool can_control() const;
    bool can_edit_queue() const;
    bool is_owner() const;

    const sync::clock_sync_t& clock() const { return m_clock; }
    bool clock_synced() const { return m_clock.synced(); }
    int64_t server_now_ms() const;
    int64_t reconnect_in_ms(int64_t now_us) const;

    // Обработка входящего сообщения (открыто для тестов).
    void handle_message(const std::string& text);

private:
    std::vector<std::string> m_server_features;
    std::string m_web_url;
    companion_code_t m_companion_code;
    void open_transport();
    void on_open();
    void on_close(const std::string& reason);
    void send(protocol::json_t message);
    int64_t next_seq() { return ++m_seq; }
    void changed();
    void send_ping(int64_t now_us);
    void apply_snapshot(const protocol::room_snapshot_t& snapshot);
    void reset_room();

    struct queue_edit_t {
        std::string m_item_id;
        std::optional<size_t> m_destination; // без позиции — удаление
    };
    std::deque<queue_edit_t> m_pending_edits;
    int64_t m_next_edit_ms = 0;

    callbacks_t m_callbacks;
    transport_factory_t m_factory;
    std::unique_ptr<transport_t> m_transport;
    std::string m_server_label;
    std::string m_display_name;
    connection_state_t m_state = connection_state_t::offline;
    bool m_welcomed = false;
    bool m_want_connected = false;
    int m_reconnect_attempt = 0;
    int64_t m_reconnect_at_us = 0;
    int64_t m_seq = 0;

    sync::clock_sync_t m_clock;
    int64_t m_next_ping_us = 0;
    int m_burst_pings = 0;

    bool m_in_room = false;
    std::string m_member_id;
    std::string m_token;
    protocol::room_snapshot_t m_room;
    std::optional<protocol::json_t> m_pending_room_request; // выполнить после welcome
    bool m_pending_list_rooms = false;                      // запросить список комнат после welcome
    reload_request_t m_reload;
    std::vector<protocol::stream_info_t> m_streams;
    std::string m_last_close_reason;
};

} // namespace ph::client
