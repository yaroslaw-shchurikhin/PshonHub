#pragma once

#include "core/image_probe.hpp"
#include "core/result.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace ph::server {

struct asset_t {
    std::string m_id;   // SHA-256 содержимого
    image_info_t m_info;
    uint64_t m_size = 0;
    std::filesystem::path m_path;
};

struct asset_store_config_t {
    std::filesystem::path m_dir;
    image_limits_t m_limits;
    uint64_t m_quota_bytes = 2ull * 1024 * 1024 * 1024; // общий объём хранилища
    int64_t m_grace_seconds = 3600; // неиспользуемый файл удаляется не раньше, чем через час
};

// Контентно-адресуемое хранилище изображений: имя файла — SHA-256 содержимого,
// поэтому одинаковые файлы хранятся один раз, а ресурс по идентификатору неизменяем
// (его можно кэшировать бессрочно). Перед записью проверяется фактический формат.
class asset_store_t {
public:
    explicit asset_store_t(asset_store_config_t config);

    result_t<asset_t> put(std::string_view data);
    std::optional<asset_t> get(std::string_view id) const;

    // Удаляет файлы, на которые не ссылается ни одна комната и которые старше grace.
    size_t collect_garbage(const std::set<std::string>& referenced);

    uint64_t used_bytes() const { return m_used; }
    const asset_store_config_t& config() const { return m_config; }

private:
    void scan();

    asset_store_config_t m_config;
    std::map<std::string, asset_t> m_assets;
    uint64_t m_used = 0;
};

} // namespace ph::server
