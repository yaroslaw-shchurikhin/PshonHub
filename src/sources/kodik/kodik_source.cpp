#include "sources/kodik/kodik_source.hpp"

#include "core/strings.hpp"
#include "core/time.hpp"
#include "net/address_policy.hpp"
#include "protocol/types.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>

namespace ph::sources {

using namespace media;
using nlohmann::json;

namespace {

constexpr size_t k_max_site_cache = 32;
constexpr size_t k_max_stream_cache = 64;
constexpr size_t k_max_thumb_cache = 512;
constexpr int64_t k_site_ttl_ms = 30 * 60 * 1000;
constexpr int64_t k_stream_ttl_ms = 20 * 60 * 1000;
constexpr size_t k_max_playlist = 500;
constexpr std::string_view k_user_agent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

constexpr std::array<std::string_view, 8> k_kodik_domains = {
    "kodikplayer.com", "kodik.info", "kodik.cc", "kodik.biz",
    "kodikdb.com",     "aniqit.com", "anivod.com", "kodik-storage.com",
};

bool domain_matches(std::string_view host_lower, std::string_view domain) {
    if (host_lower == domain) {
        return true;
    }
    if (host_lower.size() > domain.size() + 1 && host_lower.ends_with(domain) &&
        host_lower[host_lower.size() - domain.size() - 1] == '.') {
        return true;
    }
    return false;
}

bool is_hex_or_alnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_digits(std::string_view s) {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

int parse_int(std::string_view s, int fallback = 0) {
    s = str::trim(s);
    int value = fallback;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    return (ec == std::errc() && end == s.data() + s.size()) ? value : fallback;
}

std::string percent_encode_form(std::string_view s) {
    std::string out;
    out.reserve(s.size() * 2);
    constexpr char k_hex[] = "0123456789ABCDEF";
    for (const unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(k_hex[(c >> 4) & 0x0F]);
            out.push_back(k_hex[c & 0x0F]);
        }
    }
    return out;
}

std::optional<std::string> base64_decode(std::string_view in) {
    static constexpr auto k_table = [] {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) {
            t[static_cast<size_t>('A' + i)] = static_cast<int8_t>(i);
            t[static_cast<size_t>('a' + i)] = static_cast<int8_t>(26 + i);
        }
        for (int i = 0; i < 10; ++i) {
            t[static_cast<size_t>('0' + i)] = static_cast<int8_t>(52 + i);
        }
        t[static_cast<size_t>('+')] = 62;
        t[static_cast<size_t>('/')] = 63;
        t[static_cast<size_t>('-')] = 62;
        t[static_cast<size_t>('_')] = 63;
        return t;
    }();

    std::string out;
    out.reserve(in.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (const unsigned char c : in) {
        if (c == '=' || std::isspace(c) != 0) {
            continue;
        }
        const int8_t val = k_table[c];
        if (val < 0) {
            return std::nullopt;
        }
        acc = (acc << 6) | static_cast<uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFFu));
        }
    }
    return out;
}

std::string html_unescape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 10) {
            out.push_back(s[i]);
            continue;
        }
        const std::string_view ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos" || ent == "#039" || ent == "#39" || ent == "#x27") {
            out.push_back('\'');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "nbsp") {
            out.push_back(' ');
        } else if (ent == "mdash") {
            out += "—";
        } else if (ent == "ndash") {
            out += "–";
        } else if (ent == "laquo") {
            out += "«";
        } else if (ent == "raquo") {
            out += "»";
        } else if (!ent.empty() && ent.front() == '#') {
            uint32_t cp = 0;
            bool ok = false;
            if (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                const auto [end, ec] = std::from_chars(ent.data() + 2, ent.data() + ent.size(), cp, 16);
                ok = (ec == std::errc() && end == ent.data() + ent.size());
            } else if (ent.size() > 1) {
                const auto [end, ec] = std::from_chars(ent.data() + 1, ent.data() + ent.size(), cp, 10);
                ok = (ec == std::errc() && end == ent.data() + ent.size());
            }
            if (ok && cp > 0 && cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else {
                out.append(s.substr(i, semi - i + 1));
            }
        } else {
            out.append(s.substr(i, semi - i + 1));
        }
        i = semi;
    }
    return out;
}

std::string strip_tags(std::string_view html) {
    std::string out;
    out.reserve(html.size());
    bool in_tag = false;
    for (const char c : html) {
        if (c == '<') {
            in_tag = true;
        } else if (c == '>') {
            in_tag = false;
        } else if (!in_tag) {
            out.push_back(c);
        }
    }
    return std::string(str::trim(html_unescape(out)));
}

// Значение атрибута внутри одного HTML-тега (<tag ... attr="value" ...>).
std::optional<std::string> tag_attr(std::string_view tag, std::string_view attr_name) {
    const std::string lower_tag = str::to_lower(tag);
    const std::string needle = str::to_lower(attr_name);
    size_t pos = 0;
    while (pos < lower_tag.size()) {
        const size_t found = lower_tag.find(needle, pos);
        if (found == std::string_view::npos) {
            return std::nullopt;
        }
        const bool boundary_before =
            found == 0 || std::isspace(static_cast<unsigned char>(lower_tag[found - 1])) != 0 ||
            lower_tag[found - 1] == '"' || lower_tag[found - 1] == '\'';
        size_t p = found + needle.size();
        while (p < lower_tag.size() && std::isspace(static_cast<unsigned char>(lower_tag[p])) != 0) {
            ++p;
        }
        if (!boundary_before || p >= lower_tag.size() || lower_tag[p] != '=') {
            pos = found + needle.size();
            continue;
        }
        ++p;
        while (p < lower_tag.size() && std::isspace(static_cast<unsigned char>(lower_tag[p])) != 0) {
            ++p;
        }
        if (p >= lower_tag.size()) {
            return std::nullopt;
        }
        if (tag[p] == '"' || tag[p] == '\'') {
            const char q = tag[p++];
            const size_t end = tag.find(q, p);
            if (end == std::string_view::npos) {
                return std::nullopt;
            }
            return html_unescape(tag.substr(p, end - p));
        }
        size_t end = p;
        while (end < tag.size() && std::isspace(static_cast<unsigned char>(tag[end])) == 0 && tag[end] != '>') {
            ++end;
        }
        return html_unescape(tag.substr(p, end - p));
    }
    return std::nullopt;
}

// Ищет JS-переменную вида `key = "value"` или `key = 'value'` в скриптах плеера.
std::string extract_js_string(std::string_view text, std::string_view key) {
    size_t pos = 0;
    while ((pos = text.find(key, pos)) != std::string_view::npos) {
        const bool ok_before =
            pos == 0 || (!is_hex_or_alnum(text[pos - 1]) && text[pos - 1] != '_');
        size_t p = pos + key.size();
        while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) {
            ++p;
        }
        if (!ok_before || p >= text.size() || text[p] != '=') {
            pos += key.size();
            continue;
        }
        ++p;
        while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) {
            ++p;
        }
        if (p < text.size() && (text[p] == '"' || text[p] == '\'')) {
            const char q = text[p++];
            std::string out;
            while (p < text.size() && text[p] != q) {
                if (text[p] == '\\' && p + 1 < text.size()) {
                    ++p;
                }
                out.push_back(text[p++]);
            }
            return out;
        }
        pos = p;
    }
    return {};
}

std::string extract_js_number(std::string_view text, std::string_view key) {
    size_t pos = 0;
    while ((pos = text.find(key, pos)) != std::string_view::npos) {
        const bool ok_before =
            pos == 0 || (!is_hex_or_alnum(text[pos - 1]) && text[pos - 1] != '_');
        size_t p = pos + key.size();
        while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) {
            ++p;
        }
        if (!ok_before || p >= text.size() || text[p] != '=') {
            pos += key.size();
            continue;
        }
        ++p;
        while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) {
            ++p;
        }
        const size_t start = p;
        while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
            ++p;
        }
        if (p > start) {
            return std::string(text.substr(start, p - start));
        }
        pos = p + 1;
    }
    return {};
}

