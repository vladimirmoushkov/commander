#include "custom-commands.h"
#include "config.h"
#include "dialogs.h"

#define KEY "custom-commands"
#define OUTPUT_LIMIT (64 * 1024)

/* Ordered (stable ID, display name, command line) tuples. */
static GVariant *fallback;

static GVariant *
load_commands (void)
{
  GSettings *settings = commander_config_settings_for (KEY);
  if (settings)
    return g_settings_get_value (settings, KEY);
  if (!fallback)
    fallback = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("(sss)"), NULL, 0));
  return g_variant_ref (fallback);
}

GStrv
custom_commands_ids (void)
{
  g_autoptr (GVariant) commands = load_commands ();
  g_autoptr (GStrvBuilder) ids = g_strv_builder_new ();
  GVariantIter iter;
  const char *id, *label, *line;
  g_variant_iter_init (&iter, commands);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &id, &label, &line))
    if (*id && *label && *line)
      g_strv_builder_add (ids, id);
  return g_strv_builder_end (ids);
}

/* Both outputs borrow strings from commands. */
static gboolean
lookup (GVariant *commands, const char *id, const char **label, const char **line)
{
  GVariantIter iter;
  const char *key;
  g_variant_iter_init (&iter, commands);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &key, label, line))
    if (g_strcmp0 (key, id) == 0)
      return TRUE;
  return FALSE;
}

char *
custom_commands_label (const char *id)
{
  g_autoptr (GVariant) commands = load_commands ();
  const char *label, *line;
  return lookup (commands, id, &label, &line) ? g_strdup (label) : NULL;
}

/* Parse first, substitute paths afterwards. Never evaluate an interpolated
 * string or use a selected filename as the executable. */
static GStrv
parse_line (const char *line, GError **error)
{
  g_auto (GStrv) args = NULL;
  if (!g_shell_parse_argv (line, NULL, &args, error))
    return NULL;

  if (!*args[0] || (!g_path_is_absolute (args[0]) && strchr (args[0], '/')))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "Use a program name or an absolute path.");
      return NULL;
    }

  static const char *tokens[] = { "{file}", "{files}", "{dir}", "{other}" };
  for (guint i = 0; args[i]; i++)
    for (guint j = 0; j < G_N_ELEMENTS (tokens); j++)
      if (strstr (args[i], tokens[j]) && (!i || !g_str_equal (args[i], tokens[j])))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                       "Use %s as a separate argument after the program name.", tokens[j]);
          return NULL;
        }
  return g_steal_pointer (&args);
}

static char *
local_path (GFile *file)
{
  return file && g_file_is_native (file) ? g_file_get_path (file) : NULL;
}

static GStrv
expand_args (GStrv args, FilePanel *active, FilePanel *other, const char *cwd,
             GError **error)
{
  g_autoptr (GStrvBuilder) result = g_strv_builder_new ();
  g_autolist (GFile) files = NULL;
  for (guint i = 0; args[i]; i++)
    {
      if (g_str_equal (args[i], "{dir}"))
        g_strv_builder_add (result, cwd);
      else if (g_str_equal (args[i], "{other}"))
        {
          g_autofree char *path = local_path (file_panel_get_location (other));
          if (!path)
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                   "Open a local folder in the other panel first.");
              return NULL;
            }
          g_strv_builder_add (result, path);
        }
      else if (g_str_equal (args[i], "{file}") || g_str_equal (args[i], "{files}"))
        {
          if (!files)
            files = file_panel_get_selected_files (active);
          if (!files)
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                   "Select at least one file or folder first.");
              return NULL;
            }
          for (GList *l = files; l; l = l->next)
            {
              g_autofree char *path = local_path (l->data);
              if (!path)
                {
                  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                       "Select local files or folders only.");
                  return NULL;
                }
              g_strv_builder_add (result, path);
              if (g_str_equal (args[i], "{file}"))
                break;
            }
        }
      else
        g_strv_builder_add (result, args[i]);
    }
  return g_strv_builder_end (result);
}

