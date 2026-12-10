#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ph::str {

inline std::string_view trim(std::string_view s) {
    const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && is_space(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && is_space(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

inline std::string to_lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

inline bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::ranges::equal(a, b, [](unsigned char x, unsigned char y) {
               return std::tolower(x) == std::tolower(y);
           });
}

inline bool istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

inline bool iends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && iequals(s.substr(s.size() - suffix.size()), suffix);
}

inline std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (true) {
        const size_t pos = s.find(sep, start);
        if (pos == std::string_view::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

// Проверка корректности UTF-8 (сервер отклоняет строки с битыми последовательностями).
bool is_valid_utf8(std::string_view s);

// Обрезает строку до max_bytes, не разрывая многобайтовый символ UTF-8.
std::string truncate_utf8(std::string_view s, size_t max_bytes);

// Приводит ASCII, Latin-1/Latin Extended-A и кириллицу в UTF-8 к нижнему регистру;
// битые байты UTF-8 копируются без изменений.
std::string to_lower_utf8(std::string_view s);

// Форматирование секунд как H:MM:SS / M:SS.
std::string format_duration(double seconds);

std::string percent_decode(std::string_view s, bool plus_as_space = false);

struct url_t {
    std::string m_scheme; // в нижнем регистре
    std::string m_user;
    std::string m_password;
    std::string m_host;   // без квадратных скобок для IPv6
    uint16_t m_port = 0;  // 0 — порт по умолчанию для схемы
    std::string m_target; // путь + запрос, начинается с '/'

    uint16_t effective_port() const;
    std::string host_port() const;
};

std::optional<url_t> parse_url(std::string_view text);

// Значение параметра запроса (?a=b&c=d), с percent-декодированием.
std::optional<std::string> query_param(std::string_view target, std::string_view key);

// Заменяет http(s)-адреса в тексте именами хостов (для сообщений об ошибках: адреса потоков
// длинные и содержат подписи доступа).
std::string shorten_urls(std::string_view text);

} // namespace ph::str
