#include "core/log.hpp"
#include "server/ws_server.hpp"

#include <boost/asio/signal_set.hpp>

#include <charconv>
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
        "  --data-dir <dir>       каталог данных: изображения фонов (по умолчанию ./data, env PSHONHUB_DATA_DIR)\n"
        "  --room <id>:<название> постоянная комната (можно несколько раз), например abc123:Кино\n"
        "  --max-rooms <n>        лимит комнат (по умолчанию 1000)\n"
        "  --max-members <n>      лимит участников комнаты (по умолчанию 50)\n"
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
    if (env("PSHONHUB_TRUST_FORWARDED_FOR")) {
        config.m_trust_forwarded_for = true;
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
        } else if (arg == "--max-members") {
            ok = parse_number(next(), config.m_service.m_max_members_per_room);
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

    try {
        boost::asio::io_context io(1);
        server::ws_server_t server(io, config);
        server.start();
        boost::asio::signal_set signals(io, SIGINT, SIGTERM);
        signals.async_wait([&](const boost::system::error_code&, int) {
            log::info("server", "shutting down");
            server.flush_state();
            server.stop();
            io.stop();
        });
        io.run();
    } catch (const std::exception& e) {
        log::error("server", "fatal: {}", e.what());
        return 1;
    }
    return 0;
}
