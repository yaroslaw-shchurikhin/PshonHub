#include "client/playback_controller.hpp"

#include "core/log.hpp"
#include "protocol/codec.hpp"
#include "core/strings.hpp"
#include "core/time.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace ph::client {

using namespace protocol;

namespace {

constexpr std::string_view k_log = "playback";
constexpr int64_t k_report_interval_us = 1'000'000;
constexpr int64_t k_optimistic_timeout_us = 2'500'000;
constexpr int64_t k_buffering_debounce_us = 700'000;
constexpr int64_t k_align_cooldown_us = 1'000'000;
constexpr double k_paused_align_tolerance = 0.25;
constexpr double k_ready_tolerance = 0.6;
constexpr int k_max_retries = 3;
constexpr int k_max_fast_retries = 4;
constexpr int64_t k_fast_retry_step_us = 300'000;
constexpr int64_t k_live_edge_after_pause_us = 10'000'000;
// Перемотка эфира ближе этого к живому краю — возврат «к эфиру»: край у участников различается на
// задержку CDN, и отмотка на пару секунд только рассинхронизировала бы их.
constexpr double k_live_edge_snap = 3.0;
// После возврата видеодорожки mpv подгружает видео с текущей позиции — обычно за доли секунды,
// через медленную сеть дольше. Это время подгрузка не считается буферизацией (не держит комнату).
constexpr int64_t k_video_return_grace_us = 6'000'000;

} // namespace

playback_controller_t::playback_controller_t(room_client_t& room, player::player_t& player, media_service_t& media,
                                             controller_hooks_t hooks)
    : m_room(room), m_player(player), m_media(media), m_hooks(std::move(hooks)) {}

playback_controller_t::~playback_controller_t() {
    if (m_resolve_cancel) {
        m_resolve_cancel->cancel(); // прерывает запущенный yt-dlp
    }
    if (m_prefetch_cancel) {
        m_prefetch_cancel->cancel();
    }
    if (m_segments_cancel) {
        m_segments_cancel->cancel();
    }
}

int64_t playback_controller_t::resolving_ms() const {
    return m_phase == local_phase_t::resolving ? time::steady_ms() - m_resolve_started_ms : 0;
}

bool playback_controller_t::is_live() const {
    if (m_request) {
        return m_request->m_is_live;
    }
    return m_room.room().m_playback.m_is_live;
}

bool playback_controller_t::live_shifted() const {
    if (!is_live()) {
        return false;
    }
    if (m_optimistic && (m_optimistic->m_live_shift || m_optimistic->m_live_edge)) {
        return m_optimistic->m_live_shift;
    }
    return m_room.room().m_playback.m_shifted;
}

bool playback_controller_t::can_seek() const {
    if (!is_live()) {
        return !m_request || m_request->m_seekable;
    }
    return m_request && m_request->m_live_seekable && !m_request->m_feed && m_room.server_supports("live_seek");
}

std::optional<playback_controller_t::live_window_t> playback_controller_t::live_window() const {
    const auto& st = m_player.status();
    if (!is_live() || !can_seek() || !st.m_has_media || st.m_duration <= 0) {
        return std::nullopt;
    }
    live_window_t window{st.m_start_time, st.m_start_time + st.m_duration};
    if (m_request->m_live_window > 0) {
        window.m_start = std::max(window.m_start, window.m_end - m_request->m_live_window);
    }
    return window;
}

double playback_controller_t::duration() const {
    const double from_player = m_player.status().m_duration;
    if (from_player > 0) {
        return from_player;
    }
    if (m_request && m_request->m_duration > 0) {
        return m_request->m_duration;
    }
    const auto* item = m_room.current_item();
    return item ? item->m_duration : 0;
}

double playback_controller_t::expected_position(int64_t server_ms) const {
    const auto& pb = m_room.room().m_playback;
    double pos = pb.m_timeline.position_at(server_ms);
    if (m_optimistic && m_optimistic->m_position) {
        pos = *m_optimistic->m_position;
        if (m_optimistic->m_advancing) {
            pos += static_cast<double>(time::steady_us() - m_optimistic->m_created_us) / 1e6 * pb.m_timeline.m_rate;
        }
    }
    // У эфира позиция — метка времени потока, а длительность — длина окна: ограничивать нечем.
    const double dur = is_live() ? 0.0 : duration();
    return dur > 0 ? std::min(pos, dur) : pos;
}

bool playback_controller_t::desired_paused(int64_t server_ms) const {
    if (m_optimistic && m_optimistic->m_paused) {
        return *m_optimistic->m_paused;
    }
    const auto& pb = m_room.room().m_playback;
    return pb.m_hold != hold_t::none || pb.m_timeline.m_paused || server_ms < pb.m_timeline.m_reference_time;
}

