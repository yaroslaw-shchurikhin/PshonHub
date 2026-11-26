# PshonHub

Десктопное приложение для синхронного совместного просмотра видео — альтернатива Watch2Gether,
Discord Watch Together и Rave. Каждый участник сам получает и воспроизводит поток; собственный
лёгкий сервер комнат синхронизирует только состояние (очередь, пауза, позиция), не передавая
видео, cookies, токены и временные ссылки потоков.

- **Клиент**: C++20, SDL3 + OpenGL, Dear ImGui (собственная тема), libmpv (Render API) с аппаратным декодированием.
- **Сервер**: C++20, Boost.Beast (WebSocket), без GUI, Docker-образ.
- **Источники**: YouTube (поиск, плейлисты, качество, аудиодорожки, субтитры), Twitch (эфиры, записи, клипы),
  другие сайты через yt-dlp (X/Twitter, VK, Vimeo, Reddit и т.д.), прямые ссылки и HLS/DASH, локальные файлы.
  Новые источники подключаются отдельными модулями.
- **Встроенный SOCKS5-прокси** для доступа к YouTube и другим сервисам (например, `127.0.0.1:2080`).
- **Картинка в картинке**: отдельное компактное окно поверх остальных, без перезапуска потока.
- **Фон комнаты**: изображение из файла или по ссылке (PNG, JPEG, WebP) с затемнением, размытием,
  режимом масштабирования и позицией — одинаковое у всех участников.
- **Фирменный стиль**: чёрный фон, оранжевый акцент, логотип Pshon**Hub**; светлая тема в настройках.

Синхронизация: оценка смещения часов по RTT (фильтр NTP), синхронный старт после загрузки у всех,
плавная коррекция скоростью ±5% для мелких расхождений и перемотка с самообучающимся упреждением
для крупных, политика «ждать отстающих / не ждать», отдельный режим для прямых эфиров.
Подробности — [docs/sync.md](docs/sync.md).

## Состояние

