# Лицензии

Все права на оригинальный код PshonHub сохраняются за его правообладателем.
Репозиторий доступен публично. Проект предназначен для личного некоммерческого использования
владельцем и его знакомыми. Открытая лицензия на оригинальный код не предоставляется.
Условия лицензий стороннего кода и ресурсов сохраняются.

## Сторонние компоненты в репозитории

| Компонент | Путь | Лицензия |
|---|---|---|
| stb_image, stb_image_write | `third_party/stb/` | public domain / MIT (на выбор, текст в файлах) |
| Inter | `assets/fonts/` | SIL Open Font License 1.1 (`assets/fonts/Inter-LICENSE.txt`) |
| Геометрия иконок Lucide 0.468.0 (контуры перенесены в `src/ui/widgets.cpp`) | `src/ui/widgets.cpp` | ISC (`docs/design/pshonhub-0.6/lucide-license.txt`); часть контуров восходит к Feather (MIT) |

## Подпроекты и внешние зависимости

Dear ImGui (MIT), doctest (MIT), SDL3 (zlib), libmpv (GPLv2+/LGPLv2.1+), FFmpeg (LGPL/GPL), Boost (BSL-1.0),
OpenSSL (Apache-2.0), nlohmann/json (MIT), pshon-updater (MIT), miniz (MIT), yt-dlp (Unlicense), deno (MIT). Подробности — `docs/dependencies.md`.

Пять модулей-кандидатов PshonKit (`pshon-core`, `pshon-platform`, `pshon-ui`, `pshon-app`, `pshon-net`) поставляются локальными архивами с контрольными суммами в `subprojects/packagefiles/`; отдельная лицензия на их распространение владельцем ещё не выбрана. Подробности и ревизии — в `docs/dependencies.md`.


Тексты для libdatachannel, его зависимостей, Lucide и других компонентов хранятся в
[`third_party/notices/`](third_party/notices/) и копируются в каталог `licenses` клиентского пакета.
Исходники MPL-компонентов можно восстановить из закреплённого libdatachannel 0.25.0, его подмодулей и
[патчей сборки](subprojects/packagefiles/libdatachannel/). Точную ревизию PshonHub с этими входами нужно
указать вместе с архивом.

Типовые клиентские сборки с GPL-конфигурацией libmpv/FFmpeg несовместимы с выбранными условиями
передачи бинарного клиента. Пакеты с этими библиотеками используются для локальных испытаний.
До передачи пакетов нужно собрать совместимую конфигурацию, проверить все фактически включённые
библиотеки и инструменты и предоставить их полные уведомления и соответствующие исходники там,
где этого требует лицензия. Полные тексты и атрибуции динамических зависимостей зависят от состава пакета.
См. [FFmpeg](https://ffmpeg.org/legal.html) и [mpv](https://github.com/mpv-player/mpv/blob/master/Copyright).
