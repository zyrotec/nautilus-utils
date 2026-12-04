/* Feature 8 — Copy dialog (PLAN.md §15): set-up, tear-down, follows the copy-dialog-enabled setting (C1: off by
 * default). The copy process itself is src/copier/. */
#include "copy_dialog.h"

#include "cp_hook.h"
#include "nu_settings.h"

#ifdef CP_DEBUG_DRIVER
#include <adwaita.h>
#include <glib-unix.h>
#include <nautilus-extension.h>
#include <signal.h>
#include <string.h>
#endif

static guint listener;
#ifdef CP_DEBUG_DRIVER
static guint debug_signal_id;
#endif

static void
apply (void)
{
  if (nu_settings_get ()->copy_dialog_enabled)
    cp_hook_install ();
  else
    cp_hook_uninstall ();
}

static void
on_settings_changed (NuChanged changed,
                     gpointer  data)
{
  (void) data;
  if (changed & NU_CHANGED_COPY_DIALOG)
    apply ();
}

#ifdef CP_DEBUG_DRIVER
/* Debug driver (-Ddebug_driver=true builds, tools/smoke-nautilus.sh). Commands (FP_DEBUG_DIR/cmd + SIGUSR2):
 *   cp-dump               "cp dump: on=… helper=…"
 *   cp-select NAME        select NAME in the active tab (only it)
 *   cp-act ACTION         activate view.ACTION on the active tab's view (copy, cut, paste, paste_accel, …) */
static GtkWidget *
debug_find (GtkWidget *w,
            GType      t,
            int        depth)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE (w, t))
    return w;
  if (depth == 0)
    return NULL;
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != NULL; c = gtk_widget_get_next_sibling (c))
    {
      GtkWidget *r = debug_find (c, t, depth - 1);
      if (r != NULL)
        return r;
    }
  return NULL;
}

/* The active tab's NautilusFilesView of the first Files window. Borrowed. */
static GtkWidget *
debug_view (void)
{
  GType wt = g_type_from_name ("NautilusWindow"), ft = g_type_from_name ("NautilusFilesView");
  GListModel *tops = gtk_window_get_toplevels (); /* borrowed */
  for (guint i = 0; wt != 0 && ft != 0 && i < g_list_model_get_n_items (tops); i++)
    {
      g_autoptr (GtkWidget) w = g_list_model_get_item (tops, i);
      if (!G_TYPE_CHECK_INSTANCE_TYPE (w, wt))
        continue;
      g_autoptr (GtkWidget) slot = NULL;
      g_object_get (w, "active-slot", &slot, NULL);
      return slot != NULL ? debug_find (slot, ft, 8) : NULL;
    }
  return NULL;
}

static void
debug_select (const char *name)
{
  GtkWidget *view = debug_view ();
  GType lbt = g_type_from_name ("NautilusListBase");
  GtkWidget *lb = view != NULL && lbt != 0 ? debug_find (view, lbt, 4) : NULL;
  g_autoptr (GObject) model = NULL;
  if (lb != NULL)
    g_object_get (lb, "model", &model, NULL);
  if (model == NULL || !GTK_IS_SELECTION_MODEL (model))
    {
      g_message ("cp select: no view");
      return;
    }
  guint n = g_list_model_get_n_items (G_LIST_MODEL (model));
  gboolean found = FALSE;
  for (guint i = 0; i < n; i++)
    {
      g_autoptr (GObject) item = g_list_model_get_item (G_LIST_MODEL (model), i);
      g_autoptr (GObject) inner = GTK_IS_TREE_LIST_ROW (item) ? gtk_tree_list_row_get_item (GTK_TREE_LIST_ROW (item))
                                                              : g_object_ref (item);
      g_autoptr (GObject) file = NULL;
      if (inner != NULL && g_object_class_find_property (G_OBJECT_GET_CLASS (inner), "file") != NULL)
        g_object_get (inner, "file", &file, NULL);
      g_autofree char *nm = file != NULL ? nautilus_file_info_get_name (NAUTILUS_FILE_INFO (file)) : NULL;
      if (g_strcmp0 (nm, name) == 0)
        {
          gtk_selection_model_select_item (GTK_SELECTION_MODEL (model), i, TRUE);
          found = TRUE;
        }
    }
  g_message ("cp select %s: %s", name, found ? "ok" : "NOT FOUND");
}

static gboolean
on_debug_signal (gpointer data)
{
  (void) data;
  const char *dir = g_getenv ("FP_DEBUG_DIR");
  g_autofree char *path = dir != NULL ? g_build_filename (dir, "cmd", NULL) : NULL;
  g_autofree char *cmd = NULL;
  if (path == NULL || !g_file_get_contents (path, &cmd, NULL, NULL))
    return G_SOURCE_CONTINUE;
  g_strstrip (cmd);
  if (g_str_equal (cmd, "cp-dump"))
    g_message ("cp dump: on=%d helper=%s", cp_hook_active (), cp_hook_helper () != NULL ? cp_hook_helper () : "-");
  else if (g_str_has_prefix (cmd, "cp-select "))
    debug_select (cmd + strlen ("cp-select "));
  else if (g_str_has_prefix (cmd, "cp-act "))
    {
      GtkWidget *view = debug_view ();
      g_autofree char *action = g_strdup_printf ("view.%s", cmd + strlen ("cp-act "));
      g_message ("cp act %s: %s", action,
                 view != NULL && gtk_widget_activate_action (view, action, NULL) ? "ok" : "FAILED");
    }
  return G_SOURCE_CONTINUE;
}
#endif

void
cp_feature_initialize (GTypeModule *module)
{
  (void) module;
  listener = nu_settings_add_listener (on_settings_changed, NULL);
  apply ();
#ifdef CP_DEBUG_DRIVER
  debug_signal_id = g_unix_signal_add (SIGUSR2, on_debug_signal, NULL);
#endif
}

void
cp_feature_shutdown (void)
{
#ifdef CP_DEBUG_DRIVER
  g_clear_handle_id (&debug_signal_id, g_source_remove);
#endif
  nu_settings_remove_listener (listener);
  listener = 0;
  cp_hook_uninstall ();
}

const GType *
cp_feature_list_types (int *num_types)
{
  *num_types = 0;
  return NULL;
}
