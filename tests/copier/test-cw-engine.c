/* Copy engine (PLAN.md §15.3, §15.8 Phase 1) on real temporary trees: in the build dir (the development drive) and
 * in the runtime dir (a tmpfs: "another filesystem" for moves). */
#define _GNU_SOURCE 1 /* symlink, mkfifo */
#include <string.h>
#include <sys/wait.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cw_engine.h"
#include "cw_engine_private.h"

static char *root;  /* owned: test tree in the build dir */
static char *other; /* owned: test tree on the runtime dir (tmpfs), may be on the same filesystem as @root */

/* ---- Helpers ------------------------------------------------------------------------------------------------ */

static char *
path (const char *base,
      const char *rel)
{
  return g_build_filename (base, rel, NULL);
}

static void
write_file (const char *p,
            gsize       size,
            guint       seed)
{
  g_autofree char *dir = g_path_get_dirname (p);
  g_assert_cmpint (g_mkdir_with_parents (dir, 0755), ==, 0);
  guchar *data = g_malloc (MAX (size, 1)); /* freed below (not g_autofree: scan-build loses it on the assert) */
  guint32 x = seed * 2654435761u + 1;
  for (gsize i = 0; i < size; i++)
    {
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      data[i] = (guchar) x;
    }
  g_autoptr (GError) error = NULL;
  gboolean ok = g_file_set_contents (p, (const char *) data, (gssize) size, &error);
  g_free (data);
  g_assert_no_error (error);
  g_assert_true (ok);
}

static void
assert_same_file (const char *a,
                  const char *b)
{
  g_autofree char *ca = NULL, *cb = NULL;
  gsize la = 0, lb = 0;
  g_assert_true (g_file_get_contents (a, &ca, &la, NULL));
  g_assert_true (g_file_get_contents (b, &cb, &lb, NULL));
  g_assert_cmpuint (la, ==, lb);
  g_assert_true (memcmp (ca, cb, la) == 0);
}

static void
rm_rf (const char *p)
{
  g_autofree char *cmd = g_strdup_printf ("chmod -R u+rwx '%s' 2>/dev/null; rm -rf '%s'", p, p);
  int ignored = system (cmd);
  (void) ignored;
}

/* A fresh, empty folder for one test. Returns a new path. */
static char *
fresh (const char *base,
       const char *name)
{
  g_autofree char *p = path (base, name);
  rm_rf (p);
  g_assert_cmpint (g_mkdir_with_parents (p, 0755), ==, 0);
  return g_steal_pointer (&p);
}

/* Fails if any of our temporary files is left under @dir. */
static void
assert_no_temp (const char *dir)
{
  g_autofree char *cmd = g_strdup_printf ("find '%s' -name '*.nu-part' | grep -q .", dir);
  int rc = system (cmd);
  g_assert_cmpint (WEXITSTATUS (rc), !=, 0);
}

/* Scripted answers for the questions a job asks. */
typedef struct
{
  CwAnswer answers[16];
  gboolean all[16];
  guint    n, next;
  guint    asked[3]; /* per CwQuestionKind */
  CwQuestion *last;  /* owned ref */
} Script;

static void
on_question (CwJob      *job,
             CwQuestion *q,
             gpointer    data)
{
  Script *s = data;
  s->asked[q->kind]++;
  g_clear_pointer (&s->last, cw_question_unref);
  s->last = cw_question_ref (q);
  g_assert_true (s->next < s->n); /* the test didn't expect another question */
  CwAnswer a = s->answers[s->next];
  g_assert_true ((q->answers & a) != 0);
  cw_job_answer (job, q, a, s->all[s->next]);
  s->next++;
}

static void
script_clear (Script *s)
{
  g_clear_pointer (&s->last, cw_question_unref);
}

static void
on_finished (CwJob   *job,
             gpointer data)
{
  (void) job;
  g_main_loop_quit (data);
}

static gboolean
on_timeout (gpointer data)
{
  (void) data;
  g_error ("job took too long");
  return G_SOURCE_REMOVE;
}

