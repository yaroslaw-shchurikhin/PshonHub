#pragma once

#include "core/cancel.hpp"
#include "core/media_item.hpp"
#include "core/result.hpp"
#include "media/byte_pipe.hpp"
#include "net/proxy.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::media {

// Возможности модуля-источника. Интерфейс включает элементы управления по этим флагам,
// а не по идентификатору источника.
enum class capability_t : uint32_t {
    search = 1u << 0,
    metadata = 1u << 1,
    playlists = 1u << 2,
    live = 1u << 3,
    seek = 1u << 4,
    quality = 1u << 5,
    audio_tracks = 1u << 6,
    subtitles = 1u << 7,
    auth = 1u << 8,
    network = 1u << 9,      // работает через сеть (к нему применим прокси)
    local_files = 1u << 10, // контент должен быть у каждого участника локально
    skip_segments = 1u << 11, // отрезки для пропуска (рекламные вставки и т. п.), см. skip_segments()
    lazy_thumbnail = 1u << 12, // уточнённый кадр отдельного элемента (превью конкретной серии), см. resolve_thumbnail()
};

class capabilities_t {
public:
    constexpr capabilities_t() = default;
    constexpr capabilities_t(std::initializer_list<capability_t> list) {
        for (const auto c : list) {
            m_bits |= static_cast<uint32_t>(c);
        }
    }
    constexpr bool has(capability_t c) const { return (m_bits & static_cast<uint32_t>(c)) != 0; }

private:
    uint32_t m_bits = 0;
};

struct source_info_t {
    std::string m_id;           // стабильный идентификатор, передаётся в протоколе
    std::string m_display_name;
    capabilities_t m_caps;
    std::string m_input_hint;   // подсказка для поля ввода ссылки
};

struct quality_option_t {
    std::string m_id;    // значение для playback_preferences_t::m_quality
    std::string m_label; // "1080p60", "720p", "Авто"
    int m_height = 0;
};

struct track_option_t {
    std::string m_id;
    std::string m_label;
    std::string m_language;
    // Для внешних аудиодорожек (локальных или P2P): URL/путь для загрузки по запросу через audio-add.
    // Пусто для дорожек, требующих повторного resolve_playback (например, разные потоки YouTube).
    std::string m_url;
};

struct subtitle_option_t {
    std::string m_id;
    std::string m_label;
    std::string m_language;
    std::string m_url;
    bool m_automatic = false;
};

// Глава видео (по данным площадки).
struct chapter_t {
    double m_start = 0;
    double m_end = 0;
    std::string m_title;
    bool operator==(const chapter_t&) const = default;
};

// Отрезок, который комната пропускает (рекламная вставка, напоминание подписаться и т. п.).
struct skip_segment_t {
    double m_start = 0;
    double m_end = 0;
    std::string m_category; // "sponsor", "selfpromo", "interaction"
    bool operator==(const skip_segment_t&) const = default;
};

enum class stream_kind_t { combined, video, audio };

struct stream_t {
    std::string m_url;
    stream_kind_t m_kind = stream_kind_t::combined;
};

// Прямая трансляция участника внутри процесса: плеер читает pipe(). Новый поток (после
// восстановления с опорного кадра, смены кодека) — рост generation(), поток загружается заново.
// Методы потокобезопасны.
class live_feed_t {
public:
    virtual ~live_feed_t() = default;
    virtual std::shared_ptr<byte_pipe_t> pipe() const = 0;
    virtual uint64_t generation() const = 0; // 0 — поток ещё не начался
    // Позиция плеера в текущем потоке (с) -> скорость воспроизведения, удерживающая малую задержку.
    virtual double on_position(int64_t now_us, double position) = 0;
    // Начать новый поток с ближайшего опорного кадра (после паузы, при отставании).
    virtual void resync() = 0;
    // Только звук: отправитель перестаёт присылать видео.
    virtual void set_audio_only(bool audio_only) = 0;
    // Плеер стоит на паузе (комната на паузе или ждёт готовности участников): пришедшее не пишется в
    // поток плеера, иначе он переполнится и приёмник станет перезапускать поток. После паузы — resync().
    virtual void set_paused(bool paused) = 0;
    // Пусто — всё в порядке; иначе — почему потока нет («Подключение…», «Трансляция завершена»).
    virtual std::string state_text() const = 0;
    virtual bool failed() const = 0;
};

// Результат работы источника: всё, что нужно плееру для воспроизведения.
// Содержит временные персонализированные URL — никогда не передаётся на сервер.
struct playback_request_t {
    std::vector<stream_t> m_streams;
    std::vector<std::pair<std::string, std::string>> m_http_headers;
    std::string m_user_agent;
    // Ограничение размера одного HTTP Range-запроса (0 — один открытый запрос до конца файла);
    // обходит троттлинг открытых соединений на некоторых CDN (включая YouTube).
    int64_t m_http_chunk_size = 0;
    std::string m_title;
    double m_duration = 0;
    bool m_is_live = false;
    bool m_seekable = true;
    // Эфир с окном перемотки, метки времени которого одинаковы у всех участников (ADR 0031):
    // плеер сообщает их как позицию, и комната может синхронизировать отмотанный эфир.
    bool m_live_seekable = false;
    double m_live_window = 0; // длина окна перемотки эфира, с; 0 — всё, что сообщает плеер
    bool m_use_proxy = false;
    std::vector<quality_option_t> m_qualities;
    std::string m_selected_quality;
    std::vector<track_option_t> m_audio_tracks;
    std::string m_selected_audio;
    std::vector<subtitle_option_t> m_subtitles;
    int64_t m_expires_at_ms = 0; // системное время истечения ссылок, 0 — неизвестно
    // Подсказка источника на случай, когда сервер видео отказывает в доступе (HTTP 403)
    // даже к только что полученной ссылке.
    std::string m_access_hint;
    std::vector<chapter_t> m_chapters;
    // Поток внутри процесса вместо URL (прямая трансляция участника): плеер читает его сам,
    // m_streams при этом не используются. Формат контейнера — имя демультиплексора FFmpeg.
    std::shared_ptr<byte_pipe_t> m_pipe;
    std::string m_pipe_format;
    // Минимальная задержка: без кэша и упреждающего чтения, без анализа потока.
    bool m_low_latency = false;
    // Прямая трансляция: m_pipe берётся из m_feed при каждой загрузке.
    std::shared_ptr<live_feed_t> m_feed;
    // Воспроизводить нечего (например, своя трансляция): плеер остановлен, интерфейс
    // показывает этот текст, участник считается готовым.
    std::string m_placeholder;
};

