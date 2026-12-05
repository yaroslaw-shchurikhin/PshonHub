src_inc = include_directories('.')

# --- core: доменные типы и утилиты без внешних зависимостей ----------------------
core_lib = static_library('ph_core',
  'core/image_probe.cpp',
  'core/log.cpp',
  'core/strings.cpp',
  include_directories : src_inc,
  dependencies : [threads_dep])
core_dep = declare_dependency(link_with : core_lib, include_directories : src_inc, dependencies : [threads_dep])

# --- sync: оценка часов и регулятор рассинхронизации -----------------------------
sync_lib = static_library('ph_sync',
  'sync/clock_sync.cpp',
  'sync/drift_controller.cpp',
  dependencies : [core_dep])
sync_dep = declare_dependency(link_with : sync_lib, dependencies : [core_dep])

# --- protocol: сообщения, кодек, валидация (общий для клиента и сервера) ---------
protocol_lib = static_library('ph_protocol',
  'protocol/codec.cpp',
  dependencies : [core_dep, json_dep])
protocol_dep = declare_dependency(link_with : protocol_lib, dependencies : [core_dep, json_dep])

# --- room: логика сервера комнат без транспорта --------------------------------
room_lib = static_library('ph_room',
  'room/service.cpp',
  'room/crypto_openssl.cpp',
  dependencies : [protocol_dep, openssl_dep])
room_dep = declare_dependency(link_with : room_lib, dependencies : [protocol_dep, openssl_dep])

# --- net: SOCKS5, HTTP-мост для mpv, HTTP(S)-клиент (с защитой от SSRF), WebSocket-клиент
platform_tls_deps = []
if host_system == 'darwin'
  platform_tls_deps += dependency('appleframeworks', modules : ['Security', 'CoreFoundation'])
elif host_system == 'windows'
  platform_tls_deps += cpp.find_library('crypt32')
endif

net_lib = static_library('ph_net',
  'net/address_policy.cpp',
  'net/connect.cpp',
  'net/http_bridge.cpp',
  'net/http_client.cpp',
  'net/sha256.cpp',
  'net/tls.cpp',
  'net/ws_client.cpp',
  cpp_args : asio_args,
  dependencies : [protocol_dep, boost_dep, openssl_dep] + asio_deps + platform_tls_deps)
net_dep = declare_dependency(link_with : net_lib, compile_args : asio_args,
  dependencies : [protocol_dep, boost_dep, openssl_dep] + asio_deps + platform_tls_deps)

# --- server_net: WebSocket/HTTP-транспорт сервера и хранилище ресурсов ------------
server_net_lib = static_library('ph_server_net',
  'server/asset_store.cpp',
  'server/ws_server.cpp',
  cpp_args : asio_args,
  dependencies : [room_dep, net_dep])
server_net_dep = declare_dependency(link_with : server_net_lib, compile_args : asio_args,
  dependencies : [room_dep, net_dep])

if get_option('server')
  executable('pshonhub-server',
    'server/main.cpp',
    dependencies : [server_net_dep],
    install : true)
endif

if not get_option('client')
  subdir_done()
endif

# ================================ Клиент =========================================

# --- tools: запуск процессов, yt-dlp, управление зависимостями --------------------
zlib_dep = dependency('zlib')
tools_lib = static_library('ph_tools',
  'tools/process.cpp',
  'tools/ytdlp.cpp',
  'tools/dependencies.cpp',
  'tools/zip_extract.cpp',
  dependencies : [net_dep, json_dep, zlib_dep])
tools_dep = declare_dependency(link_with : tools_lib, dependencies : [net_dep, json_dep, zlib_dep])

# --- sources: каждый источник — отдельная библиотека -----------------------------
media_dep = declare_dependency(dependencies : [core_dep], include_directories : src_inc)

ytdlp_formats_lib = static_library('ph_source_ytdlp_formats', 'sources/ytdlp_formats.cpp',
  dependencies : [media_dep, json_dep])
ytdlp_formats_dep = declare_dependency(link_with : ytdlp_formats_lib, dependencies : [media_dep, json_dep])

source_youtube_lib = static_library('ph_source_youtube', 'sources/youtube/youtube_source.cpp',
  dependencies : [ytdlp_formats_dep, tools_dep])
source_twitch_lib = static_library('ph_source_twitch', 'sources/twitch/twitch_source.cpp',
  dependencies : [ytdlp_formats_dep, tools_dep])
source_web_lib = static_library('ph_source_web', 'sources/web/web_source.cpp',
  dependencies : [ytdlp_formats_dep, tools_dep])
source_direct_lib = static_library('ph_source_direct', 'sources/direct/direct_source.cpp',
  dependencies : [media_dep])
source_local_lib = static_library('ph_source_local', 'sources/local/local_source.cpp',
  dependencies : [media_dep])
sources_dep = declare_dependency(
  link_with : [source_youtube_lib, source_twitch_lib, source_web_lib, source_direct_lib, source_local_lib, ytdlp_formats_lib],
  dependencies : [tools_dep, media_dep, json_dep])

# --- player: интерфейс и бэкенд libmpv --------------------------------------------
mpv_dep = dependency('mpv', version : '>=0.35')
player_lib = static_library('ph_player_mpv', 'player/mpv_player.cpp',
  dependencies : [media_dep, mpv_dep])
player_dep = declare_dependency(link_with : player_lib, dependencies : [media_dep, mpv_dep])

# --- config ------------------------------------------------------------------------
config_lib = static_library('ph_config', 'config/settings.cpp', dependencies : [core_dep, json_dep])
config_dep = declare_dependency(link_with : config_lib, dependencies : [core_dep, json_dep])

# --- image: декодирование PNG/JPEG/WebP, уменьшение, размытие ---------------------
webp_dep = dependency('libwebp')
stb_inc = include_directories('../third_party/stb')
image_lib = static_library('ph_image', 'image/image.cpp',
  include_directories : [src_inc, stb_inc],
  dependencies : [core_dep, webp_dep])
image_dep = declare_dependency(link_with : image_lib, dependencies : [core_dep, webp_dep])

# --- client core: протокол комнат, синхронизация, контроллер воспроизведения -------
client_core_lib = static_library('ph_client_core',
  'client/asset_service.cpp',
  'client/transport.cpp',
  'client/room_client.cpp',
  'client/media_service.cpp',
  'client/playback_controller.cpp',
  'client/watch_history.cpp',
  dependencies : [net_dep, room_dep, sync_dep, media_dep])
client_core_dep = declare_dependency(link_with : client_core_lib,
  dependencies : [net_dep, room_dep, sync_dep, media_dep])

updater_imgui_dep = dependency('pshon-updater-imgui', fallback : ['pshon-updater', 'pshon_updater_imgui_dep'],
  default_options : ['imgui=enabled', 'tests=disabled'])
updater_dep = dependency('pshon-updater', fallback : ['pshon-updater', 'pshon_updater_dep'])

update_layout_lib = static_library('ph_update_layout', 'platform/update_layout.cpp',
  include_directories : src_inc,
  dependencies : [updater_dep])
update_layout_dep = declare_dependency(link_with : update_layout_lib, include_directories : src_inc,
  dependencies : [updater_dep])

update_lib = static_library('ph_update', 'update/http_client.cpp',
  dependencies : [net_dep, updater_dep])
update_dep = declare_dependency(link_with : update_lib, dependencies : [net_dep, updater_dep, update_layout_dep])

subdir('app')
