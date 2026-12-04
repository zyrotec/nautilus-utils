/* Copy dialog hook (PLAN.md §15.2, findings §15.5). See cp_hook.h.
 *
 * Nautilus internals used (all looked up by name, no private headers):
 *   - NautilusWindow (toplevels) → NautilusFilesView widgets in it; the "view" action group of a files view whose
 *     GSimpleActions "paste", "paste_accel", "paste-into", "copy-to", "move-to", "cut" and "copy" are connected
 *     with the view as user data (Phase 0: menus and shortcuts all go through them).
 *   - NautilusWindowSlot (an ancestor of the view): "location" (GFile).
 *   - NautilusFilesView → NautilusListBase:model, a GtkSelectionModel of GtkTreeListRow → NautilusViewItem
 *     with "file", a NautilusFile (public NautilusFileInfo).
 *
 * How it takes over: one emission hook on GSimpleAction::activate. For an action of a Files view that we handle,
 * the view's own handler is blocked for this one emission (unblocked from a high-priority idle right after) and we
 * do the work instead. Anything we don't handle (other clipboard contents, special locations, no copy process)
 * goes through untouched. Off = the hook is removed; nothing of Files is changed. */
#include "cp_hook.h"

#include <adwaita.h>
#include <nautilus-extension.h>
#include <string.h>

#include "cp_launch.h"

#ifndef CP_LIBEXECDIR
#define CP_LIBEXECDIR "/usr/libexec"
#endif

#define MAX_DEPTH  48 /* how deep to look for the tabs' slots in a window */
#define SLOT_DEPTH 10 /* ... and for the files view inside a slot */
#define PASTE_TIMEOUT_S 10 /* how long a paste waits for another app's clipboard */

typedef enum
{
  ACT_NONE,
  ACT_PASTE,      /* paste, paste_accel: into the view's folder */
  ACT_PASTE_INTO, /* into the selected folder */
  ACT_COPY_TO,
  ACT_MOVE_TO,
  ACT_CUT,        /* only noted: cut = the next paste moves */
  ACT_COPY,
} Act;

/* A handler of Files blocked for one emission. */
typedef struct
{
  GAction *action; /* owned ref */
  gpointer view;   /* the handler's user data (only compared, never dereferenced) */
} Unblock;

typedef struct
{
  gulong     hook_id;
  guint      sig;           /* GSimpleAction::activate */
  GType      window_type, slot_type, files_view_type, list_base_type;
  char      *helper;        /* owned: the copy process, or NULL */
  GPtrArray *unblocks;      /* owned (Unblock*): waiting for their idle */
  guint      unblock_id;    /* the idle, or 0 */
  GPtrArray *ops;           /* owned (GCancellable*): our pending clipboard reads and choosers */
  GWeakRef   clip_provider; /* the clipboard content Files set at the last Cut / Copy */
  gboolean   clip_cut;      /* … and whether it was Cut */
  GWeakRef   clip_view;     /* the view whose Cut / Copy we are waiting to see the result of */
  gboolean   clip_pending_cut;
  guint      clip_id;       /* idle reading the clipboard after Cut / Copy, or 0 */
  gboolean   passing;       /* we are running Files' own action ourselves (fallback): don't intercept */
} CpHook;

static CpHook *hk; /* NULL while off */

/* ---- Lookups ------------------------------------------------------------------------------------------------ */

static void
resolve_types (void)
{
  if (hk->window_type == 0)
    hk->window_type = g_type_from_name ("NautilusWindow");
  if (hk->slot_type == 0)
    hk->slot_type = g_type_from_name ("NautilusWindowSlot");
  if (hk->files_view_type == 0)
    hk->files_view_type = g_type_from_name ("NautilusFilesView");
  if (hk->list_base_type == 0)
    hk->list_base_type = g_type_from_name ("NautilusListBase");
}

