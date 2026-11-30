/* Copy window — the speed graph of the expanded card (PLAN.md §15.4): the speed over the job's progress (left = start,
 * right = done, as in the concept image) as an area, with "Speed: 125 MB/s" and a scale on the right. */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define CW_GRAPH_SAMPLES 240 /* points kept; when full, neighbours are merged */

#define CW_TYPE_GRAPH (cw_graph_get_type ())
G_DECLARE_FINAL_TYPE (CwGraph, cw_graph, CW, GRAPH, GtkWidget)

GtkWidget *cw_graph_new  (void);
/* Adds the speed (bytes/s) at @fraction (0..1) of the job. */
void       cw_graph_push (CwGraph *graph,
                          double   fraction,
                          double   speed);
void       cw_graph_clear (CwGraph *graph);


G_END_DECLS
