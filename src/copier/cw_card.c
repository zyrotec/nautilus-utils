/* Copy window — one job (PLAN.md §15.4). See cw_card.h.
 *
 * Layout (one GtkBox, parts shown per mode):
 *   header   [icon] [title with folder links] [slim bar + %] [pause] [cancel] [chevron]   (ROW, ROW_ACTIVE)
 *   compact  bar (+ %), "Copying 2 items from A to B" (small), speed line, "Now copying" (COMPACT)
 *   expanded "Now copying", ring | graph (same height), "Copying …", details, switches   (EXPANDED)
 *   rowline  speed line                                                                (ROW_ACTIVE)
 *   footer   separator + More / Fewer details … [pause] [cancel]                       (COMPACT, EXPANDED) */
#include "cw_card.h"

#include <math.h>
#include <string.h>

#include "cw_dialogs.h"
#include "cw_graph.h"
#include "cw_ring.h"
#include "cw_util.h"

#define DONE_LINGER_MS 3500 /* a finished job without failures stays this long */

struct _CwCard
{
  AdwBin      parent_instance;
  CwJob      *job;          /* owned */
  CwCardMode  mode;
  gboolean    done, dismissed, ejected;
  guint       linger_id;    /* dismiss timer after finishing, or 0 */
  GCancellable *cancellable; /* owned: our async look-ups (folder names, the destination's drive) */
  GMount     *dest_mount;   /* owned, may be NULL: the destination's drive when it can be ejected */
  char       *src_name;     /* owned: "Videos" / "Videos (Backup)" */
  char       *dst_name;     /* owned */
  GFile      *src_folder;   /* owned, may be NULL (sources in several folders) */
  guint       n_top;

  /* Widgets: all children of the box, owned by it */
  GtkWidget *icon, *title, *row_bar, *row_percent, *pause, *cancel, *chevron;
  GtkWidget *compact, *bar, *percent, *subtitle, *stats, *now;
  GtkWidget *expanded, *ring, *now2_key, *now2, *items2, *graph, *subtitle2, *options;
  GtkWidget *v_name, *v_size, *v_progress, *v_left, *v_src, *v_dst, *v_free, *v_verify;
  GtkWidget *rowline;
  GtkWidget *footer, *more, *more_icon, *more_label, *verify_box, *verify, *eject_box, *eject;
  GtkWidget *fpause, *fcancel; /* a single job's Pause / Cancel, right in the More details row */
  gboolean   show_percent;
  GtkWidget *failures;
};

G_DEFINE_FINAL_TYPE (CwCard, cw_card, ADW_TYPE_BIN)

enum
{
  SIGNAL_DISMISS,
  SIGNAL_TOGGLE_ROW,
  SIGNAL_EXPANDED_CHANGED,
  N_SIGNALS
};
static guint signals[N_SIGNALS];

/* ---- Texts -------------------------------------------------------------------------------------------------- */

static const char *
verb (CwCard  *self,
      gboolean done)
{
  gboolean move = cw_job_get_op (self->job) == CW_OP_MOVE;
  return done ? (move ? "Moved" : "Copied") : (move ? "Moving" : "Copying");
}

static char *
items_text (guint n)
{
  return n == 1 ? g_strdup ("1 item") : g_strdup_printf ("%u items", n);
}

static void
update_title (CwCard *self)
{
  g_autofree char *items = items_text (self->n_top);
  g_autofree char *src_uri = self->src_folder != NULL ? g_file_get_uri (self->src_folder) : NULL;
  g_autofree char *dst_uri = g_file_get_uri (cw_job_get_destination (self->job));
  g_autofree char *src = NULL, *dst = NULL;
  if (src_uri != NULL)
    src = g_markup_printf_escaped ("<a href=\"%s\">%s</a>", src_uri, self->src_name);
  dst = g_markup_printf_escaped ("<a href=\"%s\">%s</a>", dst_uri, self->dst_name);
  g_autofree char *markup = NULL;
  if (src != NULL)
    markup = g_strdup_printf ("%s %s from %s to %s", verb (self, self->done), items, src, dst);
  else
    markup = g_strdup_printf ("%s %s to %s", verb (self, self->done), items, dst);
  gtk_label_set_markup (GTK_LABEL (self->title), markup);
  gtk_label_set_markup (GTK_LABEL (self->subtitle), markup);
  gtk_label_set_markup (GTK_LABEL (self->subtitle2), markup);
  g_autofree char *plain = src != NULL ? g_strdup_printf ("%s %s from %s to %s", verb (self, self->done), items,
                                                          self->src_name, self->dst_name)
                                       : g_strdup_printf ("%s %s to %s", verb (self, self->done), items,
                                                          self->dst_name);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self), GTK_ACCESSIBLE_PROPERTY_LABEL, plain, -1);
}