static Act
act_for (const char *name)
{
  static const struct
  {
    const char *name;
    Act         act;
  } map[] = {
    { "paste", ACT_PASTE },     { "paste_accel", ACT_PASTE }, { "paste-into", ACT_PASTE_INTO },
    { "copy-to", ACT_COPY_TO }, { "move-to", ACT_MOVE_TO },   { "cut", ACT_CUT },
    { "copy", ACT_COPY },
  };
  for (guint i = 0; i < G_N_ELEMENTS (map); i++)
    if (g_strcmp0 (name, map[i].name) == 0)
      return map[i].act;
  return ACT_NONE;
}

/* The NautilusFilesView under @w whose handler of @action is connected, or NULL. The window's tree is deep (Files'
 * own boxes plus the details pane / Git bar column around the tabs): look for the tabs' slots far down, then for the
 * view only a little further inside a slot; never descend into a view (its cells). Borrowed. */
static GtkWidget *
find_owner (GtkWidget *w,
            GAction   *action,
            int        depth)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE (w, hk->files_view_type))
    return g_signal_handler_find (action, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA, hk->sig, 0, NULL, NULL, w) != 0
             ? w
             : NULL;
  if (depth == 0)
    return NULL;
  if (hk->slot_type != 0 && G_TYPE_CHECK_INSTANCE_TYPE (w, hk->slot_type))
    depth = MIN (depth, SLOT_DEPTH);
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != NULL; c = gtk_widget_get_next_sibling (c))
    {
      GtkWidget *r = find_owner (c, action, depth - 1);
      if (r != NULL)
        return r;
    }
  return NULL;
}

/* The Files view @action belongs to, or NULL (not one of Files' views). Borrowed. */
static GtkWidget *
owner_view (GAction *action)
{
  resolve_types ();
  if (hk->window_type == 0 || hk->files_view_type == 0)
    return NULL;
  GListModel *tops = gtk_window_get_toplevels (); /* borrowed: never unref (PLAN.md §14.5.7) */
  for (guint i = 0; i < g_list_model_get_n_items (tops); i++)
    {
      g_autoptr (GtkWidget) w = g_list_model_get_item (tops, i);
      if (!G_TYPE_CHECK_INSTANCE_TYPE (w, hk->window_type))
        continue;
      GtkWidget *v = find_owner (w, action, MAX_DEPTH);
      if (v != NULL)
        return v;
    }
  return NULL;
}

/* The folder @view shows (new ref) or NULL. */
static GFile *
view_location (GtkWidget *view)
{
  GtkWidget *slot = hk->slot_type != 0 ? gtk_widget_get_ancestor (view, hk->slot_type) : NULL;
  if (slot == NULL || g_object_class_find_property (G_OBJECT_GET_CLASS (slot), "location") == NULL)
    return NULL;
  GFile *location = NULL;
  g_object_get (slot, "location", &location, NULL);
  return location;
}

static GtkWidget *
find_type (GtkWidget *w,
           GType      t,
           int        depth)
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

/* The selected items of @view (new array of GFile refs; empty if unknown). */
static GPtrArray *
view_selection (GtkWidget *view)
{
  GPtrArray *files = g_ptr_array_new_with_free_func (g_object_unref);
  GtkWidget *lb = hk->list_base_type != 0 ? find_type (view, hk->list_base_type, 4) : NULL;
  if (lb == NULL || g_object_class_find_property (G_OBJECT_GET_CLASS (lb), "model") == NULL)
    return files;
  g_autoptr (GObject) model = NULL;
  g_object_get (lb, "model", &model, NULL);
  if (model == NULL || !GTK_IS_SELECTION_MODEL (model))
    return files;
  g_autoptr (GtkBitset) set = gtk_selection_model_get_selection (GTK_SELECTION_MODEL (model));
  GtkBitsetIter iter;
  guint pos = 0;
  for (gboolean ok = gtk_bitset_iter_init_first (&iter, set, &pos); ok; ok = gtk_bitset_iter_next (&iter, &pos))
    {
      g_autoptr (GObject) item = g_list_model_get_item (G_LIST_MODEL (model), pos);
      g_autoptr (GObject) inner = GTK_IS_TREE_LIST_ROW (item) ? gtk_tree_list_row_get_item (GTK_TREE_LIST_ROW (item))
                                                              : (item != NULL ? g_object_ref (item) : NULL);
      if (inner == NULL || g_object_class_find_property (G_OBJECT_GET_CLASS (inner), "file") == NULL)
        continue;
      g_autoptr (GObject) file = NULL;
      g_object_get (inner, "file", &file, NULL);
      if (file != NULL && NAUTILUS_IS_FILE_INFO (file))
        g_ptr_array_add (files, nautilus_file_info_get_location (NAUTILUS_FILE_INFO (file)));
    }
  return files;
}

