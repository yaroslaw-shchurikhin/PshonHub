# Сетевой протокол (версия 1)

Транспорт — WebSocket, текстовые кадры, по одному JSON-объекту в кадре. Эндпоинт сервера — `/ws`.
Каждое сообщение имеет поле `"type"`. Клиент может добавить целое `"seq"`: сервер вернёт его в `joined`,
`room_list` и `error`, относящихся к этому запросу.

Время сервера — монотонные миллисекунды (`server_time`, `ref`) или микросекунды (`server_us`) от
произвольной точки отсчёта. Клиенты используют только разности и оценённое смещение.

## Ограничения и защита

| Параметр | Значение |
|---|---|
| размер сообщения | 64 КиБ (сервер); вложенность JSON ≤ 16 |
| строки | корректный UTF-8, длины ограничены (имя 64 Б, название комнаты 80 Б, локатор 2048 Б, заголовок 300 Б) |
| очередь | ≤ 500 элементов, ≤ 50 за одно `queue_add` |
| частота | token bucket: 20 сообщений/с, всплеск 60; нарушители отключаются |
| соединения | ≤ 20 на IP, ≤ 5000 всего; без `hello` за 10 с — отключение |
| комнаты | ≤ 6 созданий в минуту с IP, ≤ 1000 всего; пустая комната живёт 10 мин |
| пароль | PBKDF2-HMAC-SHA256 (20000 итераций, соль 16 Б), ≤ 5 попыток в минуту на сессию |

Идентификатор комнаты — 12 hex-символов из CSPRNG (48 бит): приватные комнаты не перебираются.
Токен членства — 128 бит, сравнение за постоянное время.

## Клиент → сервер

| type | поля | описание |
|---|---|---|
| `hello` | `protocol`, `client`, `name` | первое сообщение; иначе — отключение |
| `ping` | `t0` | сервер отвечает `pong` |
| `list_rooms` | — | список публичных комнат |
| `create_room` | `name`, `visibility` (`public`/`private`), `password`?, `buffering` (`pause_all`/`continue`), `everyone_controls` | создаёт комнату; создатель — владелец |
| `join_room` | `room`, `password`? | вход |
| `resume` | `room`, `member_id`, `token` | восстановление членства после обрыва |
| `leave_room` | — | выход (сервер отвечает `left`) |
| `set_name` | `name` | смена имени |
| `status` | `status`: {`state`, `item`, `pos`, `rev`, `rtt`, `drift`} | состояние плеера участника |
| `play` | `item`, `pos`? | воспроизведение; требуется право `control` |
| `pause` | `item`, `pos` | пауза в позиции |
| `seek` | `item`, `pos` | перемотка (не для эфиров) |
| `set_rate` | `item`, `rate` (0.25…4) | общая скорость |
| `item_ended` | `item` | отчёт о конце элемента (сервер проверяет правдоподобие) |
| `queue_add` | `items`: [media_item], `mode` (`end`/`next`/`play`) | добавление; право `queue` |
| `queue_remove` | `item` | удаление |
| `queue_move` | `item`, `index` | перестановка |
| `queue_play` | `item` | включить элемент; права `queue` и `control` |
| `queue_next` | `from` | следующий элемент, если текущий всё ещё `from` |
| `queue_clear` | — | очистка |
| `queue_update` | `item`: media_item | сведения о своих элементах с теми же `source` и `locator` (см. ниже); право `queue` |
| `queue_shuffle` | — | текущий элемент — первым, остальные — в случайном порядке; право `queue` |
| `set_repeat` | `mode` (`off`/`all`/`one`) | повтор очереди или текущего элемента; право `control` |
| `update_settings` | любые из: `name`, `visibility`, `password`, `owner_key`, `buffering`, `auto_advance`, `skip_sponsors`, `default_perms`, `background` | только владелец |
| `set_permissions` | `member`, `perms`: {`control`, `queue`} | только владелец |
| `transfer_owner` | `member` | только владелец |
| `kick` | `member` | только владелец |
| `claim_owner` | `key` (≤128) | стать владельцем по ключу владельца; любой участник |