/* The name a folder is shown with before its display name and drive are known. Returns a new string. */
static char *
quick_name (GFile *folder)
{
  const char *p = g_file_peek_path (folder);
  if (p != NULL && g_strcmp0 (p, g_get_home_dir ()) == 0)
    return g_strdup ("Home");
  if (p != NULL && g_str_equal (p, "/"))
    return g_strdup ("Computer");
  g_autofree char *base = g_file_get_basename (folder);
  return base != NULL && *base != '\0' ? g_strdup (base) : g_file_get_parse_name (folder);
}

typedef struct
{
  GWeakRef card; /* CwCard */
  gboolean dest;
  GFile   *folder; /* owned */
} NameLookup;

static void
name_lookup_free (NameLookup *l)
{
  g_weak_ref_clear (&l->card);
  g_object_unref (l->folder);
  g_free (l);
}

/* "Folder (Drive)" when @folder is on a mounted drive (and isn't its root, which is just "Drive"). */
static void
on_mount (GObject      *src,
          GAsyncResult *res,
          gpointer      data)
{
  NameLookup *l = data;
  g_autoptr (GMount) mount = g_file_find_enclosing_mount_finish (G_FILE (src), res, NULL);
  g_autoptr (CwCard) self = g_weak_ref_get (&l->card);
  if (self != NULL && mount != NULL)
    {
      g_autofree char *mname = g_mount_get_name (mount);
      g_autoptr (GFile) root = g_mount_get_root (mount);
      g_autofree char *base = quick_name (l->folder);
      char *name = g_file_equal (root, l->folder) ? g_strdup (mname) : g_strdup_printf ("%s (%s)", base, mname);
      char **slot = l->dest ? &self->dst_name : &self->src_name;
      g_free (*slot);
      *slot = name; /* owned by the card */
      if (l->dest && (g_mount_can_eject (mount) || g_mount_can_unmount (mount)))
        {
          g_autoptr (GDrive) drive = g_mount_get_drive (mount);
          if (drive != NULL && (g_drive_is_removable (drive) || g_drive_can_eject (drive)))
            {
              g_set_object (&self->dest_mount, mount);
              gtk_widget_set_visible (self->eject_box, TRUE);
            }
        }
      update_title (self);
    }
  name_lookup_free (l);
}

static void
look_up_name (CwCard  *self,
              GFile   *folder,
              gboolean dest)
{
  NameLookup *l = g_new0 (NameLookup, 1); /* freed in on_mount */
  g_weak_ref_init (&l->card, self);
  l->dest = dest;
  l->folder = g_object_ref (folder);
  g_file_find_enclosing_mount_async (folder, G_PRIORITY_DEFAULT, self->cancellable, on_mount, l);
}

/* ---- Actions ------------------------------------------------------------------------------------------------ */

static void
on_pause (CwCard *self)
{
  CwProgress p = { 0 };
  cw_job_get_progress (self->job, &p);
  cw_job_set_paused (self->job, !p.paused);
  cw_progress_clear (&p);
  cw_card_tick (self, FALSE);
}

static void
on_cancel (CwCard *self)
{
  if (self->done)
    {
      g_signal_emit (self, signals[SIGNAL_DISMISS], 0);
      return;
    }
  cw_job_cancel (self->job);
}

static void
on_chevron (CwCard *self)
{
  g_signal_emit (self, signals[SIGNAL_TOGGLE_ROW], 0);
}

static void
on_more (CwCard *self)
{
  cw_card_set_mode (self, self->mode == CW_CARD_EXPANDED ? CW_CARD_COMPACT : CW_CARD_EXPANDED);
  g_signal_emit (self, signals[SIGNAL_EXPANDED_CHANGED], 0);
}

static void
on_verify (CwCard *self)
{
  cw_job_set_verify (self->job, gtk_switch_get_active (GTK_SWITCH (self->verify)));
  cw_card_tick (self, FALSE);
}

static void
on_failures (CwCard *self)
{
  cw_failures_present (self->job);
}

static gboolean
on_link (GtkLabel   *label,
         const char *uri,
         gpointer    data)
{
  (void) data;
  g_autoptr (GFile) f = g_file_new_for_uri (uri);
  g_autoptr (GtkFileLauncher) l = gtk_file_launcher_new (f);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (label));
  gtk_file_launcher_launch (l, GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL, NULL, NULL, NULL);
  return TRUE;
}

static void
on_question (CwJob      *job,
             CwQuestion *q,
             gpointer    data)
{
  (void) data;
  cw_question_present (job, q);
}

static gboolean
linger_done (gpointer data)
{
  CwCard *self = data;
  self->linger_id = 0;
  g_signal_emit (self, signals[SIGNAL_DISMISS], 0);
  return G_SOURCE_REMOVE;
}

