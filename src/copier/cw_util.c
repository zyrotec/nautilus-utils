/* Copy process — pure helpers (PLAN.md §15). See cw_util.h. */
#define _GNU_SOURCE 1 /* realpath */
#include "cw_util.h"

#include <gio/gunixmounts.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#define JOB_MAGIC "nautilus-utils-copy-job 1"

/* ---- Job files ---------------------------------------------------------------------------------------------- */

char *
cw_jobfile_format (CwOp               op,
                   const char        *destination,
                   const char *const *sources,
                   guint              n_sources)
{
  GString *s = g_string_new (JOB_MAGIC "\n");
  g_string_append_printf (s, "operation %s\n", op == CW_OP_MOVE ? "move" : "copy");
  g_string_append_printf (s, "destination %s\n", destination);
  for (guint i = 0; i < n_sources; i++)
    g_string_append_printf (s, "source %s\n", sources[i]);
  return g_string_free (s, FALSE);
}

/* URIs are percent-encoded: no spaces or control characters (so none of our separators). */
static gboolean
plausible_uri (const char *s)
{
  g_autofree char *scheme = g_uri_parse_scheme (s);
  if (scheme == NULL)
    return FALSE;
  for (const char *p = s; *p != '\0'; p++)
    if ((guchar) *p <= ' ')
      return FALSE;
  return TRUE;
}

gboolean
cw_jobfile_parse (const char  *text,
                  CwOp        *op,
                  char       **destination,
                  char      ***sources,
                  GError     **error)
{
  g_auto (GStrv) lines = g_strsplit (text, "\n", -1);
  if (lines[0] == NULL || g_strcmp0 (lines[0], JOB_MAGIC) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Not a copy job");
      return FALSE;
    }
  gboolean have_op = FALSE;
  CwOp o = CW_OP_COPY;
  g_autofree char *dest = NULL;
  g_autoptr (GStrvBuilder) srcs = g_strv_builder_new ();
  guint n = 0;
  for (guint i = 1; lines[i] != NULL; i++)
    {
      const char *l = lines[i];
      if (*l == '\0')
        continue;
      if (g_str_has_prefix (l, "operation "))
        {
          const char *v = l + strlen ("operation ");
          if (g_str_equal (v, "copy"))
            o = CW_OP_COPY;
          else if (g_str_equal (v, "move"))
            o = CW_OP_MOVE;
          else
            {
              g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unknown operation “%s”", v);
              return FALSE;
            }
          have_op = TRUE;
        }
      else if (g_str_has_prefix (l, "destination ") && plausible_uri (l + strlen ("destination ")))
        {
          g_free (dest);
          dest = g_strdup (l + strlen ("destination "));
        }
      else if (g_str_has_prefix (l, "source ") && plausible_uri (l + strlen ("source ")))
        {
          g_strv_builder_add (srcs, l + strlen ("source "));
          n++;
        }
      else
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Bad line %u in the copy job", i + 1);
          return FALSE;
        }
    }
  if (!have_op || dest == NULL || n == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Incomplete copy job");
      return FALSE;
    }
  *op = o;
  *destination = g_steal_pointer (&dest);
  *sources = g_strv_builder_end (srcs);
  return TRUE;
}

/* ---- Names -------------------------------------------------------------------------------------------------- */

/* Length of @name's base (what comes before the extension). Folders and dot-files without another dot have no
 * extension; common double extensions (".tar.gz") stay together. */
static gsize
base_length (const char *name,
             gboolean    is_dir)
{
  gsize len = strlen (name);
  if (is_dir)
    return len;
  const char *dot = strrchr (name, '.');
  if (dot == NULL || dot == name)
    return len;
  gsize base = (gsize) (dot - name);
  static const char *const doubles[] = { ".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst", ".tar.lz", NULL };
  for (guint i = 0; doubles[i] != NULL; i++)
    {
      gsize dl = strlen (doubles[i]);
      if (len > dl && g_ascii_strcasecmp (name + len - dl, doubles[i]) == 0)
        return len - dl;
    }
  return base;
}

char *
cw_name_variant (const char *name,
                 gboolean    is_dir,
                 CwNameKind  kind,
                 guint       n)
{
  gsize base = base_length (name, is_dir);
  g_autofree char *tag = NULL;
  if (kind == CW_NAME_COPY)
    tag = n <= 1 ? g_strdup ("Copy") : g_strdup_printf ("Copy %u", n);
  else
    tag = g_strdup_printf ("%u", MAX (n, 2u));
  return g_strdup_printf ("%.*s (%s)%s", (int) base, name, tag, name + base);
}

