/* Copy process — the copy engine (PLAN.md §15.3). See cw_engine.h.
 *
 * Locking: fields marked "lock" are shared between the worker and the main thread and only touched under
 * @lock; "worker" fields belong to the worker thread alone; the rest is set before cw_job_start() and only read
 * afterwards. The worker never emits signals itself: it queues them on the job's main context (emit_on_main). */
#define _GNU_SOURCE 1 /* posix_fadvise, fdatasync, copy_file_range */
#include "cw_engine.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <gio/gfiledescriptorbased.h>
#include <unistd.h>
#include <zlib.h>

#include "cw_engine_private.h"

#define BUFFER_SIZE        (1024 * 1024)      /* read / write step */
#define COPY_RANGE_STEP    (8 * 1024 * 1024)  /* copy_file_range step */
#define WRITEBACK_WINDOW   (32 * 1024 * 1024) /* at most this much written but not yet on the destination */
#define ITEM_WEIGHT        8192               /* progress: what one item counts besides its bytes */
#define FREE_CHECK_US      (2 * G_USEC_PER_SEC)
#define MAX_DEPTH          4096               /* folders nested deeper are reported as errors */
#define SCAN_ATTRS         G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE "," \
                           G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_ID_FILESYSTEM
#define COMPARE_ATTRS      G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," \
                           G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," \
                           G_FILE_ATTRIBUTE_STANDARD_ICON "," G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE "," \
                           G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_THUMBNAIL_PATH

CwJobTestHook cw_job_test_after_write; /* tests only (cw_engine_private.h) */
double cw_job_test_throttle;           /* debugging only (cw_engine_private.h) */

/* ---- The item tree ------------------------------------------------------------------------------------------ */

typedef struct Node Node;
struct Node
{
  char      *name;       /* owned: basename */
  GFile     *src;        /* owned */
  GFileType  type;
  guint64    size;       /* this file's size (0 for folders) */
  guint64    bytes;      /* bytes of the whole subtree to copy (0 for whole moves) */
  guint      items;      /* items of the subtree (files, and 1 for a whole move) */
  gboolean   whole_move; /* moved by one rename, contents not scanned */
  char      *scan_error; /* owned, may be NULL: the folder couldn't be read */
  GPtrArray *children;   /* owned (Node*, freed with node_free), NULL unless a scanned folder */
};

static void
node_free (gpointer p)
{
  Node *n = p;
  if (n == NULL)
    return;
  g_free (n->name);
  g_clear_object (&n->src);
  g_free (n->scan_error);
  g_clear_pointer (&n->children, g_ptr_array_unref);
  g_free (n);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Node, node_free)

/* ---- Questions ---------------------------------------------------------------------------------------------- */

static CwQuestion *
question_new (CwQuestionKind kind,
              guint          answers,
              GFile         *source,
              GFile         *target)
{
  CwQuestion *q = g_atomic_rc_box_new0 (CwQuestion);
  q->kind = kind;
  q->answers = answers | CW_ANSWER_CANCEL;
  q->source = source != NULL ? g_object_ref (source) : NULL;
  q->target = target != NULL ? g_object_ref (target) : NULL;
  return q;
}

static void
question_clear (gpointer p)
{
  CwQuestion *q = p;
  g_clear_object (&q->source);
  g_clear_object (&q->target);
  g_clear_object (&q->source_info);
  g_clear_object (&q->target_info);
  g_free (q->message);
}

CwQuestion *
cw_question_ref (CwQuestion *q)
{
  return g_atomic_rc_box_acquire (q);
}

void
cw_question_unref (CwQuestion *q)
{
  g_atomic_rc_box_release_full (q, question_clear);
}

void
cw_progress_clear (CwProgress *p)
{
  g_clear_pointer (&p->current_name, g_free);
}

static void
failure_free (gpointer p)
{
  CwFailure *f = p;
  g_free (f->path);
  g_free (f->message);
  g_free (f);
}

/* ---- The job ------------------------------------------------------------------------------------------------ */

enum
{
  SIGNAL_QUESTION,
  SIGNAL_SCANNED,
  SIGNAL_FINISHED,
  N_SIGNALS
};
static guint signals[N_SIGNALS];

/* Conflict classes remembered by "Do this for all" */
enum
{
  CLASS_FILE,     /* file onto file */
  CLASS_DIR,      /* folder onto folder */
  CLASS_MISMATCH, /* file onto folder or the other way round */
  N_CLASSES
};

struct _CwJob
{
  GObject           parent_instance;

  CwOp              op;
  GFile            *dest;         /* owned */
  GPtrArray        *sources;      /* owned (GFile*) */
  CwConflictPolicy  policy;
  gboolean          gated;
  GMainContext     *context;      /* owned: where signals are emitted */
  GCancellable     *cancellable;  /* owned */

  GMutex            lock;
  GCond             cond;
  /* lock: */
  gboolean          started, running;
  gboolean          verify, paused, granted, cancelled;
  gboolean          parked;       /* the worker is waiting because of the pause */
  CwQuestion       *pending;      /* owned ref: the question waited on, or NULL */
  CwAnswer          answer;
  gboolean          answer_all, answered;
  CwPhase           phase;
  guint64           bytes_done, bytes_total;
  guint             items_done, items_total, n_failed, n_skipped;
  char             *current_name; /* owned */
  guint64           current_done, current_size;
  guint64           free_space;
  CwSpeed           speed;
  char            **keys;         /* owned (NULL-terminated), set once by the worker before "scanned" */
  GPtrArray        *failures;     /* owned (CwFailure*) */

  /* worker: */
  GPtrArray        *roots;        /* owned (Node*) */
  CwAnswer          class_all[N_CLASSES]; /* remembered conflict answer per class, or NONE */
  gboolean          skip_all_errors;
  guint64           base_bytes;   /* bytes of the items finished so far */
  gint64            last_free_check;
  gint64            throttle_t0;  /* debugging: when the throttled copying started, or 0 */
  char             *dest_fs;      /* owned: the destination's filesystem id, may be NULL */
  guchar           *buffer;       /* owned, BUFFER_SIZE, verified copies only */
};

