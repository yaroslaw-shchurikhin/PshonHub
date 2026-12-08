#include "platform/platform.hpp"

#include "core/log.hpp"
#include "core/paths.hpp"

#include <SDL3/SDL_misc.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>

#import <Cocoa/Cocoa.h>
#include <Carbon/Carbon.h>

#include <array>

namespace ph::platform {

void configure_pip_window(SDL_Window* window, bool always_on_top) {
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    NSWindow* ns_window = (__bridge NSWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    if (!ns_window) {
        return;
    }
    NSWindowCollectionBehavior behavior = [ns_window collectionBehavior];
    if (always_on_top) {
        // Окно видно на всех рабочих столах и поверх полноэкранных приложений.
        behavior |= NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
        [ns_window setLevel:NSFloatingWindowLevel];
    } else {
        behavior &= ~(NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary);
        [ns_window setLevel:NSNormalWindowLevel];
    }
    [ns_window setCollectionBehavior:behavior];
    [ns_window setHidesOnDeactivate:NO];
}

bool set_window_on_top(SDL_Window* window, bool on_top) {
    SDL_SetWindowAlwaysOnTop(window, on_top);
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    NSWindow* ns_window = (__bridge NSWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    if (!ns_window) {
        return false;
    }
    // Только уровень окна: у окна эфира с рамкой есть полноэкранный режим (FullScreenPrimary), и
    // FullScreenAuxiliary, как у PiP, с ним несовместим.
    [ns_window setLevel:on_top ? NSFloatingWindowLevel : NSNormalWindowLevel];
    return true;
}

bool window_on_top(SDL_Window* window) {
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    NSWindow* ns_window = (__bridge NSWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    return ns_window && [ns_window level] >= NSFloatingWindowLevel;
}

namespace {

// Carbon RegisterEventHotKey не требует разрешений «Универсального доступа».
class mac_hotkeys_t final : public global_hotkeys_t {
public:
    ~mac_hotkeys_t() override { disable(); }

    bool supported() const override { return true; }

    bool enable(callback_t callback) override {
        disable();
        m_callback = std::move(callback);
        EventTypeSpec spec{kEventClassKeyboard, kEventHotKeyPressed};
        if (InstallApplicationEventHandler(&mac_hotkeys_t::handler, 1, &spec, this, &m_handler) != noErr) {
            return false;
        }
        struct binding_t {
            hotkey_t m_key;
            UInt32 m_code;
        };
        static constexpr std::array<binding_t, 5> k_bindings = {{
            {hotkey_t::play_pause, kVK_Space},
            {hotkey_t::toggle_pip, kVK_ANSI_P},
            {hotkey_t::seek_back, kVK_LeftArrow},
            {hotkey_t::seek_forward, kVK_RightArrow},
            {hotkey_t::next, kVK_ANSI_N},
        }};
        bool all = true;
        for (const auto& b : k_bindings) {
            EventHotKeyRef ref = nullptr;
            const EventHotKeyID id{'PSHN', static_cast<UInt32>(b.m_key)};
            if (RegisterEventHotKey(b.m_code, controlKey | optionKey, id, GetApplicationEventTarget(), 0, &ref) == noErr) {
                m_refs.push_back(ref);
            } else {
                all = false;
            }
        }
        if (!all) {
            log::warn("hotkeys", "some global hotkeys are already taken by another application");
        }
        return !m_refs.empty();
    }

    void disable() override {
        for (EventHotKeyRef ref : m_refs) {
            UnregisterEventHotKey(ref);
        }
        m_refs.clear();
        if (m_handler) {
            RemoveEventHandler(m_handler);
            m_handler = nullptr;
        }
    }

private:
    static OSStatus handler(EventHandlerCallRef, EventRef event, void* user) {
        auto* self = static_cast<mac_hotkeys_t*>(user);
        EventHotKeyID id{};
        if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, nullptr, sizeof(id), nullptr, &id) ==
                noErr &&
            id.signature == 'PSHN' && self->m_callback) {
            self->m_callback(static_cast<hotkey_t>(id.id));
        }
        return noErr;
    }

    callback_t m_callback;
    EventHandlerRef m_handler = nullptr;
    std::vector<EventHotKeyRef> m_refs;
};

} // namespace

std::unique_ptr<global_hotkeys_t> make_global_hotkeys() {
    return std::make_unique<mac_hotkeys_t>();
}

const char* browser_data_access_hint() {
    return "macOS защищает данные браузеров: выдайте PshonHub «Полный доступ к диску» (Системные настройки → "
           "Конфиденциальность и безопасность → Полный доступ к диску) и перезапустите приложение. Если доступ "
           "уже выдавали версии 0.3.1 или более ранней, удалите PshonHub из списка кнопкой «−» и добавьте "
           "заново кнопкой «+»: эти сборки подписаны без сертификата проекта, и macOS не узнаёт новую.";
}

const char* chromium_cookies_hint() {
    return "Браузер на основе Chromium может запросить доступ к связке ключей — разрешите его.";
}

std::filesystem::path zen_browser_dir() {
    const char* home = SDL_getenv("HOME");
    if (home == nullptr || *home == '\0') {
        return {};
    }
    return utf8_to_path(home) / "Library" / "Application Support" / "zen";
}

bool open_browser_data_access_settings() {
    return SDL_OpenURL("x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles");
}

bool app_icon_from_bundle() {
    return true;
}

} // namespace ph::platform