static void
on_ejected (GObject      *src,
            GAsyncResult *res,
            gpointer      data)
{
  GWeakRef *ref = data; /* freed here */
  g_autoptr (CwCard) self = g_weak_ref_get (ref);
  g_weak_ref_clear (ref);
  g_free (ref);
  g_autoptr (GError) error = NULL;
  gboolean ok = g_mount_can_eject (G_MOUNT (src)) ? g_mount_eject_with_operation_finish (G_MOUNT (src), res, &error)
                                                   : g_mount_unmount_with_operation_finish (G_MOUNT (src), res, &error);
  if (self == NULL || self->job == NULL) /* the card went away meanwhile */
    return;
  g_autofree char *name = g_mount_get_name (G_MOUNT (src));
  g_autofree char *text = ok ? g_strdup_printf ("Done • %s can be removed safely", name)
                             : g_strdup_printf ("Done • %s is still in use and was not ejected", name);
  gtk_label_set_text (GTK_LABEL (self->stats), text);
  gtk_label_set_text (GTK_LABEL (self->rowline), text);
}

static void
on_finished (CwJob   *job,
             gpointer data)
{
  CwCard *self = data;
  CwProgress p = { 0 };
  cw_job_get_progress (job, &p);
  self->done = TRUE;
  cw_card_tick (self, FALSE);
  if (p.phase == CW_PHASE_CANCELLED)
    g_signal_emit (self, signals[SIGNAL_DISMISS], 0);
  else
    {
      if (self->dest_mount != NULL && gtk_switch_get_active (GTK_SWITCH (self->eject)) && !self->ejected)
        {
          self->ejected = TRUE;
          GWeakRef *ref = g_new0 (GWeakRef, 1); /* freed in on_ejected */
          g_weak_ref_init (ref, self);
          if (g_mount_can_eject (self->dest_mount))
            g_mount_eject_with_operation (self->dest_mount, G_MOUNT_UNMOUNT_NONE, NULL, NULL, on_ejected, ref);
          else
            g_mount_unmount_with_operation (self->dest_mount, G_MOUNT_UNMOUNT_NONE, NULL, NULL, on_ejected, ref);
        }
      if (p.n_failed == 0)
        self->linger_id = g_timeout_add (self->ejected ? 3 * DONE_LINGER_MS : DONE_LINGER_MS, linger_done, self);
    }
  cw_progress_clear (&p);
}

/* ---- Building ----------------------------------------------------------------------------------------------- */

static GtkWidget *
icon_button (const char *icon,
             const char *tooltip)
{
  GtkWidget *b = gtk_button_new_from_icon_name (icon);
  gtk_widget_add_css_class (b, "flat");
  gtk_widget_set_valign (b, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (b, tooltip);
  gtk_accessible_update_property (GTK_ACCESSIBLE (b), GTK_ACCESSIBLE_PROPERTY_LABEL, tooltip, -1);
  return b;
}

static GtkWidget *
dim_label (const char *text)
{
  GtkWidget *l = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (l), 0);
  gtk_widget_add_css_class (l, "dim-label");
  return l;
}

static GtkWidget *
value_label (void)
{
  GtkWidget *l = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (l), 0);
  gtk_label_set_ellipsize (GTK_LABEL (l), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_width_chars (GTK_LABEL (l), 6);
  gtk_label_set_max_width_chars (GTK_LABEL (l), 14); /* long names must not widen the window */
  gtk_widget_set_hexpand (l, TRUE);
  return l;
}

/* A "Key:  value" row of the details grid. Returns the value label (borrowed). */
static GtkWidget *
grid_row (GtkGrid    *grid,
          int         col,
          int         row,
          const char *key)
{
  GtkWidget *k = dim_label (key);
  gtk_widget_add_css_class (k, "cw-key");
  GtkWidget *v = value_label ();
  gtk_grid_attach (grid, k, col, row, 1, 1);
  gtk_grid_attach (grid, v, col + 1, row, 1, 1);
  gtk_accessible_update_relation (GTK_ACCESSIBLE (v), GTK_ACCESSIBLE_RELATION_LABELLED_BY, k, NULL, -1);
  return v;
}

