/* Copy dialog — handing a job to the copy process (PLAN.md §15.2). See cp_launch.h. */
#define _GNU_SOURCE 1 /* dladdr, realpath */
#include "cp_launch.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HELPER "nautilus-utils-copy"

char *
cp_launch_find_helper (const char *libexecdir)
{
  const char *env = g_getenv ("NU_CP_HELPER");
  if (env != NULL)
    return g_file_test (env, G_FILE_TEST_IS_EXECUTABLE) ? g_strdup (env) : NULL;
  Dl_info info;
  if (dladdr ((void *) cp_launch_find_helper, &info) != 0 && info.dli_fname != NULL)
    {
      g_autofree char *real = realpath (info.dli_fname, NULL); /* malloc'd; g_free is free() here */
      if (real != NULL)
        {
          g_autofree char *dir = g_path_get_dirname (real);
          g_autofree char *dev = g_build_filename (dir, "src", "copier", HELPER, NULL);
          if (g_file_test (dev, G_FILE_TEST_IS_EXECUTABLE))
            return g_steal_pointer (&dev);
        }
    }
  g_autofree char *installed = libexecdir != NULL ? g_build_filename (libexecdir, HELPER, NULL) : NULL;
  if (installed != NULL && g_file_test (installed, G_FILE_TEST_IS_EXECUTABLE))
    return g_steal_pointer (&installed);
  return NULL;
}

char *
cp_launch_write_job (const char *dir,
                     CwOp        op,
                     GFile      *destination,
                     GFile     **sources,
                     guint       n_sources,
                     GError    **error)
{
  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      int e = errno;
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (e), "Can't create %s: %s", dir, g_strerror (e));
      return NULL;
    }
  g_autoptr (GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < n_sources; i++)
    g_ptr_array_add (uris, g_file_get_uri (sources[i]));
  g_autofree char *dest = g_file_get_uri (destination);
  g_autofree char *text = cw_jobfile_format (op, dest, (const char *const *) uris->pdata, uris->len);
  g_autofree char *tmpl = g_build_filename (dir, "job-XXXXXX", NULL);
  int fd = g_mkstemp_full (tmpl, O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0)
    {
      int e = errno;
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (e), "Can't create a job file: %s", g_strerror (e));
      return NULL;
    }
  gsize len = strlen (text);
  gsize done = 0;
  while (done < len)
    {
      gssize w = write (fd, text + done, len - done);
      if (w < 0 && errno == EINTR)
        continue;
      if (w <= 0)
        {
          int e = errno;
          close (fd);
          g_unlink (tmpl);
          g_set_error (error, G_IO_ERROR, g_io_error_from_errno (e), "Can't write the job file: %s", g_strerror (e));
          return NULL;
        }
      done += (gsize) w;
    }
  close (fd);
  return g_steal_pointer (&tmpl);
}

typedef struct
{
  char          *helper;  /* owned */
  char          *token;   /* owned, may be NULL */
  CwOp           op;
  GFile         *dest;    /* owned */
  GPtrArray     *sources; /* owned (GFile*) */
  CpLaunchDone   done;
  gpointer       data;
  GDestroyNotify destroy;
} Launch;

static void
launch_free (gpointer p)
{
  Launch *l = p;
  g_free (l->helper);
  g_free (l->token);
  g_clear_object (&l->dest);
  g_clear_pointer (&l->sources, g_ptr_array_unref);
  if (l->destroy != NULL)
    l->destroy (l->data);
  g_free (l);
}

static void
on_helper_exit (GObject      *src,
         GAsyncResult *res,
         gpointer      data)
{
  (void) data;
  g_autoptr (GError) error = NULL;
  /* Not a warning: the copy process reports its own problems (on stderr and in its window); under sanitizers its
   * exit status only says that GTK left memory at exit. */
  if (!g_subprocess_wait_check_finish (G_SUBPROCESS (src), res, &error))
    g_debug ("the copy process ended: %s", error->message);
}

/* Worker: writes the job and spawns the copy process. Returns the GSubprocess (so the main thread can reap it). */
static void
launch_thread (GTask        *task,
               gpointer      source,
               gpointer      data,
               GCancellable *cancellable)
{
  (void) source;
  (void) cancellable;
  Launch *l = data;
  g_autofree char *dir = g_build_filename (g_get_user_runtime_dir (), "nautilus-utils", "copy-jobs", NULL);
  g_autoptr (GError) error = NULL;
  g_autofree char *job = cp_launch_write_job (dir, l->op, l->dest, (GFile **) l->sources->pdata, l->sources->len,
                                              &error);
  if (job == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  const char *argv[] = { l->helper, "--job", job, NULL };
  g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDIN_INHERIT);
  if (l->token != NULL) /* Wayland and X11: the copy window may take the focus (GLib forwards it to a running one) */
    {
      g_subprocess_launcher_setenv (launcher, "XDG_ACTIVATION_TOKEN", l->token, TRUE);
      g_subprocess_launcher_setenv (launcher, "DESKTOP_STARTUP_ID", l->token, TRUE);
    }
  GSubprocess *proc = g_subprocess_launcher_spawnv (launcher, argv, &error);
  if (proc == NULL)
    {
      g_unlink (job);
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_task_return_pointer (task, proc, g_object_unref); /* ownership moves to the task */
}

static void
on_launched (GObject      *src,
             GAsyncResult *res,
             gpointer      data)
{
  (void) src;
  (void) data;
  Launch *l = g_task_get_task_data (G_TASK (res));
  g_autoptr (GError) error = NULL;
  g_autoptr (GSubprocess) proc = g_task_propagate_pointer (G_TASK (res), &error);
  if (proc == NULL)
    g_warning ("could not start the copy process: %s", error->message);
  else
    g_subprocess_wait_check_async (proc, NULL, on_helper_exit, NULL); /* reaps it; GIO keeps the process object alive */
  if (l->done != NULL)
    l->done (proc != NULL, l->data);
}

void
cp_launch_job (const char     *helper,
               const char     *token,
               CwOp            op,
               GFile          *destination,
               GFile         **sources,
               guint           n_sources,
               CpLaunchDone    done,
               gpointer        data,
               GDestroyNotify  destroy)
{
  Launch *l = g_new0 (Launch, 1); /* freed with the task */
  l->helper = g_strdup (helper);
  l->token = g_strdup (token);
  l->op = op;
  l->dest = g_object_ref (destination);
  l->sources = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < n_sources; i++)
    g_ptr_array_add (l->sources, g_object_ref (sources[i]));
  l->done = done;
  l->data = data;
  l->destroy = destroy;
  g_autoptr (GTask) task = g_task_new (NULL, NULL, on_launched, NULL);
  g_task_set_task_data (task, l, launch_free);
  g_task_run_in_thread (task, launch_thread);
}
