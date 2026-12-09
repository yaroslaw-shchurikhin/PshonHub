#include "sources/ytdlp_formats.hpp"

#include "core/strings.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <map>
#include <set>

namespace ph::sources {

using nlohmann::json;
using namespace media;

std::string json_string(const json& j, std::string_view key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

double json_number(const json& j, std::string_view key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}

namespace {

constexpr int64_t k_min_http_chunk_size = 64 * 1024;
constexpr int64_t k_max_http_chunk_size = 64 * 1024 * 1024;

bool json_bool(const json& j, std::string_view key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}

int64_t parse_http_chunk_size(const json& f) {
    const auto opts = f.find("downloader_options");
    if (opts == f.end() || !opts->is_object()) {
        return 0;
    }
    const auto it = opts->find("http_chunk_size");
    if (it == opts->end() || !it->is_number()) {
        return 0;
    }
    const double v = it->get<double>();
    if (!std::isfinite(v) || v <= 0) {
        return 0;
    }
    if (v >= static_cast<double>(k_max_http_chunk_size)) {
        return k_max_http_chunk_size;
    }
    return std::max<int64_t>(static_cast<int64_t>(v), k_min_http_chunk_size);
}

struct format_t {
    const json* m_json = nullptr;
    std::string m_url;
    std::string m_vcodec;
    std::string m_acodec;
    std::string m_protocol;
    std::string m_language;
    std::string m_note;
    std::string m_dynamic_range;
    int m_height = 0;
    double m_fps = 0;
    double m_tbr = 0;
    double m_abr = 0;
    int m_language_preference = 0;
    int64_t m_http_chunk_size = 0;

    bool has_video() const { return m_vcodec != "none"; }
    bool has_audio() const { return m_acodec != "none"; }
};

std::vector<format_t> collect_formats(const json& info) {
    std::vector<format_t> out;
    const auto add = [&](const json& f) {
        format_t fmt;
        fmt.m_json = &f;
        fmt.m_url = json_string(f, "url");
        fmt.m_protocol = json_string(f, "protocol");
        if (fmt.m_url.empty() || fmt.m_protocol == "mhtml" || json_bool(f, "has_drm") ||
            json_string(f, "ext") == "mhtml") {
            return;
        }
        // Отсутствие кодека в JSON означает «неизвестно» — трактуем как наличие дорожки.
        fmt.m_vcodec = f.contains("vcodec") && f["vcodec"].is_string() ? f["vcodec"].get<std::string>() : "unknown";
        fmt.m_acodec = f.contains("acodec") && f["acodec"].is_string() ? f["acodec"].get<std::string>() : "unknown";
        if (json_string(f, "video_ext") == "none" && fmt.m_vcodec == "unknown") {
            fmt.m_vcodec = "none";
        }
        if (json_string(f, "audio_ext") == "none" && fmt.m_acodec == "unknown") {
            fmt.m_acodec = "none";
        }
        if (!fmt.has_video() && !fmt.has_audio()) {
            return;
        }
        fmt.m_language = json_string(f, "language");
        fmt.m_note = json_string(f, "format_note");
        fmt.m_dynamic_range = json_string(f, "dynamic_range");
        fmt.m_height = static_cast<int>(json_number(f, "height"));
        fmt.m_fps = json_number(f, "fps");
        fmt.m_tbr = json_number(f, "tbr");
        fmt.m_abr = json_number(f, "abr");
        fmt.m_language_preference = static_cast<int>(json_number(f, "language_preference"));
        if (fmt.m_protocol == "https" || fmt.m_protocol == "http") {
            fmt.m_http_chunk_size = parse_http_chunk_size(f);
        }
        out.push_back(std::move(fmt));
    };
    if (const auto it = info.find("formats"); it != info.end() && it->is_array() && !it->empty()) {
        for (const auto& f : *it) {
            add(f);
        }
    } else {
        add(info);
    }
    return out;
}

int codec_rank(const std::string& vcodec, bool prefer_av1) {
    const bool av1 = vcodec.starts_with("av01");
    const bool vp9 = vcodec.starts_with("vp09") || vcodec.starts_with("vp9");
    const bool avc = vcodec.starts_with("avc");
    if (prefer_av1) {
        return av1 ? 3 : vp9 ? 2 : avc ? 1 : 0;
    }
    // VP9 и H.264 аппаратно декодируются на подавляющем большинстве машин,
    // AV1 — только на сравнительно новых GPU.
    return vp9 ? 3 : avc ? 2 : av1 ? 1 : 0;
}

std::string quality_id(int height, double fps) {
    return fps > 30.5 ? std::format("h{}f{}", height, static_cast<int>(fps + 0.5)) : std::format("h{}", height);
}

std::string quality_label(int height, double fps) {
    return fps > 30.5 ? std::format("{}p{}", height, static_cast<int>(fps + 0.5)) : std::format("{}p", height);
}

std::pair<int, double> parse_quality(std::string_view id) {
    if (!id.starts_with('h')) {
        return {0, 0};
    }
    id.remove_prefix(1);
    int height = 0;
    int fps = 0;
    const auto f = id.find('f');
    std::from_chars(id.data(), id.data() + (f == std::string_view::npos ? id.size() : f), height);
    if (f != std::string_view::npos) {
        std::from_chars(id.data() + f + 1, id.data() + id.size(), fps);
    }
    return {height, static_cast<double>(fps)};
}

bool better_video(const format_t& a, const format_t& b, bool prefer_av1, bool live) {
    if (a.m_height != b.m_height) {
        return a.m_height > b.m_height;
    }
    if (static_cast<int>(a.m_fps) != static_cast<int>(b.m_fps)) {
        return a.m_fps > b.m_fps;
    }
    const bool a_sdr = a.m_dynamic_range.empty() || a.m_dynamic_range == "SDR";
    const bool b_sdr = b.m_dynamic_range.empty() || b.m_dynamic_range == "SDR";
    if (a_sdr != b_sdr) {
        return a_sdr;
    }
    const int ra = codec_rank(a.m_vcodec, prefer_av1);
    const int rb = codec_rank(b.m_vcodec, prefer_av1);
    if (ra != rb) {
        return ra > rb;
    }
    if (!live) {
        // Для записей прямой HTTP-поток надёжнее и быстрее перематывается, чем HLS.
        const bool a_http = a.m_protocol == "https" || a.m_protocol == "http";
        const bool b_http = b.m_protocol == "https" || b.m_protocol == "http";
        if (a_http != b_http) {
            return a_http;
        }
    }
    return a.m_tbr > b.m_tbr;
}

bool is_original_audio(const format_t& f) {
    const std::string note = str::to_lower(f.m_note);
    return f.m_language_preference >= 10 || note.find("original") != std::string::npos ||
           note.find("default") != std::string::npos;
}

std::vector<std::pair<std::string, std::string>> headers_of(const format_t& f, std::string& user_agent) {
    std::vector<std::pair<std::string, std::string>> out;
    const auto it = f.m_json->find("http_headers");
    if (it == f.m_json->end() || !it->is_object()) {
        return out;
    }
    for (const auto& [name, value] : it->items()) {
        if (!value.is_string()) {
            continue;
        }
        if (str::iequals(name, "User-Agent")) {
            user_agent = value.get<std::string>();
        } else if (!str::iequals(name, "Accept-Encoding")) {
            out.emplace_back(name, value.get<std::string>());
        }
    }
    return out;
}

void collect_subtitles(const json& info, playback_request_t& request) {
    const auto add = [&](const json& map, bool automatic) {
        if (!map.is_object()) {
            return;
        }
        for (const auto& [lang, entries] : map.items()) {
            if (!entries.is_array() || lang == "live_chat") {
                continue;
            }
            const json* chosen = nullptr;
            for (const auto& entry : entries) {
                const std::string url = json_string(entry, "url");
                // Автопереводы субтитров (tlang=) не включаем — их сотни.
                if (url.empty() || (automatic && url.find("tlang=") != std::string::npos)) {
                    continue;
                }
                if (json_string(entry, "ext") == "vtt") {
                    chosen = &entry;
                    break;
                }
                if (!chosen) {
                    chosen = &entry;
                }
            }
            if (!chosen) {
                continue;
            }
            subtitle_option_t sub;
            sub.m_language = lang;
            sub.m_url = json_string(*chosen, "url");
            sub.m_automatic = automatic;
            sub.m_id = (automatic ? "auto:" : "sub:") + lang;
            const std::string name = json_string(*chosen, "name");
            sub.m_label = (name.empty() ? lang : name) + (automatic ? " (авто)" : "");
            request.m_subtitles.push_back(std::move(sub));
        }
    };
    if (const auto it = info.find("subtitles"); it != info.end()) {
        add(*it, false);
    }
    if (const auto it = info.find("automatic_captions"); it != info.end()) {
        add(*it, true);
    }
}

} // namespace

int64_t url_expiry_ms(std::string_view url) {
    const auto pos = url.find("expire=");
    if (pos == std::string_view::npos) {
        return 0;
    }
    int64_t seconds = 0;
    const char* begin = url.data() + pos + 7;
    std::from_chars(begin, url.data() + url.size(), seconds);
    return seconds * 1000;
}

std::vector<chapter_t> parse_chapters(const json& info, double duration) {
    std::vector<chapter_t> chapters;
    const auto it = info.find("chapters");
    if (it == info.end() || !it->is_array()) {
        return chapters;
    }
    for (const auto& c : *it) {
        if (!c.is_object() || chapters.size() >= 500) {
            continue;
        }
        chapter_t chapter;
        chapter.m_start = json_number(c, "start_time");
        chapter.m_end = json_number(c, "end_time");
        chapter.m_title = str::truncate_utf8(json_string(c, "title"), 200);
        // Отбрасываем некорректные и выходящие за длительность главы.
        if (!std::isfinite(chapter.m_start) || !std::isfinite(chapter.m_end) || chapter.m_start < 0 ||
            chapter.m_end <= chapter.m_start || (duration > 0 && chapter.m_start >= duration)) {
            continue;
        }
        chapters.push_back(std::move(chapter));
    }
    std::ranges::sort(chapters, {}, &chapter_t::m_start);
    // Одна глава на всё видео ничего не добавляет к полосе перемотки.
    if (chapters.size() < 2) {
        chapters.clear();
    }
    return chapters;
}

result_t<playback_request_t> build_playback_request(const json& info, const playback_preferences_t& prefs) {
    const auto formats = collect_formats(info);
    if (formats.empty()) {
        return make_error(errc_t::not_found, "нет доступных потоков");
    }
    playback_request_t request;
    request.m_title = json_string(info, "title");
    request.m_duration = json_number(info, "duration");
    request.m_is_live = json_bool(info, "is_live") || json_string(info, "live_status") == "is_live";
    request.m_seekable = !request.m_is_live;
    request.m_chapters = parse_chapters(info, request.m_duration);

    // Список качеств.
    std::map<std::pair<int, int>, quality_option_t, std::greater<>> qualities;
    for (const auto& f : formats) {
        if (f.has_video() && f.m_height > 0) {
            const int fps = f.m_fps > 30.5 ? static_cast<int>(f.m_fps + 0.5) : 0;
            qualities.try_emplace({f.m_height, fps}, quality_option_t{quality_id(f.m_height, f.m_fps),
                                                                      quality_label(f.m_height, f.m_fps), f.m_height});
        }
    }
    for (auto& [key, q] : qualities) {
        request.m_qualities.push_back(q);
    }

    int target_height = prefs.m_max_height;
    double target_fps = 0;
    if (!prefs.m_quality.empty()) {
        std::tie(target_height, target_fps) = parse_quality(prefs.m_quality);
    }
    const auto fits = [&](const format_t& f) {
        if (target_height > 0 && f.m_height > target_height) {
            return false;
        }
        // Явный выбор «1080p» без частоты означает обычные 30 к/с, а не 1080p60.
        const double fps_limit = target_fps > 0 ? target_fps : (prefs.m_quality.empty() ? 0.0 : 30.0);
        if (fps_limit > 0 && f.m_height == target_height && f.m_fps > fps_limit + 0.5) {
            return false;
        }
        return true;
    };

    const format_t* best_video_only = nullptr;
    const format_t* best_combined = nullptr;
    const format_t* smallest_video = nullptr;
    for (const auto& f : formats) {
        if (!f.has_video()) {
            continue;
        }
        if (!smallest_video || f.m_height < smallest_video->m_height) {
            smallest_video = &f;
        }
        if (!fits(f)) {
            continue;
        }
        const format_t*& slot = f.has_audio() ? best_combined : best_video_only;
        if (!slot || better_video(f, *slot, prefs.m_prefer_av1, request.m_is_live)) {
            slot = &f;
        }
    }

    // Аудио: выбранный язык, для записей — прямой HTTP-поток, затем оригинальная дорожка и битрейт.
    // Протокол важнее пометки «оригинал»: YouTube помечает «Default» именно HLS-аудио (itag 233/234,
    // плейлист с окном DVR, 48 кбит/с), а его сегменты посреди видео перестают отдаваться — звук
    // пропадает, хотя видео идёт. Прямые дорожки многоязычных видео сами несут пометку «original».
    const format_t* best_audio = nullptr;
    std::map<std::string, track_option_t> languages;
    for (const auto& f : formats) {
        if (f.has_video() || !f.has_audio()) {
            continue;
        }
        if (!f.m_language.empty()) {
            std::string label = f.m_note.empty() ? f.m_language : f.m_note;
            // "English (United States) original, medium" -> без пометки качества
            if (const auto comma = label.rfind(", "); comma != std::string::npos) {
                label = label.substr(0, comma);
            }
            languages.try_emplace(f.m_language, track_option_t{f.m_language, label, f.m_language});
        }
        const auto score = [&](const format_t& a) {
            const bool lang_match = !prefs.m_audio_track.empty() && a.m_language == prefs.m_audio_track;
            const bool direct = !request.m_is_live && (a.m_protocol == "https" || a.m_protocol == "http");
            return std::make_tuple(lang_match, direct, prefs.m_audio_track.empty() && is_original_audio(a),
                                   a.m_abr > 0 ? a.m_abr : a.m_tbr);
        };
        if (!best_audio || score(f) > score(*best_audio)) {
            best_audio = &f;
        }
    }
    if (languages.size() > 1) {
        for (auto& [lang, track] : languages) {
            request.m_audio_tracks.push_back(track);
        }
        request.m_selected_audio = best_audio ? best_audio->m_language : std::string();
    }

    const auto note_chunk = [&](const format_t& f) {
        if (f.m_http_chunk_size > 0 &&
            (request.m_http_chunk_size == 0 || f.m_http_chunk_size < request.m_http_chunk_size)) {
            request.m_http_chunk_size = f.m_http_chunk_size;
        }
    };

    const format_t* video = nullptr;
    if (best_video_only && best_audio &&
        (!best_combined || best_video_only->m_height >= best_combined->m_height)) {
        video = best_video_only;
        request.m_streams.push_back({video->m_url, stream_kind_t::video});
        request.m_streams.push_back({best_audio->m_url, stream_kind_t::audio});
        note_chunk(*video);
        note_chunk(*best_audio);
    } else if (best_combined) {
        video = best_combined;
        request.m_streams.push_back({video->m_url, stream_kind_t::combined});
        note_chunk(*video);
    } else if (smallest_video && smallest_video->has_audio()) {
        video = smallest_video;
        request.m_streams.push_back({video->m_url, stream_kind_t::combined});
        note_chunk(*video);
    } else if (best_audio) {
        request.m_streams.push_back({best_audio->m_url, stream_kind_t::combined});
        note_chunk(*best_audio);
        request.m_http_headers = headers_of(*best_audio, request.m_user_agent);
    } else {
        return make_error(errc_t::not_found, "не удалось подобрать поток");
    }
    if (video) {
        request.m_http_headers = headers_of(*video, request.m_user_agent);
        request.m_selected_quality = quality_id(video->m_height, video->m_fps);
    }
    for (const auto& stream : request.m_streams) {
        const int64_t expiry = url_expiry_ms(stream.m_url);
        if (expiry > 0 && (request.m_expires_at_ms == 0 || expiry < request.m_expires_at_ms)) {
            request.m_expires_at_ms = expiry;
        }
    }
    collect_subtitles(info, request);
    return request;
}

media_item_t item_from_info(const json& info, std::string source, std::string locator) {
    media_item_t item;
    item.m_source = std::move(source);
    item.m_locator = std::move(locator);
    item.m_title = str::truncate_utf8(json_string(info, "title"), 300);
    item.m_author = json_string(info, "uploader");
    if (item.m_author.empty()) {
        item.m_author = json_string(info, "channel");
    }
    item.m_author = str::truncate_utf8(item.m_author, 120);
    item.m_duration = json_number(info, "duration");
    item.m_is_live = json_bool(info, "is_live") || json_string(info, "live_status") == "is_live";
    // Миниатюра среднего размера экономит трафик и память.
    std::string thumb;
    if (const auto it = info.find("thumbnails"); it != info.end() && it->is_array()) {
        int best_diff = 1 << 30;
        for (const auto& t : *it) {
            const std::string url = json_string(t, "url");
            const int width = static_cast<int>(json_number(t, "width"));
            if (url.empty() || width == 0 || !url.starts_with("https://")) {
                continue;
            }
            const int diff = std::abs(width - 320);
            if (diff < best_diff) {
                best_diff = diff;
                thumb = url;
            }
        }
    }
    if (thumb.empty()) {
        thumb = json_string(info, "thumbnail");
    }
    if (thumb.starts_with("https://") || thumb.starts_with("http://")) {
        item.m_thumbnail = str::truncate_utf8(thumb, 2000);
    }
    return item;
}

} // namespace ph::sources
