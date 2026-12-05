#include "platform/update_layout.hpp"

#include <pshon/updater/helper.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace updater = pshon::updater;

std::filesystem::path log_file(const std::vector<std::string>& args) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "--result") {
            const std::u8string result(args[i + 1].begin(), args[i + 1].end());
            return std::filesystem::path(result).parent_path().parent_path() / "pshonhub-updater.log";
        }
    }
    return {};
}

std::string_view level_name(updater::log_level_t level) {
    switch (level) {
    case updater::log_level_t::info: return "info";
    case updater::log_level_t::warning: return "warn";
    case updater::log_level_t::error: return "error";
    }
    return "info";
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args = ph::platform::utf8_arguments(argc, argv);
    const ph::platform::update_layout_t layout = ph::platform::update_layout();
    std::ofstream log;
    if (const auto file = log_file(args); !file.empty()) {
        log.open(file, std::ios::app);
    }
    updater::helper_config_t config;
    config.m_app_name = "PshonHub";
    config.m_instance_lock = "pshonhub-updater";
    config.m_restart_executable = layout.m_restart_executable;
    config.m_install_last = layout.m_install_last;
    config.m_rules = layout.m_rules;
    config.m_failure_hint = "see pshonhub-updater.log in the PshonHub data folder";
    config.m_log = [&log](updater::log_level_t level, const std::string& text) {
        if (!log) {
            return;
        }
        const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        log << std::format("{:%Y-%m-%d %H:%M:%S}Z [{}] {}\n", now, level_name(level), text);
        log.flush();
    };
    return updater::run_helper(config, args);
}