Команды воспроизведения содержат `item` — id элемента, к которому они относятся. Если текущий элемент
уже другой, команда отклоняется с кодом `stale`. `queue_next` с полем `from` гарантирует, что два
одновременных «следующий» пропустят ровно один элемент.

### Ключ владельца

Владелец задаёт `owner_key` в `update_settings` (пустая строка — убрать ключ). Сервер хранит только хеш
PBKDF2-SHA256 и сообщает участникам лишь факт наличия ключа (`has_owner_key` в `settings`). Участник,
знающий ключ, отправляет `claim_owner` — например, с другого компьютера, где нет токена членства владельца.
При верном ключе он становится владельцем, прежние владельцы — обычными участниками с правами управления
и очереди; всем рассылается `members`. Ошибки: ключ не задан — `not_found` («owner key is not set»),
неверный ключ — `wrong_password` («wrong owner key»), больше 5 попыток в минуту — `rate_limited`.
Для постоянных комнат хеш сохраняется в каталоге данных сервера и переживает перезапуск; так же сохраняются
их настройки (`settings`, включая фон) — сообщения протокола от этого не меняются.

### Совместимые расширения

`welcome.features` — список расширений протокола 1, которые знает сервер. Клиент пользуется расширением,
только если сервер его назвал; со старым сервером (поля нет) работает как прежде.

| расширение | что добавляет |
|---|---|
| `queue_update` | сообщение `queue_update` — мгновенное добавление |
| `queue_shuffle` | сообщение `queue_shuffle` |
| `repeat` | сообщение `set_repeat` и поле `repeat` в `settings` |
| `skip_sponsors` | поле `skip_sponsors` в `update_settings` и `settings` |
| `companion` | расширение браузера: `companion_code`, `companion_pair`, `companion_auth`, `companion_revoke`, поле `companion` у участника |
| `request_id` | поле `request_id` в командах комнаты, ответ `ack`, флаг `unique` у `queue_add` |

**Расширение браузера.** Участник отправляет `companion_code` и получает `companion_code` {`code`
(`XXXX-XXXX`, Crockford Base32), `expires_in`}. Код одноразовый, действует 5 минут. Расширение отправляет
`companion_pair` {`code`} и получает `companion_token` {`room`, `room_name`, `member_id`, `name`, `token`,
`expires_in`}. Сервер добавляет в комнату участника с `companion: true` и правами выдавшего код. Дальше
расширение входит через `companion_auth` {`room`, `member_id`, `token`} и получает `joined`. Такой участник
всегда `connected: false`, не участвует в синхронизации и не становится владельцем. Ему доступны только
`queue_*`, `play`, `pause`, `seek`, `set_rate`, `set_repeat`, `leave_room`, `companion_revoke`.
`companion_revoke` отзывает доступ (ответ `left`); `kick` владельца тоже отзывает доступ. Сервер хранит
SHA-256 токена; доступ истекает через 30 дней без подключений. Ввод кода: ≤ 10 попыток в минуту с IP,
не больше 20 расширений в комнате. Ошибки: `unauthorized`, `token_expired`, `rate_limited`, `limit`.

**Идентификатор запроса.** Команда комнаты с `request_id` (≤ 64 Б) получает ответ `ack` {`request_id`,
`seq`?, `items`?, `existing`?}. Повтор того же `request_id` не выполняется: сервер отвечает `ack` с
`duplicate: true`. `queue_add` с `unique: true` не добавляет элементы с теми же `source` и `locator`, что
уже в очереди (их id — в `existing`); если добавить нечего — ошибка `duplicate`, а для `mode: "play"` при
праве `control` включается имеющийся элемент.

