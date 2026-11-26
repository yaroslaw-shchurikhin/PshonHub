# Зависимости и их распространение

| Компонент | Версия (проверено) | Лицензия | Где используется | Как поставляется |
|---|---|---|---|---|
| libmpv | 0.42 (API 2.6) | GPLv2+ (LGPLv2.1+ при сборке `-Dgpl=false`) | клиент, плеер | динамическая библиотека в пакете |
| FFmpeg | 9.x | LGPL/GPL (по сборке) | через libmpv | в пакете вместе с libmpv |
| SDL3 | 3.4 | zlib | клиент | динамическая библиотека |
| Dear ImGui | 1.93.0 | MIT | клиент | исходники, подпроект Meson |
| Boost (Asio, Beast, Process v2) | 1.92 (сервер ≥ 1.81, клиент ≥ 1.88) | BSL-1.0 | сеть, процессы | заголовки + `libboost_process` |
| OpenSSL | 3.x/4.x | Apache-2.0 | TLS, PBKDF2, SHA-256 | системная/в пакете |
| nlohmann/json | 3.11+ | MIT | протокол, настройки | заголовки |
| stb_image / stb_image_write | 2.34 / 1.19 | public domain / MIT | миниатюры, снимки самотеста | `third_party/stb` |
| doctest | 2.5.3 | MIT | тесты | подпроект Meson |
| шрифт Inter | 4.1 | SIL OFL 1.1 | интерфейс | `assets/fonts` (лицензия рядом) |
| yt-dlp | 2026.11.23 | Unlicense | YouTube, Twitch | отдельный процесс; поставляется или скачивается |
| deno | 2.9 | MIT | JS-рантайм для yt-dlp (YouTube) | отдельный процесс; поставляется |

**Лицензионное следствие.** Типовая сборка libmpv/FFmpeg — GPL, поэтому распространяемые бинарные пакеты
клиента должны соответствовать GPL (исходный код открыт, лицензия проекта GPL-совместима). Альтернатива —
собирать libmpv и FFmpeg в LGPL-конфигурации. Сервер от libmpv не зависит. Лицензия самого проекта пока
не выбрана — это решение владельца репозитория (см. [roadmap](roadmap.md)).

## yt-dlp и YouTube

- YouTube с конца 2025 года требует от yt-dlp решать JS-задачи: нужен внешний JS-рантайм. Рекомендуется
  **deno** (используется по умолчанию); поддерживаются node и bun — приложение находит их само и передаёт
  `--js-runtimes <имя>:<путь>`.
- Официальные standalone-сборки yt-dlp включают компонент EJS. Если yt-dlp установлен без него (pip без
  `yt-dlp[default]`), включите «Разрешить загрузку компонентов EJS» (`--remote-components ejs:github`).
- Приложение не встраивает yt-dlp в процесс: он запускается как внешняя программа (без shell, с таймаутом,
  отменой и ограничением вывода), а URL передаётся после `--`, чтобы строку из сети нельзя было принять за флаг.
- Обновление yt-dlp не зависит от обновления приложения: «Настройки → Зависимости → Обновить» скачивает
  последний официальный релиз с GitHub (через прокси, если включён), проверяет SHA-256 по `SHA2-256SUMS`
  релиза и атомарно заменяет копию в каталоге данных приложения.
- Порядок поиска yt-dlp: путь из настроек → управляемая копия (`<данные>/tools`) → поставленная с
  приложением (`<ресурсы>/tools`) → `PATH`.

Каталог данных: macOS `~/Library/Application Support/PshonHub/PshonHub`, Windows `%APPDATA%\PshonHub\PshonHub`,
Linux `~/.local/share/PshonHub/PshonHub`. Там же `settings.json` и `pshonhub.log`.

## Что поставляется в релизе

Пользователю не нужно ничего собирать:

- macOS: `scripts/package-macos.sh` собирает `.app` и через `dylibbundler` кладёт libmpv, FFmpeg, SDL3,
  OpenSSL и их зависимости в `Contents/Frameworks`; `scripts/fetch-tools.sh macos dist/tools` добавляет
  yt-dlp и deno в `Contents/Resources/tools`.
- Windows: `scripts/package-windows.sh` (MSYS2 UCRT64) копирует exe и все DLL из MSYS2.
- Linux: пока предполагаются пакеты дистрибутива (libmpv, SDL3, Boost); AppImage — в roadmap.

Скрипты упаковки macOS и Windows выполняются в CI и собирают архивы; запуск пакетов на чистой системе
и `fetch-tools.sh` пока не проверялись (см. roadmap).
