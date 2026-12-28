#include <pshon/core/file.hpp>
#include "ui/app.hpp"

#include "app/sources_setup.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"
#include "platform/update_layout.hpp"
#include "sources/live/live_source.hpp"
#include "sources/local/local_source.hpp"
#include "sources/queue_groups.hpp"
#include "update/http_client.hpp"

#include <pshon/updater/process.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <iterator>
#include <random>

namespace ph::ui {

namespace {

constexpr std::string_view k_log = "app";
constexpr size_t k_max_recent = 8;
constexpr int64_t k_toast_ms = 4500;
constexpr int64_t k_action_toast_ms = 7000;
constexpr std::string_view k_update_log = "update";
constexpr int64_t k_update_run_interval_ms = 60 * 60 * 1000;
constexpr int64_t k_rooms_refresh_open_ms = 3000;
constexpr int64_t k_rooms_refresh_idle_ms = 15000;
constexpr uint64_t k_max_update_size = 1ull << 30;
#if PH_HAVE_LIVE
constexpr bool k_live_built = true;
#else
constexpr bool k_live_built = false;
#endif

std::string random_token() {
    std::random_device rd;
    std::string out;
    for (int i = 0; i < 4; ++i) {
        out += std::format("{:08x}", rd());
    }
    return out;
}

std::string error_text(const std::string& code, const std::string& message) {
    using namespace protocol::error_code;
    if (code == k_room_not_found) {
        return "Комната не найдена — возможно, она закрыта.";
    }
    if (code == k_wrong_password) {
        return message == "wrong owner key" ? "Неверный ключ владельца." : "Неверный пароль комнаты.";
    }
    if (code == k_not_found && message == "owner key is not set") {
        return "Владелец не задал ключ владельца для этой комнаты.";
    }
    if (code == k_room_full) {
        return "Комната заполнена.";
    }
    if (code == k_permission_denied) {
        return "Недостаточно прав для этого действия.";
    }
    if (code == k_rate_limited) {
        return "Слишком много запросов, подождите немного.";
    }
    if (code == k_unsupported_protocol) {
        return "Версия сервера несовместима с этим клиентом.";
    }
    if (code == k_server_full) {
        return "Сервер перегружен: достигнут лимит комнат.";
    }
    if (code == k_limit) {
        return "Достигнут лимит очереди.";
    }
    return message.empty() ? code : message;
}

std::string format_pos_short(double seconds) {
    const int64_t total = std::max<int64_t>(0, static_cast<int64_t>(seconds));
    const int64_t h = total / 3600;
    const int64_t m = (total % 3600) / 60;
    const int64_t s = total % 60;
    if (h > 0) {
        return std::format("{}:{:02}:{:02}", h, m, s);
    }
    return std::format("{}:{:02}", m, s);
}

bool is_resumable_position(double pos, double duration) {
    if (pos < 15.0) {
        return false;
    }
    if (duration > 0.0) {
        const double margin = std::clamp(duration * 0.05, 15.0, 120.0);
        if (pos >= duration - margin) {
            return false;
        }
    }
    return true;
}

} // namespace

app_t::app_t(paths_t paths, std::function<void()> wakeup, bool null_audio) : m_paths(std::move(paths)), m_wakeup(std::move(wakeup)) {
    m_queue.set_wakeup(m_wakeup);
    if (auto loaded = config::load(m_paths.m_settings_file)) {
        m_settings = std::move(*loaded);
    }
    if (m_settings.m_display_name.empty()) {
        m_settings.m_display_name = std::format("Зритель {}", std::random_device{}() % 1000);
    }
    restore_broadcast_layout();
    if (std::ifstream in(m_paths.m_data / "history.json", std::ios::binary); in) {
        const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        m_history = client::watch_history_t::from_json(protocol::json_t::parse(text, nullptr, false));
    }
    build_services(null_audio);
    build_updater();
}

void app_t::prepare_shutdown() {
    if (m_shutdown_prepared) {
        return;
    }
    m_shutdown_prepared = true;
    *m_alive = false;
    m_shutdown_cancel.cancel();
    if (m_updater) {
        m_updater->set_on_event({});
        m_updater->cancel();
    }
    if (m_search.m_cancel) {
        m_search.m_cancel->cancel();
    }
    if (m_bg_upload.m_cancel) {
        m_bg_upload.m_cancel->cancel();
    }
    for (const auto& pending : m_pending_adds) {
        if (pending.m_cancel) {
            pending.m_cancel->cancel();
        }
    }
    for (const auto& background : m_background_adds) {
        if (background.m_cancel) {
            background.m_cancel->cancel();
        }
    }
    for (const auto& c : m_lazy_thumb_cancels) {
        if (c) {
            c->cancel();
        }
    }
    m_lazy_thumb_queue.clear();
    if (m_backdrop) {
        m_backdrop->cancel();
    }
    if (m_thumbnails) {
        m_thumbnails->cancel();
    }
    if (m_chat) {
        m_chat->close();
    }
    if (m_streamers) {
        m_streamers->clear();
    }
    if (m_bridge) {
        m_bridge->stop();
    }
    if (m_room) {
        m_room->disconnect();
    }
    m_playback.reset();
#if PH_HAVE_LIVE
    if (m_live) {
        m_live->shutdown();
    }
#endif
    if (m_player) {
        m_player->stop();
    }
    if (m_broadcasts) {
        m_broadcasts->close_all();
    }
    if (m_sound) {
        m_sound->shutdown();
    }
}

app_t::~app_t() {
    prepare_shutdown();
    save_settings();
    m_sound.reset();
    log::debug(k_log, "shutdown: resetting chat");
    m_chat.reset();
    log::debug(k_log, "shutdown: resetting streamers");
    m_streamers.reset();
    log::debug(k_log, "shutdown: resetting updater");
    m_updater.reset();
    log::debug(k_log, "shutdown: resetting broadcasts");
    m_broadcasts.reset(); // отпускает потоки эфиров до остановки пула и live_service_t
    log::debug(k_log, "shutdown: resetting player");
    m_player.reset();
    log::debug(k_log, "shutdown: stopping worker pool");
    m_settings_writer.shutdown();
    m_pool.shutdown(); // задачи пула ссылаются на сервисы приложения
#if PH_HAVE_LIVE
    log::debug(k_log, "shutdown: resetting live service");
    m_live.reset();
#endif
    log::debug(k_log, "shutdown: resetting room");
    m_room.reset();
    log::debug(k_log, "shutdown: stopping bridge");
    if (m_bridge) {
        m_bridge->stop();
    }
    log::debug(k_log, "shutdown: app destroyed");
}

void app_t::build_services(bool null_audio) {
    m_sound = std::make_unique<sound_player_t>(m_paths.m_resources, null_audio);
    m_deps = std::make_unique<tools::dependency_manager_t>(m_paths.m_data / "tools", m_paths.m_resources / "tools");
    apply_dependency_settings();
    m_ytdlp = std::make_shared<tools::ytdlp_t>([this] { return m_deps->ytdlp_config(); });
    app::register_sources(m_registry, m_ytdlp, &m_http);
    app::register_chats(m_chats);
    app::register_streamers(m_streamer_registry);
    if (auto* local = dynamic_cast<sources::local_source_t*>(m_registry.find("local"))) {
        std::vector<std::filesystem::path> folders;
        for (const auto& f : m_settings.m_library_folders) {
            folders.push_back(utf8_to_path(f));
        }
        local->set_library_folders(std::move(folders));
    }

    m_mpv_config.m_hwdec = m_settings.m_hwdec;
    if (null_audio) {
        m_mpv_config.m_ao = "null";
    }
    m_player = std::make_unique<player::mpv_player_t>(m_mpv_config, m_wakeup);
    m_player->set_volume(m_settings.m_volume);
    m_player->set_muted(m_settings.m_muted);
    m_room_muted_applied = m_settings.m_muted;

    m_media = std::make_unique<client::media_service_t>(
        m_registry, m_pool, m_queue, [this](const media::source_t& source) { return source_context(source); });
    m_chat = std::make_unique<client::chat_service_t>(
        m_chats, m_queue, [this](const media_item_t& item) {
            media::chat_context_t ctx;
            ctx.m_io = &m_net.io();
            ctx.m_http = &m_http;
            if (m_settings.proxy_for(item.m_source)) {
                ctx.m_proxy = proxy();
            }
            return ctx;
        });
    m_streamers = std::make_unique<client::streamer_service_t>(
        m_streamer_registry, m_queue, [this](std::string_view platform) {
            media::streamer_check_context_t ctx;
            ctx.m_io = &m_net.io();
            ctx.m_http = &m_http;
            if (m_settings.proxy_for(std::string(platform))) {
                ctx.m_proxy = proxy();
            }
            return ctx;
        });

    client::room_client_t::callbacks_t cb;
    cb.m_on_error = [this](std::string code, std::string message) { on_room_error(code, message); };
    cb.m_on_connected = [this] {
        // Список комнат нужен и в лобби, и внутри комнаты — для быстрого переключения.
        if (!m_room->is_local()) {
            refresh_public_rooms();
        }
    };
    cb.m_on_joined = [this] {
        const std::string new_id = m_room->room().m_room_id;
        const bool switched = !m_active_room_id.empty() && m_active_room_id != new_id;
        m_pending_join.reset();
        m_join_error.clear();
        if (switched) {
            m_broadcasts->close_all();
            m_layout.remove_shared();
            m_layout.remove_own_stream();
            m_deferred_undo.clear();
            for (const auto& pending : m_pending_adds) {
                if (pending.m_cancel) {
                    pending.m_cancel->cancel();
                }
            }
            m_pending_adds.clear();
            for (const auto& bg : m_background_adds) {
                if (bg.m_cancel) {
                    bg.m_cancel->cancel();
                }
            }
            m_background_adds.clear();
            notify(std::format("Переключено на «{}»", m_room->room().m_settings.m_name), toast_level_t::success);
        } else {
            notify(std::format("Вы в комнате «{}»", m_room->room().m_settings.m_name), toast_level_t::success);
        }
        m_was_owner = m_room->is_owner();
        m_active_room_id = new_id;
        if (!m_room->is_local()) {
            refresh_public_rooms();
        }
    };
    cb.m_on_left = [this](std::string reason) {
        m_active_room_id.clear();
        m_room_switcher_open = false;
        m_deferred_undo.clear();
        if (!m_shutdown_prepared) {
            clear_rejoin_last_room();
        }
        if (reason == "kicked") {
            notify("Вас удалили из комнаты", toast_level_t::warning);
        } else if (reason == "membership expired") {
            notify("Комната больше недоступна", toast_level_t::warning);
        }
        if (!m_room->is_local() && m_room->state() == client::connection_state_t::connected) {
            refresh_public_rooms();
        }
    };
    cb.m_on_room_list = [this](std::vector<protocol::room_summary_t> rooms) {
        m_public_rooms = std::move(rooms);
        m_public_rooms_loaded = true;
    };
    cb.m_on_membership = [this](const std::string& server, const std::string& room, const std::string& member,
                                const std::string& token) { remember_room(server, room, member, token); };
#if PH_HAVE_LIVE
    cb.m_on_stream_error = [this](int64_t seq, const std::string& code, const std::string& message) {
        return m_live && m_live->on_stream_error(seq, code, message);
    };
#endif
    cb.m_on_stream = [this](const std::string& type, const protocol::json_t& message) {
#if PH_HAVE_LIVE
        if (m_live) {
            m_live->on_stream_message(type, message);
        }
#else
        (void)this;
        (void)type;
        (void)message;
#endif
    };
    m_room = std::make_unique<client::room_client_t>(std::move(cb));
#if PH_HAVE_LIVE
    m_live = std::make_unique<client::live_service_t>(*m_room, m_pool, m_queue, [this](const std::string& text, bool error) {
        notify(text, error ? toast_level_t::error : toast_level_t::info);
    });
    m_registry.add(std::make_unique<sources::live_source_t>(m_live->hub()));
#else
    m_registry.add(std::make_unique<sources::live_source_t>(nullptr));
#endif

    client::controller_hooks_t hooks;
    hooks.m_preferences = [this] { return preferences(); };
    hooks.m_http_proxy_for = [this](const media_item_t& item) { return http_proxy_for(item); };
    hooks.m_on_error = [this](const std::string& message) { notify(message, toast_level_t::error); };
    hooks.m_on_notice = [this](const std::string& message) { notify(message, toast_level_t::info); };
    m_playback = std::make_unique<client::playback_controller_t>(*m_room, *m_player, *m_media, std::move(hooks));
    // У каждого эфира, открытого у себя, свой mpv: свой поток, звук и кадр. Создаётся в пуле.
    player::mpv_config_t broadcast_config = m_mpv_config;
    broadcast_config.m_render_without_wait = true; // кадры всех эфиров рисуются в одном цикле
    m_broadcasts = std::make_unique<client::broadcast_watches_t>(
        *m_media, m_pool, m_queue, [config = broadcast_config, wakeup = m_wakeup]() -> std::unique_ptr<player::player_t> {
            auto player = std::make_unique<player::mpv_player_t>(config, wakeup);
            if (!player->ok()) {
                return nullptr;
            }
            return player;
        });
    m_broadcasts->set_volume(m_settings.m_volume, m_settings.m_muted);
    sync::drift_config_t drift;
    drift.m_dead_zone = m_settings.m_sync_dead_zone;
    drift.m_seek_threshold = m_settings.m_sync_seek_threshold;
    drift.m_max_rate_adjust = m_settings.m_sync_max_rate_adjust;
    m_playback->set_sync_config(drift);

    m_assets = std::make_unique<client::asset_service_t>(m_http, m_pool, m_queue, m_paths.m_data / "cache" / "backgrounds");
    m_pool.submit([assets = m_assets.get()] {
        if (const size_t removed = assets->prune(512ull * 1024 * 1024)) {
            log::info("assets", "pruned {} cached backgrounds", removed);
        }
    });
    m_backdrop = std::make_unique<backdrop_t>(*m_assets, m_pool, m_queue,
                                              [this](const std::string& message) { notify(message, toast_level_t::warning); });
    m_thumbnails = std::make_unique<thumbnail_cache_t>(m_http, m_pool, m_queue, [this] {
        return m_settings.m_proxy_for_downloads ? proxy() : std::nullopt;
    });
    apply_network_settings();
}

void app_t::save_settings() {
    m_settings_writer.submit([file = m_paths.m_settings_file, settings = m_settings] {
        try {
            if (auto status = config::save(file, settings); !status) {
                log::warn(k_log, "cannot save settings: {}", status.error().m_message);
            }
        } catch (const std::exception& error) {
            log::warn(k_log, "cannot save settings: {}", error.what());
        }
    });
}

void app_t::tick(int64_t now_us) {
    m_room->tick(now_us);
#if PH_HAVE_LIVE
    m_live->tick(now_us);
#endif
    update_broadcasts(now_us);
    // Смена роли (ключ владельца, передача прав) — сообщаем один раз внутри той же комнаты.
    const bool owner = m_room->in_room() && m_room->is_owner();
    if (owner && !m_was_owner && m_room->in_room() && !m_active_room_id.empty() &&
        m_active_room_id == m_room->room().m_room_id) {
        notify("Теперь вы владелец комнаты", toast_level_t::success);
    }
    m_was_owner = owner;
    update_asset_endpoint();
    m_playback->update(now_us);
    const media_item_t* current_item = m_room->current_item();
    const bool current_live = current_item && (current_item->m_is_live || m_playback->is_live());
    int64_t chat_delay_ms = static_cast<int64_t>(std::clamp(m_settings.m_chat_delay_s, 0, 60)) * 1000;
    if (const auto win = m_playback->live_window()) {
        const double behind = std::max(0.0, win->m_end - m_playback->display_position(now_us));
        chat_delay_ms += static_cast<int64_t>(behind * 1000.0);
    }
    chat_delay_ms = std::min<int64_t>(chat_delay_ms, 60LL * 60 * 1000);
    m_chat->set_delay_ms(chat_delay_ms);
    m_chat->follow(current_item, current_live, m_settings.m_chat_enabled);
    if (m_streamers) {
        if (m_room->in_room() && m_room->server_supports("streamers")) {
            m_streamers->sync(m_room->streamers(), m_streamers_active, m_window_visible);
        } else {
            m_streamers->clear();
        }
    }
    record_history();
    check_resumed_playback();
    const int64_t now_ms = now_us / 1000;
    update_room_activity(now_ms);
    if (m_sound) {
        m_sound->tick(now_ms);
    }
    if (m_room->in_room() && !m_room->is_local() && m_room->state() == client::connection_state_t::connected &&
        now_ms >= m_next_rooms_refresh_ms) {
        refresh_public_rooms();
    }
    if (m_automatic_updates && now_ms >= m_next_update_run_ms) {
        m_next_update_run_ms = now_ms + k_update_run_interval_ms;
        run_automatic_updates();
    }
    const int64_t dt_ms = m_last_toast_tick_ms > 0 ? std::clamp<int64_t>(now_ms - m_last_toast_tick_ms, 0, 500) : 0;
    m_last_toast_tick_ms = now_ms;
    for (auto it = m_toasts.begin(); it != m_toasts.end();) {
        if (!it->m_hovered) {
            it->m_remaining_ms -= dt_ms;
        }
        if (it->m_remaining_ms <= 0) {
            it = m_toasts.erase(it);
        } else {
            ++it;
        }
    }
}

int64_t app_t::next_wakeup_ms(int64_t now_us) const {
    const int64_t now_ms = now_us / 1000;
    int64_t wake = std::min(m_playback->next_wakeup_ms(now_us), m_broadcasts->next_wakeup_ms());
    if (m_chat) {
        wake = std::min(wake, m_chat->next_wakeup_ms(now_ms));
    }
    if (m_streamers) {
        wake = std::min(wake, m_streamers->next_wakeup_ms(now_ms));
    }
#if PH_HAVE_LIVE
    wake = std::min(wake, m_live->next_wakeup_ms());
#endif
    if (m_room->state() != client::connection_state_t::offline) {
        wake = std::min<int64_t>(wake, 500); // пинги и переподключение
    }
    if (const auto next = m_room->next_queue_edit_ms()) {
        wake = std::min<int64_t>(wake, std::max<int64_t>(1, next - now_ms));
    }
    for (const auto& t : m_toasts) {
        if (!t.m_hovered) {
            wake = std::min<int64_t>(wake, std::max<int64_t>(1, t.m_remaining_ms));
        }
    }
    if (m_sound) {
        wake = std::min(wake, m_sound->next_wakeup_ms());
    }
    return wake;
}

void app_t::notify(std::string text, toast_level_t level) {
    toast_t t;
    t.m_text = std::move(text);
    t.m_level = level;
    t.m_duration_ms = k_toast_ms;
    t.m_remaining_ms = k_toast_ms;
    notify_toast(std::move(t));
}

void app_t::notify_toast(toast_t toast) {
    log::info(k_log, "{}", toast.m_text);
    if (!toast.m_dedup_key.empty()) {
        std::erase_if(m_toasts, [&](const toast_t& existing) { return existing.m_dedup_key == toast.m_dedup_key; });
    }
    toast.m_id = m_next_toast_id++;
    if (toast.m_duration_ms <= 0) {
        toast.m_duration_ms = toast.m_actions.empty() ? k_toast_ms : k_action_toast_ms;
    }
    toast.m_remaining_ms = toast.m_duration_ms;
    m_toasts.push_back(std::move(toast));
    while (m_toasts.size() > 4) {
        m_toasts.pop_front();
    }
}

void app_t::dismiss_toast(uint64_t id) {
    std::erase_if(m_toasts, [id](const toast_t& t) { return t.m_id == id; });
}

void app_t::set_activity_context(const client::room_activity_context_t& ctx) {
    m_activity_ctx = ctx;
    if (ctx.m_in_watch && !ctx.m_fullscreen) {
        m_activity.mark_watch_seen();
    }
    if (ctx.m_shared_visible) {
        m_activity.mark_watch_seen();
    }
    if ((!ctx.m_in_watch && !ctx.m_fullscreen) || ctx.m_streams_hub_visible) {
        m_activity.mark_streams_seen();
    }
}

void app_t::note_local_watch_action() {
    m_activity.note_local_watch_action(time::steady_ms());
}

void app_t::update_room_activity(int64_t now_ms) {
    if (!m_room->in_room()) {
        m_activity.reset();
        return;
    }
    client::room_activity_context_t ctx = m_activity_ctx;
    ctx.m_shared_visible = m_layout.has_shared() || m_pip_open;
    const auto events = m_activity.update(m_room->room(), m_room->streams(), m_room->member_id(), ctx, now_ms);
    if (!m_settings.m_notify_room_activity || events.empty()) {
        return;
    }
    for (const auto& ev : events) {
        if (m_activity_ctx.m_fullscreen && !m_settings.m_notify_in_fullscreen) {
            continue;
        }
        toast_t t;
        t.m_activity = true;
        t.m_duration_ms = k_action_toast_ms;
        if (ev.m_kind == client::room_activity_kind_t::stream_started) {
            t.m_level = toast_level_t::live;
            t.m_text = std::format("{} начал эфир", ev.m_actor);
            t.m_subtitle = ev.m_title;
            t.m_compact_text = ev.m_title.empty() ? t.m_text : std::format("{} · «{}»", t.m_text, ev.m_title);
            const bool can_watch = stream_action_state(client::stream_action_t::watch_here, ev.m_stream_id).m_enabled;
            if (can_watch) {
                t.m_actions.push_back(
                    {m_activity_ctx.m_in_watch ? "Смотреть" : "Открыть", toast_action_kind_t::watch_stream, ev.m_stream_id, true});
                t.m_actions.push_back({"В окне", toast_action_kind_t::detach_stream, ev.m_stream_id, false});
            } else {
                t.m_actions.push_back({"Все эфиры", toast_action_kind_t::open_streams_list, {}, true});
            }
        } else if (ev.m_kind == client::room_activity_kind_t::watch_started) {
            t.m_level = toast_level_t::info;
            t.m_dedup_key = "room_watch_started";
            t.m_text = ev.m_is_live ? "В комнате включили эфир" : "В комнате включили видео";
            t.m_subtitle = ev.m_title;
            t.m_compact_text = std::format("В комнате: «{}»", ev.m_title);
            t.m_actions.push_back({"Перейти", toast_action_kind_t::go_to_watch, {}, true});
            t.m_actions.push_back({"На сцену", toast_action_kind_t::add_shared_tile, {}, false});
        } else if (ev.m_kind == client::room_activity_kind_t::member_joined) {
            t.m_level = toast_level_t::info;
            t.m_duration_ms = k_toast_ms;
            t.m_text = std::format("{} вошёл в комнату", ev.m_actor);
        }
        notify_toast(std::move(t));
        if (m_sound && m_settings.m_notify_sounds && m_settings.m_notify_volume > 0) {
            sound_effect_t fx = sound_effect_t::member_joined;
            if (ev.m_kind == client::room_activity_kind_t::stream_started) {
                fx = sound_effect_t::stream_started;
            } else if (ev.m_kind == client::room_activity_kind_t::watch_started) {
                fx = sound_effect_t::watch_started;
            }
            m_sound->play(fx, m_settings.m_notify_volume);
        }
    }
}

void app_t::apply_notification_volume() {
    if (m_sound) {
        m_sound->set_volume(m_settings.m_notify_volume);
    }
}

void app_t::preview_notification_sound(sound_effect_t effect) {
    if (m_sound && m_settings.m_notify_volume > 0) {
        m_sound->play(effect, m_settings.m_notify_volume);
    }
}

void app_t::on_room_error(const std::string& code, const std::string& message) {
    if (code == protocol::error_code::k_stale) {
        log::debug(k_log, "stale command ignored by server");
        return;
    }
    if (code == protocol::error_code::k_resume_failed) {
        // Восстановить членство не удалось — пробуем войти заново по идентификатору.
        if (m_pending_join) {
            m_room->join_room(m_pending_join->m_room, m_pending_join->m_password);
            m_pending_join.reset();
        }
        return;
    }
    if (code == protocol::error_code::k_limit && message == "queue is full") {
        const auto free_slots = protocol::limits::k_max_queue - m_room->room().m_queue.m_items.size();
        notify(std::format("Недостаточно места в очереди. Свободных мест: {}", free_slots), toast_level_t::warning);
        return;
    }
    if (code == protocol::error_code::k_limit && message == "deferred list is full") {
        notify("Список «На потом» заполнен.", toast_level_t::warning);
        return;
    }
    if (code == protocol::error_code::k_duplicate && message == "already in deferred") {
        notify("Уже есть в «На потом».", toast_level_t::info);
        return;
    }
    if (code == protocol::error_code::k_bad_message && message == "live items cannot be deferred") {
        notify("Прямой эфир нельзя отложить.", toast_level_t::warning);
        return;
    }
    const std::string text = error_text(code, message);
    const bool join_related =
        (code == protocol::error_code::k_wrong_password && message != "wrong owner key") ||
        code == protocol::error_code::k_room_not_found || code == protocol::error_code::k_room_full ||
        code == protocol::error_code::k_rate_limited;
    if (join_related) {
        m_join_error = text;
        if (m_room_switcher_open && code != protocol::error_code::k_rate_limited) {
            return;
        }
    }
    if (!m_room->in_room() && (join_related || code == protocol::error_code::k_unsupported_protocol)) {
        clear_rejoin_last_room();
    }
    notify(text, toast_level_t::error);
}

// ---- подключение ----------------------------------------------------------------

void app_t::connect_server(const std::string& url) {
    m_settings.m_server_url = url;
    m_public_rooms.clear();
    m_public_rooms_loaded = false;
    const auto server_proxy = m_settings.m_proxy_for_server ? proxy() : std::nullopt;
    m_room->connect(url,
                    [this, url, server_proxy](client::transport_t::callbacks_t cb) {
                        return client::make_ws_transport(m_net.io(), m_queue, url, server_proxy, std::move(cb));
                    },
                    m_settings.m_display_name);
}

void app_t::connect_local() {
    m_pending_join.reset();
    clear_rejoin_last_room();
    m_public_rooms.clear();
    m_public_rooms_loaded = false;
    m_room->connect("local",
                    [this](client::transport_t::callbacks_t cb) {
                        // Без сервера изображения фона хранятся в кэше клиента.
                        return client::make_local_transport(
                            m_queue, std::move(cb),
                            [assets = m_assets.get()](std::string_view id) -> std::optional<std::pair<uint32_t, uint32_t>> {
                                if (auto ref = assets->lookup_cached(id)) {
                                    return std::make_pair(ref->m_width, ref->m_height);
                                }
                                return std::nullopt;
                            });
                    },
                    m_settings.m_display_name);
    client::create_room_options_t options;
    options.m_name = "Локальный просмотр";
    m_room->create_room(options);
}

void app_t::disconnect() {
    m_room->disconnect();
    m_active_room_id.clear();
    m_pending_join.reset();
    clear_rejoin_last_room();
    m_room_switcher_open = false;
    m_join_error.clear();
    m_public_rooms.clear();
    m_public_rooms_loaded = false;
}

void app_t::set_room_switcher_open(bool open) {
    if (m_room_switcher_open == open) {
        return;
    }
    m_room_switcher_open = open;
    if (open) {
        m_join_error.clear();
        refresh_public_rooms();
    }
}

void app_t::refresh_public_rooms() {
    const int64_t interval = m_room_switcher_open ? k_rooms_refresh_open_ms : k_rooms_refresh_idle_ms;
    m_next_rooms_refresh_ms = time::steady_ms() + interval;
    if (!m_room->is_local() && m_room->state() == client::connection_state_t::connected) {
        m_room->list_rooms();
    }
}

void app_t::create_room(const client::create_room_options_t& options) {
    if (m_room->state() == client::connection_state_t::offline) {
        connect_server(m_settings.m_server_url);
    }
    m_room->create_room(options);
}

void app_t::join(const std::string& target_text, const std::string& password) {
    const auto target = client::parse_join_target(target_text);
    if (!target) {
        notify("Не удалось распознать ссылку или идентификатор комнаты", toast_level_t::warning);
        return;
    }
    const bool other_server = !target->m_server.empty() && target->m_server != m_room->server_label();
    if (other_server || m_room->state() == client::connection_state_t::offline || m_room->is_local()) {
        connect_server(target->m_server.empty() ? m_settings.m_server_url : target->m_server);
    }
    m_room->join_room(target->m_room, password);
}

void app_t::resume_recent(const config::recent_room_t& recent) {
    if (recent.m_server != m_room->server_label() || m_room->state() == client::connection_state_t::offline) {
        connect_server(recent.m_server);
    }
    if (!recent.m_token.empty()) {
        m_pending_join = pending_join_t{recent.m_room, {}};
        m_room->resume_room(recent.m_room, recent.m_member_id, recent.m_token);
    } else {
        m_room->join_room(recent.m_room, {});
    }
}

void app_t::auto_rejoin_last_room() {
    const auto* target = m_settings.auto_rejoin_target();
    if (!target) {
        clear_rejoin_last_room();
        return;
    }
    const config::recent_room_t recent = *target;
    log::info(k_log, "auto-rejoining last room {} on {}", recent.m_room, recent.m_server);
    resume_recent(recent);
}

void app_t::clear_rejoin_last_room() {
    if (m_settings.m_rejoin_last_room) {
        m_settings.m_rejoin_last_room = false;
        save_settings();
    }
}

void app_t::remember_room(const std::string& server, const std::string& room, const std::string& member_id,
                          const std::string& token) {
    auto& list = m_settings.m_recent_rooms;
    std::erase_if(list, [&](const auto& r) { return r.m_server == server && r.m_room == room; });
    list.insert(list.begin(), config::recent_room_t{server, room, m_room->room().m_settings.m_name, member_id, token});
    if (list.size() > k_max_recent) {
        list.resize(k_max_recent);
    }
    m_settings.m_rejoin_last_room = true;
    save_settings();
}

std::string app_t::invite_link() const {
    if (!m_room->in_room() || m_room->is_local()) {
        return {};
    }
    return client::make_invite_link(m_room->server_label(), m_room->room().m_room_id);
}

std::string app_t::web_invite_link() const {
    if (!m_room->in_room() || m_room->is_local() || m_room->web_url().empty()) {
        return {};
    }
    return client::make_web_invite_link(m_room->web_url(), m_room->room().m_room_id);
}

// ---- очередь и поиск ------------------------------------------------------------------

void app_t::add_input(const std::string& text, std::string_view mode) {
    const std::string input(str::trim(text));
    if (input.empty()) {
        return;
    }
    if (!m_room->in_room()) {
        notify("Сначала войдите в комнату", toast_level_t::warning);
        return;
    }
    if (m_room->server_supports("queue_update") && m_room->can_edit_queue()) {
        if (auto quick = m_media->quick_item(input)) {
            add_instantly(input, std::move(*quick), mode);
            return;
        }
    }
    const uint64_t id = m_next_add++;
    m_pending_adds.push_back({id, nullptr, time::steady_ms()});
    const std::string mode_copy(mode);
    auto cancel = m_media->resolve_input(input, [this, id, mode_copy, alive = m_alive](
                                                    result_t<std::vector<media_item_t>> items) {
        if (!*alive) {
            return;
        }
        std::erase_if(m_pending_adds, [id](const pending_add_t& p) { return p.m_id == id; });
        if (!items) {
            notify(items.error().m_message, toast_level_t::error);
            return;
        }
        if (add_items(*items, mode_copy) && items->size() > 1) {
            notify(std::format("Добавлено элементов: {}", items->size()), toast_level_t::success);
        }
    });
    // Колбэк мог уже выполниться синхронно (ссылка не распознана) — тогда записи нет.
    for (auto& pending : m_pending_adds) {
        if (pending.m_id == id) {
            pending.m_cancel = std::move(cancel);
        }
    }
}

bool app_t::add_external_link(std::string_view text) {
    if (text.size() > protocol::limits::k_max_locator) {
        return false;
    }
    const std::string link = client::normalize_link(text);
    if (link.empty() || link.find_first_of("\r\n") != std::string::npos || !m_registry.match(link)) {
        return false;
    }
    add_input(link, "end");
    return true;
}

// Элемент попадает в очередь сразу (ссылка и превью), а заголовок, автор и длительность
// приходят следом сообщением queue_update: разбор видео через yt-dlp занимает секунды.
void app_t::add_instantly(const std::string& input, media_item_t placeholder, std::string_view mode) {
    if (!m_room->queue_add({placeholder}, mode)) {
        return;
    }
    const uint64_t id = m_next_add++;
    auto cancel = m_media->resolve_input(input, [this, id, placeholder, alive = m_alive](
                                                    result_t<std::vector<media_item_t>> items) {
        if (!*alive) {
            return;
        }
        std::erase_if(m_background_adds, [id](const background_add_t& b) { return b.m_id == id; });
        if (items && items->size() == 1) {
            media_item_t update = std::move(items->front());
            update.m_source = placeholder.m_source;
            update.m_locator = placeholder.m_locator;
            m_room->queue_update(update);
            return;
        }
        notify(items ? std::string("Ссылка ведёт не на одно видео") : items.error().m_message, toast_level_t::error);
        // Заготовка без сведений не нужна: убираем свои элементы с этим адресом, у которых
        // заголовок так и остался ссылкой.
        for (const auto& item : m_room->room().m_queue.m_items) {
            if (item.m_source == placeholder.m_source && item.m_locator == placeholder.m_locator &&
                item.m_added_by == m_room->member_id() && item.m_title == item.m_locator) {
                m_room->queue_remove(item.m_id);
            }
        }
    });
    m_background_adds.push_back({id, std::move(cancel)});
}

void app_t::record_history() {
    const media_item_t* item = m_room->in_room() ? m_room->current_item() : nullptr;
    if (!item) {
        return;
    }
    std::string seen = m_room->room().m_room_id + '\n' + item->m_id + '\n' + item->m_title;
    if (seen == m_history_seen) {
        return;
    }
    m_history_seen = std::move(seen);
    if (m_history.record(m_room->room().m_room_id, *item, time::system_ms())) {
        save_history();
    }
}

void app_t::check_resumed_playback() {
    if (!m_room->in_room()) {
        m_resume_toast_room_id.clear();
        m_resume_toast_item_id.clear();
        return;
    }
    const std::string& room_id = m_room->room().m_room_id;
    const std::string& raw_item_id = m_room->room().m_playback.m_timeline.m_item_id;
    const media_item_t* item = m_room->current_item();
    if (!raw_item_id.empty() && !item) {
        return;
    }
    const std::string item_id = item ? item->m_id : std::string();
    if (room_id != m_resume_toast_room_id) {
        m_resume_toast_room_id = room_id;
        m_resume_toast_item_id = item_id;
        return;
    }
    if (item_id == m_resume_toast_item_id) {
        return;
    }
    m_resume_toast_item_id = item_id;
    if (!item || item->m_is_live || item->m_source == protocol::k_live_source) {
        return;
    }
    const double start_pos = m_room->room().m_playback.m_timeline.m_position;
    if (start_pos < 15.0) {
        return;
    }
    toast_t t;
    t.m_text = std::format("Продолжено с {}", format_pos_short(start_pos));
    t.m_subtitle = item->m_title.empty() ? item->m_locator : item->m_title;
    t.m_dedup_key = "watch_resume";
    t.m_level = toast_level_t::info;
    t.m_duration_ms = k_action_toast_ms;
    if (m_room->can_control()) {
        t.m_actions.push_back({"С начала", toast_action_kind_t::restart_current, item_id, false});
    }
    notify_toast(std::move(t));
}

std::string app_t::canonical_locator(const media_item_t& item) const {
    if (const auto* source = m_registry.find(item.m_source)) {
        std::string url = source->item_url(item);
        if (!url.empty()) {
            return url;
        }
    }
    return item.m_locator;
}

std::vector<media_item_t> app_t::normalize_items_for_server(std::vector<media_item_t> items) const {
    if (!m_room->server_supports("queue_groups")) {
        return items;
    }
    for (auto& item : items) {
        if (!item.m_is_live && item.m_source != protocol::k_live_source) {
            item.m_locator = canonical_locator(item);
        }
    }
    return items;
}

std::optional<protocol::watch_progress_t> app_t::watch_progress(const media_item_t& item) const {
    if (!m_room->in_room() || item.m_is_live || item.m_source == protocol::k_live_source) {
        return std::nullopt;
    }
    if (const auto* p = m_room->progress_for(item.m_source, item.m_locator)) {
        return *p;
    }
    const std::string canon = canonical_locator(item);
    if (canon != item.m_locator) {
        if (const auto* p = m_room->progress_for(item.m_source, canon)) {
            return *p;
        }
    }
    return std::nullopt;
}

void app_t::forget_watch_progress(const media_item_t& item) {
    if (!m_room->in_room() || !m_room->server_supports("watch_progress") || !m_room->can_edit_queue()) {
        return;
    }
    bool sent = false;
    if (m_room->progress_for(item.m_source, item.m_locator)) {
        m_room->progress_forget(item.m_source, item.m_locator);
        sent = true;
    }
    const std::string canon = canonical_locator(item);
    if (canon != item.m_locator && m_room->progress_for(item.m_source, canon)) {
        m_room->progress_forget(item.m_source, canon);
        sent = true;
    }
    if (sent) {
        notify("Позиция сброшена", toast_level_t::info);
    }
}

void app_t::restart_current_item(std::string_view target_item_id) {
    if (!m_room->in_room() || !m_room->can_control()) {
        return;
    }
    const media_item_t* item = m_room->current_item();
    if (!item || item->m_id != target_item_id || item->m_is_live || item->m_source == protocol::k_live_source) {
        return;
    }
    note_local_watch_action();
    m_room->seek(0.0);
}

void app_t::save_history() {
    // Запись — в пуле потоков; при нескольких подряд побеждает последняя версия.
    auto text = std::make_shared<std::string>(m_history.to_json().dump(1));
    const uint64_t generation = ++m_history_generation;
    m_pool.submit([writer = m_history_writer, text, generation, file = m_paths.m_data / "history.json"] {
        std::lock_guard lock(writer->m_mutex);
        if (generation <= writer->m_written) {
            return;
        }
        writer->m_written = generation;
        if (auto result = pshon::core::write_file_atomic(file, *text); !result) {
            log::warn(k_log, "cannot save watch history: {}", result.m_error.message());
        }
    });
}

const std::vector<client::history_entry_t>& app_t::history() const {
    return m_history.entries(m_room->room().m_room_id);
}

std::vector<client::history_entry_t> app_t::search_history(std::string_view query) const {
    return m_history.search(m_room->room().m_room_id, query);
}

void app_t::forget_history_item(const media_item_t& item) {
    m_history.remove(m_room->room().m_room_id, item.m_source, item.m_locator);
    save_history();
}

void app_t::clear_history() {
    m_history.clear(m_room->room().m_room_id);
    save_history();
}

int64_t app_t::adding_elapsed_ms() const {
    int64_t oldest = time::steady_ms();
    for (const auto& pending : m_pending_adds) {
        oldest = std::min(oldest, pending.m_started_ms);
    }
    return time::steady_ms() - oldest;
}

void app_t::cancel_adding() {
    // Отмена прерывает запущенный yt-dlp; отменённая операция колбэк не вызывает.
    for (auto& pending : m_pending_adds) {
        if (pending.m_cancel) {
            pending.m_cancel->cancel();
        }
    }
    m_pending_adds.clear();
}

bool app_t::add_items(const std::vector<media_item_t>& items, std::string_view mode) {
    if (!m_room->can_edit_queue()) {
        notify("Нет прав на изменение очереди", toast_level_t::warning);
        return false;
    }
    const auto normalized = normalize_items_for_server(items);
    if (!m_room->queue_add(normalized, mode)) {
        return false;
    }
    if (mode == "play") {
        note_local_watch_action();
    }
    return true;
}

void app_t::remove_queue_items(const std::vector<std::string>& ids) {
    if (!m_room->can_edit_queue() || ids.empty()) {
        return;
    }
    if (ids.size() >= m_room->room().m_queue.m_items.size()) {
        m_room->queue_clear();
        return;
    }
    if (m_room->is_local() || ids.size() <= 20) {
        for (const auto& id : ids) {
            m_room->queue_remove(id);
        }
        return;
    }
    for (const auto& id : ids) {
        m_room->defer_queue_edit(id);
    }
}

void app_t::move_queue_group(size_t src_begin, size_t src_end, size_t insert_before) {
    if (!m_room->can_edit_queue() || src_begin >= src_end) {
        return;
    }
    const auto& items = m_room->room().m_queue.m_items;
    if (src_end > items.size()) {
        return;
    }
    insert_before = std::min(insert_before, items.size());
    if (insert_before >= src_begin && insert_before <= src_end) {
        return;
    }
    std::vector<std::pair<std::string, size_t>> ops;
    const size_t count = src_end - src_begin;
    ops.reserve(count);
    for (size_t k = 0; k < count; ++k) {
        const size_t dest = insert_before < src_begin ? (insert_before + k) : (insert_before - 1);
        ops.emplace_back(items[src_begin + k].m_id, dest);
    }
    if (m_room->is_local() || ops.size() <= 20) {
        for (const auto& [id, dest] : ops) {
            m_room->queue_move(id, dest);
        }
        return;
    }
    for (auto& op : ops) {
        m_room->defer_queue_edit(std::move(op.first), op.second);
    }
}

uint64_t app_t::push_deferred_undo(deferred_undo_t undo) {
    undo.m_id = m_next_deferred_undo_id++;
    const uint64_t id = undo.m_id;
    m_deferred_undo.push_back(std::move(undo));
    while (m_deferred_undo.size() > 16) {
        m_deferred_undo.pop_front();
    }
    return id;
}

void app_t::notify_deferred_undo(std::string text, std::string subtitle, uint64_t undo_id) {
    toast_t t;
    t.m_text = std::move(text);
    t.m_subtitle = std::move(subtitle);
    t.m_level = toast_level_t::success;
    t.m_duration_ms = k_action_toast_ms;
    t.m_actions.push_back({"Отменить", toast_action_kind_t::undo_deferred, std::to_string(undo_id), false});
    notify_toast(std::move(t));
}

void app_t::add_input_deferred(const std::string& text) {
    const std::string input(str::trim(text));
    if (input.empty()) {
        return;
    }
    if (!m_room->in_room()) {
        notify("Сначала войдите в комнату", toast_level_t::warning);
        return;
    }
    if (!m_room->server_supports("deferred")) {
        notify("Сервер не поддерживает «На потом»", toast_level_t::warning);
        return;
    }
    if (!m_room->can_edit_queue()) {
        notify("Нет прав на изменение очереди", toast_level_t::warning);
        return;
    }
    const uint64_t id = m_next_add++;
    m_pending_adds.push_back({id, nullptr, time::steady_ms()});
    auto cancel = m_media->resolve_input(input, [this, id, alive = m_alive](result_t<std::vector<media_item_t>> items) {
        if (!*alive) {
            return;
        }
        std::erase_if(m_pending_adds, [id](const pending_add_t& p) { return p.m_id == id; });
        if (!items) {
            notify(items.error().m_message, toast_level_t::error);
            return;
        }
        if (items->empty()) {
            return;
        }
        std::string group_id;
        std::string title;
        if (items->size() > 1 || !items->front().m_group_id.empty()) {
            for (const auto& it : *items) {
                if (group_id.empty() && !it.m_group_id.empty()) {
                    group_id = it.m_group_id;
                }
                if (title.empty() && !it.m_group_title.empty()) {
                    title = it.m_group_title;
                }
            }
            if (group_id.empty()) {
                group_id = "pl:" + random_token();
            }
            if (title.empty()) {
                title = sources::fallback_group_title(*items);
            }
        }
        defer_media_items(*items, group_id, title);
    });
    for (auto& pending : m_pending_adds) {
        if (pending.m_id == id) {
            pending.m_cancel = std::move(pending.m_cancel ? pending.m_cancel : cancel);
        }
    }
}

bool app_t::defer_media_items(const std::vector<media_item_t>& items, std::string_view group_id,
                              std::string_view title) {
    if (items.empty()) {
        return false;
    }
    if (!m_room->server_supports("deferred")) {
        notify("Сервер не поддерживает «На потом»", toast_level_t::warning);
        return false;
    }
    if (!m_room->can_edit_queue()) {
        notify("Нет прав на изменение очереди", toast_level_t::warning);
        return false;
    }
    const auto normalized = normalize_items_for_server(items);
    std::vector<media_item_t> non_live;
    non_live.reserve(normalized.size());
    for (const auto& item : normalized) {
        if (!item.m_is_live && item.m_source != protocol::k_live_source) {
            non_live.push_back(item);
        }
    }
    if (non_live.empty()) {
        notify("Прямой эфир нельзя отложить", toast_level_t::warning);
        return false;
    }

    std::string effective_group(group_id);
    if (effective_group.empty() && non_live.size() > 1) {
        effective_group = non_live.front().m_group_id.empty() ? ("pl:" + random_token()) : non_live.front().m_group_id;
    }
    std::string effective_title(title);
    if (effective_title.empty() && (!effective_group.empty() || non_live.size() > 1)) {
        effective_title = !non_live.front().m_group_title.empty() ? non_live.front().m_group_title
                                                                  : sources::fallback_group_title(non_live);
    }

    const auto& entries = m_room->deferred().m_entries;
    if (effective_group.empty() && non_live.size() == 1) {
        const auto& one = non_live.front();
        const bool dup = std::ranges::any_of(entries, [&](const protocol::deferred_entry_t& e) {
            return e.m_kind == protocol::deferred_kind_t::video && !e.m_items.empty() &&
                   e.m_items.front().m_source == one.m_source && e.m_items.front().m_locator == one.m_locator;
        });
        if (dup) {
            notify("Уже есть в «На потом».", toast_level_t::info);
            return false;
        }
    } else if (!effective_group.empty()) {
        const bool dup = std::ranges::any_of(entries, [&](const protocol::deferred_entry_t& e) {
            return e.m_kind == protocol::deferred_kind_t::playlist && e.m_group_id == effective_group;
        });
        if (dup) {
            notify("Уже есть в «На потом».", toast_level_t::info);
            return false;
        }
    }

    if (!m_room->deferred_add(non_live, effective_group, effective_title)) {
        return false;
    }

    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::remove_added;
    undo.m_group_id = effective_group;
    undo.m_items = non_live;
    const uint64_t undo_id = push_deferred_undo(std::move(undo));
    const std::string label = !effective_title.empty()
                                  ? std::format("«{}» — на потом", effective_title)
                                  : std::format("«{}» — на потом",
                                                non_live.front().m_title.empty() ? non_live.front().m_locator
                                                                                 : non_live.front().m_title);
    notify_deferred_undo(label,
                         non_live.size() > 1 ? std::format("Плейлист · {} видео", non_live.size()) : std::string(),
                         undo_id);
    return true;
}

void app_t::defer_queue_item(const std::string& item_id) {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue()) {
        return;
    }
    const auto& items = m_room->room().m_queue.m_items;
    const auto it = std::ranges::find(items, item_id, &media_item_t::m_id);
    if (it == items.end()) {
        return;
    }
    if (it->m_is_live || it->m_source == protocol::k_live_source) {
        notify("Прямой эфир нельзя отложить", toast_level_t::warning);
        return;
    }
    const bool is_current = m_room->room().m_playback.m_timeline.m_item_id == item_id;
    double saved_pos = 0.0;
    if (is_current) {
        const double pos = m_playback->display_position(time::steady_us());
        if (is_resumable_position(pos, it->m_duration)) {
            saved_pos = pos;
        }
    } else if (const auto prog = watch_progress(*it)) {
        saved_pos = prog->m_position;
    }
    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_to_queue;
    undo.m_items = {*it};
    undo.m_was_current = is_current;
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    const std::string title = it->m_title.empty() ? it->m_locator : it->m_title;
    m_room->queue_defer_item(item_id, true);
    const std::string text = saved_pos > 0.0 ? std::format("«{}» — на потом с {}", title, format_pos_short(saved_pos))
                                             : std::format("«{}» — на потом", title);
    notify_deferred_undo(text, {}, undo_id);
}