bool playback_controller_t::room_playing() const {
    const auto& pb = m_room.room().m_playback;
    if (m_optimistic && m_optimistic->m_paused) {
        return !*m_optimistic->m_paused;
    }
    return pb.m_hold == hold_t::none && !pb.m_timeline.m_paused;
}

double playback_controller_t::display_position(int64_t now_us) const {
    const auto& st = m_player.status();
    if (st.m_has_media && st.m_started && !st.m_seeking) {
        return st.position_now(now_us);
    }
    return expected_position(m_room.server_now_ms());
}

int64_t playback_controller_t::next_wakeup_ms(int64_t now_us) const {
    int64_t wake = 1000; // отчёт о состоянии раз в секунду
    const auto& pb = m_room.room().m_playback;
    if (m_room.in_room() && pb.m_hold == hold_t::none && !pb.m_timeline.m_paused) {
        const int64_t until_start = pb.m_timeline.m_reference_time - m_room.server_now_ms();
        if (until_start > 0) {
            wake = std::min(wake, until_start);
        } else {
            wake = std::min<int64_t>(wake, 250); // замеры регулятора
        }
    }
    if (m_retry_at_us > 0) {
        wake = std::min(wake, std::max<int64_t>(0, (m_retry_at_us - now_us) / 1000));
    }
    if (m_fast_retry_at_us > 0) {
        wake = std::min(wake, std::max<int64_t>(0, (m_fast_retry_at_us - now_us) / 1000));
    }
    if (m_optimistic) {
        wake = std::min(wake, std::max<int64_t>(0, (m_optimistic->m_until_us - now_us) / 1000));
    }
    return std::max<int64_t>(wake, 1);
}

void playback_controller_t::start_item(const media_item_t& item, int64_t now_us) {
    (void)now_us;
    m_item_id = item.m_id;
    m_item = item;
    m_request.reset();
    m_error.clear();
    m_quality_override.clear();
    m_audio_override.clear();
    m_subtitle_id.clear();
    m_ended_reported = false;
    if (m_segments_cancel) {
        m_segments_cancel->cancel();
    }
    m_segments_item.clear();
    m_segments.clear();
    m_segment_skipped.clear();
    m_retries = 0;
    m_retry_at_us = 0;
    m_fast_retries = 0;
    m_fast_retry_at_us = 0;
    m_optimistic.reset();
    m_drift.reset();
    m_applied_shifted = false;
    m_feed_generation = 0;
    m_feed_paused = false;
    m_player.stop();
    resolve(item, expected_position(m_room.server_now_ms()), false);
}

void playback_controller_t::resolve(const media_item_t& item, double start, bool keep_phase) {
    if (m_resolve_cancel) {
        m_resolve_cancel->cancel();
    }
    m_fast_retry_at_us = 0; // ссылки будут новыми — повтор старых не нужен
    if (!keep_phase) {
        m_phase = local_phase_t::resolving;
    }
    m_resolve_started_ms = time::steady_ms();
    media::playback_preferences_t prefs = m_hooks.m_preferences ? m_hooks.m_preferences() : media::playback_preferences_t{};
    if (!m_quality_override.empty()) {
        prefs.m_quality = m_quality_override;
    }
    if (!m_audio_override.empty()) {
        prefs.m_audio_track = m_audio_override;
    }
    const std::string item_id = item.m_id;
    m_resolve_cancel = m_media.resolve_playback(item, prefs, [this, item_id, start](result_t<media::playback_request_t> r) {
        if (item_id != m_item_id) {
            return;
        }
        if (!r) {
            m_phase = local_phase_t::error;
            m_error = r.error().m_message;
            log::warn(k_log, "cannot resolve {}: {}", item_id, m_error);
            if (m_hooks.m_on_error) {
                m_hooks.m_on_error(m_error);
            }
            return;
        }
        m_request = std::move(*r);
        m_fast_retries = 0;
        if (!m_request->m_placeholder.empty()) {
            m_player.stop();
            m_phase = local_phase_t::ready;
            return;
        }
        if (m_request->m_feed) {
            // Поток загрузится, когда придёт первый опорный кадр (см. update_feed).
            m_request->m_feed->set_audio_only(m_audio_only || !m_window_video);
            m_feed_generation = 0;
            m_phase = local_phase_t::loading;
            return;
        }
        // За время разрешения шкала ушла вперёд — стартуем с актуальной позиции.
        const double now_pos = m_room.in_room() ? expected_position(m_room.server_now_ms()) : start;
        load_request(at_live_edge() ? 0.0 : now_pos);
    });
}

