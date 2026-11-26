client_tests = executable('client_tests',
  'test_sources.cpp',
  'test_config.cpp',
  'test_net.cpp',
  'test_integration.cpp',
  link_with : test_main,
  dependencies : [doctest_dep, sources_dep, player_dep, config_dep, client_core_dep, server_net_dep])
test('client_tests', client_tests, timeout : 120)
