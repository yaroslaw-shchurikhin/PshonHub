#pragma once

#include "client/asset_service.hpp"
#include "client/broadcast_layout.hpp"
#include "client/broadcast_watches.hpp"
#include "client/chat_service.hpp"
#if PH_HAVE_LIVE
#include "client/live_service.hpp"
#endif
#include "client/media_service.hpp"
#include "client/playback_controller.hpp"
#include "client/room_activity.hpp"
#include "client/room_client.hpp"
#include "client/stream_actions.hpp"
#include "client/streamer_service.hpp"
#include "client/watch_history.hpp"
#include "config/settings.hpp"
#include "core/cancel.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "net/http_bridge.hpp"
#include "net/http_client.hpp"
#include "net/net_thread.hpp"
#include "platform/platform.hpp"
#include "player/mpv_player.hpp"
#include "tools/dependencies.hpp"
#include "ui/backdrop.hpp"
#include "ui/sound_player.hpp"
#include "ui/thumbnails.hpp"

#include <pshon/updater/manager.hpp>

#include <atomic>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ph::ui {

enum class toast_level_t { info, success, warning, error, live };

enum class toast_action_kind_t {
    none,
    watch_stream,      // перейти в «Эфиры» и открыть эфир на сцене
    detach_stream,     // открыть эфир в отдельном окне, не меняя вкладку
    open_streams_list, // перейти в «Эфиры» и открыть панель «Все эфиры»
    go_to_watch,       // перейти в «Смотреть вместе»
    add_shared_tile,   // добавить плитку «Общее видео» на сцену «Эфиров»
    undo_deferred,     // отменить последнее действие над «На потом»
    open_deferred,     // открыть полку «На потом» во вкладке «Очередь»
    restart_current,   // перемотать текущее видео на 0:00 (из тоста «Продолжено с ...»)
};

struct toast_action_t {
    std::string m_label;
    toast_action_kind_t m_kind = toast_action_kind_t::none;
    std::string m_target; // id эфира для действий над эфиром
    bool m_primary = false;
};

struct toast_t {
    uint64_t m_id = 0;
    std::string m_text;
    std::string m_subtitle;
    std::string m_compact_text; // одна строка для полноэкранного режима
    std::string m_dedup_key;    // если задан — заменяет предыдущий тост с тем же ключом
    toast_level_t m_level = toast_level_t::info;
    bool m_activity = false;    // событийное уведомление (учитывает настройки)
    std::vector<toast_action_t> m_actions;
    int64_t m_duration_ms = 4500;
    int64_t m_remaining_ms = 4500;
    bool m_hovered = false;
};

struct search_state_t {
    std::string m_source = "youtube";
    std::string m_query;
    std::string m_last_query;
    std::vector<media_item_t> m_results;
    bool m_busy = false;
    std::string m_error;
    std::shared_ptr<cancel_source_t> m_cancel;
};

// Загрузка изображения фона (до применения к комнате — черновик в окне настроек).
struct background_upload_t {
    bool m_busy = false;
    std::string m_error;
    std::optional<client::asset_ref_t> m_result; // забирается интерфейсом
    std::string m_origin;
    std::shared_ptr<cancel_source_t> m_cancel;
};

struct deps_state_t {
    tools::tool_status_t m_ytdlp;
    tools::tool_status_t m_js;
    bool m_checking = false;
    bool m_installing = false;
    bool m_checked = false;
    std::string m_message;
};

// Приложение без отрисовки: сервисы, их связи и действия пользователя.
// Все методы — в GUI-потоке.
class app_t {
public:
    struct paths_t {
        std::filesystem::path m_data;
        std::filesystem::path m_resources;
        std::filesystem::path m_settings_file;
    };

    app_t(paths_t paths, std::function<void()> wakeup, bool null_audio = false);
    ~app_t();

    void prepare_shutdown();
    void tick(int64_t now_us);
    int64_t next_wakeup_ms(int64_t now_us) const;