void app_t::defer_queue_group(size_t begin, size_t end, bool from_current) {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue()) {
        return;
    }
    const auto& items = m_room->room().m_queue.m_items;
    if (begin >= end || end > items.size()) {
        return;
    }
    const std::string& current_id = m_room->room().m_playback.m_timeline.m_item_id;
    size_t start_idx = begin;
    if (from_current) {
        for (size_t i = begin; i < end; ++i) {
            if (items[i].m_id == current_id) {
                start_idx = i;
                break;
            }
        }
    }
    if (start_idx >= end) {
        return;
    }

    std::vector<std::string> ids;
    std::vector<media_item_t> copied;
    bool was_current = false;
    std::string gid;
    std::string gtitle;
    for (size_t i = start_idx; i < end; ++i) {
        if (items[i].m_is_live || items[i].m_source == protocol::k_live_source) {
            continue;
        }
        if (items[i].m_id == current_id) {
            was_current = true;
        }
        if (gid.empty()) {
            gid = !items[i].m_group_id.empty() ? items[i].m_group_id : sources::legacy_group_id(items[i]);
        }
        if (gtitle.empty() && !items[i].m_group_title.empty()) {
            gtitle = items[i].m_group_title;
        }
        ids.push_back(items[i].m_id);
        copied.push_back(items[i]);
    }
    if (ids.empty()) {
        notify("Прямой эфир нельзя отложить", toast_level_t::warning);
        return;
    }
    if (gid.empty()) {
        gid = "dg:" + random_token();
    }
    if (gtitle.empty()) {
        gtitle = sources::fallback_group_title(copied);
    }

    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_to_queue;
    undo.m_group_id = gid;
    undo.m_items = std::move(copied);
    undo.m_was_current = was_current;
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    m_room->queue_defer_items(ids, gid, gtitle);
    notify_deferred_undo(std::format("Плейлист отложен · {} видео", ids.size()), gtitle, undo_id);
}

