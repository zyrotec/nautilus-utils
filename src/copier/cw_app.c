/* nautilus-utils-copy: the copy process (PLAN.md §15.2). One instance per session (GApplication uniqueness):
 * later invocations hand their jobs to the running one and exit.
 *
 *   nautilus-utils-copy --job FILE          a job written by Files (read, then deleted)
 *   nautilus-utils-copy --copy|--move --to DIR SOURCE…
 *   options: --verify, --details (start with More details open)
 *
 * Debugging (PLAN.md §15.8 Phase 2): NU_CW_THROTTLE=MB/s slows copies down; NU_CW_SHOT=FILE saves a picture of the
 * window NU_CW_SHOT_DELAY ms (default 3000) after the first job, then cancels everything and quits. */
#include <adwaita.h>
#include <glib/gstdio.h>
#include <string.h>

#include "cw_engine.h"
#include "cw_engine_private.h"
#include "cw_window.h"

#define APP_ID    "io.github.zyrotec.NautilusUtils.Copy"
#define SCHEMA_ID "io.github.zyrotec.NautilusUtils"

static const char *style_sheet =
  ".cw-head { padding: 9px 10px 9px 18px; }"
  ".cw-icon { -gtk-icon-size: 18px; opacity: 0.85; }"
  ".cw-body { padding: 4px 18px 14px 18px; }"
  ".cw-body label { padding: 1px 0; }"
  /* Small text only at GNOME's caption size: other fractions of the owner's font (Adwaita Sans, slight hinting)
   * flatten the tops of "1" and "l" (§15.14) */
  ".cw-barline { margin-bottom: 2px; }"
  ".cw-subtitle { font-size: 0.82em; }"
  ".cw-top { padding: 4px 18px 6px 18px; }"
  ".cw-subtitle-expanded { padding: 2px 18px 12px 18px; }"
  "progressbar.cw-bar > trough, progressbar.cw-bar > trough > progress { min-height: 6px; border-radius: 99px; }"
  "progressbar.cw-row-bar > trough, progressbar.cw-row-bar > trough > progress { min-height: 4px; }"
  "progressbar.cw-row-bar > trough { min-width: 70px; }"
  "progressbar.cw-bar > trough { min-width: 60px; }"
  ".cw-percent { margin-left: 2px; }"
  ".cw-rowline { padding: 0 18px 11px 46px; font-size: 0.82em; }"
  ".cw-details { padding: 10px 18px; font-size: 0.82em; }"
  ".cw-details label { padding: 2px 0; }"
  ".cw-options { padding: 8px 18px; }"
  ".cw-foot { padding: 6px; }"
  ".cw-foot button.circular { min-width: 34px; min-height: 34px; }"
  ".cw-more { padding: 6px 12px; font-weight: normal; }"
  "cw-ring .cw-ring-percent { font-size: 1.45em; font-weight: 500; }"
  "cw-ring .cw-ring-caption { font-size: 0.75em; }"
  ".cw-list > .cw-card + .cw-card { border-top: 1px solid alpha(currentColor, 0.12); }"
  ".cw-tag { background: alpha(@accent_bg_color, 0.15); color: @accent_color; border-radius: 99px; padding: 0 8px;"
  "  font-size: 0.85em; font-weight: bold; }"
  ".cw-compare { padding: 4px 0; }"
  ".cw-accent { color: var(--accent-bg-color); }";

typedef struct
{
  GSettings *settings; /* owned, may be NULL (schema not installed) */
  CwWindow  *window;   /* borrowed (the application holds it), NULL while none */
  gboolean   has_title; /* the installed schema has copy-dialog-title (an older one doesn't) */
  gboolean   has_percent; /* … and copy-dialog-show-percent */
  gboolean   shot_armed;
} App;

static App app_state;

static void
on_window_destroy (GtkWidget *w,
                   gpointer   data)
{
  (void) w;
  (void) data;
  app_state.window = NULL;
}

static CwTitleMode
setting_title (void)
{
  if (app_state.settings == NULL || !app_state.has_title)
    return CW_TITLE_PERCENT;
  g_autofree char *nick = g_settings_get_string (app_state.settings, "copy-dialog-title");
  return g_strcmp0 (nick, "time") == 0 ? CW_TITLE_TIME : CW_TITLE_PERCENT;
}

static void
on_title_setting (GSettings  *settings,
                  const char *key,
                  gpointer    data)
{
  (void) settings;
  (void) key;
  (void) data;
  if (app_state.window != NULL)
    cw_window_set_title_mode (app_state.window, setting_title ());
}

static gboolean
setting_show_percent (void)
{
  return app_state.settings == NULL || !app_state.has_percent ||
         g_settings_get_boolean (app_state.settings, "copy-dialog-show-percent");
}

static void
on_percent_setting (GSettings  *settings,
                    const char *key,
                    gpointer    data)
{
  (void) settings;
  (void) key;
  (void) data;
  if (app_state.window != NULL)
    cw_window_set_show_percent (app_state.window, setting_show_percent ());
}