static CwJob *
new_job (CwOp         op,
         const char  *dest,
         const char *const *srcs)
{
  g_autoptr (GPtrArray) files = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; srcs[i] != NULL; i++)
    g_ptr_array_add (files, g_file_new_for_path (srcs[i]));
  g_autoptr (GFile) d = g_file_new_for_path (dest);
  return cw_job_new (op, d, (GFile **) files->pdata, files->len);
}

/* Runs @job to the end, answering from @s (may be NULL: no handler, questions are skipped). */
static void
run (CwJob  *job,
     Script *s)
{
  g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  if (s != NULL)
    g_signal_connect (job, "question", G_CALLBACK (on_question), s);
  gulong fid = g_signal_connect (job, "finished", G_CALLBACK (on_finished), loop);
  guint tid = g_timeout_add_seconds (120, on_timeout, NULL);
  cw_job_start (job);
  g_main_loop_run (loop);
  g_source_remove (tid);
  g_signal_handler_disconnect (job, fid);
  if (s != NULL)
    g_signal_handlers_disconnect_by_data (job, s);
  g_assert_false (cw_job_is_running (job));
}

static void
progress (CwJob      *job,
          CwProgress *p)
{
  cw_job_get_progress (job, p);
}

/* ---- Tests -------------------------------------------------------------------------------------------------- */

static void
test_copy_tree (void)
{
  g_autofree char *src = fresh (root, "tree-src");
  g_autofree char *dst = fresh (root, "tree-dst");
  g_autofree char *a = path (src, "A");
  g_autofree char *f0 = path (src, "A/empty.bin");
  g_autofree char *f1 = path (src, "A/sub/deep/one.bin");
  g_autofree char *f2 = path (src, "A/three-mib.bin");
  g_autofree char *top = path (src, "top.txt");
  write_file (f0, 0, 1);
  write_file (f1, 4097, 2);
  write_file (f2, 3 * 1024 * 1024 + 17, 3);
  write_file (top, 12, 4);
  g_autofree char *emptydir = path (src, "A/nothing-here");
  g_assert_cmpint (g_mkdir (emptydir, 0755), ==, 0);
  g_autofree char *link = path (src, "A/link");
  g_assert_cmpint (symlink ("three-mib.bin", link), ==, 0);
  g_autoptr (GFile) f2f = g_file_new_for_path (f2);
  g_assert_true (g_file_set_attribute_uint64 (f2f, G_FILE_ATTRIBUTE_TIME_MODIFIED, 1500000000,
                                              G_FILE_QUERY_INFO_NONE, NULL, NULL));

  const char *srcs[] = { a, top, NULL };
  g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
  Script s = { 0 };
  run (job, &s);
  CwProgress p = { 0 };
  progress (job, &p);
  g_assert_cmpint (p.phase, ==, CW_PHASE_DONE);
  g_assert_cmpuint (p.items_total, ==, 5); /* 4 files + 1 link */
  g_assert_cmpuint (p.items_done, ==, 5);
  g_assert_cmpuint (p.bytes_total, ==, 0 + 4097 + 3 * 1024 * 1024 + 17 + 12);
  g_assert_cmpuint (p.bytes_done, ==, p.bytes_total);
  g_assert_cmpfloat (p.fraction, ==, 1.0);
  g_assert_cmpuint (p.n_failed, ==, 0);
  g_assert_cmpuint (s.next, ==, 0);
  cw_progress_clear (&p);

  g_autofree char *d0 = path (dst, "A/empty.bin");
  g_autofree char *d1 = path (dst, "A/sub/deep/one.bin");
  g_autofree char *d2 = path (dst, "A/three-mib.bin");
  g_autofree char *dt = path (dst, "top.txt");
  g_autofree char *de = path (dst, "A/nothing-here");
  g_autofree char *dl = path (dst, "A/link");
  assert_same_file (f0, d0);
  assert_same_file (f1, d1);
  assert_same_file (f2, d2);
  assert_same_file (top, dt);
  g_assert_true (g_file_test (de, G_FILE_TEST_IS_DIR));
  g_assert_true (g_file_test (dl, G_FILE_TEST_IS_SYMLINK));
  g_autofree char *target = g_file_read_link (dl, NULL);
  g_assert_cmpstr (target, ==, "three-mib.bin");
  g_autoptr (GFile) d2f = g_file_new_for_path (d2);
  g_autoptr (GFileInfo) info = g_file_query_info (d2f, G_FILE_ATTRIBUTE_TIME_MODIFIED, G_FILE_QUERY_INFO_NONE, NULL,
                                                  NULL);
  g_assert_cmpuint (g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED), ==, 1500000000);
  g_assert_true (g_file_test (a, G_FILE_TEST_IS_DIR)); /* a copy keeps the source */
  assert_no_temp (dst);
}

