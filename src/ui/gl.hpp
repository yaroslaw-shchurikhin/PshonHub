#pragma once

#include <SDL3/SDL_opengl.h>

namespace ph::ui::gl {

// Небольшой набор функций OpenGL 3.x, нужных приложению сверх бэкенда ImGui.
// Загружаются через SDL_GL_GetProcAddress после создания контекста.
struct functions_t {
    PFNGLGENFRAMEBUFFERSPROC GenFramebuffers = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC DeleteFramebuffers = nullptr;
    PFNGLBINDFRAMEBUFFERPROC BindFramebuffer = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D = nullptr;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus = nullptr;
    void(APIENTRY* GenTextures)(GLsizei, GLuint*) = nullptr;
    void(APIENTRY* DeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void(APIENTRY* BindTexture)(GLenum, GLuint) = nullptr;
    void(APIENTRY* TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
    void(APIENTRY* TexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void(APIENTRY* PixelStorei)(GLenum, GLint) = nullptr;
    void(APIENTRY* Viewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void(APIENTRY* ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
    void(APIENTRY* Clear)(GLbitfield) = nullptr;
    void(APIENTRY* ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = nullptr;
};

bool load();
const functions_t& fn();

} // namespace ph::ui::gl
