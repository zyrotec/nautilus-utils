/* Copy window — the speed graph (PLAN.md §15.4). See cw_graph.h. */
#include "cw_graph.h"

#include <math.h>

#include "cw_ring.h"
#include "cw_util.h"

#define GRAPH_HEIGHT 84 /* the ring's size (cw_ring.c RING_SIZE): side by side, the same height */
#define GAP          6    /* between the plot and the scale, and around the "Speed" line */
#define SMOOTH       0.2  /* exponential smoothing of the points (0..1, lower = smoother) */

typedef struct
{
  double x; /* the job's fraction */
  double v; /* bytes/s, smoothed */
} Point;

struct _CwGraph
{
  GtkWidget  parent_instance;
  Point      points[CW_GRAPH_SAMPLES];
  guint      n;
  double     last;  /* newest speed as measured (the "Speed:" text) */
  GtkWidget *probe; /* ours (child, invisible): the accent colour */
};

G_DEFINE_FINAL_TYPE (CwGraph, cw_graph, GTK_TYPE_WIDGET)

/* A layout of @text in @scale × the widget's font (new ref). */
static PangoLayout *
small_layout (GtkWidget  *widget,
              const char *text,
              double      scale)
{
  PangoLayout *layout = gtk_widget_create_pango_layout (widget, text);
  const PangoFontDescription *base = pango_context_get_font_description (pango_layout_get_context (layout));
  PangoFontDescription *font = pango_font_description_copy (base); /* ours, freed below */
  pango_font_description_set_size (font, (int) (pango_font_description_get_size (font) * scale));
  pango_layout_set_font_description (layout, font);
  pango_font_description_free (font);
  return layout;
}

/* Draws @layout with its top-left corner at (@x, @y). */
static void
draw_layout (GtkWidget   *widget,
             GtkSnapshot *snapshot,
             PangoLayout *layout,
             double       x,
             double       y,
             gboolean     dim)
{
  GdkRGBA fg;
  gtk_widget_get_color (widget, &fg);
  if (dim)
    fg.alpha *= 0.6f;
  gtk_snapshot_save (snapshot);
  gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT ((float) x, (float) y));
  gtk_snapshot_append_layout (snapshot, layout, &fg);
  gtk_snapshot_restore (snapshot);
}

/* The curve through the points (Catmull-Rom as cubic Béziers): smooth, and never above its neighbours' range. */
static void
curve (cairo_t     *cr,
       const Point *pts,
       guint        n,
       double       gw,
       double       top_y,
       double       bottom_y,
       double       top)
{
  double plot = bottom_y - top_y;
#define PX(i) (pts[(i)].x * gw)
#define PY(i) (bottom_y - plot * CLAMP (pts[(i)].v / top, 0, 1))
  cairo_line_to (cr, PX (0), PY (0));
  for (guint i = 0; i + 1 < n; i++)
    {
      guint i0 = i > 0 ? i - 1 : i, i3 = i + 2 < n ? i + 2 : i + 1;
      double c1x = PX (i) + (PX (i + 1) - PX (i0)) / 6, c1y = PY (i) + (PY (i + 1) - PY (i0)) / 6;
      double c2x = PX (i + 1) - (PX (i3) - PX (i)) / 6, c2y = PY (i + 1) - (PY (i3) - PY (i)) / 6;
      c1y = CLAMP (c1y, top_y, bottom_y);
      c2y = CLAMP (c2y, top_y, bottom_y);
      cairo_curve_to (cr, c1x, c1y, c2x, c2y, PX (i + 1), PY (i + 1));
    }
#undef PX
#undef PY
}