char *
cw_temp_name (const char *name,
              guint       n)
{
  return n <= 1 ? g_strdup_printf (".%s.nu-part", name) : g_strdup_printf (".%s.%u.nu-part", name, n);
}

gboolean
cw_is_temp_name (const char *name)
{
  return name != NULL && name[0] == '.' && g_str_has_suffix (name, ".nu-part") && strlen (name) > strlen (".nu-part") + 1;
}

/* ---- Text --------------------------------------------------------------------------------------------------- */

char *
cw_format_speed (double bytes_per_second)
{
  if (bytes_per_second < 0)
    bytes_per_second = 0;
  g_autofree char *size = g_format_size ((guint64) bytes_per_second);
  return g_strdup_printf ("%s/s", size);
}

char *
cw_format_eta (gint64 seconds)
{
  if (seconds < 0)
    return g_strdup ("Calculating…");
  if (seconds < 60)
    return g_strdup_printf ("%d sec left", (int) MAX (seconds, 1));
  if (seconds < 3600)
    {
      int m = (int) (seconds / 60), s = (int) (seconds % 60);
      return s == 0 ? g_strdup_printf ("%d min left", m) : g_strdup_printf ("%d min %d sec left", m, s);
    }
  gint64 h = seconds / 3600;
  int m = (int) ((seconds % 3600) / 60);
  return m == 0 ? g_strdup_printf ("%" G_GINT64_FORMAT " h left", h)
                : g_strdup_printf ("%" G_GINT64_FORMAT " h %d min left", h, m);
}

double
cw_scale_top (double max)
{
  if (max <= 0)
    return 1e6; /* 1 MB/s */
  double e = pow (10, floor (log10 (max)));
  const double steps[] = { 1, 2, 5, 10 };
  for (guint i = 0; i < G_N_ELEMENTS (steps); i++)
    if (steps[i] * e >= max * (1 - 1e-9))
      return steps[i] * e;
  return 10 * e;
}

char *
cw_format_scale (double v)
{
  static const struct
  {
    double      f;
    const char *unit;
  } units[] = { { 1e12, "TB/s" }, { 1e9, "GB/s" }, { 1e6, "MB/s" }, { 1e3, "kB/s" } };
  for (guint i = 0; i < G_N_ELEMENTS (units); i++)
    if (v >= units[i].f)
      return g_strdup_printf ("%g %s", v / units[i].f, units[i].unit);
  return g_strdup_printf ("%g B/s", MAX (v, 0));
}

/* ---- Speed -------------------------------------------------------------------------------------------------- */

#define SMOOTH_TAU_US (4 * G_USEC_PER_SEC) /* time constant of the averaged speed behind the time left */

void
cw_speed_reset (CwSpeed *s)
{
  memset (s, 0, sizeof *s);
}

/* Index of the @age-th newest sample (0 = newest). */
static guint
slot (const CwSpeed *s,
      guint          age)
{
  return (s->head + CW_SPEED_SAMPLES - 1 - age) % CW_SPEED_SAMPLES;
}

void
cw_speed_add (CwSpeed *s,
              gint64   now_us,
              guint64  bytes_done)
{
  if (s->count > 0)
    {
      guint last = slot (s, 0);
      if (bytes_done < s->bytes[last] || now_us <= s->t[last])
        return;
      if (now_us - s->t[last] < G_USEC_PER_SEC / 5) /* asked more often (window and cards): keep a 200 ms grid */
        return;
    }
  if (s->count == 0)
    {
      s->first_t = now_us;
      s->first_bytes = bytes_done;
    }
  s->t[s->head] = now_us;
  s->bytes[s->head] = bytes_done;
  s->head = (s->head + 1) % CW_SPEED_SAMPLES;
  if (s->count < CW_SPEED_SAMPLES)
    s->count++;

  double rate = cw_speed_rate (s, G_USEC_PER_SEC);
  if (rate <= 0 && s->smoothed <= 0)
    return;
  if (s->smoothed_t == 0 || s->smoothed <= 0)
    s->smoothed = rate;
  else
    {
      double dt = (double) (now_us - s->smoothed_t);
      double a = dt / (dt + SMOOTH_TAU_US);
      s->smoothed += a * (rate - s->smoothed);
    }
  s->smoothed_t = now_us;
}

double
cw_speed_rate (const CwSpeed *s,
               gint64         window_us)
{
  if (s->count < 2)
    return 0;
  guint newest = slot (s, 0);
  guint oldest = newest;
  for (guint age = 1; age < s->count; age++)
    {
      guint i = slot (s, age);
      oldest = i;
      if (s->t[newest] - s->t[i] >= window_us)
        break;
    }
  gint64 dt = s->t[newest] - s->t[oldest];
  if (dt < G_USEC_PER_SEC / 4)
    return 0;
  return (double) (s->bytes[newest] - s->bytes[oldest]) * G_USEC_PER_SEC / (double) dt;
}

