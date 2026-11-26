#include "ui/gl.hpp"

#include <SDL3/SDL_video.h>

namespace ph::ui::gl {

namespace {

functions_t g_functions; // заполняется один раз при старте, далее только чтение

template <typename fn_t>
bool load_one(fn_t& target, const char* name) {
    target = reinterpret_cast<fn_t>(SDL_GL_GetProcAddress(name));
    return target != nullptr;
}

} // namespace

bool load() {
    auto& f = g_functions;
    bool ok = true;
    ok &= load_one(f.GenFramebuffers, "glGenFramebuffers");
    ok &= load_one(f.DeleteFramebuffers, "glDeleteFramebuffers");
    ok &= load_one(f.BindFramebuffer, "glBindFramebuffer");
    ok &= load_one(f.FramebufferTexture2D, "glFramebufferTexture2D");
    ok &= load_one(f.CheckFramebufferStatus, "glCheckFramebufferStatus");
    ok &= load_one(f.GenTextures, "glGenTextures");
    ok &= load_one(f.DeleteTextures, "glDeleteTextures");
    ok &= load_one(f.BindTexture, "glBindTexture");
    ok &= load_one(f.TexImage2D, "glTexImage2D");
    ok &= load_one(f.TexParameteri, "glTexParameteri");
    ok &= load_one(f.PixelStorei, "glPixelStorei");
    ok &= load_one(f.Viewport, "glViewport");
    ok &= load_one(f.ClearColor, "glClearColor");
    ok &= load_one(f.Clear, "glClear");
    ok &= load_one(f.ReadPixels, "glReadPixels");
    return ok;
}

const functions_t& fn() {
    return g_functions;
}

} // namespace ph::ui::gl