    // Сервисы
    config::settings_t& settings() { return m_settings; }
    void save_settings();
    task_queue_t& queue() { return m_queue; }
    client::room_client_t& room() { return *m_room; }
    client::playback_controller_t& playback() { return *m_playback; }
    player::mpv_player_t& player() { return *m_player; }
    client::media_service_t& media() { return *m_media; }
    client::chat_service_t& chat() { return *m_chat; }
    const client::chat_service_t& chat() const { return *m_chat; }
    client::streamer_service_t& streamers() { return *m_streamers; }
    const client::streamer_service_t& streamers() const { return *m_streamers; }
    const media::streamer_registry_t& streamer_registry() const { return m_streamer_registry; }
    void set_streamers_view_active(bool active) { m_streamers_active = active; }
    void set_window_visible(bool visible) { m_window_visible = visible; }
    bool add_room_streamer(std::string_view input, std::string& error_out);
    void remove_room_streamer(const std::string& id);
    void queue_streamer(const protocol::streamer_t& streamer, bool play_now);
#if PH_HAVE_LIVE
    client::live_service_t* live() { return m_live.get(); }
#endif
    // Действие над эфиром участника по его id — единственная точка входа раздела «Эфиры».
    // Проверяет права и возможности сервера (client::stream_action_state) и выполняет действие;
    // false — действие сейчас недоступно, ничего не отправлено.
    bool run_stream_action(client::stream_action_t action, const std::string& stream_id);
    client::stream_action_state_t stream_action_state(client::stream_action_t action, const std::string& stream_id) const;
    // Эфиры, открытые у себя (до двух, у каждого свой плеер).
    client::broadcast_watches_t& broadcasts() { return *m_broadcasts; }
    const client::broadcast_watches_t& broadcasts() const { return *m_broadcasts; }
    bool watching_broadcasts() const { return !m_broadcasts->empty(); }
    // Раскладка раздела «Эфиры» у себя: плитки эфиров и общего видео по их id (tile_id_t), режим,
    // главная плитка. Меняет только место плиток и звук общего видео у себя; сеанс воспроизведения
    // комнаты, её шкала и раскладки других участников от неё не зависят.
    client::broadcast_layout_t& broadcast_layout() { return m_layout; }
    const client::broadcast_layout_t& broadcast_layout() const { return m_layout; }
    // Режим раскладки «Эфиров» у себя (сетка, главный кадр, свободно); сохраняется в настройках.
    void set_broadcast_layout_mode(client::broadcast_layout_mode_t mode);
    // Записать режим и свободные места плиток (по слотам) в настройки: после перетаскивания,
    // изменения размера, подъёма плитки и смены режима. Просмотры и комната не затрагиваются.
    void save_broadcast_layout();
    // Плитка общего видео: тот же плеер комнаты (playback_controller_t), а не второй. Добавление и
    // удаление — только у себя: элемент не перезагружается, команды комнате не уходят.
    void add_shared_tile();
    void remove_shared_tile();
    void set_shared_tile_muted(bool muted);
    // Плитка локального предпросмотра своего эфира: включается и скрывается по кнопке, не влияет на
    // саму трансляцию и фон комнаты.
    void add_own_stream_tile();
    void remove_own_stream_tile();
    // Окно PiP открыто: пока оно открыто, плеер комнаты не уходит в фон и продолжает отдавать кадры.
    void set_pip_open(bool open);
    // Комната «в фоне»: в раскладке «Эфиров» есть плитка эфира, а плитки общего видео нет (эфиры только
    // в отдельных окнах комнату в фон не уводят). Плеер комнаты держит элемент
    // на её шкале без видео и звука, участник для комнаты «отошёл» (playback_controller_t::set_background).
    bool room_in_background() const { return m_playback->background(); }
    // Звук плеера комнаты выключен у себя: общий звук или звук плитки общего видео.
    bool room_muted() const { return m_settings.m_muted || m_layout.shared_muted(); }
    // Закрыть все эфиры у себя и вернуться к воспроизведению комнаты (её текущему элементу и позиции).
    void return_to_room();
    // Отдельные окна эфиров. Меняется только место показа: тот же просмотр, плеер и поток (подписка на
    // эфир не повторяется). Окна создаёт и закрывает оконный слой по broadcast_layout().m_detached.
    // detach — вынести плитку эфира в отдельное окно; return_broadcast — вернуть её в раскладку
    // комнаты на прежнее место; close_detached — окно закрыли: эфир у себя закрывается («Не смотреть»).
    bool detach_broadcast(uint64_t watch);
    bool return_broadcast(uint64_t watch);
    void close_detached(uint64_t watch);
    // Открыть чужой эфир сразу в отдельном окне (или вынести уже открытый), не меняя вкладку.
    bool open_stream_detached(const std::string& stream_id);
    thumbnail_cache_t& thumbnails() { return *m_thumbnails; }
    // Возвращает кадр-превью элемента (для серий с capability_t::lazy_thumbnail лениво подгружает кадр конкретной серии).
    const std::string& effective_thumbnail(const media_item_t& item);
    const paths_t& paths() const { return m_paths; }

