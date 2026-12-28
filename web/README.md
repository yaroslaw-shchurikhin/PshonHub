# PshonHub Web

Каталог веб-клиента. Реализация запланирована в [этапах W1–W8](../docs/roadmap.md#pshonhub-web).

[Требования](../docs/design/web/README.md) · [Протокол комнат](../docs/protocol.md) · [Границы сборки и публикации](../docs/adr/0039-web-client.md)

## Веб-клиент (этапы W2–W7)

Статические файлы веб-клиента находятся в [`public/`](public/index.html) (чистые ES-модули без сборочного шага и внешних зависимостей). Локальный прокси-сервер для разработки и тестирования — [`dev-server.mjs`](dev-server.mjs).

Запуск локально против `pshonhub-server`:

```sh
build/src/pshonhub-server --listen 127.0.0.1 --port 8787 --trust-forwarded-for --web-url http://127.0.0.1:8080
PORT=8080 UPSTREAM_PORT=8787 node web/dev-server.mjs
```

Юнит-тесты веб-клиента (Node.js 22+, без браузера и сети):

```sh
node --test web/tests/*.test.mjs
```

Сквозной E2E-тест W2 в Chrome и Firefox (требует собранный `build/src/pshonhub-server` и `puppeteer-core` во временном каталоге):

```sh
pup=$(mktemp -d)
npm install --prefix "$pup" --ignore-scripts puppeteer-core@24.43.1
PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js" node web/tests/e2e_w2.mjs
```

Сквозной E2E-тест W3 (совместный просмотр YouTube, права, буферизация, ошибки и реклама; для живой проверки через SOCKS5 добавьте `W3_LIVE_YT=1`):

```sh
PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js" node web/tests/e2e_w3.mjs
PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js" node web/tests/e2e_w6.mjs
```

Живая проверка W3 запускает отдельный браузер на Mac и требует доступного без входа встроенного YouTube. По умолчанию используется Chrome через локальный SOCKS5 на 2080. Для прямого подключения задайте `W3_SOCKS_PORT=0`. Тест проверяет паузу, +10 с и воспроизведение не менее пяти секунд после перемотки на 310 с по кадрам и времени самого ролика.

```sh
W3_LIVE_YT=1 W3_BROWSER=firefox W3_SOCKS_PORT=2080 PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js" node web/tests/e2e_w3.mjs
```

[W6](../docs/design/web/w6.md) запускает Chrome и Firefox с отдельными профилями и обращается к AnimeGO и Kodik. Пути к браузерам задают `CHROME_BIN` и `FIREFOX_BIN`. Локальный dev-server уже обслуживает `/api/episodes`. Для публикации запустите [сервис метаданных](../docs/deployment.md#метаданные-серий-веб-клиента) отдельно.

Проверка [W4](../docs/design/web/w4.md) и [W5](../docs/design/web/w5.md) с двумя веб-клиентами и локальным сервером без браузера и медиапотока — `node web/tests/w4_room.mjs` из корня проекта после сборки.

## Стенд W1

[Открыть стенд](https://pshonhub.mooo.com/). Для проверки конкретного эфира передайте имена каналов в адресе, например `?twitch=stray228&kick=absi`, затем выберите площадку. Для проверки домена в сценарии Node.js задайте `PSHONHUB_W1_DOMAIN=1`. Без этой переменной проверяется IP на порту 9443.

[Результаты и ограничения](../docs/design/web/w1.md). На fin4 опубликован только [index.html](w1/index.html). Страница открывает сторонние плееры после выбора источника. Проверки комнаты и WebRTC выполняет локальный сценарий Puppeteer.

Для повторения на macOS из корня проекта используйте Node.js 22 и отдельный временный каталог.

```sh
work=$(mktemp -d)
cp web/w1/*.mjs "$work/"
npm install --prefix "$work" --ignore-scripts puppeteer-core@24.43.1
export PSHONHUB_W1_DOMAIN=1
node "$work/check.mjs" chrome "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" room
node "$work/check.mjs" chrome "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge" room
node "$work/check.mjs" firefox /Applications/Firefox.app/Contents/MacOS/firefox room
```

Меняйте последний аргумент для отдельных проверок.

| Режим | Что проверяется |
|---|---|
| `room` | Временная приватная комната, второй участник в снимке, закрытие обоих соединений. Лимит сервера — шесть созданий за минуту на IP, у nginx общий адрес. |
| `youtube` | Ролик и IFrame API. Для второго ролика задайте `W1_YOUTUBE=aqz-KE-bpKQ`. Сверяйте состояние после паузы и переходов на 10 и 60 с. Для маршрута через локальный SOCKS5 перед командой задайте `PSHONHUB_W1_PROXY=1` (127.0.0.1:2080). Прокси действует на весь тестовый профиль. |
| `channels` | Twitch и Kick. Подставьте действующие каналы через `W1_TWITCH` и `W1_KICK`. |
| `anime` | Вторая серия на AnimeGO, выбор AniDUB, переход в Kodik и ожидание серии после рекламы. Сценарий расширяет iframe до 1400 px для десктопного меню. |
| `episode` | Прямая ссылка Kodik и проверка событий API. |
| `live` | WebRTC из настольного клиента. Требует запущенного ведущего. |

Без режима сценарий проверяет комнату и все площадки. `retry` пропускает комнату и YouTube. Для отдельных запусков используйте чистые профили. Не сохраняйте временные адреса потоков и данные авторизации.

Для видео сравните время, паузу, mute, громкость, ширину кадра, счётчик аудиобайтов Chromium, наличие аудио Firefox и длительность до и после запуска. Смотрите также события Kodik API. Сценарий диагностический, нулевой код выхода не означает успех всех источников.

Для проверки экрана запустите в отдельном терминале из корня репозитория

```sh
dir=$(mktemp -d)
PSHONHUB_DATA_DIR="$dir/data" PSHONHUB_LIVE_TEST_SOFTWARE=1 build/src/app/pshonhub \
  --selftest "$dir/shots" --selftest-server ws://13.140.92.35:8787 --selftest-live stream
```

После начала эфира добавьте `live` последним аргументом к командам Node.js. Используйте один экземпляр ведущего. Сценарий ищет публичную комнату «Самотест трансляции» с испытательным сигналом. Тест выбирает H.264 High или AV1 по возможностям RTCRtpReceiver. Для успешного результата нужны connected, ненулевые время и ширина, декодированные кадры, включённый звук и положительная энергия аудио. Веб-зритель не переключает общую очередь, поэтому штатный сценарий ведущего без второго настольного клиента завершится по тайм-ауту на шаге 14.

## Пилот W7

Для проверки на действующем стенде создайте отдельную приватную комнату без пароля в приложении и включите запись. Укажите ссылку в `INVITE`, путь к модулю Puppeteer из W2 в `PUPPETEER_CORE_PATH`. Утилита открывает изолированные браузеры, входит по ссылке, включает плееры, пишет позиции каждую секунду и сохраняет снимки раз в минуту. Каталог результатов должен быть новым. Снимки содержат имена участников и очередь. Оставляйте их локально.

```sh
export PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js"
node web/tests/w7_guests.mjs "$INVITE" /tmp/ph-w7-guests 3600 chrome firefox chrome firefox chrome
```

Можно задать `CHROME_BIN`, `FIREFOX_BIN`, `EDGE_BIN` и выбрать `edge` в списке. Повторите на второй машине для проверки независимого маршрута. Часы машин должны быть синхронизированы. Утилита не управляет ведущим и не объединяет файлы разных машин.

Зафиксируйте время перемотки в миллисекундах Unix на машине измерения в `SEEK_MS`. На протяжении следующих 605 секунд не меняйте запись. Укажите домен iframe и число локальных гостей.

```sh
node web/tests/w7_drift.mjs /tmp/ph-w7-guests/samples.jsonl "$SEEK_MS" kodikplayer.com 5
```

Утилита берёт первый замер каждой секунды начиная с пятой секунды после команды. Порог — 1 с между самым ранним и самым поздним кадром по currentTime. Код выхода 0 требует попадания в порог в первом замере и как минимум в 570 из 600 интервалов. Пропуски, паузы и остановка часов не засчитываются. p95Valid и maxValid относятся только к пригодным замерам. Перед интерпретацией проверьте, что сравнивали одну запись без рекламы, по снимкам и длительности. Замер не включает часы настольного клиента.

Отдельная проверка возврата на паузу после завершения показа — `node web/tests/w7_return.mjs wss://pshonhub.mooo.com/ws`. Создаёт временную приватную комнату, имитирует статус готовности и проверяет состояние после снятия удержания. Не передаёт медиаданные. [Отчёт W7](../docs/design/web/w7.md).

## Выпуск W8

Проверка опубликованного сайта (отчёт — [W8](../docs/design/web/w8.md)). Нужны `puppeteer-core` из W2 и Chrome с Firefox. Вход, пароль, Kodik и Twitch (скрипт сам создаёт временные приватные комнаты):

```sh
PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js" \
  node web/tests/w8_live.mjs https://pshonhub.mooo.com wss://pshonhub.mooo.com/ws chrome firefox
```

Экран ведущего. Запустите настольного ведущего с адресом сервера вместе с `/ws` и дождитесь шага 12 («waiting for a viewer»). Самотест ведущего позже завершится ошибкой шага 15, потому что настольного зрителя нет.

```sh
dir=$(mktemp -d)
PSHONHUB_DATA_DIR="$dir/data" PSHONHUB_LIVE_TEST_SOFTWARE=1 build/src/app/pshonhub \
  --selftest "$dir/shots" --selftest-server ws://13.140.92.35:8787/ws --selftest-live stream
PUPPETEER_CORE_PATH="$pup/node_modules/puppeteer-core/lib/esm/puppeteer/puppeteer-core.js" \
  node web/tests/w8_screen.mjs https://pshonhub.mooo.com wss://pshonhub.mooo.com/ws chrome firefox
```

Скрипт ставит эфир в очередь как участник протокола и проверяет у веб-гостей ширину кадра, рост кадров, дорожки audio и video и включённый звук. Для Firefox счётчик кадров берётся из `mozPaintedFrames`.
