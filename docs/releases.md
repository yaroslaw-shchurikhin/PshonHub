# Выпуски

## Как собирается выпуск

Выпуск собирает `.github/workflows/ci.yml` по тегу `v<версия>`. Версия в теге должна совпадать с версией
в `meson.build`.

| Задача | Что делает | Файлы в черновике выпуска |
|---|---|---|
| `release-draft` | проверяет тег, создаёт черновик выпуска | — |
| `linux-server` | собирает сервер с `-Dclient=false` на Ubuntu 26.04, прогоняет `server_tests` | `pshonhub-server-<версия>-linux-x86_64.tar.gz` |
| `macos` | клиент, тесты, подпись, упаковка, проверка пакета | `PshonHub-<версия>-macos-arm64.zip` |
| `windows` | клиент, тесты, упаковка, проверка пакета вне MSYS2 | `PshonHub-<версия>-windows-x86_64.zip` |
| `server-image` | Docker-образ из `Dockerfile.server`, `/health` и STUN | — (образ не публикуется) |
| `linux`, `linux-package-test` | клиент Linux и его проверка на чистой системе — **приостановлены**, см. ниже | `PshonHub-<версия>-linux-x86_64.tar.gz`, пока выпуски клиента Linux не возобновлены |
| `release-checksums` | `SHA256SUMS` для всех файлов `PshonHub-*` и `pshonhub-server-*` черновика | `SHA256SUMS` |

`release-checksums` запускается, когда прошли `release-draft`, `linux-server`, `macos`, `windows` и
`server-image`. Пока клиент Linux включён, нужен и успешный `linux-package-test`. Пропущенная задача
клиента Linux не пропускает контрольные суммы.

Выпуск публикует владелец вручную. После публикации `.github/workflows/publish-releases.yml` проверяет
`SHA256SUMS` и копирует файлы в публичный репозиторий
[PshonHub-releases](https://github.com/yaroslaw-shchurikhin/PshonHub-releases), откуда приложение
получает обновления.

В pull request и при отправке в `main` выполняются те же задачи сборки и тестов. Пакеты сохраняются
как артефакты на 7 дней: `pshonhub-macos-arm64`, `pshonhub-windows-x86_64` и
`pshonhub-server-linux-x86_64`.

## Клиент для Linux: выпуски приостановлены

С версии 1.1.0 CI не собирает и не выпускает десктопный клиент для Linux. Переключатель —
`LINUX_DESKTOP: paused` в `env` файла `.github/workflows/ci.yml`. Задачи `linux` и
`linux-package-test` пропускаются в pull request, при отправке в `main` и по тегу. В итоге по тегу нет
`PshonHub-*-linux-*.tar.gz` и артефакта `pshonhub-linux-x86_64`.

Что не изменилось:

- Архив сервера `pshonhub-server-<версия>-linux-x86_64.tar.gz` и Docker-образ сервера собираются, как
  раньше. Изменилось только то, что архив сервера теперь собирает отдельная задача `linux-server`.
- Исходный код клиента для Linux, локальная сборка (раздел README «Linux») и упаковка
  `scripts/package-linux.sh build dist` работают, как прежде.
- Опубликованные пакеты Linux (до 1.0.0 включительно) остаются в
  [PshonHub-releases](https://github.com/yaroslaw-shchurikhin/PshonHub-releases/releases).
- Механизм обновления не менялся. Клиент Linux 1.0.0 увидит новую версию, но загрузка завершится
  ошибкой «release … has no PshonHub-…-linux-x86_64.tar.gz — install it manually». Новые версии
  для Linux можно собрать из исходников.

### Как возобновить

1. В `.github/workflows/ci.yml` замените `LINUX_DESKTOP: paused` на `LINUX_DESKTOP: enabled`.
   Задачи `linux` и `linux-package-test` снова запустятся в pull request, в `main` и по тегу. По тегу
   `release-checksums` будет ждать `linux-package-test`.
2. Откройте pull request и убедитесь, что задачи «Linux x86_64 (Ubuntu 26.04)» и «Linux package on
   a clean system» прошли. Артефакт `pshonhub-linux-x86_64` должен содержать
   `PshonHub-<версия>-linux-x86_64.tar.gz`.
3. Верните пакет Linux в таблицу платформ в `README.md`, удалите этот раздел и отметьте возобновление
   в `docs/roadmap.md`.
4. Следующий тег положит архив клиента Linux в черновик и включит его в `SHA256SUMS`. Пакеты для
   версий, выпущенных во время приостановки, сами не появятся. Если они нужны, соберите их из
   соответствующего тега отдельно.
