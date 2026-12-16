#include "ui/widgets.hpp"

#include "core/strings.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <cmath>
#include <format>
#include <numbers>
#include <vector>

namespace ph::ui {

namespace {

constexpr float k_pi = std::numbers::pi_v<float>;

// ---- геометрия Lucide --------------------------------------------------------------
//
// Иконки описаны данными SVG-путей Lucide 0.468.0 (ISC) в сетке 24×24. Чтобы не тащить в
// клиент разбор XML, элементы <circle> и <rect> записаны двумя дополнительными командами:
//   O cx cy r              — окружность;
//   R x y w h rx           — прямоугольник со скруглением rx.
// <line> и <polygon> записаны обычными командами M/L/Z. Пути разбираются один раз и
// хранятся как ломаные в единицах сетки.

struct icon_source_t {
    const char* m_stroke = nullptr;
    const char* m_fill = nullptr; // залитые фигуры (Play, Pause) — поверх обводятся тем же путём
};

constexpr const char* k_speaker = "M11 4.702a.705.705 0 0 0-1.203-.498L6.413 7.587A1.4 1.4 0 0 1 5.416 8H3a1 1 0 0 0-1 1v6a1 1 "
                                  "0 0 0 1 1h2.416a1.4 1.4 0 0 1 .997.413l3.383 3.384A.705.705 0 0 0 11 19.298z";
constexpr const char* k_repeat = "M17 2l4 4-4 4 M3 11v-1a4 4 0 0 1 4-4h14 M7 22l-4-4 4-4 M21 13v1a4 4 0 0 1-4 4H3";

icon_source_t icon_source(icon_t icon) {
    switch (icon) {
    case icon_t::play: return {"M6 3L20 12L6 21Z", "M6 3L20 12L6 21Z"};
    case icon_t::pause: return {"R14 4 4 16 1 R6 4 4 16 1", "R14 4 4 16 1 R6 4 4 16 1"};
    case icon_t::next: return {"M5 4L15 12L5 20Z M19 5L19 19"};
    case icon_t::back10: return {"M3 12a9 9 0 1 0 9-9 9.75 9.75 0 0 0-6.74 2.74L3 8 M3 3v5h5"};
    case icon_t::forward10: return {"M21 12a9 9 0 1 1-9-9c2.52 0 4.93 1 6.74 2.74L21 8 M21 3v5h-5"};
    case icon_t::volume: return {"M16 9a5 5 0 0 1 0 6 M19.364 18.364a9 9 0 0 0 0-12.728"};
    case icon_t::mute: return {"M22 9L16 15 M16 9L22 15"};
    case icon_t::pip: return {"M21 9V6a2 2 0 0 0-2-2H4a2 2 0 0 0-2 2v10c0 1.1.9 2 2 2h4 R12 13 10 7 2"};
    case icon_t::fullscreen:
        return {"M8 3H5a2 2 0 0 0-2 2v3 M21 8V5a2 2 0 0 0-2-2h-3 M3 16v3a2 2 0 0 0 2 2h3 M16 21h3a2 2 0 0 0 2-2v-3"};
    case icon_t::exit_fullscreen:
        return {"M8 3v3a2 2 0 0 1-2 2H3 M21 8h-3a2 2 0 0 1-2-2V3 M3 16h3a2 2 0 0 1 2 2v3 M16 21v-3a2 2 0 0 1 2-2h3"};
    case icon_t::settings:
        return {"M12.22 2h-.44a2 2 0 0 0-2 2v.18a2 2 0 0 1-1 1.73l-.43.25a2 2 0 0 1-2 0l-.15-.08a2 2 0 0 0-2.73.73l-.22.38"
                "a2 2 0 0 0 .73 2.73l.15.1a2 2 0 0 1 1 1.72v.51a2 2 0 0 1-1 1.74l-.15.09a2 2 0 0 0-.73 2.73l.22.38a2 2 0 0 0 "
                "2.73.73l.15-.08a2 2 0 0 1 2 0l.43.25a2 2 0 0 1 1 1.73V20a2 2 0 0 0 2 2h.44a2 2 0 0 0 2-2v-.18a2 2 0 0 1 "
                "1-1.73l.43-.25a2 2 0 0 1 2 0l.15.08a2 2 0 0 0 2.73-.73l.22-.39a2 2 0 0 0-.73-2.73l-.15-.08a2 2 0 0 1-1-1.74"
                "v-.5a2 2 0 0 1 1-1.74l.15-.09a2 2 0 0 0 .73-2.73l-.22-.38a2 2 0 0 0-2.73-.73l-.15.08a2 2 0 0 1-2 0l-.43-.25"
                "a2 2 0 0 1-1-1.73V4a2 2 0 0 0-2-2z O12 12 3"};
    case icon_t::queue: return {"M12 12H3 M16 6H3 M12 18H3 M16 12l5 3-5 3v-6Z"};
    case icon_t::search: return {"O11 11 8 M21 21l-4.3-4.3"};
    case icon_t::users:
        return {"M16 21v-2a4 4 0 0 0-4-4H6a4 4 0 0 0-4 4v2 O9 7 4 M22 21v-2a4 4 0 0 0-3-3.87 M16 3.13a4 4 0 0 1 0 7.75"};
    case icon_t::link: return {"M9 17H7A5 5 0 0 1 7 7h2 M15 7h2a5 5 0 1 1 0 10h-2 M8 12L16 12"};
    case icon_t::plus: return {"M5 12h14 M12 5v14"};
    case icon_t::close: return {"M18 6L6 18 M6 6l12 12"};
    case icon_t::trash:
        return {"M3 6h18 M19 6v14c0 1-1 2-2 2H7c-1 0-2-1-2-2V6 M8 6V4c0-1 1-2 2-2h4c1 0 2 1 2 2v2 M10 11L10 17 M14 11L14 17"};
    case icon_t::copy: return {"R8 8 14 14 2 M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2"};
    case icon_t::refresh:
        return {"M3 12a9 9 0 0 1 9-9 9.75 9.75 0 0 1 6.74 2.74L21 8 M21 3v5h-5 M21 12a9 9 0 0 1-9 9 9.75 9.75 0 0 1-6.74-2.74"
                "L3 16 M8 16H3v5"};
    case icon_t::live:
        return {"M4.9 19.1C1 15.2 1 8.8 4.9 4.9 M7.8 16.2c-2.3-2.3-2.3-6.1 0-8.5 O12 12 2 M16.2 7.8c2.3 2.3 2.3 6.1 0 8.5 "
                "M19.1 4.9C23 8.8 23 15.1 19.1 19"};
    case icon_t::lock: return {"R3 11 18 11 2 M7 11V7a5 5 0 0 1 10 0v4"};
    case icon_t::crown:
        return {"M11.562 3.266a.5.5 0 0 1 .876 0L15.39 8.87a1 1 0 0 0 1.516.294L21.183 5.5a.5.5 0 0 1 .798.519l-2.834 "
                "10.246a1 1 0 0 1-.956.734H5.81a1 1 0 0 1-.957-.734L2.02 6.02a.5.5 0 0 1 .798-.519l4.276 3.664a1 1 0 0 0 "
                "1.516-.294z M5 21h14"};
    case icon_t::chevron_down: return {"M6 9l6 6 6-6"};
    case icon_t::chevron_right: return {"M9 18l6-6-6-6"};
    case icon_t::expand_main: return {"M7 7h10v10 M7 17L17 7"};
    case icon_t::drag: return {"O9 12 1 O9 5 1 O9 19 1 O15 12 1 O15 5 1 O15 19 1"};
    case icon_t::play_next: return {"M16 12H3 M16 18H3 M10 6H3 M21 18V8a2 2 0 0 0-2-2h-5 M16 8l-2-2 2-2"};
    case icon_t::info: return {"O12 12 10 M12 16v-4 M12 8h.01"};
    case icon_t::warning:
        return {"M21.73 18l-8-14a2 2 0 0 0-3.48 0l-8 14A2 2 0 0 0 4 21h16a2 2 0 0 0 1.73-3 M12 9v4 M12 17h.01"};
    case icon_t::repeat: return {k_repeat};
    case icon_t::repeat_one: return {"M17 2l4 4-4 4 M3 11v-1a4 4 0 0 1 4-4h14 M7 22l-4-4 4-4 M21 13v1a4 4 0 0 1-4 4H3 M11 10h1v4"};
    case icon_t::shuffle:
        return {"M18 14l4 4-4 4 M18 2l4 4-4 4 M2 18h1.973a4 4 0 0 0 3.3-1.7l5.454-8.6a4 4 0 0 1 3.3-1.7H22 "
                "M2 6h1.972a4 4 0 0 1 3.6 2.2 M22 18h-6.041a4 4 0 0 1-3.3-1.8l-.359-.45"};
    case icon_t::history: return {"M3 12a9 9 0 1 0 9-9 9.75 9.75 0 0 0-6.74 2.74L3 8 M3 3v5h5 M12 7v5l4 2"};
    case icon_t::sliders:
        return {"M21 4L14 4 M10 4L3 4 M21 12L12 12 M8 12L3 12 M21 20L16 20 M12 20L3 20 M14 2L14 6 M8 10L8 14 M16 18L16 22"};
    case icon_t::ellipsis: return {"O12 12 1 O19 12 1 O5 12 1"};
    case icon_t::log_out: return {"M9 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h4 M16 17L21 12L16 7 M21 12L9 12"};
    case icon_t::alert: return {"O12 12 10 M12 8L12 12 M12 16L12.01 16"};
    case icon_t::wide: return {"R2 6 20 12 2"}; // rectangle-horizontal
    case icon_t::layout_grid: return {"R3 3 7 7 1 R14 3 7 7 1 R14 14 7 7 1 R3 14 7 7 1"}; // layout-grid
    case icon_t::layout_focus: return {"R3 3 18 18 2 M3 9h18 M9 21V9"};                  // panels-top-left
    case icon_t::make_main:                                                               // focus
        return {"O12 12 3 M3 7V5a2 2 0 0 1 2-2h2 M17 3h2a2 2 0 0 1 2 2v2 M21 17v2a2 2 0 0 1-2 2h-2 M7 21H5a2 2 0 0 1-2-2v-2"};
    case icon_t::film: // film
        return {"R3 3 18 18 2 M7 3v18 M3 7.5h4 M3 12h18 M3 16.5h4 M17 3v18 M17 7.5h4 M17 16.5h4"};
    case icon_t::move: // move
        return {"M12 2L12 22 M2 12L22 12 M9 5L12 2L15 5 M9 19L12 22L15 19 M5 9L2 12L5 15 M19 9L22 12L19 15"};
    case icon_t::resize: return {"M11 19H5v-6 M13 5h6v6 M19 5L5 19"}; // move-diagonal
    case icon_t::detach: // external-link
        return {"M15 3h6v6 M10 14L21 3 M18 13v6a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2h6"};
    case icon_t::pin: // pin
        return {"M12 17v5 M9 10.76a2 2 0 0 1-1.11 1.79l-1.78.9A2 2 0 0 0 5 15.24V16a1 1 0 0 0 1 1h12a1 1 0 0 0 "
                "1-1v-.76a2 2 0 0 0-1.11-1.79l-1.78-.9A2 2 0 0 1 15 10.76V7a1 1 0 0 1 1-1 2 2 0 0 0 0-4H8a2 2 0 0 0 0 4 "
                "1 1 0 0 1 1 1z"};
    case icon_t::return_to_room: return {"M20 4v7a4 4 0 0 1-4 4H4 M9 10l-5 5 5 5"}; // corner-down-left
    case icon_t::eye: // eye
        return {"M2.062 12.348a1 1 0 0 1 0-.696 10.75 10.75 0 0 1 19.876 0 1 1 0 0 1 0 .696 10.75 10.75 0 0 1-19.876 0 O12 12 3"};
    case icon_t::eye_off: // eye-off
        return {"M10.733 5.076a10.744 10.744 0 0 1 11.205 6.575 1 1 0 0 1 0 .696 10.747 10.747 0 0 1-1.444 2.49 "
                "M14.084 14.158a3 3 0 0 1-4.242-4.242 M17.479 17.499a10.75 10.75 0 0 1-15.417-5.151 1 1 0 0 1 0-.696 "
                "10.75 10.75 0 0 1 4.446-5.143 M2 2l20 20"};
    case icon_t::chat: // message-square
        return {"M21 15a2 2 0 0 1-2 2H7l-4 4V5a2 2 0 0 1 2-2h14a2 2 0 0 1 2 2z"};
    case icon_t::shield: // shield
        return {"M20 13c0 5-3.5 7.5-7.66 8.95a1 1 0 0 1-.67-.01C7.5 20.5 4 18 4 13V6a1 1 0 0 1 1-1c2 0 4.5-1.2 "
                "6.24-2.72a1.17 1.17 0 0 1 1.52 0C14.51 3.81 17 5 19 5a1 1 0 0 1 1 1z"};
    case icon_t::star: // star
        return {"M11.525 2.295a.53.53 0 0 1 .95 0l2.31 4.679a2.123 2.123 0 0 0 1.595 1.16l5.166.756a.53.53 0 0 1 "
                ".294.904l-3.736 3.638a2.123 2.123 0 0 0-.611 1.878l.882 5.14a.53.53 0 0 1-.771.56l-4.618-2.428"
                "a2.122 2.122 0 0 0-1.973 0L6.396 21.01a.53.53 0 0 1-.77-.56l.881-5.139a2.122 2.122 0 0 0-.611-1.879"
                "L2.16 9.795a.53.53 0 0 1 .294-.906l5.165-.755a2.122 2.122 0 0 0 1.597-1.16z"};
    case icon_t::clock: // clock
        return {"O12 12 10 M12 6L12 12L16 14"};
    case icon_t::check: // check
        return {"M20 6L9 17L4 12"};
    case icon_t::bookmark: // bookmark
        return {"M19 21l-7-4-7 4V5a2 2 0 0 1 2-2h10a2 2 0 0 1 2 2v16z"};
    case icon_t::bookmark_plus: // bookmark-plus
        return {"M19 21l-7-4-7 4V5a2 2 0 0 1 2-2h10a2 2 0 0 1 2 2v16z M12 7v6 M15 10H9"};
    case icon_t::list_plus: // list-plus
        return {"M11 12H3 M16 6H3 M16 18H3 M18 9v6 M21 12h-6"};
    case icon_t::arrow_up: // arrow-up
        return {"M5 12l7-7 7 7 M12 19V5"};
    case icon_t::count_: break;
    }
    return {};
}

struct subpath_t {
    std::vector<ImVec2> m_pts;
    bool m_closed = false;
    float m_dot = 0.0f; // > 0 — маленькая окружность (точка): рисуется заливкой
};

struct geometry_t {
    std::vector<subpath_t> m_stroke;
    std::vector<subpath_t> m_fill;
};

// Разбор данных пути SVG (M L H V C S Q T A Z, строчные и прописные) и команд O/R.
class path_parser_t {
public:
    path_parser_t(const char* s, std::vector<subpath_t>& out) : m_s(s), m_out(out) {}

