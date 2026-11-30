/* Copy dialog — handing a job to the copy process (PLAN.md §15.2): a job file in $XDG_RUNTIME_DIR, then
 * `nautilus-utils-copy --job FILE`, started from a worker thread. No Nautilus types (tested on its own). */
#pragma once

#include <gio/gio.h>

#include "cw_util.h"

G_BEGIN_DECLS

/* The copy process's path (new string), or NULL if there is none: $NU_CP_HELPER if set (tests), else next to this
 * module's real file (a development build: build/src/copier/), else the installed one in @libexecdir. */
char *cp_launch_find_helper (const char *libexecdir);

/* Writes the job file into @dir (created 0700 if missing). Returns its path (new string) or NULL with @error. */
char *cp_launch_write_job (const char *dir,
                           CwOp        op,
                           GFile      *destination,
                           GFile     **sources,
                           guint       n_sources,
                           GError    **error);

/* Called on the main context when the copy process was started (@ok) or couldn't be (@ok FALSE). */
typedef void (*CpLaunchDone) (gboolean ok,
                              gpointer data);

/* Writes the job and starts @helper with it, off the main thread. @token (may be NULL): a startup / activation token
 * so the copy window may take the focus. @done may be NULL; @data is passed to it and freed with @destroy afterwards. */
void cp_launch_job (const char     *helper,
                    const char     *token,
                    CwOp            op,
                    GFile          *destination,
                    GFile         **sources,
                    guint           n_sources,
                    CpLaunchDone    done,
                    gpointer        data,
                    GDestroyNotify  destroy);

G_END_DECLS