std::string extract_meta_content(std::string_view html, std::string_view prop_name) {
    size_t pos = 0;
    while ((pos = html.find("<meta", pos)) != std::string_view::npos) {
        const size_t end = html.find('>', pos);
        if (end == std::string_view::npos) {
            break;
        }
        const std::string_view tag = html.substr(pos, end - pos + 1);
        const auto prop = tag_attr(tag, "property");
        const auto name = tag_attr(tag, "name");
        if ((prop && str::iequals(*prop, prop_name)) || (name && str::iequals(*name, prop_name))) {
            if (const auto content = tag_attr(tag, "content"); content && !content->empty()) {
                return std::string(str::trim(*content));
            }
        }
        pos = end + 1;
    }
    return {};
}

std::string clean_site_title(std::string title) {
    for (const std::string_view marker : {" смотреть онлайн", " — смотреть онлайн", " - смотреть онлайн"}) {
        if (const size_t pos = str::to_lower_utf8(title).find(marker); pos != std::string::npos && pos > 0) {
            title.resize(pos);
        }
    }
    return std::string(str::trim(title));
}

std::string extract_page_title(std::string_view html) {
    const std::string lower = str::to_lower(html);
    if (const size_t h1 = lower.find("<h1"); h1 != std::string::npos) {
        const size_t open_end = lower.find('>', h1);
        const size_t close = open_end != std::string::npos ? lower.find("</h1>", open_end) : std::string::npos;
        if (close != std::string::npos) {
            const std::string text = strip_tags(html.substr(open_end + 1, close - open_end - 1));
            if (!text.empty() && str::is_valid_utf8(text)) {
                return str::truncate_utf8(text, 200);
            }
        }
    }
    if (std::string og = clean_site_title(extract_meta_content(html, "og:title"));
        !og.empty() && str::is_valid_utf8(og)) {
        return str::truncate_utf8(og, 200);
    }
    if (const size_t t = lower.find("<title"); t != std::string::npos) {
        const size_t open_end = lower.find('>', t);
        const size_t close = open_end != std::string::npos ? lower.find("</title>", open_end) : std::string::npos;
        if (close != std::string::npos) {
            std::string text = clean_site_title(strip_tags(html.substr(open_end + 1, close - open_end - 1)));
            if (!text.empty() && str::is_valid_utf8(text)) {
                return str::truncate_utf8(text, 200);
            }
        }
    }
    return {};
}

std::string resolve_relative_url(std::string_view raw, const str::url_t& base) {
    raw = str::trim(raw);
    if (raw.empty()) {
        return {};
    }
    if (raw.starts_with("http://") || raw.starts_with("https://")) {
        return std::string(raw);
    }
    if (raw.starts_with("//")) {
        return std::format("{}:{}", base.m_scheme.empty() ? "https" : base.m_scheme, raw);
    }
    const std::string origin = std::format("{}://{}", base.m_scheme, base.host_port());
    if (raw.front() == '/') {
        return origin + std::string(raw);
    }
    return origin + "/" + std::string(raw);
}

// Убирает параметр из query-строки URL, сохраняя остальные.
std::string remove_query_param(std::string_view url_text, std::string_view drop_key) {
    const size_t q = url_text.find('?');
    if (q == std::string_view::npos) {
        return std::string(url_text);
    }
    const std::string_view base = url_text.substr(0, q);
    const std::string_view query = url_text.substr(q + 1);
    std::string kept;
    for (const std::string_view part : str::split(query, '&')) {
        if (part.empty()) {
            continue;
        }
        const size_t eq = part.find('=');
        const std::string_view k = part.substr(0, eq);
        if (str::iequals(k, drop_key)) {
            continue;
        }
        if (!kept.empty()) {
            kept.push_back('&');
        }
        kept.append(part);
    }
    return kept.empty() ? std::string(base) : std::format("{}?{}", base, kept);
}

std::string set_query_param(std::string_view url_text, std::string_view key, std::string_view value) {
    std::string cleaned = remove_query_param(url_text, key);
    const char sep = cleaned.find('?') == std::string::npos ? '?' : '&';
    return std::format("{}{}{}={}", cleaned, sep, key, value);
}

// Ищет выбранный пользователем номер серии/сезона в query (?episode=3) или якоре (#episode=3).
std::pair<std::optional<int>, std::optional<int>> requested_season_episode(std::string_view input) {
    std::optional<int> season;
    std::optional<int> episode;
    const auto check_target = [&](std::string_view target) {
        if (const auto s = str::query_param(target, "season"); s && is_digits(*s)) {
            season = parse_int(*s);
        }
        for (const std::string_view key : {"episode", "seria", "ep"}) {
            if (const auto e = str::query_param(target, key); e && is_digits(*e)) {
                episode = parse_int(*e);
                break;
            }
        }
    };
    const size_t hash = input.find('#');
    const std::string_view before_hash = input.substr(0, hash);
    if (const auto parsed = str::parse_url(before_hash)) {
        check_target(parsed->m_target);
    }
    if (hash != std::string_view::npos) {
        const std::string frag_query = "?" + std::string(input.substr(hash + 1));
        check_target(frag_query);
    }
    return {season, episode};
}

std::string strip_episode_params(std::string_view url_text) {
    const size_t hash = url_text.find('#');
    std::string out(url_text.substr(0, hash));
    for (const std::string_view key : {"episode", "seria", "ep", "season"}) {
        out = remove_query_param(out, key);
    }
    return out;
}

std::optional<double> parse_hms(std::string_view s) {
    s = str::trim(s);
    const auto parts = str::split(s, ':');
    if (parts.size() != 2 && parts.size() != 3) {
        return std::nullopt;
    }
    double total = 0;
    for (const std::string_view p : parts) {
        if (!is_digits(p)) {
            return std::nullopt;
        }
        total = total * 60.0 + static_cast<double>(parse_int(p));
    }
    return total;
}

// Содержимое первого <select> внутри блока с указанным CSS-классом (например, "movie-translations-box").
std::string_view find_select_inside_box(std::string_view html, std::string_view box_class) {
    const size_t box = html.find(box_class);
    if (box == std::string_view::npos) {
        return {};
    }
    const size_t sel_open = html.find("<select", box);
    if (sel_open == std::string_view::npos) {
        return {};
    }
    const size_t sel_close = html.find("</select>", sel_open);
    if (sel_close == std::string_view::npos) {
        return {};
    }
    return html.substr(sel_open, sel_close - sel_open + 9);
}

template <typename callback_t>
void for_each_option(std::string_view select_html, callback_t&& cb) {
    size_t pos = 0;
    while ((pos = select_html.find("<option", pos)) != std::string_view::npos) {
        const size_t tag_end = select_html.find('>', pos);
        if (tag_end == std::string_view::npos) {
            break;
        }
        const size_t close = select_html.find("</option>", tag_end + 1);
        const std::string_view open_tag = select_html.substr(pos, tag_end - pos + 1);
        const std::string_view inner =
            close != std::string_view::npos ? select_html.substr(tag_end + 1, close - tag_end - 1) : std::string_view{};
        cb(open_tag, strip_tags(inner));
        pos = (close != std::string_view::npos) ? close + 9 : tag_end + 1;
    }
}

std::string translation_label(const kodik_source_t::translation_t& tr) {
    std::string label = tr.m_title.empty() ? ("Озвучка " + tr.m_id) : tr.m_title;
    if (const size_t sub = label.find(".Subtitles"); sub != std::string::npos) {
        label.replace(sub, 10, " (Субтитры)");
    } else if (tr.m_subtitles && str::to_lower_utf8(label).find("субтитр") == std::string::npos &&
               str::to_lower(label).find("sub") == std::string::npos) {
        label += " (Субтитры)";
    }
    return str::truncate_utf8(label, 120);
}

} // namespace

