/* Copy process — which jobs run at the same time (PLAN.md §15.6 C4): jobs that share a drive (a source's or the
 * destination's) run one after another, in the order they came; the others run at once. GLib/GIO only. */
#pragma once

#include "cw_engine.h"

G_BEGIN_DECLS

#define CW_TYPE_QUEUE (cw_queue_get_type ())
G_DECLARE_FINAL_TYPE (CwQueue, cw_queue, CW, QUEUE, GObject)

CwQueue *cw_queue_new (void);

/* Takes a ref on @job, gates and starts it; it is granted as soon as no earlier job uses one of its drives. The
 * queue drops its ref when the job finishes. Call on the job's main context. */
void cw_queue_add (CwQueue *queue,
                   CwJob   *job);

/* Jobs not finished yet (running, scanning or waiting). */
guint cw_queue_get_n_active (CwQueue *queue);

G_END_DECLS
