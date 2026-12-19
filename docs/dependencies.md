# Зависимости и их распространение

| Компонент | Версия (проверено) | Лицензия | Где используется | Как поставляется |
|---|---|---|---|---|
| libmpv | 0.42 (API 2.6) | GPLv2+ (LGPLv2.1+ при сборке `-Dgpl=false`) | клиент, плеер | динамическая библиотека в пакете |
| FFmpeg (libavcodec, libavformat, libavutil, libswscale, libswresample) | 9.x (libavcodec ≥ 60) | LGPL/GPL (по сборке) | через libmpv; напрямую — кодирование и мультиплексирование трансляций | в пакете вместе с libmpv |
| libdatachannel | 0.25.0 | MPL-2.0 | трансляции: ICE, DTLS-SRTP, RTP, NACK | исходники, подпроект CMake (статически); внутри — libjuice (MPL-2.0), libsrtp (BSD-3-Clause), usrsctp (BSD-3-Clause), plog (MIT) |
| XCB (xcb, shm, randr, xfixes) | 1.17 | MIT | Linux: захват экрана и окон X11 (опционально) | система (как остальные X11-библиотеки) |
| PipeWire | 1.6 | MIT | Linux: захват звука, портал ScreenCast (опционально) | система |
| GLib/GIO | 2.88 | LGPL-2.1+ | Linux: D-Bus портала XDG (опционально) | система |
| libva, libva-drm | 2.23 | MIT | Linux: проверка аппаратного декодирования для выбора кодека (опционально) | система |
| CMake | 4.x | BSD-3-Clause | сборка libdatachannel | только при сборке |
| SDL3 | 3.4 | zlib | клиент | динамическая библиотека |
| Dear ImGui | 1.93.0 | MIT | клиент | исходники, подпроект Meson |
| Boost (Asio, Beast, Process v2) | 1.92 (сервер ≥ 1.81, клиент ≥ 1.88) | BSL-1.0 | сеть, процессы | заголовки + `libboost_process` |
| OpenSSL | 3.x/4.x | Apache-2.0 | TLS, PBKDF2, SHA-256 | системная/в пакете |
| nlohmann/json | 3.11+ | MIT | протокол, настройки | заголовки |
| stb_image / stb_image_write | 2.34 / 1.19 | public domain / MIT | PNG/JPEG фонов и миниатюр, снимки самотеста | `third_party/stb` |
| libwebp | 1.5+ | BSD-3-Clause | декодирование WebP (фоны, миниатюры) | динамическая библиотека (зависимость FFmpeg — уже в пакете) |
| pshon-updater (PshonKit) | 1.0.0 | MIT | обновление клиента, `pshonhub-updater` | исходники, подпроект Meson |
| pshon-core (PshonKit) | кандидат `0c697305` | не выбрана владельцем (локальный архив-кандидат PshonKit) | клиент и сервер: атомарная запись файлов, пути UTF-8, проверка версий конфига | `subprojects/packagefiles/pshon-core.tar.gz` + `verify_sdk.py` |
| pshon-platform (PshonKit) | кандидат `000f62c5` | не выбрана владельцем (локальный архив-кандидат PshonKit) | клиент: каталог данных, открытие внешних URL | `subprojects/packagefiles/pshon-platform.tar.gz` + `verify_sdk.py` |
| pshon-ui (PshonKit) | кандидат `7374c007` | не выбрана владельцем (локальный архив-кандидат PshonKit) | клиент: геометрия темы ImGui, кнопки и подсказки | `subprojects/packagefiles/pshon-ui.tar.gz` + `verify_sdk.py` |
| pshon-app (PshonKit) | кандидат `102c6a85` | не выбрана владельцем (локальный архив-кандидат PshonKit) | клиент: цикл событий `pump_once` и жизненный цикл сессий ImGui | `subprojects/packagefiles/pshon-app.tar.gz` + `verify_sdk.py` |
| pshon-net (PshonKit) | кандидат `38e5a878` | не выбрана владельцем (локальный архив-кандидат PshonKit) | клиент и сервер: приёмник тела HTTP `body_receiver_t` | `subprojects/packagefiles/pshon-net.tar.gz` + `verify_sdk.py` |
| miniz | 3.1.2 | MIT | распаковка ZIP в pshon-updater | исходники, подпроект Meson (WrapDB) |
| doctest | 2.5.3 | MIT | тесты | подпроект Meson |
| шрифт Inter | 4.1 | SIL OFL 1.1 | интерфейс | `assets/fonts` (лицензия рядом) |
| yt-dlp | 2026.11.23 | Unlicense | YouTube, Twitch | отдельный процесс; поставляется или скачивается |
| deno | 2.9 | MIT | JS-рантайм для yt-dlp (YouTube) | отдельный процесс; поставляется |