    // Подключение и комнаты
    void connect_server(const std::string& url);
    void connect_local();
    void disconnect();
    void create_room(const client::create_room_options_t& options);
    void join(const std::string& target, const std::string& password);
    void resume_recent(const config::recent_room_t& recent);
    void auto_rejoin_last_room();
    void clear_rejoin_last_room();
    std::string invite_link() const;
    std::string web_invite_link() const;
    const std::vector<protocol::room_summary_t>& public_rooms() const { return m_public_rooms; }
    bool public_rooms_loaded() const { return m_public_rooms_loaded; }
    bool connecting_for_join() const { return m_pending_join.has_value(); }
    void set_room_switcher_open(bool open);
    void refresh_public_rooms();
    const std::string& join_error() const { return m_join_error; }
    void clear_join_error() { m_join_error.clear(); }

    // Очередь и поиск
    void add_input(const std::string& text, std::string_view mode);
    // Ссылка извне поля ввода (вставка из буфера обмена, перетаскивание на окно): добавляется
    // в конец очереди, если её распознаёт какой-либо источник. Иначе — false, без сообщений.
    bool add_external_link(std::string_view text);
    bool adding() const { return !m_pending_adds.empty(); }
    int64_t adding_elapsed_ms() const; // сколько ждёт самая старая операция добавления
    void cancel_adding();
    bool add_items(const std::vector<media_item_t>& items, std::string_view mode);
    void remove_queue_items(const std::vector<std::string>& ids);
    void move_queue_group(size_t src_begin, size_t src_end, size_t insert_before);

    // Полка «На потом» (общая для комнаты)
    void add_input_deferred(const std::string& text);
    bool defer_media_items(const std::vector<media_item_t>& items, std::string_view group_id = {},
                           std::string_view title = {});
    void defer_queue_item(const std::string& item_id);
    void defer_queue_group(size_t begin, size_t end, bool from_current);
    void take_deferred(const std::string& entry_id, std::string_view sub_item_id, std::string_view mode,
                       bool from_start = false);
    void remove_deferred(const std::string& entry_id, std::string_view sub_item_id = {});
    void move_deferred_top(const std::string& entry_id);
    void forget_deferred_position(const std::string& entry_id);
    void clear_deferred();
    void undo_deferred(uint64_t undo_id);

    // Прогресс недосмотренных видео комнаты
    std::string canonical_locator(const media_item_t& item) const;
    std::optional<protocol::watch_progress_t> watch_progress(const media_item_t& item) const;
    void forget_watch_progress(const media_item_t& item);
    void restart_current_item(std::string_view target_item_id);

    void run_search();
    search_state_t& search() { return m_search; }

    // История просмотров текущей комнаты (локальная, новые — первыми).
    const std::vector<client::history_entry_t>& history() const;
    std::vector<client::history_entry_t> search_history(std::string_view query) const;
    void forget_history_item(const media_item_t& item);
    void clear_history();

    // Воспроизведение (локально)
    void set_volume(double volume);
    void toggle_mute();

    // Сеть и прокси
    void apply_network_settings();
    std::optional<net::socks_proxy_t> proxy() const;
    bool bridge_running() const { return m_bridge != nullptr; }

    // Зависимости
    deps_state_t& deps() { return m_deps_state; }
    void check_dependencies();
    void install_ytdlp();
    void apply_dependency_settings();

    // Фон комнаты
    backdrop_t& backdrop() { return *m_backdrop; }
    background_upload_t& background_upload() { return m_bg_upload; }
    void upload_background_file(const std::filesystem::path& file);
    void upload_background_url(const std::string& url);
    void apply_background(const protocol::background_t& background);