typedef struct
{
  GWeakRef window;
  char *label;
  char *cwd;
  GStrv argv;
  GSubprocess *process;
  GString *output;
  char buffer[8192];
} Run;

static void
run_free (gpointer data)
{
  Run *run = data;
  g_weak_ref_clear (&run->window);
  g_free (run->label);
  g_free (run->cwd);
  g_strfreev (run->argv);
  g_clear_object (&run->process);
  g_string_free (run->output, TRUE);
  g_free (run);
}

static void
spawn_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  (void) source;
  (void) cancellable;
  Run *run = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GSubprocessLauncher) launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
  g_subprocess_launcher_set_cwd (launcher, run->cwd);
  run->process = g_subprocess_launcher_spawnv (launcher, (const char * const *) run->argv,
                                               &error);
  if (!run->process)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE);
}

static void
finished (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Run *run = g_task_get_task_data (task);
  g_autoptr (GtkWindow) window = g_weak_ref_get (&run->window);
  g_autoptr (GError) error = NULL;
  gboolean success = g_subprocess_wait_check_finish (G_SUBPROCESS (source), result, &error);
  if (!window)
    return;
  if (!run->output->len)
    {
      if (success)
        dialogs_toast (GTK_WIDGET (window), "Command finished");
      else
        dialogs_show_message (window, run->label, error->message);
      return;
    }

  gboolean truncated = run->output->len > OUTPUT_LIMIT;
  g_autofree char *text = g_utf8_make_valid (run->output->str,
                                             MIN (run->output->len, OUTPUT_LIMIT));
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (run->label,
                                        success ? NULL : error->message));
#if ADW_CHECK_VERSION(1, 6, 0)
  adw_alert_dialog_set_prefer_wide_layout (dialog, TRUE);
#endif
  GtkWidget *view = gtk_text_view_new ();
  gtk_text_view_set_editable (GTK_TEXT_VIEW (view), FALSE);
  gtk_text_view_set_monospace (GTK_TEXT_VIEW (view), TRUE);
  gtk_text_view_set_left_margin (GTK_TEXT_VIEW (view), 10);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (view), 10);
  gtk_text_view_set_top_margin (GTK_TEXT_VIEW (view), 8);
  gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (view), 8);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));
  gtk_text_buffer_set_text (buffer, text, -1);
  if (truncated)
    gtk_text_buffer_insert_at_cursor (buffer, "\n… Output limited to 64 KiB", -1);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), view);
  gtk_scrolled_window_set_min_content_width (GTK_SCROLLED_WINDOW (scroll),
    CLAMP (gtk_widget_get_width (GTK_WIDGET (window)) - 128, 180, 510));
  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (scroll), 200);
  adw_alert_dialog_set_extra_child (dialog, scroll);
  adw_alert_dialog_add_response (dialog, "close", "_Close");
  adw_alert_dialog_set_close_response (dialog, "close");
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (window));
}

static void
read_output (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  Run *run = g_task_get_task_data (task);
  GInputStream *stream = G_INPUT_STREAM (source);
  if (result)
    {
      g_autoptr (GError) error = NULL;
      gssize n = g_input_stream_read_finish (stream, result, &error);
      if (n <= 0)
        {
          if (error)
            g_string_append (run->output, error->message);
          g_subprocess_wait_check_async (run->process, NULL, finished, task);
          return;
        }
      /* Drain the pipe even when display output has reached the cap. */
      g_string_append_len (run->output, run->buffer,
                           MIN ((gsize) n, OUTPUT_LIMIT + 1 - run->output->len));
    }
  g_input_stream_read_async (stream, run->buffer, sizeof run->buffer, G_PRIORITY_DEFAULT,
                             NULL, read_output, task);
}

