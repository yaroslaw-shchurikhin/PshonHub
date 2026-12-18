#include <pshon/core/config.hpp>
#include <pshon/core/file.hpp>
#include "config/settings.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <sstream>

namespace ph::config {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr int k_settings_version = 2;

template <typename T>
void read(const json& j, const char* key, T& out) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return;
    }
    try {
        T value = it->get<T>();
        if constexpr (std::is_floating_point_v<T>) {
            if (!std::isfinite(value)) {
                return;
            }
        }
        out = std::move(value);
    } catch (const json::exception&) {
        // Неверный тип — оставляем значение по умолчанию.
    }
}

json geometry_to_json(const window_geometry_t& g) {
    return {{"x", g.m_x}, {"y", g.m_y}, {"width", g.m_width}, {"height", g.m_height}, {"maximized", g.m_maximized}};
}

void geometry_from_json(const json& j, window_geometry_t& g) {
    if (!j.is_object()) {
        return;
    }
    read(j, "x", g.m_x);
    read(j, "y", g.m_y);
    read(j, "width", g.m_width);
    read(j, "height", g.m_height);
    read(j, "maximized", g.m_maximized);
}

} // namespace

std::string serialize(const settings_t& s) {
    json places = json::array();
    for (const auto& p : s.m_broadcast_places) {
        places.push_back({{"slot", p.m_slot}, {"x", p.m_x}, {"y", p.m_y}, {"w", p.m_w}, {"h", p.m_h}, {"z", p.m_z}});
    }
    json recent = json::array();
    for (const auto& r : s.m_recent_rooms) {
        recent.push_back({{"server", r.m_server},
                          {"room", r.m_room},
                          {"name", r.m_name},
                          {"member_id", r.m_member_id},
                          {"token", r.m_token}});
    }
    json j = {
        {"version", k_settings_version},
        {"display_name", s.m_display_name},
        {"theme", s.m_theme == theme_t::light ? "light" : "dark"},
        {"ui_scale", s.m_ui_scale},
        {"server_url", s.m_server_url},
        {"recent_rooms", recent},
        {"auto_rejoin_room", s.m_auto_rejoin_room},
        {"rejoin_last_room", s.m_rejoin_last_room},
        {"volume", s.m_volume},
        {"muted", s.m_muted},
        {"max_height", s.m_max_height},
        {"prefer_av1", s.m_prefer_av1},
        {"hwdec", s.m_hwdec},
        {"video_off_when_hidden", s.m_video_off_when_hidden},
        {"subtitle_language", s.m_subtitle_language},
        {"library_folders", s.m_library_folders},
        {"youtube_auth_browser", s.m_youtube_auth_browser},
        {"chat_enabled", s.m_chat_enabled},
        {"chat_delay_s", s.m_chat_delay_s},
        {"proxy_enabled", s.m_proxy_enabled},
        {"proxy_url", s.m_proxy_url},
        {"proxy_for_source", s.m_proxy_for_source},
        {"proxy_for_server", s.m_proxy_for_server},
        {"proxy_for_downloads", s.m_proxy_for_downloads},
        {"sync_dead_zone", s.m_sync_dead_zone},
        {"sync_seek_threshold", s.m_sync_seek_threshold},
        {"sync_max_rate_adjust", s.m_sync_max_rate_adjust},
        {"show_diagnostics", s.m_show_diagnostics},
        {"main_window", geometry_to_json(s.m_main_window)},
        {"pip_window", geometry_to_json(s.m_pip_window)},
        {"pip_opacity", s.m_pip_opacity},
        {"pip_always_on_top", s.m_pip_always_on_top},
        {"pip_hide_main", s.m_pip_hide_main},
        {"global_hotkeys", s.m_global_hotkeys},
        {"ytdlp_path", s.m_ytdlp_path},
        {"js_runtime_path", s.m_js_runtime_path},
        {"ytdlp_remote_components", s.m_ytdlp_remote_components},
        {"live_fps", s.m_live_fps},
        {"live_height", s.m_live_height},
        {"live_bitrate_kbps", s.m_live_bitrate_kbps},
        {"live_codec", s.m_live_codec},
        {"live_encoder", s.m_live_encoder},
        {"live_hardware", s.m_live_hardware},
        {"live_mode", s.m_live_mode},
        {"live_hdr", s.m_live_hdr},
        {"live_audio", s.m_live_audio},
        {"live_audio_kbps", s.m_live_audio_kbps},
        {"live_cursor", s.m_live_cursor},
        {"live_relay_only", s.m_live_relay_only},
        {"broadcast_layout", s.m_broadcast_layout},
        {"broadcast_places", places},
        {"update_check_automatically", s.m_update_check_automatically},
        {"update_download_automatically", s.m_update_download_automatically},
        {"notify_room_activity", s.m_notify_room_activity},
        {"notify_in_fullscreen", s.m_notify_in_fullscreen},
        {"notify_sounds", s.m_notify_sounds},
        {"notify_volume", s.m_notify_volume},
    };
    return j.dump(2);
}

