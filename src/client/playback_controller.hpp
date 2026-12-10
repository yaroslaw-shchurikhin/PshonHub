#pragma once

#include "client/media_service.hpp"
#include "client/room_client.hpp"
#include "player/player.hpp"
#include "sync/drift_controller.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ph::client {

enum class local_phase_t { idle, resolving, loading, ready, error };

struct sync_diagnostics_t {
    local_phase_t m_phase = local_phase_t::idle;
    protocol::member_state_t m_reported = protocol::member_state_t::idle;
    double m_expected = 0;
    double m_local = 0;
    double m_drift = 0;
    double m_rate = 1.0;
    bool m_correcting = false;
    int m_correction_seeks = 0;
    double m_seek_compensation = 0;
    double m_rtt_ms = 0;
    double m_jitter_ms = 0;
    double m_clock_offset_ms = 0;
    bool m_clock_synced = false;
    bool m_live = false;
    double m_cache_seconds = 0;
    int m_retries = 0;
};

struct controller_hooks_t {
    std::function<media::playback_preferences_t()> m_preferences;
    std::function<std::string(const media_item_t&)> m_http_proxy_for; // URL HTTP-моста или пусто
    std::function<void(const std::string& message)> m_on_error;
    std::function<void(const std::string& message)> m_on_notice; // необязательно
};

// Клиентская сторона синхронизации. Связывает зеркало состояния комнаты, модуль-источник
// и плеер: загружает текущий элемент, выравнивает позицию по шкале комнаты, корректирует
// рассинхронизацию и сообщает своё состояние серверу. Вызывается в GUI-потоке.
class playback_controller_t {
public:
    playback_controller_t(room_client_t& room, player::player_t& player, media_service_t& media,
                          controller_hooks_t hooks);
    ~playback_controller_t();

    void update(int64_t now_us);
    // Через сколько мс контроллеру нужно снова получить update (запланированный старт и т.п.).
    int64_t next_wakeup_ms(int64_t now_us) const;

    // Действия пользователя.
    void toggle_pause();
    void seek(double position);
    void seek_relative(double delta);
    void set_rate(double rate);
    void next();
    void retry();
    void return_to_live();

    // Локальные предпочтения (не синхронизируются).
    void select_quality(const std::string& quality_id);
    void select_audio(const std::string& audio_id);
    void select_subtitle(const std::string& subtitle_id); // пусто — выключить
    // Видео не видно (окно свёрнуто) — не декодировать его. При возврате видео mpv дозагружает
    // его с текущей позиции; эта короткая подгрузка не должна останавливать всю комнату.
    void set_video_enabled(bool enabled, int64_t now_us);
    // Только звук по выбору пользователя: видео не декодируется, трансляция его не присылает.
    void set_audio_only(bool audio_only, int64_t now_us);
    bool audio_only() const { return m_audio_only; }
    void set_sync_config(const sync::drift_config_t& config) { m_drift.set_config(config); }
    // Комната «в фоне»: участник смотрит эфиры у себя без плитки общего видео. Элемент комнаты
    // остаётся загруженным и идёт по её шкале (сеанс не перезапускается), но видео не декодируется,
    // участник сообщает «отошёл» и не задерживает остальных, пауза и перемотка комнате не отправляются.
    // Звук в это время выключает app_t. false — плитка общего видео снова показывает тот же плеер.
    void set_background(bool background, int64_t now_us);
    bool background() const { return m_background; }
    // Эфиры, открытые у себя плитками (id эфиров). Если элемент комнаты — один из них, плеер комнаты
    // его не загружает (и отпускает уже загруженный сразу): один поток эфира не читают два плеера, и
    // у автора нет второй подписки этого зрителя. Участник для комнаты в это время «отошёл».
    void set_local_streams(std::vector<std::string> streams);
    // Элемент комнаты — эфир, открытый у себя плиткой: плеер комнаты его не играет.
    bool yielded() const;
    bool away() const { return m_background || yielded(); }