G_DEFINE_FINAL_TYPE (CwJob, cw_job, G_TYPE_OBJECT)

static void
cw_job_finalize (GObject *object)
{
  CwJob *job = CW_JOB (object);
  g_clear_object (&job->dest);
  g_clear_pointer (&job->sources, g_ptr_array_unref);
  g_clear_pointer (&job->context, g_main_context_unref);
  g_clear_object (&job->cancellable);
  g_clear_pointer (&job->pending, cw_question_unref);
  g_free (job->current_name);
  g_strfreev (job->keys);
  g_clear_pointer (&job->failures, g_ptr_array_unref);
  g_clear_pointer (&job->roots, g_ptr_array_unref);
  g_free (job->dest_fs);
  g_free (job->buffer);
  g_mutex_clear (&job->lock);
  g_cond_clear (&job->cond);
  G_OBJECT_CLASS (cw_job_parent_class)->finalize (object);
}

static void
cw_job_class_init (CwJobClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = cw_job_finalize;
  /* question (CwQuestion *q): answer with cw_job_answer(); unanswered questions without a handler are skipped. */
  signals[SIGNAL_QUESTION] = g_signal_new ("question", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                           NULL, G_TYPE_NONE, 1, G_TYPE_POINTER);
  signals[SIGNAL_SCANNED] = g_signal_new ("scanned", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                          NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_FINISHED] = g_signal_new ("finished", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                           NULL, G_TYPE_NONE, 0);
}

static void
cw_job_init (CwJob *job)
{
  g_mutex_init (&job->lock);
  g_cond_init (&job->cond);
  job->sources = g_ptr_array_new_with_free_func (g_object_unref);
  job->failures = g_ptr_array_new_with_free_func (failure_free);
  job->roots = g_ptr_array_new_with_free_func (node_free);
  job->cancellable = g_cancellable_new ();
  job->context = g_main_context_ref_thread_default ();
  job->free_space = G_MAXUINT64;
  job->phase = CW_PHASE_SCANNING;
}

CwJob *
cw_job_new (CwOp    op,
            GFile  *destination,
            GFile **sources,
            guint   n_sources)
{
  CwJob *job = g_object_new (CW_TYPE_JOB, NULL);
  job->op = op;
  job->dest = g_object_ref (destination);
  for (guint i = 0; i < n_sources; i++)
    g_ptr_array_add (job->sources, g_object_ref (sources[i]));
  return job;
}

CwOp
cw_job_get_op (CwJob *job)
{
  return job->op;
}

GFile *
cw_job_get_destination (CwJob *job)
{
  return job->dest;
}

GFile **
cw_job_get_sources (CwJob *job,
                    guint *n)
{
  *n = job->sources->len;
  return (GFile **) job->sources->pdata;
}

void
cw_job_set_verify (CwJob   *job,
                   gboolean verify)
{
  g_mutex_lock (&job->lock);
  job->verify = verify;
  g_mutex_unlock (&job->lock);
}

gboolean
cw_job_get_verify (CwJob *job)
{
  g_mutex_lock (&job->lock);
  gboolean v = job->verify;
  g_mutex_unlock (&job->lock);
  return v;
}

void
cw_job_set_conflict_policy (CwJob           *job,
                            CwConflictPolicy policy)
{
  g_return_if_fail (!job->started);
  job->policy = policy;
}

void
cw_job_set_gated (CwJob   *job,
                  gboolean gated)
{
  g_return_if_fail (!job->started);
  job->gated = gated;
}

void
cw_job_grant (CwJob *job)
{
  g_mutex_lock (&job->lock);
  job->granted = TRUE;
  g_cond_broadcast (&job->cond);
  g_mutex_unlock (&job->lock);
}

const char *const *
cw_job_get_drive_keys (CwJob *job)
{
  g_mutex_lock (&job->lock);
  const char *const *k = (const char *const *) job->keys; /* set once, never changed afterwards */
  g_mutex_unlock (&job->lock);
  return k;
}

void
cw_job_set_paused (CwJob   *job,
                   gboolean paused)
{
  g_mutex_lock (&job->lock);
  if (job->paused != paused)
    {
      job->paused = paused;
      cw_speed_reset (&job->speed); /* don't average the pause into the speed */
      g_cond_broadcast (&job->cond);
    }
  g_mutex_unlock (&job->lock);
}

void
cw_job_cancel (CwJob *job)
{
  g_mutex_lock (&job->lock);
  job->cancelled = TRUE;
  g_cond_broadcast (&job->cond);
  g_mutex_unlock (&job->lock);
  g_cancellable_cancel (job->cancellable);
}

gboolean
cw_job_is_running (CwJob *job)
{
  g_mutex_lock (&job->lock);
  gboolean r = job->running;
  g_mutex_unlock (&job->lock);
  return r;
}

void
cw_job_answer (CwJob      *job,
               CwQuestion *q,
               CwAnswer    answer,
               gboolean    all)
{
  g_mutex_lock (&job->lock);
  if (job->pending == q && !job->answered && (q->answers & answer) != 0)
    {
      job->answer = answer;
      job->answer_all = all;
      job->answered = TRUE;
      g_cond_broadcast (&job->cond);
    }
  g_mutex_unlock (&job->lock);
}

