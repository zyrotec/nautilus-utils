# Copy dialog (PLAN.md §15): the part inside Files. The copy process itself is src/copier/.

cp_launch_lib = static_library('cp-launch',
  'cp_launch.c',
  c_args: ['-DG_LOG_DOMAIN="copy-dialog"'],
  link_with: cw_core_lib,
  dependencies: cw_core_deps + [cc.find_library('dl', required: false)],
  include_directories: [include_directories('.'), cw_inc],
  pic: true,
  gnu_symbol_visibility: 'hidden',
)

cp_feature_lib = static_library('cp-feature',
  'copy_dialog.c',
  'cp_hook.c',
  c_args: ['-DG_LOG_DOMAIN="copy-dialog"',
           '-DCP_LIBEXECDIR="' + (get_option('prefix') / get_option('libexecdir')) + '"']
          + (get_option('debug_driver') ? ['-DCP_DEBUG_DRIVER'] : []),
  link_with: cp_launch_lib,
  dependencies: ext_deps + [gtk_dep, adw_dep],
  include_directories: [include_directories('.'), nu_common_inc, cw_inc],
  pic: true,
  gnu_symbol_visibility: 'hidden',
)
feature_libs += [cp_feature_lib, cp_launch_lib]
