/* Copy process — pure helpers (PLAN.md §15): job files, new names, text for the window, speed maths, drives.
 * GLib/GIO only, so the tests can use them directly. */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum
{
  CW_OP_COPY,
  CW_OP_MOVE,
} CwOp;

/* ---- Job files: what Files hands to the copy process (PLAN.md §15.2) ---------------------------------------- */

/* Returns a newly allocated job file text (free with g_free). @sources: @n_sources URIs. */
char *cw_jobfile_format (CwOp               op,
                         const char        *destination,
                         const char *const *sources,
                         guint              n_sources);

/* Parses a job file. On success fills @op, @destination (new string, caller frees) and @sources (new
 * NULL-terminated array, caller frees with g_strfreev) and returns TRUE. */
gboolean cw_jobfile_parse (const char  *text,
                           CwOp        *op,
                           char       **destination,
                           char      ***sources,
                           GError     **error);

/* ---- Names -------------------------------------------------------------------------------------------------- */

typedef enum
{
  CW_NAME_COPY,   /* "name (Copy).ext", then "name (Copy 2).ext" … (copying into the same folder, like Files) */
  CW_NAME_NUMBER, /* "name (2).ext", "name (3).ext" … (Keep Both) */
} CwNameKind;

/* Returns a new string: @name with the @n-th variant of @kind before its extension (folders: at the end).
 * CW_NAME_COPY: n = 1 → "(Copy)", n ≥ 2 → "(Copy n)". CW_NAME_NUMBER: n ≥ 2 → "(n)". */
char *cw_name_variant (const char *name,
                       gboolean    is_dir,
                       CwNameKind  kind,
                       guint       n);

/* Returns a new string: the hidden temporary name a file is written under before it gets its real name
 * (".name.nu-part", ".name.2.nu-part" for @n ≥ 2). */
char *cw_temp_name (const char *name,
                    guint       n);

/* TRUE if @name looks like one of our temporary files. */
gboolean cw_is_temp_name (const char *name);

/* ---- Text for the window ------------------------------------------------------------------------------------ */

/* Returns a new string like "125 MB/s" (decimal units, as Files shows sizes). */
char *cw_format_speed (double bytes_per_second);

/* Returns a new string like "1 min 15 sec left", "45 sec left", "2 h 5 min left"; < 0 → "Calculating…". */
char *cw_format_eta (gint64 seconds);

/* A "nice" top for a speed scale reaching @max: 1, 2 or 5 × 10ⁿ, ≥ @max (1 MB/s for nothing). */
double cw_scale_top (double max);
/* Returns a new string like "200 MB/s" (scale labels: no decimals). */
char  *cw_format_scale (double bytes_per_second);

/* ---- Speed and time left ------------------------------------------------------------------------------------ */

#define CW_SPEED_SAMPLES 128 /* at most one per 200 ms (cw_speed_add): over 25 s */

/* Recent (time, bytes done) samples. Plain value type: no allocation, zero-initialise or cw_speed_reset(). */
typedef struct
{
  gint64  t[CW_SPEED_SAMPLES];     /* monotonic µs */
  guint64 bytes[CW_SPEED_SAMPLES]; /* total bytes done at t */
  guint   head;                    /* next slot */
  guint   count;
  double  smoothed;                /* bytes/s, exponential average (recent speed) */
  gint64  smoothed_t;              /* when @smoothed was last updated, or 0 */
  gint64  first_t;                 /* the first sample since the last reset (for the average behind the time left) */
  guint64 first_bytes;
} CwSpeed;

void   cw_speed_reset (CwSpeed *s);
/* Adds a sample; @bytes_done must not go down (it is ignored if it does). */
void   cw_speed_add   (CwSpeed *s,
                       gint64   now_us,
                       guint64  bytes_done);
/* Bytes per second over the last @window_us (0 until two samples span ≥ 250 ms). */
double cw_speed_rate  (const CwSpeed *s,
                       gint64         window_us);
/* Seconds left for @remaining bytes, or -1 while unknown: at the average speed since the last reset (steady through
 * a destination's stalls) once that spans 3 s, before that at the smoothed speed. */
gint64 cw_speed_eta   (const CwSpeed *s,
                       guint64        remaining);

/* ---- Drives (PLAN.md §15.6 C4) ------------------------------------------------------------------------------- */

/* Returns a new string naming the physical drive @file is on ("disk:sda", "fs:<id>", "mount:<uri>"), for deciding
 * which jobs may run at the same time. Blocking I/O: call it from a worker thread. Never NULL. */
char *cw_drive_key (GFile        *file,
                    GCancellable *cancellable);

/* TRUE if the two NULL-terminated key lists share a key. NULL lists share nothing. */
gboolean cw_keys_overlap (const char *const *a,
                          const char *const *b);

G_END_DECLS
