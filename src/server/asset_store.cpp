#include "server/asset_store.hpp"

#include "core/log.hpp"
#include "net/sha256.hpp"
#include "protocol/types.hpp"

#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <iterator>
#include <vector>

namespace ph::server {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view k_log = "assets";

} // namespace

asset_store_t::asset_store_t(asset_store_config_t config) : m_config(std::move(config)) {
    std::error_code ec;
    fs::create_directories(m_config.m_dir, ec);
    if (ec) {
        log::error(k_log, "cannot create {}: {}", m_config.m_dir.string(), ec.message());
    }
    scan();
}

void asset_store_t::scan() {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(m_config.m_dir, ec)) {
        const fs::path& path = entry.path();
        const std::string id = path.stem().string();
        if (!entry.is_regular_file(ec) || !protocol::is_asset_id(id)) {
            continue;
        }
        // Повторная проверка содержимого при старте: файл мог быть изменён снаружи.
        std::ifstream in(path, std::ios::binary);
        const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto info = validate_image(as_bytes(data), m_config.m_limits);
        if (!info || net::sha256_hex(data) != id) {
            log::warn(k_log, "removing invalid asset {}", path.filename().string());
            fs::remove(path, ec);
            continue;
        }
        m_assets[id] = asset_t{id, *info, data.size(), path};
        m_used += data.size();
    }
    log::info(k_log, "{} assets, {} MiB in {}", m_assets.size(), m_used / (1024 * 1024), m_config.m_dir.string());
}

result_t<asset_t> asset_store_t::put(std::string_view data) {
    auto info = validate_image(as_bytes(data), m_config.m_limits);
    if (!info) {
        return info.error();
    }
    const std::string id = net::sha256_hex(data);
    if (auto existing = get(id)) {
        // Обновляем время, чтобы свежезагруженный файл не удалил сборщик мусора.
        std::error_code ec;
        fs::last_write_time(existing->m_path, fs::file_time_type::clock::now(), ec);
        return *existing;
    }
    if (m_used + data.size() > m_config.m_quota_bytes) {
        return make_error(errc_t::limit_exceeded, "хранилище сервера заполнено");
    }
    const fs::path path = m_config.m_dir / std::format("{}.{}", id, file_extension(info->m_format));
    const fs::path temp = path.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!out) {
            return make_error(errc_t::internal, "не удалось записать файл");
        }
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(temp, ec);
        return make_error(errc_t::internal, std::format("не удалось сохранить файл: {}", ec.message()));
    }
    asset_t asset{id, *info, data.size(), path};
    m_assets[id] = asset;
    m_used += data.size();
    log::info(k_log, "stored {} ({}×{}, {} KiB)", id.substr(0, 12), info->m_width, info->m_height, data.size() / 1024);
    return asset;
}

std::optional<asset_t> asset_store_t::get(std::string_view id) const {
    const auto it = m_assets.find(std::string(id));
    if (it == m_assets.end()) {
        return std::nullopt;
    }
    return it->second;
}

size_t asset_store_t::collect_garbage(const std::set<std::string>& referenced) {
    const auto now = fs::file_time_type::clock::now();
    size_t removed = 0;
    for (auto it = m_assets.begin(); it != m_assets.end();) {
        std::error_code ec;
        const auto modified = fs::last_write_time(it->second.m_path, ec);
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - modified).count();
        if (referenced.contains(it->first) || (!ec && age < m_config.m_grace_seconds)) {
            ++it;
            continue;
        }
        fs::remove(it->second.m_path, ec);
        m_used -= std::min(m_used, it->second.m_size);
        it = m_assets.erase(it);
        ++removed;
    }
    if (removed > 0) {
        log::info(k_log, "removed {} unused assets", removed);
    }
    return removed;
}

} // namespace ph::server
