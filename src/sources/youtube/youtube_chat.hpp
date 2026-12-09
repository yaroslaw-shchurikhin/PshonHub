#pragma once

#include "core/result.hpp"
#include "media/chat.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ph::sources {

struct youtube_chat_bootstrap_t {
    std::string m_api_key;
    std::string m_client_version;
    std::string m_continuation;
};

struct youtube_chat_batch_t {
    std::vector<media::chat_message_t> m_messages;
    std::vector<std::string> m_deleted;
    std::vector<std::string> m_cleared_authors;
    std::string m_continuation;
    int64_t m_timeout_ms = 5000;
    bool m_ended = false;
};

// Чат прямого эфира YouTube (анонимный опрос live_chat / youtubei, только чтение).
class youtube_chat_t final : public media::chat_provider_t {
public:
    std::string_view display_name() const override { return "YouTube"; }
    bool supports(const media_item_t& item) const override;
    std::unique_ptr<media::chat_session_t> open(const media_item_t& item, const media::chat_context_t& ctx,
                                                 media::chat_events_t events) override;

    // Разбор начальной страницы и ответов get_live_chat — открыт для юнит-тестов.
    static result_t<youtube_chat_bootstrap_t> parse_bootstrap(std::string_view html);
    static result_t<youtube_chat_batch_t> parse_chat_response(std::string_view body);
};

} // namespace ph::sources