settings_t deserialize(std::string_view text) {
    settings_t s;
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return s;
    }
    const auto schema = pshon::core::config_version(j, "version", 1, k_settings_version);
    int version = schema.value;
    if (schema.state == pshon::core::version_state_t::invalid) {
        version = 1;
        if (j.contains("version") && j["version"].is_number_float()) {
            read(j, "version", version);
        }
    }
    read(j, "display_name", s.m_display_name);
    std::string theme;
    read(j, "theme", theme);
    s.m_theme = theme == "light" ? theme_t::light : theme_t::dark;
    read(j, "notify_room_activity", s.m_notify_room_activity);
    read(j, "notify_in_fullscreen", s.m_notify_in_fullscreen);
    read(j, "notify_sounds", s.m_notify_sounds);
    read(j, "notify_volume", s.m_notify_volume);
    s.m_notify_volume = std::clamp(s.m_notify_volume, 0, 100);
    read(j, "ui_scale", s.m_ui_scale);
    s.m_ui_scale = std::clamp(s.m_ui_scale, 0.0f, 4.0f);
    read(j, "server_url", s.m_server_url);
    if (const auto it = j.find("recent_rooms"); it != j.end() && it->is_array()) {
        for (const auto& r : *it) {
            if (!r.is_object()) {
                continue;
            }
            recent_room_t room;
            read(r, "server", room.m_server);
            read(r, "room", room.m_room);
            read(r, "name", room.m_name);
            read(r, "member_id", room.m_member_id);
            read(r, "token", room.m_token);
            if (!room.m_room.empty()) {
                s.m_recent_rooms.push_back(std::move(room));
            }
        }
    }
    read(j, "auto_rejoin_room", s.m_auto_rejoin_room);
    read(j, "rejoin_last_room", s.m_rejoin_last_room);
    read(j, "volume", s.m_volume);
    s.m_volume = std::clamp(s.m_volume, 0.0, 130.0);
    read(j, "muted", s.m_muted);
    read(j, "max_height", s.m_max_height);
    read(j, "prefer_av1", s.m_prefer_av1);
    read(j, "hwdec", s.m_hwdec);
    read(j, "video_off_when_hidden", s.m_video_off_when_hidden);
    read(j, "subtitle_language", s.m_subtitle_language);
    read(j, "library_folders", s.m_library_folders);
    read(j, "youtube_auth_browser", s.m_youtube_auth_browser);
    // Значение уходит в аргументы yt-dlp — допускаем только известные браузеры.
    static constexpr std::string_view k_browsers[] = {"safari", "chrome", "chromium", "firefox", "edge", "brave",
                                                     "opera", "vivaldi", "whale", "zen"};
    if (std::ranges::find(k_browsers, s.m_youtube_auth_browser) == std::end(k_browsers)) {
        s.m_youtube_auth_browser.clear();
    }
    read(j, "chat_enabled", s.m_chat_enabled);
    read(j, "chat_delay_s", s.m_chat_delay_s);
    if (s.m_chat_delay_s < 0 || s.m_chat_delay_s > 60) {
        s.m_chat_delay_s = 0;
    }
    read(j, "proxy_enabled", s.m_proxy_enabled);
    read(j, "proxy_url", s.m_proxy_url);
    read(j, "proxy_for_source", s.m_proxy_for_source);
    read(j, "proxy_for_server", s.m_proxy_for_server);
    read(j, "proxy_for_downloads", s.m_proxy_for_downloads);
    read(j, "sync_dead_zone", s.m_sync_dead_zone);
    read(j, "sync_seek_threshold", s.m_sync_seek_threshold);
    read(j, "sync_max_rate_adjust", s.m_sync_max_rate_adjust);
    s.m_sync_dead_zone = std::clamp(s.m_sync_dead_zone, 0.01, 1.0);
    s.m_sync_seek_threshold = std::clamp(s.m_sync_seek_threshold, 0.3, 30.0);
    s.m_sync_max_rate_adjust = std::clamp(s.m_sync_max_rate_adjust, 0.0, 0.25);
    read(j, "show_diagnostics", s.m_show_diagnostics);
    read(j, "live_fps", s.m_live_fps);
    read(j, "live_height", s.m_live_height);
    read(j, "live_bitrate_kbps", s.m_live_bitrate_kbps);
    read(j, "live_codec", s.m_live_codec);
    read(j, "live_encoder", s.m_live_encoder);
    read(j, "live_hardware", s.m_live_hardware);
    read(j, "live_mode", s.m_live_mode);
    read(j, "live_hdr", s.m_live_hdr);
    read(j, "live_audio", s.m_live_audio);
    read(j, "live_audio_kbps", s.m_live_audio_kbps);
    read(j, "live_cursor", s.m_live_cursor);
    read(j, "live_relay_only", s.m_live_relay_only);
    s.m_live_fps = std::clamp(s.m_live_fps, 1.0, 240.0);
    s.m_live_height = std::clamp(s.m_live_height, 0, 4320);
    s.m_live_bitrate_kbps = std::clamp(s.m_live_bitrate_kbps, 0, 500'000);
    s.m_live_audio_kbps = std::clamp(s.m_live_audio_kbps, 32, 510);
    read(j, "broadcast_layout", s.m_broadcast_layout);
    if (s.m_broadcast_layout != "grid" && s.m_broadcast_layout != "focus" && s.m_broadcast_layout != "free") {
        s.m_broadcast_layout = "grid";
    }
    if (const auto it = j.find("broadcast_places"); it != j.end() && it->is_array()) {
        // Слотов немного (общее видео и эфиры); лишнее и неверное отбрасывается.
        constexpr size_t k_max_places = 16;
        constexpr size_t k_max_slot = 32;
        for (const auto& item : *it) {
            if (!item.is_object() || s.m_broadcast_places.size() >= k_max_places) {
                continue;
            }
            tile_place_t place;
            read(item, "slot", place.m_slot);
            read(item, "x", place.m_x);
            read(item, "y", place.m_y);
            read(item, "w", place.m_w);
            read(item, "h", place.m_h);
            read(item, "z", place.m_z);
            if (place.m_slot.empty() || place.m_slot.size() > k_max_slot || place.m_w <= 0 || place.m_h <= 0) {
                continue;
            }
            place.m_w = std::min(place.m_w, 1.0f);
            place.m_h = std::min(place.m_h, 1.0f);
            place.m_x = std::clamp(place.m_x, 0.0f, 1.0f - place.m_w);
            place.m_y = std::clamp(place.m_y, 0.0f, 1.0f - place.m_h);
            s.m_broadcast_places.push_back(std::move(place));
        }
    }
    if (const auto it = j.find("main_window"); it != j.end()) {
        geometry_from_json(*it, s.m_main_window);
    }
    if (const auto it = j.find("pip_window"); it != j.end()) {
        geometry_from_json(*it, s.m_pip_window);
    }
    read(j, "pip_opacity", s.m_pip_opacity);
    s.m_pip_opacity = std::clamp(s.m_pip_opacity, 0.2f, 1.0f);
    read(j, "pip_always_on_top", s.m_pip_always_on_top);
    // В версии 1 pip_hide_main по умолчанию был true и сохранялся в файл автоматически;
    // с версии 2 основное окно в PiP остаётся видимым, пока пользователь не включит скрытие явно.
    if (version >= 2) {
        read(j, "pip_hide_main", s.m_pip_hide_main);
    }
    read(j, "global_hotkeys", s.m_global_hotkeys);
    read(j, "ytdlp_path", s.m_ytdlp_path);
    read(j, "js_runtime_path", s.m_js_runtime_path);
    read(j, "ytdlp_remote_components", s.m_ytdlp_remote_components);
    read(j, "update_check_automatically", s.m_update_check_automatically);
    read(j, "update_download_automatically", s.m_update_download_automatically);
    return s;
}

result_t<settings_t> load(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return make_error(errc_t::not_found, "settings file not found");
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return deserialize(buffer.str());
}

status_t save(const fs::path& file, const settings_t& settings) {
    if (auto result = pshon::core::write_file_atomic(file, serialize(settings)); !result) {
        const auto action = result.m_stage == pshon::core::stage_t::replace ? "replace" : "write";
        return make_error(errc_t::internal, std::format("cannot {} settings: {}", action, result.m_error.message()));
    }
    return {};
}

} // namespace ph::config