kodik_source_t::kodik_source_t(net::http_client_t* http) : m_http(http) {
    m_info.m_id = "kodik";
    m_info.m_display_name = "Kodik";
    m_info.m_caps = {capability_t::metadata, capability_t::playlists,    capability_t::seek,
                     capability_t::quality,  capability_t::audio_tracks, capability_t::network,
                     capability_t::lazy_thumbnail};
    m_info.m_input_hint = "https://animego.me/anime/…, kodikplayer.com/…";
}

bool kodik_source_t::is_kodik_host(std::string_view host) {
    const std::string h = str::to_lower(str::trim(host));
    if (h.empty()) {
        return false;
    }
    for (const std::string_view d : k_kodik_domains) {
        if (domain_matches(h, d)) {
            return true;
        }
    }
    return false;
}

bool kodik_source_t::is_known_site_host(std::string_view host) {
    std::string h = str::to_lower(str::trim(host));
    if (h.starts_with("www.")) {
        h.erase(0, 4);
    }
    // Зеркала AnimeGO (animego.me, animego.org, animego.one, animego.club и др.).
    const size_t dot = h.find('.');
    if (dot != std::string::npos && h.substr(0, dot) == "animego" && h.size() > dot + 2) {
        return true;
    }
    return false;
}

std::optional<std::string> kodik_source_t::normalize_embed_url(std::string_view raw, std::string_view base_scheme) {
    std::string text = html_unescape(str::trim(raw));
    // Внутри JSON-строк слэши часто экранированы как «\/».
    std::string unescaped;
    unescaped.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '/') {
            unescaped.push_back('/');
            ++i;
        } else {
            unescaped.push_back(text[i]);
        }
    }
    if (unescaped.starts_with("//")) {
        unescaped = std::format("{}:{}", base_scheme.empty() ? "https" : base_scheme, unescaped);
    }
    const size_t hash = unescaped.find('#');
    if (hash != std::string::npos) {
        unescaped.resize(hash);
    }
    const auto parsed = str::parse_url(unescaped);
    if (!parsed || (parsed->m_scheme != "http" && parsed->m_scheme != "https") || !is_kodik_host(parsed->m_host)) {
        return std::nullopt;
    }
    const std::string path = parsed->m_target.substr(0, parsed->m_target.find('?'));
    const auto segs = str::split(path, '/');
    // Канонический путь Kodik: /(video|seria|serial)/<id>/<hash>[/720p]
    if (segs.size() < 4 || (segs[1] != "video" && segs[1] != "seria" && segs[1] != "serial") || !is_digits(segs[2]) ||
        segs[3].size() < 16 || !std::ranges::all_of(segs[3], is_hex_or_alnum)) {
        return std::nullopt;
    }
    // Сайты часто передают translations=false, чтобы скрыть список озвучек внутри iframe —
    // без этого параметра Kodik отдаёт все доступные озвучки и субтитры для выбора в плеере.
    std::string clean = remove_query_param(unescaped, "translations");
    if (clean.starts_with("http://")) {
        clean.replace(0, 7, "https://");
    }
    return clean;
}

std::optional<std::string> kodik_source_t::extract_embed_url(std::string_view html) {
    // Приводим экранированные слэши JSON («\/\/kodikplayer.com\/...») к обычному виду.
    std::string norm;
    norm.reserve(html.size());
    for (size_t i = 0; i < html.size(); ++i) {
        if (html[i] == '\\' && i + 1 < html.size() && html[i + 1] == '/') {
            norm.push_back('/');
            ++i;
        } else {
            norm.push_back(html[i]);
        }
    }
    const std::string lower = str::to_lower(norm);
    for (const std::string_view domain : k_kodik_domains) {
        size_t pos = 0;
        while ((pos = lower.find(domain, pos)) != std::string::npos) {
            size_t start = pos;
            while (start > 0) {
                const char c = norm[start - 1];
                if (c == '"' || c == '\'' || c == '<' || c == '>' || c == '(' || c == ')' ||
                    std::isspace(static_cast<unsigned char>(c)) != 0) {
                    break;
                }
                --start;
            }
            size_t end = pos + domain.size();
            while (end < norm.size()) {
                const char c = norm[end];
                if (c == '"' || c == '\'' || c == '<' || c == '>' || c == '\\' ||
                    std::isspace(static_cast<unsigned char>(c)) != 0) {
                    break;
                }
                ++end;
            }
            if (auto embed = normalize_embed_url(std::string_view(norm).substr(start, end - start))) {
                return embed;
            }
            pos += domain.size();
        }
    }
    return std::nullopt;
}

std::optional<std::string> kodik_source_t::decode_stream_url(std::string_view encoded, int shift) {
    encoded = str::trim(encoded);
    if (encoded.empty()) {
        return std::nullopt;
    }
    auto finalize = [](std::string url) -> std::optional<std::string> {
        url = std::string(str::trim(url));
        if (url.starts_with("//")) {
            url = "https:" + url;
        }
        const auto parsed = str::parse_url(url);
        if (!parsed || (parsed->m_scheme != "http" && parsed->m_scheme != "https") || parsed->m_host.empty()) {
            return std::nullopt;
        }
        return url;
    };
    if (encoded.find("//") != std::string_view::npos) {
        return finalize(std::string(encoded));
    }

    const int norm_shift = ((shift % 26) + 26) % 26;
    std::string rotated;
    rotated.reserve(encoded.size());
    for (const char ch : encoded) {
        if (ch >= 'A' && ch <= 'Z') {
            int c = (ch - 'A' + norm_shift) % 26;
            rotated.push_back(static_cast<char>('A' + c));
        } else if (ch >= 'a' && ch <= 'z') {
            int c = (ch - 'a' + norm_shift) % 26;
            rotated.push_back(static_cast<char>('a' + c));
        } else {
            rotated.push_back(ch);
        }
    }
    auto decoded = base64_decode(rotated);
    if (!decoded) {
        return std::nullopt;
    }
    return finalize(std::move(*decoded));
}

std::vector<chapter_t> kodik_source_t::parse_skip_chapters(std::string_view spec) {
    // Формат Kodik: parseSkipButton("01:50-03:22,22:25-24:04", "anime") — опенинг и эндинг.
    struct range_t {
        double m_start = 0;
        double m_end = 0;
    };
    std::vector<range_t> ranges;
    for (const std::string_view part : str::split(spec, ',')) {
        const size_t dash = part.find('-');
        if (dash == std::string_view::npos) {
            continue;
        }
        const auto s = parse_hms(part.substr(0, dash));
        const auto e = parse_hms(part.substr(dash + 1));
        if (s && e && *e > *s + 1.0) {
            ranges.push_back({*s, *e});
        }
    }
    std::ranges::sort(ranges, {}, &range_t::m_start);
    std::vector<chapter_t> chapters;
    if (ranges.empty()) {
        return chapters;
    }
    double cursor = 0.0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto& r = ranges[i];
        if (r.m_start < cursor) {
            continue;
        }
        if (r.m_start > cursor + 1.0) {
            chapters.push_back({cursor, r.m_start, cursor == 0.0 ? "Вступление" : "Серия"});
        }
        const std::string label = (i == 0 && r.m_start < 600.0) ? "Опенинг" : "Эндинг";
        chapters.push_back({r.m_start, r.m_end, label});
        cursor = r.m_end;
    }
    if (!chapters.empty() && chapters.back().m_title == "Опенинг") {
        // Чтобы метка конца опенинга отображалась на полосе перемотки, добавляем основную часть серии.
        chapters.push_back({cursor, cursor + 3600.0, "Серия"});
    }
    return chapters;
}

