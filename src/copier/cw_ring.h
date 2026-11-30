/* Copy window — the progress ring of the expanded card (PLAN.md §15.4): "67 %" / "Complete" in an accent arc. */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define CW_TYPE_RING (cw_ring_get_type ())
G_DECLARE_FINAL_TYPE (CwRing, cw_ring, CW, RING, GtkWidget)

GtkWidget *cw_ring_new          (void);
void       cw_ring_set_fraction (CwRing     *ring,
                                 double      fraction);
/* The small line under the percentage ("Complete", "Paused", "Waiting"). */
void       cw_ring_set_caption  (CwRing     *ring,
                                 const char *caption);

/* The theme's accent colour (CSS var(--accent-bg-color), so a user's gtk.css counts) as seen by @probe, an invisible
 * child made with cw_accent_probe_new(). */
GtkWidget *cw_accent_probe_new (void);
void       cw_accent_get       (GtkWidget *probe,
                                GdkRGBA   *out);

G_END_DECLS