    void run() {
        char cmd = 0;
        while (true) {
            skip();
            if (*m_s == '\0') {
                break;
            }
            if (std::isalpha(static_cast<unsigned char>(*m_s))) {
                cmd = *m_s++;
            } else if (cmd == 0) {
                break;
            }
            if (!step(cmd)) {
                break;
            }
            // После M/m следующие пары координат — неявные L/l.
            if (cmd == 'M') {
                cmd = 'L';
            } else if (cmd == 'm') {
                cmd = 'l';
            }
        }
        for (auto& sp : m_out) {
            if (sp.m_closed && sp.m_pts.size() > 2 && near(sp.m_pts.front(), sp.m_pts.back())) {
                sp.m_pts.pop_back();
            }
        }
        std::erase_if(m_out, [](const subpath_t& sp) { return sp.m_pts.empty(); });
    }

private:
    static bool near(ImVec2 a, ImVec2 b) { return std::abs(a.x - b.x) < 1e-3f && std::abs(a.y - b.y) < 1e-3f; }

    void skip() {
        while (*m_s == ' ' || *m_s == ',' || *m_s == '\n' || *m_s == '\t') {
            ++m_s;
        }
    }

    // Число SVG без зависимости от локали: «.705.705» — два числа, «-1.2-.4» — тоже два.
    bool number(float& out) {
        skip();
        const char* p = m_s;
        float sign = 1.0f;
        if (*p == '-' || *p == '+') {
            sign = *p == '-' ? -1.0f : 1.0f;
            ++p;
        }
        double value = 0.0;
        bool digits = false;
        while (*p >= '0' && *p <= '9') {
            value = value * 10.0 + (*p - '0');
            ++p;
            digits = true;
        }
        if (*p == '.') {
            ++p;
            double scale = 0.1;
            while (*p >= '0' && *p <= '9') {
                value += (*p - '0') * scale;
                scale *= 0.1;
                ++p;
                digits = true;
            }
        }
        if (!digits) {
            return false;
        }
        if (*p == 'e' || *p == 'E') {
            ++p;
            int exp_sign = 1;
            if (*p == '-' || *p == '+') {
                exp_sign = *p == '-' ? -1 : 1;
                ++p;
            }
            int exp = 0;
            while (*p >= '0' && *p <= '9') {
                exp = exp * 10 + (*p - '0');
                ++p;
            }
            value *= std::pow(10.0, exp_sign * exp);
        }
        m_s = p;
        out = sign * static_cast<float>(value);
        return true;
    }

