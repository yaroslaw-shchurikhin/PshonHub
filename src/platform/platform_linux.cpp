#include "platform/platform.hpp"

#include "core/log.hpp"
#include "core/paths.hpp"

#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_video.h>

#include <array>
#include <cstring>

#if defined(PH_HAVE_X11)
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#endif

namespace ph::platform {

void configure_pip_window(SDL_Window* window, bool always_on_top) {
    // X11: SDL выставляет _NET_WM_STATE_ABOVE. Wayland: протокол этого не позволяет.
    SDL_SetWindowAlwaysOnTop(window, always_on_top);
}

void set_pip_aspect_ratio(SDL_Window* window, float aspect) {
    SDL_SetWindowAspectRatio(window, aspect, aspect);
}

window_cursor_t probe_window_cursor(SDL_Window*) {
    return {cursor_state_t::unsupported, 0.0f, 0.0f};
}

bool set_window_on_top(SDL_Window* window, bool on_top) {
    if (!window_caps().m_always_on_top) {
        return false;
    }
    return SDL_SetWindowAlwaysOnTop(window, on_top);
}

bool window_on_top(SDL_Window* window) {
    return (SDL_GetWindowFlags(window) & SDL_WINDOW_ALWAYS_ON_TOP) != 0;
}

namespace {

#if defined(PH_HAVE_X11)

// X11: XGrabKey на корневом окне; события перехватываются хуком SDL_SetX11EventHook.
// Учитываются варианты с NumLock/CapsLock, иначе клавиши не срабатывают при включённом NumLock.
// Варианты модификаторов NumLock/CapsLock, при которых сочетание тоже должно срабатывать.
constexpr std::array<unsigned, 4> k_lock_variants = {0u, static_cast<unsigned>(Mod2Mask), static_cast<unsigned>(LockMask),
                                                     static_cast<unsigned>(Mod2Mask | LockMask)};

class x11_hotkeys_t final : public global_hotkeys_t {
public:
    ~x11_hotkeys_t() override { disable(); }

    bool supported() const override {
        const char* driver = SDL_GetCurrentVideoDriver();
        return driver && std::strcmp(driver, "x11") == 0;
    }

    bool enable(callback_t callback) override {
        disable();
        if (!supported()) {
            return false;
        }
        SDL_Window* any = nullptr;
        int count = 0;
        SDL_Window** windows = SDL_GetWindows(&count);
        if (windows && count > 0) {
            any = windows[0];
        }
        SDL_free(windows);
        if (!any) {
            return false;
        }
        m_display = static_cast<Display*>(
            SDL_GetPointerProperty(SDL_GetWindowProperties(any), SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
        if (!m_display) {
            return false;
        }
        m_callback = std::move(callback);
        const Window root = DefaultRootWindow(m_display);
        // Сочетание уже занято другой программой (или вторым экземпляром PshonHub) — BadAccess.
        // Обработчик Xlib по умолчанию завершает процесс: на время захвата ошибки только считаются.
        s_grab_errors = 0;
        const auto previous = XSetErrorHandler([](Display*, XErrorEvent*) {
            ++s_grab_errors;
            return 0;
        });
        for (const auto& b : bindings()) {
            const KeyCode code = XKeysymToKeycode(m_display, b.m_sym);
            for (const unsigned extra : k_lock_variants) {
                XGrabKey(m_display, code, ControlMask | Mod1Mask | extra, root, False, GrabModeAsync, GrabModeAsync);
            }
        }
        XSync(m_display, False);
        XSetErrorHandler(previous);
        if (s_grab_errors > 0) {
            log::warn("platform", "некоторые глобальные сочетания клавиш заняты другой программой");
        }
        s_instance = this;
        SDL_SetX11EventHook(&x11_hotkeys_t::hook, nullptr);
        return true;
    }

    void disable() override {
        if (m_display) {
            const Window root = DefaultRootWindow(m_display);
            for (const auto& b : bindings()) {
                const KeyCode code = XKeysymToKeycode(m_display, b.m_sym);
                for (const unsigned extra : k_lock_variants) {
                    XUngrabKey(m_display, code, ControlMask | Mod1Mask | extra, root);
                }
            }
            XSync(m_display, False);
            m_display = nullptr;
        }
        if (s_instance == this) {
            SDL_SetX11EventHook(nullptr, nullptr);
            s_instance = nullptr;
        }
    }

private:
    struct binding_t {
        hotkey_t m_key;
        KeySym m_sym;
    };

    static const std::array<binding_t, 5>& bindings() {
        static const std::array<binding_t, 5> k = {{
            {hotkey_t::play_pause, XK_space},
            {hotkey_t::toggle_pip, XK_p},
            {hotkey_t::seek_back, XK_Left},
            {hotkey_t::seek_forward, XK_Right},
            {hotkey_t::next, XK_n},
        }};
        return k;
    }

    static bool SDLCALL hook(void*, XEvent* event) {
        if (event->type == KeyPress && s_instance && s_instance->m_callback) {
            const KeySym sym = XkbKeycodeToKeysym(s_instance->m_display, static_cast<KeyCode>(event->xkey.keycode), 0, 0);
            for (const auto& b : bindings()) {
                if (b.m_sym == sym && (event->xkey.state & (ControlMask | Mod1Mask)) == (ControlMask | Mod1Mask)) {
                    s_instance->m_callback(b.m_key);
                    return false;
                }
            }
        }
        return true;
    }

    static inline x11_hotkeys_t* s_instance = nullptr;
    static inline int s_grab_errors = 0;
    Display* m_display = nullptr;
    callback_t m_callback;
};

#endif

class unsupported_hotkeys_t final : public global_hotkeys_t {
public:
    bool supported() const override { return false; }
    bool enable(callback_t) override { return false; }
    void disable() override {}
};

} // namespace

std::unique_ptr<global_hotkeys_t> make_global_hotkeys() {
#if defined(PH_HAVE_X11)
    return std::make_unique<x11_hotkeys_t>();
#else
    return std::make_unique<unsupported_hotkeys_t>();
#endif
}

const char* browser_data_access_hint() {
    return "";
}

const char* chromium_cookies_hint() {
    return "Браузер на основе Chromium может запросить доступ к связке ключей (keyring) — разрешите его.";
}

std::filesystem::path zen_browser_dir() {
    const char* home = SDL_getenv("HOME");
    if (home == nullptr || *home == '\0') {
        return {};
    }
    const std::filesystem::path base = utf8_to_path(home);
    // Flatpak хранит данные отдельно от обычной установки.
    const std::filesystem::path flatpak = base / ".var" / "app" / "app.zen_browser.zen" / ".zen";
    std::error_code ec;
    return std::filesystem::exists(flatpak / "profiles.ini", ec) ? flatpak : base / ".zen";
}

bool open_browser_data_access_settings() {
    return false;
}

bool app_icon_from_bundle() {
    return false;
}

} // namespace ph::platform