void app_t::take_deferred(const std::string& entry_id, std::string_view sub_item_id, std::string_view mode,
                          bool from_start) {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue()) {
        return;
    }
    const auto& entries = m_room->deferred().m_entries;
    const auto it = std::ranges::find(entries, entry_id, &protocol::deferred_entry_t::m_id);
    if (it == entries.end()) {
        return;
    }
    protocol::deferred_entry_t snapshot = *it;
    std::string label;
    if (!sub_item_id.empty()) {
        const auto sub_it = std::ranges::find(it->m_items, sub_item_id, &media_item_t::m_id);
        if (sub_it == it->m_items.end()) {
            return;
        }
        snapshot.m_items = {*sub_it};
        label = sub_it->m_title.empty() ? sub_it->m_locator : sub_it->m_title;
    } else {
        label = it->m_title;
    }

    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_to_deferred;
    undo.m_entries = {snapshot};
    undo.m_items = snapshot.m_items;
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    if (mode == "play") {
        note_local_watch_action();
    }
    m_room->deferred_take(entry_id, sub_item_id, mode, from_start);

    const std::string verb = mode == "play" ? "Включено"
                           : mode == "next" ? "Будет следующим"
                                            : "Добавлено в конец очереди";
    notify_deferred_undo(verb, label, undo_id);
}

