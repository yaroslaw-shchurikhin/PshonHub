#pragma once

#include "media/source.hpp"

#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

namespace ph::sources {

// Локальные медиафайлы. Сам файл не передаётся: в очередь попадает имя и размер,
// а каждый участник находит у себя файл с тем же именем в папках медиатеки.
// Локатор: "<размер в байтах>:<имя файла>".
class local_source_t final : public media::source_t {
public:
    local_source_t();

    const media::source_info_t& info() const override { return m_info; }
    bool accepts(std::string_view input) const override;
    result_t<std::vector<media_item_t>> resolve_input(std::string_view input,
                                                      const media::source_context_t& ctx) override;
    result_t<media::playback_request_t> resolve_playback(const media_item_t& item,
                                                         const media::playback_preferences_t& prefs,
                                                         const media::source_context_t& ctx) override;

    void set_library_folders(std::vector<std::filesystem::path> folders);

    static std::filesystem::path path_from_input(std::string_view input);

private:
    std::optional<std::filesystem::path> locate(const std::string& name, uintmax_t size) const;

    media::source_info_t m_info;
    mutable std::mutex m_mutex;
    std::vector<std::filesystem::path> m_folders;
    std::map<std::string, std::filesystem::path> m_known; // локатор -> путь, добавленные этим клиентом
};

} // namespace ph::sources
