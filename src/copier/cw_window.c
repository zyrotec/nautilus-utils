/* Copy window (PLAN.md §15.4, owner's review §15.13). See cw_window.h.
 *
 * A title bar (the title is the progress: "8% complete" or "1 h 56 min left") with Pause and Cancel next to the
 * window buttons; under it the cards. As wide as Windows 11's copy dialog in both views. */
#include "cw_window.h"

#include <math.h>

#include "cw_card.h"
#include "cw_dialogs.h"
#include "cw_queue.h"

#define TICK_MS     250 /* texts and bars */
#define SAMPLE_EACH 2   /* ticks per point of the speed graph (500 ms) */
#define WIDTH       460 /* Windows 11's copy dialog */

struct _CwWindow
{
  AdwApplicationWindow parent_instance;
  CwQueue  *queue;      /* owned */
  GtkWidget *list;      /* the cards' box (owned by the window's widget tree) */
  GtkWidget *active;    /* borrowed: the open row while several jobs are shown, or NULL */
  gboolean  expanded;   /* a single job is shown with More details */
  guint     tick_id;
  guint     ticks;
  gboolean  closing;    /* "Stop all" was chosen */
  CwTitleMode title_mode;
  GtkWidget *pause;     /* title bar buttons (owned by the header bar) */
  GtkWidget *cancel;
};

G_DEFINE_FINAL_TYPE (CwWindow, cw_window, ADW_TYPE_APPLICATION_WINDOW)

static guint
n_cards (CwWindow *self)
{
  guint n = 0;
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    n++;
  return n;
}

static void
relayout (CwWindow *self)
{
  guint n = n_cards (self);
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    {
      CwCard *card = CW_CARD (c);
      CwCardMode mode;
      if (n == 1)
        mode = self->expanded ? CW_CARD_EXPANDED : CW_CARD_COMPACT;
      else
        mode = c == self->active ? CW_CARD_ROW_ACTIVE : CW_CARD_ROW;
      if (cw_card_get_mode (card) != mode)
        cw_card_set_mode (card, mode);
    }
}

/* The title (progress of all jobs together) and the title bar buttons. */
static void
update_title (CwWindow *self)
{
  guint n = 0, running = 0, paused = 0, waiting = 0;
  double done = 0, total = 0;
  gint64 eta = 0;
  gboolean eta_known = TRUE;
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    {
      CwProgress p = { 0 };
      cw_job_get_progress (cw_card_get_job (CW_CARD (c)), &p);
      n++;
      if (!cw_card_is_done (CW_CARD (c)))
        {
          running++;
          paused += p.paused;
          waiting += p.phase == CW_PHASE_SCANNING || p.phase == CW_PHASE_WAITING;
          if (p.phase == CW_PHASE_COPYING || p.phase == CW_PHASE_VERIFYING)
            {
              if (p.eta < 0)
                eta_known = FALSE;
              eta = MAX (eta, p.eta);
            }
        }
      double weight = (double) p.bytes_total + (double) p.items_total * 8192 + 1;
      done += p.fraction * weight;
      total += weight;
      cw_progress_clear (&p);
    }
  double f = total > 0 ? done / total : 0;
  g_autofree char *title = NULL;
  if (n == 0 || running == 0)
    title = g_strdup ("Done");
  else if (paused == running)
    title = g_strdup_printf ("Paused • %d%%", (int) floor (f * 100));
  else if (waiting == running)
    title = g_strdup ("Preparing…");
  else if (self->title_mode == CW_TITLE_TIME)
    title = cw_format_eta (eta_known ? eta : -1);
  else
    title = g_strdup_printf ("%d%% complete", (int) floor (f * 100));
  if (g_strcmp0 (gtk_window_get_title (GTK_WINDOW (self)), title) != 0)
    gtk_window_set_title (GTK_WINDOW (self), title);

  gtk_widget_set_visible (self->pause, running > 0);
  gboolean all_paused = running > 0 && paused == running;
  gtk_button_set_icon_name (GTK_BUTTON (self->pause),
                            all_paused ? "media-playback-start-symbolic" : "media-playback-pause-symbolic");
  const char *pt = all_paused ? (n > 1 ? "Resume All" : "Resume") : (n > 1 ? "Pause All" : "Pause");
  gtk_widget_set_tooltip_text (self->pause, pt);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->pause), GTK_ACCESSIBLE_PROPERTY_LABEL, pt, -1);
  gtk_widget_set_sensitive (self->pause, waiting < running);
  gtk_widget_set_visible (self->cancel, running > 0);
  const char *ct = n > 1 ? "Cancel All" : "Cancel";
  gtk_widget_set_tooltip_text (self->cancel, ct);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->cancel), GTK_ACCESSIBLE_PROPERTY_LABEL, ct, -1);
}