    // Уведомления и индикация активности комнаты
    void notify(std::string text, toast_level_t level = toast_level_t::info);
    void notify_toast(toast_t toast);
    void dismiss_toast(uint64_t id);
    std::deque<toast_t>& toasts() { return m_toasts; }
    const client::room_activity_t& activity() const { return m_activity; }
    void set_activity_context(const client::room_activity_context_t& ctx);
    void note_local_watch_action();
    void apply_notification_volume();
    void preview_notification_sound(sound_effect_t effect = sound_effect_t::member_joined);

    std::string mpv_version() const;

    pshon::updater::update_manager_t& updater() { return *m_updater; }
    bool update_pending() const;
    bool update_install_on_exit() const { return m_update_install_on_exit; }
    void set_update_install_on_exit(bool install) { m_update_install_on_exit = install; }
    std::string install_update_now();
    void install_update_on_exit();
    void apply_update_settings() { m_next_update_run_ms = 0; }
    void sync_update_proxy();
    void set_automatic_updates(bool enabled) { m_automatic_updates = enabled; }
    bool exit_requested() const { return m_exit_requested; }

private:
    void watch_stream_here(const std::string& stream_id);
    void play_stream_for_all(const std::string& stream_id);
    void update_broadcasts(int64_t now_us);
    // Плеер комнаты следует за раскладкой и просмотрами: в фоне ли он, какие эфиры уступает плиткам,
    // выключен ли его звук. Вызывается после каждого изменения и на каждом шаге.
    void update_room_presence(int64_t now_us);
    void update_room_activity(int64_t now_ms);
    void restore_broadcast_layout();
    void apply_room_audio();
    void add_instantly(const std::string& input, media_item_t placeholder, std::string_view mode);
    void build_services(bool null_audio);
    void update_asset_endpoint();
    void on_room_error(const std::string& code, const std::string& message);
    media::source_context_t source_context(const media::source_t& source) const;
    std::string http_proxy_for(const media_item_t& item) const;
    media::playback_preferences_t preferences() const;
    void remember_room(const std::string& server, const std::string& room, const std::string& member_id,
                       const std::string& token);
    void build_updater();
    void on_update_event();
    void run_automatic_updates();
    bool update_installable() const;

    paths_t m_paths;
    std::function<void()> m_wakeup;
    config::settings_t m_settings;
    task_queue_t m_queue;
    worker_pool_t m_settings_writer{1};
    worker_pool_t m_pool{3};
    net::net_thread_t m_net;
    net::http_client_t m_http{m_net.io()};
    std::unique_ptr<net::http_socks_bridge_t> m_bridge;
    std::unique_ptr<tools::dependency_manager_t> m_deps;
    std::shared_ptr<tools::ytdlp_t> m_ytdlp;
    media::source_registry_t m_registry;
    media::chat_registry_t m_chats;
    std::unique_ptr<client::chat_service_t> m_chat;
    media::streamer_registry_t m_streamer_registry;
    std::unique_ptr<client::streamer_service_t> m_streamers;
    bool m_streamers_active = false;
    bool m_window_visible = true;
    std::unique_ptr<player::mpv_player_t> m_player;
    player::mpv_config_t m_mpv_config;
    std::unique_ptr<client::media_service_t> m_media;
    std::unique_ptr<client::room_client_t> m_room;
    std::unique_ptr<client::playback_controller_t> m_playback;
    std::unique_ptr<client::broadcast_watches_t> m_broadcasts;
    client::broadcast_layout_t m_layout;
    bool m_pip_open = false;
    std::optional<bool> m_room_muted_applied; // последнее значение, отправленное плееру комнаты
#if PH_HAVE_LIVE
    std::unique_ptr<client::live_service_t> m_live;
#endif
    std::unique_ptr<thumbnail_cache_t> m_thumbnails;
    std::unique_ptr<sound_player_t> m_sound;
    std::unique_ptr<client::asset_service_t> m_assets;
    std::unique_ptr<backdrop_t> m_backdrop;
    background_upload_t m_bg_upload;
    std::string m_asset_endpoint_key;
    bool m_was_owner = false;
    std::string m_active_room_id;
    bool m_room_switcher_open = false;
    int64_t m_next_rooms_refresh_ms = 0;
    std::string m_join_error;

