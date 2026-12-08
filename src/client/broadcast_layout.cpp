#include "client/broadcast_layout.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

namespace ph::client {

namespace {

// Доля сцены под главную плитку в режиме focus.
constexpr float k_main_share = 0.72f;

// Площадь кадра 16:9, вписанного в плитку w×h под заголовком: по ней выбирается, ставить плитки
// рядом или столбцом (кадр большинства эфиров — 16:9).
float video_area(float w, float h, float header) {
    const float vh = std::max(0.0f, h - header);
    const float fit_w = std::min(w, vh * 16.0f / 9.0f);
    return fit_w * fit_w * 9.0f / 16.0f;
}

// Сетка и главный кадр (в свободной раскладке — сетка как место по умолчанию).
std::vector<broadcast_tile_t> fixed_tiles(const broadcast_layout_t& layout, float width, float height, float gap,
                                         float header) {
    std::vector<broadcast_tile_t> out;
    const size_t n = layout.m_order.size();
    if (n == 0 || width <= 0 || height <= 0) {
        return out;
    }
    if (n == 1) {
        out.push_back({layout.m_order.front(), 0, 0, width, height, layout.m_mode == broadcast_layout_mode_t::focus});
        return out;
    }
    if (layout.m_mode != broadcast_layout_mode_t::focus) {
        // Одинаковые ячейки в ряд или столбцом — где кадры крупнее.
        const float count = static_cast<float>(n);
        const bool side_by_side = video_area((width - gap * (count - 1)) / count, height, header) >=
                                  video_area(width, (height - gap * (count - 1)) / count, header);
        for (size_t i = 0; i < n; ++i) {
            const float k = static_cast<float>(i);
            if (side_by_side) {
                const float w = std::floor((width - gap * (count - 1)) / count);
                out.push_back({layout.m_order[i], k * (w + gap), 0, w, height, false});
            } else {
                const float h = std::floor((height - gap * (count - 1)) / count);
                out.push_back({layout.m_order[i], 0, k * (h + gap), width, h, false});
            }
        }
        return out;
    }
    // focus: главная плитка крупно, остальные — полосой справа (широкая сцена) или снизу.
    const tile_id_t main = *layout.main_tile();
    std::vector<tile_id_t> rest;
    for (const tile_id_t& id : layout.m_order) {
        if (id != main) {
            rest.push_back(id);
        }
    }
    const float count = static_cast<float>(rest.size());
    // Полоса остальных плиток — справа или снизу, где главный кадр крупнее.
    const bool side_by_side = video_area((width - gap) * k_main_share, height, header) >=
                              video_area(width, (height - gap) * k_main_share, header);
    if (side_by_side) {
        const float main_w = std::floor((width - gap) * k_main_share);
        const float strip_w = width - gap - main_w;
        out.push_back({main, 0, 0, main_w, height, true});
        const float h = std::floor((height - gap * (count - 1)) / count);
        // Боковые плитки не выше кадра 16:9 с заголовком: иначе одна плитка растягивалась бы на всю высоту.
        const float cell_h = std::min(h, std::floor(strip_w * 9.0f / 16.0f) + header);
        for (size_t i = 0; i < rest.size(); ++i) {
            out.push_back({rest[i], main_w + gap, static_cast<float>(i) * (cell_h + gap), strip_w, cell_h, false});
        }
    } else {
        const float main_h = std::floor((height - gap) * k_main_share);
        const float strip_h = height - gap - main_h;
        out.push_back({main, 0, 0, width, main_h, true});
        const float w = std::floor((width - gap * (count - 1)) / count);
        for (size_t i = 0; i < rest.size(); ++i) {
            out.push_back({rest[i], static_cast<float>(i) * (w + gap), main_h + gap, w, strip_h, false});
        }
    }
    return out;
}

} // namespace

void broadcast_layout_t::sync(std::span<const uint64_t> watches) {
    const auto closed = [&](const tile_id_t& tile) {
        return !tile.is_shared() && std::ranges::find(watches, tile.m_watch) == watches.end();
    };
    std::erase_if(m_order, closed);
    std::erase_if(m_free, [&](const auto& entry) { return closed(entry.first); });
    std::erase_if(m_detached, [&](const detached_t& d) { return closed(d.m_tile); });
    for (const uint64_t id : watches) {
        const tile_id_t tile = tile_id_t::broadcast(id);
        if (!contains(tile) && !detached(tile)) {
            m_order.push_back(tile);
        }
    }
    // Главная плитка в отдельном окне остаётся главной: вернувшись, она встанет на своё место.
    if (m_main && !contains(*m_main) && !detached(*m_main)) {
        m_main.reset();
    }
}

bool broadcast_layout_t::detach(tile_id_t tile) {
    const auto it = std::ranges::find(m_order, tile);
    if (tile.is_shared() || it == m_order.end()) {
        return false;
    }
    m_detached.push_back({tile, static_cast<size_t>(it - m_order.begin())});
    m_order.erase(it);
    return true;
}

bool broadcast_layout_t::attach(tile_id_t tile) {
    const auto it = std::ranges::find(m_detached, tile, &detached_t::m_tile);
    if (it == m_detached.end()) {
        return false;
    }
    const size_t index = std::min(it->m_index, m_order.size());
    m_detached.erase(it);
    m_order.insert(m_order.begin() + static_cast<std::ptrdiff_t>(index), tile);
    // Свободное место плитки сохранялось, пока она была в окне; поверх остальных — чтобы её было видно.
    raise(tile);
    return true;
}

bool broadcast_layout_t::detached(tile_id_t tile) const {
    return std::ranges::find(m_detached, tile, &detached_t::m_tile) != m_detached.end();
}

std::vector<uint64_t> broadcast_layout_t::detached_watches() const {
    std::vector<uint64_t> out;
    for (const auto& d : m_detached) {
        out.push_back(d.m_tile.m_watch);
    }
    return out;
}

bool broadcast_layout_t::has_broadcast_tiles() const {
    return std::ranges::any_of(m_order, [](const tile_id_t& t) { return !t.is_shared(); });
}

void broadcast_layout_t::make_main(tile_id_t tile) {
    const auto it = std::ranges::find(m_order, tile);
    if (it == m_order.end()) {
        return;
    }
    std::rotate(m_order.begin(), it, std::next(it));
    m_main = tile;
    m_mode = broadcast_layout_mode_t::focus;
}

std::optional<tile_id_t> broadcast_layout_t::main_tile() const {
    if (m_main && contains(*m_main)) {
        return m_main;
    }
    if (m_order.empty()) {
        return std::nullopt;
    }
    return m_order.front();
}

bool broadcast_layout_t::contains(tile_id_t tile) const {
    return std::ranges::find(m_order, tile) != m_order.end();
}

void broadcast_layout_t::add_shared() {
    if (!has_shared()) {
        m_order.push_back(tile_id_t::shared_video());
    }
}

void broadcast_layout_t::remove_shared() {
    std::erase(m_order, tile_id_t::shared_video());
    if (m_main && m_main->is_shared()) {
        m_main.reset();
    }
}

std::string broadcast_layout_t::free_slot(tile_id_t tile) const {
    if (tile.is_shared()) {
        return "shared";
    }
    // Первый слот эфира, не занятый другой открытой плиткой: закрыли эфир и открыли другой — новый
    // встаёт на место закрытого.
    for (int k = 1;; ++k) {
        std::string slot = std::format("broadcast-{}", k);
        if (std::ranges::none_of(m_free, [&](const auto& e) { return e.first != tile && e.second.m_slot == slot; })) {
            return slot;
        }
    }
}

const free_place_t* broadcast_layout_t::free_place(tile_id_t tile) const {
    const auto it = m_free.find(tile);
    return it == m_free.end() ? nullptr : &it->second;
}

void broadcast_layout_t::place(tile_id_t tile, free_rect_t rect) {
    const auto unit = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    rect.m_w = std::max(unit(rect.m_w), 0.01f);
    rect.m_h = std::max(unit(rect.m_h), 0.01f);
    rect.m_x = std::clamp(unit(rect.m_x), 0.0f, 1.0f - rect.m_w);
    rect.m_y = std::clamp(unit(rect.m_y), 0.0f, 1.0f - rect.m_h);
    auto it = m_free.find(tile);
    if (it == m_free.end()) {
        it = m_free.emplace(tile, free_place_t{rect, ++m_z_top, free_slot(tile)}).first;
    }
    it->second.m_rect = rect;
    m_saved[it->second.m_slot] = it->second;
}

bool broadcast_layout_t::raise(tile_id_t tile) {
    const auto it = m_free.find(tile);
    if (it == m_free.end()) {
        return false;
    }
    const bool top = std::ranges::none_of(m_free, [&](const auto& e) {
        return e.first != tile && e.second.m_z >= it->second.m_z;
    });
    if (top) {
        return false;
    }
    it->second.m_z = ++m_z_top;
    m_saved[it->second.m_slot] = it->second;
    return true;
}

void broadcast_layout_t::ensure_free_places(float width, float height, const tile_metrics_t& metrics) {
    if (width <= 0 || height <= 0 || std::ranges::all_of(m_order, [&](const tile_id_t& t) { return m_free.contains(t); })) {
        return;
    }
    // Клетка сетки — место по умолчанию: переход из сетки в свободную раскладку ничего не сдвигает.
    const auto grid = fixed_tiles(*this, width, height, metrics.m_gap, metrics.m_header);
    for (const tile_id_t& tile : m_order) {
        if (m_free.contains(tile)) {
            continue;
        }
        free_place_t place;
        place.m_slot = free_slot(tile);
        if (const auto saved = m_saved.find(place.m_slot); saved != m_saved.end()) {
            place.m_rect = saved->second.m_rect;
            place.m_z = saved->second.m_z;
            m_z_top = std::max(m_z_top, place.m_z);
        } else {
            const auto cell = std::ranges::find(grid, tile, &broadcast_tile_t::m_id);
            if (cell == grid.end()) {
                continue;
            }
            place.m_rect = {cell->m_x / width, cell->m_y / height, cell->m_w / width, cell->m_h / height};
            place.m_z = ++m_z_top;
        }
        m_free.emplace(tile, place);
        m_saved[place.m_slot] = place;
    }
}

void broadcast_layout_t::restore_saved(std::vector<free_place_t> saved) {
    m_saved.clear();
    for (auto& place : saved) {
        if (place.m_slot.empty()) {
            continue;
        }
        m_z_top = std::max(m_z_top, place.m_z);
        m_saved[place.m_slot] = std::move(place);
    }
}

std::vector<broadcast_tile_t> broadcast_tiles(const broadcast_layout_t& layout, float width, float height, float gap,
                                              float header) {
    return broadcast_tiles(layout, width, height, tile_metrics_t{.m_gap = gap, .m_header = header});
}

std::vector<broadcast_tile_t> broadcast_tiles(const broadcast_layout_t& layout, float width, float height,
                                              const tile_metrics_t& metrics, std::optional<tile_id_t> moving) {
    if (layout.m_mode == broadcast_layout_mode_t::free) {
        return free_tiles(layout, width, height, metrics, moving);
    }
    return fixed_tiles(layout, width, height, metrics.m_gap, metrics.m_header);
}

namespace {

struct box_t {
    float m_x = 0;
    float m_y = 0;
    float m_w = 0;
    float m_h = 0;
};

// Самый длинный отрезок заголовка плитки b, открытый под плитками above на всю его высоту: заголовок,
// закрытый наполовину, обрезает название и кнопки.
float visible_grab(const box_t& b, float header, std::span<const box_t> above) {
    const float bottom = b.m_y + std::min(header, b.m_h);
    std::vector<std::pair<float, float>> covered;
    for (const box_t& o : above) {
        if (o.m_y < bottom && o.m_y + o.m_h > b.m_y) {
            const float x0 = std::max(o.m_x, b.m_x);
            const float x1 = std::min(o.m_x + o.m_w, b.m_x + b.m_w);
            if (x1 > x0) {
                covered.emplace_back(x0, x1);
            }
        }
    }
    std::ranges::sort(covered);
    float best = 0;
    float from = b.m_x;
    for (const auto& [x0, x1] : covered) {
        best = std::max(best, x0 - from);
        from = std::max(from, x1);
    }
    return std::max(best, b.m_x + b.m_w - from);
}

} // namespace

std::vector<broadcast_tile_t> free_tiles(const broadcast_layout_t& layout, float width, float height,
                                         const tile_metrics_t& m, std::optional<tile_id_t> moving) {
    std::vector<broadcast_tile_t> out;
    if (layout.m_order.empty() || width <= 0 || height <= 0) {
        return out;
    }
    const auto grid = fixed_tiles(layout, width, height, m.m_gap, m.m_header);
    const float min_w = std::min(m.m_min_w, width);
    const float min_h = std::min(m.m_min_h, height);
    struct item_t {
        tile_id_t m_id;
        box_t m_box;
        uint64_t m_z = 0;
        bool m_moving = false;
    };
    std::vector<item_t> items;
    for (size_t i = 0; i < layout.m_order.size(); ++i) {
        const tile_id_t id = layout.m_order[i];
        item_t item{id};
        if (const auto* place = layout.free_place(id)) {
            const free_rect_t& r = place->m_rect;
            item.m_box = {r.m_x * width, r.m_y * height, r.m_w * width, r.m_h * height};
            item.m_z = place->m_z;
        } else {
            const auto cell = std::ranges::find(grid, id, &broadcast_tile_t::m_id);
            item.m_box = {cell->m_x, cell->m_y, cell->m_w, cell->m_h};
            item.m_z = uint64_t{layout.m_z_top} + 1 + i; // ещё без места — над размещёнными, по порядку
        }
        item.m_moving = moving == id;
        if (item.m_moving) {
            item.m_z = std::numeric_limits<uint64_t>::max();
        }
        // Целиком на сцене и не меньше минимума: заголовок, кнопки и ручка размера внутри окна.
        box_t& b = item.m_box;
        b.m_w = std::floor(std::clamp(b.m_w, min_w, width));
        b.m_h = std::floor(std::clamp(b.m_h, min_h, height));
        b.m_x = std::floor(std::clamp(b.m_x, 0.0f, width - b.m_w));
        b.m_y = std::floor(std::clamp(b.m_y, 0.0f, height - b.m_h));
        items.push_back(item);
    }
    std::ranges::stable_sort(items, {}, &item_t::m_z);

    // Сверху вниз: у каждой плитки должна быть открыта часть заголовка (на всю высоту) под плитками выше неё.
    // Перетаскиваемая плитка в этом не участвует, пока её не отпустят.
    const float grab_need = m.m_grab;
    const auto above = [&](size_t i) {
        std::vector<box_t> boxes;
        for (size_t j = i + 1; j < items.size(); ++j) {
            if (!items[j].m_moving) {
                boxes.push_back(items[j].m_box);
            }
        }
        return boxes;
    };
    const auto clamp_box = [&](box_t b) {
        b.m_x = std::clamp(b.m_x, 0.0f, width - b.m_w);
        b.m_y = std::clamp(b.m_y, 0.0f, height - b.m_h);
        return b;
    };
    bool reachable = true;
    for (size_t k = items.size(); k-- > 0;) {
        if (items[k].m_moving) {
            continue;
        }
        box_t& b = items[k].m_box;
        const auto over = above(k);
        const float need = std::min(grab_need, b.m_w);
        if (visible_grab(b, m.m_header, over) >= need) {
            continue;
        }
        // Ближайшее место у края закрывающей плитки: под ней, заголовком над ней, справа или слева.
        std::optional<box_t> best;
        float best_d = std::numeric_limits<float>::max();
        for (const box_t& o : over) {
            const box_t candidates[] = {
                {b.m_x, o.m_y + o.m_h + m.m_gap, b.m_w, b.m_h},
                {b.m_x, o.m_y - m.m_header, b.m_w, b.m_h},
                {o.m_x + o.m_w + m.m_gap, b.m_y, b.m_w, b.m_h},
                {o.m_x - b.m_w - m.m_gap, b.m_y, b.m_w, b.m_h},
            };
            for (const box_t& c : candidates) {
                const box_t fit = clamp_box(c);
                if (visible_grab(fit, m.m_header, over) < need) {
                    continue;
                }
                const float d = std::hypot(fit.m_x - b.m_x, fit.m_y - b.m_y);
                if (d < best_d) {
                    best_d = d;
                    best = fit;
                }
            }
        }
        if (!best) {
            reachable = false;
            break;
        }
        b = *best;
    }
    if (!reachable) {
        // Места не хватает (малое окно, крупный масштаб): ступени по высоте заголовка в порядке
        // наложения — заголовок каждой плитки выше верхнего края всех плиток над ней. Здесь заголовок
        // важнее минимальной высоты: плитка выше ступени не опускается ниже сцены и не закрывает его.
        float step = 0;
        for (auto& item : items) {
            if (item.m_moving) {
                continue;
            }
            box_t& b = item.m_box;
            b.m_h = std::max(std::min(b.m_h, height - step), std::min(m.m_header, height));
            b.m_x = std::clamp(step, 0.0f, std::max(0.0f, width - b.m_w));
            b.m_y = std::clamp(step, 0.0f, std::max(0.0f, height - b.m_h));
            step += m.m_header;
        }
    }
    for (const auto& item : items) {
        out.push_back({item.m_id, item.m_box.m_x, item.m_box.m_y, item.m_box.m_w, item.m_box.m_h, false});
    }
    return out;
}

} // namespace ph::client