    bool flag(bool& out) {
        skip();
        if (*m_s != '0' && *m_s != '1') {
            return false;
        }
        out = *m_s++ == '1';
        return true;
    }

    bool point(ImVec2& out, bool relative) {
        float x = 0;
        float y = 0;
        if (!number(x) || !number(y)) {
            return false;
        }
        out = relative ? ImVec2(m_cur.x + x, m_cur.y + y) : ImVec2(x, y);
        return true;
    }

    void move_to(ImVec2 p) {
        m_out.push_back({});
        m_out.back().m_pts.push_back(p);
        m_cur = m_start = p;
    }

    void line_to(ImVec2 p) {
        if (m_out.empty()) {
            move_to(m_cur);
        }
        m_out.back().m_pts.push_back(p);
        m_cur = p;
    }

    void cubic(ImVec2 c1, ImVec2 c2, ImVec2 p) {
        const ImVec2 p0 = m_cur;
        constexpr int k_steps = 12;
        for (int i = 1; i <= k_steps; ++i) {
            const float t = static_cast<float>(i) / k_steps;
            const float u = 1.0f - t;
            const float a = u * u * u;
            const float b = 3 * u * u * t;
            const float c = 3 * u * t * t;
            const float d = t * t * t;
            line_to(ImVec2(a * p0.x + b * c1.x + c * c2.x + d * p.x, a * p0.y + b * c1.y + c * c2.y + d * p.y));
        }
        m_ctrl = c2;
    }

    void quad(ImVec2 c, ImVec2 p) {
        const ImVec2 p0 = m_cur;
        constexpr int k_steps = 10;
        for (int i = 1; i <= k_steps; ++i) {
            const float t = static_cast<float>(i) / k_steps;
            const float u = 1.0f - t;
            line_to(ImVec2(u * u * p0.x + 2 * u * t * c.x + t * t * p.x, u * u * p0.y + 2 * u * t * c.y + t * t * p.y));
        }
        m_ctrl = c;
    }

    // Дуга в параметризации конечных точек (SVG 1.1, приложение F.6.5).
    void arc(float rx, float ry, float rotation_deg, bool large, bool sweep, ImVec2 p) {
        const ImVec2 p1 = m_cur;
        rx = std::abs(rx);
        ry = std::abs(ry);
        if (rx < 1e-6f || ry < 1e-6f || near(p1, p)) {
            line_to(p);
            return;
        }
        const float phi = rotation_deg * k_pi / 180.0f;
        const float cs = std::cos(phi);
        const float sn = std::sin(phi);
        const float dx = (p1.x - p.x) * 0.5f;
        const float dy = (p1.y - p.y) * 0.5f;
        const float x1 = cs * dx + sn * dy;
        const float y1 = -sn * dx + cs * dy;
        const float lambda = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
        if (lambda > 1.0f) {
            rx *= std::sqrt(lambda);
            ry *= std::sqrt(lambda);
        }
        const float num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
        const float den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
        const float coef = (large == sweep ? -1.0f : 1.0f) * std::sqrt(std::max(0.0f, num / std::max(den, 1e-9f)));
        const float cxp = coef * rx * y1 / ry;
        const float cyp = -coef * ry * x1 / rx;
        const float cx = cs * cxp - sn * cyp + (p1.x + p.x) * 0.5f;
        const float cy = sn * cxp + cs * cyp + (p1.y + p.y) * 0.5f;
        const auto angle = [](float ux, float uy, float vx, float vy) { return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy); };
        const float theta = angle(1.0f, 0.0f, (x1 - cxp) / rx, (y1 - cyp) / ry);
        float delta = angle((x1 - cxp) / rx, (y1 - cyp) / ry, (-x1 - cxp) / rx, (-y1 - cyp) / ry);
        if (!sweep && delta > 0) {
            delta -= 2 * k_pi;
        } else if (sweep && delta < 0) {
            delta += 2 * k_pi;
        }
        const int steps = std::max(3, static_cast<int>(std::ceil(std::abs(delta) / (k_pi / 16.0f))));
        for (int i = 1; i <= steps; ++i) {
            const float t = theta + delta * static_cast<float>(i) / static_cast<float>(steps);
            const float ex = rx * std::cos(t);
            const float ey = ry * std::sin(t);
            line_to(i == steps ? p : ImVec2(cx + cs * ex - sn * ey, cy + sn * ex + cs * ey));
        }
    }

    void close() {
        if (!m_out.empty()) {
            m_out.back().m_closed = true;
        }
        m_cur = m_start;
    }

    bool step(char cmd) {
        const bool rel = std::islower(static_cast<unsigned char>(cmd)) != 0;
        const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));
        ImVec2 p;
        ImVec2 c1;
        ImVec2 c2;
        float v = 0;
        switch (up) {
        case 'M':
            if (!point(p, rel)) {
                return false;
            }
            move_to(p);
            break;
        case 'L':
            if (!point(p, rel)) {
                return false;
            }
            line_to(p);
            break;
        case 'H':
            if (!number(v)) {
                return false;
            }
            line_to(ImVec2(rel ? m_cur.x + v : v, m_cur.y));
            break;
        case 'V':
            if (!number(v)) {
                return false;
            }
            line_to(ImVec2(m_cur.x, rel ? m_cur.y + v : v));
            break;
        case 'C':
            if (!point(c1, rel) || !point(c2, rel) || !point(p, rel)) {
                return false;
            }
            cubic(c1, c2, p);
            m_last = 'C';
            return true;
        case 'S':
            c1 = m_last == 'C' ? ImVec2(2 * m_cur.x - m_ctrl.x, 2 * m_cur.y - m_ctrl.y) : m_cur;
            if (!point(c2, rel) || !point(p, rel)) {
                return false;
            }
            cubic(c1, c2, p);
            m_last = 'C';
            return true;
        case 'Q':
            if (!point(c1, rel) || !point(p, rel)) {
                return false;
            }
            quad(c1, p);
            m_last = 'Q';
            return true;
        case 'T':
            c1 = m_last == 'Q' ? ImVec2(2 * m_cur.x - m_ctrl.x, 2 * m_cur.y - m_ctrl.y) : m_cur;
            if (!point(p, rel)) {
                return false;
            }
            quad(c1, p);
            m_last = 'Q';
            return true;
        case 'A': {
            float rx = 0;
            float ry = 0;
            float rot = 0;
            bool large = false;
            bool sweep = false;
            if (!number(rx) || !number(ry) || !number(rot) || !flag(large) || !flag(sweep) || !point(p, rel)) {
                return false;
            }
            arc(rx, ry, rot, large, sweep, p);
            break;
        }
        case 'Z':
            close();
            break;
        case 'O': {
            float cx = 0;
            float cy = 0;
            float r = 0;
            if (!number(cx) || !number(cy) || !number(r)) {
                return false;
            }
            m_out.push_back({});
            auto& sp = m_out.back();
            if (r <= 1.5f) {
                sp.m_pts.push_back(ImVec2(cx, cy));
                sp.m_dot = r;
            } else {
                constexpr int k_steps = 40;
                for (int i = 0; i < k_steps; ++i) {
                    const float a = 2 * k_pi * static_cast<float>(i) / k_steps;
                    sp.m_pts.push_back(ImVec2(cx + r * std::cos(a), cy + r * std::sin(a)));
                }
                sp.m_closed = true;
            }
            m_cur = m_start = ImVec2(cx, cy);
            break;
        }
        case 'R': {
            float x = 0;
            float y = 0;
            float w = 0;
            float h = 0;
            float r = 0;
            if (!number(x) || !number(y) || !number(w) || !number(h) || !number(r)) {
                return false;
            }
            r = std::min({r, w * 0.5f, h * 0.5f});
            m_out.push_back({});
            auto& sp = m_out.back();
            const auto corner = [&](float cx, float cy, float a0) {
                constexpr int k_steps = 6;
                for (int i = 0; i <= k_steps; ++i) {
                    const float a = a0 + (k_pi * 0.5f) * static_cast<float>(i) / k_steps;
                    sp.m_pts.push_back(ImVec2(cx + r * std::cos(a), cy + r * std::sin(a)));
                }
            };
            corner(x + w - r, y + r, -k_pi * 0.5f);
            corner(x + w - r, y + h - r, 0.0f);
            corner(x + r, y + h - r, k_pi * 0.5f);
            corner(x + r, y + r, k_pi);
            sp.m_closed = true;
            m_cur = m_start = ImVec2(x, y);
            break;
        }
        default: return false;
        }
        m_last = up;
        return true;
    }

    const char* m_s;
    std::vector<subpath_t>& m_out;
    ImVec2 m_cur{0, 0};
    ImVec2 m_start{0, 0};
    ImVec2 m_ctrl{0, 0};
    char m_last = 0;
};

