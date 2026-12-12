#pragma once

#include <string>

namespace ph {

// Элемент общей очереди. Содержит только публичные, неперсонализированные данные:
// идентификатор источника и канонический локатор, по которому каждый клиент
// самостоятельно получит поток. Временные URL потоков сюда не попадают.
struct media_item_t {
    std::string m_id;        // уникален в пределах комнаты, назначается сервером
    std::string m_source;    // идентификатор модуля-источника: "youtube", "twitch", "direct", ...
    std::string m_locator;   // канонический адрес контента для модуля-источника
    std::string m_title;
    std::string m_author;
    std::string m_thumbnail; // публичный URL миниатюры (может быть пустым)
    double m_duration = 0.0; // секунды, 0 — неизвестно
    bool m_is_live = false;
    std::string m_added_by;  // id участника
    std::string m_group_id;    // общий id плейлиста/сериала для сворачивания в блок очереди
    std::string m_group_title; // название плейлиста/сериала (заголовок блока)

    bool operator==(const media_item_t&) const = default;
};

} // namespace ph
