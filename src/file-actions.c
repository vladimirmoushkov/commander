#include "file-actions.h"
#include "archive-engine.h"
#include "bookmarks.h"
#include "dialogs.h"
#include "operation-history.h"
#include "operations.h"
#include "window.h"

static guint active_jobs;

guint
file_actions_active_jobs (void)
{
  return active_jobs;
}

static GtkWindow *
panel_window (FilePanel *panel)
{
  return GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (panel)));
}

/* Keep clipboard text useful for shell commands and avoid copying credentials
 * embedded in remote URIs. One line per item, with no trailing newline. */
static char *
path_text (GFile *file)
{
  const char *path = g_file_peek_path (file);
  if (path)
    return g_filename_display_name (path);
  g_autofree char *raw = g_file_get_uri (file);
  g_autoptr(GUri) uri = g_uri_parse (raw, G_URI_FLAGS_ENCODED | G_URI_FLAGS_HAS_PASSWORD, NULL);
  return uri ? g_uri_to_string_partial (uri, G_URI_HIDE_PASSWORD |
                                             G_URI_HIDE_QUERY | G_URI_HIDE_FRAGMENT) : NULL;
}

static void
copy_text (FilePanel *panel, GList *files, gboolean paths)
{
  g_autoptr(GString) text = g_string_new (NULL);
  for (GList *p = files; p; p = p->next)
    {
      g_autofree char *base = g_file_get_basename (p->data);
      g_autofree char *value = paths ? path_text (p->data) :
                               base ? g_filename_display_name (base) : NULL;
      if (!value)
        {
          file_panel_show_message (panel, "Cannot copy this location");
          return;
        }
      if (p != files)
        g_string_append_c (text, '\n');
      g_string_append (text, value);
    }
  gdk_clipboard_set_text (gtk_widget_get_clipboard (GTK_WIDGET (panel)), text->str);
  dialogs_toast (GTK_WIDGET (panel_window (panel)), paths ? "Path copied" : "Name copied");
  if (g_getenv ("COMMANDER_TEST_LOG") && g_getenv ("COMMANDER_TEST_KEY"))
    g_print ("TEST-COPY-TEXT: %s\n", text->str);
}

static void
open_finished (GObject *object, GAsyncResult *result, gpointer data)
{
  g_autoptr(FilePanel) panel = data;
  g_autoptr(GError) error = NULL;
  if (!gtk_file_launcher_launch_finish (GTK_FILE_LAUNCHER (object), result, &error) &&
      panel_window (panel) &&
      !g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) &&
      !g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED))
    dialogs_show_message (panel_window (panel), "Cannot open file", error->message);
}

static void
free_files (gpointer files)
{
  g_list_free_full (files, g_object_unref);
}

#define INFO_FIELDS "standard::type,standard::size,standard::symlink-target,standard::content-type," \
                    "time::modified,unix::mode,owner::user,owner::group"

static void
append_info (GString *text, GFile *file, GFileInfo *info)
{
  g_autofree char *path = path_text (file);
  g_string_append (text, path ? path : "Unknown location");
  const char *type = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
  if (type)
    {
      g_autofree char *description = g_content_type_get_description (type);
      g_string_append_printf (text, "\n%s", description);
    }
  const char *target = g_file_info_get_attribute_byte_string (info, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET);
  if (target)
    {
      g_autofree char *name = g_filename_display_name (target);
      g_string_append_printf (text, "\nLink to %s", name);
    }
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
    {
      g_autoptr(GDateTime) time = g_file_info_get_modification_date_time (info);
      g_autofree char *date = time ? g_date_time_format (time, "%x %X") : NULL;
      if (date)
        g_string_append_printf (text, "\nModified %s", date);
    }
  const char *user = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_OWNER_USER);
  const char *group = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_OWNER_GROUP);
  if (user)
    g_string_append_printf (text, "\nOwner %s", user);
  if (group)
    g_string_append_printf (text, "\nGroup %s", group);
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_UNIX_MODE))
    g_string_append_printf (text, "\nPermissions %04o",
      g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777);
  g_string_append (text, "\n\n");
}