void playback_controller_t::prefetch_next() {
    const auto& items = m_room.room().m_queue.m_items;
    const auto current = std::ranges::find_if(items, [&](const media_item_t& i) { return i.m_id == m_item_id; });
    if (current == items.end() || std::next(current) == items.end()) {
        return;
    }
    const media_item_t& next = *std::next(current);
    if (next.m_id == m_prefetched_id) {
        return;
    }
    m_prefetched_id = next.m_id;
    if (m_prefetch_cancel) {
        m_prefetch_cancel->cancel();
    }
    media::playback_preferences_t prefs = m_hooks.m_preferences ? m_hooks.m_preferences() : media::playback_preferences_t{};
    m_prefetch_cancel = m_media.resolve_playback(next, prefs, [id = next.m_id](result_t<media::playback_request_t> r) {
        if (!r) {
            log::debug(k_log, "prefetch of {} failed: {}", id, r.error().m_message);
        }
    });
}

void playback_controller_t::load_request(double start) {
    if (!m_request || !m_item || !m_request->m_placeholder.empty()) {
        return;
    }
    if (m_request->m_feed) {
        m_request->m_pipe = m_request->m_feed->pipe();
        if (!m_request->m_pipe) {
            return;
        }
        start = 0;
    }
    player::load_options_t options;
    options.m_start = start;
    options.m_paused = true; // снятие паузы — только по шкале комнаты
    m_applied_shifted = live_shifted() && !m_request->m_feed;
    options.m_http_proxy = m_hooks.m_http_proxy_for ? m_hooks.m_http_proxy_for(*m_item) : std::string();
    m_load_generation = m_player.load(*m_request, options);
    m_phase = local_phase_t::loading;
    m_restart_pending = true;
    m_drift.notify_external_seek(time::steady_ms());
    if (!m_subtitle_id.empty()) {
        for (const auto& sub : m_request->m_subtitles) {
            if (sub.m_id == m_subtitle_id) {
                m_player.add_subtitle(sub);
            }
        }
    }
}

void playback_controller_t::schedule_retry(int64_t now_us, const std::string& reason) {
    if (m_retries >= k_max_retries || !m_item) {
        m_phase = local_phase_t::error;
        m_error = reason;
        if (m_hooks.m_on_error) {
            m_hooks.m_on_error(reason);
        }
        return;
    }
    ++m_retries;
    m_retry_at_us = now_us + static_cast<int64_t>(1'000'000) * (1LL << (m_retries - 1));
    m_retry_position = expected_position(m_room.server_now_ms());
    m_phase = local_phase_t::resolving;
    log::info(k_log, "retry {} for {}: {}", m_retries, m_item_id, reason);
}

void playback_controller_t::handle_player_events(int64_t now_us) {
    for (const auto& event : m_player.take_events()) {
        if (event.m_load_generation != m_load_generation) {
            continue;
        }
        switch (event.m_kind) {
        case player::player_event_kind_t::loaded: break;
        case player::player_event_kind_t::restarted:
            if (m_phase == local_phase_t::loading) {
                m_phase = local_phase_t::ready;
                m_restart_pending = false;
                m_retries = 0;
                m_fast_retries = 0;
            }
            break;
        case player::player_event_kind_t::ended:
            // Конец потока трансляции — не конец элемента: её завершение сервер обрабатывает сам.
            if (m_request && m_request->m_feed) {
                break;
            }
            if (!m_ended_reported && m_room.in_room() && room_playing()) {
                m_ended_reported = true;
                m_ended_revision = m_room.room().m_playback.m_revision;
                m_room.item_ended(m_item_id);
            }
            break;
        case player::player_event_kind_t::failed:
            // Истёкшие ссылки и сетевые ошибки — повторное получение потока.
            if (event.m_http_forbidden && m_request && m_fast_retries < k_max_fast_retries) {
                ++m_fast_retries;
                m_fast_retry_at_us = now_us + k_fast_retry_step_us * m_fast_retries;
                m_phase = local_phase_t::loading;
                log::info(k_log, "HTTP 403 for {}, reopening the same stream ({}/{})", m_item_id, m_fast_retries,
                          k_max_fast_retries);
                break;
            }
            if (m_item) {
                m_media.invalidate(*m_item);
            }
            if (event.m_http_forbidden) {
                // Свежие ссылки тоже отклоняются — дело не в истечении, объясняем возможную причину.
                std::string reason = "Сервер видео отказал в доступе к потоку (HTTP 403), повторы не помогли.";
                if (m_request && !m_request->m_access_hint.empty()) {
                    reason += " " + m_request->m_access_hint;
                }
                schedule_retry(now_us, reason);
            } else {
                schedule_retry(now_us, event.m_message.empty() ? "ошибка воспроизведения" : event.m_message);
            }
            break;
        case player::player_event_kind_t::stream_failing:
            // Видео ещё идёт, но дорожка (обычно звук) перестала загружаться: без вмешательства так
            // и осталось бы до перезахода в комнату. Новые ссылки и загрузка с текущей позиции.
            if (m_item && m_retry_at_us == 0) {
                log::info(k_log, "stream of {} keeps failing, fetching new links", m_item_id);
                m_media.invalidate(*m_item);
                schedule_retry(now_us, event.m_message.empty() ? "поток прерывается" : event.m_message);
            }
            break;
        }
    }
}