const geometry_t& icon_geometry(icon_t icon) {
    static std::array<std::optional<geometry_t>, static_cast<size_t>(icon_t::count_)> cache;
    auto& slot = cache[static_cast<size_t>(icon)];
    if (!slot) {
        slot.emplace();
        const icon_source_t src = icon_source(icon);
        if (src.m_stroke) {
            path_parser_t(src.m_stroke, slot->m_stroke).run();
        }
        if (src.m_fill) {
            path_parser_t(src.m_fill, slot->m_fill).run();
        }
        // Динамик общий у «звук» и «без звука».
        if (icon == icon_t::volume || icon == icon_t::mute) {
            path_parser_t(k_speaker, slot->m_stroke).run();
        }
    }
    return *slot;
}

// Обводка с круглыми концами и стыками (как stroke-linecap/linejoin: round у Lucide). Гладкие
// участки идут одной ломаной, на острых углах и концах ставятся круги диаметром в штрих.
void stroke_subpath(ImDrawList* dl, const subpath_t& sp, ImVec2 m, float k, float t, ImU32 col) {
    const auto map = [&](ImVec2 p) { return ImVec2(m.x + p.x * k, m.y + p.y * k); };
    if (sp.m_dot > 0) {
        dl->AddCircleFilled(map(sp.m_pts.front()), sp.m_dot * k + t * 0.5f, col);
        return;
    }
    const size_t n = sp.m_pts.size();
    if (n == 1 || (n == 2 && std::abs(sp.m_pts[0].x - sp.m_pts[1].x) + std::abs(sp.m_pts[0].y - sp.m_pts[1].y) < 0.05f)) {
        dl->AddCircleFilled(map(sp.m_pts.front()), t * 0.5f, col); // «h.01» у Lucide — точка
        return;
    }
    constexpr float k_sharp_cos = 0.9f; // поворот больше ~25° — острый угол
    const auto sharp = [&](size_t i) {
        const ImVec2 a = sp.m_pts[(i + n - 1) % n];
        const ImVec2 b = sp.m_pts[i];
        const ImVec2 c = sp.m_pts[(i + 1) % n];
        const ImVec2 u(b.x - a.x, b.y - a.y);
        const ImVec2 v(c.x - b.x, c.y - b.y);
        const float lu = std::sqrt(u.x * u.x + u.y * u.y);
        const float lv = std::sqrt(v.x * v.x + v.y * v.y);
        if (lu < 1e-5f || lv < 1e-5f) {
            return false;
        }
        return (u.x * v.x + u.y * v.y) / (lu * lv) < k_sharp_cos;
    };
    std::vector<ImVec2> run;
    run.reserve(n + 1);
    const auto flush = [&] {
        if (run.size() >= 2) {
            dl->AddPolyline(run.data(), static_cast<int>(run.size()), col, t);
        }
    };
    if (sp.m_closed) {
        size_t first = n;
        for (size_t i = 0; i < n; ++i) {
            if (sharp(i)) {
                first = i;
                break;
            }
        }
        if (first == n) {
            std::vector<ImVec2> pts;
            pts.reserve(n);
            for (const auto& p : sp.m_pts) {
                pts.push_back(map(p));
            }
            dl->AddPolyline(pts.data(), static_cast<int>(pts.size()), col, t, ImDrawFlags_Closed);
            return;
        }
        for (size_t j = 0; j <= n; ++j) {
            const size_t i = (first + j) % n;
            run.push_back(map(sp.m_pts[i]));
            if (j > 0 && (j == n || sharp(i))) {
                flush();
                dl->AddCircleFilled(run.back(), t * 0.5f, col);
                run.clear();
                run.push_back(map(sp.m_pts[i]));
            }
        }
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        run.push_back(map(sp.m_pts[i]));
        const bool end = i == 0 || i + 1 == n;
        if (end || sharp(i)) {
            dl->AddCircleFilled(run.back(), t * 0.5f, col);
            if (i > 0) {
                flush();
                run.clear();
                run.push_back(map(sp.m_pts[i]));
            }
        }
    }
}

bool item_disabled() {
    return (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
}

ImVec2 snap(ImVec2 p) {
    return ImVec2(std::floor(p.x + 0.5f), std::floor(p.y + 0.5f));
}

// Ширина строки, в которой цифры занимают ячейки одной ширины (табличные цифры).
float digit_cell() {
    float w = 0;
    for (char c = '0'; c <= '9'; ++c) {
        const char s[2] = {c, '\0'};
        w = std::max(w, ImGui::CalcTextSize(s).x);
    }
    return w;
}

float tabular_width(std::string_view text, float cell) {
    float w = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] >= '0' && text[i] <= '9') {
            w += cell;
        } else {
            w += ImGui::CalcTextSize(text.data() + i, text.data() + i + 1).x;
        }
    }
    return w;
}

void tabular_draw(ImDrawList* dl, ImVec2 pos, ImU32 col, std::string_view text, float cell) {
    for (size_t i = 0; i < text.size(); ++i) {
        const char* b = text.data() + i;
        const float w = ImGui::CalcTextSize(b, b + 1).x;
        if (text[i] >= '0' && text[i] <= '9') {
            dl->AddText(ImVec2(pos.x + (cell - w) * 0.5f, pos.y), col, b, b + 1);
            pos.x += cell;
        } else {
            dl->AddText(pos, col, b, b + 1);
            pos.x += w;
        }
    }
}

} // namespace

void draw_icon(ImDrawList* dl, icon_t icon, ImVec2 m, float s, ImU32 col) {
    const geometry_t& g = icon_geometry(icon);
    const float k = s / tok::icon_grid;
    const float t = std::max(1.0f, tok::icon_stroke * k);
    for (const auto& sp : g.m_fill) {
        std::vector<ImVec2> pts;
        pts.reserve(sp.m_pts.size());
        for (const auto& p : sp.m_pts) {
            pts.push_back(ImVec2(m.x + p.x * k, m.y + p.y * k));
        }
        dl->AddConvexPolyFilled(pts.data(), static_cast<int>(pts.size()), col);
    }
    for (const auto& sp : g.m_stroke) {
        stroke_subpath(dl, sp, m, k, t, col);
    }
    if (icon == icon_t::back10 || icon == icon_t::forward10) {
        // «10» внутри дуги: полужирный, центр (12, 12.5) — как в макете.
        const char* label = "10";
        ImFont* font = fonts().m_semibold ? fonts().m_semibold : ImGui::GetFont();
        const float fs = tok::icon_digits * k;
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label);
        dl->AddText(font, fs, ImVec2(m.x + 12.0f * k - ts.x * 0.5f, m.y + 12.5f * k - ts.y * 0.5f), col, label);
    }
}

