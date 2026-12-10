#pragma once

#include "core/media_item.hpp"
#include "protocol/codec.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ph::client {

struct history_entry_t {
    media_item_t m_item;          // без id и added_by: они имеют смысл только в очереди комнаты
    int64_t m_watched_at_ms = 0;  // системное время, мс
};

// История просмотров на этом компьютере, отдельно по комнатам: что включалось в комнате,
// пока вы в ней были. Хранится локально и на сервер не передаётся.
class watch_history_t {
public:
    static constexpr size_t k_max_per_room = 100;
    static constexpr size_t k_max_rooms = 20;

    // Запомнить элемент (повторный просмотр поднимает его наверх). Элементы без сведений
    // (заголовок совпадает с адресом — заготовка мгновенного добавления) не записываются.
    // Возвращает true, если история изменилась.
    bool record(const std::string& room_id, const media_item_t& item, int64_t now_ms);
    void remove(const std::string& room_id, std::string_view source, std::string_view locator);
    void clear(const std::string& room_id);

    // Новые — первыми.
    const std::vector<history_entry_t>& entries(const std::string& room_id) const;

    // Поиск по истории комнаты: без учёта регистра (в т.ч. кириллица и ё/е), по словам в
    // названии, авторе и адресе. Пустой запрос возвращает всю историю (новые — первыми).
    std::vector<history_entry_t> search(const std::string& room_id, std::string_view query) const;
    static bool matches(const history_entry_t& entry, std::string_view query);

    protocol::json_t to_json() const;
    // Файл истории — недоверенные данные: некорректные записи пропускаются.
    static watch_history_t from_json(const protocol::json_t& value);

private:
    struct room_history_t {
        std::string m_room_id;
        std::vector<history_entry_t> m_entries;
    };
    room_history_t* find(const std::string& room_id);

    std::vector<room_history_t> m_rooms; // недавно использованные — первыми
};

} // namespace ph::client
