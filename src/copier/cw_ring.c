/* Copy window — the progress ring (PLAN.md §15.4). See cw_ring.h. */
#include "cw_ring.h"

#include <adwaita.h>
#include <math.h>

#define RING_SIZE  124
#define RING_WIDTH 9.0

struct _CwRing
{
  GtkWidget  parent_instance;
  double     fraction;
  GtkWidget *box;     /* ours (child): the two labels */
  GtkWidget *percent; /* in @box */
  GtkWidget *caption; /* in @box */
  GtkWidget *probe;   /* ours (child, invisible): the accent colour */
};

G_DEFINE_FINAL_TYPE (CwRing, cw_ring, GTK_TYPE_WIDGET)

static void
cw_ring_snapshot (GtkWidget   *widget,
                  GtkSnapshot *snapshot)
{
  CwRing *self = CW_RING (widget);
  int w = gtk_widget_get_width (widget), h = gtk_widget_get_height (widget);
  double size = MIN (w, h);
  double cx = w / 2.0, cy = h / 2.0, r = size / 2.0 - RING_WIDTH / 2.0 - 1;

  GdkRGBA fg;
  gtk_widget_get_color (widget, &fg);
  GdkRGBA track = fg;
  track.alpha = 0.12f;
  GdkRGBA accent;
  cw_accent_get (self->probe, &accent);

  cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &GRAPHENE_RECT_INIT (0, 0, w, h)); /* ours, destroyed below */
  cairo_set_line_width (cr, RING_WIDTH);
  cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
  gdk_cairo_set_source_rgba (cr, &track);
  cairo_arc (cr, cx, cy, r, 0, 2 * G_PI);
  cairo_stroke (cr);
  double f = CLAMP (self->fraction, 0.0, 1.0);
  if (f > 0.002)
    {
      gdk_cairo_set_source_rgba (cr, &accent);
      cairo_arc (cr, cx, cy, r, -G_PI / 2, -G_PI / 2 + 2 * G_PI * f);
      cairo_stroke (cr);
    }
  cairo_destroy (cr);

  gtk_widget_snapshot_child (widget, self->box, snapshot);
}

static void
cw_ring_measure (GtkWidget      *widget,
                 GtkOrientation  orientation,
                 int             for_size,
                 int            *minimum,
                 int            *natural,
                 int            *minimum_baseline,
                 int            *natural_baseline)
{
  CwRing *self = CW_RING (widget);
  int cmin = 0, cnat = 0;
  gtk_widget_measure (self->box, orientation, for_size, &cmin, &cnat, NULL, NULL);
  *minimum = *natural = MAX (RING_SIZE, cmin + 2 * (int) RING_WIDTH);
  *minimum_baseline = *natural_baseline = -1;
}

static void
cw_ring_size_allocate (GtkWidget *widget,
                       int        width,
                       int        height,
                       int        baseline)
{
  (void) baseline;
  CwRing *self = CW_RING (widget);
  int bw = 0, bh = 0;
  gtk_widget_measure (self->box, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &bw, NULL, NULL);
  gtk_widget_measure (self->box, GTK_ORIENTATION_VERTICAL, bw, NULL, &bh, NULL, NULL);
  gtk_widget_allocate (self->box, bw, bh, -1,
                       gsk_transform_translate (NULL, &GRAPHENE_POINT_INIT ((width - bw) / 2.0f, (height - bh) / 2.0f)));
}

static void
cw_ring_dispose (GObject *object)
{
  CwRing *self = CW_RING (object);
  g_clear_pointer (&self->box, gtk_widget_unparent);
  g_clear_pointer (&self->probe, gtk_widget_unparent);
  G_OBJECT_CLASS (cw_ring_parent_class)->dispose (object);
}

static void
cw_ring_css_changed (GtkWidget         *widget,
                     GtkCssStyleChange *change)
{
  GTK_WIDGET_CLASS (cw_ring_parent_class)->css_changed (widget, change);
  gtk_widget_queue_draw (widget);
}

GtkWidget *
cw_accent_probe_new (void)
{
  GtkWidget *probe = gtk_image_new ();
  gtk_widget_add_css_class (probe, "cw-accent");
  gtk_widget_set_visible (probe, FALSE);
  gtk_accessible_update_state (GTK_ACCESSIBLE (probe), GTK_ACCESSIBLE_STATE_HIDDEN, TRUE, -1);
  return probe;
}

void
cw_accent_get (GtkWidget *probe,
               GdkRGBA   *out)
{
  gtk_widget_get_color (probe, out);
}

static void
cw_ring_class_init (CwRingClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = cw_ring_dispose;
  GtkWidgetClass *wc = GTK_WIDGET_CLASS (klass);
  wc->snapshot = cw_ring_snapshot;
  wc->measure = cw_ring_measure;
  wc->size_allocate = cw_ring_size_allocate;
  wc->css_changed = cw_ring_css_changed;
  gtk_widget_class_set_css_name (wc, "cw-ring");
  gtk_widget_class_set_accessible_role (wc, GTK_ACCESSIBLE_ROLE_PROGRESS_BAR);
}

static void
on_accent (CwRing *self)
{
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
cw_ring_init (CwRing *self)
{
  self->box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_parent (self->box, GTK_WIDGET (self));
  self->percent = gtk_label_new ("0%");
  gtk_widget_add_css_class (self->percent, "cw-ring-percent");
  gtk_widget_add_css_class (self->percent, "numeric");
  self->caption = gtk_label_new ("Complete");
  gtk_widget_add_css_class (self->caption, "cw-ring-caption");
  gtk_box_append (GTK_BOX (self->box), self->percent);
  gtk_box_append (GTK_BOX (self->box), self->caption);
  self->probe = cw_accent_probe_new ();
  gtk_widget_set_parent (self->probe, GTK_WIDGET (self));
  g_signal_connect_object (adw_style_manager_get_default (), "notify::accent-color", G_CALLBACK (on_accent), self,
                           G_CONNECT_SWAPPED);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self), GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, 0.0,
                                  GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, 100.0, -1);
}

GtkWidget *
cw_ring_new (void)
{
  return g_object_new (CW_TYPE_RING, NULL);
}

void
cw_ring_set_fraction (CwRing *ring,
                      double  fraction)
{
  if (fabs (ring->fraction - fraction) < 1e-4)
    return;
  ring->fraction = fraction;
  g_autofree char *text = g_strdup_printf ("%d%%", (int) floor (CLAMP (fraction, 0.0, 1.0) * 100));
  gtk_label_set_text (GTK_LABEL (ring->percent), text);
  gtk_accessible_update_property (GTK_ACCESSIBLE (ring), GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, fraction * 100.0,
                                  GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, text, -1);
  gtk_widget_queue_draw (GTK_WIDGET (ring));
}

void
cw_ring_set_caption (CwRing     *ring,
                     const char *caption)
{
  gtk_label_set_text (GTK_LABEL (ring->caption), caption);
}
