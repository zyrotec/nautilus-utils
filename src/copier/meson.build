# Copy dialog (PLAN.md §15): the copy process "nautilus-utils-copy". Its engine is a GLib/GIO-only library so the
# tests can drive it directly.

zlib_dep = dependency('zlib')
gio_unix_dep = dependency('gio-unix-2.0', version: '>= 2.80')

cw_core_deps = [glib_dep, gobject_dep, gio_dep, gio_unix_dep, zlib_dep, cc.find_library('m', required: false)]
cw_inc = include_directories('.')

cw_core_lib = static_library('cw-core',
  'cw_util.c',
  'cw_engine.c',
  c_args: ['-DG_LOG_DOMAIN="copier"'],
  dependencies: cw_core_deps,
  include_directories: cw_inc,
  pic: true, # also linked into the Files module (job files, src/copy-dialog/)
  gnu_symbol_visibility: 'hidden',
)

cw_queue_lib = static_library('cw-queue',
  'cw_queue.c',
  c_args: ['-DG_LOG_DOMAIN="copier"'],
  link_with: cw_core_lib,
  dependencies: cw_core_deps,
  include_directories: cw_inc,
  gnu_symbol_visibility: 'hidden',
)

# The copy process itself (PLAN.md §15.2). Installed in libexecdir; the extension also finds it next to the
# module in a development build (build/src/copier/nautilus-utils-copy).
cw_app = executable('nautilus-utils-copy',
  'cw_app.c',
  'cw_window.c',
  'cw_card.c',
  'cw_ring.c',
  'cw_graph.c',
  'cw_dialogs.c',
  c_args: ['-DG_LOG_DOMAIN="copier"'],
  link_with: [cw_core_lib, cw_queue_lib],
  dependencies: cw_core_deps + [gtk_dep, adw_dep, cc.find_library('m', required: false)],
  include_directories: cw_inc,
  install: true,
  install_dir: get_option('libexecdir'),
)