static void
cw_graph_snapshot (GtkWidget   *widget,
                   GtkSnapshot *snapshot)
{
  CwGraph *self = CW_GRAPH (widget);
  int w = gtk_widget_get_width (widget), h = gtk_widget_get_height (widget);

  double max = 0;
  for (guint i = 0; i < self->n; i++)
    max = MAX (max, self->points[i].v);
  double top = cw_scale_top (MAX (max, self->last) * 1.15);

  /* The scale's labels decide the gutter; "Speed: …" sits above the plot, which the curve never reaches */
  g_autofree char *t1 = cw_format_scale (top);
  g_autofree char *t2 = cw_format_scale (top / 2);
  g_autoptr (PangoLayout) l1 = small_layout (widget, t1, 0.72);
  g_autoptr (PangoLayout) l2 = small_layout (widget, t2, 0.72);
  g_autofree char *now = cw_format_speed (self->last);
  g_autofree char *speed = g_strdup_printf ("Speed: %s", now);
  g_autoptr (PangoLayout) ls = small_layout (widget, speed, 0.7);
  int w1, h1, w2, h2, ws, hs;
  pango_layout_get_pixel_size (l1, &w1, &h1);
  pango_layout_get_pixel_size (l2, &w2, &h2);
  pango_layout_get_pixel_size (ls, &ws, &hs);
  double gutter = MAX (w1, w2) + GAP;
  double gw = MAX (w - gutter, 10), gh = h;
  double top_y = hs + 2 * GAP / 2.0 + 2; /* the curve's highest point */
  double bottom_y = gh - 1;

  GdkRGBA fg;
  gtk_widget_get_color (widget, &fg);
  GdkRGBA bg = fg, grid = fg;
  bg.alpha = 0.05f;
  grid.alpha = 0.10f;
  GdkRGBA accent;
  cw_accent_get (self->probe, &accent);
  GdkRGBA fill = accent;
  fill.alpha = 0.25f;

  cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &GRAPHENE_RECT_INIT (0, 0, w, h)); /* ours, destroyed below */
  double rad = 6;
  cairo_new_sub_path (cr);
  cairo_arc (cr, gw - rad, rad, rad, -G_PI / 2, 0);
  cairo_arc (cr, gw - rad, gh - rad, rad, 0, G_PI / 2);
  cairo_arc (cr, rad, gh - rad, rad, G_PI / 2, G_PI);
  cairo_arc (cr, rad, rad, rad, G_PI, 3 * G_PI / 2);
  cairo_close_path (cr);
  gdk_cairo_set_source_rgba (cr, &bg);
  cairo_fill_preserve (cr);
  cairo_clip (cr);
  cairo_set_line_width (cr, 1);
  gdk_cairo_set_source_rgba (cr, &grid);
  double y_top = floor (top_y) + 0.5, y_mid = floor ((top_y + bottom_y) / 2) + 0.5;
  cairo_move_to (cr, 0, y_top);
  cairo_line_to (cr, gw, y_top);
  cairo_move_to (cr, 0, y_mid);
  cairo_line_to (cr, gw, y_mid);
  cairo_stroke (cr);
  if (self->n >= 2)
    {
      cairo_move_to (cr, self->points[0].x * gw, gh);
      curve (cr, self->points, self->n, gw, top_y, bottom_y, top);
      cairo_line_to (cr, self->points[self->n - 1].x * gw, gh);
      cairo_close_path (cr);
      gdk_cairo_set_source_rgba (cr, &fill);
      cairo_fill (cr);
      cairo_set_line_width (cr, 1.5);
      cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
      cairo_set_line_cap (cr, CAIRO_LINE_CAP_ROUND);
      gdk_cairo_set_source_rgba (cr, &accent);
      cairo_new_path (cr);
      cairo_move_to (cr, self->points[0].x * gw, bottom_y - (bottom_y - top_y) * CLAMP (self->points[0].v / top, 0, 1));
      curve (cr, self->points, self->n, gw, top_y, bottom_y, top);
      cairo_stroke (cr);
    }
  cairo_destroy (cr);

  draw_layout (widget, snapshot, ls, GAP + 2, GAP / 2.0 + 1, FALSE);
  draw_layout (widget, snapshot, l1, w - w1, CLAMP (y_top - h1 / 2.0, 0, gh - h1), TRUE);
  draw_layout (widget, snapshot, l2, w - w2, CLAMP (y_mid - h2 / 2.0, 0, gh - h2), TRUE);
}

static void
cw_graph_measure (GtkWidget      *widget,
                  GtkOrientation  orientation,
                  int             for_size,
                  int            *minimum,
                  int            *natural,
                  int            *minimum_baseline,
                  int            *natural_baseline)
{
  (void) widget;
  (void) for_size;
  if (orientation == GTK_ORIENTATION_HORIZONTAL)
    {
      *minimum = 160;
      *natural = 200;
    }
  else
    *minimum = *natural = GRAPH_HEIGHT;
  *minimum_baseline = *natural_baseline = -1;
}

static void
cw_graph_css_changed (GtkWidget         *widget,
                      GtkCssStyleChange *change)
{
  GTK_WIDGET_CLASS (cw_graph_parent_class)->css_changed (widget, change);
  gtk_widget_queue_draw (widget);
}

static void
cw_graph_dispose (GObject *object)
{
  CwGraph *self = CW_GRAPH (object);
  g_clear_pointer (&self->probe, gtk_widget_unparent);
  G_OBJECT_CLASS (cw_graph_parent_class)->dispose (object);
}

static void
cw_graph_class_init (CwGraphClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = cw_graph_dispose;
  GtkWidgetClass *wc = GTK_WIDGET_CLASS (klass);
  wc->snapshot = cw_graph_snapshot;
  wc->measure = cw_graph_measure;
  wc->css_changed = cw_graph_css_changed;
  gtk_widget_class_set_css_name (wc, "cw-graph");
  gtk_widget_class_set_accessible_role (wc, GTK_ACCESSIBLE_ROLE_IMG);
}

static void
cw_graph_init (CwGraph *self)
{
  self->probe = cw_accent_probe_new ();
  gtk_widget_set_parent (self->probe, GTK_WIDGET (self));
}

GtkWidget *
cw_graph_new (void)
{
  return g_object_new (CW_TYPE_GRAPH, NULL);
}

void
cw_graph_push (CwGraph *self,
               double   fraction,
               double   speed)
{
  speed = MAX (speed, 0);
  fraction = CLAMP (fraction, 0, 1);
  self->last = speed;
  if (self->n == 0 && fraction > 0.001)
    {
      /* Copying began part-way (e.g. items already there were skipped): a 0 line from the start up to here */
      self->points[self->n++] = (Point) { 0, 0 };
      self->points[self->n++] = (Point) { fraction, 0 };
    }
  if (self->n > 0)
    {
      fraction = MAX (fraction, self->points[self->n - 1].x);
      speed = self->points[self->n - 1].v + SMOOTH * (speed - self->points[self->n - 1].v);
      if (fraction - self->points[self->n - 1].x < 1e-4 && self->n > 1) /* no progress: replace the last point */
        self->n--;
    }
  if (self->n == CW_GRAPH_SAMPLES) /* full: merge neighbours, keeping the shape over the whole job */
    {
      guint k = 0;
      for (guint i = 0; i + 1 < self->n; i += 2)
        self->points[k++] = (Point) { self->points[i + 1].x, (self->points[i].v + self->points[i + 1].v) / 2 };
      self->n = k;
    }
  self->points[self->n++] = (Point) { fraction, speed };
  g_autofree char *s = cw_format_speed (self->last);
  g_autofree char *label = g_strdup_printf ("Speed: %s", s);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

void
cw_graph_clear (CwGraph *self)
{
  self->n = 0;
  self->last = 0;
  gtk_widget_queue_draw (GTK_WIDGET (self));
}
