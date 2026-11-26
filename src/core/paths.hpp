#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace ph {

// Внутри приложения все строки — UTF-8. На Windows пути хранятся в UTF-16,
// поэтому преобразование идёт явно через char8_t.
inline std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

inline std::filesystem::path utf8_to_path(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

} // namespace ph
