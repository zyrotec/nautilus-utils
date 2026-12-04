/* Copy window — the questions a job asks (PLAN.md §15.3): conflicts (with a comparison of both items), errors,
 * not enough space; and the list of items that could not be copied. Each opens in its own small window, since the
 * copy window is too small to hold them. */
#pragma once

#include <adwaita.h>

#include "cw_engine.h"

G_BEGIN_DECLS

/* Shows the dialog for @q and answers @job with the choice. Closing the dialog skips the item (cancels the job for
 * "not enough space"). If @job is cancelled meanwhile the dialog closes by itself. */
void cw_question_present (CwJob      *job,
                          CwQuestion *q);

/* Lists the job's failures. */
void cw_failures_present (CwJob *job);

/* "Stop all transfers?" for closing the window while copying. Calls @done (TRUE = stop) with @data. */
void cw_stop_all_present (GtkWindow *parent,
                          void      (*done) (gboolean stop, gpointer data),
                          gpointer   data);

G_END_DECLS
