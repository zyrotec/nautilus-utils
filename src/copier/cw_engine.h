/* Copy process — the copy engine (PLAN.md §15.3). GLib/GIO only.
 *
 * A CwJob copies or moves a list of sources into one destination folder in a worker thread:
 *   scan (count items and bytes) → [wait until the queue lets it start] → copy / move every item → finished.
 * Files are written under a hidden temporary name and renamed when complete (never a half file under the real
 * name, never a damaged existing file). Optional verification re-reads the copy and compares CRC32s. Moves on one
 * filesystem are renames; otherwise each source is deleted only after its copy succeeded.
 *
 * Threading: create, control and connect to a job on one thread with a running main context (the window's);
 * signals are emitted there. The worker only touches the job under its lock. */
#pragma once

#include <gio/gio.h>

#include "cw_util.h"

G_BEGIN_DECLS

typedef enum
{
  CW_PHASE_SCANNING,
  CW_PHASE_WAITING,   /* scanned, waiting for cw_job_grant() (another job uses the same drive) */
  CW_PHASE_COPYING,
  CW_PHASE_VERIFYING, /* reading the current file's copy back */
  CW_PHASE_DONE,      /* finished; see n_failed / n_skipped */
  CW_PHASE_CANCELLED,
} CwPhase;

typedef enum
{
  CW_CONFLICT_ASK,
  CW_CONFLICT_REPLACE,
  CW_CONFLICT_SKIP,
  CW_CONFLICT_KEEP_BOTH,
} CwConflictPolicy;

/* Answers to a question. Which are offered depends on the question (CwQuestion.answers is a bit mask of these). */
typedef enum
{
  CW_ANSWER_NONE      = 0,
  CW_ANSWER_REPLACE   = 1 << 0, /* conflict: replace the existing file */
  CW_ANSWER_MERGE     = 1 << 1, /* conflict, folder onto folder: copy into it */
  CW_ANSWER_SKIP      = 1 << 2, /* conflict or error: leave this item */
  CW_ANSWER_KEEP_BOTH = 1 << 3, /* conflict: give the new one a "name (2)" */
  CW_ANSWER_RETRY     = 1 << 4, /* error: try again */
  CW_ANSWER_CONTINUE  = 1 << 5, /* not enough space: start anyway */
  CW_ANSWER_CANCEL    = 1 << 6, /* any: stop the whole job */
} CwAnswer;

typedef enum
{
  CW_QUESTION_CONFLICT, /* @target exists */
  CW_QUESTION_ERROR,    /* an item failed: @message */
  CW_QUESTION_NO_SPACE, /* the destination looks too small: @message */
} CwQuestionKind;

/* A question the job waits on, emitted with the "question" signal. Fields are read-only for the receiver, who
 * answers with cw_job_answer(). Refcounted (cw_question_ref / unref); the signal's receiver may keep a ref. */
typedef struct
{
  CwQuestionKind kind;
  guint          answers;     /* CwAnswer mask offered */
  GFile         *source;      /* owned; the item being copied */
  GFile         *target;      /* owned; where it goes (conflict: the existing item), may be NULL */
  GFileInfo     *source_info; /* owned, may be NULL: type, size, modified time, icon (for the comparison) */
  GFileInfo     *target_info; /* owned, may be NULL */
  char          *message;     /* owned, may be NULL: error text */
} CwQuestion;

CwQuestion *cw_question_ref   (CwQuestion *q);
void        cw_question_unref (CwQuestion *q);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (CwQuestion, cw_question_unref)

/* A snapshot of the job's progress (cw_job_get_progress). Free the strings with cw_progress_clear(). */
typedef struct
{
  CwPhase phase;
  gboolean paused;                 /* asked to pause */
  gboolean parked;                 /* … and actually stopped (a write in progress finishes first) */
  guint64 bytes_done, bytes_total;
  guint   items_done, items_total; /* files (and whole moved items); folders don't count */
  guint   n_failed, n_skipped;
  double  fraction;                /* 0..1 */
  double  speed;                   /* bytes/s, over the last 5 s */
  double  speed_smooth;            /* bytes/s, over the last 10 s (the graph) */
  gint64  eta;                     /* seconds left, -1 while unknown */
  char   *current_name;            /* owned, may be NULL: the item being copied now */
  guint64 current_done, current_size;
  guint64 free_space;              /* destination, bytes; G_MAXUINT64 while unknown */
} CwProgress;

void cw_progress_clear (CwProgress *p);

/* One item that could not be copied (cw_job_get_failures). */
typedef struct
{
  char *path;    /* owned: the source's path or URI for display */
  char *message; /* owned */
} CwFailure;

#define CW_TYPE_JOB (cw_job_get_type ())
G_DECLARE_FINAL_TYPE (CwJob, cw_job, CW, JOB, GObject)

/* Returns a new job (not started). @sources: @n_sources files (the job takes its own refs). */
CwJob *cw_job_new (CwOp    op,
                   GFile  *destination,
                   GFile **sources,
                   guint   n_sources);

CwOp       cw_job_get_op          (CwJob *job);
GFile     *cw_job_get_destination (CwJob *job); /* borrowed */
GFile    **cw_job_get_sources     (CwJob *job,
                                   guint *n);   /* borrowed array */

/* Verification for the files not started yet (can be changed while running). */
void     cw_job_set_verify (CwJob   *job,
                            gboolean verify);
gboolean cw_job_get_verify (CwJob   *job);

/* What to do when an item exists at the destination (default: ask). Set before starting. */
void cw_job_set_conflict_policy (CwJob           *job,
                                 CwConflictPolicy policy);

/* When gated, the job stops after scanning in CW_PHASE_WAITING and emits "scanned" until cw_job_grant(). Set
 * before starting (the queue does). */
void cw_job_set_gated (CwJob   *job,
                       gboolean gated);
void cw_job_grant     (CwJob   *job);

/* The drives the job reads and writes (cw_drive_key), known once "scanned" was emitted; NULL before. Borrowed. */
const char *const *cw_job_get_drive_keys (CwJob *job);

/* Starts the worker. Emits "finished" on this thread's main context when it is done or cancelled. */
void cw_job_start (CwJob *job);

void     cw_job_set_paused (CwJob   *job,
                            gboolean paused);
void     cw_job_cancel     (CwJob   *job);
gboolean cw_job_is_running (CwJob   *job); /* started and not finished */

/* Answers the question the job is waiting on. @all: also for later questions of the same kind (and, for
 * conflicts, the same type of item). */
void cw_job_answer (CwJob      *job,
                    CwQuestion *q,
                    CwAnswer    answer,
                    gboolean    all);

/* Fills @out with the job's progress now. */
void cw_job_get_progress (CwJob      *job,
                          CwProgress *out);

/* The items that failed, once finished (borrowed array of CwFailure*, valid while the job lives). */
GPtrArray *cw_job_get_failures (CwJob *job);

G_END_DECLS