void
cw_job_get_progress (CwJob      *job,
                     CwProgress *out)
{
  gint64 now = g_get_monotonic_time ();
  g_mutex_lock (&job->lock);
  out->phase = job->phase;
  out->paused = job->paused;
  out->parked = job->parked;
  out->bytes_done = job->bytes_done;
  out->bytes_total = job->bytes_total;
  out->items_done = job->items_done;
  out->items_total = job->items_total;
  out->n_failed = job->n_failed;
  out->n_skipped = job->n_skipped;
  out->current_name = g_strdup (job->current_name);
  out->current_done = job->current_done;
  out->current_size = job->current_size;
  out->free_space = job->free_space;
  double total = (double) job->bytes_total + (double) job->items_total * ITEM_WEIGHT;
  double done = (double) job->bytes_done + (double) job->items_done * ITEM_WEIGHT;
  out->fraction = job->phase == CW_PHASE_DONE ? 1.0 : total > 0 ? CLAMP (done / total, 0.0, 1.0) : 0.0;
  gboolean moving = job->phase == CW_PHASE_COPYING || job->phase == CW_PHASE_VERIFYING;
  if (moving && !job->paused)
    {
      cw_speed_add (&job->speed, now, job->bytes_done);
      out->speed = cw_speed_rate (&job->speed, 5 * G_USEC_PER_SEC);
      out->speed_smooth = cw_speed_rate (&job->speed, 10 * G_USEC_PER_SEC);
      out->eta = cw_speed_eta (&job->speed, job->bytes_total - MIN (job->bytes_done, job->bytes_total));
    }
  else
    {
      out->speed = out->speed_smooth = 0;
      out->eta = job->phase == CW_PHASE_DONE ? 0 : -1;
    }
  g_mutex_unlock (&job->lock);
}

GPtrArray *
cw_job_get_failures (CwJob *job)
{
  return job->failures; /* only appended to by the worker; read after "finished" */
}

/* ---- Signals from the worker -------------------------------------------------------------------------------- */

typedef struct
{
  CwJob      *job; /* owned ref */
  guint       sig;
  CwQuestion *q;   /* owned ref, may be NULL */
} Emit;

static void
emit_free (gpointer p)
{
  Emit *e = p;
  g_object_unref (e->job);
  g_clear_pointer (&e->q, cw_question_unref);
  g_free (e);
}

static gboolean
emit_cb (gpointer data)
{
  Emit *e = data;
  if (e->sig == SIGNAL_QUESTION)
    {
      gboolean handled = g_signal_has_handler_pending (e->job, signals[SIGNAL_QUESTION], 0, FALSE);
      g_signal_emit (e->job, signals[SIGNAL_QUESTION], 0, e->q);
      if (!handled) /* nobody to ask: leave the item (or start anyway when short of space) */
        cw_job_answer (e->job, e->q, e->q->kind == CW_QUESTION_NO_SPACE ? CW_ANSWER_CONTINUE : CW_ANSWER_SKIP,
                       FALSE);
    }
  else
    g_signal_emit (e->job, signals[e->sig], 0);
  return G_SOURCE_REMOVE;
}

static void
emit_on_main (CwJob      *job,
              guint       sig,
              CwQuestion *q)
{
  Emit *e = g_new0 (Emit, 1); /* freed by emit_free */
  e->job = g_object_ref (job);
  e->sig = sig;
  e->q = q != NULL ? cw_question_ref (q) : NULL;
  g_main_context_invoke_full (job->context, G_PRIORITY_DEFAULT, emit_cb, e, emit_free);
}

/* ---- Worker helpers ----------------------------------------------------------------------------------------- */

static gboolean
is_cancelled (CwJob *job)
{
  g_mutex_lock (&job->lock);
  gboolean c = job->cancelled;
  g_mutex_unlock (&job->lock);
  return c;
}

/* Waits while paused. FALSE if the job was cancelled. */
static gboolean
wait_unpaused (CwJob *job)
{
  g_mutex_lock (&job->lock);
  while (job->paused && !job->cancelled)
    {
      job->parked = TRUE;
      g_cond_wait (&job->cond, &job->lock);
    }
  job->parked = FALSE;
  gboolean ok = !job->cancelled;
  g_mutex_unlock (&job->lock);
  return ok;
}

/* Asks @q (taking a ref) and waits for the answer. CANCEL also cancels the job. */
static CwAnswer
ask (CwJob      *job,
     CwQuestion *q,
     gboolean   *all)
{
  g_mutex_lock (&job->lock);
  if (job->cancelled)
    {
      g_mutex_unlock (&job->lock);
      return CW_ANSWER_CANCEL;
    }
  g_clear_pointer (&job->pending, cw_question_unref);
  job->pending = cw_question_ref (q);
  job->answered = FALSE;
  g_mutex_unlock (&job->lock);

  emit_on_main (job, SIGNAL_QUESTION, q);

  g_mutex_lock (&job->lock);
  while (!job->answered && !job->cancelled)
    g_cond_wait (&job->cond, &job->lock);
  CwAnswer a = job->answered ? job->answer : CW_ANSWER_CANCEL;
  if (all != NULL)
    *all = job->answered && job->answer_all;
  g_clear_pointer (&job->pending, cw_question_unref);
  g_mutex_unlock (&job->lock);
  if (a == CW_ANSWER_CANCEL)
    cw_job_cancel (job);
  return a;
}

static void
set_current (CwJob      *job,
             const char *name,
             guint64     size,
             CwPhase     phase)
{
  g_mutex_lock (&job->lock);
  g_free (job->current_name);
  job->current_name = g_strdup (name);
  job->current_size = size;
  job->current_done = 0;
  job->phase = phase;
  g_mutex_unlock (&job->lock);
}

/* The current file has @done bytes written. */
static void
set_file_progress (CwJob  *job,
                   guint64 done)
{
  g_mutex_lock (&job->lock);
  job->current_done = done;
  if (job->phase == CW_PHASE_COPYING)
    job->bytes_done = job->base_bytes + MIN (done, job->current_size);
  g_mutex_unlock (&job->lock);
}

/* @n items with @bytes are done (copied, skipped or failed). */
static void
account (CwJob  *job,
         guint   items,
         guint64 bytes,
         guint   failed,
         guint   skipped)
{
  g_mutex_lock (&job->lock);
  job->base_bytes += bytes;
  job->bytes_done = job->base_bytes;
  job->items_done += items;
  job->n_failed += failed;
  job->n_skipped += skipped;
  job->current_done = 0;
  g_mutex_unlock (&job->lock);
}