void app_t::remove_deferred(const std::string& entry_id, std::string_view sub_item_id) {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue()) {
        return;
    }
    const auto& entries = m_room->deferred().m_entries;
    const auto it = std::ranges::find(entries, entry_id, &protocol::deferred_entry_t::m_id);
    if (it == entries.end()) {
        return;
    }
    protocol::deferred_entry_t snapshot = *it;
    if (!sub_item_id.empty()) {
        const auto sub_it = std::ranges::find(it->m_items, sub_item_id, &media_item_t::m_id);
        if (sub_it == it->m_items.end()) {
            return;
        }
        snapshot.m_items = {*sub_it};
    }

    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_to_deferred;
    undo.m_entries = {std::move(snapshot)};
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    m_room->deferred_remove(entry_id, sub_item_id);
    notify_deferred_undo(sub_item_id.empty() ? "Удалено из «На потом»" : "Видео удалено из плейлиста", {}, undo_id);
}

void app_t::move_deferred_top(const std::string& entry_id) {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue()) {
        return;
    }
    const auto& entries = m_room->deferred().m_entries;
    const auto it = std::ranges::find(entries, entry_id, &protocol::deferred_entry_t::m_id);
    if (it == entries.end() || it == entries.begin()) {
        return;
    }
    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_order;
    undo.m_entry_id = entry_id;
    undo.m_index = static_cast<size_t>(it - entries.begin());
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    m_room->deferred_move(entry_id, 0);
    notify_deferred_undo("Поднято наверх", it->m_title, undo_id);
}

