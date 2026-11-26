test_main = static_library('ph_test_main', 'test_main.cpp', dependencies : [doctest_dep])

server_tests = executable('server_tests',
  'test_strings.cpp',
  'test_timeline.cpp',
  'test_clock_sync.cpp',
  'test_drift_controller.cpp',
  'test_codec.cpp',
  'test_room_service.cpp',
  link_with : test_main,
  dependencies : [doctest_dep, room_dep, sync_dep])
test('server_tests', server_tests)

if get_option('client')
  subdir('client')
endif