static void
spawned (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source;
  (void) data;
  Run *run = g_task_get_task_data (G_TASK (result));
  g_autoptr (GtkWindow) window = g_weak_ref_get (&run->window);
  g_autoptr (GError) error = NULL;
  if (!g_task_propagate_boolean (G_TASK (result), &error))
    {
      if (window)
        dialogs_show_message (window, "Could not start command", error->message);
      return;
    }
  if (window)
    dialogs_toast (GTK_WIDGET (window), "Command started");
  read_output (G_OBJECT (g_subprocess_get_stdout_pipe (run->process)), NULL,
               g_object_ref (result));
}

void
custom_commands_run (GtkWindow *window, FilePanel *active, FilePanel *other, const char *id)
{
  g_autoptr (GVariant) commands = load_commands ();
  const char *label, *line;
  if (!lookup (commands, id, &label, &line))
    {
      dialogs_show_message (window, "Command unavailable", "Check your saved commands in Settings.");
      return;
    }

  g_autofree char *cwd = local_path (file_panel_get_location (active));
  if (!cwd)
    {
      dialogs_show_message (window, "Cannot run command", "Open a local folder first.");
      return;
    }
  g_autoptr (GError) error = NULL;
  g_auto (GStrv) args = parse_line (line, &error);
  GStrv argv = args ? expand_args (args, active, other, cwd, &error) : NULL;
  if (!argv)
    {
      dialogs_show_message (window, "Cannot run command", error->message);
      return;
    }

  Run *run = g_new0 (Run, 1);
  run->label = g_strdup (label);
  run->cwd = g_steal_pointer (&cwd);
  run->argv = argv;
  run->output = g_string_new (NULL);
  g_weak_ref_init (&run->window, window);
  g_autoptr (GTask) task = g_task_new (NULL, NULL, spawned, NULL);
  g_task_set_task_data (task, run, run_free);
  g_task_run_in_thread (task, spawn_worker);
}

/* Settings editor. Keep the list alive across nested delete confirmation. */
typedef struct
{
  GtkListBox *list;
  char *id;
  GtkEditable *name;
  GtkEditable *line;
  GtkLabel *warning;
  AdwAlertDialog *dialog;
} Editor;

static void populate (GtkListBox *list);

static void
editor_free (gpointer data)
{
  Editor *editor = data;
  g_object_unref (editor->list);
  g_free (editor->id);
  g_free (editor);
}

static void
validate (GtkEditable *field, Editor *editor)
{
  (void) field;
  g_autofree char *name = g_strstrip (g_strdup (gtk_editable_get_text (editor->name)));
  g_autofree char *line = g_strstrip (g_strdup (gtk_editable_get_text (editor->line)));
  g_autoptr (GError) error = NULL;
  if (*line)
    g_strfreev (parse_line (line, &error));

  g_autoptr (GVariant) saved = load_commands ();
  GVariantIter iter;
  const char *id, *label, *command;
  g_variant_iter_init (&iter, saved);
  while (!error && g_variant_iter_next (&iter, "(&s&s&s)", &id, &label, &command))
    if (g_strcmp0 (editor->id, id) && g_str_equal (name, label))
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                           "A command already has that name.");
  gtk_label_set_text (editor->warning, error ? error->message : "");
  gtk_widget_set_visible (GTK_WIDGET (editor->warning), error != NULL);
  adw_alert_dialog_set_response_enabled (editor->dialog, "save", *name && *line && !error);
}