static void
test_same_folder (void)
{
  g_autofree char *dir = fresh (root, "same");
  g_autofree char *f = path (dir, "a.txt");
  g_autofree char *d = path (dir, "Folder");
  g_autofree char *dfile = path (dir, "Folder/in.txt");
  write_file (f, 10, 1);
  write_file (dfile, 10, 2);
  const char *srcs[] = { f, d, NULL };
  for (int round = 0; round < 2; round++)
    {
      g_autoptr (CwJob) job = new_job (CW_OP_COPY, dir, srcs);
      run (job, NULL);
    }
  g_autofree char *c1 = path (dir, "a (Copy).txt");
  g_autofree char *c2 = path (dir, "a (Copy 2).txt");
  g_autofree char *c3 = path (dir, "Folder (Copy)/in.txt");
  g_autofree char *c4 = path (dir, "Folder (Copy 2)/in.txt");
  assert_same_file (f, c1);
  assert_same_file (f, c2);
  assert_same_file (dfile, c3);
  assert_same_file (dfile, c4);

  /* Moving into the same folder does nothing */
  g_autoptr (CwJob) mv = new_job (CW_OP_MOVE, dir, srcs);
  run (mv, NULL);
  g_assert_true (g_file_test (f, G_FILE_TEST_EXISTS));
  CwProgress p = { 0 };
  progress (mv, &p);
  g_assert_cmpint (p.phase, ==, CW_PHASE_DONE);
  g_assert_cmpuint (p.n_failed, ==, 0);
  cw_progress_clear (&p);
}