Владелец сохраняет права на оригинальный код. Для передаваемого клиентского пакета требуется
совместимая конфигурация зависимостей, например динамическая LGPL-сборка libmpv и FFmpeg без
GPL-компонентов и с соответствующими исходниками и уведомлениями. Установленные типовые сборки
применяются для локальной проверки. Сервер от libmpv и FFmpeg не зависит. См. [LICENSES.md](../LICENSES.md).

## Прямые трансляции

Трансляции (`-Dlive`, по умолчанию `auto`) включаются, если найдены FFmpeg-библиотеки и CMake;
libdatachannel скачивается как подпроект (`subprojects/libdatachannel.wrap`, с подмодулями) и собирается
статически с OpenSSL проекта. Патчи usrsctp используют блокировку очереди для флагов таймера и
атомарный доступ к полям, которые читаются под разными блокировками при приёме и формировании SACK. Сборка каждого клиентского пакета в CI требует `-Dlive=enabled`.
При локальной сборке с `auto` клиент без этих зависимостей собирается без трансляций. Сервер от них не зависит
(STUN-ответчик сервера — свой, `src/net/stun.cpp`). На Linux каждый способ захвата включается, только если
найдены его библиотеки (сводка Meson «Live capture»): XCB — экран и окна X11, PipeWire — звук,
PipeWire + GIO — портал (Wayland), libva — проверка аппаратного декодирования. На macOS захват —
ScreenCaptureKit, VideoToolbox, CoreMedia (системные фреймворки), на Windows — D3D11, DXGI, WASAPI, GDI
(системные библиотеки).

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
Linux `~/.local/share/PshonHub/PshonHub`. Там же `settings.json`, каталог `logs` (журналы последних
10 запусков), `pshonhub-updater.log` и каталог `updates` (загрузки обновлений приложения, ADR 0016).

## Что поставляется в релизе

Пользователю не нужно ничего собирать и доустанавливать. Пакеты собираются в CI и проверяются там же:

- **macOS** (`scripts/package-macos.sh`): `.app`, в котором `dylibbundler` переносит libmpv, FFmpeg, SDL3,
  OpenSSL и их зависимости в `Contents/Frameworks`; yt-dlp и Deno — в `Contents/Resources/tools`.
  `LSMinimumSystemVersion` вычисляется по фактическому `minos` всех исполняемых файлов и библиотек
  (бинарные пакеты Homebrew собраны под ОС сборочной машины — сейчас macOS 15). Подпись — постоянным
  самоподписанным сертификатом проекта (секреты CI `MACOS_SIGN_P12`, ADR 0014), без секретов — ad-hoc;
  Developer ID и нотаризации нет (см. README, раздел «Установка»).
- **Windows** (`scripts/package-windows.sh`, MSYS2 UCRT64): exe + все DLL из префикса MSYS2, включая
  `vulkan-1.dll`, которую импортирует libmpv (берётся из пакета, а не из `System32` сборочной машины);
  yt-dlp и Deno — в `assets/tools`. В CI пакет запускается с `PATH`, содержащим только каталоги Windows.
- **Linux** (`scripts/package-linux.sh`): переносимый `tar.gz` с библиотеками из `ldd` и скриптом запуска.
  Из системы берутся только glibc, OpenGL/EGL/Vulkan/DRM/VA-API (привязаны к драйверам), X11/xcb/Wayland,
  ALSA и fontconfig. Минимальная glibc записана в файле `REQUIRES_GLIBC` пакета. В CI пакет проверяется на
  чистом Ubuntu 26.04 без пакетов разработки (самотест под Xvfb).
- Инструменты скачиваются `scripts/fetch-tools.sh` из официальных релизов yt-dlp и Deno с проверкой
  SHA-256 по опубликованным контрольным суммам.

Локальные патчи закреплённой версии libdatachannel в `subprojects/packagefiles/libdatachannel/`
разрывают цепочку владения пакетами при закрытии NACK-буфера, синхронизируют сброс сохранённых
колбэков канала и исключают прямые соединения в режиме TURN. Строки патчей перечислены в `subprojects/libdatachannel.wrap`.
