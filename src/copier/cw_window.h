/* Copy window (PLAN.md §15.4): every job of the copy process as a card; one job → the compact (or expanded) card,
 * several → the queue's rows. Closes when the last card goes. */
#pragma once

#include <adwaita.h>

#include "cw_engine.h"

G_BEGIN_DECLS

#define CW_TYPE_WINDOW (cw_window_get_type ())
G_DECLARE_FINAL_TYPE (CwWindow, cw_window, CW, WINDOW, AdwApplicationWindow)

/* @expanded: a single job starts with More details open. */
CwWindow *cw_window_new     (GtkApplication *app,
                             gboolean        expanded);
typedef enum
{
  CW_TITLE_PERCENT, /* "8% complete" (copy-dialog-title 'percent') */
  CW_TITLE_TIME,    /* "1 h 56 min left" ('time') */
} CwTitleMode;

/* What the title bar shows (and the shell, in Alt+Tab and the overview). */
void      cw_window_set_title_mode (CwWindow   *window,
                                    CwTitleMode mode);

/* The percentage next to the progress bars (copy-dialog-show-percent). */
void      cw_window_set_show_percent (CwWindow *window,
                                      gboolean  show);

/* Adds a card for @job and queues it (starts it when its drives are free). */
void      cw_window_add_job (CwWindow       *window,
                             CwJob          *job);
/* Saves a picture of @window (any GtkWindow) to @path (debugging, PLAN.md §15.8 Phase 2 screenshots). */
gboolean  cw_window_save_png (GtkWindow     *window,
                              const char    *path);
/* Cancels every job (cards of cancelled jobs go away; the window closes when empty). */
void      cw_window_cancel_all (CwWindow    *window);

G_END_DECLS
