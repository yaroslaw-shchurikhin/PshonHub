#pragma once

#include "core/result.hpp"

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace ph::tools {

struct zip_limits_t {
    uint64_t m_max_total_size = 512ull * 1024 * 1024; // суммарный распакованный размер
    uint32_t m_max_entries = 10000;
};

// Распаковка zip-архива из памяти в пустой каталог. Поддерживаются методы stored и deflate,
// без zip64 и шифрования. Отклоняются абсолютные пути, «..», символические ссылки и
// записи с неверной CRC — архив целиком считается недоверенным, даже после проверки хеша.
status_t extract_zip(std::string_view archive, const std::filesystem::path& destination, const zip_limits_t& limits = {});

} // namespace ph::tools
