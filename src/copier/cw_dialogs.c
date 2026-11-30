/* Copy window — the questions a job asks (PLAN.md §15.3). See cw_dialogs.h. */
#include "cw_dialogs.h"

typedef struct
{
  CwJob      *job;      /* owned ref */
  CwQuestion *q;        /* owned ref */
  GtkWidget  *all;      /* the dialog's "for all" check button (borrowed; the dialog owns it), or NULL */
} Ask;

/* GClosureNotify of the dialog's response handler: frees the Ask. */
static void
ask_free (gpointer  p,
          GClosure *closure)
{
  (void) closure;
  Ask *a = p;
  g_object_unref (a->job);
  cw_question_unref (a->q);
  g_free (a);
}

/* GClosureNotify freeing plain g_new'd data. */
static void
closure_free (gpointer  p,
              GClosure *closure)
{
  (void) closure;
  g_free (p);
}

static CwAnswer
answer_for (const char *response)
{
  static const struct
  {
    const char *id;
    CwAnswer    answer;
  } map[] = {
    { "replace", CW_ANSWER_REPLACE }, { "merge", CW_ANSWER_MERGE },   { "skip", CW_ANSWER_SKIP },
    { "keep", CW_ANSWER_KEEP_BOTH },  { "retry", CW_ANSWER_RETRY },   { "continue", CW_ANSWER_CONTINUE },
    { "cancel", CW_ANSWER_CANCEL },
  };
  for (guint i = 0; i < G_N_ELEMENTS (map); i++)
    if (g_strcmp0 (response, map[i].id) == 0)
      return map[i].answer;
  return CW_ANSWER_SKIP;
}

static void
on_response (AdwAlertDialog *dialog,
             const char     *response,
             gpointer        data)
{
  (void) dialog;
  Ask *a = data;
  gboolean all = a->all != NULL && gtk_check_button_get_active (GTK_CHECK_BUTTON (a->all));
  cw_job_answer (a->job, a->q, answer_for (response), all);
}

static void
on_job_finished (CwJob   *job,
                 gpointer data)
{
  (void) job;
  adw_dialog_force_close (ADW_DIALOG (data));
}

/* ---- The comparison of a conflict --------------------------------------------------------------------------- */

static char *
date_text (GFileInfo *info)
{
  g_autoptr (GDateTime) dt = info != NULL ? g_file_info_get_modification_date_time (info) : NULL;
  if (dt == NULL)
    return g_strdup ("unknown");
  g_autoptr (GDateTime) local = g_date_time_to_local (dt);
  return g_date_time_format (local, "%-d %b %Y, %H:%M");
}

static GtkWidget *
side (const char *title,
      GFileInfo  *info,
      const char *tag)
{
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_add_css_class (row, "cw-compare");
  GtkWidget *img = NULL;
  const char *thumb = info != NULL ? g_file_info_get_attribute_byte_string (info, G_FILE_ATTRIBUTE_THUMBNAIL_PATH)
                                   : NULL;
  if (thumb != NULL)
    {
      img = gtk_picture_new_for_filename (thumb);
      gtk_picture_set_content_fit (GTK_PICTURE (img), GTK_CONTENT_FIT_CONTAIN);
      gtk_widget_set_size_request (img, 48, 48);
    }
  else
    {
      GIcon *icon = info != NULL ? g_file_info_get_icon (info) : NULL; /* borrowed */
      img = icon != NULL ? gtk_image_new_from_gicon (icon) : gtk_image_new_from_icon_name ("text-x-generic");
      gtk_image_set_pixel_size (GTK_IMAGE (img), 48);
    }
  gtk_widget_set_valign (img, GTK_ALIGN_CENTER);
  GtkWidget *col = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget *head = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *t = gtk_label_new (title);
  gtk_widget_add_css_class (t, "heading");
  gtk_label_set_xalign (GTK_LABEL (t), 0);
  gtk_box_append (GTK_BOX (head), t);
  if (tag != NULL)
    {
      GtkWidget *tg = gtk_label_new (tag);
      gtk_widget_add_css_class (tg, "cw-tag");
      gtk_box_append (GTK_BOX (head), tg);
    }
  gboolean dir = info != NULL && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY;
  g_autofree char *size = info != NULL && !dir ? g_format_size ((guint64) MAX (g_file_info_get_size (info), 0))
                                               : g_strdup ("Folder");
  g_autofree char *date = date_text (info);
  g_autofree char *line = g_strdup_printf ("%s • Modified %s", size, date);
  GtkWidget *l = gtk_label_new (line);
  gtk_widget_add_css_class (l, "dim-label");
  gtk_label_set_xalign (GTK_LABEL (l), 0);
  gtk_box_append (GTK_BOX (col), head);
  gtk_box_append (GTK_BOX (col), l);
  gtk_box_append (GTK_BOX (row), img);
  gtk_box_append (GTK_BOX (row), col);
  return row;
}