static void
test_conflicts (void)
{
  g_autofree char *src = fresh (root, "conf-src");
  g_autofree char *dst = fresh (root, "conf-dst");
  const char *names[] = { "1.txt", "2.txt", "3.txt", "4.txt", "5.txt" };
  g_autoptr (GPtrArray) srcs = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    {
      g_autofree char *s = path (src, names[i]);
      g_autofree char *d = path (dst, names[i]);
      write_file (s, 100, 10 + i);
      write_file (d, 50, 20 + i);
      g_ptr_array_add (srcs, g_steal_pointer (&s));
    }
  g_ptr_array_add (srcs, NULL);

  /* 1 replace, 2 skip, 3 keep both, 4 replace "for all" → 5 replaced without asking */
  Script s = { .answers = { CW_ANSWER_REPLACE, CW_ANSWER_SKIP, CW_ANSWER_KEEP_BOTH, CW_ANSWER_REPLACE },
               .all = { FALSE, FALSE, FALSE, TRUE },
               .n = 4 };
  g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, (const char *const *) srcs->pdata);
  run (job, &s);
  g_assert_cmpuint (s.next, ==, 4);
  g_assert_cmpuint (s.asked[CW_QUESTION_CONFLICT], ==, 4);
  g_assert_nonnull (s.last->source_info);
  g_assert_nonnull (s.last->target_info);
  g_assert_cmpint (g_file_info_get_size (s.last->source_info), ==, 100);
  g_assert_cmpint (g_file_info_get_size (s.last->target_info), ==, 50);
  g_assert_true ((s.last->answers & CW_ANSWER_MERGE) == 0);
  CwProgress p = { 0 };
  progress (job, &p);
  g_assert_cmpuint (p.n_skipped, ==, 1);
  g_assert_cmpuint (p.items_done, ==, 5);
  cw_progress_clear (&p);
  for (guint i = 0; i < 5; i++)
    {
      g_autofree char *sp = path (src, names[i]);
      g_autofree char *dp = path (dst, names[i]);
      gsize len = 0;
      g_autofree char *c = NULL;
      g_assert_true (g_file_get_contents (dp, &c, &len, NULL));
      g_assert_cmpuint (len, ==, (i == 1 || i == 2) ? 50 : 100);
      if (len == 100)
        assert_same_file (sp, dp);
    }
  g_autofree char *kept = path (dst, "3 (2).txt");
  g_autofree char *s3 = path (src, "3.txt");
  assert_same_file (s3, kept);
  assert_no_temp (dst);
  script_clear (&s);

  /* Policies without asking */
  g_autoptr (CwJob) skip = new_job (CW_OP_COPY, dst, (const char *const *) srcs->pdata);
  cw_job_set_conflict_policy (skip, CW_CONFLICT_SKIP);
  Script none = { 0 };
  run (skip, &none);
  progress (skip, &p);
  g_assert_cmpuint (p.n_skipped, ==, 5);
  cw_progress_clear (&p);
  g_autoptr (CwJob) both = new_job (CW_OP_COPY, dst, (const char *const *) srcs->pdata);
  cw_job_set_conflict_policy (both, CW_CONFLICT_KEEP_BOTH);
  run (both, &none);
  g_autofree char *k1 = path (dst, "1 (2).txt");
  g_autofree char *k3 = path (dst, "3 (3).txt");
  g_assert_true (g_file_test (k1, G_FILE_TEST_EXISTS));
  g_assert_true (g_file_test (k3, G_FILE_TEST_EXISTS));
  g_assert_cmpuint (none.next, ==, 0);

  /* Cancel from the question */
  Script c = { .answers = { CW_ANSWER_CANCEL }, .n = 1 };
  g_autoptr (CwJob) cancel = new_job (CW_OP_COPY, dst, (const char *const *) srcs->pdata);
  run (cancel, &c);
  progress (cancel, &p);
  g_assert_cmpint (p.phase, ==, CW_PHASE_CANCELLED);
  cw_progress_clear (&p);
  script_clear (&c);
}

static void
test_merge (void)
{
  g_autofree char *src = fresh (root, "merge-src");
  g_autofree char *dst = fresh (root, "merge-dst");
  g_autofree char *sa = path (src, "D/a.txt");
  g_autofree char *sb = path (src, "D/b.txt");
  g_autofree char *da = path (dst, "D/a.txt");
  g_autofree char *dc = path (dst, "D/c.txt");
  write_file (sa, 10, 1);
  write_file (sb, 10, 2);
  write_file (da, 5, 3);
  write_file (dc, 5, 4);
  g_autofree char *sd = path (src, "D");
  const char *srcs[] = { sd, NULL };
  /* Folder conflict → merge; then a.txt conflict → replace */
  Script s = { .answers = { CW_ANSWER_MERGE, CW_ANSWER_REPLACE }, .n = 2 };
  g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
  run (job, &s);
  g_assert_cmpuint (s.next, ==, 2);
  assert_same_file (sa, da);
  g_autofree char *db = path (dst, "D/b.txt");
  assert_same_file (sb, db);
  g_assert_true (g_file_test (dc, G_FILE_TEST_EXISTS));
  script_clear (&s);

  /* A file onto a folder: only Skip / Keep Both are offered */
  g_autofree char *sf = path (src, "X");
  g_autofree char *dx = path (dst, "X/inside");
  write_file (sf, 3, 5);
  write_file (dx, 3, 6);
  const char *s2[] = { sf, NULL };
  Script m = { .answers = { CW_ANSWER_KEEP_BOTH }, .n = 1 };
  g_autoptr (CwJob) j2 = new_job (CW_OP_COPY, dst, s2);
  run (j2, &m);
  g_assert_true ((m.last->answers & (CW_ANSWER_REPLACE | CW_ANSWER_MERGE)) == 0);
  g_autofree char *x2 = path (dst, "X (2)");
  assert_same_file (sf, x2);
  script_clear (&m);
}

