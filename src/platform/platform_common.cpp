#include "core/paths.hpp"
#include "platform/platform.hpp"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_misc.h>
#include <pshon/platform/open.hpp>
#include <pshon/platform/desktop.hpp>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_video.h>

#include <cstring>

namespace ph::platform {

std::filesystem::path data_dir() {
    // Отдельный каталог данных (самотест, переносимый запуск) — не трогает обычные настройки.
    if (const char* custom = SDL_getenv("PSHONHUB_DATA_DIR"); custom != nullptr && *custom != '\0') {
        std::filesystem::path out = utf8_to_path(custom);
        std::error_code ec;
        std::filesystem::create_directories(out, ec);
        return out;
    }
    auto path = pshon::platform::data_directory("PshonHub", "PshonHub");
    if (path.empty()) {
        return std::filesystem::temp_directory_path() / "PshonHub";
    }
    return path;
}

std::filesystem::path resource_dir() {
    const char* base = SDL_GetBasePath();
    std::filesystem::path dir = base ? utf8_to_path(base) : std::filesystem::current_path();
    std::error_code ec;
    // .app: базовый путь — Contents/Resources; Windows: assets рядом с exe;
    // сборка из исходников: assets в корне репозитория рядом с каталогом build.
    for (const auto& candidate : {dir, dir / "assets", dir / ".." / "assets", dir / ".." / ".." / "assets",
                                  dir / ".." / ".." / ".." / "assets", dir / ".." / "share" / "pshonhub"}) {
        if (std::filesystem::exists(candidate / "fonts", ec)) {
            return std::filesystem::weakly_canonical(candidate, ec);
        }
    }
    return dir;
}

window_caps_t window_caps() {
    window_caps_t caps;
    const char* driver = SDL_GetCurrentVideoDriver();
    if (driver && std::strcmp(driver, "wayland") == 0) {
        caps.m_always_on_top = false;
        caps.m_positioning = false;
        caps.m_global_hotkeys = false;
        caps.m_notes = "Wayland не позволяет приложениям закреплять окно поверх остальных, задавать его "
                       "положение и перехватывать глобальные клавиши. Используйте правило композитора "
                       "(например, «pin»/«keep above» для окна PshonHub PiP) или запустите с "
                       "SDL_VIDEO_DRIVER=x11 (XWayland).";
        caps.m_always_on_top_note = "Wayland не позволяет приложению держать окно поверх остальных. Закрепите окно "
                                    "правилом композитора («keep above») или запустите с SDL_VIDEO_DRIVER=x11";
    }
    return caps;
}

std::string platform_name() {
    const char* driver = SDL_GetCurrentVideoDriver();
#if defined(_WIN32)
    std::string os = "Windows";
#elif defined(__APPLE__)
    std::string os = "macOS";
#else
    std::string os = "Linux";
#endif
    return driver ? os + " (" + driver + ")" : os;
}

bool open_url(const std::string& url) {
    return pshon::platform::open_external(url, SDL_OpenURL) == pshon::platform::launch_result::accepted;
}

const char* hotkey_label(hotkey_t key) {
    switch (key) {
    case hotkey_t::play_pause: return "Ctrl+Alt+Пробел — пауза/воспроизведение";
    case hotkey_t::toggle_pip: return "Ctrl+Alt+P — картинка в картинке";
    case hotkey_t::seek_back: return "Ctrl+Alt+← — назад 10 с";
    case hotkey_t::seek_forward: return "Ctrl+Alt+→ — вперёд 10 с";
    case hotkey_t::next: return "Ctrl+Alt+N — следующее видео";
    }
    return "";
}

} // namespace ph::platform