/* "Newer", "Larger" (or both) for @a compared with @b, or NULL. Returns a new string. */
static char *
tag_for (GFileInfo *a,
         GFileInfo *b)
{
  if (a == NULL || b == NULL)
    return NULL;
  g_autoptr (GDateTime) ta = g_file_info_get_modification_date_time (a);
  g_autoptr (GDateTime) tb = g_file_info_get_modification_date_time (b);
  gboolean newer = ta != NULL && tb != NULL && g_date_time_compare (ta, tb) > 0;
  gboolean dirs = g_file_info_get_file_type (a) == G_FILE_TYPE_DIRECTORY;
  gboolean larger = !dirs && g_file_info_get_size (a) > g_file_info_get_size (b);
  if (newer && larger)
    return g_strdup ("Newer, larger");
  if (newer)
    return g_strdup ("Newer");
  if (larger)
    return g_strdup ("Larger");
  return NULL;
}

/* ---- Presenting --------------------------------------------------------------------------------------------- */

static char *
display_name (GFile     *file,
              GFileInfo *info)
{
  const char *dn = info != NULL ? g_file_info_get_display_name (info) : NULL;
  return dn != NULL ? g_strdup (dn) : g_file_get_basename (file);
}

static char *
folder_name (GFile *file)
{
  g_autoptr (GFile) parent = file != NULL ? g_file_get_parent (file) : NULL;
  return parent != NULL ? g_file_get_basename (parent) : g_strdup ("the destination");
}

void
cw_question_present (CwJob      *job,
                     CwQuestion *q)
{
  gboolean move = cw_job_get_op (job) == CW_OP_MOVE;
  AdwDialog *dialog = adw_alert_dialog_new (NULL, NULL); /* floating; owned by its window once presented */
  AdwAlertDialog *ad = ADW_ALERT_DIALOG (dialog);
  Ask *a = g_new0 (Ask, 1); /* freed with the dialog */
  a->job = g_object_ref (job);
  a->q = cw_question_ref (q);

  g_autofree char *name = q->source != NULL ? display_name (q->source, q->source_info) : NULL;
  switch (q->kind)
    {
    case CW_QUESTION_CONFLICT:
      {
        gboolean dirs = (q->answers & CW_ANSWER_MERGE) != 0;
        gboolean files = (q->answers & CW_ANSWER_REPLACE) != 0;
        g_autofree char *where = folder_name (q->target);
        if (dirs)
          {
            adw_alert_dialog_format_heading (ad, "Merge Folder “%s”?", name);
            adw_alert_dialog_format_body (ad, "A folder with the same name already exists in “%s”. Merging "
                                              "puts what is inside into it; items with the same name are asked "
                                              "about one by one.", where);
          }
        else if (files)
          {
            adw_alert_dialog_format_heading (ad, "Replace “%s”?", name);
            adw_alert_dialog_format_body (ad, "An item with the same name already exists in “%s”.", where);
          }
        else
          {
            adw_alert_dialog_format_heading (ad, "“%s” Already Exists", name);
            adw_alert_dialog_format_body (ad, "“%s” already has a %s with this name, so it can't be replaced.", where,
                                          q->target_info != NULL &&
                                              g_file_info_get_file_type (q->target_info) == G_FILE_TYPE_DIRECTORY
                                            ? "folder"
                                            : "file");
          }
        GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
        g_autofree char *tag_old = tag_for (q->target_info, q->source_info);
        g_autofree char *tag_new = tag_for (q->source_info, q->target_info);
        g_autofree char *in_where = g_strdup_printf ("In “%s”", where);
        gtk_box_append (GTK_BOX (box), side (in_where, q->target_info, tag_old));
        gtk_box_append (GTK_BOX (box), side (move ? "Moving here" : "Copying here", q->source_info, tag_new));
        a->all = gtk_check_button_new_with_label ("Do this for all conflicts");
        gtk_widget_set_halign (a->all, GTK_ALIGN_CENTER);
        gtk_box_append (GTK_BOX (box), a->all);
        adw_alert_dialog_set_extra_child (ad, box);
        adw_alert_dialog_add_response (ad, "skip", "_Skip");
        adw_alert_dialog_add_response (ad, "keep", "_Keep Both");
        if (dirs)
          {
            adw_alert_dialog_add_response (ad, "merge", "_Merge");
            adw_alert_dialog_set_response_appearance (ad, "merge", ADW_RESPONSE_SUGGESTED);
            adw_alert_dialog_set_default_response (ad, "merge");
          }
        else if (files)
          {
            adw_alert_dialog_add_response (ad, "replace", "_Replace");
            adw_alert_dialog_set_response_appearance (ad, "replace", ADW_RESPONSE_DESTRUCTIVE);
            adw_alert_dialog_set_default_response (ad, "skip");
          }
        adw_alert_dialog_set_close_response (ad, "skip");
        break;
      }
    case CW_QUESTION_ERROR:
      adw_alert_dialog_format_heading (ad, move ? "Couldn't Move “%s”" : "Couldn't Copy “%s”", name);
      adw_alert_dialog_set_body (ad, q->message != NULL ? q->message : "");
      a->all = gtk_check_button_new_with_label ("Skip all items that fail");
      gtk_widget_set_halign (a->all, GTK_ALIGN_CENTER);
      adw_alert_dialog_set_extra_child (ad, a->all);
      adw_alert_dialog_add_response (ad, "cancel", move ? "_Stop Moving" : "_Stop Copying");
      adw_alert_dialog_add_response (ad, "skip", "_Skip");
      adw_alert_dialog_add_response (ad, "retry", "_Retry");
      adw_alert_dialog_set_response_appearance (ad, "retry", ADW_RESPONSE_SUGGESTED);
      adw_alert_dialog_set_default_response (ad, "retry");
      adw_alert_dialog_set_close_response (ad, "skip");
      break;
    case CW_QUESTION_NO_SPACE:
    default:
      adw_alert_dialog_set_heading (ad, "Not Enough Space");
      adw_alert_dialog_set_body (ad, q->message != NULL ? q->message : "");
      adw_alert_dialog_add_response (ad, "cancel", "_Cancel");
      adw_alert_dialog_add_response (ad, "continue", move ? "_Move Anyway" : "_Copy Anyway");
      adw_alert_dialog_set_response_appearance (ad, "continue", ADW_RESPONSE_DESTRUCTIVE);
      adw_alert_dialog_set_close_response (ad, "cancel");
      break;
    }
  g_signal_connect_data (dialog, "response", G_CALLBACK (on_response), a, ask_free, 0);
  g_signal_connect_object (job, "finished", G_CALLBACK (on_job_finished), dialog, 0); /* gone with the dialog */
  adw_dialog_present (dialog, NULL); /* its own window: the copy window is too small for it */
}