static void
update (Editor *editor, gboolean remove)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (editor->list));
  if (!root)
    return;

  g_autofree char *name = g_strstrip (g_strdup (gtk_editable_get_text (editor->name)));
  g_autofree char *line = g_strstrip (g_strdup (gtk_editable_get_text (editor->line)));
  g_autoptr (GVariant) saved = load_commands ();
  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(sss)"));
  GVariantIter iter;
  const char *id, *label, *command;
  g_variant_iter_init (&iter, saved);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &id, &label, &command))
    {
      if (g_strcmp0 (editor->id, id))
        g_variant_builder_add (&builder, "(sss)", id, label, command);
      else if (!remove)
        g_variant_builder_add (&builder, "(sss)", id, name, line);
    }
  if (!editor->id)
    {
      g_autofree char *new_id = g_uuid_string_random ();
      g_variant_builder_add (&builder, "(sss)", new_id, name, line);
    }
  g_autoptr (GVariant) value = g_variant_ref_sink (g_variant_builder_end (&builder));
  GSettings *settings = commander_config_settings_for (KEY);
  if (!settings)
    {
      g_clear_pointer (&fallback, g_variant_unref);
      fallback = g_variant_ref (value);
    }
  else if (!g_settings_set_value (settings, KEY, value))
    {
      dialogs_show_message (GTK_WINDOW (root), "Could not save commands",
                            "Check that your settings are writable.");
      return;
    }
  populate (editor->list);
}

static void
confirm_delete (gboolean confirmed, gpointer data)
{
  g_autoptr (AdwDialog) dialog = data;
  if (confirmed)
    update (g_object_get_data (G_OBJECT (dialog), "editor"), TRUE);
}

static void
respond (AdwAlertDialog *dialog, const char *response, Editor *editor)
{
  if (g_str_equal (response, "save"))
    update (editor, FALSE);
  else if (g_str_equal (response, "delete"))
    {
      GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (editor->list));
      dialogs_confirm (GTK_WINDOW (root), "Delete this custom command?",
                       "You’ll need to add it again to run it from Commander.",
                       TRUE, "_Delete", confirm_delete, g_object_ref (dialog));
    }
}

static GtkEditable *
entry (AdwPreferencesGroup *group, const char *title, const char *text)
{
  GtkWidget *row = adw_entry_row_new ();
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_entry_row_set_activates_default (ADW_ENTRY_ROW (row), TRUE);
  gtk_editable_set_text (GTK_EDITABLE (row), text);
  adw_preferences_group_add (group, row);
  return GTK_EDITABLE (row);
}

static void
edit (GtkWidget *sender, GtkListBox *list)
{
  const char *id = g_object_get_data (G_OBJECT (sender), "command-id");
  const char *label = "", *line = "";
  g_autoptr (GVariant) saved = load_commands ();
  if (id && !lookup (saved, id, &label, &line))
    {
      populate (list);
      return;
    }

  Editor *editor = g_new0 (Editor, 1);
  editor->list = g_object_ref (list);
  editor->id = g_strdup (id);
  editor->dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (
    id ? "Edit command" : "New command",
    "Runs in the active local folder without a shell. Only add programs you trust."));
  AdwAlertDialog *dialog = editor->dialog;
  g_object_set_data_full (G_OBJECT (dialog), "editor", editor, editor_free);
#if ADW_CHECK_VERSION(1, 6, 0)
  adw_alert_dialog_set_prefer_wide_layout (dialog, TRUE);
#endif
  if (id)
    {
      adw_alert_dialog_add_response (dialog, "delete", "_Delete…");
      adw_alert_dialog_set_response_appearance (dialog, "delete", ADW_RESPONSE_DESTRUCTIVE);
    }
  adw_alert_dialog_add_responses (dialog, "cancel", "_Cancel", "save", "_Save", NULL);
  adw_alert_dialog_set_response_appearance (dialog, "save", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response (dialog, "save");
  adw_alert_dialog_set_close_response (dialog, "cancel");

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  editor->name = entry (group, "Name", label);
  editor->line = entry (group, "Program and arguments", line);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (group));
  editor->warning = GTK_LABEL (gtk_label_new (NULL));
  gtk_label_set_wrap (editor->warning, TRUE);
  gtk_label_set_wrap_mode (editor->warning, PANGO_WRAP_WORD_CHAR);
  gtk_widget_add_css_class (GTK_WIDGET (editor->warning), "error");
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (editor->warning));

  GtkWidget *hint = gtk_label_new (NULL);
  gtk_label_set_markup (GTK_LABEL (hint),
                        "Example    <tt>wc -l {files}</tt>\n\n"
                        "Use each placeholder as a separate argument.\n"
                        "<tt>{file}   </tt>First selected item\n"
                        "<tt>{files}  </tt>All selected items\n"
                        "<tt>{dir}    </tt>Active folder\n"
                        "<tt>{other}  </tt>Other panel’s folder");
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_label_set_xalign (GTK_LABEL (hint), 0);
  gtk_widget_add_css_class (hint, "dim-label");
  gtk_box_append (GTK_BOX (box), hint);
  adw_alert_dialog_set_extra_child (dialog, box);
  g_signal_connect (dialog, "response", G_CALLBACK (respond), editor);
  g_signal_connect (editor->name, "changed", G_CALLBACK (validate), editor);
  g_signal_connect (editor->line, "changed", G_CALLBACK (validate), editor);
  validate (NULL, editor);
  adw_dialog_set_focus (ADW_DIALOG (dialog), GTK_WIDGET (editor->name));
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (list));
}

