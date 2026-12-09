#pragma once

#include <compare>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ph::client {

// Идентичность плитки раздела «Эфиры»: просмотр эфира у себя (id просмотра broadcast_watch_t::id),
// общее видео комнаты или локальный предпросмотр своего эфира. Не зависит от места плитки, её
// размера, режима раскладки и того, главная ли она: по ней хранятся порядок, главная плитка,
// свободные положение и размер, текстура кадра и состояние ImGui. У общего видео и своего эфира m_watch = 0.
struct tile_id_t {
    enum class kind_t : uint8_t { broadcast, shared, own_stream };
    kind_t m_kind = kind_t::broadcast;
    uint64_t m_watch = 0;

    static constexpr tile_id_t broadcast(uint64_t watch) { return {kind_t::broadcast, watch}; }
    static constexpr tile_id_t shared_video() { return {kind_t::shared, 0}; }
    static constexpr tile_id_t own_stream() { return {kind_t::own_stream, 0}; }
    constexpr bool is_broadcast() const { return m_kind == kind_t::broadcast; }
    constexpr bool is_shared() const { return m_kind == kind_t::shared; }
    constexpr bool is_own() const { return m_kind == kind_t::own_stream; }
    friend constexpr auto operator<=>(const tile_id_t&, const tile_id_t&) = default;
};

// Раскладка раздела «Эфиры» у этого клиента: режим, порядок плиток, главная плитка, свободные места и
// что общее видео добавлено и выключен ли у него звук. Плитка не владеет ни просмотром, ни
// воспроизведением комнаты: её место на экране не влияет на подписку и на шкалу комнаты. На сервер не
// уходит; режим и свободные места сохраняет app_t в настройках (см. m_saved).
enum class broadcast_layout_mode_t {
    grid,  // кадры рядом, одинакового размера
    focus, // один главный кадр, остальные — полосой миниатюр под ним
    free,  // плитки там, куда их поставил пользователь (в пределах сцены главного окна)
};

// Место плитки в свободной раскладке — доли сцены (0..1), а не пиксели: при другом размере окна или
// масштабе интерфейса расположение сохраняется, а free_tiles приводит его к пригодному виду.
struct free_rect_t {
    float m_x = 0;
    float m_y = 0;
    float m_w = 0;
    float m_h = 0;
    friend constexpr bool operator==(const free_rect_t&, const free_rect_t&) = default;
};

struct free_place_t {
    free_rect_t m_rect;
    uint32_t m_z = 0;   // порядок наложения: больше — выше
    std::string m_slot; // ключ сохранения: «shared», «broadcast-1», «broadcast-2», …
};

// Размеры плиток на сцене в пикселях (уже с масштабом интерфейса). Заголовков у плиток нет: кадр
// занимает всю плитку, управление — полоса поверх верха кадра.
struct tile_metrics_t {
    float m_gap = 0;     // промежуток сетки, главного кадра и миниатюр
    float m_header = 0;  // свободная раскладка: высота верхней полосы плитки — ручки перетаскивания
    float m_min_w = 0;   // свободная раскладка: меньше — не помещаются кнопки полосы и подпись
    float m_min_h = 0;   // свободная раскладка: полоса и ручка размера над краем кадра
    float m_grab = 0;    // видимая часть верхней полосы, за которую плитку можно взять
    float m_thumb_w = 0; // наибольшая ширина миниатюры под главным кадром (0 — без ограничения)
};

struct broadcast_layout_t {
    broadcast_layout_mode_t m_mode = broadcast_layout_mode_t::grid;
    std::vector<tile_id_t> m_order;   // плитки в порядке показа
    std::optional<tile_id_t> m_main;  // главная в режиме focus (нет — первая по порядку)
    bool m_shared_muted = false;      // звук плитки общего видео выключен у себя
    // Свободные места плиток по их id. Отдельно от m_order: место плитки эфира живёт, пока открыт его
    // просмотр (sync), даже если плитки нет в m_order, — по нему плитку можно вернуть на прежнее место.
    std::map<tile_id_t, free_place_t> m_free;
    // Сохранённые места по ключу слота: переживают закрытие просмотра и перезапуск. Новая плитка
    // занимает первый свободный слот и встаёт на его место.
    std::map<std::string, free_place_t> m_saved;
    uint32_t m_z_top = 0;
    // Плитки эфиров, вынесенные в отдельные окна ОС: их нет в m_order, но просмотр, свободное место и
    // главная плитка за ними сохраняются. m_index — место в m_order при отсоединении (порядок сетки).
    // Окна на экране — дело оконного слоя (application_t); здесь только то, какой эфир где показан.
    struct detached_t {
        tile_id_t m_tile;
        size_t m_index = 0;
        friend constexpr bool operator==(const detached_t&, const detached_t&) = default;
    };
    std::vector<detached_t> m_detached;