void app_t::forget_deferred_position(const std::string& entry_id) {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue()) {
        return;
    }
    const auto& entries = m_room->deferred().m_entries;
    const auto it = std::ranges::find(entries, entry_id, &protocol::deferred_entry_t::m_id);
    if (it == entries.end() || it->m_kind != protocol::deferred_kind_t::video || it->m_position <= 0.0) {
        return;
    }
    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_position;
    undo.m_entry_id = entry_id;
    undo.m_position = it->m_position;
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    m_room->deferred_set_position(entry_id, 0.0);
    notify_deferred_undo("Позиция сброшена", it->m_title, undo_id);
}

void app_t::clear_deferred() {
    if (!m_room->server_supports("deferred") || !m_room->can_edit_queue() || m_room->deferred().m_entries.empty()) {
        return;
    }
    deferred_undo_t undo;
    undo.m_kind = deferred_undo_t::kind_t::restore_to_deferred;
    undo.m_entries = m_room->deferred().m_entries;
    const uint64_t undo_id = push_deferred_undo(std::move(undo));

    m_room->deferred_clear();
    notify_deferred_undo("Список «На потом» очищен", {}, undo_id);
}

void app_t::undo_deferred(uint64_t undo_id) {
    const auto it = std::ranges::find(m_deferred_undo, undo_id, &deferred_undo_t::m_id);
    if (it == m_deferred_undo.end() || !m_room->can_edit_queue()) {
        return;
    }
    const deferred_undo_t undo = std::move(*it);
    m_deferred_undo.erase(it);

    const auto same_media = [](const media_item_t& a, const media_item_t& b) {
        return a.m_source == b.m_source && a.m_locator == b.m_locator;
    };

    switch (undo.m_kind) {
    case deferred_undo_t::kind_t::remove_added: {
        for (const auto& e : m_room->deferred().m_entries) {
            if (!undo.m_group_id.empty()) {
                if (e.m_kind == protocol::deferred_kind_t::playlist && e.m_group_id == undo.m_group_id) {
                    m_room->deferred_remove(e.m_id);
                    break;
                }
            } else if (!undo.m_items.empty() && e.m_kind == protocol::deferred_kind_t::video && !e.m_items.empty() &&
                       same_media(e.m_items.front(), undo.m_items.front())) {
                m_room->deferred_remove(e.m_id);
                break;
            }
        }
        break;
    }
    case deferred_undo_t::kind_t::restore_to_queue: {
        if (undo.m_items.empty()) {
            break;
        }
        const std::string mode = undo.m_was_current ? "play" : "end";
        for (const auto& e : m_room->deferred().m_entries) {
            if (!undo.m_group_id.empty()) {
                if (e.m_kind != protocol::deferred_kind_t::playlist || e.m_group_id != undo.m_group_id) {
                    continue;
                }
                if (e.m_items.size() == undo.m_items.size()) {
                    if (undo.m_was_current) {
                        note_local_watch_action();
                    }
                    m_room->deferred_take(e.m_id, {}, mode);
                } else {
                    bool first_taken = true;
                    for (const auto& sub : e.m_items) {
                        if (std::ranges::any_of(undo.m_items, [&](const media_item_t& u) { return same_media(sub, u); })) {
                            const std::string sub_mode = (first_taken && undo.m_was_current) ? "play" : "end";
                            if (sub_mode == "play") {
                                note_local_watch_action();
                            }
                            m_room->deferred_take(e.m_id, sub.m_id, sub_mode);
                            first_taken = false;
                        }
                    }
                }
                break;
            } else if (e.m_kind == protocol::deferred_kind_t::video && !e.m_items.empty() &&
                       same_media(e.m_items.front(), undo.m_items.front())) {
                if (undo.m_was_current) {
                    note_local_watch_action();
                }
                m_room->deferred_take(e.m_id, {}, mode);
                break;
            }
        }
        break;
    }
    case deferred_undo_t::kind_t::restore_to_deferred: {
        // Если отменяем «взять в очередь» — сначала убираем добавленные элементы из очереди.
        if (!undo.m_items.empty()) {
            std::vector<std::string> remove_ids;
            const auto& qitems = m_room->room().m_queue.m_items;
            for (const auto& u : undo.m_items) {
                for (auto rit = qitems.rbegin(); rit != qitems.rend(); ++rit) {
                    if (same_media(*rit, u) && std::ranges::find(remove_ids, rit->m_id) == remove_ids.end()) {
                        remove_ids.push_back(rit->m_id);
                        break;
                    }
                }
            }
            if (!remove_ids.empty()) {
                remove_queue_items(remove_ids);
            }
        }
        // Возвращаем в обратном порядке, чтобы сохранить порядок записей сверху вниз.
        for (auto rit = undo.m_entries.rbegin(); rit != undo.m_entries.rend(); ++rit) {
            const auto& e = *rit;
            if (e.m_kind == protocol::deferred_kind_t::video) {
                m_room->deferred_add(e.m_items, {}, e.m_title, e.m_position, 1, false);
            } else {
                m_room->deferred_add(e.m_items, e.m_group_id, e.m_title, 0.0, e.m_total_items, true);
            }
        }
        break;
    }
    case deferred_undo_t::kind_t::restore_position:
        m_room->deferred_set_position(undo.m_entry_id, undo.m_position);
        break;
    case deferred_undo_t::kind_t::restore_order:
        m_room->deferred_move(undo.m_entry_id, undo.m_index);
        break;
    }
}

