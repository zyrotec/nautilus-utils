/* Copy process — the job queue (PLAN.md §15.6 C4). See cw_queue.h. */
#include "cw_queue.h"

struct _CwQueue
{
  GObject    parent_instance;
  GPtrArray *jobs;    /* owned (CwJob*): not finished, in the order added */
  GPtrArray *granted; /* borrowed from @jobs: the ones allowed to copy */
};

G_DEFINE_FINAL_TYPE (CwQueue, cw_queue, G_TYPE_OBJECT)

static void
cw_queue_dispose (GObject *object)
{
  CwQueue *q = CW_QUEUE (object);
  if (q->jobs != NULL)
    for (guint i = 0; i < q->jobs->len; i++)
      g_signal_handlers_disconnect_by_data (q->jobs->pdata[i], q);
  g_clear_pointer (&q->granted, g_ptr_array_unref);
  g_clear_pointer (&q->jobs, g_ptr_array_unref);
  G_OBJECT_CLASS (cw_queue_parent_class)->dispose (object);
}

static void
cw_queue_class_init (CwQueueClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = cw_queue_dispose;
}

static void
cw_queue_init (CwQueue *q)
{
  q->jobs = g_ptr_array_new_with_free_func (g_object_unref);
  q->granted = g_ptr_array_new ();
}

CwQueue *
cw_queue_new (void)
{
  return g_object_new (CW_TYPE_QUEUE, NULL);
}

/* Grants every scanned job whose drives no granted job and no earlier waiting job uses (first come, first
 * served: a later job never overtakes an earlier one on the same drive). */
static void
dispatch (CwQueue *q)
{
  for (guint i = 0; i < q->jobs->len; i++)
    {
      CwJob *job = q->jobs->pdata[i];
      if (g_ptr_array_find (q->granted, job, NULL))
        continue;
      const char *const *keys = cw_job_get_drive_keys (job);
      if (keys == NULL) /* still scanning */
        continue;
      gboolean blocked = FALSE;
      for (guint k = 0; k < q->jobs->len && !blocked; k++)
        {
          CwJob *other = q->jobs->pdata[k];
          if (other == job)
            continue;
          gboolean earlier = k < i;
          gboolean running = g_ptr_array_find (q->granted, other, NULL);
          if ((running || earlier) && cw_keys_overlap (keys, cw_job_get_drive_keys (other)))
            blocked = TRUE;
        }
      if (!blocked)
        {
          g_ptr_array_add (q->granted, job);
          cw_job_grant (job);
        }
    }
}

static void
on_scanned (CwJob   *job,
            gpointer data)
{
  (void) job;
  dispatch (CW_QUEUE (data));
}

static void
on_finished (CwJob   *job,
             gpointer data)
{
  CwQueue *q = CW_QUEUE (data);
  g_signal_handlers_disconnect_by_data (job, q);
  g_ptr_array_remove (q->granted, job);
  g_ptr_array_remove (q->jobs, job); /* drops our ref; the caller (the window) holds its own */
  dispatch (q);
}

void
cw_queue_add (CwQueue *q,
              CwJob   *job)
{
  g_ptr_array_add (q->jobs, g_object_ref (job));
  cw_job_set_gated (job, TRUE);
  g_signal_connect (job, "scanned", G_CALLBACK (on_scanned), q);
  g_signal_connect (job, "finished", G_CALLBACK (on_finished), q);
  cw_job_start (job);
}

guint
cw_queue_get_n_active (CwQueue *q)
{
  return q->jobs->len;
}
