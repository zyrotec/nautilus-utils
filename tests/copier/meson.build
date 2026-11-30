cw_test_env = environment()
cw_test_env.set('G_DEBUG', 'fatal-warnings,gc-friendly')
cw_test_env.set('GIO_USE_VFS', 'local')
cw_test_env.set('G_TEST_SRCDIR', meson.current_source_dir())
cw_test_env.set('G_TEST_BUILDDIR', meson.current_build_dir())
cw_test_env.set('LC_ALL', 'en_US.utf8')

test_cw_util = executable('test-cw-util', 'test-cw-util.c',
  link_with: cw_core_lib,
  dependencies: cw_core_deps,
  include_directories: cw_inc,
)
test('cw-util', test_cw_util, env: cw_test_env, protocol: 'tap', args: ['--tap'], suite: 'copier')

test_cw_engine = executable('test-cw-engine', 'test-cw-engine.c',
  link_with: cw_core_lib,
  dependencies: cw_core_deps,
  include_directories: cw_inc,
)
test('cw-engine', test_cw_engine, env: cw_test_env, protocol: 'tap', args: ['--tap'], suite: 'copier', timeout: 300)

test_cw_queue = executable('test-cw-queue', 'test-cw-queue.c',
  link_with: [cw_core_lib, cw_queue_lib],
  dependencies: cw_core_deps,
  include_directories: cw_inc,
)
test('cw-queue', test_cw_queue, env: cw_test_env, protocol: 'tap', args: ['--tap'], suite: 'copier', timeout: 120)
