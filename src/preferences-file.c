#include "preferences-file.h"
#include "config.h"
#include "dialogs.h"

#define MAX_FILE (64 * 1024)

static const char *const keys[] = {
  "color-scheme", "list-scale", "row-density", "column-widths", "visible-columns",
  "toolbar-items", "auto-preview", "git-status", "double-click-open", "show-hidden",
  "restore-session", "confirm-delete", "confirm-overwrite", "verify-copies",
  "preview-split", "editor-split", "editor-maximized", "pane-maximized", NULL
};

char *
preferences_export (void)
{
  g_autoptr(GKeyFile) file = g_key_file_new ();
  for (int i = 0; keys[i]; i++)
    {
      GSettings *settings = commander_config_settings_for (keys[i]);
      if (!settings)
        continue;
      g_autoptr(GVariant) value = g_settings_get_value (settings, keys[i]);
      g_autofree char *text = g_variant_print (value, FALSE);
      g_key_file_set_value (file, PREFERENCES_GROUP, keys[i], text);
    }
  return g_key_file_to_data (file, NULL, NULL);
}

static gboolean
valid_value (const char *name, GVariant *value)
{
  if (!g_strv_contains (keys, name) || !commander_config_settings_for (name))
    return FALSE;
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get (commander_config_get_settings (), "settings-schema", &schema, NULL);
  g_autoptr(GSettingsSchemaKey) key = g_settings_schema_get_key (schema, name);
  if (!g_variant_is_of_type (value, g_settings_schema_key_get_value_type (key)) ||
      !g_settings_schema_key_range_check (key, value))
    return FALSE;
  if (g_str_equal (name, "visible-columns") || g_str_equal (name, "column-widths"))
    {
      if (g_variant_n_children (value) != 4)
        return FALSE;
      if (g_str_equal (name, "column-widths"))
        for (int i = 0; i < 4; i++)
          {
            gint width;
            g_variant_get_child (value, i, "i", &width);
            if (width != -1 && (width < 30 || width > 4096))
              return FALSE;
          }
    }
  if (g_str_equal (name, "toolbar-items") && g_variant_n_children (value) > 64)
    return FALSE;
  return TRUE;
}

GVariant *
preferences_parse (const char *contents, gsize length, GError **error)
{
  g_autoptr(GKeyFile) file = g_key_file_new ();
  if (!contents || !length || length > MAX_FILE || !g_utf8_validate (contents, length, NULL))
    goto invalid;
  if (!g_key_file_load_from_data (file, contents, length, G_KEY_FILE_NONE, error))
    return NULL;
  {
    gsize n;
    g_auto(GStrv) groups = g_key_file_get_groups (file, &n);
    if (n != 1 || !g_str_equal (groups[0], PREFERENCES_GROUP))
      goto invalid;
    g_auto(GStrv) names = g_key_file_get_keys (file, PREFERENCES_GROUP, &n, NULL);
    if (!n || n >= G_N_ELEMENTS (keys))
      goto invalid;
    g_auto(GVariantDict) values = G_VARIANT_DICT_INIT (NULL);
    for (guint i = 0; names[i]; i++)
      {
        const char *name = names[i];
        if (!g_strv_contains (keys, name) || !commander_config_settings_for (name) ||
            g_variant_dict_contains (&values, name))
          goto invalid;
        g_autofree char *text = g_key_file_get_value (file, PREFERENCES_GROUP, name, NULL);
        g_autoptr(GVariant) sample = g_settings_get_default_value (commander_config_get_settings (), name);
        g_autoptr(GVariant) value = g_variant_parse (g_variant_get_type (sample), text, NULL, NULL, NULL);
        if (!value || !valid_value (name, value))
          goto invalid;
        g_variant_dict_insert_value (&values, name, value);
      }
    return g_variant_ref_sink (g_variant_dict_end (&values));
  }

invalid:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                       "Choose a Commander settings export up to 64 KiB with valid preferences.");
  return NULL;
}

gboolean
preferences_apply (GVariant *values, GError **error)
{
  /* Stage the complete set on its own instance. A failed validation
   * discards pending values without delaying future normal changes. */
  g_autoptr(GSettings) batch = commander_config_new_settings ();
  g_settings_delay (batch);
  GVariantIter iter;
  g_variant_iter_init (&iter, values);
  const char *name;
  GVariant *value;
  while (g_variant_iter_next (&iter, "{&sv}", &name, &value))
    {
      gboolean ok = valid_value (name, value) && g_settings_is_writable (batch, name) &&
        g_settings_set_value (batch, name, value);
      g_variant_unref (value);
      if (!ok)
        {
          g_settings_revert (batch);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot change preference “%s”.", name);
          return FALSE;
        }
    }
  g_settings_apply (batch);
  return TRUE;
}

typedef struct
{
  GtkWindow *window;
  GFile *file;
  GVariant *values;
  gboolean save;
} Request;

static void
finish (Request *request, const char *message, GError *error)
{
  if (gtk_widget_get_mapped (GTK_WIDGET (request->window)))
    {
      if (error)
        dialogs_show_message (request->window, "Settings file", error->message);
      else if (message)
        dialogs_toast (GTK_WIDGET (request->window), message);
    }
  g_clear_pointer (&request->values, g_variant_unref);
  g_clear_object (&request->file);
  g_object_unref (request->window);
  g_free (request);
}