**Мгновенное добавление.** Получение сведений о видео (yt-dlp) занимает секунды, поэтому клиент сразу
отправляет `queue_add` с заготовкой: `source`, `locator` и, если можно, `thumbnail`, без заголовка (сервер
подставит адрес). Когда сведения получены, клиент отправляет `queue_update` с тем же `source` и `locator`.
Сервер обновляет заголовок (пустой не меняет), автора, превью, длительность и признак эфира у **своих**
(`added_by` — отправитель) элементов с этим адресом и рассылает `queue`; если текущий элемент стал эфиром —
ещё и `playback`. Нет таких элементов — ошибка `not_found`. Если сведения получить не удалось, клиент удаляет
свою заготовку через `queue_remove`.

**Повтор.** `all`: после последнего элемента (`item_ended` или `queue_next`) снова включается первый.
`one`: `item_ended` текущего элемента перезапускает его с начала (шкала `pos = 0`, старт с упреждением);
`queue_next` по-прежнему переходит к следующему.

**Пропуск вставок.** `skip_sponsors` — настройка комнаты. Отрезки клиенты получают сами у источника
(для YouTube — SponsorBlock), сервер о них не знает. Перематывает (`seek` на конец отрезка) один участник:
подключённый, с правом `control` и наименьшим `id`, — чтобы комната не перематывалась несколько раз.
Отрезок пропускается один раз: если вернуться в него перемоткой, он досматривается.

### Элемент очереди

`media_item` от клиента: `source`, `locator`, `title`, `author`?, `thumbnail`? (только http/https),
`duration`, `live`. Поля `id` и `added_by` назначает сервер. Временные URL потоков, cookies и токены
сервисов в протокол не входят.

## Сервер → клиент

| type | поля |
|---|---|
| `welcome` | `protocol`, `server_time_us`, `limits`, `features`? |
| `pong` | `t0`, `server_us` |
| `error` | `code`, `message`, `seq`? |
| `room_list` | `rooms`: [{`id`, `name`, `members`, `has_password`, `now_playing`}] |
| `joined` | `member_id`, `token`, `snapshot`, `server_time` |
| `left` / `kicked` | — |
| `playback` | `playback`: {`timeline`, `hold`, `rev`, `live`}, `server_time` |
| `queue` | `queue`: {`items`, `rev`} |
| `members` | `members`: [{`id`, `name`, `role`, `perms`, `connected`}] |
| `member_status` | `status` (как в `status` клиента + `member`) |
| `settings` | `settings`: {`name`, `visibility`, `has_password`, `has_owner_key`, `buffering`, `default_perms`, `auto_advance`, `repeat`?, `skip_sponsors`?, `background`} |

`snapshot` = {`room`, `settings`, `members`, `statuses`, `queue`, `playback`}.

`timeline` = {`item`, `paused`, `pos`, `ref`, `rate`}: позиция в момент `t` равна
`pos + max(0, t − ref)/1000 · rate`, если не `paused`. `ref` может быть в будущем — это запланированный старт.

`hold`: `none` | `loading` (ждём загрузки элемента у всех) | `buffering` (кто-то буферизует или все
перематываются при политике `pause_all`). Во время удержания `paused = true`.

`rev` монотонно растёт при каждом изменении воспроизведения; клиент отбрасывает сообщения с меньшей ревизией
и указывает ревизию в своих `status`, чтобы сервер мог отличить готовность к текущему событию от устаревшей.

## Фон комнаты

`background` — свойство комнаты в `settings`; приходит в `joined.snapshot` и рассылается всем в `settings`
при каждом изменении (переподключаться не нужно).

```json
{"kind":"image","asset":"<sha256>","origin":"кот.png","w":1920,"h":1080,
 "dim":0.45,"blur":0.15,"fit":"cover","x":0.5,"y":0.5}
```

| поле | значение |
|---|---|
| `kind` | `none` или `image`. Неизвестный вид клиент трактует как `none` — так добавляются будущие виды (анимация, видео, градиент) без новой версии протокола |
| `asset` | идентификатор ресурса — SHA-256 содержимого, ровно 64 символа `[0-9a-f]` |
| `origin` | подпись для интерфейса: имя файла или исходная ссылка |
| `w`, `h` | размеры изображения; **заполняет сервер** по проверенному файлу |
| `dim` | затемнение 0…0.95 |
| `blur` | размытие 0…1 (доля размера изображения, клиент квантует с шагом 0.05) |
| `fit` | `cover` (заполнить с обрезкой), `contain` (вписать), `stretch` (растянуть) |
| `x`, `y` | точка привязки 0…1 для обрезки/размещения |

