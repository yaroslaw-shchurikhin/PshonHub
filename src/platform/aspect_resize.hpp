#pragma once

#include <algorithm>
#include <cmath>

namespace ph::platform {

struct aspect_resize_state_t {
    double m_start_w = 0.0;
    double m_start_h = 0.0;
    bool m_saw_w = false;
    bool m_saw_h = false;
};

struct aspect_size_t {
    double m_width = 0.0;
    double m_height = 0.0;
};

// Вычисляет размер окна при перетаскивании стороны или угла с сохранением пропорций.
// В отличие от NSWindow.contentAspectRatio, при движении одной стороны вторая подстраивается
// пропорционально, а на углах берётся больший масштаб без мерцания между осями.
inline aspect_size_t constrain_aspect_resize(aspect_resize_state_t& state,
                                             double proposed_w,
                                             double proposed_h,
                                             double aspect,
                                             double min_w,
                                             double min_h) {
    if (!(aspect > 0.0) || !std::isfinite(aspect)) {
        return {proposed_w, proposed_h};
    }
    const double safe_min_w = std::max(1.0, min_w);
    const double safe_min_h = std::max(1.0, min_h);
    const double eff_min_w = std::max(safe_min_w, std::ceil(safe_min_h * aspect));
    const double eff_min_h = std::max(safe_min_h, std::ceil(safe_min_w / aspect));

    if (state.m_start_w <= 0.0 || state.m_start_h <= 0.0) {
        state.m_start_w = std::max(proposed_w, eff_min_w);
        state.m_start_h = std::max(proposed_h, eff_min_h);
    }

    const double dw = proposed_w - state.m_start_w;
    const double dh = proposed_h - state.m_start_h;
    if (std::abs(dw) > 0.5) {
        state.m_saw_w = true;
    }
    if (std::abs(dh) > 0.5) {
        state.m_saw_h = true;
    }

    if (state.m_saw_w && !state.m_saw_h) {
        const double out_w = std::max(std::round(proposed_w), eff_min_w);
        const double out_h = std::max(std::round(out_w / aspect), safe_min_h);
        return {out_w, out_h};
    }
    if (state.m_saw_h && !state.m_saw_w) {
        const double out_h = std::max(std::round(proposed_h), eff_min_h);
        const double out_w = std::max(std::round(out_h * aspect), safe_min_w);
        return {out_w, out_h};
    }
    if (state.m_saw_w && state.m_saw_h) {
        const double scale = std::max(proposed_w / state.m_start_w, proposed_h / state.m_start_h);
        const double out_w = std::max(std::round(state.m_start_w * scale), eff_min_w);
        const double out_h = std::max(std::round(out_w / aspect), safe_min_h);
        return {out_w, out_h};
    }

    const double out_w = std::max(std::round(state.m_start_w), eff_min_w);
    const double out_h = std::max(std::round(out_w / aspect), safe_min_h);
    return {out_w, out_h};
}

} // namespace ph::platform
