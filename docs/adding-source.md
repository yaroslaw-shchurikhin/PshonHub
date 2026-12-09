# Как добавить источник контента

Источник — независимый модуль: своя библиотека, свои зависимости, своя обработка ошибок.
Ядро, протокол, сервер и плеер при этом не меняются.

## 1. Реализуйте `media::source_t`

```cpp
// src/sources/vimeo/vimeo_source.hpp
class vimeo_source_t final : public media::source_t {
public:
    explicit vimeo_source_t(std::shared_ptr<tools::ytdlp_t> ytdlp);
    const media::source_info_t& info() const override;
    bool accepts(std::string_view input) const override;      // быстро, без сети
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;
    // необязательно: search(), invalidate(), quick_item(), skip_segments()
};
```

Правила:

- `info().m_id` — стабильная строка, она уходит в протокол как `media_item_t::m_source`. Не меняйте её.
- `m_caps` честно перечисляет возможности (`search`, `playlists`, `live`, `seek`, `quality`,
  `audio_tracks`, `subtitles`, `network`, `local_files`, `skip_segments`). Интерфейс показывает элементы управления по ним.
- Локатор (`m_locator`) — **канонический публичный** адрес (по нему любой участник получит поток сам).
  Никаких временных URL, cookies, токенов: они уходят на сервер и другим участникам.
- Временные потоки, заголовки и прочее живут только в `playback_request_t` (никогда не покидает клиент).
- Методы блокирующие, вызываются в пуле потоков. Уважайте `ctx.m_cancel`, передавайте `ctx.m_proxy`
  во все сетевые операции. Внутренний кэш защищайте мьютексом.
- Ошибки возвращайте как `make_error(errc_t::..., "понятное пользователю сообщение")`.
- Если потоки могут протухать (HTTP 403), реализуйте `invalidate()` — контроллер вызовет его перед повтором.
  Так же он поступает, когда во время воспроизведения часть потока (обычно отдельная аудиодорожка) подряд
  не загружается больше ~12 с — событие плеера `stream_failing`: новые ссылки и загрузка с текущей позиции.
- Для записей предпочитайте прямые HTTP-потоки HLS — и для видео, и для аудио: HLS-дорожки YouTube
  (itag 233/234) посреди видео перестают отдавать сегменты (`build_playback_request` в `ytdlp_formats.cpp`).
- Если площадка режет скорость открытых HTTP-запросов (как CDN YouTube для длинных записей), задавайте
  `playback_request_t::m_http_chunk_size` — плеер будет дробить загрузку на ограниченные `Range`-запросы
  (`build_playback_request` заполняет это поле из `downloader_options.http_chunk_size` ответа yt-dlp для
  прямых HTTP-потоков).
- `quick_item()` — элемент без сети (как `accepts()`, вызывается в GUI-потоке): локатор и, если можно,
  превью. Тогда видео появляется в очереди сразу, а сведения из `resolve_input` приходят следом.
  Для плейлистов и всего, что нельзя назвать без сети, возвращайте `nullopt`.
- `skip_segments()` (возможность `skip_segments`) — отрезки, которые комната пропускает, если владелец
  включил пропуск вставок. Главы кладите в `playback_request_t::m_chapters` (у yt-dlp это делает
  `build_playback_request`).

Если сайт поддерживается yt-dlp, используйте `tools::ytdlp_t` и общий помощник
`sources::build_playback_request()` (выбор потоков, качества, аудиодорожек, субтитров) — как в
`src/sources/twitch`. Специфику сайта (разбор ссылок, особенности эфиров) держите внутри модуля.

## 2. Подключите сборку

В `src/meson.build`:

```meson
source_vimeo_lib = static_library('ph_source_vimeo', 'sources/vimeo/vimeo_source.cpp',
  dependencies : [ytdlp_formats_dep, tools_dep])
```

и добавьте библиотеку в `link_with` у `sources_dep`.

## 3. Зарегистрируйте

`src/app/sources_setup.hpp` — единственное место со списком модулей. Регистрируйте **до** `web_source_t`
(«Другие сайты»: любая http(s)-страница через yt-dlp) и `direct_source_t` (ссылки на медиафайлы).
Если сайту хватает общего разбора yt-dlp, отдельный модуль не нужен — его обработает `web_source_t`.

## 4. Тесты и проверка

- Юнит-тесты разбора ссылок и ответов — в `tests/client/test_sources.cpp` (без сети, на фикстурах JSON).
- Живая проверка: `build/src/app/pshonhub-probe <url> [--proxy host:port]`.
- Настройка прокси для нового источника появится в UI автоматически, если указана возможность `network`.

Старые клиенты, не знающие нового `m_source`, увидят элемент в очереди, но покажут ошибку
«источник не поддерживается этой версией» — протокол от этого не ломается.

## 5. Чат площадки (необязательно)

Если у прямых эфиров площадки есть публичный чат только для чтения, реализуйте `media::chat_provider_t`
(`src/media/chat.hpp`):

- `supports(item)` — быстрая проверка без сети (вызывается из GUI-потока).
- `open(item, ctx, events)` — асинхронное подключение на `ctx.m_io` / `ctx.m_http` (с прокси `ctx.m_proxy`,
  без блокирующих вызовов); деструктор сессии должен вызывать `close()`.
- Зарегистрируйте провайдер в `app::register_chats` (`src/app/sources_setup.hpp`), покройте разбор
  тестами в `tests/client/test_chat.cpp` и проверьте командой `pshonhub-probe --chat <url>`.
