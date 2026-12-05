client_tests = executable('client_tests',
  'test_sources.cpp',
  'test_config.cpp',
  'test_net.cpp',
  'test_integration.cpp',
  'test_background.cpp',
  'test_tools.cpp',
  'test_history.cpp',
  '../test_stb_write.cpp',
  link_with : test_main,
  cpp_args : ['-DPH_TEST_HAVE_WEBP'],
  include_directories : [test_inc, include_directories('..')],
  dependencies : [doctest_dep, sources_dep, player_dep, config_dep, client_core_dep, server_net_dep, image_dep, update_dep])
test('client_tests', client_tests, timeout : 120)