const std::string& app_t::effective_thumbnail(const media_item_t& item) {
    if (item.m_locator.empty()) {
        return item.m_thumbnail;
    }
    const auto it = m_lazy_thumbs.find(item.m_locator);
    if (it != m_lazy_thumbs.end()) {
        if (!it->second.m_pending && !it->second.m_url.empty()) {
            // Пока новый кадр серии ещё скачивается в текстуру, оставляем уже готовый постер тайтла без мигания.
            if (m_thumbnails->get(it->second.m_url) != nullptr || item.m_thumbnail.empty()) {
                return it->second.m_url;
            }
        }
        return item.m_thumbnail;
    }
    const auto* src = m_media->registry().find(item.m_source);
    if (!src || !src->info().m_caps.has(media::capability_t::lazy_thumbnail)) {
        return item.m_thumbnail;
    }
    if (m_lazy_thumbs.size() >= 600) {
        std::erase_if(m_lazy_thumbs, [](const auto& kv) { return !kv.second.m_pending; });
    }
    m_lazy_thumbs.emplace(item.m_locator, lazy_thumb_entry_t{{}, true});
    m_lazy_thumb_queue.push_back(item);
    pump_lazy_thumbnails();
    return item.m_thumbnail;
}

void app_t::pump_lazy_thumbnails() {
    constexpr int k_max_parallel = 3;
    if (m_shutdown_prepared) {
        return;
    }
    while (m_lazy_thumbs_in_flight < k_max_parallel && !m_lazy_thumb_queue.empty()) {
        media_item_t next = std::move(m_lazy_thumb_queue.front());
        m_lazy_thumb_queue.pop_front();
        const std::string locator = next.m_locator;
        ++m_lazy_thumbs_in_flight;
        auto cancel = m_media->resolve_thumbnail(
            std::move(next), [this, alive = m_alive, locator](result_t<std::string> res) {
                if (!*alive) {
                    return;
                }
                m_lazy_thumbs_in_flight = std::max(0, m_lazy_thumbs_in_flight - 1);
                if (const auto it = m_lazy_thumbs.find(locator); it != m_lazy_thumbs.end()) {
                    it->second.m_pending = false;
                    if (res && !res->empty()) {
                        it->second.m_url = std::move(*res);
                        m_thumbnails->get(it->second.m_url);
                    }
                }
                pump_lazy_thumbnails();
            });
        if (m_lazy_thumb_cancels.size() >= 64) {
            m_lazy_thumb_cancels.erase(m_lazy_thumb_cancels.begin(), m_lazy_thumb_cancels.begin() + 32);
        }
        m_lazy_thumb_cancels.push_back(std::move(cancel));
    }
}

void app_t::run_search() {
    auto& s = m_search;
    const std::string query(str::trim(s.m_query));
    if (query.empty()) {
        return;
    }
    if (s.m_cancel) {
        s.m_cancel->cancel();
    }
    s.m_busy = true;
    s.m_error.clear();
    s.m_last_query = query;
    s.m_cancel = m_media->search(s.m_source, query, 20, [this](result_t<std::vector<media_item_t>> results) {
        m_search.m_busy = false;
        if (!results) {
            m_search.m_error = results.error().m_message;
            m_search.m_results.clear();
            return;
        }
        m_search.m_results = std::move(*results);
    });
}

// ---- воспроизведение --------------------------------------------------------------

void app_t::set_volume(double volume) {
    m_settings.m_volume = std::clamp(volume, 0.0, 130.0);
    m_player->set_volume(m_settings.m_volume);
    if (volume > 0) {
        if (m_settings.m_muted) {
            m_settings.m_muted = false;
        }
        if (m_layout.m_shared_muted) {
            m_layout.m_shared_muted = false;
        }
    }
    apply_room_audio();
    m_broadcasts->set_volume(m_settings.m_volume, m_settings.m_muted);
}

void app_t::toggle_mute() {
    // Кнопка звука плеера комнаты: если звук выключен плиткой общего видео, она его включает, а не
    // выключает общий звук ещё и у плиток эфиров.
    if (room_muted()) {
        m_settings.m_muted = false;
        m_layout.m_shared_muted = false;
    } else {
        m_settings.m_muted = true;
    }
    apply_room_audio();
    m_broadcasts->set_volume(m_settings.m_volume, m_settings.m_muted);
}

void app_t::apply_room_audio() {
    // Комната в фоне не звучит: участник смотрит эфиры, а не общее видео.
    const bool muted = room_muted() || m_playback->background();
    if (m_room_muted_applied != muted) {
        m_room_muted_applied = muted;
        m_player->set_muted(muted);
    }
}

media::playback_preferences_t app_t::preferences() const {
    media::playback_preferences_t prefs;
    prefs.m_max_height = m_settings.m_max_height;
    prefs.m_prefer_av1 = m_settings.m_prefer_av1;
    prefs.m_subtitle_language = m_settings.m_subtitle_language;
    return prefs;
}

// ---- сеть ------------------------------------------------------------------------

std::optional<net::socks_proxy_t> app_t::proxy() const {
    if (!m_settings.m_proxy_enabled) {
        return std::nullopt;
    }
    return net::socks_proxy_t::parse(m_settings.m_proxy_url);
}

void app_t::apply_network_settings() {
    if (m_updater) {
        sync_update_proxy();
    }
    if (m_bridge) {
        m_bridge->stop();
        m_bridge.reset();
    }
    const auto p = proxy();
    if (m_settings.m_proxy_enabled && !p) {
        notify("Некорректный адрес SOCKS5-прокси", toast_level_t::warning);
        return;
    }
    if (p) {
        m_bridge = std::make_unique<net::http_socks_bridge_t>(m_net.io(), *p, random_token());
        if (m_bridge->start() == 0) {
            notify("Не удалось запустить локальный мост прокси", toast_level_t::error);
            m_bridge.reset();
        } else {
            log::info(k_log, "proxy {} active, bridge on 127.0.0.1:{}", p->url(), m_bridge->port());
        }
    }
    if (m_streamers && m_room && m_room->in_room() && m_room->server_supports("streamers")) {
        m_streamers->refresh_now(true);
    }
}

media::source_context_t app_t::source_context(const media::source_t& source) const {
    media::source_context_t ctx;
    if (source.info().m_caps.has(media::capability_t::network) && m_settings.proxy_for(source.info().m_id)) {
        ctx.m_proxy = proxy();
    }
    if (source.info().m_caps.has(media::capability_t::auth)) {
        ctx.m_auth_browser = m_settings.m_youtube_auth_browser;
        if (ctx.m_auth_browser == "zen") {
            // Zen основан на Firefox: его cookies читаются как у Firefox, из каталога Zen.
            ctx.m_auth_browser = "firefox";
            ctx.m_auth_profile = path_to_utf8(platform::zen_browser_dir());
        }
    }
    return ctx;
}

std::string app_t::http_proxy_for(const media_item_t& item) const {
    if (!m_bridge || !m_settings.proxy_for(item.m_source)) {
        return {};
    }
    return m_bridge->proxy_url();
}

// ---- зависимости --------------------------------------------------------------------

void app_t::apply_dependency_settings() {
    m_deps->set_custom_ytdlp(utf8_to_path(m_settings.m_ytdlp_path));
    m_deps->set_custom_js_runtime(utf8_to_path(m_settings.m_js_runtime_path));
    m_deps->set_allow_remote_components(m_settings.m_ytdlp_remote_components);
}