static void
properties_worker (GTask *task, gpointer source, gpointer task_data, GCancellable *cancel)
{
  (void) source;
  GList *files = task_data;
  g_autoptr(GString) text = g_string_new (NULL);
  guint64 total = 0, directories = 0, items = 0;
  for (GList *p = files; p; p = p->next)
    {
      g_autoptr(GError) error = NULL;
      g_autoptr(GFileInfo) info = g_file_query_info (
        p->data, INFO_FIELDS, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, &error);
      if (!info)
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      if (!files->next)
        append_info (text, p->data, info);
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        {
          guint64 bytes, dirs, count;
          if (!g_file_measure_disk_usage (p->data, G_FILE_MEASURE_APPARENT_SIZE |
                                          G_FILE_MEASURE_REPORT_ANY_ERROR, cancel,
                                          NULL, NULL, &bytes, &dirs, &count, &error))
            {
              g_string_append_printf (text, "Size unavailable\n%s", error->message);
              g_task_return_pointer (task, g_string_free (g_steal_pointer (&text), FALSE), g_free);
              return;
            }
          directories += dirs;
          items += count;
          total += bytes;
        }
      else
        {
          if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
            {
              g_string_append (text, "Size unavailable");
              g_task_return_pointer (task, g_string_free (g_steal_pointer (&text), FALSE), g_free);
              return;
            }
          items++;
          total += g_file_info_get_size (info);
        }
    }

  g_autofree char *size = g_format_size_full (total, G_FORMAT_SIZE_LONG_FORMAT);
  if (directories || files->next)
    g_string_append_printf (text, "%" G_GUINT64_FORMAT " %s · %" G_GUINT64_FORMAT " %s\n",
                             items, items == 1 ? "file" : "files",
                             directories, directories == 1 ? "folder" : "folders");
  g_string_append (text, size);
  g_task_return_pointer (task, g_string_free (g_steal_pointer (&text), FALSE), g_free);
}

static void
properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) data;
  g_autoptr(GError) error = NULL;
  g_autofree char *text = g_task_propagate_pointer (G_TASK (result), &error);
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  gtk_label_set_text (GTK_LABEL (source), error ? error->message : text);
  if (g_getenv ("COMMANDER_TEST_LOG"))
    g_print ("TEST-PROPERTIES: %s\n", error ? error->message : text);
}

/* Takes ownership of files. The label is kept alive only until the task
 * finishes. Closing the dialog cancels even a long directory walk. */
static void
show_properties (FilePanel *panel, GList *files)
{
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Properties");
  adw_dialog_set_content_width (dialog, 440);
  adw_dialog_set_content_height (dialog, 340);
  GtkWidget *body = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (body), adw_header_bar_new ());
  GtkWidget *scroll = gtk_scrolled_window_new ();
  GtkWidget *details = gtk_label_new ("Calculating size…");
  gtk_label_set_xalign (GTK_LABEL (details), 0);
  gtk_label_set_yalign (GTK_LABEL (details), 0);
  gtk_label_set_selectable (GTK_LABEL (details), TRUE);
  gtk_label_set_wrap (GTK_LABEL (details), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (details), PANGO_WRAP_WORD_CHAR);
  gtk_widget_set_margin_top (details, 16);
  gtk_widget_set_margin_bottom (details, 16);
  gtk_widget_set_margin_start (details, 22);
  gtk_widget_set_margin_end (details, 22);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), details);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (body), scroll);
  adw_dialog_set_child (dialog, body);
  g_signal_connect_object (dialog, "closed", G_CALLBACK (g_cancellable_cancel), cancel, G_CONNECT_SWAPPED);
  adw_dialog_present (dialog, GTK_WIDGET (panel_window (panel)));
  g_autoptr(GTask) task = g_task_new (details, cancel, properties_ready, NULL);
  g_task_set_task_data (task, files, free_files);
  g_task_run_in_thread (task, properties_worker);
}

typedef enum { NEW_FILE, LINK, ZIP, SELECT, DESELECT } PromptKind;
typedef struct
{
  PromptKind kind;
  FilePanel *panel;
  GFile *directory;
  GList *files;
  GFile *target;
  AdwDialog *progress;
  HistoryEntry *history;
} Prompt;

static void
prompt_free (Prompt *prompt)
{
  g_object_unref (prompt->panel);
  g_object_unref (prompt->directory);
  free_files (prompt->files);
  g_clear_object (&prompt->target);
  g_clear_object (&prompt->progress);
  g_free (prompt);
}

/* Mutate just the matching bits in one change, preserving other selections. */
static void
apply_pattern (FilePanel *panel, const char *text, gboolean select)
{
  g_autofree char *folded = g_utf8_casefold (text, -1);
  g_autoptr(GPatternSpec) pattern = g_pattern_spec_new (folded);
  GtkSelectionModel *model = file_panel_get_selection (panel);
  g_autoptr(GtkBitset) matches = gtk_bitset_new_empty ();
  guint n = g_list_model_get_n_items (G_LIST_MODEL (model));
  for (guint i = 0; i < n; i++)
    {
      DirEntry *entry = directory_model_get_entry_at (file_panel_get_model (panel), i);
      if (!entry || dir_entry_is_parent (entry))
        continue;
      g_autofree char *name = g_utf8_casefold (dir_entry_get_display_name (entry), -1);
      if (g_pattern_spec_match_string (pattern, name))
        gtk_bitset_add (matches, i);
    }
  if (gtk_bitset_is_empty (matches))
    file_panel_show_message (panel, "No matching names");
  else
    {
      g_autoptr(GtkBitset) empty = gtk_bitset_new_empty ();
      gtk_selection_model_set_selection (model, select ? matches : empty, matches);
    }
}