struct playback_preferences_t {
    int m_max_height = 1080;        // 0 — без ограничения
    std::string m_quality;          // явный выбор из m_qualities (пусто — авто)
    std::string m_audio_track;
    bool m_prefer_av1 = false;      // false: VP9/H.264 (шире аппаратная поддержка)
    std::string m_subtitle_language;
};

// Окружение конкретного вызова: прокси (если включён для источника) и отмена.
struct source_context_t {
    std::optional<net::socks_proxy_t> m_proxy;
    cancel_token_t m_cancel;
    // Браузер, из которого источник с возможностью auth может взять вход пользователя
    // (например, "safari"). Данные входа остаются на этом компьютере.
    std::string m_auth_browser;
    // Каталог данных браузера, если он не там, где его ищет yt-dlp (Zen — как Firefox), UTF-8.
    std::string m_auth_profile;
};

// Модуль-источник. Методы блокирующие и вызываются из рабочих потоков; реализация
// обязана уважать отмену. Состояние модуля, если есть, должно быть потокобезопасным.
class source_t {
public:
    virtual ~source_t() = default;

    virtual const source_info_t& info() const = 0;

    // Быстрая проверка без сети: распознаёт ли модуль введённую строку.
    virtual bool accepts(std::string_view input) const = 0;

    // Локатор может содержать контекст плейлиста, лишний при копировании одного видео.
    virtual std::string item_url(const media_item_t& item) const { return item.m_locator; }

    // Строка пользователя -> элементы очереди (одно видео или содержимое плейлиста).
    virtual result_t<std::vector<media_item_t>> resolve_input(std::string_view input, const source_context_t& ctx) = 0;

    // Элемент очереди сразу, без сети (как accepts(): быстро, можно вызывать из GUI-потока):
    // локатор и, если можно, превью. Заголовок и прочее уточнит resolve_input. nullopt —
    // источник так не умеет или ввод — не одиночное видео (например, плейлист).
    virtual std::optional<media_item_t> quick_item(std::string_view input) const {
        (void)input;
        return std::nullopt;
    }

    virtual result_t<std::vector<media_item_t>> search(std::string_view query, size_t limit,
                                                       const source_context_t& ctx) {
        (void)query;
        (void)limit;
        (void)ctx;
        return make_error(errc_t::unsupported, "поиск не поддерживается источником");
    }

    // Элемент очереди -> конкретные потоки для плеера.
    virtual result_t<playback_request_t> resolve_playback(const media_item_t& item,
                                                          const playback_preferences_t& prefs,
                                                          const source_context_t& ctx) = 0;

    // Отрезки для пропуска (только при capability_t::skip_segments). Пустой список — нечего пропускать.
    virtual result_t<std::vector<skip_segment_t>> skip_segments(const media_item_t& item, const source_context_t& ctx) {
        (void)item;
        (void)ctx;
        return make_error(errc_t::unsupported, "источник не знает отрезков для пропуска");
    }

    // Уточнённый кадр-превью элемента (только при capability_t::lazy_thumbnail), подгружаемый в фоне
    // для видимых строк очереди без замедления добавления всего сериала.
    virtual result_t<std::string> resolve_thumbnail(const media_item_t& item, const source_context_t& ctx) {
        (void)item;
        (void)ctx;
        return std::string{};
    }

    // Сбросить закэшированные потоки элемента (например, после ошибки HTTP 403).
    virtual void invalidate(const media_item_t& item) { (void)item; }
};

class source_registry_t {
public:
    void add(std::unique_ptr<source_t> source) { m_sources.push_back(std::move(source)); }

    source_t* find(std::string_view id) const {
        for (const auto& source : m_sources) {
            if (source->info().m_id == id) {
                return source.get();
            }
        }
        return nullptr;
    }

    // Первый подходящий модуль в порядке регистрации (универсальные — последними).
    source_t* match(std::string_view input) const {
        for (const auto& source : m_sources) {
            if (source->accepts(input)) {
                return source.get();
            }
        }
        return nullptr;
    }

    std::vector<source_t*> all() const {
        std::vector<source_t*> out;
        for (const auto& source : m_sources) {
            out.push_back(source.get());
        }
        return out;
    }

    std::vector<source_t*> with(capability_t capability) const {
        std::vector<source_t*> out;
        for (const auto& source : m_sources) {
            if (source->info().m_caps.has(capability)) {
                out.push_back(source.get());
            }
        }
        return out;
    }

private:
    std::vector<std::unique_ptr<source_t>> m_sources;
};

} // namespace ph::media
