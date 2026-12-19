project('pshonhub', ['cpp'],
  version : '1.5.0',
  license : 'see LICENSES.md',
  meson_version : '>=1.3.0',
  default_options : [
    'cpp_std=c++20',
    'warning_level=3',
    'buildtype=debugoptimized',
    'b_ndebug=if-release',
  ])

python_prog = import('python').find_installation()
if get_option('verify_sdk')
  run_command(python_prog, files('verify_sdk.py'), 'subprojects', check: true)
  sdk_verify = custom_target('verify_sdk',
    output : 'pshon_sdk_verified.stamp',
    command : [python_prog, files('verify_sdk.py'), 'subprojects', '--stamp', '@OUTPUT@'],
    build_always_stale : true,
    build_by_default : true)
  sdk_verify_dep = declare_dependency(sources : sdk_verify)
else
  if get_option('buildtype') == 'release'
    error('verify_sdk cannot be disabled for release builds')
  endif
  warning('verify_sdk is disabled; build output is marked unverified')
  run_command(python_prog, files('verify_sdk.py'), 'subprojects', '--mark-unverified', meson.project_build_root(), check: true)
  sdk_verify_dep = declare_dependency()
endif

cpp = meson.get_compiler('cpp')
host_system = host_machine.system()

if host_system == 'darwin'
  add_languages('objcpp', native : false)
endif

if cpp.get_id() == 'gcc'
  # Известные ложные срабатывания GCC на кадрах корутин Boost.Asio.
  add_project_arguments(cpp.get_supported_arguments(['-Wno-mismatched-new-delete', '-Wno-maybe-uninitialized']),
    language : 'cpp')
endif

add_project_arguments(cpp.get_supported_arguments([
  '-Wno-missing-field-initializers',
  '-Wno-nested-anon-types',
  '-Wno-gnu-anonymous-struct',
]), language : 'cpp')

# Версия приложения для журналов и «О программе» — из project(), чтобы не расходилась с пакетами.
add_project_arguments('-DPH_APP_VERSION="' + meson.project_version() + '"', language : 'cpp')
add_project_arguments('-DPH_UPDATE_REPO="' + get_option('update_repo') + '"', language : 'cpp')

if host_system == 'windows'
  add_project_arguments('-D_WIN32_WINNT=0x0A00', '-DNOMINMAX', '-DWIN32_LEAN_AND_MEAN', language : 'cpp')
  if cpp.get_id() == 'msvc'
    add_project_arguments('/utf-8', '/bigobj', '/Zc:__cplusplus', language : 'cpp')
  endif
endif

# --- Общие зависимости ---------------------------------------------------------
json_dep = dependency('nlohmann_json', version : '>=3.11', fallback : ['nlohmann_json', 'nlohmann_json_dep'])
threads_dep = dependency('threads')
# Серверу достаточно заголовочных Asio/Beast; клиенту нужен Boost.Process v2 по пути
# boost/process/*.hpp (стал основным в Boost 1.88).
if get_option('client')
  boost_dep = dependency('boost', version : '>=1.88', modules : ['process', 'filesystem'])
else
  boost_dep = dependency('boost', version : '>=1.81')
endif
openssl_dep = dependency('openssl', version : '>=3.0')

asio_args = ['-DBOOST_ASIO_NO_DEPRECATED']
if host_system == 'windows'
  asio_deps = [cpp.find_library('ws2_32'), cpp.find_library('mswsock'), cpp.find_library('crypt32'), cpp.find_library('bcrypt')]
else
  asio_deps = []
endif

doctest_dep = dependency('doctest', required : get_option('tests'), fallback : ['doctest', 'doctest_dep'])

subdir('src')

if get_option('tests')
  subdir('tests')
endif
