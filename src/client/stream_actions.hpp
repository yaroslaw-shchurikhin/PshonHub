#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace ph::client {

class room_client_t;
class playback_controller_t;

// Действия над эфиром участника. Раздел «Эфиры» адресует каждое действие id эфира и выполняет
// его только через app_t::run_stream_action — так этап с несколькими эфирами меняет одну точку.
enum class stream_action_t {
    watch_here,     // смотреть у себя, не меняя очередь комнаты
    return_to_room, // закрыть эфир у себя и вернуться к воспроизведению комнаты
    show_to_all,    // поставить в очередь комнаты и включить у всех
    stop,           // остановить чужой эфир (владелец комнаты)
};

// Что известно о комнате и эфире для решения, какие действия показать.
struct stream_action_context_t {
    bool m_live = false;           // сборка с трансляциями и сервер с расширением live
    bool m_exists = false;         // эфир есть в списке комнаты
    bool m_own = false;            // эфир свой
    bool m_watching_here = false;  // этот эфир сейчас открыт у себя
    bool m_can_edit_queue = false;
    bool m_is_owner = false;
};

struct stream_action_state_t {
    bool m_visible = false;
    bool m_enabled = false;
    const char* m_reason = nullptr; // почему недоступно — для подсказки
};

// Права и возможности сервера → видимость и доступность действия. Чистая функция.
stream_action_state_t stream_action_state(stream_action_t action, const stream_action_context_t& context);

// Контекст из текущего состояния комнаты и воспроизведения. live_built — сборка с трансляциями.
stream_action_context_t stream_action_context(const room_client_t& room, const playback_controller_t& playback,
                                              std::string_view stream_id, bool live_built);

// Id эфира, который сейчас открыт у себя (одиночный просмотр), если открыт.
std::optional<std::string> watched_here_stream(const playback_controller_t& playback);

} // namespace ph::client