void playback_controller_t::update(int64_t now_us) {
    m_player.process_events();

    if (!m_room.in_room()) {
        m_room_id.clear();
        if (!m_item_id.empty()) {
            drop_item();
        }
        return;
    }
    // Прямой переход из одной комнаты в другую без leave_room: сбрасываем элемент прошлой комнаты,
    // даже если идентификатор элемента в новой комнате совпал (например, "i1").
    if (m_room.room().m_room_id != m_room_id) {
        if (!m_item_id.empty()) {
            drop_item();
        }
        m_optimistic.reset();
        m_reload_seen = m_room.reload_request().m_serial;
        m_last_report_us = 0;
        m_last_report_revision = -1;
        m_last_report_item.clear();
        m_ended_revision = -1;
        m_room_id = m_room.room().m_room_id;
    }
    // Эфир, открытый у себя плиткой, плеер комнаты не загружает: его поток уже читает плеер плитки.
    const media_item_t* item = m_room.current_item();
    if (item && yields(*item)) {
        item = nullptr;
    }
    if (!item) {
        if (!m_item_id.empty()) {
            drop_item();
        }
        report_status(now_us, false);
        return;
    }
    if (item->m_id != m_item_id) {
        start_item(*item, now_us);
    }
    // До отчёта о состоянии: иначе ушла бы готовность к новой ревизии удержания со старым потоком.
    if (const auto& reload = m_room.reload_request(); reload.m_serial != m_reload_seen) {
        m_reload_seen = reload.m_serial;
        if (reload.m_item_id == m_item_id && m_item) {
            const auto* by = m_room.member(reload.m_by);
            log::info(k_log, "reload of {} requested by {}", m_item_id, reload.m_by);
            if (m_hooks.m_on_notice && reload.m_by != m_room.member_id()) {
                m_hooks.m_on_notice(by ? by->m_name + " перезагружает видео у всех" : "Видео перезагружается у всех");
            }
            retry();
        }
    }

    handle_player_events(now_us);

    if (m_fast_retry_at_us > 0 && now_us >= m_fast_retry_at_us) {
        m_fast_retry_at_us = 0;
        load_request(at_live_edge() ? 0.0 : expected_position(m_room.server_now_ms()));
    }
    if (m_retry_at_us > 0 && now_us >= m_retry_at_us && m_item) {
        m_retry_at_us = 0;
        resolve(*m_item, m_retry_position, true);
    }
    update_feed();

    // Оптимистичное состояние снимается при подтверждении сервером или по таймауту.
    if (m_optimistic && (m_room.room().m_playback.m_revision > m_optimistic->m_base_revision ||
                         now_us > m_optimistic->m_until_us)) {
        m_optimistic.reset();
    }

    const int64_t server_ms = m_room.server_now_ms();
    if (m_phase == local_phase_t::ready || m_phase == local_phase_t::loading) {
        apply_playback(now_us, server_ms);
    }
    if (m_phase == local_phase_t::ready) {
        prefetch_next();
    }
    update_skip_segments(server_ms);

    const auto& st = m_player.status();
    m_diag.m_phase = m_phase;
    m_diag.m_expected = expected_position(server_ms);
    m_diag.m_local = st.position_now(now_us);
    m_diag.m_rate = st.m_speed;
    m_diag.m_seek_compensation = m_drift.seek_compensation();
    m_diag.m_rtt_ms = static_cast<double>(m_room.clock().rtt_us()) / 1000.0;
    m_diag.m_jitter_ms = static_cast<double>(m_room.clock().jitter_us()) / 1000.0;
    m_diag.m_clock_offset_ms = static_cast<double>(m_room.clock().offset_us()) / 1000.0;
    m_diag.m_clock_synced = m_room.clock_synced();
    m_diag.m_live = is_live();
    m_diag.m_cache_seconds = st.m_cache_seconds;
    m_diag.m_retries = m_retries;

    report_status(now_us, false);
}