static GtkWidget *
progress_bar (void)
{
  GtkWidget *b = gtk_progress_bar_new ();
  gtk_widget_add_css_class (b, "cw-bar");
  gtk_widget_set_valign (b, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (b, TRUE);
  return b;
}

static GtkWidget *
percent_label (void)
{
  GtkWidget *l = gtk_label_new ("0%");
  gtk_widget_add_css_class (l, "numeric");
  gtk_widget_add_css_class (l, "cw-percent");
  gtk_label_set_xalign (GTK_LABEL (l), 1);
  gtk_label_set_width_chars (GTK_LABEL (l), 4);
  return l;
}

/* A switch with an icon and a label, as in the footer of the expanded card. */
static GtkWidget *
switch_box (const char  *icon,
            const char  *text,
            GtkWidget  **sw)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *img = gtk_image_new_from_icon_name (icon);
  gtk_widget_add_css_class (img, "dim-label");
  GtkWidget *l = gtk_label_new (text);
  *sw = gtk_switch_new ();
  gtk_widget_set_valign (*sw, GTK_ALIGN_CENTER);
  gtk_accessible_update_relation (GTK_ACCESSIBLE (*sw), GTK_ACCESSIBLE_RELATION_LABELLED_BY, l, NULL, -1);
  GtkWidget *spacer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand (spacer, TRUE);
  gtk_box_append (GTK_BOX (box), img);
  gtk_box_append (GTK_BOX (box), l);
  gtk_box_append (GTK_BOX (box), spacer); /* the switch at the right edge */
  gtk_box_append (GTK_BOX (box), *sw);
  return box;
}