/* Locations we leave to Files: its virtual folders (Trash, Recent, Starred, Search, Network, Other Locations),
 * burning, admin:// (needs Files' own authorization) and archives opened as folders. */
static gboolean
plain_location (GFile *f)
{
  static const char *const special[] = { "trash", "recent", "starred", "x-nautilus-search", "x-nautilus-desktop",
                                         "network", "computer", "other-locations", "burn", "admin", "archive",
                                         NULL };
  g_autofree char *scheme = f != NULL ? g_file_get_uri_scheme (f) : NULL;
  return scheme != NULL && !g_strv_contains (special, scheme);
}

static gboolean
plain_locations (GPtrArray *files)
{
  if (files->len == 0)
    return FALSE;
  for (guint i = 0; i < files->len; i++)
    if (!plain_location (files->pdata[i]))
      return FALSE;
  return TRUE;
}

static gboolean
clipboard_has_files (GdkClipboard *cb)
{
  GdkContentFormats *f = gdk_clipboard_get_formats (cb); /* borrowed */
  return gdk_content_formats_contain_gtype (f, GDK_TYPE_FILE_LIST) ||
         gdk_content_formats_contain_mime_type (f, "x-special/gnome-copied-files") ||
         gdk_content_formats_contain_mime_type (f, "text/uri-list");
}

/* ---- Blocking Files' handler for one emission ---------------------------------------------------------------- */

static void
unblock_one (Unblock *u)
{
  g_signal_handlers_unblock_matched (u->action, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA, hk->sig, 0, NULL, NULL,
                                     u->view);
  g_object_unref (u->action);
  g_free (u);
}

static gboolean
unblock_all (gpointer data)
{
  (void) data;
  hk->unblock_id = 0;
  while (hk->unblocks->len > 0)
    unblock_one (g_ptr_array_steal_index (hk->unblocks, hk->unblocks->len - 1));
  return G_SOURCE_REMOVE;
}

/* Stops @view's own handler of @action for the emission in progress. */
static void
take_over (GAction   *action,
           GtkWidget *view)
{
  if (g_signal_handlers_block_matched (action, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA, hk->sig, 0, NULL, NULL, view) ==
      0)
    return;
  Unblock *u = g_new0 (Unblock, 1); /* freed in unblock_one */
  u->action = g_object_ref (action);
  u->view = view;
  g_ptr_array_add (hk->unblocks, u);
  if (hk->unblock_id == 0)
    hk->unblock_id = g_idle_add_full (G_PRIORITY_HIGH, unblock_all, NULL, NULL); /* runs after this emission */
}

/* ---- Pending operations (clipboard reads, folder choosers) --------------------------------------------------- */

typedef struct
{
  GWeakRef      view;        /* the NautilusFilesView */
  Act           act;
  GFile        *dest;        /* owned, may be NULL (chooser) */
  GPtrArray    *sources;     /* owned (GFile*), may be NULL (clipboard) */
  gboolean      cut;
  GCancellable *cancellable; /* owned; also in hk->ops while pending */
  guint         timeout_id;  /* gives up on a clipboard that doesn't answer, or 0 */
} Op;

