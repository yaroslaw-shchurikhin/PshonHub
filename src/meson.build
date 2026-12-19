pshon_core_dep = subproject('pshon-core').get_variable('pshon_core_dep')
src_inc = include_directories('.')

# --- core: доменные типы и утилиты без внешних зависимостей ----------------------
core_lib = static_library('ph_core',
  'core/image_probe.cpp',
  'core/log.cpp',
  'core/strings.cpp',
  include_directories : src_inc,
  dependencies : [threads_dep, pshon_core_dep, sdk_verify_dep])
core_dep = declare_dependency(link_with : core_lib, include_directories : src_inc, dependencies : [threads_dep, pshon_core_dep, sdk_verify_dep])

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

pshon_net_dep = subproject('pshon-net').get_variable('pshon_net_dep')
net_lib = static_library('ph_net',
  'net/address_policy.cpp',
  'net/connect.cpp',
  'net/http_bridge.cpp',
  'net/http_client.cpp',
  'net/sha256.cpp',
  'net/stun.cpp',
  'net/tls.cpp',
  'net/ws_client.cpp',
  cpp_args : asio_args,
  dependencies : [pshon_net_dep, protocol_dep, boost_dep, openssl_dep] + asio_deps + platform_tls_deps)
net_dep = declare_dependency(link_with : net_lib, compile_args : asio_args,
  dependencies : [protocol_dep, boost_dep, openssl_dep] + asio_deps + platform_tls_deps)

# --- server_net: WebSocket/HTTP-транспорт сервера и хранилище ресурсов ------------
server_net_lib = static_library('ph_server_net',
  'server/asset_store.cpp',
  'server/stun_server.cpp',
  'server/ws_server.cpp',
  cpp_args : asio_args,
  dependencies : [room_dep, net_dep])
server_net_dep = declare_dependency(link_with : server_net_lib, compile_args : asio_args,
  dependencies : [room_dep, net_dep])