    // Привести плитки эфиров к набору открытых просмотров: новые — в конец, закрытые — убрать (вместе
    // со свободным местом и отдельным окном; место слота остаётся в m_saved). Отсоединённая плитка в
    // m_order не возвращается. Плитка общего видео остаётся, пока её не уберут.
    void sync(std::span<const uint64_t> watches);
    // Вынести плитку эфира в отдельное окно: она уходит из m_order, её место и просмотр остаются.
    // Общее видео не выносится. false — плитки нет в раскладке или она уже в окне.
    bool detach(tile_id_t tile);
    // Вернуть плитку из окна в раскладку комнаты: на прежний индекс в m_order (в пределах текущего
    // числа плиток) и, в свободной раскладке, на прежнее место поверх остальных. Режим не меняется.
    bool attach(tile_id_t tile);
    bool detached(tile_id_t tile) const;
    // Id просмотров, показанных в отдельных окнах, в порядке отсоединения.
    std::vector<uint64_t> detached_watches() const;
    // В раскладке комнаты есть плитка эфира (не только общее видео и не только отдельные окна).
    bool has_broadcast_tiles() const;
    // Какой эфир раскрыть во весь экран по клавише F на сцене «Эфиров» (nullopt — общего плеера).
    std::optional<uint64_t> default_fullscreen_watch(std::optional<uint64_t> hovered = {}) const;
    // Сделать плитку главной: она становится первой, прежняя главная — первой в полосе миниатюр, режим — focus.
    void make_main(tile_id_t tile);
    // Главная плитка с учётом закрытых (nullopt — плиток нет).
    std::optional<tile_id_t> main_tile() const;
    bool contains(tile_id_t tile) const;
    // Общее видео в своей раскладке: добавляется в конец; повторное добавление ничего не меняет.
    // Убранная плитка общего видео сохраняет свободное место и при возврате встаёт туда же.
    void add_shared();
    void remove_shared();
    bool has_shared() const { return contains(tile_id_t::shared_video()); }
    // Локальный предпросмотр своего эфира на сцене: открывается и скрывается по кнопке, не влияет на
    // сам эфир, лимит чужих просмотров и фон комнаты.
    void add_own_stream();
    void remove_own_stream();
    bool has_own_stream() const { return contains(tile_id_t::own_stream()); }
    // Звук общего видео выключен плиткой: только пока она в раскладке.
    bool shared_muted() const { return m_shared_muted && has_shared(); }

    // Свободное место плитки (nullptr — ещё не задано).
    const free_place_t* free_place(tile_id_t tile) const;
    // Задать место плитки (доли сцены, приводятся к 0..1) и запомнить его для её слота.
    void place(tile_id_t tile, free_rect_t rect);
    // Поднять плитку над остальными. false — она уже сверху.
    bool raise(tile_id_t tile);
    // Дать свободные места плиткам без них: место их слота из m_saved или клетку сетки на сцене
    // width×height. Ничего не меняет у плиток, у которых место уже есть.
    void ensure_free_places(float width, float height, const tile_metrics_t& metrics);
    // Восстановить сохранённые места (из настроек): плитки без места получат их в ensure_free_places.
    void restore_saved(std::vector<free_place_t> saved);

private:
    std::string free_slot(tile_id_t tile) const;
};

struct broadcast_tile_t {
    tile_id_t m_id;
    float m_x = 0; // относительно левого верхнего угла сцены
    float m_y = 0;
    float m_w = 0;
    float m_h = 0;
    bool m_main = false;  // главная в режиме focus
    bool m_thumb = false; // миниатюра в полосе под главным кадром (режим focus)
};

// Прямоугольники плиток на сцене width×height. Чистая функция: место и размер зависят только от
// раскладки и размера сцены, не от состояния просмотров и воспроизведения комнаты.
// - grid: одинаковые клетки в строках и столбцах — так, чтобы кадр 16:9 в клетке был крупнее;
//   неполная последняя строка — по центру;
// - focus: главный кадр — вся ширина над полосой миниатюр; миниатюры 16:9 не шире m_thumb_w в одну
//   строку по центру, при нехватке места — уже. Одна плитка — вся сцена, полосы нет;
// - free: места из m_free в порядке наложения (снизу вверх) — см. free_tiles.
std::vector<broadcast_tile_t> broadcast_tiles(const broadcast_layout_t& layout, float width, float height,
                                              const tile_metrics_t& metrics, std::optional<tile_id_t> moving = {});

// Свободная раскладка на сцене width×height: места из m_free (у плитки без места — клетка сетки),
// приведённые к пригодному виду. Каждая плитка целиком на сцене, не меньше m_min_w×m_min_h (если сцена
// позволяет), и у каждой открыта на всю высоту часть верхней полосы (m_header) не короче m_grab, за
// которую её можно взять и поднять: плитка с закрытой полосой сдвигается к краю закрывающей, а если места
// нет — плитки ступенями по высоте полосы. Сохранённые места не меняются: при большем окне плитки возвращаются туда, куда их
// поставили. moving — плитку сейчас перетаскивают: она сверху, её место только приводится к сцене, и
// остальные плитки от неё не отодвигаются, пока её не отпустят. Чистая функция.
std::vector<broadcast_tile_t> free_tiles(const broadcast_layout_t& layout, float width, float height,
                                         const tile_metrics_t& metrics, std::optional<tile_id_t> moving = {});

} // namespace ph::client
