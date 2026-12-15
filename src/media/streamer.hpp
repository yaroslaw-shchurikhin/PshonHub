#pragma once

#include "core/cancel.hpp"
#include "core/media_item.hpp"
#include "net/proxy.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace boost::asio {
class io_context;
}

namespace ph::net {
class http_client_t;
}

namespace ph::media {

struct streamer_channel_t {
    std::string m_id;
    std::string m_platform;
    std::string m_channel;
    std::string m_locator;
    std::string m_name;
};

struct parsed_channel_t {
    std::string m_platform;
    std::string m_channel;
    std::string m_locator;
    std::string m_name;
};

enum class streamer_check_state_t { unknown, checking, live, offline, error };

struct streamer_status_t {
    std::string m_streamer_id;
    streamer_check_state_t m_state = streamer_check_state_t::unknown;
    std::string m_display_name;
    std::string m_title;
    std::string m_watch_url;
    int64_t m_viewers = 0;
    std::string m_error;
};

struct streamer_check_context_t {
    boost::asio::io_context* m_io = nullptr;
    net::http_client_t* m_http = nullptr;
    std::optional<net::socks_proxy_t> m_proxy;
};

// Провайдер проверки статуса прямых эфиров каналов площадки.
// Специфика конкретных сайтов остаётся внутри модуля src/sources/*.
class streamer_provider_t {
public:
    virtual ~streamer_provider_t() = default;
    virtual std::string_view id() const = 0;
    virtual std::string_view display_name() const = 0;
    virtual std::string_view badge_code() const = 0;
    virtual uint32_t accent_rgb() const = 0;

    virtual std::optional<parsed_channel_t> parse_channel(std::string_view input) const = 0;
    virtual bool matches_queue_item(const streamer_channel_t& channel, const streamer_status_t& status,
                                    const media_item_t& item) const = 0;
    // Запускает асинхронную проверку пачки каналов этой площадки и вызывает on_done в потоке io_context
    // (или сразу синхронно, если ctx.m_http не задан или список пуст).
    virtual void check_batch(std::vector<streamer_channel_t> channels, const streamer_check_context_t& ctx,
                             cancel_token_t cancel,
                             std::function<void(std::vector<streamer_status_t>)> on_done) const = 0;
};

class streamer_registry_t {
public:
    void add(std::unique_ptr<streamer_provider_t> provider) { m_providers.push_back(std::move(provider)); }

    const std::vector<std::unique_ptr<streamer_provider_t>>& providers() const { return m_providers; }

    const streamer_provider_t* find(std::string_view platform_id) const {
        for (const auto& provider : m_providers) {
            if (provider->id() == platform_id) {
                return provider.get();
            }
        }
        return nullptr;
    }

    std::optional<parsed_channel_t> parse(std::string_view input) const {
        for (const auto& provider : m_providers) {
            if (auto parsed = provider->parse_channel(input)) {
                return parsed;
            }
        }
        return std::nullopt;
    }

private:
    std::vector<std::unique_ptr<streamer_provider_t>> m_providers;
};

} // namespace ph::media