static gboolean
setting_bool (const char *key)
{
  return app_state.settings != NULL && g_settings_get_boolean (app_state.settings, key);
}

static CwConflictPolicy
setting_policy (void)
{
  if (app_state.settings == NULL)
    return CW_CONFLICT_ASK;
  g_autofree char *nick = g_settings_get_string (app_state.settings, "copy-dialog-conflict");
  if (g_strcmp0 (nick, "replace") == 0)
    return CW_CONFLICT_REPLACE;
  if (g_strcmp0 (nick, "skip") == 0)
    return CW_CONFLICT_SKIP;
  if (g_strcmp0 (nick, "keep-both") == 0)
    return CW_CONFLICT_KEEP_BOTH;
  return CW_CONFLICT_ASK;
}

static gboolean
take_shot (gpointer data)
{
  (void) data;
  const char *path = g_getenv ("NU_CW_SHOT");
  /* The copy window as @path, any other window (a question) as @path with "-2", "-3"… before ".png" */
  GListModel *tops = gtk_window_get_toplevels (); /* borrowed */
  guint k = 1;
  for (guint i = 0; i < g_list_model_get_n_items (tops); i++)
    {
      g_autoptr (GtkWindow) w = g_list_model_get_item (tops, i);
      if (!gtk_widget_get_visible (GTK_WIDGET (w)))
        continue;
      gboolean main_window = CW_IS_WINDOW (w);
      g_autofree char *stem = g_str_has_suffix (path, ".png") ? g_strndup (path, strlen (path) - 4) : g_strdup (path);
      g_autofree char *out = main_window ? g_strdup (path) : g_strdup_printf ("%s-%u.png", stem, ++k);
      gboolean ok = cw_window_save_png (w, out);
      g_message ("screenshot %s: %s", out, ok ? "saved" : "FAILED");
    }
  if (app_state.window != NULL)
    {
      cw_window_cancel_all (app_state.window);
      gtk_window_destroy (GTK_WINDOW (app_state.window));
    }
  return G_SOURCE_REMOVE;
}

static void
add_job (GApplication *gapp,
         CwOp          op,
         GFile        *dest,
         GFile       **sources,
         guint         n,
         gboolean      verify,
         gboolean      details)
{
  if (app_state.window == NULL)
    {
      app_state.window = cw_window_new (GTK_APPLICATION (gapp), details || setting_bool ("copy-dialog-expanded"));
      g_signal_connect (app_state.window, "destroy", G_CALLBACK (on_window_destroy), NULL);
      cw_window_set_title_mode (app_state.window, setting_title ());
      cw_window_set_show_percent (app_state.window, setting_show_percent ());
    }
  g_autoptr (CwJob) job = cw_job_new (op, dest, sources, n);
  cw_job_set_verify (job, verify || setting_bool ("copy-dialog-verify"));
  cw_job_set_conflict_policy (job, setting_policy ());
  cw_window_add_job (app_state.window, job);
  gtk_window_present (GTK_WINDOW (app_state.window));
  if (g_getenv ("NU_CW_SHOT") != NULL && !app_state.shot_armed)
    {
      app_state.shot_armed = TRUE;
      const char *d = g_getenv ("NU_CW_SHOT_DELAY");
      g_timeout_add (d != NULL ? (guint) g_ascii_strtoull (d, NULL, 10) : 3000, take_shot, NULL);
    }
}

/* Reads and deletes a job file; FALSE (with a message on @cl) if it isn't one. */
static gboolean
add_job_file (GApplication            *gapp,
              GApplicationCommandLine *cl,
              const char              *path,
              gboolean                 verify,
              gboolean                 details)
{
  g_autofree char *text = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) jf = g_application_command_line_create_file_for_arg (cl, path);
  if (!g_file_load_contents (jf, NULL, &text, NULL, NULL, &error))
    {
      g_application_command_line_printerr (cl, "%s\n", error->message);
      return FALSE;
    }
  g_file_delete (jf, NULL, NULL);
  CwOp op = CW_OP_COPY;
  g_autofree char *dest = NULL;
  g_auto (GStrv) srcs = NULL;
  if (!cw_jobfile_parse (text, &op, &dest, &srcs, &error))
    {
      g_application_command_line_printerr (cl, "%s: %s\n", path, error->message);
      return FALSE;
    }
  g_autoptr (GFile) d = g_file_new_for_uri (dest);
  g_autoptr (GPtrArray) files = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; srcs[i] != NULL; i++)
    g_ptr_array_add (files, g_file_new_for_uri (srcs[i]));
  add_job (gapp, op, d, (GFile **) files->pdata, files->len, verify, details);
  return TRUE;
}