/* The totals grew (a move that couldn't be a rename is now copied). */
static void
grow_totals (CwJob  *job,
             gint    items,
             guint64 bytes)
{
  g_mutex_lock (&job->lock);
  job->items_total = (guint) MAX ((gint) job->items_total + items, 0);
  job->bytes_total += bytes;
  g_mutex_unlock (&job->lock);
}

static void
add_failure (CwJob      *job,
             GFile      *file,
             const char *message)
{
  CwFailure *f = g_new0 (CwFailure, 1); /* owned by job->failures */
  f->path = g_file_get_parse_name (file);
  f->message = g_strdup (message);
  g_mutex_lock (&job->lock);
  g_ptr_array_add (job->failures, f);
  g_mutex_unlock (&job->lock);
}

static void
refresh_free_space (CwJob *job,
                    gboolean force)
{
  gint64 now = g_get_monotonic_time ();
  if (!force && now - job->last_free_check < FREE_CHECK_US)
    return;
  job->last_free_check = now;
  g_autoptr (GFileInfo) info = g_file_query_filesystem_info (job->dest, G_FILE_ATTRIBUTE_FILESYSTEM_FREE, NULL,
                                                             NULL);
  if (info == NULL || !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
    return;
  guint64 free_space = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
  g_mutex_lock (&job->lock);
  job->free_space = free_space;
  g_mutex_unlock (&job->lock);
}

/* ---- Scanning ----------------------------------------------------------------------------------------------- */

static Node *
node_new (GFile     *src,
          GFileInfo *info)
{
  Node *n = g_new0 (Node, 1); /* freed with node_free */
  n->src = g_object_ref (src);
  n->name = g_file_get_basename (src);
  n->type = info != NULL ? g_file_info_get_file_type (info) : G_FILE_TYPE_UNKNOWN;
  if (n->type == G_FILE_TYPE_REGULAR && info != NULL && /* links and special files: no bytes to copy */
      g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
    n->size = (guint64) MAX (g_file_info_get_size (info), 0);
  return n;
}

/* Reads @n's folder: every child as a node (whole moves when @whole, otherwise scanned recursively). Sets
 * @n->bytes / items. On error sets @n->scan_error. */
static void
scan_children (CwJob   *job,
               Node    *n,
               gboolean whole,
               guint    depth)
{
  g_clear_pointer (&n->children, g_ptr_array_unref);
  g_clear_pointer (&n->scan_error, g_free);
  n->children = g_ptr_array_new_with_free_func (node_free);
  n->bytes = 0;
  n->items = 0;
  if (depth > MAX_DEPTH)
    {
      n->scan_error = g_strdup ("The folders are nested too deeply.");
      return;
    }
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileEnumerator) e = g_file_enumerate_children (n->src, SCAN_ATTRS,
                                                             G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancellable,
                                                             &error);
  while (e != NULL)
    {
      GFileInfo *info = NULL; /* borrowed from the enumerator */
      GFile *child = NULL;    /* borrowed */
      if (!g_file_enumerator_iterate (e, &info, &child, job->cancellable, &error) || info == NULL)
        break;
      Node *c = node_new (child, info);
      g_ptr_array_add (n->children, c);
      if (whole)
        {
          c->whole_move = TRUE;
          c->items = 1;
        }
      else if (c->type == G_FILE_TYPE_DIRECTORY)
        scan_children (job, c, FALSE, depth + 1);
      else
        {
          c->bytes = c->size;
          c->items = 1;
        }
      n->bytes += c->bytes;
      n->items += c->items;
    }
  if (error != NULL && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    n->scan_error = g_strdup (error->message);
}

static void
scan (CwJob *job)
{
  g_autoptr (GFileInfo) dinfo = g_file_query_info (job->dest, G_FILE_ATTRIBUTE_ID_FILESYSTEM,
                                                   G_FILE_QUERY_INFO_NONE, job->cancellable, NULL);
  job->dest_fs = dinfo != NULL ? g_strdup (g_file_info_get_attribute_string (dinfo, G_FILE_ATTRIBUTE_ID_FILESYSTEM))
                               : NULL;
  guint64 bytes = 0;
  guint items = 0;
  for (guint i = 0; i < job->sources->len && !is_cancelled (job); i++)
    {
      GFile *src = job->sources->pdata[i];
      g_autoptr (GError) error = NULL;
      g_autoptr (GFileInfo) info = g_file_query_info (src, SCAN_ATTRS, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                      job->cancellable, &error);
      Node *n = node_new (src, info);
      g_ptr_array_add (job->roots, n);
      if (info == NULL)
        {
          n->scan_error = g_strdup (error->message);
          n->items = 1;
        }
      else if (job->op == CW_OP_MOVE && job->dest_fs != NULL &&
               g_strcmp0 (g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM), job->dest_fs) == 0)
        {
          n->whole_move = TRUE;
          n->items = 1;
        }
      else if (n->type == G_FILE_TYPE_DIRECTORY)
        scan_children (job, n, FALSE, 1);
      else
        {
          n->bytes = n->size;
          n->items = 1;
        }
      bytes += n->bytes;
      items += n->items;
    }

  /* Drives: the destination's and every source's (C4) */
  g_autoptr (GStrvBuilder) b = g_strv_builder_new ();
  g_autoptr (GPtrArray) seen = g_ptr_array_new_with_free_func (g_free);
  g_ptr_array_add (seen, cw_drive_key (job->dest, job->cancellable));
  for (guint i = 0; i < job->sources->len; i++)
    {
      g_autofree char *k = cw_drive_key (job->sources->pdata[i], job->cancellable);
      if (!g_ptr_array_find_with_equal_func (seen, k, g_str_equal, NULL))
        g_ptr_array_add (seen, g_steal_pointer (&k));
    }
  for (guint i = 0; i < seen->len; i++)
    g_strv_builder_add (b, seen->pdata[i]);

  g_mutex_lock (&job->lock);
  job->bytes_total = bytes;
  job->items_total = items;
  job->keys = g_strv_builder_end (b);
  if (job->gated)
    job->phase = CW_PHASE_WAITING;
  g_mutex_unlock (&job->lock);
  refresh_free_space (job, TRUE);
}

/* ---- Copying ------------------------------------------------------------------------------------------------ */

/* Debugging (cw_job_test_throttle): sleeps so the job goes no faster than the throttle. At most 200 ms at a time,
 * so pause and cancel stay quick. */
static void
throttle (CwJob *job)
{
  if (cw_job_test_throttle <= 0)
    return;
  gint64 now = g_get_monotonic_time ();
  if (job->throttle_t0 == 0)
    job->throttle_t0 = now;
  g_mutex_lock (&job->lock);
  guint64 done = job->bytes_done;
  g_mutex_unlock (&job->lock);
  /* A little up and down, like a real drive, so the speed graph has something to show */
  double t = (double) (now - job->throttle_t0) / G_USEC_PER_SEC;
  double rate = cw_job_test_throttle * (1.0 + 0.12 * sin (t * 1.3) + 0.06 * sin (t * 3.7));
  gint64 due = job->throttle_t0 + (gint64) ((double) done / rate * G_USEC_PER_SEC);
  if (due > now)
    g_usleep ((gulong) MIN (due - now, 200000));
}

static void
on_copy_progress (goffset  current,
                  goffset  total,
                  gpointer data)
{
  (void) total;
  CwJob *job = data;
  set_file_progress (job, (guint64) MAX (current, 0));
  throttle (job);
  wait_unpaused (job); /* pausing blocks the copy right here; a cancel wakes it and g_file_copy stops */
}

/* Copies the regular file @n into the new file @temp in steps, so the progress moves and a pause takes effect within
 * one step. Local files: copy_file_range (8 MiB per call: the kernel copies, reflinks where the filesystem can),
 * falling back to read / write (1 MiB) when the two files can't use it. With @verify always read / write computing
 * CRC32s, then the copy is flushed to the disk, dropped from the page cache, read back and compared.
 * Returns FALSE with @error on failure (the caller deletes @temp). */
static gboolean
copy_stream (CwJob   *job,
             Node    *n,
             GFile   *temp,
             gboolean verify,
             GError **error)
{
  if (job->buffer == NULL)
    job->buffer = g_malloc (BUFFER_SIZE);
  g_autoptr (GFileInputStream) in = g_file_read (n->src, job->cancellable, error);
  if (in == NULL)
    return FALSE;
  g_autoptr (GFileOutputStream) out = g_file_create (temp, G_FILE_CREATE_NONE, job->cancellable, error);
  if (out == NULL)
    return FALSE;
  int fd_in = G_IS_FILE_DESCRIPTOR_BASED (in) ? g_file_descriptor_based_get_fd (G_FILE_DESCRIPTOR_BASED (in)) : -1;
  int fd_out = G_IS_FILE_DESCRIPTOR_BASED (out) ? g_file_descriptor_based_get_fd (G_FILE_DESCRIPTOR_BASED (out)) : -1;
  gboolean in_kernel = !verify && fd_in >= 0 && fd_out >= 0;
  uLong crc = crc32 (0L, Z_NULL, 0);
  guint64 done = 0;
  for (;;)
    {
      if (!wait_unpaused (job) || g_cancellable_set_error_if_cancelled (job->cancellable, error))
        {
          if (error != NULL && *error == NULL)
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
          return FALSE;
        }
      gssize r;
      if (in_kernel)
        {
          r = copy_file_range (fd_in, NULL, fd_out, NULL, COPY_RANGE_STEP, 0);
          if (r < 0 && done == 0 && (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP ||
                                     errno == EBADF || errno == EPERM))
            {
              in_kernel = FALSE; /* e.g. across filesystems: read and write instead */
              continue;
            }
          if (r < 0)
            {
              int e = errno;
              g_set_error (error, G_IO_ERROR, g_io_error_from_errno (e), "Error copying: %s", g_strerror (e));
              return FALSE;
            }
        }
      else
        {
          r = g_input_stream_read (G_INPUT_STREAM (in), job->buffer, BUFFER_SIZE, job->cancellable, error);
          if (r < 0)
            return FALSE;
          if (r > 0)
            {
              if (verify)
                crc = crc32 (crc, job->buffer, (uInt) r);
              if (!g_output_stream_write_all (G_OUTPUT_STREAM (out), job->buffer, (gsize) r, NULL, job->cancellable,
                                              error))
                return FALSE;
            }
        }
      if (r == 0)
        break;
      done += (guint64) r;
      /* Honest progress: start writing what was just copied out to the destination, and wait for what was copied a
       * window ago. Without it a slow destination (USB stick, network share) takes the whole file into the page
       * cache at once — the bar runs ahead, then sits at the file's end while it closes (owner's report §15.14). */
      if (fd_out >= 0)
        {
          sync_file_range (fd_out, (off64_t) (done - (guint64) r), r, SYNC_FILE_RANGE_WRITE);
          if (done > WRITEBACK_WINDOW)
            sync_file_range (fd_out, 0, (off64_t) (done - WRITEBACK_WINDOW),
                             SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
        }
      set_file_progress (job, done);
      throttle (job);
    }
  if (!g_output_stream_flush (G_OUTPUT_STREAM (out), job->cancellable, error))
    return FALSE;
  /* On the disk before reading it back, or the check would only read the page cache. */
  if (verify && fd_out >= 0 && fdatasync (fd_out) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not write the copy to the disk");
      return FALSE;
    }
  if (!g_output_stream_close (G_OUTPUT_STREAM (out), job->cancellable, error))
    return FALSE;
  g_file_copy_attributes (n->src, temp, G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA, job->cancellable,
                          NULL); /* best effort, like g_file_copy */
  if (!verify)
    return TRUE;

  if (cw_job_test_after_write != NULL)
    cw_job_test_after_write (temp);

  set_current (job, n->name, done, CW_PHASE_VERIFYING);
  g_autoptr (GFileInputStream) back = g_file_read (temp, job->cancellable, error);
  if (back == NULL)
    return FALSE;
  if (G_IS_FILE_DESCRIPTOR_BASED (back))
    posix_fadvise (g_file_descriptor_based_get_fd (G_FILE_DESCRIPTOR_BASED (back)), 0, 0, POSIX_FADV_DONTNEED);
  uLong crc2 = crc32 (0L, Z_NULL, 0);
  guint64 read_back = 0;
  for (;;)
    {
      if (!wait_unpaused (job))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
          return FALSE;
        }
      gssize r = g_input_stream_read (G_INPUT_STREAM (back), job->buffer, BUFFER_SIZE, job->cancellable, error);
      if (r < 0)
        return FALSE;
      if (r == 0)
        break;
      crc2 = crc32 (crc2, job->buffer, (uInt) r);
      read_back += (guint64) r;
      set_file_progress (job, read_back);
    }
  g_mutex_lock (&job->lock);
  job->phase = CW_PHASE_COPYING;
  g_mutex_unlock (&job->lock);
  if (crc2 != crc || read_back != done)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Verification failed: the copy is different from the original.");
      return FALSE;
    }
  return TRUE;
}