void focus_ring(ImVec2 min, ImVec2 max, float rounding, bool on_overlay) {
    const ImGuiContext& g = *GImGui;
    if (!g.NavCursorVisible || g.NavId == 0 || g.NavId != g.LastItemData.ID) {
        return;
    }
    const float w = scaled(tok::focus_ring);
    const ImU32 c = color(on_overlay ? palette().m_on_video : palette().m_text);
    ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x + w * 0.5f, min.y + w * 0.5f), ImVec2(max.x - w * 0.5f, max.y - w * 0.5f), c,
                                        rounding, w);
}

bool icon_button(const char* id, icon_t icon, const icon_button_options_t& o) {
    const float size = scaled(o.m_size);
    const ImVec2 pos = snap(ImGui::GetCursorScreenPos());
    const bool disabled = o.m_disabled || item_disabled();
    ImGui::BeginDisabled(o.m_disabled);
    // EnableNav: без него InvisibleButton недоступна с клавиатуры (Tab), а кольцо фокуса не появится.
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(size, size), ImGuiButtonFlags_EnableNav);
    const bool hovered_any = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    const bool hovered = hovered_any && !disabled;
    const bool held = ImGui::IsItemActive() && !disabled;
    ImGui::EndDisabled();
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 max(pos.x + size, pos.y + size);
    const ImVec2 center(pos.x + size * 0.5f, pos.y + size * 0.5f);
    const float rounding = o.m_filled ? size * 0.5f : scaled(tok::radius_md);
    // Цвета непрозрачные: штрихи иконки перекрываются, полупрозрачность дала бы пятна на стыках.
    const ImVec4 base = o.m_on_overlay ? p.m_video_bg : p.m_panel;
    if (o.m_filled) {
        ImVec4 bg = held ? mix(p.m_accent, p.m_accent_text, 0.12f) : hovered ? p.m_accent_hover : p.m_accent;
        if (disabled) {
            bg = mix(p.m_accent, base, 0.55f);
        }
        dl->AddCircleFilled(center, size * 0.5f, color(bg), 32);
    } else if (held || hovered || (o.m_active && !disabled)) {
        ImVec4 bg;
        if (o.m_on_overlay) {
            bg = p.m_on_video;
            bg.w = held ? 0.28f : hovered ? 0.18f : 0.12f;
        } else if (held) {
            bg = p.m_border;
        } else if (hovered) {
            bg = p.m_elevated;
        } else {
            bg = ImVec4(p.m_accent.x, p.m_accent.y, p.m_accent.z, 0.16f);
        }
        dl->AddRectFilled(pos, max, color(bg), rounding);
    }
    ImVec4 fg = o.m_filled ? p.m_accent_text : (o.m_on_overlay ? p.m_on_video : p.m_text);
    if (o.m_active && !o.m_filled) {
        fg = o.m_on_overlay ? p.m_on_video : p.m_accent;
    }
    if (disabled) {
        fg = mix(fg, o.m_filled ? mix(p.m_accent, base, 0.55f) : base, 0.6f);
    }
    const float glyph = scaled(o.m_icon);
    draw_icon(dl, icon, snap(ImVec2(center.x - glyph * 0.5f, center.y - glyph * 0.5f)), glyph, color(fg));
    focus_ring(pos, max, rounding, o.m_on_overlay);
    if (hovered_any) {
        const char* tip = disabled && o.m_disabled_tooltip ? o.m_disabled_tooltip : o.m_tooltip;
        if (tip) {
            ImGui::SetTooltip("%s", tip);
        }
    }
    return pressed && !disabled;
}

namespace {

struct icon_text_metrics_t {
    float m_pad = 0;
    float m_gap = 0;
    float m_glyph = 0;
    float m_dot = 0;
};

icon_text_metrics_t icon_text_metrics() {
    return {scaled(tok::space_md), scaled(tok::space_sm), scaled(tok::icon_sm), scaled(tok::dot_r) * 2};
}

} // namespace

float icon_text_button_width(std::string_view label, const icon_text_button_options_t& o) {
    const auto m = icon_text_metrics();
    if (label.empty() && !o.m_dot && !o.m_chevron) {
        return scaled(tok::control_h);
    }
    float w = m.m_pad * 2;
    int parts = 0;
    const auto add = [&](float part) {
        w += part + (parts++ > 0 ? m.m_gap : 0.0f);
    };
    if (o.m_icon) {
        add(m.m_glyph);
    }
    if (o.m_dot) {
        add(m.m_dot);
    }
    if (!label.empty()) {
        add(ImGui::CalcTextSize(label.data(), label.data() + label.size()).x);
    }
    if (o.m_chevron) {
        add(m.m_glyph);
    }
    return std::ceil(w);
}

bool icon_text_button(const char* id, std::string_view label, const icon_text_button_options_t& o) {
    const auto m = icon_text_metrics();
    const float h = scaled(tok::control_h);
    const float w = icon_text_button_width(label, o);
    const ImVec2 pos = snap(ImGui::GetCursorScreenPos());
    const bool disabled = o.m_disabled || item_disabled();
    ImGui::BeginDisabled(o.m_disabled);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    const bool hovered_any = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    const bool hovered = hovered_any && !disabled;
    const bool held = ImGui::IsItemActive() && !disabled;
    ImGui::EndDisabled();
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 max(pos.x + w, pos.y + h);
    const float rounding = scaled(tok::radius_md);
    ImVec4 fg = p.m_text;
    ImVec4 icon_fg = p.m_text;
    std::optional<ImVec4> bg;
    if (o.m_primary) {
        bg = held ? mix(p.m_accent, p.m_accent_text, 0.12f) : hovered ? p.m_accent_hover : p.m_accent;
        fg = icon_fg = p.m_accent_text;
        if (disabled) {
            bg = mix(p.m_accent, p.m_panel, 0.55f);
            fg = icon_fg = mix(p.m_accent_text, *bg, 0.5f);
        }
    } else if (o.m_live) {
        // Свой эфир идёт: подложка с оттенком «ошибки» — тот же цвет, что у точки эфира.
        bg = mix(p.m_panel, p.m_danger, held ? 0.34f : hovered ? 0.26f : 0.18f);
    } else if (o.m_secondary) {
        bg = held ? p.m_border : hovered ? mix(p.m_elevated, p.m_border, 0.7f) : p.m_elevated;
    } else if (held) {
        bg = p.m_border;
    } else if (hovered) {
        bg = p.m_elevated;
    } else if (o.m_active && !disabled) {
        bg = ImVec4(p.m_accent.x, p.m_accent.y, p.m_accent.z, 0.16f);
    }
    if (o.m_active && !o.m_primary && !disabled) {
        icon_fg = p.m_accent;
    }
    if (disabled && !o.m_primary) {
        fg = icon_fg = p.m_text_dim;
    }
    if (bg) {
        dl->AddRectFilled(pos, max, color(*bg), rounding);
    }
    float x = pos.x + (label.empty() && !o.m_dot && !o.m_chevron ? (w - m.m_glyph) * 0.5f : m.m_pad);
    const float cy = pos.y + h * 0.5f;
    if (o.m_icon) {
        draw_icon(dl, *o.m_icon, snap(ImVec2(x, cy - m.m_glyph * 0.5f)), m.m_glyph, color(icon_fg));
        x += m.m_glyph + m.m_gap;
    }
    if (o.m_dot) {
        dl->AddCircleFilled(ImVec2(x + m.m_dot * 0.5f, cy), m.m_dot * 0.5f, color(p.m_danger), 12);
        x += m.m_dot + m.m_gap;
    }
    if (!label.empty()) {
        const ImVec2 ts = ImGui::CalcTextSize(label.data(), label.data() + label.size());
        dl->AddText(snap(ImVec2(x, cy - ts.y * 0.5f)), color(fg), label.data(), label.data() + label.size());
        x += ts.x + m.m_gap;
    }
    if (o.m_chevron) {
        draw_icon(dl, icon_t::chevron_down, snap(ImVec2(x, cy - m.m_glyph * 0.5f)), m.m_glyph, color(fg));
    }
    focus_ring(pos, max, rounding);
    if (hovered_any) {
        const char* tip = disabled && o.m_disabled_tooltip ? o.m_disabled_tooltip : o.m_tooltip;
        if (tip) {
            ImGui::SetTooltip("%s", tip);
        }
    }
    return pressed && !disabled;
}

