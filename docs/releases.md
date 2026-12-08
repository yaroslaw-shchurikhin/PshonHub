# Выпуски

## Как собирается выпуск

Выпуск собирает `.github/workflows/ci.yml` по тегу `v<версия>`. Версия в теге должна совпадать с версией
в `meson.build`.

| Задача | Что делает | Файлы в черновике выпуска |
|---|---|---|
| `release-draft` | проверяет тег, создаёт черновик выпуска | — |
| `linux-server` | собирает сервер с `-Dclient=false` на Ubuntu 26.04, прогоняет `server_tests` | `pshonhub-server-<версия>-linux-x86_64.tar.gz` |
| `macos` | клиент, тесты, подпись, упаковка, проверка пакета; по тегу — на своём раннере (см. ниже) | `PshonHub-<версия>-macos-arm64.zip` |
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

## Свой раннер macOS

Раннеры GitHub с macOS arm64 бывают недоступны: задача ждёт в очереди и отменяется через 15 минут
(«The job was not acquired by Runner … capacity constraints»). Поэтому задача `macos` **по тегу**
выполняется на своём раннере владельца с метками `self-hosted`, `macOS`, `ARM64`, `pshonhub-release`. В
pull request и при отправке в `main` она по-прежнему идёт на `macos-15`: репозиторий публичный, и чужой
код на Mac владельца не выполняется. Запуски workflow из форков требуют одобрения владельца (настройка
репозитория «Require approval for all external contributors»), иначе pull request мог бы сам
направить задачу на свой раннер.

Раннер работает от отдельной обычной учётной записи macOS (по умолчанию `ghrunner`): задача не видит
файлов, ключей и сессий владельца, а связку ключей с сертификатом подписи удаляет в конце. Homebrew
владельца ей доступен только для чтения, поэтому зависимости сборки ставит владелец; задача только
проверяет, что они есть. Пакет собирается с зависимостями из этого Homebrew, а не из чистой машины.

Установка — один раз, от своей учётной записи:

```bash
scripts/setup-macos-runner.sh
```

Скрипт создаёт учётную запись (пароль задаёте вы), скачивает официальный `actions/runner` с проверкой
SHA-256, регистрирует его в репозитории и ставит агент запуска. Затем войдите в учётную запись раннера
через быструю смену пользователей и вернитесь в свою: раннер работает, пока её сеанс открыт (самотест
пакета открывает окна). После перезагрузки Mac войдите в неё снова. Mac не должен засыпать во время
выпуска.

Если своего раннера нет, задача по тегу ждёт его в очереди (до 24 часов). Вернуть раннер GitHub — заменить
выражение `runs-on` задачи `macos` на `macos-15`. Удалить раннер: `./svc.sh uninstall` и
`./config.sh remove --token <токен>` в `~/actions-runner` учётной записи раннера (токен —
`gh api -X POST repos/<владелец>/<репозиторий>/actions/runners/remove-token --jq .token`), затем
`sudo sysadminctl -deleteUser ghrunner`.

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
