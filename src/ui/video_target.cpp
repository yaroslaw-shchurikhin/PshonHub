#include "ui/video_target.hpp"

#include "core/log.hpp"
#include "ui/gl.hpp"

namespace ph::ui {

video_target_t::~video_target_t() {
    release();
}

void video_target_t::release() {
    const auto& g = gl::fn();
    if (m_fbo) {
        g.DeleteFramebuffers(1, &m_fbo);
        m_fbo = 0;
    }
    if (m_texture) {
        g.DeleteTextures(1, &m_texture);
        m_texture = 0;
    }
    m_width = m_height = 0;
    m_has_frame = false;
}

void video_target_t::ensure(int width, int height) {
    if (m_fbo && width == m_width && height == m_height) {
        return;
    }
    const auto& g = gl::fn();
    if (!m_texture) {
        g.GenTextures(1, &m_texture);
    }
    g.BindTexture(GL_TEXTURE_2D, m_texture);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    g.BindTexture(GL_TEXTURE_2D, 0);
    if (!m_fbo) {
        g.GenFramebuffers(1, &m_fbo);
    }
    g.BindFramebuffer(GL_FRAMEBUFFER, m_fbo);
    g.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_texture, 0);
    if (g.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        log::error("video", "framebuffer incomplete");
    }
    g.BindFramebuffer(GL_FRAMEBUFFER, 0);
    m_width = width;
    m_height = height;
    m_has_frame = false;
}

void video_target_t::render(player::gl_video_output_t& output, int width, int height, bool wait_for_display_time) {
    if (width <= 0 || height <= 0) {
        output.skip_frame();
        return;
    }
    ensure(width, height);
    output.render(static_cast<int>(m_fbo), width, height, wait_for_display_time);
    gl::fn().BindFramebuffer(GL_FRAMEBUFFER, 0);
    m_has_frame = true;
}

void video_target_t::upload_rgba(const uint8_t* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 0) {
        return;
    }
    const auto& g = gl::fn();
    if (!m_texture) {
        g.GenTextures(1, &m_texture);
    }
    g.BindTexture(GL_TEXTURE_2D, m_texture);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    g.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    g.BindTexture(GL_TEXTURE_2D, 0);
    m_width = width;
    m_height = height;
    m_has_frame = true;
}

} // namespace ph::ui
