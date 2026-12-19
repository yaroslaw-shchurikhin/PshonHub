test_main = static_library('ph_test_main', 'test_main.cpp', dependencies : [doctest_dep])

webp_test_dep = dependency('libwebp', required : false)
test_args = webp_test_dep.found() ? ['-DPH_TEST_HAVE_WEBP'] : []
test_inc = include_directories('../third_party/stb')

server_tests = executable('server_tests',
  'test_assets.cpp',
  'test_log.cpp',
  'test_stb_write.cpp',
  'test_strings.cpp',
  'test_timeline.cpp',
  'test_clock_sync.cpp',
  'test_drift_controller.cpp',
  'test_codec.cpp',
  'test_room_service.cpp',
  'test_stun.cpp',
  link_with : test_main,
  cpp_args : test_args,
  include_directories : test_inc,
  dependencies : [doctest_dep, room_dep, sync_dep, server_net_dep, webp_test_dep, sdk_verify_dep])
test('server_tests', server_tests)

if get_option('client')
  subdir('client')
endif

if get_option('client') and live_enabled
  live_tests = executable('live_tests',
    'live/test_live.cpp',
    'live/test_live_service.cpp',
    link_with : test_main,
    include_directories : include_directories('..'),
    dependencies : [doctest_dep, live_dep, sdk_verify_dep] + live_client_deps)
  test('live_tests', live_tests)
endif
