#include "ui/thumbnails.hpp"

#include "ui/gl.hpp"

#include "image/image.hpp"

namespace ph::ui {

namespace {

constexpr size_t k_max_entries = 200;
constexpr int k_max_in_flight = 4;
constexpr size_t k_max_bytes = 2 * 1024 * 1024;

} // namespace

thumbnail_cache_t::thumbnail_cache_t(net::http_client_t& http, worker_pool_t& pool, task_queue_t& main,
                                     proxy_provider_t proxy)
    : m_http(http), m_pool(pool), m_main(main), m_proxy(std::move(proxy)) {}

thumbnail_cache_t::~thumbnail_cache_t() {
    cancel();
    clear();
}

void thumbnail_cache_t::cancel() {
    *m_alive = false;
    m_cancel.cancel();
    m_waiting.clear();
}

void thumbnail_cache_t::clear() {
    for (auto& [url, entry] : m_entries) {
        if (entry.m_thumb.m_texture) {
            const auto id = static_cast<GLuint>(entry.m_thumb.m_texture);
            gl::fn().DeleteTextures(1, &id);
        }
    }
    m_entries.clear();
    m_lru.clear();
    m_waiting.clear();
}

const thumbnail_t* thumbnail_cache_t::get(const std::string& url) {
    if (url.empty()) {
        return nullptr;
    }
    auto it = m_entries.find(url);
    if (it == m_entries.end()) {
        m_lru.push_front(url);
        entry_t entry;
        entry.m_lru = m_lru.begin();
        m_entries.emplace(url, entry);
        m_waiting.push_back(url);
        evict();
        pump_queue();
        return nullptr;
    }
    m_lru.splice(m_lru.begin(), m_lru, it->second.m_lru);
    if (it->second.m_pending || it->second.m_failed) {
        return nullptr;
    }
    return &it->second.m_thumb;
}

void thumbnail_cache_t::pump_queue() {
    while (m_in_flight < k_max_in_flight && !m_waiting.empty()) {
        const std::string url = m_waiting.front();
        m_waiting.pop_front();
        if (m_entries.contains(url)) {
            start(url);
        }
    }
}

void thumbnail_cache_t::start(const std::string& url, bool allow_proxy) {
    ++m_in_flight;
    net::http_request_t request;
    request.m_url = url;
    request.m_proxy = (allow_proxy && m_proxy) ? m_proxy() : std::nullopt;
    const bool used_proxy = request.m_proxy.has_value();
    request.m_max_body = k_max_bytes;
    request.m_timeout = std::chrono::seconds(20);
    request.m_headers.emplace_back(
        "User-Agent",
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
    auto* pool = &m_pool;
    auto* main = &m_main;
    const auto token = m_cancel.token();
    m_http.get_async(std::move(request), token,
                     [this, url, pool, main, alive = m_alive, token, used_proxy](result_t<net::http_response_t> r) {
        if (token.cancelled()) {
            return;
        }
        // Если обложка не загрузилась через прокси (например, прокси настроен только под YouTube
        // и обрывает соединение с CDN сторонних площадок), повторяем один раз напрямую.
        if (used_proxy && (!r || r->m_status != 200 || r->m_body.empty())) {
            main->post([this, url, alive]() {
                if (*alive) {
                    --m_in_flight;
                    if (m_entries.contains(url)) {
                        start(url, false);
                    } else {
                        pump_queue();
                    }
                }
            });
            return;
        }
        // Декодирование — в пуле, не в сетевом потоке и не в GUI-потоке.
        pool->submit([this, url, main, alive, r = std::move(r)]() mutable {
            std::vector<unsigned char> rgba;
            int w = 0;
            int h = 0;
            if (r && r->m_status == 200 && !r->m_body.empty()) {
                image_limits_t limits;
                limits.m_max_bytes = k_max_bytes;
                limits.m_max_side = 4096;
                if (auto decoded = image::decode(as_bytes(r->m_body), limits)) {
                    w = decoded->m_width;
                    h = decoded->m_height;
                    rgba = std::move(decoded->m_pixels);
                }
            }
            main->post([this, url, alive, rgba = std::move(rgba), w, h]() mutable {
                if (*alive) {
                    finish(url, std::move(rgba), w, h);
                }
            });
        });
    });
}

void thumbnail_cache_t::finish(const std::string& url, std::vector<unsigned char> rgba, int width, int height) {
    --m_in_flight;
    const auto it = m_entries.find(url);
    if (it != m_entries.end()) {
        auto& entry = it->second;
        entry.m_pending = false;
        if (rgba.empty()) {
            entry.m_failed = true;
        } else {
            const auto& g = gl::fn();
            GLuint texture = 0;
            g.GenTextures(1, &texture);
            g.BindTexture(GL_TEXTURE_2D, texture);
            g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            g.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
            g.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            g.BindTexture(GL_TEXTURE_2D, 0);
            entry.m_thumb = thumbnail_t{texture, width, height};
        }
    }
    pump_queue();
}

void thumbnail_cache_t::evict() {
    while (m_entries.size() > k_max_entries && !m_lru.empty()) {
        const std::string url = m_lru.back();
        const auto it = m_entries.find(url);
        if (it != m_entries.end() && it->second.m_pending) {
            break; // загружающиеся не трогаем
        }
        m_lru.pop_back();
        if (it != m_entries.end()) {
            if (it->second.m_thumb.m_texture) {
                const auto id = static_cast<GLuint>(it->second.m_thumb.m_texture);
                gl::fn().DeleteTextures(1, &id);
            }
            m_entries.erase(it);
        }
    }
}

} // namespace ph::ui