static void
damage (GFile *temp)
{
  g_autoptr (GFileIOStream) io = g_file_open_readwrite (temp, NULL, NULL);
  g_assert_nonnull (io);
  g_assert_true (g_seekable_seek (G_SEEKABLE (io), 7, G_SEEK_SET, NULL, NULL));
  g_assert_true (g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM (io)), "X", 1, NULL, NULL,
                                            NULL));
  g_assert_true (g_io_stream_close (G_IO_STREAM (io), NULL, NULL));
}

static void
test_verify (void)
{
  g_autofree char *src = fresh (root, "verify-src");
  g_autofree char *dst = fresh (root, "verify-dst");
  g_autofree char *f = path (src, "big.bin");
  g_autofree char *g = path (src, "small.bin");
  write_file (f, 2 * 1024 * 1024 + 5, 7);
  write_file (g, 1000, 8);
  const char *srcs[] = { f, g, NULL };

  g_autoptr (CwJob) ok = new_job (CW_OP_COPY, dst, srcs);
  cw_job_set_verify (ok, TRUE);
  g_assert_true (cw_job_get_verify (ok));
  run (ok, NULL);
  g_autofree char *df = path (dst, "big.bin");
  g_autofree char *dg = path (dst, "small.bin");
  assert_same_file (f, df);
  assert_same_file (g, dg);

  /* A damaged read-back: the error is asked, skipping keeps the existing file untouched and leaves no temp file */
  g_autofree char *old = NULL;
  gsize old_len = 0;
  g_assert_true (g_file_get_contents (df, &old, &old_len, NULL));
  write_file (f, 2 * 1024 * 1024 + 5, 99); /* the source changed, the copy would replace df */
  cw_job_test_after_write = damage;
  Script s = { .answers = { CW_ANSWER_REPLACE, CW_ANSWER_RETRY, CW_ANSWER_SKIP }, .n = 3 };
  const char *one[] = { f, NULL };
  g_autoptr (CwJob) bad = new_job (CW_OP_COPY, dst, one);
  cw_job_set_verify (bad, TRUE);
  run (bad, &s);
  cw_job_test_after_write = NULL;
  g_assert_cmpuint (s.asked[CW_QUESTION_ERROR], ==, 2);
  g_assert_nonnull (strstr (s.last->message, "Verification failed"));
  g_autofree char *now = NULL;
  gsize now_len = 0;
  g_assert_true (g_file_get_contents (df, &now, &now_len, NULL));
  g_assert_cmpuint (now_len, ==, old_len);
  g_assert_true (memcmp (now, old, old_len) == 0);
  GPtrArray *fails = cw_job_get_failures (bad);
  g_assert_cmpuint (fails->len, ==, 1);
  CwProgress p = { 0 };
  progress (bad, &p);
  g_assert_cmpuint (p.n_failed, ==, 1);
  cw_progress_clear (&p);
  assert_no_temp (dst);
  script_clear (&s);
}