bool item_keyboard_focused() {
    const ImGuiContext& g = *GImGui;
    return g.NavCursorVisible && g.NavId != 0 && g.NavId == g.LastItemData.ID;
}

bool menu_button(const char* id, const char* tooltip, const icon_button_options_t& options) {
    icon_button_options_t o = options;
    o.m_tooltip = tooltip;
    if (icon_button(id, icon_t::ellipsis, o)) {
        ImGui::OpenPopup(id);
        // Меню — под кнопкой, по её правому краю.
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + scaled(tok::space_xs)),
                                ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
    }
    if (ImGui::IsPopupOpen(id)) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(scaled(tok::menu_w), 0), ImVec2(FLT_MAX, FLT_MAX));
    }
    return ImGui::BeginPopup(id);
}

std::optional<double> seek_bar(const char* id, seek_bar_state_t& state, double position, double duration,
                               double buffered_until, bool enabled, bool on_overlay, const seek_marks_t& marks) {
    const float h = scaled(tok::seek_h);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    ImGui::InvisibleButton(id, ImVec2(width, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float track_h = (hovered || state.m_dragging) && enabled ? scaled(tok::seek_track_active) : scaled(tok::seek_track);
    const float cy = pos.y + h * 0.5f;
    const float y0 = cy - track_h * 0.5f;
    const float y1 = cy + track_h * 0.5f;
    const ImU32 track_col = on_overlay ? color(p.m_on_video, 0.3f) : color(p.m_border);
    const ImU32 buffer_col = on_overlay ? color(p.m_on_video, 0.55f) : color(mix(p.m_border, p.m_text_dim, 0.45f));
    const auto frac = [&](double v) { return duration > 0 ? static_cast<float>(std::clamp(v / duration, 0.0, 1.0)) : 0.0f; };

    // Отрезки между главами: разрывы — пустое место, а не закраска цветом фона.
    std::vector<std::pair<float, float>> spans;
    {
        float start = pos.x;
        const float half_gap = scaled(tok::seek_chapter_gap) * 0.5f;
        for (size_t i = 1; i < marks.m_chapters.size() && duration > 0; ++i) {
            const float cx = pos.x + width * frac(marks.m_chapters[i].m_start);
            if (cx - half_gap > start) {
                spans.emplace_back(start, cx - half_gap);
            }
            start = cx + half_gap;
        }
        spans.emplace_back(start, pos.x + width);
    }
    const auto bar = [&](float x0, float x1, ImU32 col, bool round) {
        for (const auto& [a, b] : spans) {
            const float lo = std::max(x0, a);
            const float hi = std::min(x1, b);
            if (hi > lo) {
                dl->AddRectFilled(ImVec2(lo, y0), ImVec2(hi, y1), col, round ? track_h * 0.5f : 0.0f);
            }
        }
    };
    bar(pos.x, pos.x + width, track_col, true);
    std::optional<double> result;
    if (duration > 0) {
        const double mouse_value = std::clamp((ImGui::GetIO().MousePos.x - pos.x) / width, 0.0f, 1.0f) * duration;
        if (enabled && active) {
            state.m_dragging = true;
            state.m_drag_value = mouse_value;
        }
        if (state.m_dragging && !active) {
            state.m_dragging = false;
            result = state.m_drag_value;
        }
        const double shown = state.m_dragging ? state.m_drag_value : position;
        if (buffered_until > position) {
            bar(pos.x, pos.x + width * frac(buffered_until), buffer_col, true);
        }
        for (const auto& segment : marks.m_segments) {
            bar(pos.x + width * frac(segment.m_start), pos.x + width * frac(segment.m_end), color(p.m_success), false);
        }
        const float x = pos.x + width * frac(shown);
        bar(pos.x, x, color(p.m_accent), true);
        if ((hovered || state.m_dragging) && (enabled || !marks.m_chapters.empty())) {
            const double at_value = state.m_dragging ? state.m_drag_value : mouse_value;
            if (enabled) {
                dl->AddCircleFilled(ImVec2(x, cy), scaled(tok::seek_knob), color(on_overlay ? p.m_on_video : p.m_accent), 20);
            }
            std::string label = marks.m_behind_end ? "−" + str::format_duration(std::max(0.0, duration - at_value))
                                                   : str::format_duration(at_value);
            for (auto it = marks.m_chapters.rbegin(); it != marks.m_chapters.rend(); ++it) {
                if (at_value >= it->m_start && (it->m_end <= it->m_start || at_value <= it->m_end)) {
                    label += " · " + it->m_title;
                    break;
                }
            }
            ImGui::SetTooltip("%s", label.c_str());
        }
    }
    return result;
}

std::optional<skip_chapter_t> active_skip_chapter(std::span<const media::chapter_t> chapters, double position) {
    for (const auto& ch : chapters) {
        if (ch.m_end <= ch.m_start + 3.0 || position < ch.m_start || position + 1.0 >= ch.m_end) {
            continue;
        }
        const std::string t = str::to_lower_utf8(str::trim(ch.m_title));
        const bool is_op = t == "опенинг" || t == "заставка" || t == "opening" || t == "op" || t == "intro" ||
                           t.starts_with("опенинг ") || t.starts_with("opening ") || t.starts_with("op ");
        if (is_op) {
            return skip_chapter_t{"Пропустить опенинг", "Пропустить OP", ch.m_end};
        }
        const bool is_ed = t == "эндинг" || t == "титры" || t == "ending" || t == "ed" || t == "outro" ||
                           t.starts_with("эндинг ") || t.starts_with("ending ") || t.starts_with("ed ");
        if (is_ed) {
            return skip_chapter_t{"Пропустить эндинг", "Пропустить ED", ch.m_end};
        }
    }
    return std::nullopt;
}

bool skip_chapter_overlay_button(const char* id, const char* label, ImVec2 max_corner, float max_width, bool compact,
                                 bool enabled, const char* tooltip, bool* out_hovered) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float btn_h = scaled(compact ? tok::pip_button : tok::control_primary);
    const float pad_x = scaled(compact ? tok::space_md : tok::space_lg);
    const float ic = scaled(tok::icon_sm);
    const float gap = scaled(tok::space_sm);

    push_role(text_role_t::body_strong);
    const float tw = ImGui::CalcTextSize(label).x;
    const float text_h = ImGui::GetTextLineHeight();
    const float btn_w = std::max(btn_h, std::min(max_width, std::ceil(pad_x * 2 + tw + gap + ic)));
    const ImVec2 bmin(std::floor(max_corner.x - btn_w), std::floor(max_corner.y - btn_h));
    const ImVec2 bmax(bmin.x + btn_w, bmin.y + btn_h);

    ImGui::SetCursorScreenPos(bmin);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(btn_w, btn_h));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    if (out_hovered) {
        *out_hovered = hovered || active;
    }
    if (hovered) {
        ImGui::SetMouseCursor(enabled ? ImGuiMouseCursor_Hand : ImGuiMouseCursor_Arrow);
        if (tooltip && *tooltip) {
            ImGui::SetTooltip("%s", tooltip);
        }
    }

    const float rounding = scaled(tok::radius_md);
    dl->AddRectFilled(bmin, bmax, color(p.m_overlay, hovered && enabled ? 0.94f : 0.84f), rounding);
    dl->AddRect(bmin, bmax, color(hovered && enabled ? p.m_accent : p.m_on_video, hovered && enabled ? 0.95f : 0.42f),
                rounding, scaled(hovered && enabled ? tok::marker : tok::line));

    const float text_max_x = std::max(bmin.x + pad_x + 1.0f, bmax.x - pad_x - ic - gap);
    const float ty = std::floor(bmin.y + (btn_h - text_h) * 0.5f);
    ImGui::PushStyleColor(ImGuiCol_Text, color(p.m_on_video, enabled ? 1.0f : 0.55f));
    ImGui::RenderTextEllipsis(dl, ImVec2(bmin.x + pad_x, ty), ImVec2(text_max_x, ty + text_h), text_max_x, label, nullptr,
                              nullptr);
    ImGui::PopStyleColor();
    ImGui::PopFont();

    draw_icon(dl, icon_t::next, ImVec2(bmax.x - pad_x - ic, std::floor(bmin.y + (btn_h - ic) * 0.5f)), ic,
              color(hovered && enabled ? p.m_accent : p.m_on_video, enabled ? 1.0f : 0.55f));
    focus_ring(bmin, bmax, rounding, true);
    return pressed && enabled;
}