result_t<kodik_source_t::player_page_t> kodik_source_t::parse_player_page(std::string_view html,
                                                                          std::string_view player_url) {
    const auto parsed_url = str::parse_url(player_url);
    if (!parsed_url) {
        return make_error(errc_t::invalid_argument, "некорректный адрес плеера Kodik");
    }

    player_page_t page;
    page.m_player_url = std::string(player_url);
    page.m_host = str::to_lower(parsed_url->m_host);

    page.m_media_type = extract_js_string(html, "vInfo.type");
    if (page.m_media_type.empty()) {
        page.m_media_type = extract_js_string(html, "type");
    }
    page.m_media_id = extract_js_string(html, "vInfo.id");
    if (page.m_media_id.empty()) {
        page.m_media_id = extract_js_string(html, "videoId");
    }
    page.m_media_hash = extract_js_string(html, "vInfo.hash");

    // Резервный разбор из пути /<type>/<id>/<hash>/720p, если переменные скрипта переименованы.
    if (page.m_media_type.empty() || page.m_media_id.empty() || page.m_media_hash.empty()) {
        const std::string path = parsed_url->m_target.substr(0, parsed_url->m_target.find('?'));
        const auto segs = str::split(path, '/');
        if (segs.size() >= 4) {
            if (page.m_media_type.empty()) {
                page.m_media_type = std::string(segs[1]);
            }
            if (page.m_media_id.empty()) {
                page.m_media_id = std::string(segs[2]);
            }
            if (page.m_media_hash.empty()) {
                page.m_media_hash = std::string(segs[3]);
            }
        }
    }
    if (page.m_media_type.empty() || page.m_media_id.empty() || page.m_media_hash.empty()) {
        return make_error(errc_t::not_found, "видео в плеере Kodik недоступно");
    }

    if (const std::string raw_params = extract_js_string(html, "urlParams"); !raw_params.empty()) {
        const json j = json::parse(raw_params, nullptr, false);
        if (j.is_object()) {
            auto get_str = [&](const char* k) {
                const auto it = j.find(k);
                return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string{};
            };
            page.m_domain = get_str("d");
            page.m_d_sign = get_str("d_sign");
            page.m_pd = get_str("pd");
            page.m_pd_sign = get_str("pd_sign");
            page.m_ref = str::percent_decode(get_str("ref"));
            page.m_ref_sign = get_str("ref_sign");
        }
    }
    if (page.m_domain.empty()) {
        page.m_domain = extract_js_string(html, "domain");
    }
    if (page.m_d_sign.empty()) {
        page.m_d_sign = extract_js_string(html, "d_sign");
    }
    if (page.m_pd.empty()) {
        page.m_pd = extract_js_string(html, "pd");
    }
    if (page.m_pd_sign.empty()) {
        page.m_pd_sign = extract_js_string(html, "pd_sign");
    }
    if (page.m_ref.empty()) {
        page.m_ref = str::percent_decode(extract_js_string(html, "ref"));
    }
    if (page.m_ref_sign.empty()) {
        page.m_ref_sign = extract_js_string(html, "ref_sign");
    }
    if (page.m_pd.empty()) {
        page.m_pd = page.m_host;
    }

    page.m_translation_id = extract_js_number(html, "translationId");
    page.m_translation_title = extract_js_string(html, "translationTitle");

    // Ссылка на скрипт плеера (на случай ротации пути /ftor или сдвига шифра).
    if (const size_t js_pos = html.find("/assets/js/app.player_"); js_pos != std::string_view::npos) {
        size_t end = js_pos;
        while (end < html.size() && html[end] != '"' && html[end] != '\'' && html[end] != '>') {
            ++end;
        }
        page.m_script_path = std::string(html.substr(js_pos, end - js_pos));
    }

    // Кадр-превью из массива thumbnails = ["//cloud2.solodcdn.com/.../thumb001.jpg", ...].
    if (const size_t th = html.find("var thumbnails"); th != std::string_view::npos) {
        const size_t lb = html.find('[', th);
        const size_t rb = lb != std::string_view::npos ? html.find(']', lb) : std::string_view::npos;
        if (rb != std::string_view::npos) {
            const std::string_view arr = html.substr(lb, rb - lb + 1);
            const size_t q1 = arr.find_first_of("\"'");
            const size_t q2 = q1 != std::string_view::npos ? arr.find(arr[q1], q1 + 1) : std::string_view::npos;
            if (q2 != std::string_view::npos) {
                page.m_thumbnail = resolve_relative_url(arr.substr(q1 + 1, q2 - q1 - 1), *parsed_url);
            }
        }
    }

    // Метки опенинга и эндинга из parseSkipButton("01:50-03:22,22:25-24:04", ...).
    if (const size_t sb = html.find("parseSkipButton("); sb != std::string_view::npos) {
        const size_t q1 = html.find_first_of("\"'", sb);
        if (q1 != std::string_view::npos && q1 - sb < 32) {
            const char q = html[q1];
            const size_t q2 = html.find(q, q1 + 1);
            if (q2 != std::string_view::npos && q2 - q1 < 256) {
                page.m_chapters = parse_skip_chapters(html.substr(q1 + 1, q2 - q1 - 1));
            }
        }
    }

    // Озвучки и субтитры (.movie-translations-box или .serial-translations-box).
    for (const std::string_view box : {"movie-translations-box", "serial-translations-box"}) {
        const std::string_view sel = find_select_inside_box(html, box);
        if (sel.empty()) {
            continue;
        }
        for_each_option(sel, [&](std::string_view opt_tag, std::string text) {
            translation_t tr;
            tr.m_id = tag_attr(opt_tag, "data-id").value_or(tag_attr(opt_tag, "value").value_or(""));
            tr.m_title = tag_attr(opt_tag, "data-title").value_or(text);
            tr.m_media_id = tag_attr(opt_tag, "data-media-id").value_or("");
            tr.m_media_hash = tag_attr(opt_tag, "data-media-hash").value_or("");
            tr.m_media_type = tag_attr(opt_tag, "data-media-type").value_or(page.m_media_type);
            const std::string tr_type = tag_attr(opt_tag, "data-translation-type").value_or("");
            tr.m_subtitles = str::iequals(tr_type, "subtitles");
            const std::string lower_opt = str::to_lower(opt_tag);
            tr.m_selected = lower_opt.find("selected") != std::string::npos ||
                            (!page.m_translation_id.empty() && tr.m_id == page.m_translation_id);
            if (!tr.m_id.empty() && !tr.m_media_id.empty() && !tr.m_media_hash.empty()) {
                page.m_translations.push_back(std::move(tr));
            }
        });
        if (!page.m_translations.empty()) {
            break;
        }
    }

    // Серии встраиваемого сериального плеера (/serial/<id>/<hash>/720p).
    int current_season = 1;
    if (const std::string_view season_sel = find_select_inside_box(html, "serial-seasons-box"); !season_sel.empty()) {
        for_each_option(season_sel, [&](std::string_view opt_tag, const std::string&) {
            if (str::to_lower(opt_tag).find("selected") != std::string::npos) {
                if (const auto v = tag_attr(opt_tag, "value"); v && is_digits(*v)) {
                    current_season = parse_int(*v, 1);
                }
            }
        });
    }
    if (const std::string_view series_sel = find_select_inside_box(html, "serial-series-box"); !series_sel.empty()) {
        for_each_option(series_sel, [&](std::string_view opt_tag, std::string text) {
            const auto val = tag_attr(opt_tag, "value");
            if (!val || !is_digits(*val)) {
                return;
            }
            serial_episode_t ep;
            ep.m_season = current_season;
            ep.m_number = parse_int(*val);
            ep.m_title = tag_attr(opt_tag, "data-title").value_or(text);
            ep.m_media_id = tag_attr(opt_tag, "data-id").value_or("");
            ep.m_media_hash = tag_attr(opt_tag, "data-hash").value_or("");
            if (ep.m_number > 0) {
                page.m_episodes.push_back(std::move(ep));
            }
        });
    }

    return page;
}