static Op *
op_new (GtkWidget *view,
        Act        act)
{
  Op *op = g_new0 (Op, 1); /* freed with op_free */
  g_weak_ref_init (&op->view, view);
  op->act = act;
  op->cancellable = g_cancellable_new ();
  g_ptr_array_add (hk->ops, g_object_ref (op->cancellable));
  return op;
}

static void
op_free (Op *op)
{
  if (hk != NULL)
    g_ptr_array_remove (hk->ops, op->cancellable);
  g_clear_handle_id (&op->timeout_id, g_source_remove);
  g_weak_ref_clear (&op->view);
  g_clear_object (&op->dest);
  g_clear_pointer (&op->sources, g_ptr_array_unref);
  g_clear_object (&op->cancellable);
  g_free (op);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Op, op_free)

/* Runs Files' own action after all (we couldn't do it): the fallback for a paste whose copy process didn't start. */
static void
run_files_action (GtkWidget *view,
                  const char *action)
{
  if (hk == NULL)
    return;
  hk->passing = TRUE;
  gtk_widget_activate_action (view, action, NULL);
  hk->passing = FALSE;
}

typedef struct
{
  GWeakRef view;
  Act      act;
  gboolean cut;
  GWeakRef provider; /* the clipboard content that was pasted (cleared after a cut, as Files does) */
} Launched;

static void
launched_free (gpointer p)
{
  Launched *l = p;
  g_weak_ref_clear (&l->view);
  g_weak_ref_clear (&l->provider);
  g_free (l);
}

static void
on_launched (gboolean ok,
             gpointer data)
{
  Launched *l = data;
  g_autoptr (GtkWidget) view = g_weak_ref_get (&l->view);
  if (hk == NULL || view == NULL)
    return;
  if (!ok && (l->act == ACT_PASTE || l->act == ACT_PASTE_INTO))
    {
      run_files_action (view, l->act == ACT_PASTE ? "view.paste" : "view.paste-into");
      return;
    }
  if (ok && l->cut)
    {
      GdkClipboard *cb = gtk_widget_get_clipboard (view);
      g_autoptr (GdkContentProvider) was = g_weak_ref_get (&l->provider);
      if (was == NULL || gdk_clipboard_get_content (cb) == was)
        gdk_clipboard_set_content (cb, NULL);
    }
}

/* Hands @op's job to the copy process. */
static void
op_launch (Op *op)
{
  g_autoptr (GtkWidget) view = g_weak_ref_get (&op->view);
  if (hk == NULL || hk->helper == NULL || view == NULL || op->dest == NULL || op->sources == NULL ||
      op->sources->len == 0)
    {
      g_debug ("nothing to copy (%u item(s) read from the clipboard)", op->sources != NULL ? op->sources->len : 0);
      return;
    }
  Launched *l = g_new0 (Launched, 1); /* freed by cp_launch_job */
  g_weak_ref_init (&l->view, view);
  l->act = op->act;
  l->cut = op->cut;
  g_weak_ref_init (&l->provider, op->cut ? gdk_clipboard_get_content (gtk_widget_get_clipboard (view)) : NULL);
  CwOp kind = op->act == ACT_MOVE_TO || op->cut ? CW_OP_MOVE : CW_OP_COPY;
  g_debug ("%s %u item(s) → %s", kind == CW_OP_MOVE ? "move" : "copy", op->sources->len,
           g_file_peek_path (op->dest) != NULL ? g_file_peek_path (op->dest) : "(uri)");
  /* A startup token from the window the user acted in, so the copy window comes to the front */
  g_autoptr (GdkAppLaunchContext) ctx = gdk_display_get_app_launch_context (gtk_widget_get_display (view));
  g_autoptr (GAppInfo) info = g_app_info_create_from_commandline (hk->helper, "Copy", G_APP_INFO_CREATE_NONE, NULL);
  g_autofree char *token = info != NULL ? g_app_launch_context_get_startup_notify_id (G_APP_LAUNCH_CONTEXT (ctx), info,
                                                                                      NULL)
                                        : NULL;
  cp_launch_job (hk->helper, token, kind, op->dest, (GFile **) op->sources->pdata, op->sources->len, on_launched, l,
                 launched_free);
}