static void
test_move (void)
{
  for (int cross = 0; cross < 2; cross++)
    {
      g_autofree char *src = fresh (root, "move-src");
      g_autofree char *dst = fresh (cross ? other : root, "move-dst");
      g_autofree char *d = path (src, "D");
      g_autofree char *f1 = path (src, "D/x/1.bin");
      g_autofree char *f2 = path (src, "D/2.bin");
      g_autofree char *f3 = path (src, "3.bin");
      write_file (f1, 5000, 1);
      write_file (f2, 6000, 2);
      write_file (f3, 7000, 3);
      g_autofree char *keep1 = g_strdup_printf ("%s.ref", f1);
      write_file (keep1, 5000, 1);
      const char *srcs[] = { d, f3, NULL };
      g_autoptr (CwJob) job = new_job (CW_OP_MOVE, dst, srcs);
      run (job, NULL);
      CwProgress p = { 0 };
      progress (job, &p);
      g_assert_cmpint (p.phase, ==, CW_PHASE_DONE);
      g_assert_cmpuint (p.n_failed, ==, 0);
      /* Same filesystem: two renames, no bytes. Other filesystem: copied (3 files + the .ref) */
      g_test_message ("move (%s): items %u bytes %" G_GUINT64_FORMAT, cross ? "other fs" : "same fs", p.items_total,
                      p.bytes_total);
      if (!cross)
        {
          g_assert_cmpuint (p.items_total, ==, 2);
          g_assert_cmpuint (p.bytes_total, ==, 0);
        }
      cw_progress_clear (&p);
      g_assert_false (g_file_test (d, G_FILE_TEST_EXISTS));
      g_assert_false (g_file_test (f3, G_FILE_TEST_EXISTS));
      g_autofree char *m1 = path (dst, "D/x/1.bin");
      g_autofree char *m3 = path (dst, "3.bin");
      g_autofree char *mref = path (dst, "D/x/1.bin.ref");
      assert_same_file (mref, m1);
      g_assert_true (g_file_test (m3, G_FILE_TEST_EXISTS));
      assert_no_temp (dst);

      /* A skipped conflict inside a moved folder keeps that source (and its folder) */
      g_autofree char *f4 = path (src, "E/a.bin");
      g_autofree char *f5 = path (src, "E/b.bin");
      write_file (f4, 10, 4);
      write_file (f5, 10, 5);
      g_autofree char *e4 = path (dst, "E/a.bin");
      write_file (e4, 3, 6);
      g_autofree char *e = path (src, "E");
      const char *s2[] = { e, NULL };
      Script s = { .answers = { CW_ANSWER_MERGE, CW_ANSWER_SKIP }, .n = 2 };
      g_autoptr (CwJob) j2 = new_job (CW_OP_MOVE, dst, s2);
      run (j2, &s);
      g_assert_cmpuint (s.next, ==, 2);
      g_assert_true (g_file_test (f4, G_FILE_TEST_EXISTS));
      g_assert_false (g_file_test (f5, G_FILE_TEST_EXISTS));
      g_autofree char *e5 = path (dst, "E/b.bin");
      g_assert_true (g_file_test (e5, G_FILE_TEST_EXISTS));
      script_clear (&s);
      rm_rf (dst);
    }
}

static void
test_into_itself (void)
{
  g_autofree char *dir = fresh (root, "self");
  g_autofree char *f = path (dir, "D/sub/a.txt");
  write_file (f, 1, 1);
  g_autofree char *d = path (dir, "D");
  g_autofree char *sub = path (dir, "D/sub");
  const char *srcs[] = { d, NULL };
  for (int op = 0; op < 2; op++)
    {
      g_autoptr (CwJob) job = new_job (op ? CW_OP_MOVE : CW_OP_COPY, sub, srcs);
      run (job, NULL);
      g_assert_cmpuint (cw_job_get_failures (job)->len, ==, 1);
      g_assert_true (g_file_test (f, G_FILE_TEST_EXISTS));
      g_autofree char *nested = path (sub, "D");
      g_assert_false (g_file_test (nested, G_FILE_TEST_EXISTS));
    }
}

static void
test_errors (void)
{
  g_autofree char *src = fresh (other, "err-src");
  g_autofree char *dst = fresh (root, "err-dst");
  g_autofree char *locked = path (src, "locked.bin");
  g_autofree char *fine = path (src, "fine.bin");
  g_autofree char *fifo = path (src, "pipe");
  write_file (locked, 100, 1);
  write_file (fine, 100, 2);
  g_assert_cmpint (mkfifo (fifo, 0644), ==, 0);
  if (geteuid () == 0)
    {
      g_test_skip ("root reads everything");
      return;
    }
  g_assert_cmpint (g_chmod (locked, 0), ==, 0);
  const char *srcs[] = { locked, fifo, fine, NULL };
  /* locked: retry, then skip; the pipe: skip all */
  Script s = { .answers = { CW_ANSWER_RETRY, CW_ANSWER_SKIP, CW_ANSWER_SKIP }, .all = { FALSE, FALSE, TRUE }, .n = 3 };
  g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
  run (job, &s);
  g_assert_cmpuint (s.asked[CW_QUESTION_ERROR], ==, 3);
  g_assert_cmpuint (cw_job_get_failures (job)->len, ==, 2);
  g_autofree char *df = path (dst, "fine.bin");
  assert_same_file (fine, df);
  g_autofree char *dl = path (dst, "locked.bin");
  g_assert_false (g_file_test (dl, G_FILE_TEST_EXISTS));
  CwProgress p = { 0 };
  progress (job, &p);
  g_assert_cmpuint (p.n_failed, ==, 2);
  g_assert_cmpuint (p.items_done, ==, 3);
  cw_progress_clear (&p);
  assert_no_temp (dst);
  script_clear (&s);

  /* Without a handler, errors are skipped (no hang) */
  g_autoptr (CwJob) quiet = new_job (CW_OP_COPY, dst, srcs);
  cw_job_set_conflict_policy (quiet, CW_CONFLICT_REPLACE);
  run (quiet, NULL);
  g_assert_cmpuint (cw_job_get_failures (quiet)->len, ==, 2);
  g_chmod (locked, 0644);
}