const std::vector<media::skip_segment_t>& playback_controller_t::skip_segments() const {
    static const std::vector<media::skip_segment_t> k_none;
    return m_room.room().m_settings.m_skip_sponsors && m_segments_item == m_item_id ? m_segments : k_none;
}

const std::vector<media::chapter_t>& playback_controller_t::chapters() const {
    static const std::vector<media::chapter_t> k_none;
    return m_request ? m_request->m_chapters : k_none;
}

// Перематывает один участник: с правом управления и наименьшим id среди подключённых.
// Иначе каждый клиент отправил бы свою перемотку, и комната буферизовалась бы несколько раз.
bool playback_controller_t::is_skip_leader() const {
    const std::string* leader = nullptr;
    for (const auto& member : m_room.room().m_members) {
        const bool controls = member.m_role == protocol::role_t::owner || member.m_perms.m_control;
        if (member.m_connected && controls && (!leader || member.m_id < *leader)) {
            leader = &member.m_id;
        }
    }
    return leader && *leader == m_room.member_id();
}

void playback_controller_t::update_skip_segments(int64_t server_ms) {
    if (!m_room.room().m_settings.m_skip_sponsors || !m_item || is_live()) {
        return;
    }
    if (m_segments_item != m_item_id) {
        m_segments_item = m_item_id;
        m_segments.clear();
        m_segment_skipped.clear();
        if (!m_media.registry().find(m_item->m_source) ||
            !m_media.registry().find(m_item->m_source)->info().m_caps.has(media::capability_t::skip_segments)) {
            return;
        }
        const std::string item_id = m_item_id;
        m_segments_cancel = m_media.skip_segments(*m_item, [this, item_id](result_t<std::vector<media::skip_segment_t>> result) {
            if (item_id != m_item_id) {
                return;
            }
            if (!result) {
                log::info(k_log, "skip segments for {}: {}", item_id, result.error().m_message);
                return;
            }
            m_segments = std::move(*result);
            m_segment_skipped.assign(m_segments.size(), false);
        });
        return;
    }
    if (m_segments.empty() || m_phase != local_phase_t::ready || desired_paused(server_ms) || !can_seek() ||
        !m_room.can_control() || !is_skip_leader()) {
        return;
    }
    const double position = expected_position(server_ms);
    for (size_t i = 0; i < m_segments.size(); ++i) {
        const auto& segment = m_segments[i];
        if (m_segment_skipped[i] || position < segment.m_start || position >= segment.m_end - 0.5) {
            continue;
        }
        m_segment_skipped[i] = true;
        log::info(k_log, "skipping {} segment {:.1f}..{:.1f}", segment.m_category, segment.m_start, segment.m_end);
        seek(segment.m_end);
        if (m_hooks.m_on_notice) {
            const char* what = segment.m_category == "sponsor"     ? "рекламная вставка"
                             : segment.m_category == "selfpromo"   ? "самореклама"
                                                                   : "просьба подписаться";
            m_hooks.m_on_notice(std::format("Пропущено: {}", what));
        }
        break;
    }
}