void app_t::check_dependencies() {
    if (m_deps_state.m_checking) {
        return;
    }
    m_deps_state.m_checking = true;
    auto* deps = m_deps.get();
    m_pool.submit([this, deps, alive = m_alive, token = m_shutdown_cancel.token()] {
        auto ytdlp = deps->check_ytdlp(token);
        auto js = deps->check_js_runtime(token);
        m_queue.post([this, alive, ytdlp = std::move(ytdlp), js = std::move(js)]() mutable {
            if (!*alive) {
                return;
            }
            m_deps_state.m_ytdlp = std::move(ytdlp);
            m_deps_state.m_js = std::move(js);
            m_deps_state.m_checking = false;
            m_deps_state.m_checked = true;
            if (!m_deps_state.m_ytdlp.m_working) {
                notify("yt-dlp не найден — YouTube и Twitch недоступны. Установите его в настройках.",
                       toast_level_t::warning);
            }
        });
    });
}

void app_t::install_ytdlp() {
    if (m_deps_state.m_installing) {
        return;
    }
    m_deps_state.m_installing = true;
    m_deps_state.m_message = "Загрузка официальной сборки yt-dlp…";
    const auto download_proxy = m_settings.m_proxy_for_downloads ? proxy() : std::nullopt;
    auto* deps = m_deps.get();
    m_pool.submit([this, deps, download_proxy, alive = m_alive, token = m_shutdown_cancel.token()] {
        auto result = deps->install_ytdlp(m_http, download_proxy, token);
        m_queue.post([this, alive, result = std::move(result)]() mutable {
            if (!*alive) {
                return;
            }
            m_deps_state.m_installing = false;
            if (result) {
                m_deps_state.m_message = std::format("Установлен yt-dlp {}", *result);
                notify(m_deps_state.m_message, toast_level_t::success);
            } else {
                m_deps_state.m_message = result.error().m_message;
                notify("Не удалось установить yt-dlp: " + result.error().m_message, toast_level_t::error);
            }
            check_dependencies();
        });
    });
}

void app_t::update_asset_endpoint() {
    const auto& room = *m_room;
    const std::string key = room.in_room() ? std::format("{}|{}|{}|{}|{}", room.server_label(), room.room().m_room_id,
                                                         room.member_id(), room.member_token(), room.is_local())
                                           : std::string();
    if (key == m_asset_endpoint_key) {
        return;
    }
    m_asset_endpoint_key = key;
    client::asset_service_t::endpoint_t endpoint;
    if (room.in_room() && !room.is_local()) {
        endpoint.m_http_base = client::asset_service_t::http_base_from_ws(room.server_label());
        endpoint.m_proxy = m_settings.m_proxy_for_server ? proxy() : std::nullopt;
        endpoint.m_room = room.room().m_room_id;
        endpoint.m_member = room.member_id();
        endpoint.m_token = room.member_token();
    }
    m_assets->set_endpoint(std::move(endpoint));
}

void app_t::upload_background_file(const std::filesystem::path& file) {
    if (m_bg_upload.m_cancel) {
        m_bg_upload.m_cancel->cancel();
    }
    m_bg_upload.m_busy = true;
    m_bg_upload.m_error.clear();
    m_bg_upload.m_origin = path_to_utf8(file.filename());
    update_asset_endpoint();
    m_bg_upload.m_cancel = m_assets->upload_file(file, [this](result_t<client::asset_ref_t> ref) {
        m_bg_upload.m_busy = false;
        if (ref) {
            m_bg_upload.m_result = *ref;
        } else {
            m_bg_upload.m_error = ref.error().m_message;
        }
    });
}

void app_t::upload_background_url(const std::string& url) {
    const std::string trimmed(str::trim(url));
    if (!str::istarts_with(trimmed, "http://") && !str::istarts_with(trimmed, "https://")) {
        m_bg_upload.m_error = "Нужна ссылка http(s)";
        return;
    }
    if (m_bg_upload.m_cancel) {
        m_bg_upload.m_cancel->cancel();
    }
    m_bg_upload.m_busy = true;
    m_bg_upload.m_error.clear();
    m_bg_upload.m_origin = str::truncate_utf8(trimmed, protocol::limits::k_max_origin);
    update_asset_endpoint();
    m_bg_upload.m_cancel = m_assets->upload_url(trimmed, [this](result_t<client::asset_ref_t> ref) {
        m_bg_upload.m_busy = false;
        if (ref) {
            m_bg_upload.m_result = *ref;
        } else {
            m_bg_upload.m_error = ref.error().m_message;
        }
    });
}

void app_t::apply_background(const protocol::background_t& background) {
    m_room->update_settings({{"background", protocol::to_json(background)}});
}

std::string app_t::mpv_version() const {
    return m_player->version();
}

void app_t::build_updater() {
    namespace updater = pshon::updater;
    std::error_code ec;
    const auto executable = std::filesystem::weakly_canonical(updater::current_executable(), ec);
    const auto executable_dir = executable.parent_path();
    const platform::update_layout_t layout = platform::update_layout();
    updater::updater_config_t config;
    config.m_app_name = "PshonHub";
    config.m_current = updater::parse_semver(PH_APP_VERSION).value_or(updater::semver_t{});
    config.m_source.m_repo = PH_UPDATE_REPO;
    config.m_asset_pattern = layout.m_asset_pattern;
    config.m_checksums_asset = "SHA256SUMS";
    config.m_require_checksum = true;
    config.m_download.m_max_size = k_max_update_size;
    config.m_updates_dir = m_paths.m_data / "updates";
    config.m_install_dir = platform::update_install_dir(executable_dir);
    config.m_executable_dir = executable_dir;
    config.m_helper = layout.m_helper;
    config.m_package = layout.m_rules;
    config.m_package.m_verify = platform::update_package_verifier(executable_dir);
    config.m_check_interval = std::chrono::hours(24);
    config.m_client_factory = [holder = m_update_proxy]() -> std::unique_ptr<updater::http_client_i> {
        std::optional<net::socks_proxy_t> proxy;
        {
            std::lock_guard lock(holder->m_mutex);
            proxy = holder->m_proxy;
        }
        return std::make_unique<update::updater_http_client_t>(std::move(proxy), "PshonHub/" PH_APP_VERSION);
    };
    config.m_log = [](updater::log_level_t level, const std::string& text) {
        switch (level) {
        case updater::log_level_t::info: log::info(k_update_log, "{}", text); break;
        case updater::log_level_t::warning: log::warn(k_update_log, "{}", text); break;
        case updater::log_level_t::error: log::error(k_update_log, "{}", text); break;
        }
    };
    m_updater = std::make_unique<updater::update_manager_t>(std::move(config));
    sync_update_proxy();
    m_updater->load_state();
    if (m_updater->ready_version()) {
        m_update_install_on_exit = true;
    }
    m_updater->set_on_event([this, pending = m_update_event_pending, alive = m_alive] {
        if (pending->exchange(true)) {
            return;
        }
        m_queue.post([this, pending, alive] {
            if (!*alive) {
                return;
            }
            pending->store(false);
            on_update_event();
        });
    });
    log::info(k_update_log, "{} {}, {}: {}", PH_UPDATE_REPO, layout.m_asset_pattern,
              m_updater->install_mode_text(m_updater->install_mode()), path_to_utf8(m_updater->config().m_install_dir));
}

void app_t::sync_update_proxy() {
    auto value = m_settings.m_proxy_for_downloads ? proxy() : std::nullopt;
    std::lock_guard lock(m_update_proxy->m_mutex);
    m_update_proxy->m_proxy = std::move(value);
}

bool app_t::update_installable() const {
    const auto mode = m_updater->install_mode();
    return mode == pshon::updater::install_mode_t::portable || mode == pshon::updater::install_mode_t::needs_elevation;
}

void app_t::run_automatic_updates() {
    using pshon::updater::update_policy_t;
    update_policy_t policy = update_policy_t::manual;
    if (m_settings.m_update_check_automatically) {
        policy = m_settings.m_update_download_automatically && update_installable() ? update_policy_t::download
                                                                                     : update_policy_t::notify;
    }
    sync_update_proxy();
    m_updater->run_automatic(policy);
}

bool app_t::update_pending() const {
    using pshon::updater::update_state_t;
    const auto status = m_updater->status();
    if (!status.m_release || status.m_release->m_version <= status.m_current) {
        return false;
    }
    return status.m_state == update_state_t::available || status.m_state == update_state_t::downloading ||
           status.m_state == update_state_t::verifying || status.m_state == update_state_t::ready;
}

void app_t::on_update_event() {
    using pshon::updater::update_state_t;
    const auto status = m_updater->status();
    if (!status.m_release || !status.m_auto) {
        return;
    }
    const std::string& tag = status.m_release->m_tag;
    if (status.m_state == update_state_t::ready && m_update_toast_ready != tag) {
        m_update_toast_ready = tag;
        if (m_settings.m_update_download_automatically) {
            m_update_install_on_exit = true;
            notify(std::format("Обновление PshonHub {} загружено и установится при выходе из приложения", tag),
                   toast_level_t::success);
        } else {
            notify(std::format("Обновление PshonHub {} готово к установке — см. «Настройки → Обновления»", tag),
                   toast_level_t::success);
        }
    } else if (status.m_state == update_state_t::available && m_update_toast_available != tag) {
        m_update_toast_available = tag;
        notify(std::format("Доступна новая версия PshonHub {} — см. «Настройки → Обновления»", tag));
    }
}

std::string app_t::install_update_now() {
    const std::string error = m_updater->launch_installer(pshon::updater::current_process_id(), true, {});
    if (!error.empty()) {
        log::warn(k_update_log, "installer: {}", error);
        return error;
    }
    m_update_installer_started = true;
    m_exit_requested = true;
    return {};
}

void app_t::install_update_on_exit() {
    if (!m_updater || m_update_installer_started || !m_update_install_on_exit || !m_updater->ready_version()) {
        return;
    }
    const std::string error = m_updater->launch_installer(pshon::updater::current_process_id(), false, {});
    if (!error.empty()) {
        log::warn(k_update_log, "installer on exit: {}", error);
        return;
    }
    m_update_installer_started = true;
}

client::stream_action_state_t app_t::stream_action_state(client::stream_action_t action, const std::string& stream_id) const {
    return client::stream_action_state(action, client::stream_action_context(*m_room, *m_broadcasts, stream_id, k_live_built));
}

bool app_t::run_stream_action(client::stream_action_t action, const std::string& stream_id) {
    if (!stream_action_state(action, stream_id).m_enabled) {
        return false;
    }
    switch (action) {
    case client::stream_action_t::watch_here: watch_stream_here(stream_id); break;
    case client::stream_action_t::stop_watching:
        if (const auto* watch = m_broadcasts->find_stream(stream_id)) {
            m_broadcasts->close(watch->id());
        }
        break;
    case client::stream_action_t::show_to_all: play_stream_for_all(stream_id); break;
    case client::stream_action_t::stop: m_room->stream_stop(stream_id); break;
    }
    // Плеер комнаты уходит в фон и возвращается в том же кадре, а не на следующем шаге.
    update_room_presence(time::steady_us());
    return true;
}

