#include "ui/backdrop.hpp"

#include "core/log.hpp"
#include "ui/gl.hpp"
#include "ui/theme.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>

namespace ph::ui {

namespace {

constexpr std::string_view k_log = "backdrop";
constexpr int k_base_max_side = 2560;      // исходник фона: детальности экрана достаточно
constexpr int k_blur_max_side = 960;       // размытое изображение не требует высокого разрешения
constexpr double k_blur_radius_ratio = 0.04;

image::rgba_image_t make_variant(const image::rgba_image_t& base, double blur) {
    if (blur <= 0.0) {
        return base;
    }
    image::rgba_image_t small = image::downscale(base, k_blur_max_side);
    const int radius = static_cast<int>(std::lround(blur * k_blur_radius_ratio * std::max(small.m_width, small.m_height)));
    image::box_blur(small, std::max(1, radius));
    return small;
}

float fade(double now_s, double since_s) {
    return static_cast<float>(std::clamp((now_s - since_s) / tok::backdrop_fade_seconds, 0.0, 1.0));
}

} // namespace

double quantize_blur(double blur) {
    return std::round(std::clamp(blur, 0.0, 1.0) * 20.0) / 20.0;
}

backdrop_t::backdrop_t(client::asset_service_t& assets, worker_pool_t& pool, task_queue_t& main,
                       std::function<void(const std::string&)> on_error)
    : m_assets(assets), m_pool(pool), m_main(main), m_on_error(std::move(on_error)) {}

backdrop_t::~backdrop_t() {
    *m_alive = false;
    cancel();
    release();
}

void backdrop_t::cancel() {
    ++m_generation;
    m_pending_generation = 0;
    if (m_fetch) {
        m_fetch->cancel();
        m_fetch.reset();
    }
}

void backdrop_t::delete_texture(uint64_t& texture) {
    if (texture) {
        const auto id = static_cast<GLuint>(texture);
        gl::fn().DeleteTextures(1, &id);
        texture = 0;
    }
}

void backdrop_t::release() {
    delete_texture(m_current.m_texture);
    delete_texture(m_previous.m_texture);
    m_layer_asset.clear();
    m_layer_blur = -1;
}

void backdrop_t::set_target(const protocol::background_t& background) {
    const double now = ImGui::GetTime();
    // Предыдущий слой больше не нужен, как только новый полностью проявился.
    if (m_previous.m_texture && now - m_current.m_shown_at > tok::backdrop_fade_seconds) {
        delete_texture(m_previous.m_texture);
    }
    m_target = background;
    const bool wants_image = background.m_kind == protocol::background_kind_t::image;
    const double blur = quantize_blur(background.m_blur);
    const bool failed = wants_image && !m_error.empty() && m_pending_asset == background.m_asset && m_pending_blur == blur;
    if (!wants_image || failed) {
        if (!wants_image) {
            m_error.clear();
            if (m_pending_generation) {
                ++m_generation; // отменяем незавершённую обработку
                m_pending_generation = 0;
            }
        }
        // Стандартный фон: текущее изображение плавно исчезает и освобождается.
        if (m_current.m_texture && m_fade_out_at < 0) {
            m_fade_out_at = now;
        }
        if (m_fade_out_at >= 0 && now - m_fade_out_at > tok::backdrop_fade_seconds) {
            release();
            m_fade_out_at = -1;
        }
        return;
    }
    if (m_fade_out_at >= 0) {
        m_fade_out_at = -1;
        m_current.m_shown_at = now - tok::backdrop_fade_seconds; // уже на экране
    }
    const bool shown = m_layer_asset == background.m_asset && m_layer_blur == blur;
    const bool pending = m_pending_generation && m_pending_asset == background.m_asset && m_pending_blur == blur;
    if (!shown && !pending) {
        m_pending_asset = background.m_asset;
        m_pending_blur = blur;
        start_processing();
    }
}

void backdrop_t::start_processing() {
    const uint64_t generation = ++m_generation;
    m_pending_generation = generation;
    m_error.clear();
    const std::string asset = m_pending_asset;
    const double blur = m_pending_blur;
    auto* pool = &m_pool;
    auto* main = &m_main;
    const auto limits = m_assets.limits();

    // Тот же исходник уже декодирован — только новое размытие.
    if (m_base && m_base_asset == asset) {
        auto base = m_base;
        pool->submit([this, main, alive = m_alive, generation, asset, blur, base] {
            processed_t result{generation, asset, blur, make_variant(*base, blur), base};
            main->post([this, alive, result = std::move(result)]() mutable {
                if (*alive) {
                    on_processed(std::move(result));
                }
            });
        });
        return;
    }
    if (m_fetch) {
        m_fetch->cancel();
    }
    m_fetch = m_assets.fetch(asset, [this, pool, main, alive = m_alive, generation, asset, blur,
                                     limits](result_t<std::filesystem::path> path) {
        if (!path) {
            on_processed(processed_t{generation, asset, blur, path.error(), nullptr});
            return;
        }
        pool->submit([this, main, alive, generation, asset, blur, limits, file = *path] {
            std::ifstream in(file, std::ios::binary);
            const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            processed_t result{generation, asset, blur, make_error(errc_t::internal, "не обработано"), nullptr};
            auto decoded = image::decode(as_bytes(data), limits);
            if (!decoded) {
                result.m_image = decoded.error();
            } else {
                auto base = std::make_shared<image::rgba_image_t>(image::downscale(*decoded, k_base_max_side));
                result.m_image = make_variant(*base, blur);
                result.m_base = std::move(base);
            }
            main->post([this, alive, result = std::move(result)]() mutable {
                if (*alive) {
                    on_processed(std::move(result));
                }
            });
        });
    });
}

void backdrop_t::on_processed(processed_t result) {
    if (result.m_base) {
        m_base = result.m_base;
        m_base_asset = result.m_asset;
    }
    if (result.m_generation != m_generation) {
        return; // цель уже сменилась
    }
    m_pending_generation = 0;
    if (!result.m_image) {
        m_error = result.m_image.error().m_message;
        log::warn(k_log, "background failed: {}", m_error);
        if (m_on_error) {
            m_on_error("Не удалось загрузить фон комнаты: " + m_error);
        }
        return; // остаётся стандартный фон (или предыдущий)
    }
    const image::rgba_image_t& img = *result.m_image;
    const auto& g = gl::fn();
    GLuint texture = 0;
    g.GenTextures(1, &texture);
    g.BindTexture(GL_TEXTURE_2D, texture);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    g.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, img.m_width, img.m_height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 img.m_pixels.data());
    g.BindTexture(GL_TEXTURE_2D, 0);