static void
create_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  (void) source;
  Prompt *prompt = data;
  g_autoptr(GError) error = NULL;
  gboolean created;
  if (prompt->kind == ZIP)
    created = archive_create_zip (prompt->target, prompt->files, cancel, &error);
  else if (prompt->kind == LINK)
    created = g_file_make_symbolic_link (prompt->target, g_file_peek_path (prompt->files->data),
                                         cancel, &error);
  else
    {
      /* Exclusive create. Never overwrite, even if a file appeared
       * between the name prompt and the worker starting. */
      g_autoptr(GFileOutputStream) out = g_file_create (prompt->target, G_FILE_CREATE_NONE, cancel, &error);
      created = out && g_output_stream_close (G_OUTPUT_STREAM (out), NULL, &error);
    }
  if (!created)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    {
      /* Undo uses the same snapshot and Trash semantics as a new copy. */
      history_record_transfer (&prompt->history, NULL, prompt->target, FALSE, FALSE);
      g_task_return_boolean (task, TRUE);
    }
}

static void
created (GObject *object, GAsyncResult *result, gpointer data)
{
  (void) object;
  Prompt *prompt = data;
  active_jobs--;
  g_autoptr(GError) error = NULL;
  gboolean ok = g_task_propagate_boolean (G_TASK (result), &error);
  gboolean cancelled = g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  if (prompt->progress && gtk_widget_get_root (GTK_WIDGET (prompt->progress)))
    adw_dialog_force_close (prompt->progress);
  FilePanel *panel = prompt->panel;
  GtkWindow *window = panel_window (panel);
  const char *title = prompt->kind == ZIP ? "Compress" :
                      prompt->kind == LINK ? "Create symbolic link" : "New file";
  history_finish (window, prompt->history, title, prompt->directory,
                  ok ? NULL : cancelled ? "Cancelled" : "Failed");
  if (window && ok)
    {
      GFile *location = file_panel_get_location (panel);
      if (location && g_file_equal (location, prompt->directory))
        {
          if (file_panel_filter_active (panel))
            directory_model_reload (file_panel_get_model (panel));
          else
            file_panel_reveal (panel, prompt->target);
        }
      dialogs_toast (GTK_WIDGET (window), prompt->kind == ZIP ? "ZIP archive created" :
                     prompt->kind == LINK ? "Symbolic link created" : "File created");
    }
  else if (window && !cancelled)
    dialogs_show_message (window, prompt->kind == ZIP ? "Cannot create archive" :
                          prompt->kind == LINK ? "Cannot create symbolic link" : "Cannot create file",
                          error->message);
  prompt_free (prompt);
}

static void
on_answer (const char *text, gpointer data)
{
  Prompt *prompt = data;
  GtkWindow *window = panel_window (prompt->panel);
  gboolean pattern = prompt->kind == SELECT || prompt->kind == DESELECT;
  if (window && text && *text)
    {
      if (pattern)
        apply_pattern (prompt->panel, text, prompt->kind == SELECT);
      else if (history_busy ())
        dialogs_toast (GTK_WIDGET (window), "Wait for undo to finish.");
      else if (strchr (text, '/') || g_str_equal (text, ".") || g_str_equal (text, ".."))
        dialogs_show_message (window, "Invalid name", "Enter a single name in this folder.");
      else
        {
          g_autofree char *name = prompt->kind == ZIP &&
            (strlen (text) < 4 || g_ascii_strcasecmp (text + strlen (text) - 4, ".zip")) ?
            g_strconcat (text, ".zip", NULL) : g_strdup (text);
          prompt->target = g_file_get_child (prompt->directory, name);
          g_autoptr(GCancellable) cancel = g_cancellable_new ();
          if (prompt->kind == ZIP)
            {
              AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new ("Creating ZIP archive…", NULL));
              adw_alert_dialog_add_response (dialog, "cancel", "Cancel");
              adw_alert_dialog_set_close_response (dialog, "cancel");
              g_signal_connect_object (dialog, "response", G_CALLBACK (g_cancellable_cancel),
                                       cancel, G_CONNECT_SWAPPED);
              prompt->progress = g_object_ref_sink (ADW_DIALOG (dialog));
              adw_dialog_present (prompt->progress, GTK_WIDGET (window));
            }
          active_jobs++;
          g_autoptr(GTask) task = g_task_new (NULL, cancel, created, prompt);
          g_task_set_check_cancellable (task, FALSE);
          g_task_set_task_data (task, prompt, NULL);
          g_task_run_in_thread (task, create_worker);
          return;
        }
    }
  prompt_free (prompt);
}

