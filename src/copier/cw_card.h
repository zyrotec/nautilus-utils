/* Copy window — one job (PLAN.md §15.4): the compact card (default), the expanded card (More details) and the
 * one-line rows of the queue. */
#pragma once

#include <adwaita.h>

#include "cw_engine.h"

G_BEGIN_DECLS

typedef enum
{
  CW_CARD_COMPACT,    /* the only job: bar, speed line, "Now copying", More details */
  CW_CARD_EXPANDED,   /* the only job, More details open: ring, graph, details, switches */
  CW_CARD_ROW,        /* several jobs: one line (title, slim bar, %, chevron) */
  CW_CARD_ROW_ACTIVE, /* several jobs, the one opened: + speed line, pause and cancel */
} CwCardMode;

#define CW_TYPE_CARD (cw_card_get_type ())
G_DECLARE_FINAL_TYPE (CwCard, cw_card, CW, CARD, AdwBin)

/* A card for @job (takes a ref). It answers the job's questions with dialogs. */
GtkWidget *cw_card_new (CwJob *job);

CwJob     *cw_card_get_job  (CwCard     *card); /* borrowed */
void       cw_card_set_mode (CwCard     *card,
                             CwCardMode  mode);
CwCardMode cw_card_get_mode (CwCard     *card);
/* Finished and shown as such (it asks to be dismissed a little later, or stays while it has failures). */
gboolean   cw_card_is_done  (CwCard     *card);

/* Refreshes the texts from the job; @sample: also add a point to the speed graph. */
void       cw_card_tick     (CwCard     *card,
                             gboolean    sample);

/* Whether the percentage is shown next to the progress bars (copy-dialog-show-percent). */
void       cw_card_set_show_percent (CwCard  *card,
                                     gboolean show);

/* Signals: "dismiss" (remove this card), "toggle-row" (the chevron of a row was clicked), "expanded-changed"
 * (More / Fewer details: the window is resized). */

G_END_DECLS
