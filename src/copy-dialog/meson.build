cp_feature_lib = static_library('cp-feature',
  'cp_spike.c',
  c_args: ['-DG_LOG_DOMAIN="copy-dialog"'],
  dependencies: ext_deps + [gtk_dep, adw_dep],
  include_directories: [include_directories('.'), nu_common_inc],
  pic: true,
  gnu_symbol_visibility: 'hidden',
)
feature_libs += [cp_feature_lib]
