#include "tools/zip_extract.hpp"

#include <zlib.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace ph::tools {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t k_eocd_sig = 0x06054b50;
constexpr uint32_t k_central_sig = 0x02014b50;
constexpr uint32_t k_local_sig = 0x04034b50;
constexpr size_t k_eocd_size = 22;
constexpr size_t k_central_size = 46;
constexpr size_t k_local_size = 30;
constexpr uint16_t k_method_stored = 0;
constexpr uint16_t k_method_deflate = 8;
constexpr uint16_t k_flag_encrypted = 0x1;
constexpr uint8_t k_host_unix = 3;
constexpr uint32_t k_unix_type_mask = 0170000;
constexpr uint32_t k_unix_symlink = 0120000;

uint16_t u16(std::string_view d, size_t at) {
    return static_cast<uint16_t>(static_cast<uint8_t>(d[at]) | (static_cast<uint8_t>(d[at + 1]) << 8));
}

uint32_t u32(std::string_view d, size_t at) {
    return static_cast<uint32_t>(u16(d, at)) | (static_cast<uint32_t>(u16(d, at + 2)) << 16);
}

struct entry_t {
    std::string m_name;
    uint16_t m_method = 0;
    uint16_t m_flags = 0;
    uint32_t m_crc = 0;
    uint32_t m_compressed = 0;
    uint32_t m_size = 0;
    uint32_t m_local_offset = 0;
    uint32_t m_unix_mode = 0; // 0 — архив создан не в unix
};

// Имя записи должно быть относительным путём без выхода за каталог назначения.
bool safe_name(std::string_view name) {
    if (name.empty() || name.size() > 1024 || name.front() == '/' || name.front() == '\\') {
        return false;
    }
    if (name.find('\\') != std::string_view::npos || name.find(':') != std::string_view::npos ||
        name.find('\0') != std::string_view::npos) {
        return false;
    }
    size_t start = 0;
    while (start <= name.size()) {
        const size_t end = std::min(name.find('/', start), name.size());
        const std::string_view part = name.substr(start, end - start);
        if (part == "..") {
            return false;
        }
        start = end + 1;
    }
    return true;
}

result_t<std::vector<entry_t>> read_directory(std::string_view d, const zip_limits_t& limits) {
    if (d.size() < k_eocd_size) {
        return make_error(errc_t::parse, "zip: слишком короткий архив");
    }
    // Конец центрального каталога ищем с конца: после него может идти комментарий до 64 КиБ.
    size_t eocd = std::string_view::npos;
    const size_t lowest = d.size() > k_eocd_size + 0xFFFF ? d.size() - k_eocd_size - 0xFFFF : 0;
    for (size_t at = d.size() - k_eocd_size + 1; at-- > lowest;) {
        if (u32(d, at) == k_eocd_sig) {
            eocd = at;
            break;
        }
    }
    if (eocd == std::string_view::npos) {
        return make_error(errc_t::parse, "zip: не найден центральный каталог");
    }
    const uint16_t count = u16(d, eocd + 10);
    const uint32_t dir_size = u32(d, eocd + 12);
    const uint32_t dir_offset = u32(d, eocd + 16);
    if (count == 0xFFFF || dir_offset == 0xFFFFFFFF) {
        return make_error(errc_t::unsupported, "zip64 не поддерживается");
    }
    if (count > limits.m_max_entries) {
        return make_error(errc_t::limit_exceeded, "zip: слишком много файлов");
    }
    if (static_cast<uint64_t>(dir_offset) + dir_size > eocd) {
        return make_error(errc_t::parse, "zip: повреждён центральный каталог");
    }
    std::vector<entry_t> entries;
    entries.reserve(count);
    size_t at = dir_offset;
    for (uint16_t i = 0; i < count; ++i) {
        if (at + k_central_size > eocd || u32(d, at) != k_central_sig) {
            return make_error(errc_t::parse, "zip: повреждена запись каталога");
        }
        entry_t e;
        const uint8_t host = static_cast<uint8_t>(d[at + 5]);
        e.m_flags = u16(d, at + 8);
        e.m_method = u16(d, at + 10);
        e.m_crc = u32(d, at + 16);
        e.m_compressed = u32(d, at + 20);
        e.m_size = u32(d, at + 24);
        const uint16_t name_len = u16(d, at + 28);
        const uint16_t extra_len = u16(d, at + 30);
        const uint16_t comment_len = u16(d, at + 32);
        if (host == k_host_unix) {
            e.m_unix_mode = u32(d, at + 38) >> 16;
        }
        e.m_local_offset = u32(d, at + 42);
        if (at + k_central_size + name_len > eocd) {
            return make_error(errc_t::parse, "zip: повреждено имя файла");
        }
        e.m_name = std::string(d.substr(at + k_central_size, name_len));
        at += k_central_size + name_len + extra_len + comment_len;
        entries.push_back(std::move(e));
    }
    return entries;
}