Сервер принимает `background` с `kind: image`, только если ресурс `asset` уже загружен на сервер
(иначе — ошибка `not_found`). Сами изображения по WebSocket не передаются.

## HTTP API ресурсов

Тот же порт, что и WebSocket. Изображения адресуются хешем содержимого и неизменяемы.

| запрос | описание |
|---|---|
| `POST /api/assets` | тело — файл изображения (до 10 МБ). Ответ `201` `{id, w, h, format, size}` |
| `POST /api/assets/fetch` | тело `{"url": "https://…"}` — сервер сам скачивает изображение. Ответ как выше |
| `GET`/`HEAD /assets/<id>` | файл; `ETag: "<id>"`, `Cache-Control: public, max-age=31536000, immutable`, `If-None-Match` → `304` |

Авторизация загрузки — только владелец комнаты: заголовки `Authorization: Bearer <token членства>`,
`X-PH-Room: <id комнаты>`, `X-PH-Member: <id участника>` (`401` — неизвестное членство, `403` — не владелец).
Частота — не более 12 загрузок в минуту с IP (`429`).

Проверки сервера: фактический формат по сигнатуре и заголовкам (PNG, JPEG, WebP; расширение и
Content-Type игнорируются), размер ≤ 10 МБ, сторона ≤ 8192 px, ≤ 40 Мпикс — без декодирования пикселей.
Ответы с изображением содержат `X-Content-Type-Options: nosniff` и `Content-Security-Policy: default-src 'none'; sandbox`.

Загрузка по ссылке защищена от SSRF: только `http`/`https`, без учётных данных в URL, порты 80/443/8080/8443,
каждый разрешённый IP-адрес проверяется (запрещены loopback, частные сети, CGNAT, link-local и адрес
метаданных облака 169.254.169.254, multicast, зарезервированные диапазоны, IPv4 внутри IPv6), соединение
устанавливается именно с проверенным адресом (без повторного DNS — защита от DNS rebinding), каждый
редирект (не более 3) проверяется заново; таймаут 15 с, тело ≤ 10 МБ.

Файлы, на которые не ссылается ни одна комната, удаляются сервером не раньше чем через час после последней
загрузки (проверка раз в 10 минут). Квота хранилища — 2 ГБ.

## Коды ошибок

`bad_message`, `unsupported_protocol`, `not_in_room`, `room_not_found`, `wrong_password`, `room_full`,
`permission_denied`, `stale`, `rate_limited`, `limit`, `resume_failed`, `server_full`, `not_found`,
`unauthorized`, `token_expired`, `duplicate`.

## Версионирование

Клиент сообщает свою версию в `hello`. Сервер отвечает `welcome` с `protocol = min(клиент, сервер)` или
отклоняет версии ниже `k_min_protocol_version`. Добавление необязательных полей не требует новой версии;
изменение смысла или удаление полей — требует.

## Пример

```json
{"type":"hello","protocol":1,"client":"pshonhub/0.1","name":"Аня"}
{"type":"welcome","protocol":1,"server_time_us":51234567890,"limits":{"max_message":65536,"max_queue":500,"max_members":50}}
{"type":"create_room","name":"Кино","visibility":"private","buffering":"pause_all","everyone_controls":true,"seq":1}
{"type":"queue_add","items":[{"source":"youtube","locator":"https://www.youtube.com/watch?v=aqz-KE-bpKQ","title":"Big Buck Bunny","duration":635,"live":false}],"mode":"end"}
{"type":"playback","playback":{"timeline":{"item":"i1","paused":true,"pos":0,"ref":51234570,"rate":1},"hold":"loading","rev":2,"live":false},"server_time":51234570}
```
