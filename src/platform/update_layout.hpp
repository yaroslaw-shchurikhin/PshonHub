#pragma once

#include <pshon/updater/package.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace ph::platform {

struct update_layout_t {
    std::string m_asset_pattern;
    std::filesystem::path m_helper;
    std::filesystem::path m_restart_executable;
    std::vector<std::string> m_install_last;
    pshon::updater::package_rules_t m_rules;
};

update_layout_t update_layout();
std::filesystem::path update_install_dir(const std::filesystem::path& executable_dir);
pshon::updater::package_verifier_t update_package_verifier(const std::filesystem::path& executable_dir);
std::vector<std::string> utf8_arguments(int argc, char** argv);

} // namespace ph::platform
