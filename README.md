# PshonHub

Десктопное приложение для синхронного совместного просмотра видео — альтернатива Watch2Gether,
Discord Watch Together и Rave. Каждый участник сам получает и воспроизводит поток; собственный
лёгкий сервер комнат синхронизирует только состояние (очередь, пауза, позиция), не передавая
видео, cookies, токены и временные ссылки потоков.

- **Клиент**: C++20, SDL3 + OpenGL, Dear ImGui (собственная тема), libmpv (Render API) с аппаратным декодированием.
- **Сервер**: C++20, Boost.Beast (WebSocket), без GUI, Docker-образ.
- **Источники**: YouTube (поиск, плейлисты, качество, аудиодорожки, субтитры), Twitch (эфиры, записи, клипы),
  прямые ссылки и HLS/DASH, локальные файлы. Новые источники подключаются отдельными модулями.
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

Первая функциональная версия (0.1.0). Проверено на macOS 27 ARM64 (сборка, тесты, реальное воспроизведение
YouTube/Twitch/HLS через SOCKS5, PiP). В CI на Linux, macOS и Windows проходят сборка и все тесты;
графический клиент на Linux и Windows вручную пока не запускался. Актуальный статус — [docs/roadmap.md](docs/roadmap.md).

## Быстрый старт

### Сервер

```bash
docker compose -f deploy/docker-compose.yml up -d
```

Сервер слушает `ws://<хост>:8787/ws`, проверка — `curl http://<хост>:8787/health`.
TLS и прочие варианты — [docs/deployment.md](docs/deployment.md).

### Клиент

1. Запустите `pshonhub`, введите имя и адрес сервера (`ws://127.0.0.1:8787/ws`) → «Подключиться».
2. «Создать комнату» и отправьте друзьям ссылку-приглашение (кнопка копирования в верхней панели),
   либо «Смотреть без сервера» для локального режима.
3. Добавьте видео ссылкой или через поиск. Пробел — пауза, ←/→ — перемотка, F — полный экран, P — PiP.
4. Если YouTube недоступен напрямую: Настройки → «Сеть и прокси» → включить прокси, адрес `127.0.0.1:2080`.

Если yt-dlp не установлен, приложение предложит скачать официальную сборку (Настройки → «Зависимости»).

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
sudo apt install g++ meson ninja-build pkg-config libboost-dev libboost-process-dev libboost-filesystem-dev libssl-dev nlohmann-json3-dev libsdl3-dev libmpv-dev libx11-dev libgl-dev libwebp-dev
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