if get_option('server')
  executable('pshonhub-server',
    'server/main.cpp',
    dependencies : [server_net_dep, sdk_verify_dep],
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
tools_dep = declare_dependency(link_with : tools_lib, dependencies : [net_dep, json_dep])
tools_inc_dep = tools_dep.partial_dependency(compile_args : true, includes : true)

# --- sources: каждый источник — отдельная библиотека -----------------------------
media_dep = declare_dependency(dependencies : [core_dep], include_directories : src_inc)

ytdlp_formats_lib = static_library('ph_source_ytdlp_formats', 'sources/ytdlp_formats.cpp',
  dependencies : [media_dep, json_dep])
ytdlp_formats_dep = declare_dependency(link_with : ytdlp_formats_lib, dependencies : [media_dep, json_dep])

source_chat_common_lib = static_library('ph_source_chat_common', 'sources/chat_common.cpp',
  dependencies : [media_dep])
source_chat_common_dep = declare_dependency(link_with : source_chat_common_lib, dependencies : [media_dep])

source_youtube_lib = static_library('ph_source_youtube',
  'sources/youtube/youtube_source.cpp',
  'sources/youtube/youtube_chat.cpp',
  'sources/youtube/youtube_streamer.cpp',
  dependencies : [ytdlp_formats_dep, tools_inc_dep, net_dep, json_dep, source_chat_common_dep])
source_twitch_lib = static_library('ph_source_twitch',
  'sources/twitch/twitch_source.cpp',
  'sources/twitch/twitch_chat.cpp',
  'sources/twitch/twitch_streamer.cpp',
  dependencies : [ytdlp_formats_dep, tools_inc_dep, net_dep, json_dep, source_chat_common_dep])
source_kick_lib = static_library('ph_source_kick',
  'sources/kick/kick_chat.cpp',
  'sources/kick/kick_streamer.cpp',
  dependencies : [ytdlp_formats_dep, net_dep, source_chat_common_dep])
source_kodik_lib = static_library('ph_source_kodik', 'sources/kodik/kodik_source.cpp',
  dependencies : [media_dep, net_dep, json_dep])
source_kodik_dep = declare_dependency(link_with : source_kodik_lib, dependencies : [media_dep, net_dep, json_dep])
source_web_lib = static_library('ph_source_web', 'sources/web/web_source.cpp',
  dependencies : [ytdlp_formats_dep, tools_inc_dep, net_dep, json_dep, source_kodik_dep])
source_direct_lib = static_library('ph_source_direct', 'sources/direct/direct_source.cpp',
  dependencies : [media_dep])
source_local_lib = static_library('ph_source_local', 'sources/local/local_source.cpp',
  dependencies : [media_dep])
source_live_lib = static_library('ph_source_live', 'sources/live/live_source.cpp',
  dependencies : [media_dep])
sources_dep = declare_dependency(
  link_with : [source_youtube_lib, source_twitch_lib, source_kick_lib, source_kodik_lib, source_web_lib,
    source_direct_lib, source_local_lib, source_live_lib, ytdlp_formats_lib, source_chat_common_lib],
  dependencies : [tools_dep, zlib_dep, media_dep, json_dep])

# --- player: интерфейс и бэкенд libmpv --------------------------------------------
mpv_dep = dependency('mpv', version : '>=0.35')
player_lib = static_library('ph_player_mpv', 'player/mpv_player.cpp',
  dependencies : [media_dep, mpv_dep])
player_dep = declare_dependency(link_with : player_lib, dependencies : [media_dep, mpv_dep])

# --- live: прямые трансляции между участниками (захват ОС, FFmpeg, WebRTC-транспорт) --
# Сеть и кодирование — libdatachannel (подпроект CMake) и FFmpeg; захват — только src/platform/capture.
live_opt = get_option('live')
live_enabled = false
live_dep = disabler()
if not live_opt.disabled()
  av_deps = [
    dependency('libavcodec', version : '>=60', required : live_opt),
    dependency('libavformat', version : '>=60', required : live_opt),
    dependency('libavutil', version : '>=58', required : live_opt),
    dependency('libswscale', version : '>=7', required : live_opt),
    dependency('libswresample', version : '>=4', required : live_opt),
  ]
  cmake_prog = find_program('cmake', required : live_opt)
  av_found = true
  foreach d : av_deps
    av_found = av_found and d.found()
  endforeach
  if av_found and cmake_prog.found()
    cmake = import('cmake')
    ldc_opts = cmake.subproject_options()
    ldc_opts.add_cmake_defines({
      'NO_WEBSOCKET' : true, 'NO_EXAMPLES' : true, 'NO_TESTS' : true,
      'USE_GNUTLS' : false, 'USE_MBEDTLS' : false, 'USE_NICE' : false, 'USE_SYSTEM_JUICE' : false,
      'BUILD_SHARED_LIBS' : false, 'CMAKE_POSITION_INDEPENDENT_CODE' : true,
      'OPENSSL_ROOT_DIR' : openssl_dep.type_name() == 'pkgconfig' ? openssl_dep.get_variable(pkgconfig : 'prefix') : '',
      'CMAKE_POLICY_VERSION_MINIMUM' : '3.5',
    })
    ldc_opts.set_override_option('warning_level', '0')
    # Предупреждения чужого кода (GCC: устаревшие std::atomic_load для shared_ptr) не наши.
    if cpp.get_id() == 'gcc'
      ldc_opts.append_compile_args('cpp', '-Wno-deprecated-declarations', '-Wno-deprecated')
    endif
    ldc_opts.set_override_option('werror', 'false')
    ldc = cmake.subproject('libdatachannel', options : ldc_opts)
    ldc_dep = ldc.dependency('datachannel-static')

    capture_sources = ['platform/capture/capture_test.cpp']
    capture_deps = [core_dep]
    capture_args = []
    if host_system == 'darwin'
      capture_sources += 'platform/capture/capture_macos.mm'
      capture_deps += dependency('appleframeworks', modules : ['Foundation', 'CoreMedia', 'CoreVideo', 'CoreGraphics',
        'VideoToolbox', 'ScreenCaptureKit'])
    elif host_system == 'windows'
      capture_sources += 'platform/capture/capture_windows.cpp'
      capture_deps += [cpp.find_library('d3d11'), cpp.find_library('dxgi'), cpp.find_library('ole32'),
        cpp.find_library('mmdevapi'), cpp.find_library('uuid'), cpp.find_library('gdi32'),
        cpp.find_library('user32')]
    else
      # Всё необязательно: чего нет при сборке, того нет в списке источников.
      capture_sources += 'platform/capture/capture_linux.cpp'
      linux_capture_deps = {
        'XCB' : [dependency('xcb', required : false)],
        'XCB_SHM' : [dependency('xcb-shm', required : false)],
        'XCB_RANDR' : [dependency('xcb-randr', required : false)],
        'XCB_XFIXES' : [dependency('xcb-xfixes', required : false)],
        'PIPEWIRE' : [dependency('libpipewire-0.3', required : false, include_type : 'system')],
        'PORTAL' : [dependency('gio-2.0', required : false), dependency('gio-unix-2.0', required : false)],
        'VAAPI' : [dependency('libva', required : false), dependency('libva-drm', required : false)],
      }
      foreach name, deps : linux_capture_deps
        found = true
        foreach d : deps
          found = found and d.found()
        endforeach
        if found
          capture_args += '-DPH_CAPTURE_' + name + '=1'
          capture_deps += deps
        endif
      endforeach
      summary({'X11 (XCB)' : capture_args.contains('-DPH_CAPTURE_XCB=1'),
        'PipeWire' : capture_args.contains('-DPH_CAPTURE_PIPEWIRE=1'),
        'Portal (GIO)' : capture_args.contains('-DPH_CAPTURE_PORTAL=1'),
        'VA-API' : capture_args.contains('-DPH_CAPTURE_VAAPI=1')}, section : 'Live capture')
    endif
    capture_lib = static_library('ph_capture', capture_sources,
      cpp_args : capture_args,
      objcpp_args : ['-fobjc-arc'],
      include_directories : src_inc,
      dependencies : capture_deps)
    capture_dep = declare_dependency(link_with : capture_lib, include_directories : src_inc,
      dependencies : capture_deps)

    live_lib = static_library('ph_live',
      'live/audio_encoder.cpp',
      'live/bitstream.cpp',
      'live/codec.cpp',
      'live/rate_control.cpp',
      'live/receiver.cpp',
      'live/sender.cpp',
      'live/stream_muxer.cpp',
      'live/transport.cpp',
      'live/video_encoder.cpp',
      dependencies : [media_dep, capture_dep, protocol_dep, ldc_dep, openssl_dep] + av_deps)
    live_dep = declare_dependency(link_with : live_lib, compile_args : ['-DPH_HAVE_LIVE=1'],
      dependencies : [media_dep, capture_dep, protocol_dep, ldc_dep, openssl_dep] + av_deps)
    live_enabled = true
  endif
endif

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
  'client/stream_actions.cpp',
  'client/broadcast_watches.cpp',
  'client/broadcast_layout.cpp',
  'client/room_activity.cpp',
  'client/chat_service.cpp',
  'client/streamer_service.cpp',
  dependencies : [net_dep, room_dep, sync_dep, media_dep])