void
cw_window_set_title_mode (CwWindow   *self,
                          CwTitleMode mode)
{
  self->title_mode = mode;
  update_title (self);
}

static gboolean
tick (gpointer data)
{
  CwWindow *self = data;
  gboolean sample = ++self->ticks % SAMPLE_EACH == 0;
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    cw_card_tick (CW_CARD (c), sample);
  update_title (self);
  return G_SOURCE_CONTINUE;
}

static void
on_dismiss (CwCard   *card,
            CwWindow *self)
{
  if (GTK_WIDGET (card) == self->active)
    self->active = NULL;
  g_signal_handlers_disconnect_by_data (card, self);
  gtk_box_remove (GTK_BOX (self->list), GTK_WIDGET (card));
  if (n_cards (self) == 0)
    {
      gtk_window_destroy (GTK_WINDOW (self));
      return;
    }
  relayout (self);
}

static void
on_toggle_row (CwCard   *card,
               CwWindow *self)
{
  self->active = self->active == GTK_WIDGET (card) ? NULL : GTK_WIDGET (card);
  relayout (self);
}

static void
on_expanded_changed (CwCard   *card,
                     CwWindow *self)
{
  self->expanded = cw_card_get_mode (card) == CW_CARD_EXPANDED;
  relayout (self);
}

void
cw_window_cancel_all (CwWindow *self)
{
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    cw_job_cancel (cw_card_get_job (CW_CARD (c)));
}

static void
on_stop_all (gboolean stop,
             gpointer data)
{
  g_autoptr (CwWindow) self = data; /* ref taken when asking */
  if (!stop)
    return;
  self->closing = TRUE;
  cw_window_cancel_all (self);
  /* Finished cards (and those with problems) don't go by themselves */
  GtkWidget *c = gtk_widget_get_first_child (self->list);
  while (c != NULL)
    {
      GtkWidget *next = gtk_widget_get_next_sibling (c);
      if (cw_card_is_done (CW_CARD (c)))
        on_dismiss (CW_CARD (c), self);
      c = next;
    }
}

/* Title bar Pause: pauses every running job, or resumes them all when all are paused. */
static void
on_pause_all (CwWindow *self)
{
  gboolean all_paused = TRUE;
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    {
      if (cw_card_is_done (CW_CARD (c)))
        continue;
      CwProgress p = { 0 };
      cw_job_get_progress (cw_card_get_job (CW_CARD (c)), &p);
      all_paused = all_paused && p.paused;
      cw_progress_clear (&p);
    }
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    if (!cw_card_is_done (CW_CARD (c)))
      cw_job_set_paused (cw_card_get_job (CW_CARD (c)), !all_paused);
  update_title (self);
}

/* Title bar Cancel: one job is cancelled at once; several ask first. */
static void
on_cancel_all (CwWindow *self)
{
  if (n_cards (self) == 1)
    cw_job_cancel (cw_card_get_job (CW_CARD (gtk_widget_get_first_child (self->list))));
  else
    cw_stop_all_present (GTK_WINDOW (self), on_stop_all, g_object_ref (self));
}

static GtkWidget *
title_button (const char *icon,
              const char *tooltip)
{
  GtkWidget *b = gtk_button_new_from_icon_name (icon);
  gtk_widget_set_tooltip_text (b, tooltip);
  gtk_accessible_update_property (GTK_ACCESSIBLE (b), GTK_ACCESSIBLE_PROPERTY_LABEL, tooltip, -1);
  return b;
}

static gboolean
on_close_request (GtkWindow *window)
{
  CwWindow *self = CW_WINDOW (window);
  gboolean running = FALSE;
  for (GtkWidget *c = gtk_widget_get_first_child (self->list); c != NULL; c = gtk_widget_get_next_sibling (c))
    running = running || cw_job_is_running (cw_card_get_job (CW_CARD (c)));
  if (!running || self->closing)
    return FALSE;
  cw_stop_all_present (window, on_stop_all, g_object_ref (self));
  return TRUE;
}