volume_control_result_t volume_control(const char* id, double volume, const volume_control_options_t& o) {
    volume_control_result_t result;
    ImGui::PushID(id);
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID expand_id = ImGui::GetID("##expand");
    float expand = storage->GetFloat(expand_id, 0.0f);

    const bool silent = o.m_muted || volume <= 0;
    ImGui::BeginGroup();
    icon_button_options_t button{.m_size = o.m_button_size, .m_tooltip = o.m_tooltip, .m_on_overlay = o.m_on_overlay};
    if (icon_button("##mute", silent ? icon_t::mute : icon_t::volume, button)) {
        result.m_toggle_mute = true;
    }
    const float h = scaled(o.m_button_size);
    const float full_w = scaled(o.m_slider_width);
    // Плавное выдвижение: ширина элемента растёт, а сам ползунок проявляется слева направо.
    const float shown_w = std::round(full_w * expand);
    bool slider_active = false;
    if (shown_w >= 1.0f) {
        ImGui::SameLine(0, 0);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##slider", ImVec2(shown_w, h));
        const bool hovered = ImGui::IsItemHovered();
        slider_active = ImGui::IsItemActive();
        // Кружок не должен вылезать за область элемента: дорожка короче на радиус с каждой стороны.
        const float pad = scaled(tok::volume_knob_active);
        const float x0 = pos.x + pad;
        const float track_w = std::max(full_w - pad * 2, 1.0f);
        if (slider_active) {
            const float t = std::clamp((ImGui::GetIO().MousePos.x - x0) / track_w, 0.0f, 1.0f);
            const double value = std::round(t * o.m_max);
            if (value != volume) {
                result.m_volume = value;
            }
        }
        const double shown_value = result.m_volume.value_or(volume);
        const palette_t& p = palette();
        const ImVec4 fg = o.m_on_overlay ? p.m_on_video : p.m_text;
        const ImVec4 track = o.m_on_overlay ? ImVec4(p.m_on_video.x, p.m_on_video.y, p.m_on_video.z, 0.3f) : p.m_border;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(pos, ImVec2(pos.x + shown_w, pos.y + h), true);
        const float track_h = scaled(tok::volume_track);
        const float cy = pos.y + h * 0.5f;
        const float frac = o.m_muted ? 0.0f : static_cast<float>(std::clamp(shown_value / o.m_max, 0.0, 1.0));
        const float x = x0 + track_w * frac;
        dl->AddRectFilled(ImVec2(x0, cy - track_h * 0.5f), ImVec2(x0 + track_w, cy + track_h * 0.5f), color(track), track_h);
        dl->AddRectFilled(ImVec2(x0, cy - track_h * 0.5f), ImVec2(x, cy + track_h * 0.5f), color(fg), track_h);
        dl->AddCircleFilled(ImVec2(x, cy), scaled(hovered || slider_active ? tok::volume_knob_active : tok::volume_knob),
                            color(fg), 20);
        dl->PopClipRect();
        if (hovered || slider_active) {
            ImGui::SetTooltip("%s", o.m_muted ? "Без звука" : std::format("{:.0f}%", shown_value).c_str());
        }
    }
    ImGui::EndGroup();

    const bool group_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                               ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    if (group_hovered && !slider_active && ImGui::GetIO().MouseWheel != 0.0f) {
        const double step = ImGui::GetIO().MouseWheel > 0 ? o.m_wheel_step : -o.m_wheel_step;
        result.m_volume = std::clamp(volume + step, 0.0, o.m_max);
    }
    const float target = group_hovered || slider_active ? 1.0f : 0.0f;
    const float step = ImGui::GetIO().DeltaTime / tok::volume_expand_seconds;
    expand = target > expand ? std::min(target, expand + step) : std::max(target, expand - step);
    storage->SetFloat(expand_id, expand);
    ImGui::PopID();
    return result;
}

void time_readout(double position, double duration, ImU32 col, float height) {
    const std::string dur = duration > 0 ? str::format_duration(duration) : std::string("--:--");
    const std::string pos = str::format_duration(std::max(0.0, position));
    const float cell = digit_cell();
    const char* sep = " / ";
    // Ячейка позиции — по формату длительности: позиция не длиннее её.
    const float pos_w = std::max(tabular_width(dur, cell), tabular_width(pos, cell));
    const float sep_w = ImGui::CalcTextSize(sep).x;
    const float total = pos_w + sep_w + tabular_width(dur, cell);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(total, height));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float y = at.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
    tabular_draw(dl, ImVec2(at.x + pos_w - tabular_width(pos, cell), y), col, pos, cell);
    dl->AddText(ImVec2(at.x + pos_w, y), col, sep);
    tabular_draw(dl, ImVec2(at.x + pos_w + sep_w, y), col, dur, cell);
}

namespace {

void draw_toggle_pill(ImVec2 pos, bool on, bool hovered) {
    const palette_t& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float w = scaled(tok::toggle_w);
    const float h = scaled(tok::toggle_h);
    const ImVec4 off = hovered ? mix(p.m_border, p.m_text_dim, 0.35f) : p.m_border;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), ImGui::GetColorU32(on ? (hovered ? p.m_accent_hover : p.m_accent) : off), h);
    const float r = h * 0.5f - scaled(tok::toggle_inset);
    const float cx = on ? pos.x + w - h * 0.5f : pos.x + h * 0.5f;
    dl->AddCircleFilled(ImVec2(cx, pos.y + h * 0.5f), r, ImGui::GetColorU32(palette().m_on_video), 20);
}

} // namespace

bool toggle(const char* id, bool* value) {
    const float w = scaled(tok::toggle_w);
    const float h = scaled(tok::toggle_h);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (pressed) {
        *value = !*value;
    }
    draw_toggle_pill(pos, *value, ImGui::IsItemHovered());
    focus_ring(ImVec2(pos.x - scaled(tok::focus_offset), pos.y - scaled(tok::focus_offset)),
               ImVec2(pos.x + w + scaled(tok::focus_offset), pos.y + h + scaled(tok::focus_offset)), h);
    return pressed;
}