/* -- Paste: read the clipboard's files -- */

static void
on_file_list (GObject      *src,
              GAsyncResult *res,
              gpointer      data)
{
  g_autoptr (Op) op = data;
  g_autoptr (GError) error = NULL;
  const GValue *v = gdk_clipboard_read_value_finish (GDK_CLIPBOARD (src), res, &error);
  if (hk == NULL || v == NULL || !G_VALUE_HOLDS (v, GDK_TYPE_FILE_LIST))
    {
      if (error != NULL && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("paste: couldn't read the clipboard: %s", error->message);
      return;
    }
  GSList *list = gdk_file_list_get_files (g_value_get_boxed (v)); /* container ours, files borrowed */
  op->sources = g_ptr_array_new_with_free_func (g_object_unref);
  for (GSList *l = list; l != NULL; l = l->next)
    g_ptr_array_add (op->sources, g_object_ref (l->data));
  g_slist_free (list);
  op_launch (op);
}

/* Another app's clipboard: "x-special/gnome-copied-files" = "copy|cut\nURI\n…" (only read from other processes: in
 * Files itself its serializer would deadlock, §15.5.3). */
static void
on_spliced (GObject      *src,
            GAsyncResult *res,
            gpointer      data)
{
  g_autoptr (Op) op = data;
  g_autoptr (GError) error = NULL;
  if (g_output_stream_splice_finish (G_OUTPUT_STREAM (src), res, &error) < 0 || hk == NULL)
    return;
  gsize len = g_memory_output_stream_get_data_size (G_MEMORY_OUTPUT_STREAM (src));
  g_autofree char *text = g_strndup (g_memory_output_stream_get_data (G_MEMORY_OUTPUT_STREAM (src)), len);
  g_auto (GStrv) lines = g_strsplit (text, "\n", -1);
  op->cut = lines[0] != NULL && g_str_equal (g_strstrip (lines[0]), "cut");
  op->sources = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 1; lines[i] != NULL; i++)
    {
      g_strstrip (lines[i]);
      if (*lines[i] != '\0')
        g_ptr_array_add (op->sources, g_file_new_for_uri (lines[i]));
    }
  op_launch (op);
}

static void
on_copied_files (GObject      *src,
                 GAsyncResult *res,
                 gpointer      data)
{
  Op *op = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GInputStream) in = gdk_clipboard_read_finish (GDK_CLIPBOARD (src), res, NULL, &error);
  if (in == NULL || hk == NULL)
    {
      op_free (op);
      return;
    }
  g_autoptr (GOutputStream) out = g_memory_output_stream_new_resizable ();
  g_output_stream_splice_async (out, in, G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                G_PRIORITY_DEFAULT, op->cancellable, on_spliced, op);
}

/* The clipboard's owner never answered: stop waiting (the read's callback then frees the Op). */
static gboolean
on_paste_timeout (gpointer data)
{
  Op *op = data;
  op->timeout_id = 0;
  g_warning ("paste: the clipboard didn't answer; nothing was pasted");
  g_cancellable_cancel (op->cancellable);
  return G_SOURCE_REMOVE;
}

