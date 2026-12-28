#include "core/log.hpp"
#include "server/stun_server.hpp"
#include "server/ws_server.hpp"

#include <boost/asio/signal_set.hpp>

#include <charconv>
#include <chrono>
#include <fstream>
#include <optional>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

void print_usage() {
    std::puts(
        "pshonhub-server — сервер комнат совместного просмотра\n"
        "\n"
        "  --listen <addr>        адрес (по умолчанию 0.0.0.0, env PSHONHUB_LISTEN)\n"
        "  --port <n>             порт (по умолчанию 8787, env PSHONHUB_PORT)\n"
        "  --tls-cert <file>      PEM-сертификат для wss:// (env PSHONHUB_TLS_CERT)\n"
        "  --tls-key <file>       PEM-ключ (env PSHONHUB_TLS_KEY)\n"
        "  --trust-forwarded-for  брать IP клиента из X-Forwarded-For (только за своим прокси)\n"
        "  --web-url <url>        веб-адрес для ссылок-приглашений, например https://watch.example.com\n"
        "                         (env PSHONHUB_WEB_URL)\n"
        "  --data-dir <dir>       каталог данных: изображения фонов (по умолчанию ./data, env PSHONHUB_DATA_DIR)\n"
        "  --room <id>:<название> постоянная комната (можно несколько раз), например abc123:Кино\n"
        "  --max-rooms <n>        лимит комнат (по умолчанию 1000)\n"
        "  --max-persistent-rooms <n> лимит постоянных комнат (по умолчанию 100)\n"
        "  --max-members <n>      лимит участников комнаты (по умолчанию 50)\n"
        "  --stun-port <n>        UDP-порт STUN для трансляций (по умолчанию = --port; 0 — выключить,\n"
        "                         env PSHONHUB_STUN_PORT)\n"
        "  --turn-url <url>       сервер TURN, например turn:turn.example.org:3478?transport=udp (можно\n"
        "                         несколько раз)\n"
        "  --turn-secret-file <f> общий секрет TURN REST API (coturn: static-auth-secret)\n"
        "  --log-level <lvl>      trace|debug|info|warn|error\n");
}

template <typename T>
bool parse_number(std::string_view text, T& out) {
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return ec == std::errc() && ptr == text.data() + text.size();
}

const char* env(const char* name) {
    const char* value = std::getenv(name);
    return value && *value ? value : nullptr;
}

} // namespace