/* Copies one non-folder item to @target (replacing what is there when @replace): native destinations through a
 * hidden temporary file renamed at the end. */
static gboolean
copy_file (CwJob   *job,
           Node    *n,
           GFile   *target,
           gboolean replace,
           GError **error)
{
  set_current (job, n->name, n->size, CW_PHASE_COPYING);
  g_mutex_lock (&job->lock);
  gboolean verify = job->verify && n->type == G_FILE_TYPE_REGULAR;
  g_mutex_unlock (&job->lock);

  gboolean native = g_file_is_native (target);
  g_autoptr (GFile) parent = g_file_get_parent (target);
  g_autoptr (GFile) temp = NULL;
  if (native && parent != NULL)
    {
      g_autofree char *base = g_file_get_basename (target);
      for (guint i = 1; temp == NULL && i < 1000; i++)
        {
          g_autofree char *tn = cw_temp_name (base, i);
          g_autoptr (GFile) t = g_file_get_child (parent, tn);
          if (!g_file_query_exists (t, NULL))
            temp = g_steal_pointer (&t);
        }
    }
  if (temp == NULL)
    temp = g_object_ref (target);
  gboolean direct = g_file_equal (temp, target);

  /* Our own loop for regular files whenever one side is local or we verify (steady progress, pause, verification:
   * GIO's copy to a network share or phone reports progress only now and then); GIO's copy for links, special files
   * and between two remote places (it may copy on the server). */
  gboolean own = n->type == G_FILE_TYPE_REGULAR && (verify || g_file_is_native (n->src) || native);
  gboolean ok;
  if (own)
    {
      if (direct && replace && !g_file_delete (target, job->cancellable, error))
        return FALSE;
      ok = copy_stream (job, n, temp, verify, error);
    }
  else
    {
      GFileCopyFlags flags = G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA;
      if (direct && replace)
        flags |= G_FILE_COPY_OVERWRITE;
      ok = g_file_copy (n->src, temp, flags, job->cancellable, on_copy_progress, job, error);
    }
  if (ok && !direct)
    ok = g_file_move (temp, target,
                      G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE |
                        (replace ? G_FILE_COPY_OVERWRITE : 0),
                      job->cancellable, NULL, NULL, error);
  if (!ok && !direct)
    g_file_delete (temp, NULL, NULL); /* never leave a half file behind */
  return ok;
}