kodik_source_t::animego_player_t kodik_source_t::parse_animego_player(std::string_view html) {
    animego_player_t out;
    std::map<int, std::string> by_number;

    size_t pos = 0;
    while ((pos = html.find('<', pos)) != std::string_view::npos) {
        const size_t end = html.find('>', pos);
        if (end == std::string_view::npos) {
            break;
        }
        const std::string_view tag = html.substr(pos, end - pos + 1);
        if (tag.find("data-episode") != std::string_view::npos) {
            const auto ep_id = tag_attr(tag, "data-episode");
            const auto ep_num = tag_attr(tag, "data-episode-number");
            if (ep_id && ep_num && is_digits(*ep_id) && is_digits(*ep_num)) {
                const int num = parse_int(*ep_num);
                if (num > 0) {
                    by_number.try_emplace(num, *ep_id);
                }
            }
        }
        if (out.m_embed_url.empty() && tag.find("data-player") != std::string_view::npos) {
            if (const auto player = tag_attr(tag, "data-player")) {
                if (auto norm = normalize_embed_url(*player)) {
                    out.m_embed_url = std::move(*norm);
                }
            }
        }
        pos = end + 1;
    }

    if (out.m_embed_url.empty()) {
        if (auto found = extract_embed_url(html)) {
            out.m_embed_url = std::move(*found);
        }
    }
    for (auto& [num, id] : by_number) {
        out.m_episodes.push_back({num, std::move(id)});
    }
    return out;
}

result_t<std::map<int, std::string>> kodik_source_t::parse_ftor_links(const json& response, int shift) {
    const auto it = response.find("links");
    if (it == response.end() || !it->is_object()) {
        return make_error(errc_t::not_found, "сервер Kodik не вернул ссылки на потоки");
    }
    std::map<int, std::string> streams;
    for (const auto& [quality_key, arr] : it->items()) {
        int height = 0;
        const std::string_view qv(quality_key);
        const size_t digits_end = qv.find_first_not_of("0123456789");
        const std::string_view num = qv.substr(0, digits_end);
        if (!is_digits(num)) {
            continue;
        }
        height = parse_int(num);
        if (height <= 0 || !arr.is_array()) {
            continue;
        }
        for (const auto& entry : arr) {
            if (!entry.is_object()) {
                continue;
            }
            const auto src_it = entry.find("src");
            if (src_it == entry.end() || !src_it->is_string()) {
                continue;
            }
            const std::string src = src_it->get<std::string>();
            if (src.empty()) {
                continue;
            }
            if (auto decoded = decode_stream_url(src, shift)) {
                // Предпочитаем HLS-манифест, если для одного качества пришло несколько вариантов.
                const auto existing = streams.find(height);
                if (existing == streams.end() || decoded->find(".m3u8") != std::string::npos) {
                    streams[height] = std::move(*decoded);
                }
            }
        }
    }
    if (streams.empty()) {
        return make_error(errc_t::not_found, "не удалось расшифровать потоки Kodik");
    }
    return streams;
}

bool kodik_source_t::accepts(std::string_view input) const {
    input = str::trim(input);
    if (input.find("<iframe") != std::string_view::npos || input.find("<IFRAME") != std::string_view::npos) {
        return extract_embed_url(input).has_value();
    }
    if (normalize_embed_url(input).has_value()) {
        return true;
    }
    const auto parsed = str::parse_url(input);
    if (!parsed || (parsed->m_scheme != "http" && parsed->m_scheme != "https")) {
        return false;
    }
    return is_kodik_host(parsed->m_host) || is_known_site_host(parsed->m_host);
}