bool disclosure(const char* id, std::string_view label, bool* open) {
    const palette_t& p = palette();
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID key = ImGui::GetID(id);
    bool value = open ? *open : storage->GetBool(key, false);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = ImGui::GetFrameHeight();
    if (ImGui::InvisibleButton(id, ImVec2(w, h))) {
        value = !value;
    }
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 max(pos.x + w, pos.y + h);
    if (hovered) {
        dl->AddRectFilled(pos, max, color(p.m_elevated), scaled(tok::radius_md));
    }
    focus_ring(pos, max, scaled(tok::radius_md));
    const float icon = scaled(tok::icon_sm);
    draw_icon(dl, value ? icon_t::chevron_down : icon_t::chevron_right,
              ImVec2(pos.x + scaled(tok::space_xs), std::floor(pos.y + (h - icon) * 0.5f)), icon, color(p.m_text));
    push_role(text_role_t::body_strong);
    dl->AddText(ImVec2(pos.x + scaled(tok::space_xs) + icon + scaled(tok::space_sm), pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                color(p.m_text), label.data(), label.data() + label.size());
    ImGui::PopFont();
    if (open) {
        *open = value;
    } else {
        storage->SetBool(key, value);
    }
    return value;
}

bool begin_combo(const char* id, std::string_view preview, ImGuiComboFlags flags) {
    // Список рисуется в окне-попапе, поэтому значение и стрелку дорисовываем в список рисования
    // родительского окна, запомненный до BeginCombo.
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::CalcItemWidth();
    const float h = ImGui::GetFrameHeight();
    const bool disabled = item_disabled();
    const ImGuiStyle& st = ImGui::GetStyle();
    const bool open = ImGui::BeginCombo(id, "", flags | ImGuiComboFlags_NoArrowButton);
    const palette_t& p = palette();
    const float icon = scaled(tok::icon_sm);
    const ImVec2 max(pos.x + w, pos.y + h);
    const float text_max = max.x - st.FramePadding.x - icon - scaled(tok::space_xs);
    const ImVec4 fg = disabled ? mix(p.m_text, p.m_elevated, 0.55f) : p.m_text;
    dl->PushClipRect(pos, max, true);
    ImGui::PushStyleColor(ImGuiCol_Text, fg);
    ImGui::RenderTextEllipsis(dl, ImVec2(pos.x + st.FramePadding.x, pos.y + st.FramePadding.y), ImVec2(text_max, max.y), text_max,
                              preview.data(), preview.data() + preview.size(), nullptr);
    ImGui::PopStyleColor();
    draw_icon(dl, icon_t::chevron_down, ImVec2(std::floor(max.x - st.FramePadding.x - icon), std::floor(pos.y + (h - icon) * 0.5f)), icon,
              color(disabled ? fg : p.m_text_dim));
    dl->PopClipRect();
    return open;
}

bool toggle_row(const char* id, const char* label, bool* value, const char* hint) {
    const float tw = scaled(tok::toggle_w);
    const float th = scaled(tok::toggle_h);
    const float gap = scaled(tok::space_sm);
    const float line_h = ImGui::GetTextLineHeight();
    const float h = std::max(th, line_h) + scaled(tok::space_xs);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const char* label_end = ImGui::FindRenderedTextEnd(label);
    const float label_w = ImGui::CalcTextSize(label, label_end).x;
    const float avail = ImGui::GetContentRegionAvail().x;
    const float w = std::min(tw + gap + label_w, std::max(tw, avail));
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (pressed) {
        *value = !*value;
    }
    const bool hovered = ImGui::IsItemHovered();
    draw_toggle_pill(ImVec2(pos.x, pos.y + (h - th) * 0.5f), *value, hovered);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 text_pos(pos.x + tw + gap, pos.y + (h - line_h) * 0.5f);
    ImGui::RenderTextEllipsis(dl, text_pos, ImVec2(pos.x + w, pos.y + h), pos.x + w, label, label_end, nullptr);
    if (hovered && tw + gap + label_w > w) {
        ImGui::SetTooltip("%.*s", static_cast<int>(label_end - label), label);
    }
    focus_ring(ImVec2(pos.x - scaled(tok::focus_offset), pos.y), ImVec2(pos.x + w + scaled(tok::focus_offset), pos.y + h),
               scaled(tok::radius_sm));
    if (hint) {
        const float indent = tw + gap;
        ImGui::Indent(indent);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_hair));
        ImGui::PushTextWrapPos(0);
        text_meta(hint);
        ImGui::PopTextWrapPos();
        ImGui::Unindent(indent);
    }
    return pressed;
}

void spinner(const char* id, float radius, ImU32 col) {
    const float r = scaled(radius);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(r * 2, r * 2));
    (void)id;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float t = static_cast<float>(ImGui::GetTime());
    const float start = t * 6.0f;
    dl->PathArcTo(ImVec2(pos.x + r, pos.y + r), r * 0.8f, start, start + k_pi * 1.4f, 24);
    dl->PathStroke(col, std::max(2.0f, r * 0.22f));
}

bool accent_button(const char* label, ImVec2 size, bool enabled) {
    const palette_t& p = palette();
    ImGui::PushStyleColor(ImGuiCol_Button, p.m_accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.m_accent_hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, mix(p.m_accent, p.m_accent_text, 0.12f));
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_accent_text);
    push_role(text_role_t::body_strong);
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(label, size);
    ImGui::EndDisabled();
    ImGui::PopFont();
    ImGui::PopStyleColor(4);
    return pressed;
}

void text_dim(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().m_text_dim);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopStyleColor();
}

void text_meta(std::string_view text) {
    push_role(text_role_t::meta);
    text_dim(text);
    ImGui::PopFont();
}

void field_label(std::string_view text) {
    // Подпись над полем не выравнивается по базовой линии соседнего поля (после SameLine она
    // съехала бы на FramePadding вниз).
    ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset = 0.0f;
    text_meta(text);
    // Подпись ближе к своему полю, чем к предыдущему.
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_xs));
}

void text_ellipsis(std::string_view text, float max_width) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    max_width = std::max(1.0f, max_width);
    ImGui::Dummy(ImVec2(max_width, h));
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), pos, ImVec2(pos.x + max_width, pos.y + h), pos.x + max_width,
                              text.data(), text.data() + text.size(), nullptr);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem) &&
        ImGui::CalcTextSize(text.data(), text.data() + text.size()).x > max_width) {
        ImGui::SetTooltip("%.*s", static_cast<int>(text.size()), text.data());
    }
}

void screen_title(std::string_view text) {
    push_role(text_role_t::screen);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopFont();
}

void section_title(std::string_view text) {
    push_role(text_role_t::section);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopFont();
}

void status_dot(ImU32 col, float radius) {
    const float r = scaled(radius);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    const float offset = ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset;
    ImGui::Dummy(ImVec2(r * 2, h + offset));
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + r, pos.y + offset + h * 0.5f), r, col, 12);
}

void error_block(std::string_view title, std::string_view detail) {
    const palette_t& p = palette();
    const float icon = scaled(tok::icon);
    const float gap = scaled(tok::space_sm);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    push_role(text_role_t::body_strong);
    const float line_h = ImGui::GetTextLineHeight();
    draw_icon(ImGui::GetWindowDrawList(), icon_t::alert, snap(ImVec2(pos.x, pos.y + (line_h - icon) * 0.5f)), icon,
              color(p.m_danger));
    ImGui::Indent(icon + gap);
    ImGui::PushTextWrapPos(0);
    ImGui::PushStyleColor(ImGuiCol_Text, p.m_danger);
    ImGui::TextUnformatted(title.data(), title.data() + title.size());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (!detail.empty()) {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + scaled(tok::space_xs));
        ImGui::TextUnformatted(detail.data(), detail.data() + detail.size());
    }
    ImGui::PopTextWrapPos();
    ImGui::Unindent(icon + gap);
}

void notice_block(std::string_view text, const ImVec4& edge) {
    const float bar = scaled(tok::marker);
    const float pad = scaled(tok::space_sm);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    push_role(text_role_t::meta);
    const float wrap = std::max(1.0f, ImGui::GetContentRegionAvail().x - bar - pad);
    const ImVec2 ts = ImGui::CalcTextSize(text.data(), text.data() + text.size(), false, wrap);
    ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + bar, pos.y + ts.y), color(edge));
    ImGui::Indent(bar + pad);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    text_dim(text);
    ImGui::PopTextWrapPos();
    ImGui::Unindent(bar + pad);
    ImGui::PopFont();
}

bool begin_dialog(const char* name, float width) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = scaled(tok::dialog_margin);
    const float w = std::min(scaled(width), vp->WorkSize.x - margin * 2);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, vp->WorkSize.y - margin * 2));
    return ImGui::BeginPopupModal(name, nullptr,
                                  ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
}

bool dialog_header(std::string_view title) {
    const float btn = scaled(tok::control_h);
    const float y = ImGui::GetCursorPosY();
    const float x = ImGui::GetCursorPosX();
    const float right = ImGui::GetContentRegionAvail().x;
    push_role(text_role_t::screen);
    ImGui::SetCursorPosY(y + (btn - ImGui::GetTextLineHeight()) * 0.5f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(std::max(1.0f, right - btn - scaled(tok::space_sm)), ImGui::GetTextLineHeight()));
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), pos, ImVec2(pos.x + right - btn - scaled(tok::space_sm), pos.y + 100.0f),
                              pos.x + right - btn - scaled(tok::space_sm), title.data(), title.data() + title.size(), nullptr);
    ImGui::PopFont();
    ImGui::SetCursorPos(ImVec2(x + right - btn, y));
    bool closed = icon_button("##dialog_close", icon_t::close, {.m_tooltip = "Закрыть (Esc)"});
    ImGui::SetCursorPos(ImVec2(x, y + btn + scaled(tok::space_md)));
    zone_divider();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows)) {
        closed = true;
    }
    return closed;
}

void zone_divider() {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + scaled(tok::line)), color(palette().m_border));
    ImGui::Dummy(ImVec2(w, scaled(tok::line)));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + scaled(tok::space_md) - ImGui::GetStyle().ItemSpacing.y);
}

} // namespace ph::ui
