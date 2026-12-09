#pragma once

#include "player/player.hpp"

#include <cstdint>

namespace ph::ui {

// Текстура-цель для кадров видео. mpv рендерит в FBO этой текстуры прямо на GPU,
// а окна (основное или PiP) рисуют её как изображение. Благодаря этому смена окна
// вывода не затрагивает плеер: поток не перезапускается и позиция не сбрасывается.
class video_target_t {
public:
    video_target_t() = default;
    ~video_target_t();
    video_target_t(const video_target_t&) = delete;
    video_target_t& operator=(const video_target_t&) = delete;

    // Требует текущий GL-контекст. Пересоздаёт текстуру при смене размера.
    void render(player::gl_video_output_t& output, int width, int height, bool wait_for_display_time);
    // Загрузка готового кадра RGBA8 (например, локальный предпросмотр захвата экрана).
    void upload_rgba(const uint8_t* rgba, int width, int height);
    void release();

    uint64_t texture() const { return m_texture; }
    int width() const { return m_width; }
    int height() const { return m_height; }
    bool has_frame() const { return m_has_frame; }
    void clear_frame() { m_has_frame = false; }

private:
    void ensure(int width, int height);

    unsigned m_fbo = 0;
    unsigned m_texture = 0;
    int m_width = 0;
    int m_height = 0;
    bool m_has_frame = false;
};

} // namespace ph::ui