typedef struct
{
  CwJob    *job;
  GMainLoop *loop;
  int       step;
  guint64   at_pause;
  guint     tick_id;
} PauseState;

static gboolean
pause_tick (gpointer data)
{
  PauseState *st = data;
  CwProgress p = { 0 };
  cw_job_get_progress (st->job, &p);
  switch (st->step)
    {
    case 0: /* paused before it started (a fast drive copies the whole file within one tick) */
      st->step++;
      break;
    case 1: /* wait until the worker has really stopped (a write in flight finishes first) */
      g_assert_true (p.paused);
      g_assert_cmpfloat (p.speed, ==, 0);
      if (p.parked)
        {
          st->at_pause = p.bytes_done;
          st->step++;
        }
      break;
    case 6:
      g_assert_true (p.parked);
      g_assert_cmpuint (p.bytes_done, ==, st->at_pause); /* nothing moved while paused */
      g_assert_cmpint (p.phase, !=, CW_PHASE_DONE);
      cw_job_set_paused (st->job, FALSE);
      st->step++;
      break;
    default:
      st->step++;
      break;
    }
  cw_progress_clear (&p);
  if (st->step < 9)
    return G_SOURCE_CONTINUE;
  st->tick_id = 0;
  return G_SOURCE_REMOVE;
}

static void
test_pause_cancel (void)
{
  g_autofree char *src = fresh (other, "pause-src");
  g_autofree char *dst = fresh (root, "pause-dst");
  g_autofree char *f = path (src, "big.bin");
  write_file (f, 96 * 1024 * 1024, 5);
  const char *srcs[] = { f, NULL };

  for (int verify = 0; verify < 2; verify++)
    {
      g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
      cw_job_set_verify (job, verify);
      cw_job_set_conflict_policy (job, CW_CONFLICT_REPLACE);
      PauseState st = { .job = job };
      cw_job_set_paused (job, TRUE);
      st.tick_id = g_timeout_add (50, pause_tick, &st);
      run (job, NULL);
      g_clear_handle_id (&st.tick_id, g_source_remove); /* the rest can be copied faster than the ticks */
      g_assert_cmpint (st.step, >=, 7);                 /* paused, checked, resumed */
      g_autofree char *df = path (dst, "big.bin");
      assert_same_file (f, df);
    }

  /* Cancel while copying (and once while paused): no temp file, no target */
  for (int paused = 0; paused < 2; paused++)
    {
      g_autofree char *df = path (dst, "big.bin");
      g_unlink (df);
      g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
      g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
      g_signal_connect (job, "finished", G_CALLBACK (on_finished), loop);
      cw_job_start (job);
      if (paused)
        cw_job_set_paused (job, TRUE);
      g_usleep (30000);
      cw_job_cancel (job);
      g_main_loop_run (loop);
      CwProgress p = { 0 };
      progress (job, &p);
      g_assert_cmpint (p.phase, ==, CW_PHASE_CANCELLED);
      cw_progress_clear (&p);
      g_assert_false (g_file_test (df, G_FILE_TEST_EXISTS));
      assert_no_temp (dst);
    }
}

