/* Job queue (PLAN.md §15.6 C4): jobs sharing a drive wait for each other in order; others run at once. Uses the
 * build dir (the development drive) and the runtime dir (a tmpfs). */
#include <glib/gstdio.h>

#include "cw_queue.h"

static char *root;  /* owned: on the build drive */
static char *other; /* owned: on the tmpfs */

static void
rm_rf (const char *p)
{
  g_autofree char *cmd = g_strdup_printf ("rm -rf '%s'", p);
  int ignored = system (cmd);
  (void) ignored;
}

static CwJob *
job_for (const char *src_dir,
         const char *dst_dir,
         const char *name)
{
  g_autofree char *dir = g_build_filename (src_dir, name, NULL);
  g_autofree char *file = g_build_filename (dir, "f.bin", NULL);
  g_autofree char *dst = g_build_filename (dst_dir, name, NULL);
  g_mkdir_with_parents (dir, 0755);
  g_mkdir_with_parents (dst, 0755);
  char *data = g_malloc0 (4096); /* not g_autofree: scan-build loses it on the assert */
  gboolean ok = g_file_set_contents (file, data, 4096, NULL);
  g_free (data);
  g_assert_true (ok);
  g_autoptr (GFile) s = g_file_new_for_path (file);
  g_autoptr (GFile) d = g_file_new_for_path (dst);
  return cw_job_new (CW_OP_COPY, d, &s, 1);
}

static CwPhase
phase (CwJob *job)
{
  CwProgress p = { 0 };
  cw_job_get_progress (job, &p);
  CwPhase ph = p.phase;
  cw_progress_clear (&p);
  return ph;
}

static void
spin_until (gboolean (*cond) (gpointer), gpointer data)
{
  gint64 end = g_get_monotonic_time () + 30 * G_USEC_PER_SEC;
  while (!cond (data))
    {
      g_assert_cmpint (g_get_monotonic_time (), <, end);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (2000);
    }
}

static gboolean
is_parked (gpointer data)
{
  CwProgress p = { 0 };
  cw_job_get_progress (data, &p);
  gboolean r = p.parked;
  cw_progress_clear (&p);
  return r;
}

static gboolean
is_done (gpointer data)
{
  return !cw_job_is_running (data);
}

static gboolean
is_waiting (gpointer data)
{
  return phase (data) == CW_PHASE_WAITING;
}

static void
test_queue (void)
{
  g_autoptr (CwQueue) q = cw_queue_new ();
  /* A: build drive → build drive, paused so it stays busy; B: tmpfs → tmpfs (other drive) runs at once;
   * C: build → build waits for A; D: tmpfs → tmpfs, added after C, runs at once too. */
  g_autoptr (CwJob) a = job_for (root, root, "a");
  g_autoptr (CwJob) b = job_for (other, other, "b");
  g_autoptr (CwJob) c = job_for (root, root, "c");
  g_autoptr (CwJob) d = job_for (other, other, "d");
  cw_job_set_paused (a, TRUE);
  cw_queue_add (q, a);
  spin_until (is_parked, a);
  cw_queue_add (q, b);
  cw_queue_add (q, c);
  cw_queue_add (q, d);
  spin_until (is_done, b);
  spin_until (is_done, d);
  spin_until (is_waiting, c);
  g_assert_cmpuint (cw_queue_get_n_active (q), ==, 2);
  /* still waiting a moment later */
  for (int i = 0; i < 50; i++)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (2000);
    }
  g_assert_cmpint (phase (c), ==, CW_PHASE_WAITING);
  cw_job_set_paused (a, FALSE);
  spin_until (is_done, a);
  spin_until (is_done, c);
  g_assert_cmpuint (cw_queue_get_n_active (q), ==, 0);
  g_assert_cmpint (phase (c), ==, CW_PHASE_DONE);

  /* Cancelling a waiting job lets it finish (cancelled) without ever running */
  g_autoptr (CwJob) e = job_for (root, root, "e");
  g_autoptr (CwJob) f = job_for (root, root, "f");
  cw_job_set_paused (e, TRUE);
  cw_queue_add (q, e);
  spin_until (is_parked, e);
  cw_queue_add (q, f);
  spin_until (is_waiting, f);
  cw_job_cancel (f);
  spin_until (is_done, f);
  g_assert_cmpint (phase (f), ==, CW_PHASE_CANCELLED);
  cw_job_cancel (e);
  spin_until (is_done, e);
  g_assert_cmpuint (cw_queue_get_n_active (q), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  const char *build = g_getenv ("G_TEST_BUILDDIR");
  g_assert_nonnull (build);
  root = g_build_filename (build, "cw-queue-tmp", NULL);
  other = g_build_filename (g_get_user_runtime_dir (), "cw-queue-test", NULL);
  rm_rf (root);
  rm_rf (other);
  g_test_add_func ("/cw-queue/drives", test_queue);
  int rc = g_test_run ();
  rm_rf (root);
  rm_rf (other);
  g_free (root);
  g_free (other);
  return rc;
}