static void
populate (GtkListBox *list)
{
  /* Keep the first-command example when clearing the saved rows. */
  GtkListBoxRow *old;
  while ((old = gtk_list_box_get_row_at_index (list, 0)))
    gtk_list_box_remove (list, GTK_WIDGET (old));
  g_autoptr (GVariant) saved = load_commands ();
  GVariantIter iter;
  const char *id, *label, *line;
  g_variant_iter_init (&iter, saved);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &id, &label, &line))
    {
      AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), label);
      adw_action_row_set_title_lines (row, 1);
      adw_action_row_set_subtitle (row, line);
      adw_action_row_set_subtitle_lines (row, 1);
      adw_action_row_add_suffix (row, gtk_image_new_from_icon_name ("document-edit-symbolic"));
      g_object_set_data_full (G_OBJECT (row), "command-id", g_strdup (id), g_free);
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      g_signal_connect (row, "activated", G_CALLBACK (edit), list);
      gtk_list_box_append (list, GTK_WIDGET (row));
    }
}

GtkWidget *
custom_commands_settings (void)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, "Custom commands");
  adw_preferences_group_set_description (group,
    "Run saved programs on your selection from the command palette.");
  GtkWidget *add = gtk_button_new_with_label ("Add…");
  gtk_widget_set_valign (add, GTK_ALIGN_CENTER);
  adw_preferences_group_set_header_suffix (group, add);
  GtkWidget *list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (list, "boxed-list");
  GtkWidget *empty = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_top (empty, 32);
  gtk_widget_set_margin_bottom (empty, 32);
  gtk_widget_set_margin_start (empty, 16);
  gtk_widget_set_margin_end (empty, 16);
  GtkWidget *icon = gtk_image_new_from_icon_name ("utilities-terminal-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (icon), 40);
  gtk_widget_add_css_class (icon, "dim-label");
  gtk_box_append (GTK_BOX (empty), icon);
  GtkWidget *title = gtk_label_new ("Add your first command");
  gtk_widget_add_css_class (title, "title-3");
  gtk_box_append (GTK_BOX (empty), title);
  GtkWidget *example = gtk_label_new (NULL);
  gtk_label_set_markup (GTK_LABEL (example),
                        "Choose <b>Add…</b> and name it <b>Count lines</b>.\n"
                        "Enter <tt>wc -l {files}</tt> to count lines in the selected files.");
  gtk_label_set_wrap (GTK_LABEL (example), TRUE);
  gtk_label_set_justify (GTK_LABEL (example), GTK_JUSTIFY_CENTER);
  gtk_box_append (GTK_BOX (empty), example);
  gtk_list_box_set_placeholder (GTK_LIST_BOX (list), empty);
  adw_preferences_group_add (group, list);
  g_signal_connect (add, "clicked", G_CALLBACK (edit), list);
  populate (GTK_LIST_BOX (list));
  return GTK_WIDGET (group);
}