/* Runs @op until it succeeds or the user gives up on it (error question: Retry / Skip / Skip All / Cancel).
 * Records the failure. Returns TRUE on success. */
typedef gboolean (*StepFunc) (CwJob *job, Node *n, GFile *target, gboolean replace, GError **error);

static gboolean
retrying (CwJob   *job,
          Node    *n,
          GFile   *target,
          gboolean replace,
          StepFunc step)
{
  for (;;)
    {
      g_autoptr (GError) error = NULL;
      if (step (job, n, target, replace, &error))
        return TRUE;
      if (is_cancelled (job) || g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return FALSE;
      const char *msg = error != NULL ? error->message : "Unknown error";
      if (job->skip_all_errors)
        {
          add_failure (job, n->src, msg);
          return FALSE;
        }
      g_autoptr (CwQuestion) q = question_new (CW_QUESTION_ERROR, CW_ANSWER_RETRY | CW_ANSWER_SKIP, n->src, target);
      q->message = g_strdup (msg);
      gboolean all = FALSE;
      CwAnswer a = ask (job, q, &all);
      if (a == CW_ANSWER_RETRY)
        continue;
      if (a == CW_ANSWER_SKIP)
        {
          if (all)
            job->skip_all_errors = TRUE;
          add_failure (job, n->src, msg);
        }
      return FALSE;
    }
}

static gboolean
step_copy (CwJob *job, Node *n, GFile *target, gboolean replace, GError **error)
{
  return copy_file (job, n, target, replace, error);
}

static gboolean
step_mkdir (CwJob *job, Node *n, GFile *target, gboolean replace, GError **error)
{
  (void) n;
  (void) replace;
  return g_file_make_directory (target, job->cancellable, error);
}

static gboolean
step_delete (CwJob *job, Node *n, GFile *target, gboolean replace, GError **error)
{
  (void) target;
  (void) replace;
  return g_file_delete (n->src, job->cancellable, error);
}

static gboolean
step_rename (CwJob *job, Node *n, GFile *target, gboolean replace, GError **error)
{
  set_current (job, n->name, 0, CW_PHASE_COPYING);
  return g_file_move (n->src, target,
                      G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE | G_FILE_COPY_ALL_METADATA |
                        (replace ? G_FILE_COPY_OVERWRITE : 0),
                      job->cancellable, NULL, NULL, error);
}

static gboolean
step_rescan (CwJob *job, Node *n, GFile *target, gboolean replace, GError **error)
{
  (void) target;
  (void) replace;
  scan_children (job, n, FALSE, 1);
  if (n->scan_error != NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, n->scan_error);
      return FALSE;
    }
  return TRUE;
}