    local_phase_t phase() const { return m_phase; }
    const std::string& error() const { return m_error; }
    // Сколько длится текущее получение потока (для индикации в интерфейсе).
    int64_t resolving_ms() const;
    const media::playback_request_t* request() const { return m_request ? &*m_request : nullptr; }
    const std::string& current_subtitle() const { return m_subtitle_id; }
    const sync_diagnostics_t& diagnostics() const { return m_diag; }
    bool is_live() const;
    // Эфир отмотан назад для всей комнаты (или своя перемотка эфира ещё ждёт ответа сервера):
    // позиция синхронизируется, как у видео (ADR 0031).
    bool live_shifted() const;
    bool can_seek() const;
    // Окно перемотки эфира в метках времени потока (как позиции плеера); nullopt — эфир не перематывается.
    struct live_window_t {
        double m_start = 0;
        double m_end = 0; // живой край
    };
    std::optional<live_window_t> live_window() const;
    double display_position(int64_t now_us) const;
    double duration() const;
    bool room_playing() const;
    // Отрезки, которые комната пропускает (если это включено в комнате), и главы текущего видео.
    const std::vector<media::skip_segment_t>& skip_segments() const;
    const std::vector<media::chapter_t>& chapters() const;

private:
    void start_item(const media_item_t& item, int64_t now_us);
    void resolve(const media_item_t& item, double start, bool keep_phase);
    void load_request(double start);
    void handle_player_events(int64_t now_us);
    void apply_playback(int64_t now_us, int64_t server_ms);
    void report_status(int64_t now_us, bool force);
    protocol::member_state_t compute_state(int64_t now_us) const;
    double expected_position(int64_t server_ms) const;
    bool desired_paused(int64_t server_ms) const;
    void schedule_retry(int64_t now_us, const std::string& reason);
    void prefetch_next();
    void update_feed();
    void drop_item();
    void apply_video(int64_t now_us);
    bool yields(const media_item_t& item) const;
    void update_skip_segments(int64_t server_ms);
    bool is_skip_leader() const;
    bool at_live_edge() const { return is_live() && !live_shifted(); }

    room_client_t& m_room;
    player::player_t& m_player;
    media_service_t& m_media;
    controller_hooks_t m_hooks;
    sync::drift_controller_t m_drift;

    std::string m_room_id;
    std::string m_item_id;
    std::optional<media_item_t> m_item;
    std::optional<media::playback_request_t> m_request;
    std::shared_ptr<cancel_source_t> m_resolve_cancel;
    // Сведения о следующем элементе очереди запрашиваются заранее (yt-dlp — секунды),
    // чтобы переход к нему начинался сразу. Результат остаётся в кэше источника.
    std::shared_ptr<cancel_source_t> m_prefetch_cancel;
    std::string m_prefetched_id;
    // Отрезки для пропуска текущего элемента (запрашиваются, только если пропуск включён в комнате).
    std::shared_ptr<cancel_source_t> m_segments_cancel;
    std::string m_segments_item;              // для какого элемента запрошены
    std::vector<media::skip_segment_t> m_segments;
    std::vector<bool> m_segment_skipped;      // уже пропущен (повторно не перематываем)
    uint64_t m_load_generation = 0;
    int64_t m_resolve_started_ms = 0;
    local_phase_t m_phase = local_phase_t::idle;
    std::string m_error;
    std::string m_quality_override;
    std::string m_audio_override;
    std::string m_subtitle_id;
    bool m_restart_pending = false; // ждём первого кадра после загрузки
    bool m_background = false;
    std::vector<std::string> m_local_streams;
    uint64_t m_feed_generation = 0; // загруженный поток прямой трансляции
    bool m_feed_paused = false;
    bool m_audio_only = false;
    bool m_window_video = true; // видео где-то видно (окно не свёрнуто)

    // Оптимистичное локальное состояние до подтверждения сервером.
    struct optimistic_t {
        int64_t m_base_revision = 0;
        int64_t m_created_us = 0;
        int64_t m_until_us = 0;
        std::optional<bool> m_paused;    // nullopt — состояние паузы берётся из шкалы комнаты
        std::optional<double> m_position;
        bool m_advancing = false;        // позиция идёт (перемотка во время воспроизведения)
        bool m_live_shift = false;       // перемотка эфира: он уже отмотан, не дожидаясь сервера
        bool m_live_edge = false;        // «К эфиру»: уже на живом крае, не дожидаясь сервера
    };
    std::optional<optimistic_t> m_optimistic;

    int64_t m_last_align_seek_us = 0;
    int64_t m_buffering_since_us = 0;
    int64_t m_paused_since_us = 0;
    // Загруженный поток эфира открыт с позиции отмотанного эфира (а не на живом крае).
    bool m_applied_shifted = false;
    bool m_ended_reported = false;
    int64_t m_ended_revision = -1; // ревизия шкалы, при которой отправлен item_ended
    int m_retries = 0;
    int64_t m_retry_at_us = 0;
    double m_retry_position = 0;
    // Быстрые повторы при HTTP 403: тот же поток открывается заново без запроса к источнику.
    // Некоторые серверы VPN YouTube отклоняет выборочно — повтор через долю секунды часто проходит,
    // а новое получение ссылок занимает секунды.
    int m_fast_retries = 0;
    int64_t m_fast_retry_at_us = 0;

    uint64_t m_reload_seen = 0; // последний обработанный запрос «Перезагрузить у всех»
    int64_t m_video_enabled_us = 0; // когда видео вернули (подгрузка после этого — не буферизация)

    protocol::member_state_t m_last_reported = protocol::member_state_t::idle;
    int64_t m_last_report_revision = -1;
    std::string m_last_report_item;
    bool m_last_report_away = false;
    int64_t m_last_report_us = 0;

    sync_diagnostics_t m_diag;
};

} // namespace ph::client
