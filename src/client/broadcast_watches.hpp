#pragma once

#include "client/media_service.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "player/player.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::client {

enum class broadcast_phase_t {
    starting,   // готовится плеер или поток (подключение к автору)
    connecting, // поток есть, ждём первый кадр (и после переподключения)
    playing,
    failed,     // эфир завершён или соединиться не удалось; ждёт закрытия или повтора
};

// Просмотр одного эфира у себя. Личность просмотра — id, выданный при открытии: он не зависит от
// места плитки, её размера и того, главная ли она. Подписка на эфир (соединение с автором в
// live_service_t) живёт, пока просмотр держит поток плеера (playback_request_t::m_feed).
class broadcast_watch_t {
public:
    uint64_t id() const { return m_id; }
    const std::string& stream_id() const { return m_stream; }
    const std::string& title() const { return m_title; }
    broadcast_phase_t phase() const { return m_phase; }
    // Почему кадра нет («Подключение…», «Трансляция завершена»); пусто — показывается видео.
    const std::string& state_text() const { return m_state; }
    bool muted() const { return m_muted; } // звук этой плитки выключен у себя
    double volume() const { return m_volume; } // громкость этого эфира (0..130)
    bool video_enabled() const { return m_video_enabled; }
    // Плеер этого просмотра; nullptr, пока он создаётся в пуле.
    player::player_t* player() const { return m_player.get(); }
    // Поток трансляции (для диагностики); nullptr — ещё не получен.
    const media::playback_request_t* request() const { return m_request ? &*m_request : nullptr; }

private:
    friend class broadcast_watches_t;

    uint64_t m_id = 0;
    std::string m_stream;
    std::string m_title;
    broadcast_phase_t m_phase = broadcast_phase_t::starting;
    std::string m_state = "Подключение…";
    bool m_muted = false;
    double m_volume = 100.0;
    bool m_custom_volume = false;
    bool m_video_enabled = true;
    std::unique_ptr<player::player_t> m_player;
    std::optional<media::playback_request_t> m_request;
    std::shared_ptr<cancel_source_t> m_resolve;
    uint64_t m_feed_generation = 0; // загруженное в плеер поколение потока
    uint64_t m_load_generation = 0;
};

// Просмотры эфиров у себя (раздел «Эфиры»): до k_max_watches одновременно, у каждого свой плеер.
// Отдельно от воспроизведения комнаты (playback_controller_t): команды комнате отсюда не уходят.
// Плееры создаются в пуле (создание mpv — не для GUI-потока) и после закрытия просмотра остаются в
// запасе для следующего: плеер с выводом в OpenGL нужно освобождать при текущем контексте.
// Все методы — в GUI-потоке.
class broadcast_watches_t {
public:
    static constexpr size_t k_max_watches = 2;
    using player_factory_t = std::function<std::unique_ptr<player::player_t>()>;

    broadcast_watches_t(media_service_t& media, worker_pool_t& pool, task_queue_t& main, player_factory_t factory);
    ~broadcast_watches_t();
    broadcast_watches_t(const broadcast_watches_t&) = delete;
    broadcast_watches_t& operator=(const broadcast_watches_t&) = delete;

    // Открыть эфир у себя. Уже открыт — его id; мест нет — nullopt.
    std::optional<uint64_t> open(const std::string& stream_id, const std::string& title);
    // Закрыть просмотр: плеер останавливается, поток отпускается — live_service_t отписывается.
    void close(uint64_t id);
    void close_all();
    // Повторить после сбоя: тот же просмотр (тот же id) заново получает поток.
    void retry(uint64_t id);
    void set_muted(uint64_t id, bool muted);
    // Громкость отдельного эфира (0..130). После изменения регулируется независимо от общей громкости.
    void set_watch_volume(uint64_t id, double volume);
    // Общая громкость приложения: звук плитки = громкость (если её не меняли отдельно), если не
    // выключен ни общий звук, ни звук плитки.
    void set_volume(double volume, bool muted);
    // Видео плиток где-то видно. Нет — видео не декодируется, и автор перестаёт его присылать.
    // Без id — у всех просмотров и у новых; с id — у одного (плитка в комнате и отдельное окно видны
    // по-разному).
    void set_video_enabled(bool enabled);
    void set_video_enabled(uint64_t id, bool enabled);

    bool empty() const { return m_watches.empty(); }
    bool full() const { return m_watches.size() >= k_max_watches; }
    // В порядке открытия; порядок показа — у раскладки (broadcast_layout_t).
    const std::vector<std::unique_ptr<broadcast_watch_t>>& watches() const { return m_watches; }
    std::vector<uint64_t> ids() const;
    const broadcast_watch_t* find(uint64_t id) const;
    const broadcast_watch_t* find_stream(std::string_view stream_id) const;
    // Все плееры, включая запасные (для освобождения вывода видео до уничтожения).
    std::vector<player::player_t*> players() const;

    void update(int64_t now_us);
    int64_t next_wakeup_ms() const;

private:
    broadcast_watch_t* find_mut(uint64_t id);
    void start(broadcast_watch_t& watch);
    void release(broadcast_watch_t& watch);
    void update_watch(broadcast_watch_t& watch, int64_t now_us);
    void apply_audio(broadcast_watch_t& watch);
    void request_player();

    media_service_t& m_media;
    worker_pool_t& m_pool;
    task_queue_t& m_main;
    player_factory_t m_factory;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    std::vector<std::unique_ptr<broadcast_watch_t>> m_watches;
    std::vector<std::unique_ptr<player::player_t>> m_spare;
    int m_players_pending = 0;
    uint64_t m_next_id = 1;
    double m_volume = 100;
    bool m_muted = false;
    bool m_video_enabled = true;
};

} // namespace ph::client
