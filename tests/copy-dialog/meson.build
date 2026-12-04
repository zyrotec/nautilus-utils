cp_test_env = environment()
cp_test_env.set('G_DEBUG', 'fatal-warnings,gc-friendly')
cp_test_env.set('GIO_USE_VFS', 'local')
cp_test_env.set('G_TEST_BUILDDIR', meson.current_build_dir())

test_cp_launch = executable('test-cp-launch', 'test-cp-launch.c',
  link_with: [cp_launch_lib, cw_core_lib],
  dependencies: cw_core_deps,
  include_directories: [include_directories('../../src/copy-dialog'), cw_inc],
)
test('cp-launch', test_cp_launch, env: cp_test_env, protocol: 'tap', args: ['--tap'], suite: 'copy-dialog')