/* Capture both location and selected files when the command is invoked. */
static void
prompt_action (FilePanel *panel, PromptKind kind, GList *files)
{
  Prompt *prompt = g_new0 (Prompt, 1);
  prompt->kind = kind;
  prompt->panel = g_object_ref (panel);
  prompt->directory = g_object_ref (file_panel_get_location (panel));
  prompt->files = files;
  const char *heading = "New file";
  const char *verb = "Create";
  g_autofree char *initial = NULL;
  if (kind == LINK || kind == ZIP)
    {
      g_autofree char *base = g_file_get_basename (files->data);
      g_autofree char *name = g_filename_display_name (base);
      if (kind == LINK)
        {
          heading = "Create symbolic link";
          initial = g_strconcat ("Link to ", name, NULL);
        }
      else
        {
          heading = "Compress to ZIP";
          verb = "Compress";
          initial = g_strconcat (files->next ? "Archive" : name, ".zip", NULL);
        }
    }
  else if (kind == SELECT || kind == DESELECT)
    {
      heading = kind == SELECT ? "Select by pattern (e.g. *.txt)" : "Deselect by pattern (e.g. *.txt)";
      verb = kind == SELECT ? "Select" : "Deselect";
    }
  dialogs_prompt_action (panel_window (panel), heading, initial, verb, on_answer, prompt);
}

void
file_actions_activate (FilePanel *panel, FilePanel *other, const char *name)
{
  GFile *directory = file_panel_get_location (panel);
  if (!directory)
    return;
  if (g_str_equal (name, "select-pattern") || g_str_equal (name, "deselect-pattern"))
    {
      prompt_action (panel, g_str_equal (name, "select-pattern") ? SELECT : DESELECT, NULL);
      return;
    }
  if (g_file_has_uri_scheme (directory, "trash") &&
      (g_str_equal (name, "new-file") || g_str_equal (name, "duplicate") ||
       g_str_equal (name, "symlink") || g_str_equal (name, "compress")))
    {
      file_panel_show_message (panel, "Choose a folder outside Trash");
      return;
    }
  if (g_str_equal (name, "new-file"))
    {
      prompt_action (panel, NEW_FILE, NULL);
      return;
    }
  if (g_str_equal (name, "duplicate"))
    {
      operations_duplicate_selected (panel);
      return;
    }
  g_autolist(GFile) files = file_panel_get_selected_files (panel);
  if (g_str_equal (name, "properties") || g_str_equal (name, "folder-size"))
    {
      if (!files)
        files = g_list_prepend (NULL, g_object_ref (directory));
      show_properties (panel, g_steal_pointer (&files));
      return;
    }
  if (!files)
    {
      file_panel_show_message (panel, "Select a file or folder first");
      return;
    }
  GFile *file = files->data;
  if (g_str_equal (name, "copy-path") || g_str_equal (name, "copy-name"))
    copy_text (panel, files, g_str_equal (name, "copy-path"));
  else if ((g_str_equal (name, "symlink") || g_str_equal (name, "compress") ||
            g_str_equal (name, "folder-terminal")) && !g_file_is_native (directory))
    file_panel_show_message (panel, "Choose a local folder for this action");
  else if (g_str_equal (name, "compress"))
    prompt_action (panel, ZIP, g_steal_pointer (&files));
  else if (files->next)
    file_panel_show_message (panel, "Select exactly one item");
  else if (g_str_equal (name, "symlink"))
    prompt_action (panel, LINK, g_steal_pointer (&files));
  else if (g_str_equal (name, "open-with"))
    {
      g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new (file);
      gtk_file_launcher_set_always_ask (launcher, TRUE);
      gtk_file_launcher_launch (launcher, panel_window (panel), NULL, open_finished, g_object_ref (panel));
    }
  else
    {
      DirEntry *entry = file_panel_get_first_selected_entry (panel);
      if (!entry || g_file_info_get_file_type (dir_entry_get_info (entry)) != G_FILE_TYPE_DIRECTORY)
        file_panel_show_message (panel, "Select a folder first");
      else if (g_str_equal (name, "open-in-tab"))
        file_panel_new_tab (panel, file);
      else if (g_str_equal (name, "open-in-other"))
        commander_window_open_folder (other, file);
      else if (g_str_equal (name, "folder-bookmark"))
        bookmarks_add (panel, file);
      else if (g_str_equal (name, "folder-terminal"))
        {
          gboolean existing = file_panel_has_terminal (panel);
          commander_window_folder_terminal (panel, file);
          if (existing)
            dialogs_toast (GTK_WIDGET (panel_window (panel)),
                           "Use Copy cd if the shell is still in another folder.");
        }
    }
}