static void
cw_window_dispose (GObject *object)
{
  CwWindow *self = CW_WINDOW (object);
  g_clear_handle_id (&self->tick_id, g_source_remove);
  g_clear_object (&self->queue);
  G_OBJECT_CLASS (cw_window_parent_class)->dispose (object);
}

static void
cw_window_class_init (CwWindowClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = cw_window_dispose;
  GTK_WINDOW_CLASS (klass)->close_request = on_close_request;
}

static void
cw_window_init (CwWindow *self)
{
  self->queue = cw_queue_new ();
  gtk_widget_add_css_class (GTK_WIDGET (self), "cw-window");
  gtk_window_set_resizable (GTK_WINDOW (self), FALSE);
  gtk_widget_set_size_request (GTK_WIDGET (self), WIDTH, 40); /* not libadwaita's 360 × 200 minimum: fit the cards */
  gtk_window_set_title (GTK_WINDOW (self), "Preparing…");
  self->list = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (self->list, "cw-list");
  gtk_widget_set_size_request (self->list, WIDTH, -1);
  GtkWidget *handle = gtk_window_handle_new (); /* the window can also be dragged by its content */
  gtk_window_handle_set_child (GTK_WINDOW_HANDLE (handle), self->list);
  GtkWidget *header = adw_header_bar_new ();
  gtk_widget_add_css_class (header, "flat");
  self->cancel = title_button ("process-stop-symbolic", "Cancel");
  self->pause = title_button ("media-playback-pause-symbolic", "Pause");
  g_signal_connect_swapped (self->pause, "clicked", G_CALLBACK (on_pause_all), self);
  g_signal_connect_swapped (self->cancel, "clicked", G_CALLBACK (on_cancel_all), self);
  adw_header_bar_pack_end (ADW_HEADER_BAR (header), self->cancel); /* next to the window buttons */
  adw_header_bar_pack_end (ADW_HEADER_BAR (header), self->pause);
  GtkWidget *toolbar = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), handle);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (self), toolbar);
  self->tick_id = g_timeout_add (TICK_MS, tick, self);
}

CwWindow *
cw_window_new (GtkApplication *app,
               gboolean        expanded)
{
  CwWindow *self = g_object_new (CW_TYPE_WINDOW, "application", app, NULL);
  self->expanded = expanded;
  return self;
}

void
cw_window_add_job (CwWindow *self,
                   CwJob    *job)
{
  GtkWidget *card = cw_card_new (job);
  g_signal_connect (card, "dismiss", G_CALLBACK (on_dismiss), self);
  g_signal_connect (card, "toggle-row", G_CALLBACK (on_toggle_row), self);
  g_signal_connect (card, "expanded-changed", G_CALLBACK (on_expanded_changed), self);
  gtk_box_append (GTK_BOX (self->list), card);
  if (n_cards (self) == 2 && self->active == NULL) /* becoming a queue: the first job stays open */
    self->active = gtk_widget_get_first_child (self->list);
  relayout (self);
  cw_queue_add (self->queue, job);
}

gboolean
cw_window_save_png (GtkWindow  *self,
                    const char *path)
{
  /* The window as drawn (the theme's background, which may be translucent), on a neutral "desktop" */
  GtkWidget *w = GTK_WIDGET (self);
  int width = gtk_widget_get_width (w), height = gtk_widget_get_height (w);
  GskRenderer *renderer = gtk_native_get_renderer (GTK_NATIVE (self)); /* borrowed */
  if (width <= 0 || height <= 0 || renderer == NULL)
    return FALSE;
  int pad = 24;
  GdkRGBA desk;
  gdk_rgba_parse (&desk, "#5e6670");
  g_autoptr (GtkSnapshot) snap = gtk_snapshot_new ();
  gtk_snapshot_append_color (snap, &desk, &GRAPHENE_RECT_INIT (0, 0, width + 2 * pad, height + 2 * pad));
  gtk_snapshot_translate (snap, &GRAPHENE_POINT_INIT (pad, pad));
  g_autoptr (GdkPaintable) shot = gtk_widget_paintable_new (w);
  gdk_paintable_snapshot (shot, snap, width, height);
  g_autoptr (GskRenderNode) node = gtk_snapshot_free_to_node (g_steal_pointer (&snap));
  if (node == NULL)
    return FALSE;
  g_autoptr (GdkTexture) tex = gsk_renderer_render_texture (renderer, node,
                                                            &GRAPHENE_RECT_INIT (0, 0, width + 2 * pad, height + 2 * pad));
  return gdk_texture_save_to_png (tex, path);
}
