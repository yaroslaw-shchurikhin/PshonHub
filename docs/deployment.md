# Развёртывание сервера комнат

Сервер — один исполняемый файл без GUI и внешних сервисов, состояние хранится в памяти.
Весь ввод-вывод и логика работают в одном потоке: один процесс уверенно держит сотни комнат,
так как через сервер идут только небольшие сообщения управления (видео не проксируется).

## Docker Compose

```bash
docker compose -f deploy/docker-compose.yml up -d
```

- `ws://<хост>:8787/ws`, `GET /health` → `{"status":"ok","protocol":1,"rooms":N,"sessions":M}`.
- Контейнер: непривилегированный пользователь, `read_only`, `cap_drop: ALL`, лимит памяти 256 МБ.
- Том `pshonhub_data` → `/data`: изображения фонов комнат (`/data/assets/<sha256>.<ext>`). Неиспользуемые
  файлы удаляются автоматически; квота — 2 ГБ.

### TLS (wss://) через Caddy

```bash
PSHONHUB_DOMAIN=watch.example.com docker compose -f deploy/docker-compose.tls.yml up -d
```

Отдельный файл Compose: Caddy получает сертификат Let's Encrypt (нужны открытые порты 80/443 и DNS-запись
на сервер) и проксирует `/ws`, `/api/*`, `/assets/*`, `/health`. Адрес для клиентов: `wss://watch.example.com/ws`.
Порт сервера в этом варианте наружу **не публикуется** — к нему можно попасть только через Caddy, поэтому
сервер запускается с `--trust-forwarded-for` и берёт IP клиента для лимитов из `X-Forwarded-For`
(Caddy не доверяет этому заголовку от клиентов и выставляет его сам). В обычном `docker-compose.yml` порт
опубликован напрямую, и флаг **не используется**: иначе любой клиент мог бы подставить чужой IP.

## Без Docker

```bash
meson setup build-server -Dclient=false -Dbuildtype=release && ninja -C build-server
```

```bash
./build-server/src/pshonhub-server --listen 0.0.0.0 --port 8787
```

Параметры (`--help`): `--listen`, `--port`, `--data-dir` (каталог изображений фонов, по умолчанию `./data`),
`--room <id>:<название>` (постоянная комната, можно несколько раз),
`--tls-cert`/`--tls-key` (PEM, встроенный TLS без прокси),
`--trust-forwarded-for`, `--max-rooms`, `--max-members`, `--log-level`. Переменные окружения:
`PSHONHUB_LISTEN`, `PSHONHUB_PORT`, `PSHONHUB_DATA_DIR`, `PSHONHUB_TLS_CERT`, `PSHONHUB_TLS_KEY`,
`PSHONHUB_TRUST_FORWARDED_FOR`.

Помимо `/ws` сервер обслуживает HTTP API фонов (`/api/assets`, `/assets/<id>`, см. [protocol.md](protocol.md)).
Обратный прокси должен пропускать эти пути и тела запросов до 11 МБ (в `deploy/Caddyfile` это настроено).
Серверу нужен исходящий доступ в Интернет только для загрузки фонов по ссылке.

Пример unit-файла systemd:

```ini
[Unit]
Description=PshonHub room server
After=network-online.target

[Service]
ExecStart=/usr/local/bin/pshonhub-server --listen 0.0.0.0 --port 8787 --data-dir /var/lib/pshonhub
DynamicUser=yes
StateDirectory=pshonhub
NoNewPrivileges=yes
ProtectSystem=strict
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

### Постоянные комнаты

Обычная комната удаляется через 10 минут после того, как из неё все вышли. Комната, заданная
`--room abc123def456:Кино`, создаётся при старте, не удаляется и сохраняет идентификатор между
перезапусками — ссылка-приглашение `pshonhub://join?server=…&room=abc123def456` остаётся рабочей.
Владельцем становится первый вошедший (и снова первый вошедший, если комната опустела). Комната
приватная: в общий список не попадает, войти можно только по идентификатору, поэтому используйте
неугадываемый id (например, `openssl rand -hex 6`). Очередь и фон сохраняются, пока работает сервер.

## Эксплуатация

- Перезапуск сервера сбрасывает комнаты (сохранение состояния на диск — в roadmap); файлы фонов на диске
  сохраняются и удаляются сборщиком, если на них больше не ссылается ни одна комната.
- Масштабирование: несколько независимых процессов за балансировщиком с привязкой по идентификатору
  комнаты (комната живёт в одном процессе).
- Логи — в stderr (`docker logs`). `--log-level debug` показывает подключения и события комнат.