/* "Copying 2 items from A to B", small, under the bar (folder names are links). */
static GtkWidget *
subtitle_label (void)
{
  GtkWidget *l = gtk_label_new ("");
  gtk_widget_add_css_class (l, "cw-subtitle");
  gtk_label_set_xalign (GTK_LABEL (l), 0);
  gtk_label_set_ellipsize (GTK_LABEL (l), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_width_chars (GTK_LABEL (l), 10);
  gtk_label_set_max_width_chars (GTK_LABEL (l), 30);
  g_signal_connect (l, "activate-link", G_CALLBACK (on_link), NULL);
  return l;
}

static void
build (CwCard *self)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  adw_bin_set_child (ADW_BIN (self), box);
  gtk_widget_add_css_class (GTK_WIDGET (self), "cw-card");

  /* Header */
  GtkWidget *head = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_add_css_class (head, "cw-head");
  self->icon = gtk_image_new_from_icon_name ("text-x-generic-symbolic");
  gtk_widget_add_css_class (self->icon, "cw-icon");
  gtk_widget_set_valign (self->icon, GTK_ALIGN_CENTER);
  self->title = gtk_label_new ("");
  gtk_widget_add_css_class (self->title, "cw-title");
  gtk_label_set_xalign (GTK_LABEL (self->title), 0);
  gtk_label_set_wrap (GTK_LABEL (self->title), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (self->title), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_ellipsize (GTK_LABEL (self->title), PANGO_ELLIPSIZE_END);
  gtk_label_set_lines (GTK_LABEL (self->title), 2);
  gtk_label_set_max_width_chars (GTK_LABEL (self->title), 20);
  gtk_widget_set_hexpand (self->title, TRUE);
  g_signal_connect (self->title, "activate-link", G_CALLBACK (on_link), NULL);
  self->row_bar = progress_bar ();
  gtk_widget_add_css_class (self->row_bar, "cw-row-bar");
  gtk_widget_set_hexpand (self->row_bar, FALSE);
  gtk_widget_set_size_request (self->row_bar, 80, -1);
  self->row_percent = percent_label ();
  self->pause = icon_button ("media-playback-pause-symbolic", "Pause");
  self->cancel = icon_button ("window-close-symbolic", "Cancel");
  self->chevron = icon_button ("pan-down-symbolic", "Show progress");
  g_signal_connect_swapped (self->pause, "clicked", G_CALLBACK (on_pause), self);
  g_signal_connect_swapped (self->cancel, "clicked", G_CALLBACK (on_cancel), self);
  g_signal_connect_swapped (self->chevron, "clicked", G_CALLBACK (on_chevron), self);
  gtk_box_append (GTK_BOX (head), self->icon);
  gtk_box_append (GTK_BOX (head), self->title);
  gtk_box_append (GTK_BOX (head), self->row_bar);
  gtk_box_append (GTK_BOX (head), self->row_percent);
  gtk_box_append (GTK_BOX (head), self->pause);
  gtk_box_append (GTK_BOX (head), self->cancel);
  gtk_box_append (GTK_BOX (head), self->chevron);
  gtk_box_append (GTK_BOX (box), head);

  /* Compact body */
  self->compact = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_add_css_class (self->compact, "cw-body");
  GtkWidget *barline = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 14);
  self->bar = progress_bar ();
  self->percent = percent_label ();
  gtk_box_append (GTK_BOX (barline), self->bar);
  gtk_box_append (GTK_BOX (barline), self->percent);
  gtk_widget_add_css_class (barline, "cw-barline");
  self->subtitle = subtitle_label ();
  self->stats = dim_label ("Preparing…");
  gtk_widget_add_css_class (self->stats, "cw-small");
  gtk_label_set_ellipsize (GTK_LABEL (self->stats), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (self->stats), 30);
  GtkWidget *nowline = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  self->now = value_label ();
  gtk_widget_add_css_class (self->now, "cw-small");
  gtk_box_append (GTK_BOX (nowline), self->now);
  self->failures = gtk_button_new_with_label ("Show Problems");
  gtk_widget_add_css_class (self->failures, "pill");
  gtk_widget_add_css_class (self->failures, "small");
  gtk_widget_set_halign (self->failures, GTK_ALIGN_START);
  gtk_widget_set_visible (self->failures, FALSE);
  g_signal_connect_swapped (self->failures, "clicked", G_CALLBACK (on_failures), self);
  gtk_box_append (GTK_BOX (self->compact), barline);
  gtk_box_append (GTK_BOX (self->compact), self->subtitle);
  gtk_box_append (GTK_BOX (self->compact), self->stats);
  gtk_box_append (GTK_BOX (self->compact), nowline);
  gtk_box_append (GTK_BOX (self->compact), self->failures);
  gtk_box_append (GTK_BOX (box), self->compact);

  /* Expanded body */
  self->expanded = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *top = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_add_css_class (top, "cw-top");
  self->ring = cw_ring_new ();
  gtk_widget_set_valign (self->ring, GTK_ALIGN_CENTER);
  GtkWidget *right = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 14); /* ring | graph, the same height */
  GtkWidget *nowrow = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  self->now2_key = dim_label ("Now copying:");
  gtk_box_append (GTK_BOX (nowrow), self->now2_key);
  self->now2 = value_label ();
  self->items2 = dim_label ("");
  gtk_widget_add_css_class (self->items2, "caption");
  gtk_box_append (GTK_BOX (nowrow), self->now2);
  gtk_box_append (GTK_BOX (nowrow), self->items2);
  self->graph = cw_graph_new ();
  gtk_widget_set_hexpand (self->graph, TRUE);
  gtk_box_append (GTK_BOX (right), self->ring);
  gtk_box_append (GTK_BOX (right), self->graph);
  gtk_box_append (GTK_BOX (top), nowrow);
  gtk_box_append (GTK_BOX (top), right);
  gtk_box_append (GTK_BOX (self->expanded), top);
  self->subtitle2 = subtitle_label ();
  gtk_widget_add_css_class (self->subtitle2, "cw-subtitle-expanded");
  gtk_box_append (GTK_BOX (self->expanded), self->subtitle2);
  gtk_box_append (GTK_BOX (self->expanded), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
  GtkWidget *grid = gtk_grid_new ();
  gtk_widget_add_css_class (grid, "cw-details");
  gtk_grid_set_row_spacing (GTK_GRID (grid), 4);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 10);
  gtk_grid_set_column_homogeneous (GTK_GRID (grid), FALSE);
  self->v_name = grid_row (GTK_GRID (grid), 0, 0, "Name:");
  self->v_size = grid_row (GTK_GRID (grid), 0, 1, "Size:");
  self->v_progress = grid_row (GTK_GRID (grid), 0, 2, "Items:");
  self->v_left = grid_row (GTK_GRID (grid), 0, 3, "Time left:");
  GtkWidget *vsep = gtk_separator_new (GTK_ORIENTATION_VERTICAL);
  gtk_grid_attach (GTK_GRID (grid), vsep, 2, 0, 1, 4);
  self->v_src = grid_row (GTK_GRID (grid), 3, 0, "From:");
  self->v_dst = grid_row (GTK_GRID (grid), 3, 1, "To:");
  self->v_free = grid_row (GTK_GRID (grid), 3, 2, "Free space:");
  self->v_verify = grid_row (GTK_GRID (grid), 3, 3, "Verify:");
  gtk_widget_set_tooltip_text (self->v_verify, "Each copied file is read back from the destination and compared "
                                               "with the original (CRC32) before it gets its name.");
  gtk_box_append (GTK_BOX (self->expanded), grid);
  /* The switches: a row of their own (next to Fewer details they don't fit the window's width) */
  self->options = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_add_css_class (self->options, "cw-options");
  self->verify_box = switch_box ("security-high-symbolic", "Verify after copy", &self->verify);
  self->eject_box = switch_box ("media-eject-symbolic", "Eject when finished", &self->eject);
  gtk_widget_set_visible (self->eject_box, FALSE);
  g_signal_connect_swapped (self->verify, "notify::active", G_CALLBACK (on_verify), self);
  gtk_box_append (GTK_BOX (self->options), self->verify_box);
  gtk_box_append (GTK_BOX (self->options), self->eject_box);
  gtk_box_append (GTK_BOX (self->expanded), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
  gtk_box_append (GTK_BOX (self->expanded), self->options);
  gtk_box_append (GTK_BOX (box), self->expanded);

  /* Queue row: speed line */
  self->rowline = dim_label ("");
  gtk_widget_add_css_class (self->rowline, "cw-rowline");
  gtk_label_set_ellipsize (GTK_LABEL (self->rowline), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (self->rowline), 30);
  gtk_box_append (GTK_BOX (box), self->rowline);

  /* Footer */
  self->footer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (self->footer), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
  GtkWidget *fbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_add_css_class (fbox, "cw-foot");
  self->more = gtk_button_new ();
  gtk_widget_add_css_class (self->more, "flat");
  gtk_widget_add_css_class (self->more, "cw-more");
  GtkWidget *mb = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  self->more_icon = gtk_image_new_from_icon_name ("pan-down-symbolic");
  self->more_label = gtk_label_new ("More details");
  gtk_box_append (GTK_BOX (mb), self->more_icon);
  gtk_box_append (GTK_BOX (mb), self->more_label);
  gtk_button_set_child (GTK_BUTTON (self->more), mb);
  g_signal_connect_swapped (self->more, "clicked", G_CALLBACK (on_more), self);
  GtkWidget *fspacer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand (fspacer, TRUE);
  self->fpause = icon_button ("media-playback-pause-symbolic", "Pause");
  self->fcancel = icon_button ("window-close-symbolic", "Cancel");
  g_signal_connect_swapped (self->fpause, "clicked", G_CALLBACK (on_pause), self);
  g_signal_connect_swapped (self->fcancel, "clicked", G_CALLBACK (on_cancel), self);
  gtk_box_append (GTK_BOX (fbox), self->more);
  gtk_box_append (GTK_BOX (fbox), fspacer);
  gtk_box_append (GTK_BOX (fbox), self->fpause);
  gtk_box_append (GTK_BOX (fbox), self->fcancel);
  gtk_box_append (GTK_BOX (self->footer), fbox);
  gtk_box_append (GTK_BOX (box), self->footer);
}

