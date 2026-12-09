#include "client/broadcast_watches.hpp"

#include "core/log.hpp"
#include "protocol/codec.hpp"

#include <algorithm>
#include <cmath>

namespace ph::client {

namespace {

constexpr std::string_view k_log = "broadcasts";
constexpr int64_t k_tick_ms = 50; // регулятор задержки трансляции получает позицию плеера

media_item_t stream_item(const std::string& stream_id, const std::string& title) {
    media_item_t item;
    item.m_id = "live:" + stream_id;
    item.m_source = std::string(protocol::k_live_source);
    item.m_locator = protocol::live_locator(stream_id);
    item.m_title = title;
    item.m_is_live = true;
    return item;
}

} // namespace

broadcast_watches_t::broadcast_watches_t(media_service_t& media, worker_pool_t& pool, task_queue_t& main,
                                         player_factory_t factory)
    : m_media(media), m_pool(pool), m_main(main), m_factory(std::move(factory)) {}

broadcast_watches_t::~broadcast_watches_t() {
    *m_alive = false;
    close_all();
}

std::optional<uint64_t> broadcast_watches_t::open(const std::string& stream_id, const std::string& title) {
    if (const auto* existing = find_stream(stream_id)) {
        return existing->id();
    }
    if (full()) {
        return std::nullopt;
    }
    auto watch = std::make_unique<broadcast_watch_t>();
    watch->m_id = m_next_id++;
    watch->m_stream = stream_id;
    watch->m_title = title;
    watch->m_volume = m_volume;
    watch->m_video_enabled = m_video_enabled;
    auto& ref = *watch;
    m_watches.push_back(std::move(watch));
    log::info(k_log, "watch {} opened for stream {}", ref.m_id, stream_id);
    start(ref);
    request_player();
    return ref.m_id;
}

void broadcast_watches_t::start(broadcast_watch_t& watch) {
    if (watch.m_resolve) {
        watch.m_resolve->cancel();
    }
    watch.m_request.reset();
    watch.m_feed_generation = 0;
    watch.m_phase = broadcast_phase_t::starting;
    watch.m_state = "Подключение…";
    if (watch.m_player) {
        watch.m_player->stop();
    }
    const uint64_t id = watch.m_id;
    watch.m_resolve = m_media.resolve_playback(stream_item(watch.m_stream, watch.m_title), {},
                                               [this, alive = m_alive, id](result_t<media::playback_request_t> r) {
        if (!*alive) {
            return;
        }
        auto* w = find_mut(id);
        if (!w) {
            return;
        }
        w->m_resolve.reset();
        if (!r) {
            w->m_phase = broadcast_phase_t::failed;
            w->m_state = r.error().m_message;
            log::warn(k_log, "watch {}: {}", id, w->m_state);
            return;
        }
        if (!r->m_placeholder.empty() || !r->m_feed) {
            w->m_phase = broadcast_phase_t::failed;
            w->m_state = r->m_placeholder.empty() ? std::string("Эфир недоступен") : r->m_placeholder;
            return;
        }
        w->m_request = std::move(*r);
        w->m_request->m_feed->set_audio_only(!w->m_video_enabled);
    });
}

void broadcast_watches_t::request_player() {
    // Плеер нужен каждому просмотру; запасные и уже создаваемые учитываются.
    const auto without = std::ranges::count_if(m_watches, [](const auto& w) { return !w->m_player; });
    while (static_cast<int>(m_spare.size()) + m_players_pending < without) {
        ++m_players_pending;
        m_pool.submit([this, alive = m_alive, &main = m_main, factory = m_factory] {
            // Задачи очереди копируемые: плеер передаётся через общий держатель и забирается в GUI-потоке.
            auto holder = std::make_shared<std::unique_ptr<player::player_t>>(factory ? factory() : nullptr);
            main.post([this, alive, holder] {
                if (!*alive) {
                    return;
                }
                --m_players_pending;
                if (!*holder) {
                    log::error(k_log, "cannot create a player for a broadcast");
                    for (auto& w : m_watches) {
                        if (!w->m_player) {
                            w->m_phase = broadcast_phase_t::failed;
                            w->m_state = "Не удалось создать плеер";
                        }
                    }
                    return;
                }
                m_spare.push_back(std::move(*holder));
            });
        });
    }
}

void broadcast_watches_t::release(broadcast_watch_t& watch) {
    if (watch.m_resolve) {
        watch.m_resolve->cancel();
        watch.m_resolve.reset();
    }
    // Поток отпускается вместе с запросом: live_service_t на следующем шаге отписывается от эфира.
    watch.m_request.reset();
    if (watch.m_player) {
        watch.m_player->stop();
        watch.m_player->set_muted(true);
        m_spare.push_back(std::move(watch.m_player));
    }
}

void broadcast_watches_t::close(uint64_t id) {
    const auto it = std::ranges::find_if(m_watches, [&](const auto& w) { return w->m_id == id; });
    if (it == m_watches.end()) {
        return;
    }
    log::info(k_log, "watch {} closed (stream {})", id, (*it)->m_stream);
    release(**it);
    m_watches.erase(it);
}

void broadcast_watches_t::close_all() {
    while (!m_watches.empty()) {
        close(m_watches.front()->m_id);
    }
}

void broadcast_watches_t::retry(uint64_t id) {
    if (auto* w = find_mut(id)) {
        log::info(k_log, "watch {}: retry", id);
        start(*w);
    }
}

void broadcast_watches_t::set_muted(uint64_t id, bool muted) {
    if (auto* w = find_mut(id)) {
        w->m_muted = muted;
        apply_audio(*w);
    }
}

void broadcast_watches_t::set_watch_volume(uint64_t id, double volume) {
    if (auto* w = find_mut(id)) {
        w->m_volume = std::clamp(volume, 0.0, 130.0);
        w->m_custom_volume = true;
        if (w->m_muted && w->m_volume > 0.0) {
            w->m_muted = false;
        }
        apply_audio(*w);
    }
}

void broadcast_watches_t::set_volume(double volume, bool muted) {
    m_volume = volume;
    m_muted = muted;
    for (auto& w : m_watches) {
        if (!w->m_custom_volume) {
            w->m_volume = volume;
        }
        apply_audio(*w);
    }
}

void broadcast_watches_t::apply_audio(broadcast_watch_t& watch) {
    if (watch.m_player) {
        watch.m_player->set_volume(watch.m_volume);
        watch.m_player->set_muted(m_muted || watch.m_muted);
    }
}

void broadcast_watches_t::set_video_enabled(bool enabled) {
    m_video_enabled = enabled;
    for (auto& w : m_watches) {
        set_video_enabled(w->m_id, enabled);
    }
}

void broadcast_watches_t::set_video_enabled(uint64_t id, bool enabled) {
    auto* w = find_mut(id);
    if (!w || w->m_video_enabled == enabled) {
        return;
    }
    w->m_video_enabled = enabled;
    if (w->m_player) {
        w->m_player->set_video_enabled(enabled);
    }
    if (w->m_request && w->m_request->m_feed) {
        w->m_request->m_feed->set_audio_only(!enabled);
    }
}

std::vector<uint64_t> broadcast_watches_t::ids() const {
    std::vector<uint64_t> out;
    for (const auto& w : m_watches) {
        out.push_back(w->m_id);
    }
    return out;
}

const broadcast_watch_t* broadcast_watches_t::find(uint64_t id) const {
    const auto it = std::ranges::find_if(m_watches, [&](const auto& w) { return w->m_id == id; });
    return it == m_watches.end() ? nullptr : it->get();
}

broadcast_watch_t* broadcast_watches_t::find_mut(uint64_t id) {
    const auto it = std::ranges::find_if(m_watches, [&](const auto& w) { return w->m_id == id; });
    return it == m_watches.end() ? nullptr : it->get();
}

const broadcast_watch_t* broadcast_watches_t::find_stream(std::string_view stream_id) const {
    const auto it = std::ranges::find_if(m_watches, [&](const auto& w) { return w->m_stream == stream_id; });
    return it == m_watches.end() ? nullptr : it->get();
}

std::vector<player::player_t*> broadcast_watches_t::players() const {
    std::vector<player::player_t*> out;
    for (const auto& w : m_watches) {
        if (w->m_player) {
            out.push_back(w->m_player.get());
        }
    }
    for (const auto& p : m_spare) {
        out.push_back(p.get());
    }
    return out;
}

void broadcast_watches_t::update(int64_t now_us) {
    for (auto& p : m_spare) {
        p->process_events();
        p->take_events();
    }
    for (auto& w : m_watches) {
        update_watch(*w, now_us);
    }
}

void broadcast_watches_t::update_watch(broadcast_watch_t& watch, int64_t now_us) {
    if (!watch.m_player) {
        if (m_spare.empty()) {
            if (watch.m_phase != broadcast_phase_t::failed) {
                request_player();
            }
            return;
        }
        watch.m_player = std::move(m_spare.back());
        m_spare.pop_back();
        watch.m_player->set_video_enabled(watch.m_video_enabled);
        apply_audio(watch);
    }
    auto& player = *watch.m_player;
    player.process_events();
    for (const auto& event : player.take_events()) {
        if (event.m_load_generation != watch.m_load_generation || !watch.m_request) {
            continue;
        }
        if (event.m_kind == player::player_event_kind_t::failed) {
            // Плеер не прочитал поток (например, оборвался посередине кадра): новый с опорного кадра.
            log::info(k_log, "watch {}: player failed ({}), restarting from a keyframe", watch.m_id, event.m_message);
            watch.m_feed_generation = 0;
            watch.m_request->m_feed->resync();
        }
    }
    if (watch.m_phase == broadcast_phase_t::failed || !watch.m_request) {
        return;
    }
    auto& feed = *watch.m_request->m_feed;
    if (feed.failed()) {
        watch.m_phase = broadcast_phase_t::failed;
        watch.m_state = feed.state_text();
        player.stop();
        log::info(k_log, "watch {}: {}", watch.m_id, watch.m_state);
        return;
    }
    const uint64_t generation = feed.generation();
    if (generation == 0) {
        // Соединения ещё нет или оно переподключается: последний кадр не показываем как живой.
        watch.m_phase = watch.m_feed_generation == 0 ? broadcast_phase_t::starting : broadcast_phase_t::connecting;
        const std::string text = feed.state_text();
        watch.m_state = !text.empty() ? text : watch.m_feed_generation == 0 ? "Ожидание первого кадра…" : "Переподключение…";
        return;
    }
    if (generation != watch.m_feed_generation) {
        watch.m_request->m_pipe = feed.pipe();
        if (!watch.m_request->m_pipe) {
            return;
        }
        watch.m_feed_generation = generation;
        player::load_options_t options;
        options.m_paused = false;
        watch.m_load_generation = player.load(*watch.m_request, options);
        watch.m_phase = broadcast_phase_t::connecting;
        watch.m_state = "Ожидание первого кадра…";
        apply_audio(watch);
        return;
    }
    const auto& st = player.status();
    if (st.m_load_generation != watch.m_load_generation || !st.m_has_media || !st.m_started) {
        return;
    }
    if (watch.m_phase != broadcast_phase_t::playing) {
        watch.m_phase = broadcast_phase_t::playing;
        watch.m_state.clear();
    }
    if (st.m_paused) {
        player.set_paused(false);
        return;
    }
    // Малая задержка: регулятор трансляции подбирает скорость по позиции плеера.
    const double speed = feed.on_position(now_us, st.position_now(now_us));
    if (std::abs(speed - st.m_speed) > 0.001) {
        player.set_speed(speed);
    }
}

int64_t broadcast_watches_t::next_wakeup_ms() const {
    return m_watches.empty() ? 1000 : k_tick_ms;
}

} // namespace ph::client
