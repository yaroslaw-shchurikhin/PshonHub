#pragma once

#include "config/settings.hpp"

#include <imgui.h>

#include <filesystem>

// Централизованная система оформления: палитры тем, дизайн-токены (типографика, отступы,
// скругления, размеры элементов и раскладки) и общие элементы фирменного стиля.
// Представления не должны содержать собственных констант оформления.
namespace ph::ui {

struct palette_t {
    ImVec4 m_bg;            // основной фон окна
    ImVec4 m_panel;         // фон панелей
    ImVec4 m_elevated;      // фон элементов управления
    ImVec4 m_border;        // границы элементов
    ImVec4 m_text;          // основной текст
    ImVec4 m_text_dim;      // вторичный текст
    ImVec4 m_accent;        // активные элементы, основные кнопки, прогресс
    ImVec4 m_accent_hover;
    ImVec4 m_accent_text;   // текст на акцентном фоне
    ImVec4 m_success;
    ImVec4 m_warning;
    ImVec4 m_danger;
    ImVec4 m_video_bg;
    ImVec4 m_overlay;       // подложка элементов поверх видео
    ImVec4 m_on_video;      // текст и иконки поверх видео (кадр всегда тёмный), бегунок переключателя
    ImVec4 m_logo_text;     // «Pshon»
};

// Дизайн-токены в логических пикселях при масштабе 100% (масштабируются через scaled()).
// Шкала отступов 4/8/12/16/24, скругления 4/6/8, элементы управления 36 (главная кнопка 40).
// Новый размер — новый токен, а не число в представлении.
namespace tok {

// Типографика: роли текста (Inter Regular 400 и SemiBold 600)
inline constexpr float font_screen = 20.0f;   // заголовок экрана и диалога
inline constexpr float font_section = 16.0f;  // заголовок секции, название видео
inline constexpr float font_body = 14.0f;     // основной текст и действия
inline constexpr float font_meta = 13.0f;     // метаданные, подписи полей
inline constexpr float font_tab = 12.0f;      // короткие подписи вкладок
inline constexpr float font_logo = 18.0f;
inline constexpr float font_code = 24.0f;     // одноразовый код расширения браузера

// Отступы
inline constexpr float space_hair = 2.0f;     // волосяные зазоры: разрывы глав, подпись под иконкой
inline constexpr float space_xs = 4.0f;
inline constexpr float space_sm = 8.0f;
inline constexpr float space_md = 12.0f;
inline constexpr float space_lg = 16.0f;
inline constexpr float space_xl = 24.0f;
inline constexpr float space_2xl = 32.0f;
inline constexpr float space_3xl = 40.0f;

// Скругления
inline constexpr float radius_sm = 4.0f;
inline constexpr float radius_md = 6.0f;
inline constexpr float radius_lg = 8.0f;

// Линии и маркеры
inline constexpr float line = 1.0f;           // граница между зонами
inline constexpr float marker = 2.0f;         // маркер текущей строки и выбранной вкладки
inline constexpr float focus_ring = 2.0f;     // клавиатурный фокус
inline constexpr float focus_offset = 2.0f;
inline constexpr float stroke_bold = 3.0f;    // дуга индикатора загрузки
inline constexpr float dot_r = 3.5f;          // точка статуса (диаметр 7)
inline constexpr float dot_badge_r = 4.0f;    // точка-уведомление на кнопке

// Иконки Lucide: сетка 24, штрих 2/24, видимый контур 20 в кнопках и 16 в компактных строках
inline constexpr float icon_grid = 24.0f;
inline constexpr float icon_stroke = 2.0f;    // в единицах сетки
inline constexpr float icon_digits = 9.0f;    // «10» в иконках перемотки, в единицах сетки
inline constexpr float icon = 20.0f;
inline constexpr float icon_sm = 16.0f;
inline constexpr float icon_xs = 12.0f; // мини-иконка состояния на вкладках и карточках
inline constexpr float chat_badge = 14.0f;

// Элементы управления
inline constexpr float control_h = 36.0f;     // кнопки, поля, кнопки-иконки
inline constexpr float control_primary = 40.0f; // Play/Pause
inline constexpr float toggle_w = 36.0f;
inline constexpr float toggle_h = 20.0f;
inline constexpr float toggle_inset = 2.0f;
inline constexpr float spinner = 8.0f;        // радиус
inline constexpr float spinner_lg = 16.0f;
inline constexpr float label_w = 144.0f;      // колонка подписей в формах
inline constexpr float field_sm = 120.0f;
inline constexpr float field_md = 240.0f;
inline constexpr float field_lg = 320.0f;
inline constexpr float button_w = 128.0f;     // минимальная ширина кнопки диалога
inline constexpr float button_w_lg = 200.0f;
inline constexpr float menu_w = 220.0f;       // меню действий строки и очереди

// Шапка и раскладка комнаты
inline constexpr float topbar_h = 48.0f;
inline constexpr float room_title_max_w = 280.0f; // дальше название обрезается с подсказкой
inline constexpr float room_title_min_w = 96.0f;  // уже — шапка сворачивает подпись состояния и индикатор эфира
inline constexpr float wide_layout_min = 1000.0f; // от этой ширины — широкая панель
inline constexpr float sidebar_min = 288.0f;
inline constexpr float sidebar_max = 360.0f;
inline constexpr float sidebar_ratio = 0.31f;
inline constexpr float sidebar_compact_min = 200.0f;
inline constexpr float sidebar_compact_ratio = 0.36f;
inline constexpr float tab_h = 44.0f;         // вкладка: иконка 20 и подпись 12
inline constexpr float video_min_h = 120.0f;
inline constexpr float wide_queue_min_h = 216.0f; // раскрытая очередь под плеером в широком режиме
// Кадр «Эфиров» без заголовка: управление — полупрозрачная полоса поверх верха кадра (кнопки-иконки 36
// и отступ 4), в свободной раскладке она же — ручка перетаскивания; подпись с именем — внизу слева.
inline constexpr float tile_overlay_h = 44.0f;
inline constexpr float tile_free_min_w = 224.0f; // свободная раскладка: кнопки полосы и подпись помещаются
inline constexpr float tile_free_min_video_h = 72.0f; // свободная раскладка: кадр под полосой и ручка размера
inline constexpr float tile_grab_min = 48.0f;  // видимая часть верхней полосы, за которую плитку можно взять
inline constexpr float tile_resize_handle = 28.0f; // ручка размера в углу кадра плитки (иконка 16)
inline constexpr float thumb_strip_w = 144.0f; // миниатюра под главным кадром (16:9 → 81), уже — если не помещаются
inline constexpr float streams_list_w = 400.0f; // оверлей-панель «Все эфиры» поверх сцены
inline constexpr float room_switcher_w = 408.0f; // поповер переключения комнат из шапки
inline constexpr float room_switcher_max_h = 520.0f;
inline constexpr float room_switcher_list_max_h = 300.0f;
inline constexpr float room_card_pad = 10.0f;
inline constexpr float stream_card_min_w = 296.0f; // карточка эфира в хабе на пустой сцене
inline constexpr float stream_card_btn_h = 32.0f;  // кнопка действия внутри карточки эфира
inline constexpr float streamers_max_w = 780.0f;   // ширина колонки раздела «Стримеры»
inline constexpr float streamer_row_h = 62.0f;     // строка стримера в эфире
inline constexpr float streamer_offline_row_h = 50.0f; // строка стримера не в сети
inline constexpr float streamer_badge_size = 28.0f;    // квадратный бейдж площадки
inline constexpr float streamer_chip_h = 30.0f;        // фильтр площадки в разделе «Стримеры»
inline constexpr float streamer_now_playing_h = 40.0f; // плашка «Сейчас в комнате» over «Стримеры»
// Отдельное окно эфира (точки окна ОС): ширина по умолчанию, минимум (кнопки полосы управления и кадр)
// и отступ от края рабочей области экрана при первом открытии.
inline constexpr float detached_w = 640.0f;
inline constexpr float detached_min_w = 320.0f;
inline constexpr float detached_min_h = 224.0f;
inline constexpr float detached_margin = 24.0f;
inline constexpr float statusbar_h = 28.0f;   // строка диагностики
inline constexpr float placeholder_wrap = 520.0f;
inline constexpr float media_row_h = 60.0f;
inline constexpr float deferred_row_h = 68.0f;  // строка записи в «На потом» (3 строки текста)
inline constexpr float media_subrow_h = 48.0f;  // вложенная строка раскрытого блока плейлиста/сериала
inline constexpr float group_indent = 16.0f;    // отступ вложенных элементов блока в очереди
inline constexpr float drop_dash = 6.0f;        // штрих пунктирной рамки зоны переноса в очереди
inline constexpr float drop_gap = 4.0f;         // зазор пунктирной рамки зоны переноса в очереди
inline constexpr float autoscroll_zone = 40.0f; // край списка для автопрокрутки при перетаскивании
inline constexpr float autoscroll_speed = 420.0f; // максимальная скорость автопрокрутки списка (пикс/с)
inline constexpr float segment_h = 36.0f;       // переключатель «Очередь | На потом»
inline constexpr float segment_inset = 3.0f;    // отступ внутри переключателя сегментов
inline constexpr float split_chevron_w = 24.0f; // узкая кнопка раскрытия меню у поля добавления ссылки
inline constexpr float thumb_progress_h = 3.0f; // полоса сохранённой позиции под миниатюрой
inline constexpr float thumb_stack_h = 3.0f;    // полоска стопки над миниатюрой плейлиста
inline constexpr float deferred_badge_h = 18.0f; // плашка позиции «с MM:SS» и количества видео
inline constexpr float empty_card_pad = 14.0f;  // внутренний отступ карточки пустого состояния
inline constexpr float thumb_w = 64.0f;       // 16:9 → 36
inline constexpr float subthumb_w = 48.0f;    // 16:9 → 27 (для вложенной строки с уникальной обложкой)
inline constexpr float subthumb_h = 27.0f;
inline constexpr float row_text_min_w = 120.0f; // меньше — строка списка без миниатюры
inline constexpr float thumb_h = 36.0f;
inline constexpr float time_gap = 12.0f;      // между звуком и временем
inline constexpr float fullscreen_controls_h = 132.0f;

// Лобби
inline constexpr float lobby_w = 880.0f;
inline constexpr float lobby_two_columns_min = 600.0f;
inline constexpr float lobby_server_ratio = 1.4f; // поле сервера шире поля имени

// Диалоги
inline constexpr float dialog_small_w = 400.0f;
inline constexpr float dialog_room_w = 560.0f;
inline constexpr float dialog_live_w = 640.0f;
inline constexpr float dialog_live_wide_w = 860.0f;      // двухколоночный диалог «Трансляция» с предпросмотром
inline constexpr float dialog_live_two_col_min = 680.0f; // уже — предпросмотр и параметры в одну колонку
inline constexpr float live_preview_max_h = 240.0f;      // предпросмотр в одноколоночном диалоге
inline constexpr float dialog_margin = 16.0f; // минимальный отступ диалога от края окна
inline constexpr float settings_w = 820.0f;
inline constexpr float settings_h = 600.0f;
inline constexpr float settings_nav_w = 168.0f;
inline constexpr float preview_h = 144.0f;

// Уведомления
inline constexpr float toast_w = 360.0f;
inline constexpr float toast_compact_max_w = 460.0f;
inline constexpr float toast_btn_h = 28.0f;
inline constexpr float toast_close = 24.0f;
inline constexpr float toast_bar_h = 2.0f;
inline constexpr float toast_bottom = 24.0f;

// Полоса перемотки
inline constexpr float seek_h = 16.0f;
inline constexpr float seek_track = 4.0f;
inline constexpr float seek_track_active = 6.0f;
inline constexpr float seek_knob = 6.0f;
inline constexpr float seek_chapter_gap = 2.0f; // разрыв полосы между главами

// Громкость
inline constexpr float volume_w = 76.0f;
inline constexpr float tile_volume_w = 72.0f;     // ползунок громкости в полосе поверх кадра «Эфиров»
inline constexpr float tile_volume_min_w = 240.0f; // уже — только кнопка звука без ползунка
inline constexpr float volume_track = 4.0f;
inline constexpr float volume_knob = 5.0f;
inline constexpr float volume_knob_active = 6.0f;
inline constexpr float volume_expand_seconds = 0.15f;

// PiP
inline constexpr float pip_bar_h = 76.0f;     // перемотка и ряд кнопок
inline constexpr float pip_top_h = 48.0f;
inline constexpr float pip_button = 32.0f;    // кнопки PiP: окно от 200×112
inline constexpr float pip_title_min_w = 260.0f;
inline constexpr float pip_seek_buttons_min_w = 300.0f;
inline constexpr float pip_volume_min_w = 360.0f;
inline constexpr float pip_time_min_w = 440.0f;
inline constexpr float pip_volume_w = 80.0f;

// Прозрачность и анимация
inline constexpr float backdrop_panel_alpha = 0.78f; // панели поверх фона комнаты
inline constexpr float backdrop_fade_seconds = 0.35f;
inline constexpr float overlay_fade = 1.5f;   // высота растушёвки подложки над панелью видео (доля панели)
inline constexpr float overlay_idle_seconds = 2.0f;  // управление кадром «Эфиров» скрывается после покоя указателя
inline constexpr float overlay_hide_seconds = 0.2f;  // и гаснет за это время

} // namespace tok

struct fonts_t {
    ImFont* m_regular = nullptr;
    ImFont* m_semibold = nullptr;
};

const palette_t& palette();
config::theme_t current_theme();
void apply_theme(config::theme_t theme, float scale);
// Загружает шрифты в атлас текущего контекста ImGui.
fonts_t load_fonts(ImFontAtlas* atlas, const std::filesystem::path& resource_dir);
const fonts_t& fonts();

ImU32 color(const ImVec4& c, float alpha = 1.0f);
// Непрозрачное смешение цветов палитры (t = 0 — a, t = 1 — b).
ImVec4 mix(const ImVec4& a, const ImVec4& b, float t);
// Приводит цвет ника с площадки к читаемому на фоне текущей темы.
ImVec4 readable_name_color(uint32_t rgb, const palette_t& p);
float scaled(float value);

// Фон комнаты активен: панели становятся полупрозрачными (только для текущего кадра окна).
void set_backdrop_active(bool active);
bool backdrop_active();
ImVec4 panel_color();    // m_panel с учётом полупрозрачности
ImVec4 window_color();   // m_bg с учётом полупрозрачности

// Текстовый логотип: «Pshon» обычным цветом и «Hub» на акцентной плашке.
void draw_logo(float font_size);

// Роли текста: шрифт и размер из шкалы tok::font_*. Снимаются ImGui::PopFont().
enum class text_role_t { screen, section, body, body_strong, meta, tab, tab_strong };
void push_role(text_role_t role);

} // namespace ph::ui