void playback_controller_t::apply_playback(int64_t now_us, int64_t server_ms) {
    const auto& st = m_player.status();
    if (!st.m_has_media) {
        return;
    }
    const auto& pb = m_room.room().m_playback;
    // Шкала изменилась после отчёта о конце (повтор элемента, перемотка назад) — следующий
    // конец снова нужно сообщить.
    if (m_ended_reported && pb.m_revision != m_ended_revision) {
        m_ended_reported = false;
    }
    const bool paused = desired_paused(server_ms);
    const double expected = expected_position(server_ms);
    const bool live = is_live();

    if (st.m_buffering) {
        if (m_buffering_since_us == 0) {
            m_buffering_since_us = now_us;
        }
    } else {
        m_buffering_since_us = 0;
    }

    if (live && m_request && m_request->m_feed) {
        // Прямая трансляция участника: на паузе (и пока комната ждёт готовности участников) пришедшее не
        // копится в потоке плеера, после неё — заново с опорного кадра.
        if (paused) {
            m_player.set_paused(true);
            // Поток останавливается только после первого кадра: без опорного кадра плеер не покажет
            // ни одного, участник не станет готов, и комната, ждущая готовности, ждала бы его вечно.
            if (st.m_started && !m_feed_paused) {
                m_feed_paused = true;
                m_request->m_feed->set_paused(true);
            }
        } else if (m_feed_paused) {
            m_feed_paused = false;
            m_request->m_feed->set_paused(false);
            m_request->m_feed->resync();
        } else {
            m_player.set_paused(false);
            if (st.m_started && !st.m_paused) {
                const double speed = m_request->m_feed->on_position(now_us, st.position_now(now_us));
                if (std::abs(speed - st.m_speed) > 0.001) {
                    m_player.set_speed(speed);
                }
            }
        }
        m_diag.m_drift = 0;
        m_diag.m_correcting = false;
        return;
    }
    if (live && m_applied_shifted && !live_shifted()) {
        // Комната вернулась «к эфиру»: поток открывается заново без начальной позиции — на живом крае.
        m_paused_since_us = 0;
        load_request(0);
        return;
    }
    if (live && !live_shifted()) {
        // Эфир: синхронизируются только пауза/воспроизведение. После долгой паузы —
        // возврат к «живому» краю переоткрытием потока.
        if (paused) {
            if (!st.m_paused) {
                m_paused_since_us = now_us;
            }
            m_player.set_paused(true);
        } else {
            if (st.m_paused && m_paused_since_us > 0 && now_us - m_paused_since_us > k_live_edge_after_pause_us &&
                m_phase == local_phase_t::ready) {
                m_paused_since_us = 0;
                load_request(0);
                return;
            }
            m_paused_since_us = 0;
            m_player.set_paused(false);
        }
        m_player.set_speed(1.0);
        m_diag.m_drift = 0;
        m_diag.m_correcting = false;
        return;
    }

    if (paused) {
        m_player.set_paused(true);
        m_player.set_speed(pb.m_timeline.m_rate);
        m_drift.reset();
        // На паузе выравниваем позицию по шкале (новичок, перемотка другим участником).
        if (st.stable() && std::abs(st.m_position - expected) > k_paused_align_tolerance &&
            now_us - m_last_align_seek_us > k_align_cooldown_us && can_seek()) {
            m_last_align_seek_us = now_us;
            m_player.seek(expected);
            m_drift.notify_external_seek(now_us / 1000);
        }
        m_diag.m_drift = st.m_position - expected;
        m_diag.m_correcting = false;
        return;
    }

    if (m_phase != local_phase_t::ready) {
        return;
    }
    if (st.m_paused) {
        // Старт: если сильно отстали (догоняем комнату), сначала перематываемся.
        if (std::abs(st.m_position - expected) > m_drift.config().m_seek_threshold && can_seek() &&
            now_us - m_last_align_seek_us > k_align_cooldown_us) {
            m_last_align_seek_us = now_us;
            m_player.seek(expected + m_drift.seek_compensation());
            m_drift.notify_external_seek(now_us / 1000);
        }
        m_player.set_paused(false);
    }

    sync::drift_input_t input;
    input.m_local_position = st.position_now(now_us);
    input.m_expected_position = expected;
    input.m_room_rate = pb.m_timeline.m_rate;
    input.m_playing = true;
    input.m_local_stable = st.stable() && !st.m_paused;
    input.m_seekable = can_seek();
    input.m_now_ms = now_us / 1000;
    const auto decision = m_drift.update(input);
    m_diag.m_drift = decision.m_drift;
    m_diag.m_correcting = decision.m_correcting;
    if (decision.m_action == sync::drift_action_t::seek) {
        ++m_diag.m_correction_seeks;
        log::debug(k_log, "drift {:.3f}s, seeking to {:.3f}", decision.m_drift, decision.m_seek_to);
        m_player.seek(decision.m_seek_to);
        m_player.set_speed(decision.m_rate);
    } else if (decision.m_action == sync::drift_action_t::set_rate) {
        m_player.set_speed(decision.m_rate);
    }
}

member_state_t playback_controller_t::compute_state(int64_t now_us) const {
    const auto& st = m_player.status();
    if (m_phase == local_phase_t::ready && m_request && !m_request->m_placeholder.empty()) {
        return desired_paused(m_room.server_now_ms()) ? member_state_t::ready : member_state_t::playing;
    }
    switch (m_phase) {
    case local_phase_t::idle: return member_state_t::idle;
    case local_phase_t::resolving: return member_state_t::loading;
    case local_phase_t::error: return member_state_t::error;
    case local_phase_t::loading: return member_state_t::loading;
    case local_phase_t::ready: break;
    }
    if (st.m_eof) {
        return member_state_t::ended;
    }
    // Короткие подгрузки после перемотки не останавливают всю комнату.
    if (st.m_buffering && m_buffering_since_us > 0 && now_us - m_buffering_since_us >= k_buffering_debounce_us) {
        const bool video_returning = m_video_enabled_us > 0 && now_us - m_video_enabled_us < k_video_return_grace_us;
        return video_returning ? member_state_t::loading : member_state_t::buffering;
    }
    if (!st.m_started || st.m_seeking) {
        return member_state_t::loading;
    }
    if (st.m_paused) {
        if (!at_live_edge()) {
            const double expected = expected_position(m_room.server_now_ms());
            if (std::abs(st.m_position - expected) > k_ready_tolerance) {
                return member_state_t::loading; // ещё выравниваемся
            }
        }
        return desired_paused(m_room.server_now_ms()) ? member_state_t::ready : member_state_t::paused;
    }
    return member_state_t::playing;
}