static void
start_paste (GtkWidget *view,
             Act        act,
             GFile     *dest)
{
  GdkClipboard *cb = gtk_widget_get_clipboard (view);
  Op *op = op_new (view, act); /* freed by the read's callback */
  op->dest = g_object_ref (dest);
  op->timeout_id = g_timeout_add_seconds (PASTE_TIMEOUT_S, on_paste_timeout, op);
  if (gdk_clipboard_is_local (cb))
    {
      /* Files' own Cut / Copy: the file list as a value (reading bytes here would deadlock Files, §15.5.3);
       * cut or copy from what we saw it do. */
      g_autoptr (GdkContentProvider) cut_provider = g_weak_ref_get (&hk->clip_provider);
      op->cut = hk->clip_cut && cut_provider != NULL && gdk_clipboard_get_content (cb) == cut_provider;
      gdk_clipboard_read_value_async (cb, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, op->cancellable, on_file_list, op);
    }
  else if (gdk_content_formats_contain_mime_type (gdk_clipboard_get_formats (cb), "x-special/gnome-copied-files"))
    gdk_clipboard_read_async (cb, (const char *[]) { "x-special/gnome-copied-files", NULL }, G_PRIORITY_DEFAULT,
                              op->cancellable, on_copied_files, op);
  else
    gdk_clipboard_read_value_async (cb, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, op->cancellable, on_file_list, op);
}

/* -- Copy to… / Move to…: choose the folder -- */

static void
on_folder_chosen (GObject      *src,
                  GAsyncResult *res,
                  gpointer      data)
{
  g_autoptr (Op) op = data;
  g_autoptr (GError) error = NULL;
  op->dest = gtk_file_dialog_select_folder_finish (GTK_FILE_DIALOG (src), res, &error);
  if (op->dest != NULL)
    op_launch (op);
}

static void
start_choose (GtkWidget *view,
              Act        act,
              GPtrArray *sources)
{
  Op *op = op_new (view, act); /* freed by on_folder_chosen */
  op->sources = g_ptr_array_ref (sources);
  g_autoptr (GtkFileDialog) dialog = gtk_file_dialog_new ();
  gboolean move = act == ACT_MOVE_TO;
  gtk_file_dialog_set_title (dialog, move ? "Select Move Destination" : "Select Copy Destination");
  gtk_file_dialog_set_accept_label (dialog, "_Select");
  gtk_file_dialog_set_modal (dialog, TRUE);
  g_autoptr (GFile) here = view_location (view);
  if (here != NULL)
    gtk_file_dialog_set_initial_folder (dialog, here);
  GtkRoot *root = gtk_widget_get_root (view);
  gtk_file_dialog_select_folder (dialog, GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL, op->cancellable,
                                 on_folder_chosen, op);
}

/* -- Cut / Copy: note which content Files put on the clipboard -- */

static gboolean
note_clipboard (gpointer data)
{
  (void) data;
  hk->clip_id = 0;
  g_autoptr (GtkWidget) view = g_weak_ref_get (&hk->clip_view);
  g_weak_ref_set (&hk->clip_view, NULL);
  if (view == NULL)
    return G_SOURCE_REMOVE;
  GdkClipboard *cb = gtk_widget_get_clipboard (view);
  g_weak_ref_set (&hk->clip_provider, gdk_clipboard_is_local (cb) ? gdk_clipboard_get_content (cb) : NULL);
  hk->clip_cut = hk->clip_pending_cut;
  return G_SOURCE_REMOVE;
}

/* ---- The hook ------------------------------------------------------------------------------------------------ */

