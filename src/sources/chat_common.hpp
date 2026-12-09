#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ph::sources {

inline constexpr size_t k_chat_max_author_bytes = 64;
inline constexpr size_t k_chat_max_text_bytes = 500;

// Разбор цвета вида «#RRGGBB» -> 0xRRGGBB.
std::optional<uint32_t> parse_hex_color(std::string_view text);

// Убирает управляющие символы, переводы строк заменяет пробелом и обрезает до max_bytes по UTF-8.
std::string clean_chat_text(std::string_view text, size_t max_bytes);

// Пауза перед повтором подключения (1, 2, 5, 10, 30 с; дальше 30 с).
int64_t chat_backoff_ms(int attempt);

// Браузерный User-Agent для HTTP-запросов к публичным страницам и API площадок.
std::string_view chat_user_agent();

} // namespace ph::sources
