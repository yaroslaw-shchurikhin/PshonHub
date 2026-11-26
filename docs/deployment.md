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

### TLS (wss://) через Caddy

```bash
PSHONHUB_DOMAIN=watch.example.com docker compose -f deploy/docker-compose.yml --profile tls up -d
```

Caddy получает сертификат Let's Encrypt (нужны открытые порты 80/443 и DNS-запись на сервер) и
проксирует `/ws`. Адрес для клиентов: `wss://watch.example.com/ws`. Сервер запускается с
`--trust-forwarded-for`, чтобы лимиты по IP работали за прокси; **не включайте этот флаг**, если сервер
доступен напрямую — заголовок можно подделать. В режиме TLS имеет смысл не публиковать порт 8787 наружу.

## Без Docker

```bash
meson setup build-server -Dclient=false -Dbuildtype=release && ninja -C build-server
```

```bash
./build-server/src/pshonhub-server --listen 0.0.0.0 --port 8787
```

Параметры (`--help`): `--listen`, `--port`, `--tls-cert`/`--tls-key` (PEM, встроенный TLS без прокси),
`--trust-forwarded-for`, `--max-rooms`, `--max-members`, `--log-level`. Переменные окружения:
`PSHONHUB_LISTEN`, `PSHONHUB_PORT`, `PSHONHUB_TLS_CERT`, `PSHONHUB_TLS_KEY`, `PSHONHUB_TRUST_FORWARDED_FOR`.

Пример unit-файла systemd:

```ini
[Unit]
Description=PshonHub room server
After=network-online.target

[Service]
ExecStart=/usr/local/bin/pshonhub-server --listen 0.0.0.0 --port 8787
DynamicUser=yes
NoNewPrivileges=yes
ProtectSystem=strict
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

## Эксплуатация

- Перезапуск сервера сбрасывает комнаты; клиенты переподключатся, а войти обратно смогут, создав комнату
  заново (сохранение состояния на диск — в roadmap).
- Масштабирование: несколько независимых процессов за балансировщиком с привязкой по идентификатору
  комнаты (комната живёт в одном процессе).
- Логи — в stderr (`docker logs`). `--log-level debug` показывает подключения и события комнат.
