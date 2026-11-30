/* Copy dialog Phase 0 spike (PLAN.md §15). Inert unless NU_CP_SPIKE=1 and GSETTINGS_BACKEND=memory.
 * Self-driving: copies one file with Files' own "view.copy", then activates Files' paste / copy-to / move-to
 * actions with and without interception, and logs what it finds. Removed after Phase 0. */
#include "cp_spike.h"

#include <adwaita.h>
#include <string.h>

static guint activate_sig;
static gulong hook_id;
static gboolean intercept;
static GWeakRef view_ref;
static char *dir;

static GtkWidget *
find_type (GtkWidget *w, GType t, int depth)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE (w, t))
    return w;
  if (depth == 0)
    return NULL;
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != NULL; c = gtk_widget_get_next_sibling (c))
    {
      GtkWidget *r = find_type (c, t, depth - 1);
      if (r != NULL)
        return r;
    }
  return NULL;
}

typedef struct { GAction *action; gpointer data; } Unblock;

static gboolean
unblock (gpointer p)
{
  Unblock *u = p;
  guint n = g_signal_handlers_unblock_matched (u->action, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA, activate_sig, 0,
                                               NULL, NULL, u->data);
  g_message ("cp spike: unblocked %u handler(s) of %s", n, g_action_get_name (u->action));
  g_object_unref (u->action);
  g_free (u);
  return G_SOURCE_REMOVE;
}

static gboolean
on_activate (GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
  (void) n;
  (void) data;
  GAction *action = g_value_get_object (&values[0]);
  g_autoptr (GtkWidget) view = g_weak_ref_get (&view_ref);
  gulong h = view != NULL ? g_signal_handler_find (action, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA, hint->signal_id,
                                                   0, NULL, NULL, view) : 0;
  g_message ("cp spike: activate \"%s\" (handler with data = the files view: %s)", g_action_get_name (action),
             h != 0 ? "yes" : "no");
  const char *name = g_action_get_name (action);
  if (intercept && h != 0 && (g_str_has_prefix (name, "paste") || g_str_equal (name, "copy-to") ||
                              g_str_equal (name, "move-to")))
    {
      guint b = g_signal_handlers_block_matched (action, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA, hint->signal_id, 0,
                                                 NULL, NULL, view);
      g_message ("cp spike: INTERCEPTED %s (blocked %u)", name, b);
      Unblock *u = g_new0 (Unblock, 1);
      u->action = g_object_ref (action);
      u->data = view;
      g_idle_add_full (G_PRIORITY_HIGH, unblock, u, NULL);
    }
  return TRUE;
}

G_GNUC_UNUSED static void
on_spliced (GObject *src, GAsyncResult *res, gpointer data)
{
  g_autofree char *mime = data;
  g_output_stream_splice_finish (G_OUTPUT_STREAM (src), res, NULL);
  gsize len = g_memory_output_stream_get_data_size (G_MEMORY_OUTPUT_STREAM (src));
  g_autofree char *text = g_strndup (g_memory_output_stream_get_data (G_MEMORY_OUTPUT_STREAM (src)), len);
  g_message ("cp spike: clipboard %s = [%s]", mime, text);
  g_object_unref (src);
}

G_GNUC_UNUSED static void
on_read (GObject *src, GAsyncResult *res, gpointer data)
{
  (void) data;
  const char *mime = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GInputStream) in = gdk_clipboard_read_finish (GDK_CLIPBOARD (src), res, &mime, &error);
  if (in == NULL)
    {
      g_message ("cp spike: clipboard read failed: %s", error->message);
      return;
    }
  GOutputStream *out = g_memory_output_stream_new_resizable (); /* freed in on_spliced */
  g_output_stream_splice_async (out, in, G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                G_PRIORITY_DEFAULT, NULL, on_spliced, g_strdup (mime));
}

