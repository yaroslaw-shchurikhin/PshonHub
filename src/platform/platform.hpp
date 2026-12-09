#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

struct SDL_Window;

namespace ph::platform {

// Каталог пользовательских данных (настройки, управляемые копии инструментов).
std::filesystem::path data_dir();
// Каталог ресурсов приложения (шрифты, поставляемые инструменты).
std::filesystem::path resource_dir();

struct window_caps_t {
    bool m_always_on_top = true;
    bool m_positioning = true;   // можно ли программно задавать положение окна
    bool m_opacity = true;
    bool m_global_hotkeys = true;
    std::string m_notes;         // пояснение ограничений для настроек
    // Коротко, почему окно нельзя держать поверх остальных (подсказка недоступной кнопки); пусто — можно.
    std::string m_always_on_top_note;
};

// Возможности текущей оконной системы (Wayland ограничивает позиционирование и «поверх всех»).
window_caps_t window_caps();
std::string platform_name();

// Дополнительная настройка окна PiP сверх SDL: на macOS — показ поверх
// полноэкранных приложений и на всех рабочих столах.
void configure_pip_window(SDL_Window* window, bool always_on_top);

// Фиксирует пропорции окна PiP. На macOS используется windowWillResize:toSize: вместо
// NSWindow.contentAspectRatio, чтобы окно можно было тянуть не только за углы, но и за стороны.
void set_pip_aspect_ratio(SDL_Window* window, float aspect);

enum class cursor_state_t { unsupported, outside, inside };

struct window_cursor_t {
    cursor_state_t m_state = cursor_state_t::unsupported;
    float m_x = 0.0f;
    float m_y = 0.0f;
};

// Проверяет, находится ли курсор непосредственно над окном (не перекрыт другим окном),
// и возвращает его координаты в логических точках окна. Нужно для PiP, когда приложение
// не в фокусе или SDL потерял событие входа курсора.
window_cursor_t probe_window_cursor(SDL_Window* window);

// Отдельное окно эфира поверх остальных окон — только это окно (у каждого окна эфира своя настройка).
// false — система не позволила (Wayland) или вызов не удался; окно остаётся как было.
bool set_window_on_top(SDL_Window* window, bool on_top);
// Окно сейчас поверх остальных (по данным оконной системы, а не по запрошенному).
bool window_on_top(SDL_Window* window);

enum class hotkey_t { play_pause, toggle_pip, seek_back, seek_forward, next };

// Глобальные горячие клавиши (работают, когда окно не в фокусе).
// Комбинация: Ctrl+Alt (на macOS Ctrl+Option) + Space / P / ← / → / N.
class global_hotkeys_t {
public:
    using callback_t = std::function<void(hotkey_t)>;
    virtual ~global_hotkeys_t() = default;
    virtual bool supported() const = 0;
    virtual bool enable(callback_t callback) = 0; // false — не удалось зарегистрировать
    virtual void disable() = 0;
};

std::unique_ptr<global_hotkeys_t> make_global_hotkeys();

const char* hotkey_label(hotkey_t key);

// Вход из браузера (cookies читает yt-dlp): нужно ли системное разрешение на чтение данных других
// приложений. Пустая строка — ограничений нет. open_browser_data_access_settings открывает нужный
// раздел системных настроек (false — на этой платформе такого раздела нет).
const char* browser_data_access_hint();

// Особенности входа из браузеров на основе Chromium на этой платформе (связка ключей, блокировка
// базы cookies). Пустая строка — сказать нечего.
const char* chromium_cookies_hint();

// Каталог данных Zen Browser (в нём profiles.ini и профили). Zen основан на Firefox, но yt-dlp не
// знает его по имени — cookies читаются как у Firefox из этого каталога. Возвращается и несуществующий
// каталог: тогда yt-dlp сообщит, что базы cookies нет, и пользователь увидит понятную ошибку.
std::filesystem::path zen_browser_dir();

// Иконку приложения задаёт система по бандлу (macOS: .icns с полями по сетке Apple) — тогда
// окну её не назначаем: SDL на macOS подменил бы ею иконку в Dock.
bool app_icon_from_bundle();
bool open_browser_data_access_settings();

bool open_url(const std::string& url);

} // namespace ph::platform