static void
on_scanned (CwJob   *job,
            gpointer data)
{
  gboolean *seen = data;
  CwProgress p = { 0 };
  cw_job_get_progress (job, &p);
  g_assert_cmpint (p.phase, ==, CW_PHASE_WAITING);
  cw_progress_clear (&p);
  g_assert_nonnull (cw_job_get_drive_keys (job));
  *seen = TRUE;
  cw_job_grant (job);
}

static void
test_gated (void)
{
  g_autofree char *src = fresh (root, "gate-src");
  g_autofree char *dst = fresh (other, "gate-dst");
  g_autofree char *f = path (src, "a.bin");
  write_file (f, 10, 1);
  const char *srcs[] = { f, NULL };
  g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
  g_assert_null (cw_job_get_drive_keys (job));
  cw_job_set_gated (job, TRUE);
  gboolean seen = FALSE;
  g_signal_connect (job, "scanned", G_CALLBACK (on_scanned), &seen);
  run (job, NULL);
  g_assert_true (seen);
  const char *const *keys = cw_job_get_drive_keys (job);
  g_assert_cmpuint (g_strv_length ((char **) keys), ==, 2); /* the build drive and the tmpfs */
  g_autofree char *df = path (dst, "a.bin");
  assert_same_file (f, df);
}

/* Many small files, and many start / cancel / start-again cycles (leaks show under repetition, PLAN.md §4.2). */
static void
test_stress (void)
{
  g_autofree char *src = fresh (other, "stress-src");
  for (guint i = 0; i < 1500; i++)
    {
      g_autofree char *rel = g_strdup_printf ("d%02u/f%04u.txt", i % 37, i);
      g_autofree char *p = path (src, rel);
      write_file (p, i % 300, i);
    }
  g_autofree char *dst = fresh (root, "stress-dst");
  const char *srcs[] = { src, NULL };
  g_autoptr (CwJob) job = new_job (CW_OP_COPY, dst, srcs);
  run (job, NULL);
  CwProgress p = { 0 };
  progress (job, &p);
  g_assert_cmpuint (p.items_done, ==, 1500);
  g_assert_cmpuint (p.n_failed, ==, 0);
  cw_progress_clear (&p);

  for (guint round = 0; round < 25; round++)
    {
      g_autoptr (CwJob) j = new_job (CW_OP_COPY, dst, srcs);
      cw_job_set_conflict_policy (j, round % 2 ? CW_CONFLICT_REPLACE : CW_CONFLICT_KEEP_BOTH);
      g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
      g_signal_connect (j, "finished", G_CALLBACK (on_finished), loop);
      cw_job_start (j);
      g_usleep (2000 * (round % 5));
      cw_job_cancel (j);
      g_main_loop_run (loop);
    }
  g_autofree char *dd = path (dst, "stress-src");
  assert_no_temp (dd);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  const char *build = g_getenv ("G_TEST_BUILDDIR");
  g_assert_nonnull (build);
  root = g_build_filename (build, "cw-engine-tmp", NULL);
  other = g_build_filename (g_get_user_runtime_dir (), "cw-engine-test", NULL);
  rm_rf (root);
  rm_rf (other);
  g_mkdir_with_parents (root, 0755);
  g_mkdir_with_parents (other, 0755);

  g_test_add_func ("/cw-engine/copy-tree", test_copy_tree);
  g_test_add_func ("/cw-engine/same-folder", test_same_folder);
  g_test_add_func ("/cw-engine/conflicts", test_conflicts);
  g_test_add_func ("/cw-engine/merge", test_merge);
  g_test_add_func ("/cw-engine/verify", test_verify);
  g_test_add_func ("/cw-engine/move", test_move);
  g_test_add_func ("/cw-engine/into-itself", test_into_itself);
  g_test_add_func ("/cw-engine/errors", test_errors);
  g_test_add_func ("/cw-engine/pause-cancel", test_pause_cancel);
  g_test_add_func ("/cw-engine/gated", test_gated);
  g_test_add_func ("/cw-engine/stress", test_stress);
  int rc = g_test_run ();
  rm_rf (root);
  rm_rf (other);
  g_free (root);
  g_free (other);
  return rc;
}