static void
approve (gboolean accepted, gpointer user_data)
{
  Request *request = user_data;
  g_autoptr(GError) error = NULL;
  if (accepted && gtk_widget_get_mapped (GTK_WIDGET (request->window)) &&
      preferences_apply (request->values, &error))
    {
      AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (request->window));
      if (dialog && ADW_IS_PREFERENCES_DIALOG (dialog))
        adw_dialog_close (dialog);
    }
  finish (request, accepted ? "Settings imported" : NULL, error);
}

static void
read_file (GTask *task, gpointer source, gpointer unused G_GNUC_UNUSED, GCancellable *cancel)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info = g_file_query_info (source, "standard::type,standard::size",
                                                  G_FILE_QUERY_INFO_NONE, cancel, &error);
  if (!info)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR ||
      g_file_info_get_size (info) > MAX_FILE)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                               "Choose a regular Commander settings file up to 64 KiB.");
      return;
    }
  g_autoptr(GFileInputStream) stream = g_file_read (source, cancel, &error);
  g_autofree char *content = g_malloc (MAX_FILE + 1);
  gsize size = 0;
  if (!stream || !g_input_stream_read_all (G_INPUT_STREAM (stream), content, MAX_FILE + 1, &size, cancel, &error))
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_pointer (task, g_bytes_new_take (g_steal_pointer (&content), size),
                           (GDestroyNotify) g_bytes_unref);
}

static void
loaded (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer user_data)
{
  Request *request = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = g_task_propagate_pointer (G_TASK (result), &error);
  if (bytes)
    request->values = preferences_parse (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes), &error);
  if (!request->values || !gtk_widget_get_mapped (GTK_WIDGET (request->window)))
    {
      finish (request, NULL, error);
      return;
    }
  g_autoptr(GString) summary = g_string_new (NULL);
  g_string_append_printf (summary, "Apply %u preferences from this file? Your saved locations, commands and shortcuts will stay unchanged.",
                         (guint) g_variant_n_children (request->values));
  gboolean enabled;
  if (g_variant_lookup (request->values, "confirm-delete", "b", &enabled) && !enabled)
    g_string_append (summary, "\n\nThis disables confirmation before moving files to Trash.");
  if (g_variant_lookup (request->values, "confirm-overwrite", "b", &enabled) && !enabled)
    g_string_append (summary, "\n\nThis disables overwrite confirmation.");
  dialogs_confirm (request->window, "Import settings?", summary->str, FALSE, "Import", approve, request);
}

static void
saved (GObject *object, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GError) error = NULL;
  g_file_replace_contents_finish (G_FILE (object), result, NULL, &error);
  finish (user_data, "Settings exported", error);
}

static void
chosen (GObject *object, GAsyncResult *result, gpointer user_data)
{
  Request *request = user_data;
  g_autoptr(GError) error = NULL;
  request->file = request->save ? gtk_file_dialog_save_finish (GTK_FILE_DIALOG (object), result, &error)
                                : gtk_file_dialog_open_finish (GTK_FILE_DIALOG (object), result, &error);
  if (!request->file || !gtk_widget_get_mapped (GTK_WIDGET (request->window)))
    {
      finish (request, NULL, g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) ? NULL : error);
      return;
    }
  if (request->save)
    {
      if (commander_config_path ())
        {
          g_autoptr(GFile) current = g_file_new_for_path (commander_config_path ());
          if (g_file_equal (current, request->file))
            {
              g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "Choose a file other than the active profile.");
              finish (request, NULL, error);
              return;
            }
        }
      char *text = preferences_export ();
      g_autoptr(GBytes) bytes = g_bytes_new_take (text, strlen (text));
      g_file_replace_contents_bytes_async (request->file, bytes, NULL, FALSE,
        G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION, NULL, saved, request);
    }
  else
    {
      g_autoptr(GTask) task = g_task_new (request->file, NULL, loaded, request);
      g_task_run_in_thread (task, read_file);
    }
}

static void
choose (AdwActionRow *row, gpointer data)
{
  Request *request = g_new0 (Request, 1);
  request->window = g_object_ref (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (row))));
  request->save = GPOINTER_TO_INT (data);
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new ();
  gtk_file_dialog_set_title (dialog, request->save ? "Export settings" : "Import settings");
  if (request->save)
    {
      gtk_file_dialog_set_initial_name (dialog, "commander.ini");
      gtk_file_dialog_save (dialog, request->window, NULL, chosen, request);
    }
  else
    gtk_file_dialog_open (dialog, request->window, NULL, chosen, request);
}

AdwPreferencesGroup *
preferences_file_group (void)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, "Portable settings");
  adw_preferences_group_set_description (group,
    "Transfer appearance, layout and file preferences. Locations, history, commands and shortcuts stay private.");
  for (int i = 0; i < 2; i++)
    {
      AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), i ? "Export settings…" : "Import settings…");
      adw_action_row_add_prefix (row, gtk_image_new_from_icon_name (i ? "document-save-as-symbolic" : "document-open-symbolic"));
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      g_signal_connect (row, "activated", G_CALLBACK (choose), GINT_TO_POINTER (i));
      adw_preferences_group_add (group, GTK_WIDGET (row));
    }
  if (commander_config_path ())
    {
      g_autofree char *name = g_filename_display_name (commander_config_path ());
      GtkWidget *label = gtk_label_new (name);
      gtk_label_set_wrap (GTK_LABEL (label), TRUE);
      gtk_label_set_wrap_mode (GTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
      gtk_label_set_selectable (GTK_LABEL (label), TRUE);
      adw_preferences_group_add (group, label);
    }
  gtk_widget_set_sensitive (GTK_WIDGET (group), commander_config_get_settings () != NULL);
  return group;
}
