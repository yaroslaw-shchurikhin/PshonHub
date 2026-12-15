#pragma once

#include "media/streamer.hpp"

#include <string_view>
#include <vector>

namespace ph::sources {

class kick_streamer_t final : public media::streamer_provider_t {
public:
    std::string_view id() const override { return "kick"; }
    std::string_view display_name() const override { return "Kick"; }
    std::string_view badge_code() const override { return "KC"; }
    uint32_t accent_rgb() const override { return 0x53FC18u; }

    std::optional<media::parsed_channel_t> parse_channel(std::string_view input) const override;
    bool matches_queue_item(const media::streamer_channel_t& channel, const media::streamer_status_t& status,
                            const media_item_t& item) const override;
    void check_batch(std::vector<media::streamer_channel_t> channels, const media::streamer_check_context_t& ctx,
                     cancel_token_t cancel,
                     std::function<void(std::vector<media::streamer_status_t>)> on_done) const override;

    // Разбор JSON-ответа kick.com/api/v{1,2}/channels/<slug> (открыто для тестов).
    static media::streamer_status_t parse_channel_response(const media::streamer_channel_t& channel,
                                                           std::string_view body);
};

} // namespace ph::sources