int main(int argc, char** argv) {
    using namespace ph;
    log::add_sink(log::stderr_sink());

    server::server_config_t config;
    std::optional<uint16_t> stun_port;
    std::string turn_secret_file;
    if (const char* v = env("PSHONHUB_LISTEN")) {
        config.m_listen_address = v;
    }
    if (const char* v = env("PSHONHUB_PORT")) {
        parse_number(std::string_view(v), config.m_port);
    }
    if (const char* v = env("PSHONHUB_TLS_CERT")) {
        config.m_tls_cert = v;
    }
    if (const char* v = env("PSHONHUB_TLS_KEY")) {
        config.m_tls_key = v;
    }
    if (const char* v = env("PSHONHUB_DATA_DIR")) {
        config.m_data_dir = v;
    }
    if (const char* v = env("PSHONHUB_STUN_PORT")) {
        uint16_t port = 0;
        if (parse_number(std::string_view(v), port)) {
            stun_port = port;
        }
    }
    if (env("PSHONHUB_TRUST_FORWARDED_FOR")) {
        config.m_trust_forwarded_for = true;
    }
    if (const char* v = env("PSHONHUB_WEB_URL")) {
        const auto normalized = protocol::normalize_web_url(v);
        if (!normalized) {
            std::fprintf(stderr, "invalid PSHONHUB_WEB_URL: expected https://<host>[:port] (or loopback http://)\n");
            return 2;
        }
        config.m_service.m_web_url = *normalized;
    }

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto next = [&]() -> std::string_view {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", argv[i]);
                std::exit(2);
            }
            return argv[++i];
        };
        bool ok = true;
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--listen") {
            config.m_listen_address = std::string(next());
        } else if (arg == "--port") {
            ok = parse_number(next(), config.m_port);
        } else if (arg == "--tls-cert") {
            config.m_tls_cert = std::string(next());
        } else if (arg == "--tls-key") {
            config.m_tls_key = std::string(next());
        } else if (arg == "--trust-forwarded-for") {
            config.m_trust_forwarded_for = true;
        } else if (arg == "--web-url") {
            const auto normalized = protocol::normalize_web_url(next());
            if (!normalized) {
                std::fprintf(stderr, "--web-url expects https://<host>[:port] (or loopback http://)\n");
                return 2;
            }
            config.m_service.m_web_url = *normalized;
        } else if (arg == "--data-dir") {
            config.m_data_dir = std::string(next());
        } else if (arg == "--room") {
            const auto room = room::parse_persistent_room(next());
            if (!room) {
                std::fprintf(stderr, "--room expects <id>:<name>, id of [a-z0-9]\n");
                return 2;
            }
            config.m_service.m_persistent_rooms.push_back(*room);
        } else if (arg == "--max-rooms") {
            ok = parse_number(next(), config.m_service.m_max_rooms);
        } else if (arg == "--max-persistent-rooms") {
            ok = parse_number(next(), config.m_service.m_max_persistent_rooms);
        } else if (arg == "--max-members") {
            ok = parse_number(next(), config.m_service.m_max_members_per_room);
        } else if (arg == "--stun-port") {
            uint16_t port = 0;
            ok = parse_number(next(), port);
            stun_port = port;
        } else if (arg == "--turn-url") {
            const auto url = next();
            ok = url.starts_with("turn:") || url.starts_with("turns:");
            config.m_service.m_turn_urls.emplace_back(url);
        } else if (arg == "--turn-secret-file") {
            turn_secret_file = std::string(next());
        } else if (arg == "--log-level") {
            const auto level = next();
            if (level == "trace") {
                log::set_min_level(log::level_t::trace);
            } else if (level == "debug") {
                log::set_min_level(log::level_t::debug);
            } else if (level == "warn") {
                log::set_min_level(log::level_t::warn);
            } else if (level == "error") {
                log::set_min_level(log::level_t::error);
            }
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            print_usage();
            return 2;
        }
        if (!ok) {
            std::fprintf(stderr, "invalid value for %s\n", argv[i - 1]);
            return 2;
        }
    }
    if (config.m_tls_cert.empty() != config.m_tls_key.empty()) {
        std::fprintf(stderr, "--tls-cert and --tls-key must be used together\n");
        return 2;
    }

    if (!turn_secret_file.empty()) {
        std::ifstream in(turn_secret_file);
        std::getline(in, config.m_service.m_turn_secret);
        while (!config.m_service.m_turn_secret.empty() &&
               (config.m_service.m_turn_secret.back() == '\r' || config.m_service.m_turn_secret.back() == ' ')) {
            config.m_service.m_turn_secret.pop_back();
        }
        if (config.m_service.m_turn_secret.empty()) {
            std::fprintf(stderr, "cannot read TURN secret from %s\n", turn_secret_file.c_str());
            return 2;
        }
    }
    if (!config.m_service.m_turn_urls.empty() && config.m_service.m_turn_secret.empty()) {
        std::fprintf(stderr, "--turn-url requires --turn-secret-file\n");
        return 2;
    }
    config.m_service.m_unix_seconds = [] {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
    };

    try {
        boost::asio::io_context io(1);
        server::stun_server_t stun(io);
        const uint16_t wanted_stun = stun_port.value_or(config.m_port);
        if (wanted_stun != 0) {
            config.m_service.m_stun_port = stun.start(config.m_listen_address, wanted_stun);
        }
        server::ws_server_t server(io, config);
        server.start();
        boost::asio::signal_set signals(io, SIGINT, SIGTERM);
        signals.async_wait([&](const boost::system::error_code&, int) {
            log::info("server", "shutting down");
            server.flush_state();
            server.stop();
            stun.stop();
            io.stop();
        });
        io.run();
    } catch (const std::exception& e) {
        log::error("server", "fatal: {}", e.what());
        return 1;
    }
    return 0;
}