    struct pending_join_t {
        std::string m_room;
        std::string m_password;
    };
    std::optional<pending_join_t> m_pending_join;
    std::vector<protocol::room_summary_t> m_public_rooms;
    bool m_public_rooms_loaded = false;
    search_state_t m_search;
    deps_state_t m_deps_state;
    std::deque<toast_t> m_toasts;
    uint64_t m_next_toast_id = 1;
    int64_t m_last_toast_tick_ms = 0;

    struct deferred_undo_t {
        enum class kind_t { remove_added, restore_to_queue, restore_to_deferred, restore_position, restore_order };
        uint64_t m_id = 0;
        kind_t m_kind = kind_t::remove_added;
        std::vector<protocol::deferred_entry_t> m_entries; // для restore_to_deferred / remove_added
        std::vector<media_item_t> m_items;                 // для restore_to_queue / поиска в очереди
        std::string m_entry_id;
        std::string m_group_id;
        std::string m_title;
        double m_position = 0.0;
        uint32_t m_total_items = 0;
        size_t m_index = 0;
        bool m_was_current = false;
    };
    std::deque<deferred_undo_t> m_deferred_undo;
    uint64_t m_next_deferred_undo_id = 1;
    uint64_t push_deferred_undo(deferred_undo_t undo);
    void notify_deferred_undo(std::string text, std::string subtitle, uint64_t undo_id);
    client::room_activity_t m_activity;
    client::room_activity_context_t m_activity_ctx;
    struct pending_add_t {
        uint64_t m_id = 0;
        std::shared_ptr<cancel_source_t> m_cancel;
        int64_t m_started_ms = 0;
    };
    std::vector<pending_add_t> m_pending_adds;
    // Уточнение сведений об уже добавленных элементах (см. add_instantly).
    struct background_add_t {
        uint64_t m_id = 0;
        std::shared_ptr<cancel_source_t> m_cancel;
    };
    std::vector<background_add_t> m_background_adds;
    client::watch_history_t m_history;
    std::string m_history_seen; // комната, элемент и заголовок, уже записанные в историю
    struct history_writer_t {
        std::mutex m_mutex;
        uint64_t m_written = 0;
    };
    std::shared_ptr<history_writer_t> m_history_writer = std::make_shared<history_writer_t>();
    uint64_t m_history_generation = 0;
    void record_history();
    void check_resumed_playback();
    void save_history();
    std::vector<media_item_t> normalize_items_for_server(std::vector<media_item_t> items) const;
    std::string m_resume_toast_room_id;
    std::string m_resume_toast_item_id;
    uint64_t m_next_add = 1;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    cancel_source_t m_shutdown_cancel;
    bool m_shutdown_prepared = false;
    // Ленивая подгрузка индивидуальных кадров серий для видимых строк очереди.
    struct lazy_thumb_entry_t {
        std::string m_url;
        bool m_pending = true;
    };
    std::map<std::string, lazy_thumb_entry_t> m_lazy_thumbs;
    std::deque<media_item_t> m_lazy_thumb_queue;
    std::vector<std::shared_ptr<cancel_source_t>> m_lazy_thumb_cancels;
    int m_lazy_thumbs_in_flight = 0;
    void pump_lazy_thumbnails();
    struct update_proxy_t {
        std::mutex m_mutex;
        std::optional<net::socks_proxy_t> m_proxy;
    };
    std::shared_ptr<update_proxy_t> m_update_proxy = std::make_shared<update_proxy_t>();
    std::shared_ptr<std::atomic<bool>> m_update_event_pending = std::make_shared<std::atomic<bool>>(false);
    std::unique_ptr<pshon::updater::update_manager_t> m_updater;
    bool m_update_install_on_exit = false;
    bool m_update_installer_started = false;
    bool m_automatic_updates = true;
    bool m_exit_requested = false;
    int64_t m_next_update_run_ms = 0;
    std::string m_update_toast_available;
    std::string m_update_toast_ready;
};

} // namespace ph::ui
