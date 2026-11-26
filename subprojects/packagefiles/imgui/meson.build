project('imgui', 'cpp', version : '1.93.0', license : 'MIT', default_options : ['cpp_std=c++20', 'warning_level=0'])

sdl3_dep = dependency('sdl3', version : '>=3.2.0')
gl_dep = dependency('gl', required : host_machine.system() != 'darwin')
if host_machine.system() == 'darwin'
  gl_dep = dependency('appleframeworks', modules : ['OpenGL'])
endif

imgui_inc = include_directories('.', 'backends')
imgui_lib = static_library('imgui',
  'imgui.cpp', 'imgui_draw.cpp', 'imgui_tables.cpp', 'imgui_widgets.cpp', 'imgui_demo.cpp',
  'backends/imgui_impl_sdl3.cpp', 'backends/imgui_impl_opengl3.cpp',
  cpp_args : ['-DIMGUI_DISABLE_OBSOLETE_FUNCTIONS', '-DIMGUI_USE_WCHAR32'],
  include_directories : imgui_inc,
  dependencies : [sdl3_dep, gl_dep])
imgui_dep = declare_dependency(link_with : imgui_lib, include_directories : imgui_inc,
  compile_args : ['-DIMGUI_DISABLE_OBSOLETE_FUNCTIONS', '-DIMGUI_USE_WCHAR32'],
  dependencies : [sdl3_dep, gl_dep])
