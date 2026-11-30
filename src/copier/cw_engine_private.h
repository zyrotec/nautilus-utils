/* Copy engine — test-only hooks (PLAN.md §15.8 Phase 1). Not used by the copy process itself. */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Called (in the worker) with the temporary file of a verified copy after it was written and before it is read
 * back, so a test can damage it. NULL in normal use. */
typedef void (*CwJobTestHook) (GFile *temp);
extern CwJobTestHook cw_job_test_after_write;

/* Debugging (the copy process sets it from NU_CW_THROTTLE): copies go no faster than this many bytes per second,
 * so the window can be looked at. 0 in normal use. */
extern double cw_job_test_throttle;

G_END_DECLS