static int
on_command_line (GApplication            *gapp,
                 GApplicationCommandLine *cl)
{
  gboolean copy = FALSE, move = FALSE, verify = FALSE, details = FALSE;
  g_autofree char *to = NULL;
  g_auto (GStrv) jobs = NULL, rest = NULL;
  GOptionEntry entries[] = {
    { "job", 0, 0, G_OPTION_ARG_FILENAME_ARRAY, &jobs, "Run the copy job in FILE (deleted afterwards)", "FILE" },
    { "copy", 0, 0, G_OPTION_ARG_NONE, &copy, "Copy SOURCE… into --to", NULL },
    { "move", 0, 0, G_OPTION_ARG_NONE, &move, "Move SOURCE… into --to", NULL },
    { "to", 0, 0, G_OPTION_ARG_FILENAME, &to, "Destination folder", "DIR" },
    { "verify", 0, 0, G_OPTION_ARG_NONE, &verify, "Read every copy back and compare it", NULL },
    { "details", 0, 0, G_OPTION_ARG_NONE, &details, "Start with More details open", NULL },
    { G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_FILENAME_ARRAY, &rest, NULL, "SOURCE…" },
    G_OPTION_ENTRY_NULL,
  };
  g_autoptr (GOptionContext) ctx = g_option_context_new ("— copy and move files with progress");
  g_option_context_add_main_entries (ctx, entries, NULL);
  g_option_context_set_help_enabled (ctx, TRUE);
  int argc = 0;
  g_auto (GStrv) argv = g_application_command_line_get_arguments (cl, &argc);
  g_autofree char **args = g_new0 (char *, argc + 1); /* borrowed strings: GOptionContext reorders this array */
  for (int i = 0; i < argc; i++)
    args[i] = argv[i];
  g_autoptr (GError) error = NULL;
  if (!g_option_context_parse (ctx, &argc, &args, &error))
    {
      g_application_command_line_printerr (cl, "%s\n", error->message);
      return 2;
    }
  int rc = 0;
  for (guint i = 0; jobs != NULL && jobs[i] != NULL; i++)
    if (!add_job_file (gapp, cl, jobs[i], verify, details))
      rc = 2;
  if (copy || move)
    {
      if (to == NULL || rest == NULL || rest[0] == NULL || (copy && move))
        {
          g_application_command_line_printerr (cl, "Use --copy or --move, --to DIR and at least one SOURCE\n");
          return 2;
        }
      g_autoptr (GFile) d = g_application_command_line_create_file_for_arg (cl, to);
      g_autoptr (GPtrArray) files = g_ptr_array_new_with_free_func (g_object_unref);
      for (guint i = 0; rest[i] != NULL; i++)
        g_ptr_array_add (files, g_application_command_line_create_file_for_arg (cl, rest[i]));
      add_job (gapp, move ? CW_OP_MOVE : CW_OP_COPY, d, (GFile **) files->pdata, files->len, verify, details);
    }
  else if (jobs == NULL)
    {
      g_application_command_line_printerr (cl, "Nothing to do (see --help)\n");
      rc = 2;
    }
  return rc;
}

static void
on_startup (GApplication *gapp)
{
  (void) gapp;
  g_autoptr (GtkCssProvider) css = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (css, style_sheet);
  gtk_style_context_add_provider_for_display (gdk_display_get_default (), GTK_STYLE_PROVIDER (css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  GSettingsSchemaSource *src = g_settings_schema_source_get_default (); /* borrowed */
  g_autoptr (GSettingsSchema) schema = src != NULL ? g_settings_schema_source_lookup (src, SCHEMA_ID, TRUE) : NULL;
  if (schema != NULL && g_settings_schema_has_key (schema, "copy-dialog-verify"))
    app_state.settings = g_settings_new (SCHEMA_ID);
  app_state.has_title = app_state.settings != NULL && g_settings_schema_has_key (schema, "copy-dialog-title");
  app_state.has_percent = app_state.settings != NULL && g_settings_schema_has_key (schema, "copy-dialog-show-percent");
  if (app_state.has_percent)
    g_signal_connect (app_state.settings, "changed::copy-dialog-show-percent", G_CALLBACK (on_percent_setting), NULL);
  if (app_state.has_title)
    g_signal_connect (app_state.settings, "changed::copy-dialog-title", G_CALLBACK (on_title_setting), NULL);
  const char *throttle = g_getenv ("NU_CW_THROTTLE");
  if (throttle != NULL)
    cw_job_test_throttle = g_ascii_strtod (throttle, NULL) * 1e6;
}

int
main (int argc, char **argv)
{
  g_set_prgname ("nautilus-utils-copy");
  g_set_application_name ("Copy");
  g_autoptr (AdwApplication) app = adw_application_new (APP_ID, G_APPLICATION_HANDLES_COMMAND_LINE);
  g_signal_connect (app, "startup", G_CALLBACK (on_startup), NULL);
  g_signal_connect (app, "command-line", G_CALLBACK (on_command_line), NULL);
  int rc = g_application_run (G_APPLICATION (app), argc, argv);
  g_clear_object (&app_state.settings);
  return rc;
}
