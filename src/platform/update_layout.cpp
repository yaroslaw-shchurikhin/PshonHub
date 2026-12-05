#include "platform/update_layout.hpp"

#include <pshon/updater/codesign.hpp>
#include <pshon/updater/windows_pe.hpp>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#endif

namespace ph::platform {

namespace {

namespace fs = std::filesystem;

#if defined(__APPLE__)
constexpr const char* k_bundle = "PshonHub.app";

bool in_bundle(const fs::path& executable_dir) {
    return executable_dir.filename() == "MacOS" && executable_dir.parent_path().filename() == "Contents" &&
           executable_dir.parent_path().parent_path().extension() == ".app";
}

std::string bundle_version(const fs::path& plist) {
    std::ifstream in(plist, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const auto key = text.find("<key>CFBundleShortVersionString</key>");
    if (key == std::string::npos) {
        return {};
    }
    const auto begin = text.find("<string>", key);
    const auto end = text.find("</string>", begin);
    if (begin == std::string::npos || end == std::string::npos) {
        return {};
    }
    return text.substr(begin + 8, end - begin - 8);
}

std::string check_package(const fs::path& root, const pshon::updater::semver_t& expected) {
    const std::string version = bundle_version(root / k_bundle / "Contents" / "Info.plist");
    if (version != expected.str()) {
        return "PshonHub.app version " + (version.empty() ? std::string("is unknown") : version) +
               " does not match the release " + expected.str();
    }
    return {};
}
#elif defined(_WIN32)
std::string check_package(const fs::path& root, const pshon::updater::semver_t&) {
    const auto machine = pshon::updater::pe_machine(root / "pshonhub.exe");
#if defined(_M_ARM64) || defined(__aarch64__)
    const uint16_t expected = pshon::updater::pe_machine_arm64;
#else
    const uint16_t expected = pshon::updater::pe_machine_amd64;
#endif
    if (!machine || *machine != expected) {
        return "pshonhub.exe in the package is not built for this processor";
    }
    return {};
}
#elif defined(__aarch64__)
constexpr const char* k_linux_package = "PshonHub-{version}-linux-aarch64";
#else
constexpr const char* k_linux_package = "PshonHub-{version}-linux-x86_64";
#endif

} // namespace

update_layout_t update_layout() {
    update_layout_t layout;
#if defined(__APPLE__)
    layout.m_asset_pattern = "PshonHub-{version}-macos-{arch}.zip";
    layout.m_helper = fs::path(k_bundle) / "Contents" / "MacOS" / "pshonhub-updater";
    layout.m_restart_executable = fs::path(k_bundle) / "Contents" / "MacOS" / "PshonHub";
    layout.m_install_last = {k_bundle};
    layout.m_rules.m_allowed = {k_bundle};
    layout.m_rules.m_required = {"PshonHub.app/Contents/Info.plist", "PshonHub.app/Contents/MacOS/PshonHub",
                                 "PshonHub.app/Contents/MacOS/pshonhub-updater"};
    layout.m_rules.m_allow_symlinks = true;
    layout.m_rules.m_verify = check_package;
#elif defined(_WIN32)
    layout.m_asset_pattern = "PshonHub-{version}-windows-{arch}.zip";
    layout.m_helper = "pshonhub-updater.exe";
    layout.m_restart_executable = "pshonhub.exe";
    layout.m_install_last = {"pshonhub.exe"};
    layout.m_rules.m_root = "PshonHub";
    layout.m_rules.m_required = {"pshonhub.exe", "pshonhub-updater.exe"};
    layout.m_rules.m_verify = check_package;
#else
    layout.m_asset_pattern = std::string(k_linux_package) + ".tar.gz";
    layout.m_helper = fs::path("bin") / "pshonhub-updater";
    layout.m_restart_executable = "pshonhub";
    layout.m_install_last = {"bin", "pshonhub"};
    layout.m_rules.m_root = k_linux_package;
    layout.m_rules.m_required = {"pshonhub", "bin/pshonhub", "bin/pshonhub-updater"};
    layout.m_rules.m_allow_symlinks = true;
#endif
    return layout;
}

fs::path update_install_dir(const fs::path& executable_dir) {
#if defined(__APPLE__)
    if (in_bundle(executable_dir) && executable_dir.parent_path().parent_path().filename() == k_bundle) {
        return executable_dir.parent_path().parent_path().parent_path();
    }
    return executable_dir;
#elif defined(_WIN32)
    return executable_dir;
#else
    if (executable_dir.filename() == "bin") {
        return executable_dir.parent_path();
    }
    return executable_dir;
#endif
}

pshon::updater::package_verifier_t update_package_verifier(const fs::path& executable_dir) {
#if defined(__APPLE__)
    return [executable_dir](const fs::path& root, const pshon::updater::semver_t& expected) -> std::string {
        if (auto error = check_package(root, expected); !error.empty()) {
            return error;
        }
        if (!in_bundle(executable_dir)) {
            return "PshonHub is not running from an application bundle - the update signature cannot be checked";
        }
        return pshon::updater::verify_same_signer(root / k_bundle, executable_dir.parent_path().parent_path());
    };
#else
    (void)executable_dir;
    return update_layout().m_rules.m_verify;
#endif
}

std::vector<std::string> utf8_arguments(int argc, char** argv) {
#if defined(_WIN32)
    (void)argv;
    std::vector<std::string> out;
    int count = 0;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide) {
        return out;
    }
    for (int i = 1; i < count; ++i) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string arg(size > 0 ? static_cast<size_t>(size - 1) : 0, '\0');
        if (size > 1) {
            WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, arg.data(), size, nullptr, nullptr);
        }
        out.push_back(std::move(arg));
    }
    LocalFree(wide);
    (void)argc;
    return out;
#else
    return std::vector<std::string>(argv + (argc > 0 ? 1 : 0), argv + argc);
#endif
}

} // namespace ph::platform