/* ---- Object ------------------------------------------------------------------------------------------------- */

static void
cw_card_dispose (GObject *object)
{
  CwCard *self = CW_CARD (object);
  g_cancellable_cancel (self->cancellable);
  g_clear_handle_id (&self->linger_id, g_source_remove);
  if (self->job != NULL)
    g_signal_handlers_disconnect_by_data (self->job, self);
  g_clear_object (&self->job);
  g_clear_object (&self->dest_mount);
  g_clear_object (&self->src_folder);
  g_clear_object (&self->cancellable);
  G_OBJECT_CLASS (cw_card_parent_class)->dispose (object);
}

static void
cw_card_finalize (GObject *object)
{
  CwCard *self = CW_CARD (object);
  g_free (self->src_name);
  g_free (self->dst_name);
  G_OBJECT_CLASS (cw_card_parent_class)->finalize (object);
}

static void
cw_card_class_init (CwCardClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = cw_card_dispose;
  G_OBJECT_CLASS (klass)->finalize = cw_card_finalize;
  signals[SIGNAL_DISMISS] = g_signal_new ("dismiss", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                          NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_TOGGLE_ROW] = g_signal_new ("toggle-row", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL,
                                             NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_EXPANDED_CHANGED] = g_signal_new ("expanded-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                                   0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  gtk_widget_class_set_accessible_role (GTK_WIDGET_CLASS (klass), GTK_ACCESSIBLE_ROLE_GROUP);
}

static void
cw_card_init (CwCard *self)
{
  self->cancellable = g_cancellable_new ();
  self->show_percent = TRUE;
  build (self);
}

GtkWidget *
cw_card_new (CwJob *job)
{
  CwCard *self = g_object_new (CW_TYPE_CARD, NULL);
  self->job = g_object_ref (job);
  guint n = 0;
  GFile **srcs = cw_job_get_sources (job, &n);
  self->n_top = n;
  /* The sources' folder, when they all share one */
  g_autoptr (GFile) parent = n > 0 ? g_file_get_parent (srcs[0]) : NULL;
  for (guint i = 1; i < n && parent != NULL; i++)
    {
      g_autoptr (GFile) p = g_file_get_parent (srcs[i]);
      if (p == NULL || !g_file_equal (p, parent))
        g_clear_object (&parent);
    }
  self->src_folder = g_steal_pointer (&parent);
  self->src_name = self->src_folder != NULL ? quick_name (self->src_folder) : g_strdup ("several folders");
  self->dst_name = quick_name (cw_job_get_destination (job));
  if (self->src_folder != NULL)
    look_up_name (self, self->src_folder, FALSE);
  look_up_name (self, cw_job_get_destination (job), TRUE);
  gtk_switch_set_active (GTK_SWITCH (self->verify), cw_job_get_verify (job));
  g_signal_connect (job, "question", G_CALLBACK (on_question), self);
  g_signal_connect (job, "finished", G_CALLBACK (on_finished), self);
  update_title (self);
  cw_card_set_mode (self, CW_CARD_COMPACT);
  cw_card_tick (self, FALSE);
  return GTK_WIDGET (self);
}

CwJob *
cw_card_get_job (CwCard *card)
{
  return card->job;
}

CwCardMode
cw_card_get_mode (CwCard *card)
{
  return card->mode;
}

gboolean
cw_card_is_done (CwCard *card)
{
  return card->done;
}

void
cw_card_set_mode (CwCard     *self,
                  CwCardMode  mode)
{
  self->mode = mode;
  gboolean row = mode == CW_CARD_ROW || mode == CW_CARD_ROW_ACTIVE;
  gtk_widget_set_visible (gtk_widget_get_parent (self->title), row); /* the header row */
  gtk_widget_set_visible (self->row_bar, row);
  gtk_widget_set_visible (self->row_percent, row);
  gtk_widget_set_visible (self->chevron, row);
  gtk_widget_set_visible (self->pause, mode == CW_CARD_ROW_ACTIVE && !self->done);
  gtk_widget_set_visible (self->cancel, mode == CW_CARD_ROW_ACTIVE || (row && self->done));
  gtk_widget_set_visible (self->compact, mode == CW_CARD_COMPACT);
  gtk_widget_set_visible (self->expanded, mode == CW_CARD_EXPANDED);
  gtk_widget_set_visible (self->rowline, mode == CW_CARD_ROW_ACTIVE);
  gtk_widget_set_visible (self->footer, !row);
  gtk_widget_set_visible (self->eject_box, self->dest_mount != NULL);
  gtk_image_set_from_icon_name (GTK_IMAGE (self->more_icon),
                                mode == CW_CARD_EXPANDED ? "pan-up-symbolic" : "pan-down-symbolic");
  gtk_label_set_text (GTK_LABEL (self->more_label), mode == CW_CARD_EXPANDED ? "Fewer details" : "More details");
  gtk_button_set_icon_name (GTK_BUTTON (self->chevron),
                            mode == CW_CARD_ROW_ACTIVE ? "pan-up-symbolic" : "pan-down-symbolic");
  gtk_widget_set_tooltip_text (self->chevron, mode == CW_CARD_ROW_ACTIVE ? "Hide progress" : "Show progress");
  if (row)
    gtk_widget_add_css_class (GTK_WIDGET (self), "cw-row");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (self), "cw-row");
}