void playback_controller_t::report_status(int64_t now_us, bool force) {
    const member_state_t state = compute_state(now_us);
    const auto& pb = m_room.room().m_playback;
    m_diag.m_reported = state;
    const bool changed = state != m_last_reported || pb.m_revision != m_last_report_revision ||
                         pb.m_timeline.m_item_id != m_last_report_item || away() != m_last_report_away;
    if (!force && !changed && now_us - m_last_report_us < k_report_interval_us) {
        return;
    }
    member_status_t status;
    status.m_state = state;
    status.m_item_id = pb.m_timeline.m_item_id;
    status.m_position = std::max(0.0, m_player.status().position_now(now_us));
    status.m_revision = pb.m_revision;
    status.m_rtt_ms = static_cast<int32_t>(m_room.clock().rtt_us() / 1000);
    status.m_drift = m_diag.m_drift;
    if (state == member_state_t::error) {
        status.m_error = str::truncate_utf8(m_error, protocol::limits::k_max_status_error);
    }
    status.m_away = away();
    m_room.send_status(status);
    m_last_reported = state;
    m_last_report_revision = pb.m_revision;
    m_last_report_item = pb.m_timeline.m_item_id;
    m_last_report_away = away();
    m_last_report_us = now_us;
}

// ---- действия пользователя --------------------------------------------------------

void playback_controller_t::toggle_pause() {
    // Комната в фоне или её эфир открыт плиткой: участник её сейчас не смотрит, и пауза (пробел,
    // горячая клавиша) не должна уходить всей комнате. Команды комнате — только из «Смотреть вместе».
    if (!m_room.in_room() || !m_room.can_control() || m_item_id.empty() || away()) {
        return;
    }
    const int64_t now = time::steady_us();
    const bool playing = room_playing();
    if (playing) {
        const double pos = m_player.status().position_now(now);
        m_room.pause(pos);
        // Пауза применяется мгновенно, остальные остановятся на этой же позиции.
        m_optimistic = optimistic_t{m_room.room().m_playback.m_revision, now, now + k_optimistic_timeout_us, true, pos,
                                    false};
        m_player.set_paused(true);
    } else {
        // Старт — только по ответу сервера: он назначит общий момент начала.
        m_room.play(at_live_edge() ? std::nullopt : std::optional<double>(m_player.status().m_position));
    }
}

void playback_controller_t::seek(double position) {
    if (!m_room.in_room() || !m_room.can_control() || !can_seek() || away()) {
        return;
    }
    const bool live = is_live();
    if (live) {
        const auto window = live_window();
        if (!window) {
            return;
        }
        if (position >= window->m_end - k_live_edge_snap) {
            if (live_shifted()) {
                return_to_live();
            }
            return;
        }
        position = std::max(position, window->m_start);
    } else {
        const double dur = duration();
        position = std::clamp(position, 0.0, dur > 0 ? dur : position);
    }
    const int64_t now = time::steady_us();
    const bool playing = room_playing();
    m_room.seek(position);
    m_optimistic = optimistic_t{m_room.room().m_playback.m_revision,
                                now,
                                now + k_optimistic_timeout_us,
                                playing ? std::nullopt : std::optional<bool>(true),
                                position,
                                playing,
                                live};
    m_applied_shifted = live;
    m_player.seek(position);
    m_drift.notify_external_seek(now / 1000);
}

void playback_controller_t::seek_relative(double delta) {
    seek(display_position(time::steady_us()) + delta);
}

void playback_controller_t::set_rate(double rate) {
    if (m_room.in_room() && m_room.can_control() && !is_live()) {
        m_room.set_rate(rate);
    }
}

void playback_controller_t::next() {
    if (m_room.in_room() && m_room.can_control()) {
        m_room.queue_next();
    }
}

void playback_controller_t::retry() {
    if (m_item) {
        m_retries = 0;
        m_fast_retries = 0;
        m_fast_retry_at_us = 0;
        m_media.invalidate(*m_item);
        resolve(*m_item, expected_position(m_room.server_now_ms()), false);
    }
}

