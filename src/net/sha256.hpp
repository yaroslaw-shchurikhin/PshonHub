#pragma once

#include <string>
#include <string_view>

namespace ph::net {

// SHA-256 в нижнем регистре hex (идентификаторы ресурсов, проверка загрузок).
std::string sha256_hex(std::string_view data);

} // namespace ph::net