result_t<std::string> kodik_source_t::http_get(const std::string& url, const std::string& referer, bool ajax,
                                               const source_context_t& ctx) {
    if (!m_http) {
        return make_error(errc_t::network, "HTTP-клиент недоступен для источника Kodik");
    }
    if (ctx.m_cancel.cancelled()) {
        return make_error(errc_t::cancelled, "операция отменена");
    }
    net::http_request_t req;
    req.m_method = "GET";
    req.m_url = url;
    req.m_proxy = ctx.m_proxy;
    req.m_max_body = 8 * 1024 * 1024;
    req.m_timeout = std::chrono::milliseconds(20'000);
    req.m_address_filter = net::is_public_address;
    req.m_headers.emplace_back("User-Agent", std::string(k_user_agent));
    req.m_headers.emplace_back("Accept-Language", "ru-RU,ru;q=0.9,en-US;q=0.8,en;q=0.7");
    if (ajax) {
        req.m_headers.emplace_back("Accept", "application/json, text/javascript, */*; q=0.01");
        req.m_headers.emplace_back("X-Requested-With", "XMLHttpRequest");
    } else {
        req.m_headers.emplace_back("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    }
    if (!referer.empty()) {
        req.m_headers.emplace_back("Referer", referer);
    }
    auto resp = m_http->get_blocking(std::move(req), ctx.m_cancel);
    if (!resp) {
        return resp.error();
    }
    if (resp->m_status == 403 || resp->m_status == 451) {
        return make_error(errc_t::permission_denied,
                          std::format("сайт вернул HTTP {} — попробуйте включить прокси для Kodik в настройках",
                                      resp->m_status));
    }
    if (resp->m_status == 404) {
        return make_error(errc_t::not_found, "страница видео не найдена (HTTP 404)");
    }
    if (resp->m_status < 200 || resp->m_status >= 300) {
        return make_error(errc_t::network, std::format("ошибка загрузки страницы (HTTP {})", resp->m_status));
    }
    return std::move(resp->m_body);
}

result_t<std::string> kodik_source_t::http_post_form(const std::string& url, const std::string& referer,
                                                     const std::string& origin,
                                                     const std::vector<std::pair<std::string, std::string>>& form,
                                                     const source_context_t& ctx) {
    if (!m_http) {
        return make_error(errc_t::network, "HTTP-клиент недоступен для источника Kodik");
    }
    if (ctx.m_cancel.cancelled()) {
        return make_error(errc_t::cancelled, "операция отменена");
    }
    std::string body;
    for (const auto& [k, v] : form) {
        if (!body.empty()) {
            body.push_back('&');
        }
        body += percent_encode_form(k);
        body.push_back('=');
        body += percent_encode_form(v);
    }
    net::http_request_t req;
    req.m_method = "POST";
    req.m_url = url;
    req.m_body = std::move(body);
    req.m_content_type = "application/x-www-form-urlencoded; charset=UTF-8";
    req.m_proxy = ctx.m_proxy;
    req.m_max_body = 2 * 1024 * 1024;
    req.m_timeout = std::chrono::milliseconds(20'000);
    req.m_address_filter = net::is_public_address;
    req.m_headers.emplace_back("User-Agent", std::string(k_user_agent));
    req.m_headers.emplace_back("Accept", "application/json, text/javascript, */*; q=0.01");
    req.m_headers.emplace_back("X-Requested-With", "XMLHttpRequest");
    if (!referer.empty()) {
        req.m_headers.emplace_back("Referer", referer);
    }
    if (!origin.empty()) {
        req.m_headers.emplace_back("Origin", origin);
    }
    auto resp = m_http->get_blocking(std::move(req), ctx.m_cancel);
    if (!resp) {
        return resp.error();
    }
    if (resp->m_status < 200 || resp->m_status >= 300) {
        return make_error(resp->m_status == 404 ? errc_t::not_found : errc_t::network,
                          std::format("ошибка запроса потоков Kodik (HTTP {})", resp->m_status));
    }
    return std::move(resp->m_body);
}

result_t<kodik_source_t::site_page_cache_t> kodik_source_t::fetch_site_page(const std::string& base_url,
                                                                            const source_context_t& ctx) {
    const int64_t now = time::steady_ms();
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_site_cache.find(base_url); it != m_site_cache.end() && it->second.m_expires_at_ms > now) {
            return it->second;
        }
    }

    const auto parsed_base = str::parse_url(base_url);
    if (!parsed_base) {
        return make_error(errc_t::invalid_argument, "некорректная ссылка на страницу");
    }

    auto html = http_get(base_url, {}, false, ctx);
    if (!html) {
        return html.error();
    }

    site_page_cache_t entry;
    entry.m_base_url = base_url;
    entry.m_title = extract_page_title(*html);
    if (entry.m_title.empty()) {
        entry.m_title = parsed_base->m_host;
    }
    if (const std::string og_img = extract_meta_content(*html, "og:image"); !og_img.empty()) {
        entry.m_thumbnail = resolve_relative_url(og_img, *parsed_base);
    }

    // 1. Внешний AJAX-загрузчик плеера (AnimeGO: data-anime-player-loader-url-value="/player/3805").
    std::string loader_path;
    if (const size_t attr_pos = html->find("data-anime-player-loader-url-value"); attr_pos != std::string::npos) {
        const size_t tag_start = html->rfind('<', attr_pos);
        const size_t tag_end = html->find('>', attr_pos);
        if (tag_start != std::string::npos && tag_end != std::string::npos) {
            if (const auto v = tag_attr(std::string_view(*html).substr(tag_start, tag_end - tag_start + 1),
                                        "data-anime-player-loader-url-value")) {
                loader_path = *v;
            }
        }
    }
    if (!loader_path.empty()) {
        const std::string loader_url = resolve_relative_url(loader_path, *parsed_base);
        auto loader_resp = http_get(loader_url, base_url, true, ctx);
        if (!loader_resp) {
            return loader_resp.error();
        }
        std::string player_html = *loader_resp;
        if (const json j = json::parse(*loader_resp, nullptr, false);
            j.is_object() && j.contains("data") && j["data"].is_object() && j["data"].contains("content") &&
            j["data"]["content"].is_string()) {
            player_html = j["data"]["content"].get<std::string>();
        }
        auto parsed_player = parse_animego_player(player_html);
        entry.m_direct_embed_url = std::move(parsed_player.m_embed_url);
        entry.m_animego_episodes = std::move(parsed_player.m_episodes);

        // Если для первой серии Kodik не подгружен сразу в /player/<id>, проверяем первую серию явно,
        // чтобы убедиться, что у тайтла вообще есть плеер Kodik.
        if (entry.m_direct_embed_url.empty() && !entry.m_animego_episodes.empty()) {
            const std::string ep1_url =
                resolve_relative_url("/player/videos/" + entry.m_animego_episodes.front().m_id, *parsed_base);
            if (auto ep1_resp = http_get(ep1_url, base_url, true, ctx)) {
                std::string ep1_html = *ep1_resp;
                if (const json j = json::parse(*ep1_resp, nullptr, false);
                    j.is_object() && j.contains("data") && j["data"].is_object() && j["data"].contains("content") &&
                    j["data"]["content"].is_string()) {
                    ep1_html = j["data"]["content"].get<std::string>();
                }
                entry.m_direct_embed_url = parse_animego_player(ep1_html).m_embed_url;
            }
        }
    }

    // 2. Прямой iframe / data-player / скрипт со ссылкой на Kodik на самой странице.
    if (entry.m_direct_embed_url.empty()) {
        if (auto embed = extract_embed_url(*html)) {
            entry.m_direct_embed_url = std::move(*embed);
        }
    }

    if (entry.m_direct_embed_url.empty()) {
        return make_error(errc_t::unsupported, "на этой странице не найден плеер Kodik");
    }

    entry.m_expires_at_ms = time::steady_ms() + k_site_ttl_ms;
    {
        std::lock_guard lock(m_mutex);
        if (m_site_cache.size() >= k_max_site_cache) {
            m_site_cache.clear();
        }
        m_site_cache[base_url] = entry;
    }
    return entry;
}

result_t<kodik_source_t::player_page_t> kodik_source_t::fetch_player_page(const std::string& embed_url,
                                                                          const std::string& referer,
                                                                          const source_context_t& ctx) {
    std::string effective_referer = referer;
    if (effective_referer.empty()) {
        if (const auto parsed = str::parse_url(embed_url)) {
            if (const auto d = str::query_param(parsed->m_target, "d"); d && !d->empty()) {
                effective_referer = "https://" + *d + "/";
            } else {
                effective_referer = std::format("https://{}/", parsed->m_host);
            }
        }
    }
    auto html = http_get(embed_url, effective_referer, false, ctx);
    if (!html) {
        return html.error();
    }
    return parse_player_page(*html, embed_url);
}

void kodik_source_t::refresh_script_cipher(const player_page_t& page, const source_context_t& ctx) {
    if (page.m_script_path.empty()) {
        return;
    }
    const std::string script_url = std::format("https://{}{}", page.m_host, page.m_script_path);
    auto js = http_get(script_url, page.m_player_url, false, ctx);
    if (!js) {
        return;
    }
    // Ищем url:atob("...") рядом с POST-запросом потоков.
    std::string new_path;
    if (const size_t pos = js->find("url:atob(\""); pos != std::string::npos) {
        const size_t start = pos + 10;
        const size_t end = js->find('"', start);
        if (end != std::string::npos && end - start <= 64) {
            if (auto dec = base64_decode(std::string_view(*js).substr(start, end - start));
                dec && !dec->empty() && dec->front() == '/') {
                new_path = std::move(*dec);
            }
        }
    }
    // Ищем сдвиг ROT в `charCodeAt(0)+18`.
    int new_shift = 0;
    if (const size_t pos = js->find("charCodeAt(0)+"); pos != std::string::npos) {
        const size_t start = pos + 14;
        size_t end = start;
        while (end < js->size() && (*js)[end] >= '0' && (*js)[end] <= '9') {
            ++end;
        }
        if (end > start) {
            new_shift = parse_int(std::string_view(*js).substr(start, end - start));
        }
    }
    std::lock_guard lock(m_mutex);
    if (!new_path.empty()) {
        m_ftor_path = std::move(new_path);
    }
    if (new_shift > 0 && new_shift < 26) {
        m_caesar_shift = new_shift;
    }
}

result_t<std::map<int, std::string>> kodik_source_t::fetch_streams(const player_page_t& page,
                                                                   const std::string& target_type,
                                                                   const std::string& target_id,
                                                                   const std::string& target_hash,
                                                                   const source_context_t& ctx) {
    const std::string origin = "https://" + page.m_host;
    const std::vector<std::pair<std::string, std::string>> form = {
        {"d", page.m_domain.empty() ? page.m_host : page.m_domain},
        {"d_sign", page.m_d_sign},
        {"pd", page.m_pd.empty() ? page.m_host : page.m_pd},
        {"pd_sign", page.m_pd_sign},
        {"ref", page.m_ref},
        {"ref_sign", page.m_ref_sign},
        {"bad_user", "true"},
        {"cdn_is_working", "true"},
        {"type", target_type},
        {"id", target_id},
        {"hash", target_hash},
    };

    auto try_once = [&]() -> result_t<std::map<int, std::string>> {
        std::string ftor_path;
        int shift = 18;
        {
            std::lock_guard lock(m_mutex);
            ftor_path = m_ftor_path;
            shift = m_caesar_shift;
        }
        const std::string target_referer =
            std::format("https://{}/{}/{}/{}/720p", page.m_host, target_type, target_id, target_hash);
        auto body = http_post_form(origin + ftor_path, target_referer, origin, form, ctx);
        if (!body) {
            return body.error();
        }
        const json j = json::parse(*body, nullptr, false);
        if (!j.is_object()) {
            return make_error(errc_t::parse, "некорректный JSON-ответ сервера Kodik");
        }
        return parse_ftor_links(j, shift);
    };

    auto first = try_once();
    if (first) {
        return first;
    }
    // Если Kodik обновил путь endpoint'а или сдвиг ROT в скрипте плеера, подтягиваем актуальные значения.
    refresh_script_cipher(page, ctx);
    return try_once();
}

result_t<std::vector<media_item_t>> kodik_source_t::player_items(
    const player_page_t& page, const std::string& url, std::optional<int> season, std::optional<int> episode,
    std::string_view site_title) const {
    const auto base = strip_episode_params(url);
    const auto author = str::truncate_utf8(page.m_translation_title, protocol::limits::k_max_name * 2);
    const auto group_title = !site_title.empty() ? std::string(site_title)
        : author.empty() ? std::format("Сериал Kodik ({})", page.m_media_id)
                         : std::format("Сериал Kodik · {}", author);
    std::vector<media_item_t> items;
    // Даже для единственной серии проверяем явный выбор, иначе плеер может открыть первую.
    if (episode || season || page.m_episodes.size() > 1) {
        for (const auto& ep : page.m_episodes) {
            if ((season && ep.m_season != *season) || (episode && ep.m_number != *episode)) {
                continue;
            }
            media_item_t item;
            item.m_source = m_info.m_id;
            const auto loc = set_query_param(base, "season", std::to_string(ep.m_season));
            item.m_locator = set_query_param(loc, "episode", std::to_string(ep.m_number));
            item.m_title = site_title.empty() ? ep.m_title : std::format("Серия {} — {}", ep.m_number, site_title);
            if (item.m_title.empty()) {
                item.m_title = std::format("Серия {}", ep.m_number);
            }
            item.m_title = str::truncate_utf8(item.m_title, protocol::limits::k_max_title);
            item.m_author = author;
            item.m_thumbnail = page.m_thumbnail;
            if (!episode && page.m_episodes.size() > 1) {
                item.m_group_id = str::truncate_utf8(base, 400);
                item.m_group_title = str::truncate_utf8(group_title, protocol::limits::k_max_title);
            }
            items.push_back(std::move(item));
            if (episode || items.size() >= k_max_playlist) {
                break;
            }
        }
        if (items.empty()) {
            return make_error(errc_t::not_found, "выбранный сезон или серия не найдены");
        }
        return items;
    }

    media_item_t item;
    item.m_source = m_info.m_id;
    item.m_locator = url;
    item.m_title = str::truncate_utf8(site_title.empty() ? std::format("Kodik ({})", page.m_media_id)
                                                         : std::string(site_title), protocol::limits::k_max_title);
    item.m_author = author;
    item.m_thumbnail = page.m_thumbnail;
    return std::vector<media_item_t>{std::move(item)};
}

result_t<std::vector<media_item_t>> kodik_source_t::resolve_page(std::string_view input, const source_context_t& ctx) {
    const auto [req_season, req_episode] = requested_season_episode(input);

    // 1. Прямая ссылка или HTML-код <iframe> на сам плеер Kodik.
    std::optional<std::string> direct_embed;
    if (input.find("<iframe") != std::string_view::npos || input.find("<IFRAME") != std::string_view::npos) {
        direct_embed = extract_embed_url(input);
    } else {
        direct_embed = normalize_embed_url(input);
    }

    if (direct_embed) {
        std::string fetch_url = *direct_embed;
        if (req_season) {
            fetch_url = set_query_param(fetch_url, "season", std::to_string(*req_season));
        }
        if (req_episode) {
            fetch_url = set_query_param(fetch_url, "episode", std::to_string(*req_episode));
        }
        auto page = fetch_player_page(fetch_url, {}, ctx);
        if (!page) {
            return page.error();
        }
        return player_items(*page, fetch_url, req_season, req_episode);
    }

    // 2. Внешний сайт со встроенным плеером Kodik (AnimeGO и любые другие сайты).
    const std::string base_url = strip_episode_params(str::trim(input));
    auto site = fetch_site_page(base_url, ctx);
    if (!site) {
        return site.error();
    }

    // 2а. Сериал со списком серий на самой площадке (например, AnimeGO).
    if (!site->m_animego_episodes.empty()) {
        const bool multi = site->m_animego_episodes.size() > 1;
        const std::string group_id = str::truncate_utf8(site->m_base_url, 400);
        const std::string group_title = str::truncate_utf8(site->m_title, 200);
        std::vector<media_item_t> items;
        for (const auto& ep : site->m_animego_episodes) {
            if (req_episode && ep.m_number != *req_episode) {
                continue;
            }
            if (items.size() >= k_max_playlist) {
                break;
            }
            media_item_t item;
            item.m_source = m_info.m_id;
            item.m_locator = set_query_param(site->m_base_url, "episode", std::to_string(ep.m_number));
            // Номер серии в начале — остаётся видимым даже при обрезке длинного названия в узкой панели.
            item.m_title = multi ? str::truncate_utf8(std::format("Серия {} — {}", ep.m_number, site->m_title), 200)
                                 : str::truncate_utf8(site->m_title, protocol::limits::k_max_title);
            item.m_thumbnail = site->m_thumbnail;
            if (multi && !req_episode) {
                item.m_group_id = group_id;
                item.m_group_title = group_title;
            }
            items.push_back(std::move(item));
        }
        if (items.empty()) {
            return make_error(errc_t::not_found, "указанная серия не найдена на странице");
        }
        return items;
    }

    // 2б. Страница встраивает сериальный плеер Kodik (/serial/<id>/<hash>/720p), где список серий внутри iframe.
    if (site->m_direct_embed_url.find("/serial/") != std::string::npos) {
        std::string probe_embed = site->m_direct_embed_url;
        if (req_season) {
            probe_embed = set_query_param(probe_embed, "season", std::to_string(*req_season));
        }
        auto page = fetch_player_page(probe_embed, site->m_base_url, ctx);
        if (!page && (req_episode || req_season)) {
            return page.error();
        }
        if (page) {
            if (!site->m_thumbnail.empty()) {
                page->m_thumbnail = site->m_thumbnail;
            }
            return player_items(*page, site->m_base_url, req_season, req_episode, site->m_title);
        }
    }
    if (req_episode || req_season) {
        return make_error(errc_t::not_found, "не удалось определить выбранную серию");
    }

    // 2в. Одиночный фильм / серия.
    media_item_t item;
    item.m_source = m_info.m_id;
    item.m_locator = site->m_base_url;
    item.m_title = str::truncate_utf8(site->m_title, protocol::limits::k_max_title);
    item.m_thumbnail = site->m_thumbnail;
    return std::vector<media_item_t>{std::move(item)};
}

result_t<std::vector<media_item_t>> kodik_source_t::resolve_input(std::string_view input, const source_context_t& ctx) {
    if (!accepts(input)) {
        return make_error(errc_t::invalid_argument, "ссылка не относится к поддерживаемым сайтам Kodik");
    }
    return resolve_page(input, ctx);
}

result_t<std::string> kodik_source_t::resolve_locator_to_embed(const std::string& locator, std::string& out_referer,
                                                               const source_context_t& ctx) {
    if (auto direct = normalize_embed_url(locator)) {
        out_referer.clear();
        return *direct;
    }

    const auto [req_season, req_episode] = requested_season_episode(locator);
    const std::string base_url = strip_episode_params(locator);
    const auto parsed_base = str::parse_url(base_url);
    if (!parsed_base) {
        return make_error(errc_t::invalid_argument, "некорректный локатор Kodik");
    }
    out_referer = base_url;

    auto site = fetch_site_page(base_url, ctx);
    if (!site) {
        return site.error();
    }

    if (!site->m_animego_episodes.empty()) {
        const int target_num = req_episode.value_or(site->m_animego_episodes.front().m_number);
        if (target_num == site->m_animego_episodes.front().m_number && !site->m_direct_embed_url.empty()) {
            return site->m_direct_embed_url;
        }
        const auto it = std::ranges::find(site->m_animego_episodes, target_num, &animego_episode_t::m_number);
        if (it == site->m_animego_episodes.end()) {
            return make_error(errc_t::not_found, std::format("серия {} не найдена", target_num));
        }
        const std::string ep_url = resolve_relative_url("/player/videos/" + it->m_id, *parsed_base);
        auto resp = http_get(ep_url, base_url, true, ctx);
        if (!resp) {
            return resp.error();
        }
        std::string ep_html = *resp;
        if (const json j = json::parse(*resp, nullptr, false);
            j.is_object() && j.contains("data") && j["data"].is_object() && j["data"].contains("content") &&
            j["data"]["content"].is_string()) {
            ep_html = j["data"]["content"].get<std::string>();
        }
        auto parsed_ep = parse_animego_player(ep_html);
        if (parsed_ep.m_embed_url.empty()) {
            return make_error(errc_t::not_found, std::format("для серии {} нет плеера Kodik", target_num));
        }
        return parsed_ep.m_embed_url;
    }

    std::string embed = site->m_direct_embed_url;
    if (req_season) {
        embed = set_query_param(embed, "season", std::to_string(*req_season));
    }
    if (req_episode) {
        embed = set_query_param(embed, "episode", std::to_string(*req_episode));
    }
    return embed;
}

result_t<playback_request_t> kodik_source_t::resolve_playback(const media_item_t& item,
                                                              const playback_preferences_t& prefs,
                                                              const source_context_t& ctx) {
    // Определяем желаемую озвучку: явный выбор в меню плеера запоминается для следующих серий очереди.
    std::string desired_tr_id;
    std::string desired_tr_title;
    {
        std::lock_guard lock(m_mutex);
        if (!prefs.m_audio_track.empty()) {
            m_preferred_translation_id = prefs.m_audio_track;
        }
        desired_tr_id = !prefs.m_audio_track.empty() ? prefs.m_audio_track : m_preferred_translation_id;
        desired_tr_title = m_preferred_translation_title;
    }

    const std::string cache_key = item.m_locator + "|tr=" + desired_tr_id;
    player_page_t page;
    std::map<int, std::string> streams;
    bool from_cache = false;

    {
        const int64_t now = time::steady_ms();
        std::lock_guard lock(m_mutex);
        if (const auto it = m_stream_cache.find(cache_key); it != m_stream_cache.end() && it->second.m_expires_at_ms > now) {
            page = it->second.m_page;
            streams = it->second.m_streams;
            from_cache = true;
        }
    }

    if (!from_cache) {
        std::string referer;
        auto embed_url = resolve_locator_to_embed(item.m_locator, referer, ctx);
        if (!embed_url) {
            return embed_url.error();
        }
        auto base_page = fetch_player_page(*embed_url, referer, ctx);
        if (!base_page) {
            return base_page.error();
        }
        page = std::move(*base_page);

        // Выбираем озвучку/субтитры среди доступных для этой серии.
        const translation_t* chosen = nullptr;
        if (!desired_tr_id.empty()) {
            for (const auto& tr : page.m_translations) {
                if (tr.m_id == desired_tr_id) {
                    chosen = &tr;
                    break;
                }
            }
        }
        if (!chosen && !desired_tr_title.empty()) {
            for (const auto& tr : page.m_translations) {
                if (str::iequals(tr.m_title, desired_tr_title)) {
                    chosen = &tr;
                    break;
                }
            }
        }

        std::string target_type = page.m_media_type;
        std::string target_id = page.m_media_id;
        std::string target_hash = page.m_media_hash;

        if (chosen) {
            {
                std::lock_guard lock(m_mutex);
                if (!prefs.m_audio_track.empty()) {
                    m_preferred_translation_title = chosen->m_title;
                }
            }
            if (chosen->m_media_type == "serial") {
                // Для сериального плеера у каждой озвучки свой serial id/hash — запрашиваем страницу
                // этой озвучки с теми же season/episode, чтобы получить id конкретной серии.
                const auto [req_season, req_episode] = requested_season_episode(*embed_url);
                std::string tr_url =
                    std::format("https://{}/serial/{}/{}/720p", page.m_host, chosen->m_media_id, chosen->m_media_hash);
                if (req_season) {
                    tr_url = set_query_param(tr_url, "season", std::to_string(*req_season));
                }
                if (req_episode) {
                    tr_url = set_query_param(tr_url, "episode", std::to_string(*req_episode));
                }
                if (auto tr_page = fetch_player_page(tr_url, referer, ctx)) {
                    target_type = tr_page->m_media_type;
                    target_id = tr_page->m_media_id;
                    target_hash = tr_page->m_media_hash;
                    if (!tr_page->m_chapters.empty()) {
                        page.m_chapters = tr_page->m_chapters;
                    }
                }
            } else {
                target_type = chosen->m_media_type;
                target_id = chosen->m_media_id;
                target_hash = chosen->m_media_hash;
            }
            page.m_translation_id = chosen->m_id;
            page.m_translation_title = chosen->m_title;
            for (auto& tr : page.m_translations) {
                tr.m_selected = (tr.m_id == chosen->m_id);
            }
        }

        auto fetched = fetch_streams(page, target_type, target_id, target_hash, ctx);
        if (!fetched) {
            return fetched.error();
        }
        streams = std::move(*fetched);

        std::lock_guard lock(m_mutex);
        const int64_t exp = time::steady_ms() + k_stream_ttl_ms;
        if (m_stream_cache.size() >= k_max_stream_cache) {
            m_stream_cache.clear();
        }
        m_stream_cache[cache_key] = {page, streams, exp};
        if (!page.m_thumbnail.empty()) {
            if (m_episode_thumbs.size() >= k_max_thumb_cache) {
                m_episode_thumbs.clear();
            }
            m_episode_thumbs[item.m_locator] = {page.m_thumbnail, exp};
        }
    }

    playback_request_t request;
    request.m_title = item.m_title;
    request.m_duration = item.m_duration;
    request.m_is_live = false;
    request.m_seekable = true;
    request.m_use_proxy = ctx.m_proxy.has_value();
    request.m_user_agent = std::string(k_user_agent);
    request.m_http_headers.emplace_back("Referer", std::format("https://{}/", page.m_host));
    request.m_chapters = page.m_chapters;

    // Список качеств (по убыванию высоты кадра: 1080p, 720p, 480p, 360p).
    for (auto it = streams.rbegin(); it != streams.rend(); ++it) {
        const std::string qid = std::format("{}p", it->first);
        request.m_qualities.push_back({qid, qid, it->first});
    }

    int target_height = prefs.m_max_height;
    if (!prefs.m_quality.empty()) {
        const std::string_view qv(prefs.m_quality);
        const std::string_view digits = qv.substr(0, qv.find_first_not_of("0123456789"));
        if (is_digits(digits)) {
            target_height = parse_int(digits);
        }
    }

    const std::pair<const int, std::string>* best = nullptr;
    for (const auto& kv : streams) {
        if (target_height <= 0 || kv.first <= target_height) {
            best = &kv;
        }
    }
    if (!best) {
        best = &(*streams.begin());
    }
    request.m_streams.push_back({best->second, stream_kind_t::combined});
    request.m_selected_quality = std::format("{}p", best->first);

    // Озвучки и субтитры Kodik как переключаемые аудиодорожки в меню плеера.
    if (page.m_translations.size() > 1) {
        std::string selected_id = page.m_translation_id;
        for (const auto& tr : page.m_translations) {
            request.m_audio_tracks.push_back({tr.m_id, translation_label(tr), "ru"});
            if (tr.m_selected && selected_id.empty()) {
                selected_id = tr.m_id;
            }
        }
        if (selected_id.empty()) {
            selected_id = page.m_translations.front().m_id;
        }
        request.m_selected_audio = std::move(selected_id);
    }

    return request;
}

result_t<std::string> kodik_source_t::resolve_thumbnail(const media_item_t& item, const source_context_t& ctx) {
    if (item.m_locator.empty()) {
        return std::string{};
    }
    const int64_t now = time::steady_ms();
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_episode_thumbs.find(item.m_locator); it != m_episode_thumbs.end() && it->second.m_expires_at_ms > now) {
            return it->second.m_url;
        }
    }
    std::string referer;
    auto embed_url = resolve_locator_to_embed(item.m_locator, referer, ctx);
    if (!embed_url) {
        return embed_url.error();
    }
    auto page = fetch_player_page(*embed_url, referer, ctx);
    if (!page) {
        return page.error();
    }
    if (!page->m_thumbnail.empty()) {
        std::lock_guard lock(m_mutex);
        if (m_episode_thumbs.size() >= k_max_thumb_cache) {
            m_episode_thumbs.clear();
        }
        m_episode_thumbs[item.m_locator] = {page->m_thumbnail, time::steady_ms() + k_stream_ttl_ms};
    }
    return page->m_thumbnail;
}

void kodik_source_t::invalidate(const media_item_t& item) {
    const std::string base_url = strip_episode_params(item.m_locator);
    std::lock_guard lock(m_mutex);
    m_site_cache.erase(base_url);
    m_episode_thumbs.erase(item.m_locator);
    std::erase_if(m_stream_cache, [&](const auto& kv) { return kv.first.starts_with(item.m_locator); });
}

} // namespace ph::sources