Версия **0.3.0**. Готовые сборки — на странице
[Releases](https://github.com/yaroslaw-shchurikhin/PshonHub/releases).

| Платформа | Пакет | Требования |
|---|---|---|
| macOS (Apple Silicon) | `PshonHub-0.3.0-macos-arm64.zip` | macOS 15 и новее |
| Windows x86_64 | `PshonHub-0.3.0-windows-x86_64.zip` (переносимый, без установки) | Windows 10/11, OpenGL 3.3 |
| Linux x86_64 | `PshonHub-0.3.0-linux-x86_64.tar.gz` (переносимый) | glibc 2.43+ (например, Ubuntu 26.04 или Arch), OpenGL 3.3, X11 или Wayland |
| Сервер | Docker-образ из `Dockerfile.server`, `pshonhub-server` в архивах Windows и Linux | любой Linux с Docker |

В пакеты клиента входят libmpv, FFmpeg, SDL3, yt-dlp и Deno — дополнительно ничего ставить не нужно.
Что проверено и где — [docs/roadmap.md](docs/roadmap.md).

### Установка

- **macOS.** Распакуйте архив и перенесите `PshonHub.app` в «Программы». Сборка подписана без сертификата
  Apple Developer ID и не нотаризована, поэтому при первом запуске macOS её заблокирует: откройте
  «Системные настройки → Конфиденциальность и безопасность» и нажмите «Всё равно открыть»
  (или выполните `xattr -dr com.apple.quarantine /Applications/PshonHub.app`).
- **Windows.** Распакуйте архив в любую папку и запустите `pshonhub.exe`. SmartScreen может предупредить
  о неизвестном издателе — «Подробнее → Выполнить в любом случае».
- **Linux.** Распакуйте архив и запустите `./pshonhub`. Для меню приложений скопируйте
  `share/applications/pshonhub.desktop` в `~/.local/share/applications` и укажите в `Exec` полный путь.

Контрольные суммы всех файлов релиза — в `SHA256SUMS` (`shasum -a 256 -c SHA256SUMS`).

## Быстрый старт

### Сервер

```bash
docker compose -f deploy/docker-compose.yml up -d
```

Сервер слушает `ws://<хост>:8787/ws`, проверка — `curl http://<хост>:8787/health`.
С доменом и автоматическим сертификатом (`wss://`):

```bash
PSHONHUB_DOMAIN=watch.example.com docker compose -f deploy/docker-compose.tls.yml up -d
```

Подробнее — [docs/deployment.md](docs/deployment.md).

### Клиент

1. Запустите PshonHub, введите имя и адрес сервера (`ws://<хост>:8787/ws`) → «Подключиться».
2. «Создать комнату» и отправьте друзьям ссылку-приглашение (кнопка копирования в верхней панели),
   либо «Смотреть без сервера» для локального режима.
3. Добавьте видео ссылкой или через поиск. Ссылку можно вставлять прямо из адресной строки браузера.
   Пробел или щелчок по видео — пауза, двойной щелчок или F — полный экран, ←/→ — перемотка, P — PiP.
   Следующее видео очереди готовится заранее, пока играет текущее. При обрыве связи с сервером
   кнопка ↻ в верхней панели переподключает сразу, не дожидаясь паузы между попытками.
4. Если YouTube недоступен напрямую: Настройки → «Сеть и прокси» → включить SOCKS5-прокси (`host:port`).
5. Владелец комнаты может задать фон и ключ владельца (чтобы стать владельцем с другого компьютера):
   кнопка «Комната» в верхней панели.
6. Видео 18+ на YouTube требуют входа: Настройки → «Воспроизведение» → «Вход YouTube из браузера».
   yt-dlp берёт cookies из выбранного браузера только на этом компьютере; на сервер и другим участникам
   они не передаются (у каждого зрителя должен быть свой вход). На macOS данные браузеров защищены
   системой: выдайте PshonHub «Полный доступ к диску» (Системные настройки → Конфиденциальность и
   безопасность) и перезапустите приложение; после обновления PshonHub переключатель придётся выключить
   и включить снова (сборка не подписана Developer ID).

yt-dlp обновляется из приложения независимо от релизов: Настройки → «Зависимости» → «Обновить yt-dlp».
Используется сборка yt-dlp «каталогом» (а не одним файлом): она не распаковывает себя при каждом
запуске и отвечает на секунды быстрее.

Если видео YouTube не открывается с ошибкой 403 при работающем прокси/VPN, проверьте, что через него
идёт и `*.googlevideo.com`, а не только `youtube.com`: ссылка на поток привязана к IP-адресу.

Для отдельного профиля (тесты, второй экземпляр) задайте каталог данных: `PSHONHUB_DATA_DIR=<путь>`.

## Сборка из исходников

Требования: компилятор C++20 (Clang 17+, GCC 13+), Meson ≥ 1.3, Ninja, pkg-config,
Boost ≥ 1.88 (для сервера достаточно 1.81), OpenSSL ≥ 3, nlohmann/json, SDL3 ≥ 3.2, libmpv ≥ 0.35, libwebp.
Dear ImGui (v1.93.0) и doctest подтягиваются как подпроекты Meson.

### macOS

```bash
brew install meson ninja mpv sdl3 boost nlohmann-json openssl webp yt-dlp deno
```

```bash
meson setup build -Dpkg_config_path=$(brew --prefix libarchive)/lib/pkgconfig,$(brew --prefix curl)/lib/pkgconfig,$(brew --prefix zlib)/lib/pkgconfig
```

```bash
ninja -C build && meson test -C build
```

`pkg_config_path` нужен, потому что `mpv.pc` ссылается на keg-only пакеты Homebrew.

### Linux (Ubuntu 26.04 / Debian testing / Arch)

```bash
sudo apt install g++ meson ninja-build pkg-config libboost-dev libboost-process-dev libboost-filesystem-dev libssl-dev nlohmann-json3-dev libsdl3-dev libmpv-dev libx11-dev libgl-dev libwebp-dev zlib1g-dev
```

```bash
meson setup build && ninja -C build && meson test -C build
```

### Windows (MSYS2 UCRT64)

```bash
pacman -S mingw-w64-ucrt-x86_64-{gcc,meson,ninja,pkgconf,boost,openssl,nlohmann-json,sdl3,mpv,libwebp}
```

```bash
meson setup build && ninja -C build && meson test -C build
```

### Только сервер

```bash
meson setup build-server -Dclient=false && ninja -C build-server
```

## Состав

| Исполняемый файл | Назначение |
|---|---|
| `pshonhub` | десктопный клиент |
| `pshonhub-server` | сервер комнат (`--help` — параметры) |
| `pshonhub-probe` | диагностика без GUI: ссылка → потоки → воспроизведение (`--proxy 127.0.0.1:2080`) |

Клиент поддерживает `--debug` (подробный журнал) и `--selftest <каталог>` — автоматический сценарий
(комната, воспроизведение, переключение в PiP и обратно без перезагрузки потока, установка фона комнаты)
со снимками окон.

## Документация

- [Архитектура](docs/architecture.md) и [решения (ADR)](docs/adr/)
- [Сетевой протокол](docs/protocol.md)
- [Механизм синхронизации](docs/sync.md)
- [Как добавить источник](docs/adding-source.md) · [как добавить бэкенд воспроизведения](docs/adding-player-backend.md)
- [Развёртывание сервера](docs/deployment.md)
- [Зависимости и лицензии](docs/dependencies.md)
- [Платформенные ограничения](docs/platform-limitations.md)
- [Roadmap](docs/roadmap.md)
- [Правила для AI-агентов](AGENTS.md)
