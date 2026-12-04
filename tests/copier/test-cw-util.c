/* Copy process helpers (PLAN.md §15): job files, names, text, speed maths, drives. */
#include <glib/gstdio.h>

#include "cw_util.h"

static void
test_jobfile (void)
{
  const char *src[] = { "file:///home/u/a%20b.txt", "file:///home/u/semi;colon", "smb://host/share/x" };
  g_autofree char *text = cw_jobfile_format (CW_OP_MOVE, "file:///mnt/dest", src, G_N_ELEMENTS (src));
  CwOp op = CW_OP_COPY;
  g_autofree char *dest = NULL;
  g_auto (GStrv) sources = NULL;
  g_autoptr (GError) error = NULL;
  g_assert_true (cw_jobfile_parse (text, &op, &dest, &sources, &error));
  g_assert_no_error (error);
  g_assert_cmpint (op, ==, CW_OP_MOVE);
  g_assert_cmpstr (dest, ==, "file:///mnt/dest");
  g_assert_cmpuint (g_strv_length (sources), ==, 3);
  for (guint i = 0; i < 3; i++)
    g_assert_cmpstr (sources[i], ==, src[i]);

  const char *bad[] = {
    "",
    "something else\noperation copy\ndestination file:///a\nsource file:///b\n",
    "nautilus-utils-copy-job 1\noperation delete\ndestination file:///a\nsource file:///b\n",
    "nautilus-utils-copy-job 1\noperation copy\nsource file:///b\n",
    "nautilus-utils-copy-job 1\noperation copy\ndestination file:///a\n",
    "nautilus-utils-copy-job 1\noperation copy\ndestination file:///a\nsource /no/scheme\n",
    "nautilus-utils-copy-job 1\noperation copy\ndestination file:///a\nsource file:///with space\n",
    "nautilus-utils-copy-job 1\ncopy\n",
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      g_autofree char *d = NULL;
      g_auto (GStrv) s = NULL;
      g_autoptr (GError) e = NULL;
      g_assert_false (cw_jobfile_parse (bad[i], &op, &d, &s, &e));
      g_assert_error (e, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
      g_assert_null (d);
      g_assert_null (s);
    }
}

static void
test_names (void)
{
  struct
  {
    const char *name;
    gboolean    dir;
    CwNameKind  kind;
    guint       n;
    const char *want;
  } cases[] = {
    { "a.txt", FALSE, CW_NAME_COPY, 1, "a (Copy).txt" },
    { "a.txt", FALSE, CW_NAME_COPY, 2, "a (Copy 2).txt" },
    { "a.txt", FALSE, CW_NAME_NUMBER, 2, "a (2).txt" },
    { "a.txt", FALSE, CW_NAME_NUMBER, 0, "a (2).txt" },
    { "noext", FALSE, CW_NAME_COPY, 1, "noext (Copy)" },
    { ".bashrc", FALSE, CW_NAME_NUMBER, 3, ".bashrc (3)" },
    { "archive.tar.gz", FALSE, CW_NAME_NUMBER, 2, "archive (2).tar.gz" },
    { "photo.JPG", FALSE, CW_NAME_COPY, 1, "photo (Copy).JPG" },
    { "dir.d", TRUE, CW_NAME_NUMBER, 2, "dir.d (2)" },
    { "Ünïcødé ✓.mp4", FALSE, CW_NAME_COPY, 1, "Ünïcødé ✓ (Copy).mp4" },
  };
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      g_autofree char *got = cw_name_variant (cases[i].name, cases[i].dir, cases[i].kind, cases[i].n);
      g_assert_cmpstr (got, ==, cases[i].want);
    }
  g_autofree char *t1 = cw_temp_name ("a.txt", 1);
  g_autofree char *t2 = cw_temp_name ("a.txt", 2);
  g_assert_cmpstr (t1, ==, ".a.txt.nu-part");
  g_assert_cmpstr (t2, ==, ".a.txt.2.nu-part");
  g_assert_true (cw_is_temp_name (t1));
  g_assert_true (cw_is_temp_name (t2));
  g_assert_false (cw_is_temp_name ("a.txt"));
  g_assert_false (cw_is_temp_name (".nu-part"));
  g_assert_false (cw_is_temp_name (NULL));
}

static void
test_format (void)
{
  struct
  {
    gint64      s;
    const char *want;
  } eta[] = {
    { -1, "Calculating…" }, { 0, "1 sec left" },         { 45, "45 sec left" },          { 60, "1 min left" },
    { 75, "1 min 15 sec left" }, { 3599, "59 min 59 sec left" }, { 3600, "1 h left" }, { 7500, "2 h 5 min left" },
  };
  for (guint i = 0; i < G_N_ELEMENTS (eta); i++)
    {
      g_autofree char *got = cw_format_eta (eta[i].s);
      g_assert_cmpstr (got, ==, eta[i].want);
    }
  g_autofree char *s1 = cw_format_speed (125e6);
  g_autofree char *s2 = cw_format_speed (-5);
  g_assert_cmpstr (s1, ==, "125.0\u00a0MB/s"); /* g_format_size: no-break space */
  g_assert_cmpstr (s2, ==, "0 bytes/s");
}

