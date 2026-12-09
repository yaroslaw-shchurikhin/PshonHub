#pragma once

#include "client/asset_service.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "image/image.hpp"
#include "protocol/types.hpp"

#include <imgui.h>

#include <functional>
#include <memory>
#include <string>

namespace ph::ui {

// Фон комнаты позади интерфейса. Тяжёлая работа (скачивание, декодирование, уменьшение,
// размытие) выполняется в пуле потоков один раз на изменение изображения или размытия;
// затемнение, режим масштабирования и позиция применяются при отрисовке без пересчёта.
// Текстура создаётся только при появлении нового результата, а не каждый кадр.
class backdrop_t {
public:
    backdrop_t(client::asset_service_t& assets, worker_pool_t& pool, task_queue_t& main,
               std::function<void(const std::string&)> on_error);
    ~backdrop_t();

    backdrop_t(const backdrop_t&) = delete;
    backdrop_t& operator=(const backdrop_t&) = delete;

    // Желаемый фон (настройка комнаты или черновик предпросмотра). Вызывать каждый кадр — дёшево.
    void set_target(const protocol::background_t& background);

    // Фон на всю область (позади интерфейса).
    void draw(ImDrawList* dl, ImVec2 min, ImVec2 max, double now_s) const;

    bool visible(double now_s) const;
    bool animating(double now_s) const;
    bool loading() const { return m_pending_generation != 0; }
    const std::string& error() const { return m_error; }

    // Отмена активных запросов/обработки (перед остановкой пула потоков).
    void cancel();
    // Освобождение GPU-ресурсов (нужен текущий GL-контекст).
    void release();

private:
    struct layer_t {
        uint64_t m_texture = 0;
        int m_width = 0;
        int m_height = 0;
        double m_shown_at = 0; // момент начала появления
    };

    struct processed_t {
        uint64_t m_generation = 0;
        std::string m_asset;
        double m_blur = 0;
        result_t<image::rgba_image_t> m_image;
        std::shared_ptr<const image::rgba_image_t> m_base;
    };

    void start_processing();
    void on_processed(processed_t result);
    void draw_layer(ImDrawList* dl, const layer_t& layer, ImVec2 min, ImVec2 max, float alpha) const;
    static void delete_texture(uint64_t& texture);

    client::asset_service_t& m_assets;
    worker_pool_t& m_pool;
    task_queue_t& m_main;
    std::function<void(const std::string&)> m_on_error;

    protocol::background_t m_target;
    std::string m_layer_asset; // что показано сейчас
    double m_layer_blur = -1;
    layer_t m_current;
    layer_t m_previous;
    double m_fade_out_at = -1; // плавное исчезновение при снятии фона

    // Уменьшенный исходник последнего изображения — повторное размытие без декодирования.
    std::string m_base_asset;
    std::shared_ptr<const image::rgba_image_t> m_base;

    uint64_t m_generation = 0;
    uint64_t m_pending_generation = 0;
    std::string m_pending_asset;
    double m_pending_blur = -1;
    std::shared_ptr<cancel_source_t> m_fetch;
    std::string m_error;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

// Квантование размытия: близкие значения ползунка не запускают повторную обработку.
double quantize_blur(double blur);

} // namespace ph::ui