gint64
cw_speed_eta (const CwSpeed *s,
              guint64        remaining)
{
  if (remaining == 0)
    return 0;
  double rate = s->smoothed;
  if (s->count > 1)
    {
      guint newest = (s->head + CW_SPEED_SAMPLES - 1) % CW_SPEED_SAMPLES;
      gint64 span = s->t[newest] - s->first_t;
      if (span >= 3 * G_USEC_PER_SEC && s->bytes[newest] > s->first_bytes)
        rate = (double) (s->bytes[newest] - s->first_bytes) * G_USEC_PER_SEC / (double) span;
    }
  if (rate < 1)
    return -1;
  return (gint64) ((double) remaining / rate + 0.5);
}

/* ---- Drives ------------------------------------------------------------------------------------------------- */

/* The whole disk under sysfs block device @sys (a /sys/dev/block/M:m path), or NULL. Follows partitions to their
 * disk and device-mapper / RAID devices (LUKS, LVM) to the first disk below them. Returns a new string. */
static char *
disk_of_sysfs (const char *sys,
               int         depth)
{
  g_autofree char *real = realpath (sys, NULL); /* malloc'd: freed by g_free (same allocator in glibc) */
  if (real == NULL || depth > 4)
    return NULL;
  g_autofree char *slaves = g_build_filename (real, "slaves", NULL);
  g_autoptr (GDir) dir = g_dir_open (slaves, 0, NULL);
  const char *first = dir != NULL ? g_dir_read_name (dir) : NULL;
  if (first != NULL)
    {
      g_autofree char *below = g_build_filename (slaves, first, NULL);
      char *r = disk_of_sysfs (below, depth + 1);
      if (r != NULL)
        return r;
    }
  g_autofree char *part = g_build_filename (real, "partition", NULL);
  if (g_file_test (part, G_FILE_TEST_EXISTS))
    {
      g_autofree char *parent = g_path_get_dirname (real);
      return g_path_get_basename (parent);
    }
  return g_path_get_basename (real);
}

char *
cw_drive_key (GFile        *file,
              GCancellable *cancellable)
{
  const char *path = g_file_peek_path (file);
  if (path != NULL)
    {
      /* The mount's device (works for btrfs subvolumes, whose st_dev is anonymous). Walk up for files that don't
       * exist yet. */
      g_autoptr (GFile) f = g_object_ref (file);
      while (f != NULL)
        {
          g_autoptr (GUnixMountEntry) m = g_unix_mount_for (g_file_peek_path (f), NULL);
          if (m != NULL)
            {
              const char *dev = g_unix_mount_get_device_path (m);
              struct stat st;
              if (dev != NULL && g_str_has_prefix (dev, "/dev/") && stat (dev, &st) == 0 && S_ISBLK (st.st_mode))
                {
                  g_autofree char *sys = g_strdup_printf ("/sys/dev/block/%u:%u", major (st.st_rdev),
                                                          minor (st.st_rdev));
                  g_autofree char *disk = disk_of_sysfs (sys, 0);
                  if (disk != NULL)
                    return g_strdup_printf ("disk:%s", disk);
                }
              break;
            }
          GFile *parent = g_file_get_parent (f);
          g_set_object (&f, parent);
          g_clear_object (&parent);
        }
    }
  g_autoptr (GFileInfo) info = g_file_query_info (file, G_FILE_ATTRIBUTE_ID_FILESYSTEM, G_FILE_QUERY_INFO_NONE,
                                                  cancellable, NULL);
  const char *fs = info != NULL ? g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM) : NULL;
  if (fs != NULL)
    return g_strdup_printf ("fs:%s", fs);
  g_autoptr (GMount) mount = g_file_find_enclosing_mount (file, cancellable, NULL);
  if (mount != NULL)
    {
      g_autoptr (GFile) root = g_mount_get_root (mount);
      g_autofree char *uri = g_file_get_uri (root);
      return g_strdup_printf ("mount:%s", uri);
    }
  g_autofree char *uri = g_file_get_uri (file);
  return g_strdup_printf ("uri:%s", uri);
}

gboolean
cw_keys_overlap (const char *const *a,
                 const char *const *b)
{
  if (a == NULL || b == NULL)
    return FALSE;
  for (guint i = 0; a[i] != NULL; i++)
    if (g_strv_contains (b, a[i]))
      return TRUE;
  return FALSE;
}