void app_t::watch_stream_here(const std::string& stream_id) {
    const auto* info = m_room->stream(stream_id);
    if (!info) {
        return;
    }
    // Плеер комнаты уступает эфир раньше, чем откроется поток плитки: если комната показывает этот
    // же эфир, его поток освобождается и не читается двумя плеерами, а у автора нет второй подписки.
    std::vector<std::string> streams{stream_id};
    for (const auto& w : m_broadcasts->watches()) {
        streams.push_back(w->stream_id());
    }
    m_playback->set_local_streams(std::move(streams));
    m_broadcasts->open(stream_id, info->m_name);
}

void app_t::return_to_room() {
    m_broadcasts->close_all();
    update_room_presence(time::steady_us());
}

bool app_t::detach_broadcast(uint64_t watch) {
    if (!m_broadcasts->find(watch) || !m_layout.detach(client::tile_id_t::broadcast(watch))) {
        return false;
    }
    log::info(k_log, "watch {} moved to a separate window", watch);
    update_room_presence(time::steady_us());
    return true;
}

bool app_t::return_broadcast(uint64_t watch) {
    if (!m_layout.attach(client::tile_id_t::broadcast(watch))) {
        return false;
    }
    log::info(k_log, "watch {} returned to the room layout", watch);
    update_room_presence(time::steady_us());
    return true;
}

void app_t::close_detached(uint64_t watch) {
    if (const auto* w = m_broadcasts->find(watch)) {
        log::info(k_log, "watch {}: separate window closed, stop watching", watch);
        m_broadcasts->close(w->id());
        update_room_presence(time::steady_us());
    }
}

bool app_t::open_stream_detached(const std::string& stream_id) {
    if (const auto* existing = m_broadcasts->find_stream(stream_id)) {
        return detach_broadcast(existing->id());
    }
    if (!run_stream_action(client::stream_action_t::watch_here, stream_id)) {
        return false;
    }
    if (const auto* created = m_broadcasts->find_stream(stream_id)) {
        return detach_broadcast(created->id());
    }
    return false;
}

void app_t::add_shared_tile() {
    m_layout.add_shared();
    update_room_presence(time::steady_us());
}

void app_t::remove_shared_tile() {
    m_layout.remove_shared();
    update_room_presence(time::steady_us());
}

void app_t::set_broadcast_layout_mode(client::broadcast_layout_mode_t mode) {
    if (m_layout.m_mode != mode) {
        m_layout.m_mode = mode;
        save_broadcast_layout();
    }
}

void app_t::restore_broadcast_layout() {
    const std::string& mode = m_settings.m_broadcast_layout;
    m_layout.m_mode = mode == "free"    ? client::broadcast_layout_mode_t::free
                      : mode == "focus" ? client::broadcast_layout_mode_t::focus
                                        : client::broadcast_layout_mode_t::grid;
    std::vector<client::free_place_t> saved;
    for (const auto& p : m_settings.m_broadcast_places) {
        saved.push_back({{p.m_x, p.m_y, p.m_w, p.m_h}, p.m_z, p.m_slot});
    }
    m_layout.restore_saved(std::move(saved));
}

void app_t::save_broadcast_layout() {
    using mode_t = client::broadcast_layout_mode_t;
    m_settings.m_broadcast_layout = m_layout.m_mode == mode_t::free    ? "free"
                                    : m_layout.m_mode == mode_t::focus ? "focus"
                                                                       : "grid";
    m_settings.m_broadcast_places.clear();
    for (const auto& [slot, p] : m_layout.m_saved) {
        m_settings.m_broadcast_places.push_back({slot, p.m_rect.m_x, p.m_rect.m_y, p.m_rect.m_w, p.m_rect.m_h, p.m_z});
    }
    save_settings();
}

void app_t::set_shared_tile_muted(bool muted) {
    m_layout.m_shared_muted = muted;
    apply_room_audio();
}

void app_t::add_own_stream_tile() {
#if PH_HAVE_LIVE
    if (m_live && m_live->state() != client::live_state_t::idle) {
        m_layout.add_own_stream();
        update_room_presence(time::steady_us());
    }
#endif
}

void app_t::remove_own_stream_tile() {
    m_layout.remove_own_stream();
    update_room_presence(time::steady_us());
}

void app_t::set_pip_open(bool open) {
    if (m_pip_open != open) {
        m_pip_open = open;
        update_room_presence(time::steady_us());
    }
}

void app_t::update_room_presence(int64_t now_us) {
    const bool in_room = m_room->in_room();
    if (!in_room) {
        // В новой комнате плиток общего видео и своего эфира нет, пока их не добавят.
        m_layout.remove_shared();
        m_layout.remove_own_stream();
    }
#if PH_HAVE_LIVE
    if (!m_live || m_live->state() == client::live_state_t::idle) {
        m_layout.remove_own_stream();
    }
#else
    m_layout.remove_own_stream();
#endif
    m_layout.sync(m_broadcasts->ids());
    std::vector<std::string> streams;
    for (const auto& w : m_broadcasts->watches()) {
        streams.push_back(w->stream_id());
    }
    m_playback->set_local_streams(std::move(streams));
    // Видимость плитки не управляет сеансом комнаты: без плитки при открытых эфирах плеер комнаты
    // только уходит в фон и остаётся на её шкале, поэтому возврат плитки не перезагружает элемент.
    // Эфиры в отдельных окнах смотрят рядом с комнатой: «Смотреть вместе» показывает её видео как обычно.
    // Открытое окно PiP показывает плеер комнаты, поэтому при открытом PiP комната не уходит в фон.
    m_playback->set_background(in_room && m_layout.has_broadcast_tiles() && !m_layout.has_shared() && !m_pip_open, now_us);
    apply_room_audio();
}

void app_t::play_stream_for_all(const std::string& stream_id) {
    const auto* info = m_room->stream(stream_id);
    if (!info || !m_room->can_edit_queue()) {
        return;
    }
    media_item_t item;
    item.m_source = std::string(protocol::k_live_source);
    item.m_locator = protocol::live_locator(stream_id);
    item.m_title = info->m_name;
    item.m_is_live = true;
    // Эфир будет играть в общем плеере: участник возвращается к комнате (эфиры у себя закрываются).
    return_to_room();
    add_items({item}, m_room->can_control() ? "play" : "next");
}

bool app_t::add_room_streamer(std::string_view input, std::string& error_out) {
    error_out.clear();
    if (!m_room->in_room()) {
        error_out = "Сначала войдите в комнату.";
        return false;
    }
    if (!m_room->server_supports("streamers")) {
        error_out = "Сервер этой комнаты не поддерживает список стримеров.";
        return false;
    }
    if (!m_room->can_edit_queue()) {
        error_out = "Нет прав изменять список стримеров.";
        return false;
    }
    const auto parsed = m_streamer_registry.parse(input);
    if (!parsed) {
        error_out =
            "Поддерживаются ссылки на каналы Twitch (twitch.tv/канал), YouTube (youtube.com/@канал) и Kick "
            "(kick.com/канал).";
        return false;
    }
    const std::string key_channel = str::to_lower(parsed->m_channel);
    for (const auto& existing : m_room->streamers()) {
        if (existing.m_platform == parsed->m_platform && str::to_lower(existing.m_channel) == key_channel) {
            error_out = std::format("Канал «{}» уже есть в списке комнаты.", existing.m_name);
            return false;
        }
    }
    if (m_room->streamers().size() >= protocol::limits::k_max_streamers) {
        error_out = "В комнате уже максимум стримеров.";
        return false;
    }
    protocol::streamer_t s;
    s.m_platform = parsed->m_platform;
    s.m_channel = parsed->m_channel;
    s.m_locator = parsed->m_locator;
    s.m_name = parsed->m_name;
    m_room->streamer_add(s);
    notify(std::format("Стример {} добавлен в комнату", s.m_name), toast_level_t::success);
    return true;
}

void app_t::remove_room_streamer(const std::string& id) {
    if (!m_room->in_room() || !m_room->server_supports("streamers") || !m_room->can_edit_queue()) {
        return;
    }
    for (const auto& s : m_room->streamers()) {
        if (s.m_id == id) {
            m_room->streamer_remove(id);
            notify(std::format("Стример {} удалён из комнаты", s.m_name), toast_level_t::info);
            return;
        }
    }
}

void app_t::queue_streamer(const protocol::streamer_t& streamer, bool play_now) {
    if (!m_room->in_room() || !m_streamers) {
        return;
    }
    const auto* st = m_streamers->status(streamer.m_id);
    if (!st || st->m_state != media::streamer_check_state_t::live) {
        return;
    }
    const std::string display_name = st->m_display_name.empty() ? streamer.m_name : st->m_display_name;
    const auto* provider = m_streamer_registry.find(streamer.m_platform);
    const std::string platform_name = provider ? std::string(provider->display_name()) : streamer.m_platform;

    for (const auto& item : m_room->room().m_queue.m_items) {
        if (m_streamers->matches_queue_item(streamer, item)) {
            if (play_now && m_room->can_control()) {
                m_room->queue_play(item.m_id);
                notify_toast({
                    .m_text = std::format("Переключено на {}", display_name),
                    .m_subtitle = st->m_title,
                    .m_dedup_key = "streamer-queue",
                    .m_level = toast_level_t::info,
                    .m_actions = {{"Смотреть вместе", toast_action_kind_t::go_to_watch, "", true}},
                });
            }
            return;
        }
    }
    if (!m_room->can_edit_queue()) {
        notify("Нет прав добавлять видео в очередь", toast_level_t::warning);
        return;
    }
    const std::string watch_url = !st->m_watch_url.empty() ? st->m_watch_url : streamer.m_locator;
    const bool play_mode = play_now && m_room->can_control();
    add_input(watch_url, play_mode ? "play" : "end");
    notify_toast({
        .m_text = play_mode ? std::format("Запускаем эфир: {}", display_name) : "Добавлено в плейлист",
        .m_subtitle = std::format("{} · {}", display_name, platform_name),
        .m_dedup_key = "streamer-queue",
        .m_level = toast_level_t::success,
        .m_actions = {{"Смотреть вместе", toast_action_kind_t::go_to_watch, "", true}},
    });
}

void app_t::update_broadcasts(int64_t now_us) {
    if (!m_room->in_room()) {
        m_broadcasts->close_all(); // выход из комнаты отпускает все просмотры
    } else if (m_room->state() == client::connection_state_t::connected) {
        // Эфира больше нет в списке комнаты — его плитка закрывается, остальные не трогаются.
        std::vector<std::pair<uint64_t, std::string>> ended;
        for (const auto& w : m_broadcasts->watches()) {
            if (!m_room->stream(w->stream_id())) {
                ended.emplace_back(w->id(), w->title());
            }
        }
        for (const auto& [id, title] : ended) {
            m_broadcasts->close(id);
            notify(std::format("Эфир «{}» завершён", title), toast_level_t::info);
        }
    }
    m_broadcasts->update(now_us);
    update_room_presence(now_us);
}

} // namespace ph::ui
