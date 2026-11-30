/* Copy window — the speed graph (PLAN.md §15.4). See cw_graph.h. */
#include "cw_graph.h"

#include <math.h>

#include "cw_ring.h"
#include "cw_util.h"

#define GRAPH_HEIGHT 78
#define SCALE_WIDTH  62 /* right gutter for "200 MB/s" */
#define TOP_PAD      24 /* room for "Speed: …" above the curve's top */

typedef struct
{
  double x; /* the job's fraction */
  double v; /* bytes/s */
} Point;

struct _CwGraph
{
  GtkWidget  parent_instance;
  Point      points[CW_GRAPH_SAMPLES];
  guint      n;
  double     last;  /* newest speed */
  GtkWidget *probe; /* ours (child, invisible): the accent colour */
};

G_DEFINE_FINAL_TYPE (CwGraph, cw_graph, GTK_TYPE_WIDGET)

/* Draws @text with its left (or right) edge at @x and its centre at @y, in @scale × the widget's font. */
static void
text_at (GtkWidget   *widget,
         GtkSnapshot *snapshot,
         const char  *text,
         double       x,
         double       y,
         gboolean     right,
         gboolean     dim,
         double       scale)
{
  g_autoptr (PangoLayout) layout = gtk_widget_create_pango_layout (widget, text);
  const PangoFontDescription *base = pango_context_get_font_description (pango_layout_get_context (layout));
  PangoFontDescription *font = pango_font_description_copy (base); /* ours, freed below */
  pango_font_description_set_size (font, (int) (pango_font_description_get_size (font) * scale));
  pango_layout_set_font_description (layout, font);
  pango_font_description_free (font);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size (layout, &tw, &th);
  GdkRGBA fg;
  gtk_widget_get_color (widget, &fg);
  if (dim)
    fg.alpha *= 0.6f;
  gtk_snapshot_save (snapshot);
  gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT ((float) (right ? x - tw : x), (float) (y - th / 2.0)));
  gtk_snapshot_append_layout (snapshot, layout, &fg);
  gtk_snapshot_restore (snapshot);
}

static void
cw_graph_snapshot (GtkWidget   *widget,
                   GtkSnapshot *snapshot)
{
  CwGraph *self = CW_GRAPH (widget);
  int w = gtk_widget_get_width (widget), h = gtk_widget_get_height (widget);
  double gw = MAX (w - SCALE_WIDTH, 10), gh = h;
  double plot = gh - TOP_PAD; /* height of the curve's range */

  GdkRGBA fg;
  gtk_widget_get_color (widget, &fg);
  GdkRGBA bg = fg, grid = fg;
  bg.alpha = 0.05f;
  grid.alpha = 0.10f;
  GdkRGBA accent;
  cw_accent_get (self->probe, &accent);
  GdkRGBA fill = accent;
  fill.alpha = 0.25f;

  double max = 0;
  for (guint i = 0; i < self->n; i++)
    max = MAX (max, self->points[i].v);
  double top = cw_scale_top (max * 1.15);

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
  for (int k = 1; k <= 2; k++)
    {
      double y = floor (gh - plot * k / 2.0) + 0.5;
      cairo_move_to (cr, 0, y);
      cairo_line_to (cr, gw, y);
    }
  cairo_stroke (cr);
  if (self->n >= 2)
    {
      cairo_move_to (cr, self->points[0].x * gw, gh);
      for (guint i = 0; i < self->n; i++)
        cairo_line_to (cr, self->points[i].x * gw, gh - plot * CLAMP (self->points[i].v / top, 0, 1));
      cairo_line_to (cr, self->points[self->n - 1].x * gw, gh);
      cairo_close_path (cr);
      gdk_cairo_set_source_rgba (cr, &fill);
      cairo_fill (cr);
      cairo_set_line_width (cr, 1.5);
      cairo_set_line_join (cr, CAIRO_LINE_JOIN_ROUND);
      gdk_cairo_set_source_rgba (cr, &accent);
      for (guint i = 0; i < self->n; i++)
        {
          double x = self->points[i].x * gw, y = gh - plot * CLAMP (self->points[i].v / top, 0, 1);
          if (i == 0)
            cairo_move_to (cr, x, y);
          else
            cairo_line_to (cr, x, y);
        }
      cairo_stroke (cr);
    }
  cairo_destroy (cr);

  g_autofree char *now = cw_format_speed (self->last);
  g_autofree char *speed = g_strdup_printf ("Speed: %s", now);
  text_at (widget, snapshot, speed, 8, TOP_PAD / 2.0, FALSE, FALSE, 0.82);
  g_autofree char *t1 = cw_format_scale (top);
  g_autofree char *t2 = cw_format_scale (top / 2);
  text_at (widget, snapshot, t1, w, gh - plot, TRUE, TRUE, 0.72);
  text_at (widget, snapshot, t2, w, gh - plot / 2, TRUE, TRUE, 0.72);
  text_at (widget, snapshot, "0", w, gh - 5, TRUE, TRUE, 0.72);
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
      *minimum = 200;
      *natural = 360;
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
  if (self->n > 0 && fraction < self->points[self->n - 1].x)
    fraction = self->points[self->n - 1].x;
  if (self->n == CW_GRAPH_SAMPLES) /* full: merge neighbours, keeping the shape over the whole job */
    {
      guint k = 0;
      for (guint i = 0; i + 1 < self->n; i += 2)
        self->points[k++] = (Point) { self->points[i + 1].x, (self->points[i].v + self->points[i + 1].v) / 2 };
      self->n = k;
    }
  self->points[self->n++] = (Point) { fraction, speed };
  g_autofree char *s = cw_format_speed (speed);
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
