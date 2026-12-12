#pragma once

#include "core/result.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace ph::config {

enum class theme_t { dark, light };

struct window_geometry_t {
    int m_x = -1; // -1 — центрировать
    int m_y = -1;
    int m_width = 0;
    int m_height = 0;
    bool m_maximized = false;
};

struct recent_room_t {
    std::string m_server;
    std::string m_room;
    std::string m_name;
    std::string m_member_id; // для восстановления членства после перезапуска
    std::string m_token;
};

// Место плитки свободной раскладки раздела «Эфиры»: доли сцены по слоту плитки (см.
// client::broadcast_layout_t::m_saved). Только у этого клиента.
struct tile_place_t {
    std::string m_slot; // «shared», «broadcast-1», …
    float m_x = 0;
    float m_y = 0;
    float m_w = 0;
    float m_h = 0;
    uint32_t m_z = 0;
};

struct settings_t {
    // Общие
    std::string m_display_name;
    theme_t m_theme = theme_t::dark;
    float m_ui_scale = 0.0f; // 0 — по масштабу дисплея
    std::string m_server_url = "ws://127.0.0.1:8787/ws";
    std::vector<recent_room_t> m_recent_rooms;
    bool m_auto_rejoin_room = false;
    bool m_rejoin_last_room = false;

    // Воспроизведение (локальные предпочтения, не синхронизируются)
    double m_volume = 80;
    bool m_muted = false;
    int m_max_height = 1080;
    bool m_prefer_av1 = false;
    std::string m_hwdec = "auto-safe";
    // Не декодировать видео, пока его нигде не видно (окно свёрнуто, PiP закрыт): звук идёт дальше.
    bool m_video_off_when_hidden = true;
    std::string m_subtitle_language;
    std::vector<std::string> m_library_folders;
    std::string m_youtube_auth_browser; // "", "safari", "chrome", "firefox", ... — вход YouTube из браузера
    bool m_chat_enabled = true;         // вкладка «Чат» для прямых эфиров Twitch, YouTube и Kick
    int m_chat_delay_s = 0;             // дополнительная задержка чата, с (0–60)

    // Сеть
    bool m_proxy_enabled = false;
    std::string m_proxy_url = "socks5h://127.0.0.1:2080";
    std::map<std::string, bool> m_proxy_for_source; // id источника -> использовать прокси
    bool m_proxy_for_server = false;
    bool m_proxy_for_downloads = true;

    // Синхронизация
    double m_sync_dead_zone = 0.05;
    double m_sync_seek_threshold = 1.5;
    double m_sync_max_rate_adjust = 0.05;
    bool m_show_diagnostics = false;

    // Окна
    window_geometry_t m_main_window;
    window_geometry_t m_pip_window;
    float m_pip_opacity = 1.0f;
    bool m_pip_always_on_top = true;
    bool m_pip_hide_main = false;
    bool m_global_hotkeys = true;

    // Внешние зависимости
    std::string m_ytdlp_path;
    std::string m_js_runtime_path;
    bool m_ytdlp_remote_components = false;

    // Трансляция: последние выбранные параметры (источник выбирается каждый раз заново).
    double m_live_fps = 60;
    int m_live_height = 0;         // 0 — исходный размер
    int m_live_bitrate_kbps = 0;   // 0 — автоматически
    std::string m_live_codec = "auto";
    std::string m_live_encoder;    // пусто — автоматически
    bool m_live_hardware = true;
    std::string m_live_mode = "balanced";
    bool m_live_hdr = false;
    std::string m_live_audio = "system"; // none, system, application
    int m_live_audio_kbps = 128;
    bool m_live_cursor = true;
    bool m_live_relay_only = false;

    // Раздел «Эфиры»: раскладка плиток у себя («grid», «focus», «free») и свободные места плиток.
    std::string m_broadcast_layout = "grid";
    std::vector<tile_place_t> m_broadcast_places;

    bool m_update_check_automatically = true;
    bool m_update_download_automatically = false;

    // Уведомления
    bool m_notify_room_activity = true;
    bool m_notify_in_fullscreen = true;
    bool m_notify_sounds = true;
    int m_notify_volume = 70;

    bool proxy_source_enabled(const std::string& source_id) const {
        const auto it = m_proxy_for_source.find(source_id);
        // Kodik и сайты с ним (DDoS-Guard) работают напрямую и часто рвут TLS через DPI-прокси YouTube.
        return it != m_proxy_for_source.end() ? it->second : (source_id != "kodik");
    }

    bool proxy_for(const std::string& source_id) const {
        return m_proxy_enabled && proxy_source_enabled(source_id);
    }

    const recent_room_t* auto_rejoin_target() const {
        if (!m_auto_rejoin_room || !m_rejoin_last_room || m_recent_rooms.empty()) {
            return nullptr;
        }
        const auto& front = m_recent_rooms.front();
        if (front.m_server.empty() || front.m_room.empty()) {
            return nullptr;
        }
        return &front;
    }
};

std::string serialize(const settings_t& settings);
settings_t deserialize(std::string_view text); // некорректные поля заменяются значениями по умолчанию

result_t<settings_t> load(const std::filesystem::path& file);
status_t save(const std::filesystem::path& file, const settings_t& settings);

} // namespace ph::config