static void
test_scale (void)
{
  g_assert_cmpfloat (cw_scale_top (0), ==, 1e6);
  g_assert_cmpfloat (cw_scale_top (161e6), ==, 200e6);
  g_assert_cmpfloat (cw_scale_top (200e6), ==, 200e6);
  g_assert_cmpfloat (cw_scale_top (201e6), ==, 500e6);
  g_assert_cmpfloat (cw_scale_top (600e6), ==, 1e9);
  g_assert_cmpfloat (cw_scale_top (3.2e3), ==, 5e3);
  const struct
  {
    double      v;
    const char *want;
  } t[] = { { 200e6, "200 MB/s" }, { 2.5e9, "2.5 GB/s" }, { 5e3, "5 kB/s" }, { 500, "500 B/s" }, { 1e12, "1 TB/s" } };
  for (guint i = 0; i < G_N_ELEMENTS (t); i++)
    {
      g_autofree char *got = cw_format_scale (t[i].v);
      g_assert_cmpstr (got, ==, t[i].want);
    }
}

static void
test_speed (void)
{
  CwSpeed s;
  cw_speed_reset (&s);
  g_assert_cmpfloat (cw_speed_rate (&s, G_USEC_PER_SEC), ==, 0);
  g_assert_cmpint (cw_speed_eta (&s, 1000), ==, -1);
  g_assert_cmpint (cw_speed_eta (&s, 0), ==, 0);

  /* 100 MB/s for 10 s, sampled every 250 ms */
  gint64 t0 = 1000000;
  for (int i = 0; i <= 40; i++)
    cw_speed_add (&s, t0 + i * 250000, (guint64) i * 25000000);
  g_assert_cmpfloat_with_epsilon (cw_speed_rate (&s, 2 * G_USEC_PER_SEC), 1e8, 1e3);
  g_assert_cmpint (cw_speed_eta (&s, 1000000000), >=, 9);
  g_assert_cmpint (cw_speed_eta (&s, 1000000000), <=, 11);

  /* Going backwards or standing still in time is ignored */
  guint count = s.count;
  cw_speed_add (&s, t0 + 41 * 250000, 5);
  cw_speed_add (&s, t0 + 40 * 250000, 2000000000);
  g_assert_cmpuint (s.count, ==, count);

  /* Slows to 10 MB/s: the recent rate follows at once, the smoothed one (time left) goes down gradually */
  for (int i = 1; i <= 40; i++)
    cw_speed_add (&s, t0 + (40 + i) * 250000, 1000000000 + (guint64) i * 2500000);
  g_assert_cmpfloat_with_epsilon (cw_speed_rate (&s, 2 * G_USEC_PER_SEC), 1e7, 1e3);
  g_assert_cmpfloat (s.smoothed, <, 3e7);

  /* A stall (a slow destination catching up): the recent speed drops to 0, the time left stays sensible — it uses
   * the average since the (re)start: 1 GB in 10 s, then 5 s without progress → 1 GB / 15 s ≈ 66.7 MB/s. */
  cw_speed_reset (&s);
  for (int i = 0; i <= 40; i++)
    cw_speed_add (&s, t0 + i * 250000, (guint64) i * 25000000);
  for (int i = 1; i <= 20; i++)
    cw_speed_add (&s, t0 + (40 + i) * 250000, 1000000000 + (guint64) i); /* a byte now and then */
  g_assert_cmpfloat (cw_speed_rate (&s, 2 * G_USEC_PER_SEC), <, 10);
  g_assert_cmpint (cw_speed_eta (&s, 1000000000), >=, 14);
  g_assert_cmpint (cw_speed_eta (&s, 1000000000), <=, 16);

  /* Samples closer than 250 ms give no rate */
  cw_speed_reset (&s);
  cw_speed_add (&s, 1000, 0);
  cw_speed_add (&s, 101000, 1000);
  g_assert_cmpfloat (cw_speed_rate (&s, G_USEC_PER_SEC), ==, 0);
}

static void
test_drive_key (void)
{
  const char *build = g_getenv ("G_TEST_BUILDDIR");
  g_assert_nonnull (build);
  g_autoptr (GFile) a = g_file_new_for_path (build);
  g_autoptr (GFile) b = g_file_get_child (a, "does-not-exist/deeper");
  g_autoptr (GFile) runtime = g_file_new_for_path (g_get_user_runtime_dir ());
  g_autofree char *ka = cw_drive_key (a, NULL);
  g_autofree char *kb = cw_drive_key (b, NULL);
  g_autofree char *kr = cw_drive_key (runtime, NULL);
  g_test_message ("build: %s, runtime dir: %s", ka, kr);
  g_assert_nonnull (ka);
  g_assert_cmpstr (ka, ==, kb);
  g_assert_nonnull (kr);
  g_assert_cmpstr (ka, !=, kr); /* the runtime dir is a tmpfs */

  const char *x[] = { "disk:sda", "fs:1", NULL };
  const char *y[] = { "disk:sdb", "fs:1", NULL };
  const char *z[] = { "disk:sdc", NULL };
  g_assert_true (cw_keys_overlap (x, y));
  g_assert_false (cw_keys_overlap (x, z));
  g_assert_false (cw_keys_overlap (NULL, z));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cw-util/jobfile", test_jobfile);
  g_test_add_func ("/cw-util/names", test_names);
  g_test_add_func ("/cw-util/format", test_format);
  g_test_add_func ("/cw-util/scale", test_scale);
  g_test_add_func ("/cw-util/speed", test_speed);
  g_test_add_func ("/cw-util/drive-key", test_drive_key);
  return g_test_run ();
}
