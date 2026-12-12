#pragma once

#include "core/cancel.hpp"
#include "core/task_queue.hpp"
#include "core/worker_pool.hpp"
#include "media/source.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ph::client {

// Приводит введённую пользователем ссылку к виду, понятному источникам: убирает пробелы и
// обрамляющие кавычки/угловые скобки, добавляет https:// к адресу вида «youtube.com/watch?v=…»
// (так его копируют некоторые браузеры). Пути к файлам и идентификаторы не меняются.
std::string normalize_link(std::string_view input);

// Асинхронная обёртка над реестром источников: блокирующие методы модулей выполняются
// в пуле потоков, результат возвращается в GUI-поток. Каждая операция отменяема.
class media_service_t {
public:
    using context_factory_t = std::function<media::source_context_t(const media::source_t&)>;
    using items_callback_t = std::function<void(result_t<std::vector<media_item_t>>)>;
    using playback_callback_t = std::function<void(result_t<media::playback_request_t>)>;
    using segments_callback_t = std::function<void(result_t<std::vector<media::skip_segment_t>>)>;
    using thumbnail_callback_t = std::function<void(result_t<std::string>)>;

    media_service_t(media::source_registry_t& registry, worker_pool_t& pool, task_queue_t& main,
                    context_factory_t context_factory);
    ~media_service_t();

    const media::source_registry_t& registry() const { return m_registry; }

    std::shared_ptr<cancel_source_t> resolve_input(std::string input, items_callback_t callback);
    // Элемент без сети, если источник это умеет (см. source_t::quick_item).
    std::optional<media_item_t> quick_item(std::string_view input) const;
    std::shared_ptr<cancel_source_t> search(std::string source_id, std::string query, size_t limit,
                                            items_callback_t callback);
    std::shared_ptr<cancel_source_t> resolve_playback(media_item_t item, media::playback_preferences_t prefs,
                                                      playback_callback_t callback);
    std::shared_ptr<cancel_source_t> skip_segments(media_item_t item, segments_callback_t callback);
    std::shared_ptr<cancel_source_t> resolve_thumbnail(media_item_t item, thumbnail_callback_t callback);
    void invalidate(const media_item_t& item);

private:
    template <typename result_type>
    std::shared_ptr<cancel_source_t> run(std::function<result_type(const cancel_token_t&)> job,
                                         std::function<void(result_type)> callback);

    media::source_registry_t& m_registry;
    worker_pool_t& m_pool;
    task_queue_t& m_main;
    context_factory_t m_context_factory;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace ph::client
