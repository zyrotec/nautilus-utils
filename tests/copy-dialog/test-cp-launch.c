/* Copy dialog launcher (PLAN.md §15.2): job files written by Files parse back in the copy process; the copy process
 * is found (override, development build, installed) or reported missing. */
#include <glib/gstdio.h>

#include "cp_launch.h"

static void
test_write_job (void)
{
  g_autofree char *dir = g_build_filename (g_getenv ("G_TEST_BUILDDIR"), "cp-launch-tmp", "jobs", NULL);
  g_autoptr (GFile) dest = g_file_new_for_path ("/tmp/dest dir");
  GFile *srcs[] = { g_file_new_for_path ("/home/u/a b.txt"), g_file_new_for_uri ("smb://host/share/x;y") };
  g_autoptr (GError) error = NULL;
  g_autofree char *job = cp_launch_write_job (dir, CW_OP_MOVE, dest, srcs, G_N_ELEMENTS (srcs), &error);
  g_assert_no_error (error);
  g_assert_nonnull (job);
  GStatBuf st;
  g_assert_cmpint (g_stat (dir, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0700);
  g_assert_cmpint (g_stat (job, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0600);

  g_autofree char *text = NULL;
  g_assert_true (g_file_get_contents (job, &text, NULL, NULL));
  CwOp op = CW_OP_COPY;
  g_autofree char *d = NULL;
  g_auto (GStrv) s = NULL;
  g_assert_true (cw_jobfile_parse (text, &op, &d, &s, &error));
  g_assert_no_error (error);
  g_assert_cmpint (op, ==, CW_OP_MOVE);
  g_autoptr (GFile) d2 = g_file_new_for_uri (d);
  g_assert_true (g_file_equal (d2, dest));
  g_assert_cmpuint (g_strv_length (s), ==, 2);
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GFile) f = g_file_new_for_uri (s[i]);
      g_assert_true (g_file_equal (f, srcs[i]));
      g_object_unref (srcs[i]);
    }
  g_unlink (job);

  /* A folder that can't be made */
  g_autofree char *bad = cp_launch_write_job ("/proc/no-such/jobs", CW_OP_COPY, dest, &dest, 1, &error);
  g_assert_null (bad);
  g_assert_nonnull (error);
}

static void
test_find_helper (void)
{
  /* The override: an executable is taken, anything else means "none" */
  g_setenv ("NU_CP_HELPER", "/bin/sh", TRUE);
  g_autofree char *a = cp_launch_find_helper (NULL);
  g_assert_cmpstr (a, ==, "/bin/sh");
  g_setenv ("NU_CP_HELPER", "/no/such/helper", TRUE);
  g_autofree char *b = cp_launch_find_helper ("/usr/libexec");
  g_assert_null (b);
  g_unsetenv ("NU_CP_HELPER");
  /* Next to the module's file: this test binary isn't in the build root, so only libexecdir can match */
  g_autofree char *dir = g_build_filename (g_getenv ("G_TEST_BUILDDIR"), "cp-launch-tmp", "libexec", NULL);
  g_mkdir_with_parents (dir, 0755);
  g_autofree char *helper = g_build_filename (dir, "nautilus-utils-copy", NULL);
  g_assert_true (g_file_set_contents (helper, "#!/bin/sh\n", -1, NULL));
  g_assert_cmpint (g_chmod (helper, 0755), ==, 0);
  g_autofree char *c = cp_launch_find_helper (dir);
  g_assert_cmpstr (c, ==, helper);
  g_autofree char *e = cp_launch_find_helper ("/no/such/dir");
  g_assert_null (e);
  g_unlink (helper);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_assert_nonnull (g_getenv ("G_TEST_BUILDDIR"));
  g_test_add_func ("/cp-launch/write-job", test_write_job);
  g_test_add_func ("/cp-launch/find-helper", test_find_helper);
  return g_test_run ();
}