    // Перекрёстная смена: старый слой остаётся под новым, пока тот проявляется.
    delete_texture(m_previous.m_texture);
    m_previous = m_current;
    m_current = layer_t{texture, img.m_width, img.m_height, ImGui::GetTime()};
    m_layer_asset = result.m_asset;
    m_layer_blur = result.m_blur;
}

bool backdrop_t::visible(double now_s) const {
    if (!m_current.m_texture) {
        return false;
    }
    return m_fade_out_at < 0 || now_s - m_fade_out_at < tok::backdrop_fade_seconds;
}

bool backdrop_t::animating(double now_s) const {
    if (m_pending_generation) {
        return true;
    }
    if (m_fade_out_at >= 0) {
        return true;
    }
    return m_current.m_texture && now_s - m_current.m_shown_at < tok::backdrop_fade_seconds;
}

void backdrop_t::draw_layer(ImDrawList* dl, const layer_t& layer, ImVec2 min, ImVec2 max, float alpha) const {
    if (!layer.m_texture || alpha <= 0.0f) {
        return;
    }
    const float area_w = max.x - min.x;
    const float area_h = max.y - min.y;
    const float img_w = static_cast<float>(layer.m_width);
    const float img_h = static_cast<float>(layer.m_height);
    const float px = static_cast<float>(m_target.m_pos_x);
    const float py = static_cast<float>(m_target.m_pos_y);
    ImVec2 a = min;
    ImVec2 b = max;
    ImVec2 uv0(0, 0);
    ImVec2 uv1(1, 1);
    switch (m_target.m_fit) {
    case protocol::background_fit_t::cover: {
        // Заполнение с обрезкой; точка привязки выбирает видимую часть.
        const float scale = std::max(area_w / img_w, area_h / img_h);
        const float vis_w = area_w / (img_w * scale);
        const float vis_h = area_h / (img_h * scale);
        uv0 = ImVec2((1.0f - vis_w) * px, (1.0f - vis_h) * py);
        uv1 = ImVec2(uv0.x + vis_w, uv0.y + vis_h);
        break;
    }
    case protocol::background_fit_t::contain: {
        const float scale = std::min(area_w / img_w, area_h / img_h);
        const ImVec2 size(img_w * scale, img_h * scale);
        a = ImVec2(min.x + (area_w - size.x) * px, min.y + (area_h - size.y) * py);
        b = ImVec2(a.x + size.x, a.y + size.y);
        break;
    }
    case protocol::background_fit_t::stretch: break;
    }
    dl->AddImage(ImTextureRef(layer.m_texture), a, b, uv0, uv1, IM_COL32(255, 255, 255, static_cast<int>(alpha * 255)));
}

void backdrop_t::draw(ImDrawList* dl, ImVec2 min, ImVec2 max, double now_s) const {
    if (!visible(now_s)) {
        return;
    }
    float master = 1.0f;
    if (m_fade_out_at >= 0) {
        master = 1.0f - fade(now_s, m_fade_out_at);
    }
    const float current = fade(now_s, m_current.m_shown_at);
    if (m_previous.m_texture && current < 1.0f) {
        draw_layer(dl, m_previous, min, max, master);
    }
    draw_layer(dl, m_current, min, max, current * master);
    // Затемнение — полупрозрачный слой поверх, изображение не пересчитывается.
    const float dim = static_cast<float>(std::clamp(m_target.m_dim, 0.0, protocol::limits::k_max_dim));
    dl->AddRectFilled(min, max, IM_COL32(0, 0, 0, static_cast<int>(dim * master * 255)));
}

} // namespace ph::ui