void
cw_failures_present (CwJob *job)
{
  GPtrArray *fails = cw_job_get_failures (job);
  gboolean move = cw_job_get_op (job) == CW_OP_MOVE;
  AdwDialog *dialog = adw_alert_dialog_new (move ? "Some Items Could Not Be Moved" : "Some Items Could Not Be Copied",
                                            NULL);
  GtkWidget *list = gtk_list_box_new ();
  gtk_widget_add_css_class (list, "boxed-list");
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
  for (guint i = 0; i < fails->len; i++)
    {
      CwFailure *f = fails->pdata[i];
      GtkWidget *row = adw_action_row_new ();
      g_autofree char *base = g_path_get_basename (f->path);
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), base);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), f->message);
      gtk_widget_set_tooltip_text (row, f->path);
      gtk_list_box_append (GTK_LIST_BOX (list), row);
    }
  GtkWidget *sw = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (sw), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (sw), 320);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (sw), list);
  adw_alert_dialog_set_extra_child (ADW_ALERT_DIALOG (dialog), sw);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "close", "_Close");
  adw_dialog_present (dialog, NULL);
}

typedef struct
{
  void   (*done) (gboolean stop, gpointer data);
  gpointer data;
} StopAll;

static void
on_stop_response (AdwAlertDialog *dialog,
                  const char     *response,
                  gpointer        data)
{
  (void) dialog;
  StopAll *s = data;
  s->done (g_strcmp0 (response, "stop") == 0, s->data);
}

void
cw_stop_all_present (GtkWindow *parent,
                     void      (*done) (gboolean stop, gpointer data),
                     gpointer   data)
{
  (void) parent;
  AdwDialog *dialog = adw_alert_dialog_new ("Stop All Transfers?",
                                            "Items that were not finished stay where they were; nothing half "
                                            "copied is left behind.");
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "keep", "_Keep Going");
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "stop", "_Stop All");
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "stop", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "keep");
  StopAll *s = g_new0 (StopAll, 1); /* freed with the dialog */
  s->done = done;
  s->data = data;
  g_signal_connect_data (dialog, "response", G_CALLBACK (on_stop_response), s, closure_free, 0);
  adw_dialog_present (dialog, NULL);
}