/* @n (and everything in it) is done without copying: skipped by the user or failed. */
static void
account_left (CwJob   *job,
              Node    *n,
              gboolean failed)
{
  account (job, n->items, n->bytes, failed ? n->items : 0, failed ? 0 : n->items);
}

/* Queries what is at @target (NULL if nothing). */
static GFileInfo *
query_target (CwJob *job,
              GFile *target)
{
  return g_file_query_info (target, COMPARE_ATTRS, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancellable, NULL);
}

/* A free "name (n)" next to @target. New ref. */
static GFile *
free_name (GFile     *target,
           gboolean   is_dir,
           CwNameKind kind)
{
  g_autoptr (GFile) parent = g_file_get_parent (target);
  g_autofree char *base = g_file_get_basename (target);
  for (guint i = kind == CW_NAME_COPY ? 1 : 2; i < 100000; i++)
    {
      g_autofree char *nm = cw_name_variant (base, is_dir, kind, i);
      g_autoptr (GFile) f = g_file_get_child (parent, nm);
      if (!g_file_query_exists (f, NULL))
        return g_steal_pointer (&f);
    }
  return g_object_ref (target);
}

/* What to do with an item that exists at @target (whose info is @tinfo). Returns REPLACE, MERGE, SKIP,
 * KEEP_BOTH or CANCEL. */
static CwAnswer
resolve_conflict (CwJob     *job,
                  Node      *n,
                  GFile     *target,
                  GFileInfo *tinfo)
{
  gboolean src_dir = n->type == G_FILE_TYPE_DIRECTORY;
  gboolean dst_dir = g_file_info_get_file_type (tinfo) == G_FILE_TYPE_DIRECTORY;
  int cls = src_dir && dst_dir ? CLASS_DIR : !src_dir && !dst_dir ? CLASS_FILE : CLASS_MISMATCH;
  guint answers = cls == CLASS_DIR    ? CW_ANSWER_MERGE | CW_ANSWER_SKIP | CW_ANSWER_KEEP_BOTH
                  : cls == CLASS_FILE ? CW_ANSWER_REPLACE | CW_ANSWER_SKIP | CW_ANSWER_KEEP_BOTH
                                      : CW_ANSWER_SKIP | CW_ANSWER_KEEP_BOTH;
  if (job->class_all[cls] != CW_ANSWER_NONE)
    return job->class_all[cls];
  switch (job->policy)
    {
    case CW_CONFLICT_REPLACE:
      return cls == CLASS_DIR ? CW_ANSWER_MERGE : cls == CLASS_FILE ? CW_ANSWER_REPLACE : CW_ANSWER_KEEP_BOTH;
    case CW_CONFLICT_SKIP:
      return CW_ANSWER_SKIP;
    case CW_CONFLICT_KEEP_BOTH:
      return CW_ANSWER_KEEP_BOTH;
    case CW_CONFLICT_ASK:
    default:
      break;
    }
  g_autoptr (CwQuestion) q = question_new (CW_QUESTION_CONFLICT, answers, n->src, target);
  q->source_info = g_file_query_info (n->src, COMPARE_ATTRS, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, job->cancellable,
                                      NULL);
  q->target_info = g_object_ref (tinfo);
  gboolean all = FALSE;
  CwAnswer a = ask (job, q, &all);
  if (all && a != CW_ANSWER_CANCEL)
    job->class_all[cls] = a;
  return a;
}

/* Copies / moves @n into @target_dir under @name. Returns TRUE if all of it arrived (a moved folder's source is
 * only deleted then). @top: one of the job's own sources. */