result_t<std::string> read_data(std::string_view d, const entry_t& e) {
    if (static_cast<uint64_t>(e.m_local_offset) + k_local_size > d.size() || u32(d, e.m_local_offset) != k_local_sig) {
        return make_error(errc_t::parse, std::format("zip: повреждён заголовок {}", e.m_name));
    }
    const uint64_t data_at =
        static_cast<uint64_t>(e.m_local_offset) + k_local_size + u16(d, e.m_local_offset + 26) + u16(d, e.m_local_offset + 28);
    if (data_at + e.m_compressed > d.size()) {
        return make_error(errc_t::parse, std::format("zip: обрезаны данные {}", e.m_name));
    }
    const std::string_view packed = d.substr(static_cast<size_t>(data_at), e.m_compressed);
    std::string out;
    if (e.m_method == k_method_stored) {
        if (e.m_compressed != e.m_size) {
            return make_error(errc_t::parse, std::format("zip: неверный размер {}", e.m_name));
        }
        out.assign(packed);
    } else {
        out.resize(e.m_size);
        z_stream z{};
        if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
            return make_error(errc_t::internal, "zip: zlib не инициализирован");
        }
        z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(packed.data()));
        z.avail_in = static_cast<uInt>(packed.size());
        z.next_out = reinterpret_cast<Bytef*>(out.data());
        z.avail_out = static_cast<uInt>(out.size());
        const int rc = inflate(&z, Z_FINISH);
        const uLong produced = z.total_out;
        inflateEnd(&z);
        // Объявленный размер — верхняя граница: больше распаковать нельзя (защита от «бомб»).
        if (rc != Z_STREAM_END || produced != e.m_size) {
            return make_error(errc_t::parse, std::format("zip: не удалось распаковать {}", e.m_name));
        }
    }
    const uLong crc = crc32(crc32(0L, Z_NULL, 0), reinterpret_cast<const Bytef*>(out.data()), static_cast<uInt>(out.size()));
    if (crc != e.m_crc) {
        return make_error(errc_t::parse, std::format("zip: неверная CRC {}", e.m_name));
    }
    return out;
}

} // namespace

status_t extract_zip(std::string_view archive, const fs::path& destination, const zip_limits_t& limits) {
    if (archive.size() > std::numeric_limits<uint32_t>::max()) {
        return make_error(errc_t::unsupported, "zip64 не поддерживается");
    }
    auto entries = read_directory(archive, limits);
    if (!entries) {
        return entries.error();
    }
    uint64_t total = 0;
    for (const auto& e : *entries) {
        if (!safe_name(e.m_name)) {
            return make_error(errc_t::permission_denied, std::format("zip: недопустимое имя «{}»", e.m_name));
        }
        if ((e.m_unix_mode & k_unix_type_mask) == k_unix_symlink) {
            return make_error(errc_t::permission_denied, std::format("zip: символическая ссылка «{}»", e.m_name));
        }
        if ((e.m_flags & k_flag_encrypted) != 0 || (e.m_method != k_method_stored && e.m_method != k_method_deflate)) {
            return make_error(errc_t::unsupported, std::format("zip: неподдерживаемый формат «{}»", e.m_name));
        }
        total += e.m_size;
        if (total > limits.m_max_total_size) {
            return make_error(errc_t::limit_exceeded, "zip: распакованный размер превышает лимит");
        }
    }
    std::error_code ec;
    fs::create_directories(destination, ec);
    if (ec) {
        return make_error(errc_t::internal, std::format("не удалось создать {}: {}", destination.string(), ec.message()));
    }
    for (const auto& e : *entries) {
        const fs::path target = destination / fs::path(std::u8string(e.m_name.begin(), e.m_name.end()));
        if (e.m_name.ends_with('/')) {
            fs::create_directories(target, ec);
            continue;
        }
        auto data = read_data(archive, e);
        if (!data) {
            return data.error();
        }
        fs::create_directories(target.parent_path(), ec);
        {
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out.write(data->data(), static_cast<std::streamsize>(data->size()));
            if (!out) {
                return make_error(errc_t::internal, std::format("не удалось записать {}", target.string()));
            }
        }
#if !defined(_WIN32)
        // Права из архива: только биты исполнения, без setuid/setgid и записи для всех.
        auto perms = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read;
        if ((e.m_unix_mode & 0111) != 0) {
            perms |= fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
        }
        fs::permissions(target, perms, ec);
#endif
    }
    return status_t{};
}

} // namespace ph::tools