static gboolean
on_activate (GSignalInvocationHint *hint,
             guint                  n_values,
             const GValue          *values,
             gpointer               data)
{
  (void) hint;
  (void) data;
  if (hk == NULL || hk->passing || n_values < 1)
    return TRUE;
  GAction *action = g_value_get_object (&values[0]);
  Act act = action != NULL ? act_for (g_action_get_name (action)) : ACT_NONE;
  if (act == ACT_NONE)
    return TRUE;
  GtkWidget *view = owner_view (action);
  if (view == NULL)
    {
      g_debug ("%s: not a Files view's action", g_action_get_name (action));
      return TRUE;
    }

  if (act == ACT_CUT || act == ACT_COPY)
    {
      /* Files' handler runs after us: look at the clipboard once it has. */
      g_weak_ref_set (&hk->clip_view, view);
      hk->clip_pending_cut = act == ACT_CUT;
      if (hk->clip_id == 0)
        hk->clip_id = g_idle_add (note_clipboard, NULL);
      return TRUE;
    }
  if (hk->helper == NULL)
    return TRUE;

  if (act == ACT_PASTE || act == ACT_PASTE_INTO)
    {
      GdkClipboard *cb = gtk_widget_get_clipboard (view);
      if (!clipboard_has_files (cb)) /* a picture or text: Files makes a new file of it */
        {
          g_debug ("%s: no files on the clipboard, left to Files", g_action_get_name (action));
          return TRUE;
        }
      g_autoptr (GFile) dest = NULL;
      if (act == ACT_PASTE)
        dest = view_location (view);
      else
        {
          g_autoptr (GPtrArray) sel = view_selection (view);
          if (sel->len == 1)
            dest = g_object_ref (sel->pdata[0]);
        }
      if (dest == NULL || !plain_location (dest))
        {
          g_debug ("%s: destination left to Files", g_action_get_name (action));
          return TRUE;
        }
      take_over (action, view);
      start_paste (view, act, dest);
      return TRUE;
    }

  /* Copy to… / Move to… */
  g_autoptr (GPtrArray) sel = view_selection (view);
  if (!plain_locations (sel))
    return TRUE;
  take_over (action, view);
  start_choose (view, act, sel);
  return TRUE;
}

gboolean
cp_hook_install (void)
{
  if (hk != NULL)
    return TRUE;
  hk = g_new0 (CpHook, 1); /* freed in cp_hook_uninstall */
  hk->sig = g_signal_lookup ("activate", G_TYPE_SIMPLE_ACTION);
  hk->unblocks = g_ptr_array_new ();
  hk->ops = g_ptr_array_new_with_free_func (g_object_unref);
  g_weak_ref_init (&hk->clip_provider, NULL);
  g_weak_ref_init (&hk->clip_view, NULL);
  hk->helper = cp_launch_find_helper (CP_LIBEXECDIR);
  if (hk->helper == NULL)
    g_warning ("the copy process (nautilus-utils-copy) wasn't found; Files keeps copying itself");
  hk->hook_id = g_signal_add_emission_hook (hk->sig, 0, on_activate, NULL, NULL);
  g_debug ("copy dialog on (copy process: %s)", hk->helper != NULL ? hk->helper : "none");
  return hk->helper != NULL;
}

void
cp_hook_uninstall (void)
{
  if (hk == NULL)
    return;
  CpHook *h = hk;
  g_signal_remove_emission_hook (h->sig, h->hook_id);
  g_clear_handle_id (&h->unblock_id, g_source_remove);
  g_clear_handle_id (&h->clip_id, g_source_remove);
  while (h->unblocks->len > 0) /* never leave a Files handler blocked */
    unblock_one (g_ptr_array_steal_index (h->unblocks, h->unblocks->len - 1));
  g_ptr_array_unref (h->unblocks);
  for (guint i = 0; i < h->ops->len; i++)
    g_cancellable_cancel (h->ops->pdata[i]);
  hk = NULL; /* pending callbacks see NULL and only free their data */
  g_ptr_array_unref (h->ops);
  g_weak_ref_clear (&h->clip_provider);
  g_weak_ref_clear (&h->clip_view);
  g_free (h->helper);
  g_free (h);
  g_debug ("copy dialog off");
}

gboolean
cp_hook_active (void)
{
  return hk != NULL && hk->helper != NULL;
}

const char *
cp_hook_helper (void)
{
  return hk != NULL ? hk->helper : NULL;
}
