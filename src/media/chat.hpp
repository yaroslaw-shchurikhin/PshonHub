#pragma once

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

enum class chat_badge_t : uint8_t {
    broadcaster,
    moderator,
    vip,
    subscriber,
    member,
    founder,
    verified,
};

struct chat_message_t {
    std::string m_id;                // id на площадке (для удаления), может быть пустым
    std::string m_author;
    std::string m_author_id;         // для удаления всех сообщений автора (бан/таймаут)
    std::optional<uint32_t> m_color; // 0xRRGGBB, если площадка сообщила
    std::vector<chat_badge_t> m_badges;
    std::string m_text;              // UTF-8, эмоуты — текстом
    bool m_highlight = false;        // Super Chat, Bits, подписка
    std::string m_highlight_label;   // «Super Chat · 100 ₽», «Bits · 500»
};

enum class chat_state_t { connecting, connected, ended, failed };

// Колбэки вызываются в потоке io_context, в том числе возможен вызов уже после close() —
// получатель отсекает устаревшие события по поколению сессии.
struct chat_events_t {
    std::function<void(std::vector<chat_message_t>)> m_on_messages;
    std::function<void(std::vector<std::string> ids)> m_on_deleted;
    std::function<void(std::string author_id)> m_on_author_cleared;
    std::function<void(chat_state_t, std::string text)> m_on_state;
};

struct chat_context_t {
    boost::asio::io_context* m_io = nullptr;
    net::http_client_t* m_http = nullptr;
    std::optional<net::socks_proxy_t> m_proxy;
};

class chat_session_t {
public:
    virtual ~chat_session_t() = default;
    virtual void close() = 0;
};

// Провайдер чата площадки (только чтение). Специфика конкретных сайтов остаётся внутри модуля.
class chat_provider_t {
public:
    virtual ~chat_provider_t() = default;
    virtual std::string_view display_name() const = 0; // «Twitch», «YouTube», «Kick»
    // Быстро, без сети, можно вызывать из GUI-потока: понимает ли провайдер элемент (эфир канала).
    virtual bool supports(const media_item_t& item) const = 0;
    virtual std::unique_ptr<chat_session_t> open(const media_item_t& item, const chat_context_t& ctx,
                                                 chat_events_t events) = 0;
};

class chat_registry_t {
public:
    void add(std::unique_ptr<chat_provider_t> provider) { m_providers.push_back(std::move(provider)); }

    chat_provider_t* find(const media_item_t& item) const {
        for (const auto& provider : m_providers) {
            if (provider->supports(item)) {
                return provider.get();
            }
        }
        return nullptr;
    }

private:
    std::vector<std::unique_ptr<chat_provider_t>> m_providers;
};

} // namespace ph::media