static void
on_value (GObject *src, GAsyncResult *res, gpointer data)
{
  (void) data;
  g_autoptr (GError) error = NULL;
  const GValue *v = gdk_clipboard_read_value_finish (GDK_CLIPBOARD (src), res, &error);
  if (v == NULL)
    g_message ("cp spike: value read failed: %s", error->message);
  else if (G_VALUE_HOLDS_STRING (v))
    g_message ("cp spike: clipboard string value = [%s]", g_value_get_string (v));
  else if (G_VALUE_HOLDS (v, GDK_TYPE_FILE_LIST))
    {
      GSList *l = gdk_file_list_get_files (g_value_get_boxed (v)); /* container ours */
      g_message ("cp spike: clipboard file list: %u file(s), first %s", g_slist_length (l),
                 l != NULL ? g_file_peek_path (l->data) : "-");
      g_slist_free (l);
    }
}

static int step;

static gboolean
drive (gpointer data)
{
  (void) data;
  g_autoptr (GtkWidget) view = g_weak_ref_get (&view_ref);
  GtkApplication *app = GTK_APPLICATION (g_application_get_default ());
  g_autofree char *copy = g_build_filename (dir, "a (Copy).txt", NULL);
  switch (step++)
    {
    case 0:
      {
        GType wt = g_type_from_name ("NautilusWindow");
        GListModel *tops = gtk_window_get_toplevels (); /* borrowed */
        for (guint i = 0; i < g_list_model_get_n_items (tops) && view == NULL; i++)
          {
            g_autoptr (GtkWidget) w = g_list_model_get_item (tops, i);
            if (wt == 0 || !G_TYPE_CHECK_INSTANCE_TYPE (w, wt))
              continue;
            g_autoptr (GtkWidget) slot = NULL;
            g_object_get (w, "active-slot", &slot, NULL);
            GType ft = g_type_from_name ("NautilusFilesView");
            GtkWidget *fvw = slot != NULL && ft != 0 ? find_type (slot, ft, 8) : NULL;
            if (fvw != NULL)
              {
                g_weak_ref_set (&view_ref, fvw);
                view = g_object_ref (fvw);
              }
          }
        g_message ("cp spike: files view %s", view != NULL ? "found" : "NOT found");
        for (const char *const *a = (const char *const[]) { "view.paste", "view.paste_accel", "view.paste-into",
                                                            "view.copy", "view.cut", "view.copy-to", "view.move-to",
                                                            NULL }; *a; a++)
          {
            g_auto (GStrv) accels = gtk_application_get_accels_for_action (app, *a);
            g_autofree char *j = g_strjoinv (" ", accels);
            g_message ("cp spike: accels %s = [%s]", *a, j);
          }
        for (const char *const *k = (const char *const[]) { "<Control>v", "<Control>c", "<Control>x",
                                                            "<Shift>Insert", NULL }; *k; k++)
          {
            g_auto (GStrv) acts = gtk_application_get_actions_for_accel (app, *k);
            g_autofree char *j = g_strjoinv (" ", acts);
            g_message ("cp spike: actions for %s = [%s]", *k, j);
          }
        /* Select a.txt */
        GType lbt = g_type_from_name ("NautilusListBase");
        GtkWidget *lb = view != NULL && lbt != 0 ? find_type (view, lbt, 4) : NULL;
        g_autoptr (GtkSelectionModel) model = NULL;
        if (lb != NULL)
          g_object_get (lb, "model", &model, NULL);
        guint n = model != NULL ? g_list_model_get_n_items (G_LIST_MODEL (model)) : 0;
        for (guint i = 0; i < n; i++)
          {
            g_autoptr (GObject) item = g_list_model_get_item (G_LIST_MODEL (model), i);
            g_autoptr (GObject) inner = GTK_IS_TREE_LIST_ROW (item) ? gtk_tree_list_row_get_item (GTK_TREE_LIST_ROW (item))
                                                                    : g_object_ref (item);
            g_autoptr (GObject) file = NULL;
            g_object_get (inner, "file", &file, NULL);
            g_autofree char *nm = file != NULL ? nautilus_file_info_get_name (NAUTILUS_FILE_INFO (file)) : NULL;
            if (g_strcmp0 (nm, "a.txt") == 0)
              gtk_selection_model_select_item (model, i, TRUE);
          }
        g_message ("cp spike: %u items, selected a.txt", n);
        /* Shortcuts that name our actions, on the view and its ancestors */
        for (GtkWidget *w = view; w != NULL; w = gtk_widget_get_parent (w))
          {
            g_autoptr (GListModel) ctrls = gtk_widget_observe_controllers (w);
            for (guint i = 0; i < g_list_model_get_n_items (ctrls); i++)
              {
                g_autoptr (GObject) c = g_list_model_get_item (ctrls, i);
                if (!GTK_IS_SHORTCUT_CONTROLLER (c))
                  continue;
                for (guint k = 0; k < g_list_model_get_n_items (G_LIST_MODEL (c)); k++)
                  {
                    g_autoptr (GtkShortcut) sc = g_list_model_get_item (G_LIST_MODEL (c), k);
                    GtkShortcutAction *a = gtk_shortcut_get_action (sc);
                    g_autofree char *trig = gtk_shortcut_trigger_to_string (gtk_shortcut_get_trigger (sc));
                    g_autofree char *act = gtk_shortcut_action_to_string (a);
                    if (strstr (act, "paste") || strstr (act, "copy") || strstr (act, "cut") || strstr (act, "move"))
                      g_message ("cp spike: shortcut on %s: %s → %s", G_OBJECT_TYPE_NAME (w), trig, act);
                  }
              }
          }
        break;
      }
    case 1:
      g_message ("cp spike: view.copy → %d", view != NULL && gtk_widget_activate_action (view, "view.copy", NULL));
      break;
    case 2:
      {
        GdkClipboard *cb = gtk_widget_get_clipboard (view);
        g_autofree char *f = gdk_content_formats_to_string (gdk_clipboard_get_formats (cb));
        g_message ("cp spike: clipboard local=%d formats=%s", gdk_clipboard_is_local (cb), f);
        gdk_clipboard_read_value_async (cb, G_TYPE_STRING, G_PRIORITY_DEFAULT, NULL, on_value, NULL);
        gdk_clipboard_read_value_async (cb, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, NULL, on_value, NULL);
        break;
      }
    case 3:
      intercept = TRUE;
      g_message ("cp spike: view.paste (intercept) → %d", gtk_widget_activate_action (view, "view.paste", NULL));
      g_message ("cp spike: view.paste_accel (intercept) → %d",
                 gtk_widget_activate_action (view, "view.paste_accel", NULL));
      break;
    case 6:
      g_message ("cp spike: after intercepted pastes, copy exists: %d", g_file_test (copy, G_FILE_TEST_EXISTS));
      intercept = FALSE;
      g_message ("cp spike: view.paste (pass-through) → %d", gtk_widget_activate_action (view, "view.paste", NULL));
      break;
    case 9:
      g_message ("cp spike: after pass-through paste, copy exists: %d", g_file_test (copy, G_FILE_TEST_EXISTS));
      intercept = TRUE;
      g_message ("cp spike: view.copy-to (intercept) → %d", gtk_widget_activate_action (view, "view.copy-to", NULL));
      g_message ("cp spike: view.move-to (intercept) → %d", gtk_widget_activate_action (view, "view.move-to", NULL));
      break;
    case 10:
      {
        GListModel *tops = gtk_window_get_toplevels ();
        g_message ("cp spike: toplevels after copy-to/move-to: %u (a Files chooser would add one)",
                   g_list_model_get_n_items (tops));
        g_message ("cp spike: done");
        return G_SOURCE_REMOVE;
      }
    default:
      break;
    }
  return G_SOURCE_CONTINUE;
}

void
cp_spike_initialize (void)
{
  if (g_strcmp0 (g_getenv ("NU_CP_SPIKE"), "1") != 0 || g_strcmp0 (g_getenv ("GSETTINGS_BACKEND"), "memory") != 0)
    return;
  dir = g_strdup (g_getenv ("NU_CP_SPIKE_DIR"));
  activate_sig = g_signal_lookup ("activate", G_TYPE_SIMPLE_ACTION);
  hook_id = g_signal_add_emission_hook (activate_sig, 0, on_activate, NULL, NULL);
  g_weak_ref_init (&view_ref, NULL);
  g_timeout_add (1000, drive, NULL);
  g_message ("cp spike: armed");
}
