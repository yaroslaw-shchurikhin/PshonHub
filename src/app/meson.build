# Диагностическая утилита без GUI (источник -> потоки -> воспроизведение через libmpv).
executable('pshonhub-probe',
  'probe_main.cpp',
  dependencies : [sources_dep, player_dep, net_dep, sdk_verify_dep],
  install : true)

# Проверка прямой трансляции без сервера и окна (захват → кодирование → P2P → декодирование).
if live_enabled
  executable('pshonhub-live-probe',
    'live_probe_main.cpp',
    dependencies : [live_dep, player_dep, sdk_verify_dep],
    install : false)
endif

# --- platform: платформозависимые операции ------------------------------------------
sdl3_dep = dependency('sdl3', version : '>=3.2.0')
platform_sources = ['../platform/platform_common.cpp']
external_dep = subproject('pshon-platform').get_variable('pshon_platform_dep')
platform_deps = [sdl3_dep, core_dep, external_dep]
platform_args = []
if host_system == 'darwin'
  platform_sources += '../platform/platform_macos.mm'
  platform_deps += dependency('appleframeworks', modules : ['Cocoa', 'Carbon'])
elif host_system == 'windows'
  platform_sources += '../platform/platform_windows.cpp'
  platform_deps += cpp.find_library('user32')
else
  platform_sources += '../platform/platform_linux.cpp'
  x11_dep = dependency('x11', required : false)
  if x11_dep.found()
    platform_deps += x11_dep
    platform_args += '-DPH_HAVE_X11'
  endif
endif
platform_lib = static_library('ph_platform', platform_sources,
  cpp_args : platform_args, objcpp_args : platform_args,
  include_directories : src_inc,
  dependencies : platform_deps)
platform_dep = declare_dependency(link_with : platform_lib, dependencies : platform_deps)

# --- ui: Dear ImGui + SDL3 + OpenGL, точка входа клиента ------------------------------
imgui_dep = dependency('imgui', fallback : ['imgui', 'imgui_dep'])
pshon_app_dep = subproject('pshon-app',
  default_options : ['imgui=enabled']).get_variable('pshon_app_imgui_dep')
pshon_ui_dep = subproject('pshon-ui').get_variable('pshon_ui_dep')

client_resources = []
if host_system == 'windows'
  client_resources = import('windows').compile_resources('pshonhub.rc',
    include_directories : include_directories('../../assets/icons'))
endif

client_exe = executable('pshonhub',
  client_resources,
  '../ui/main.cpp',
  '../ui/app.cpp',
  '../ui/gl.cpp',
  '../ui/video_target.cpp',
  '../ui/thumbnails.cpp',
  '../ui/theme.cpp',
  '../ui/widgets.cpp',
  '../ui/main_view.cpp',
  '../ui/settings_view.cpp',
  '../ui/pip_view.cpp',
  '../ui/live_view.cpp',
  '../ui/streamers_view.cpp',
  '../ui/backdrop.cpp',
  '../ui/sound_player.cpp',
  include_directories : [src_inc, stb_inc],
  dependencies : [pshon_app_dep, pshon_ui_dep, sdl3_dep, platform_dep, image_dep, client_core_dep, sources_dep, player_dep, config_dep,
                  update_dep, updater_imgui_dep, sdk_verify_dep] + live_client_deps,
  win_subsystem : 'windows',
  install : true)

updater_link_args = []
if host_system == 'windows' and cpp.get_id() == 'gcc'
  updater_link_args += ['-static']
elif host_system == 'linux'
  updater_link_args += ['-static-libstdc++', '-static-libgcc']
endif
executable('pshonhub-updater',
  'updater_main.cpp',
  dependencies : [update_layout_dep, sdk_verify_dep],
  link_args : updater_link_args,
  install : true)