void
cw_card_tick (CwCard  *self,
              gboolean sample)
{
  CwProgress p = { 0 };
  cw_job_get_progress (self->job, &p);
  gboolean cancelled = p.phase == CW_PHASE_CANCELLED;

  double f = p.fraction;
  gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (self->bar), f);
  gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (self->row_bar), f);
  cw_ring_set_fraction (CW_RING (self->ring), f);
  g_autofree char *pct = g_strdup_printf ("%d%%", (int) floor (f * 100));
  gboolean waiting = p.phase == CW_PHASE_WAITING || p.phase == CW_PHASE_SCANNING;
  gtk_label_set_text (GTK_LABEL (self->percent), pct);
  gtk_widget_set_visible (self->percent, self->show_percent);
  gtk_label_set_text (GTK_LABEL (self->row_percent), p.phase == CW_PHASE_WAITING ? "Waiting"
                                                     : p.phase == CW_PHASE_SCANNING || !self->show_percent ? ""
                                                                                                          : pct);

  g_autofree char *speed = cw_format_speed (p.speed);
  g_autofree char *eta = cw_format_eta (p.eta);
  guint shown = MIN (p.items_done + 1, MAX (p.items_total, 1));
  g_autofree char *of = g_strdup_printf ("%u of %u item%s", shown, p.items_total, p.items_total == 1 ? "" : "s");
  g_autofree char *stats = NULL;
  const char *caption = "Complete";
  if (self->done)
    {
      g_autofree char *size = g_format_size (p.bytes_done);
      if (cancelled)
        stats = g_strdup ("Cancelled");
      else if (p.n_failed > 0)
        stats = g_strdup_printf ("%u item%s could not be %s", p.n_failed, p.n_failed == 1 ? "" : "s",
                                 cw_job_get_op (self->job) == CW_OP_MOVE ? "moved" : "copied");
      else if (p.n_skipped > 0)
        stats = g_strdup_printf ("Done • %u skipped", p.n_skipped);
      else
        stats = p.bytes_done > 0 ? g_strdup_printf ("Done • %s", size) : g_strdup ("Done");
    }
  else if (p.phase == CW_PHASE_SCANNING)
    stats = g_strdup ("Preparing…"), caption = "Preparing";
  else if (p.phase == CW_PHASE_WAITING)
    stats = g_strdup ("Waiting for another transfer on the same drive"), caption = "Waiting";
  else if (p.paused)
    stats = g_strdup_printf ("%s • %s", p.parked ? "Paused" : "Pausing…", of), caption = "Paused";
  else if (p.phase == CW_PHASE_VERIFYING)
    stats = g_strdup_printf ("Verifying • %s • %s", eta, of);
  else
    stats = g_strdup_printf ("%s • %s • %s", speed, eta, of);
  if (!self->ejected || !self->done)
    gtk_label_set_text (GTK_LABEL (self->stats), stats);
  cw_ring_set_caption (CW_RING (self->ring), caption);

  const char *now_what = p.phase == CW_PHASE_VERIFYING ? "Now verifying:"
                         : cw_job_get_op (self->job) == CW_OP_MOVE ? "Now moving:"
                                                                  : "Now copying:";
  g_autofree char *now = p.current_name != NULL ? g_markup_printf_escaped ("<span alpha=\"60%%\">%s</span>  %s",
                                                                           now_what, p.current_name)
                                                : g_strdup ("");
  gtk_label_set_markup (GTK_LABEL (self->now), self->done ? "" : now);
  gtk_label_set_text (GTK_LABEL (self->now2_key), now_what);
  gtk_label_set_text (GTK_LABEL (self->now2), self->done || p.current_name == NULL ? "" : p.current_name);
  gtk_widget_set_visible (self->now2_key, !self->done && p.current_name != NULL);
  gtk_widget_set_visible (self->now, !self->done && p.current_name != NULL);
  gtk_label_set_text (GTK_LABEL (self->items2), of);

  g_autofree char *rowline = p.current_name != NULL && !self->done ? g_strdup_printf ("%s • %s", stats, p.current_name)
                                                                    : g_strdup (stats);
  if (!self->ejected || !self->done)
    gtk_label_set_text (GTK_LABEL (self->rowline), rowline);

  /* Details */
  gtk_label_set_text (GTK_LABEL (self->v_name), p.current_name != NULL ? p.current_name : "—");
  g_autofree char *cd = g_format_size (p.current_done);
  g_autofree char *cs = g_format_size (p.current_size);
  g_autofree char *size = g_strdup_printf ("%s / %s", cd, cs);
  gtk_label_set_text (GTK_LABEL (self->v_size), p.current_name != NULL ? size : "—");
  gtk_label_set_text (GTK_LABEL (self->v_progress), of);
  g_autofree char *left = g_str_has_suffix (eta, " left") ? g_strndup (eta, strlen (eta) - 5) : g_strdup (eta);
  gtk_label_set_text (GTK_LABEL (self->v_left), self->done ? "—" : left);
  gtk_label_set_text (GTK_LABEL (self->v_src), self->src_name);
  gtk_label_set_text (GTK_LABEL (self->v_dst), self->dst_name);
  g_autofree char *free_space = p.free_space != G_MAXUINT64 ? g_format_size (p.free_space) : g_strdup ("—");
  gtk_label_set_text (GTK_LABEL (self->v_free), free_space);
  gtk_label_set_text (GTK_LABEL (self->v_verify), cw_job_get_verify (self->job) ? "On (CRC32)" : "Off");

  if (sample && !self->done && !waiting)
    cw_graph_push (CW_GRAPH (self->graph), f, p.paused ? 0 : p.speed_smooth);

  /* Finished: no pause; the cancel button dismisses; problems can be listed */
  if (self->done)
    {
      gtk_widget_set_visible (self->pause, FALSE);
      gtk_widget_set_visible (self->fpause, FALSE);
      gtk_widget_set_visible (self->fcancel, FALSE);
      gtk_widget_set_visible (self->cancel, TRUE);
      gtk_widget_set_tooltip_text (self->cancel, "Close");
      gtk_widget_set_visible (self->failures, p.n_failed > 0);
      gtk_image_set_from_icon_name (GTK_IMAGE (self->icon),
                                    p.n_failed > 0 ? "dialog-warning-symbolic" : "object-select-symbolic");
      update_title (self);
    }
  else
    {
      gtk_button_set_icon_name (GTK_BUTTON (self->pause),
                                p.paused ? "media-playback-start-symbolic" : "media-playback-pause-symbolic");
      gtk_widget_set_tooltip_text (self->pause, p.paused ? "Resume" : "Pause");
      gtk_accessible_update_property (GTK_ACCESSIBLE (self->pause), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      p.paused ? "Resume" : "Pause", -1);
      gtk_widget_set_sensitive (self->pause, !waiting);
      gtk_button_set_icon_name (GTK_BUTTON (self->fpause),
                                p.paused ? "media-playback-start-symbolic" : "media-playback-pause-symbolic");
      gtk_widget_set_tooltip_text (self->fpause, p.paused ? "Resume" : "Pause");
      gtk_accessible_update_property (GTK_ACCESSIBLE (self->fpause), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      p.paused ? "Resume" : "Pause", -1);
      gtk_widget_set_sensitive (self->fpause, !waiting);
    }
  cw_progress_clear (&p);
}

void
cw_card_set_show_percent (CwCard  *self,
                          gboolean show)
{
  self->show_percent = show;
  cw_card_tick (self, FALSE);
}