client_core_dep = declare_dependency(link_with : client_core_lib,
  dependencies : [net_dep, room_dep, sync_dep, media_dep])

# --- live client: трансляции в приложении (захват, отправка, соединения зрителя) ----------
live_client_deps = []
if live_enabled
  live_client_lib = static_library('ph_live_client', 'client/live_service.cpp',
    dependencies : [client_core_dep, live_dep])
  live_client_deps = [declare_dependency(link_with : live_client_lib, dependencies : [client_core_dep, live_dep])]
endif

updater_imgui_dep = subproject('pshon-updater',
  default_options : ['imgui=enabled', 'tests=disabled']).get_variable('pshon_updater_imgui_dep')
updater_dep = subproject('pshon-updater').get_variable('pshon_updater_dep')

update_layout_lib = static_library('ph_update_layout', 'platform/update_layout.cpp',
  include_directories : src_inc,
  dependencies : [updater_dep, sdk_verify_dep])
update_layout_dep = declare_dependency(link_with : update_layout_lib, include_directories : src_inc,
  dependencies : [updater_dep, sdk_verify_dep])

update_lib = static_library('ph_update', 'update/http_client.cpp',
  dependencies : [net_dep, updater_dep])
update_dep = declare_dependency(link_with : update_lib, dependencies : [net_dep, updater_dep, update_layout_dep])

subdir('app')