void playback_controller_t::return_to_live() {
    if (m_request && m_request->m_feed) {
        m_request->m_feed->resync();
        return;
    }
    if (is_live() && m_request) {
        if (live_shifted()) {
            // Отмотанный эфир — общий для комнаты: «К эфиру» возвращает к живому краю всех.
            if (!m_room.in_room() || !m_room.can_control() || away()) {
                return;
            }
            m_room.seek_live_edge();
            const int64_t now = time::steady_us();
            m_optimistic = optimistic_t{.m_base_revision = m_room.room().m_playback.m_revision,
                                        .m_created_us = now,
                                        .m_until_us = now + k_optimistic_timeout_us,
                                        .m_live_edge = true};
        }
        load_request(0);
    }
}

void playback_controller_t::select_quality(const std::string& quality_id) {
    if (!m_item || quality_id == (m_request ? m_request->m_selected_quality : std::string())) {
        return;
    }
    m_quality_override = quality_id;
    resolve(*m_item, expected_position(m_room.server_now_ms()), true);
}

void playback_controller_t::select_audio(const std::string& audio_id) {
    if (!m_item) {
        return;
    }
    m_audio_override = audio_id;
    resolve(*m_item, expected_position(m_room.server_now_ms()), true);
}

void playback_controller_t::set_audio_only(bool audio_only, int64_t now_us) {
    m_audio_only = audio_only;
    apply_video(now_us);
}

void playback_controller_t::set_video_enabled(bool window_video, int64_t now_us) {
    m_window_video = window_video;
    apply_video(now_us);
}

void playback_controller_t::apply_video(int64_t now_us) {
    const bool enabled = m_window_video && !m_audio_only && !m_background;
    if (m_player.status().m_video_enabled == enabled) {
        return;
    }
    m_player.set_video_enabled(enabled);
    // Трансляция: видео не нужно — отправитель перестаёт его присылать (и кодировать, если
    // больше никому не нужно).
    if (m_request && m_request->m_feed) {
        m_request->m_feed->set_audio_only(!enabled);
    }
    if (enabled) {
        m_video_enabled_us = now_us;
        m_drift.notify_external_seek(now_us / 1000);
    }
}

void playback_controller_t::select_subtitle(const std::string& subtitle_id) {
    m_subtitle_id = subtitle_id;
    if (subtitle_id.empty()) {
        m_player.set_subtitle_track(0);
        return;
    }
    if (!m_request) {
        return;
    }
    for (const auto& sub : m_request->m_subtitles) {
        if (sub.m_id == subtitle_id) {
            m_player.add_subtitle(sub);
            return;
        }
    }
}

void playback_controller_t::update_feed() {
    if (!m_request || !m_request->m_feed) {
        return;
    }
    auto& feed = *m_request->m_feed;
    if (feed.failed()) {
        if (m_phase != local_phase_t::error) {
            m_phase = local_phase_t::error;
            m_error = feed.state_text();
            m_player.stop();
        }
        return;
    }
    const uint64_t generation = feed.generation();
    if (generation != 0 && generation != m_feed_generation) {
        m_feed_generation = generation;
        load_request(0);
        if (!m_feed_paused) {
            m_player.set_paused(false);
        }
    }
}

void playback_controller_t::set_background(bool background, int64_t now_us) {
    if (background == m_background) {
        return;
    }
    // Элемент не перезагружается: плеер остаётся на шкале комнаты, меняется только вывод видео
    // и то, что сообщается комнате.
    m_background = background;
    apply_video(now_us);
}

void playback_controller_t::set_local_streams(std::vector<std::string> streams) {
    m_local_streams = std::move(streams);
    // Поток отпускается сразу, а не на следующем шаге: плитка может запросить его в этом же кадре.
    if (m_item && yields(*m_item)) {
        drop_item();
    }
}

bool playback_controller_t::yields(const media_item_t& item) const {
    if (m_local_streams.empty()) {
        return false;
    }
    const auto stream = protocol::parse_live_locator(item.m_locator);
    return stream && std::ranges::find(m_local_streams, *stream) != m_local_streams.end();
}

bool playback_controller_t::yielded() const {
    const auto* item = m_room.in_room() ? m_room.current_item() : nullptr;
    return item && yields(*item);
}

void playback_controller_t::drop_item() {
    m_item_id.clear();
    m_item.reset();
    m_request.reset();
    if (m_resolve_cancel) {
        m_resolve_cancel->cancel();
    }
    m_player.stop();
    m_phase = local_phase_t::idle;
}

} // namespace ph::client