static gboolean
process (CwJob      *job,
         Node       *n,
         GFile      *target_dir,
         const char *name,
         gboolean    top)
{
  if (is_cancelled (job))
    return FALSE;
  g_autoptr (GFile) target = g_file_get_child (target_dir, name);
  gboolean is_dir = n->type == G_FILE_TYPE_DIRECTORY;

  if (n->scan_error != NULL && is_dir && !n->whole_move)
    {
      /* Couldn't read the folder while scanning: ask now (Retry reads it again). Other items that couldn't be
       * looked at fail in the copy below, with the same question. */
      guint64 old_bytes = n->bytes;
      guint old_items = n->items;
      if (!retrying (job, n, target, FALSE, step_rescan))
        {
          account_left (job, n, TRUE);
          return FALSE;
        }
      grow_totals (job, (gint) n->items - (gint) old_items, n->bytes - MIN (old_bytes, n->bytes));
    }

  if (top && is_dir && (g_file_equal (target_dir, n->src) || g_file_has_prefix (target_dir, n->src)))
    {
      add_failure (job, n->src, "A folder can't be copied or moved into itself.");
      account_left (job, n, TRUE);
      return FALSE;
    }
  if (top)
    {
      g_autoptr (GFile) parent = g_file_get_parent (n->src);
      if (parent != NULL && g_file_equal (parent, target_dir))
        {
          if (job->op == CW_OP_MOVE) /* already there */
            {
              account (job, n->items, n->bytes, 0, 0);
              return TRUE;
            }
          g_autoptr (GFile) copy = free_name (target, is_dir, CW_NAME_COPY); /* "name (Copy)", like Files */
          g_set_object (&target, copy);
        }
    }

  gboolean replace = FALSE, merge = FALSE;
  g_autoptr (GFileInfo) tinfo = query_target (job, target);
  if (tinfo != NULL)
    {
      CwAnswer a = resolve_conflict (job, n, target, tinfo);
      switch (a)
        {
        case CW_ANSWER_REPLACE:
          replace = TRUE;
          break;
        case CW_ANSWER_MERGE:
          merge = TRUE;
          break;
        case CW_ANSWER_KEEP_BOTH:
          {
            g_autoptr (GFile) other = free_name (target, is_dir, CW_NAME_NUMBER);
            g_set_object (&target, other);
            break;
          }
        case CW_ANSWER_CANCEL:
          return FALSE;
        case CW_ANSWER_SKIP:
        default:
          account_left (job, n, FALSE);
          return FALSE;
        }
    }

  if (n->whole_move)
    {
      if (merge)
        {
          /* A folder onto a folder can't be one rename: move what is inside, one rename each. */
          scan_children (job, n, TRUE, 1);
          grow_totals (job, (gint) n->items - 1, 0);
          n->whole_move = FALSE;
          if (n->scan_error != NULL)
            {
              add_failure (job, n->src, n->scan_error);
              account_left (job, n, TRUE);
              return FALSE;
            }
        }
      else
        {
          g_autoptr (GError) error = NULL;
          if (step_rename (job, n, target, replace, &error))
            {
              account (job, 1, 0, 0, 0);
              return TRUE;
            }
          if (is_cancelled (job))
            return FALSE;
          if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) &&
              !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE) &&
              !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE))
            {
              /* A real error (permissions…): ask like any other step. */
              if (retrying (job, n, target, replace, step_rename))
                {
                  account (job, 1, 0, 0, 0);
                  return TRUE;
                }
              account_left (job, n, TRUE);
              return FALSE;
            }
          /* No rename possible after all (e.g. a bind mount): copy, then delete. */
          n->whole_move = FALSE;
          if (is_dir)
            scan_children (job, n, FALSE, 1);
          else
            {
              n->bytes = n->size;
              n->items = 1;
            }
          grow_totals (job, (gint) n->items - 1, n->bytes);
        }
    }

  if (is_dir)
    {
      if (!merge && !retrying (job, n, target, FALSE, step_mkdir))
        {
          account_left (job, n, TRUE);
          return FALSE;
        }
      gboolean all_ok = TRUE;
      for (guint i = 0; i < n->children->len; i++)
        {
          Node *c = n->children->pdata[i];
          if (!process (job, c, target, c->name, FALSE))
            all_ok = FALSE;
          if (is_cancelled (job))
            return FALSE;
        }
      if (!merge)
        g_file_copy_attributes (n->src, target, G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA,
                                job->cancellable, NULL); /* after the children, so its modified time stays */
      if (all_ok && job->op == CW_OP_MOVE && !retrying (job, n, target, FALSE, step_delete))
        return FALSE;
      return all_ok;
    }

  refresh_free_space (job, FALSE);
  if (!retrying (job, n, target, replace, step_copy))
    {
      if (is_cancelled (job))
        return FALSE;
      account_left (job, n, TRUE);
      return FALSE;
    }
  account (job, 1, n->bytes, 0, 0);
  if (job->op == CW_OP_MOVE && !retrying (job, n, target, FALSE, step_delete))
    return FALSE;
  return TRUE;
}

/* ---- The worker --------------------------------------------------------------------------------------------- */

static void
run_job (GTask        *task,
         gpointer      source,
         gpointer      data,
         GCancellable *cancellable)
{
  (void) data;
  (void) cancellable;
  CwJob *job = CW_JOB (source);

  scan (job);
  emit_on_main (job, SIGNAL_SCANNED, NULL);

  g_mutex_lock (&job->lock);
  while (job->gated && !job->granted && !job->cancelled)
    g_cond_wait (&job->cond, &job->lock);
  if (!job->cancelled)
    job->phase = CW_PHASE_COPYING;
  guint64 need = job->bytes_total, free_space = job->free_space;
  g_mutex_unlock (&job->lock);

  if (!is_cancelled (job) && free_space != G_MAXUINT64 && need > free_space)
    {
      g_autoptr (CwQuestion) q = question_new (CW_QUESTION_NO_SPACE, CW_ANSWER_CONTINUE, NULL, job->dest);
      g_autofree char *needs = g_format_size (need);
      g_autofree char *has = g_format_size (free_space);
      q->message = g_strdup_printf ("There is not enough space: %s are needed, %s are free.", needs, has);
      ask (job, q, NULL);
    }

  for (guint i = 0; i < job->roots->len && !is_cancelled (job); i++)
    {
      Node *n = job->roots->pdata[i];
      process (job, n, job->dest, n->name, TRUE);
    }

  refresh_free_space (job, TRUE);
  g_mutex_lock (&job->lock);
  job->phase = job->cancelled ? CW_PHASE_CANCELLED : CW_PHASE_DONE;
  g_clear_pointer (&job->current_name, g_free);
  g_mutex_unlock (&job->lock);
  g_clear_pointer (&job->roots, g_ptr_array_unref);
  job->roots = g_ptr_array_new_with_free_func (node_free);
  g_task_return_boolean (task, TRUE);
}

static void
on_job_done (GObject      *source,
             GAsyncResult *res,
             gpointer      data)
{
  (void) res;
  (void) data;
  CwJob *job = CW_JOB (source);
  g_mutex_lock (&job->lock);
  job->running = FALSE;
  g_mutex_unlock (&job->lock);
  g_signal_emit (job, signals[SIGNAL_FINISHED], 0);
}

void
cw_job_start (CwJob *job)
{
  g_mutex_lock (&job->lock);
  gboolean was = job->started;
  job->started = TRUE;
  job->running = TRUE;
  g_mutex_unlock (&job->lock);
  g_return_if_fail (!was);
  g_autoptr (GTask) task = g_task_new (job, NULL, on_job_done, NULL); /* the task holds a ref on the job */
  g_task_run_in_thread (task, run_job);
}
