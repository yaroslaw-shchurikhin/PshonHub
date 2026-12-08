#include "platform/platform.hpp"

#include "core/log.hpp"
#include "core/paths.hpp"

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_video.h>

#include <windows.h>

namespace ph::platform {

void configure_pip_window(SDL_Window* window, bool always_on_top) {
    // На Windows SDL_SetWindowAlwaysOnTop (HWND_TOPMOST) достаточно.
    SDL_SetWindowAlwaysOnTop(window, always_on_top);
}

bool set_window_on_top(SDL_Window* window, bool on_top) {
    return SDL_SetWindowAlwaysOnTop(window, on_top);
}

bool window_on_top(SDL_Window* window) {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_ALWAYS_ON_TOP) != 0;
}

namespace {

constexpr int k_base_id = 0x5048; // 'PH'

// RegisterHotKey с hWnd = NULL посылает WM_HOTKEY в очередь потока; SDL прокачивает
// эту очередь, и мы перехватываем сообщение хуком SDL_SetWindowsMessageHook.
class win_hotkeys_t final : public global_hotkeys_t {
public:
    ~win_hotkeys_t() override { disable(); }

    bool supported() const override { return true; }

    bool enable(callback_t callback) override {
        disable();
        m_callback = std::move(callback);
        struct binding_t {
            hotkey_t m_key;
            UINT m_vk;
        };
        static constexpr binding_t k_bindings[] = {
            {hotkey_t::play_pause, VK_SPACE}, {hotkey_t::toggle_pip, 'P'}, {hotkey_t::seek_back, VK_LEFT},
            {hotkey_t::seek_forward, VK_RIGHT}, {hotkey_t::next, 'N'},
        };
        for (const auto& b : k_bindings) {
            if (RegisterHotKey(nullptr, k_base_id + static_cast<int>(b.m_key), MOD_CONTROL | MOD_ALT | MOD_NOREPEAT,
                               b.m_vk)) {
                ++m_registered;
            }
        }
        s_instance = this;
        SDL_SetWindowsMessageHook(&win_hotkeys_t::hook, nullptr);
        return m_registered > 0;
    }

    void disable() override {
        for (int i = 0; i < 5; ++i) {
            UnregisterHotKey(nullptr, k_base_id + i);
        }
        m_registered = 0;
        if (s_instance == this) {
            SDL_SetWindowsMessageHook(nullptr, nullptr);
            s_instance = nullptr;
        }
    }

private:
    static bool SDLCALL hook(void*, MSG* msg) {
        if (msg->message == WM_HOTKEY && s_instance && s_instance->m_callback) {
            const int id = static_cast<int>(msg->wParam) - k_base_id;
            if (id >= 0 && id < 5) {
                s_instance->m_callback(static_cast<hotkey_t>(id));
            }
        }
        return true;
    }

    // Хук SDL — свободная функция без контекста; экземпляр единственный на процесс.
    static inline win_hotkeys_t* s_instance = nullptr;
    callback_t m_callback;
    int m_registered = 0;
};

} // namespace

std::unique_ptr<global_hotkeys_t> make_global_hotkeys() {
    return std::make_unique<win_hotkeys_t>();
}

const char* browser_data_access_hint() {
    return "";
}

const char* chromium_cookies_hint() {
    return "На Windows Chrome, Edge и Brave не дают прочитать вход, пока браузер открыт, а новые версии "
           "шифруют его так, что yt-dlp часто не может его расшифровать. Надёжнее выбрать Firefox или Zen.";
}

std::filesystem::path zen_browser_dir() {
    const char* appdata = SDL_getenv("APPDATA");
    if (appdata == nullptr || *appdata == '\0') {
        return {};
    }
    return utf8_to_path(appdata) / "zen";
}

bool open_browser_data_access_settings() {
    return false;
}

bool app_icon_from_bundle() {
    return false;
}

} // namespace ph::platform
