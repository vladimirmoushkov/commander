#include "config.h"
#include "custom-commands.h"
#include <adwaita.h>
#include <glib/gstdio.h>

static void
step (gint64 deadline)
{
  g_assert_true (g_get_monotonic_time () < deadline);
  g_main_context_iteration (NULL, FALSE);
  g_usleep (1000);
}

static GtkWidget *
find_widget (GtkWidget *parent, GType type, const char *label)
{
  if (g_type_is_a (G_OBJECT_TYPE (parent), type))
    {
      if (!label)
        return parent;
      const char *text = GTK_IS_BUTTON (parent) ? gtk_button_get_label (GTK_BUTTON (parent)) :
                         GTK_IS_LABEL (parent) ? gtk_label_get_text (GTK_LABEL (parent)) :
                         adw_preferences_row_get_title (ADW_PREFERENCES_ROW (parent));
      if (g_strcmp0 (text, label) == 0)
        return parent;
    }
  for (GtkWidget *child = gtk_widget_get_first_child (parent);
       child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type, label);
      if (match)
        return match;
    }
  return NULL;
}

static void
respond (AdwWindow *window, const char *label)
{
  AdwDialog *dialog = adw_window_get_visible_dialog (window);
  GtkWidget *button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, label);
  g_assert_nonnull (button);
  g_assert_true (gtk_widget_is_sensitive (button));
  g_signal_emit_by_name (button, "clicked");
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (adw_window_get_visible_dialog (window))
    step (deadline);
}

static void
test_editor (void)
{
  AdwWindow *window = ADW_WINDOW (adw_window_new ());
  GtkWidget *group = custom_commands_settings ();
  adw_window_set_content (window, group);
  gtk_window_present (GTK_WINDOW (window));
  GtkWidget *example = find_widget (group, GTK_TYPE_LABEL, "Add your first command");
  g_assert_nonnull (example);
  g_assert_true (gtk_widget_get_mapped (example));
  GtkWidget *add = find_widget (group, GTK_TYPE_BUTTON, "Add…");
  g_assert_nonnull (add);
  g_signal_emit_by_name (add, "clicked");
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_window_get_visible_dialog (window));
  g_assert_nonnull (dialog);
  g_assert_false (adw_alert_dialog_get_response_enabled (dialog, "save"));
  GtkEditable *name = GTK_EDITABLE (find_widget (GTK_WIDGET (dialog), ADW_TYPE_ENTRY_ROW, "Name"));
  GtkEditable *line = GTK_EDITABLE (find_widget (GTK_WIDGET (dialog), ADW_TYPE_ENTRY_ROW,
                                                "Program and arguments"));
  gtk_editable_set_text (name, " Count & print ");
  const char *invalid[] = { "wc '", "{file}", "./program", "wc --arg={files}", "   " };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      gtk_editable_set_text (line, invalid[i]);
      g_assert_false (adw_alert_dialog_get_response_enabled (dialog, "save"));
    }
  gtk_editable_set_text (line, "wc -l {files}");
  respond (window, "_Save");
  g_assert_false (gtk_widget_get_mapped (example));
  g_auto (GStrv) ids = custom_commands_ids ();
  g_assert_cmpuint (g_strv_length (ids), ==, 1);
  g_assert_true (g_uuid_string_is_valid (ids[0]));
  g_autofree char *label = custom_commands_label (ids[0]);
  g_assert_cmpstr (label, ==, "Count & print");

  group = custom_commands_settings ();
  adw_window_set_content (window, group);
  GtkWidget *row = find_widget (group, ADW_TYPE_ACTION_ROW, label);
  g_assert_nonnull (row);
  adw_action_row_activate (ADW_ACTION_ROW (row));
  GtkWidget *edit = GTK_WIDGET (adw_window_get_visible_dialog (window));
  name = GTK_EDITABLE (find_widget (edit, ADW_TYPE_ENTRY_ROW, "Name"));
  line = GTK_EDITABLE (find_widget (edit, ADW_TYPE_ENTRY_ROW, "Program and arguments"));
  g_assert_cmpstr (gtk_editable_get_text (line), ==, "wc -l {files}");
  gtk_editable_set_text (name, "Count words");
  gtk_editable_set_text (line, "wc -w {files}");
  respond (window, "_Save");
  g_autofree char *updated = custom_commands_label (ids[0]);
  g_assert_cmpstr (updated, ==, "Count words");

  g_signal_emit_by_name (find_widget (group, GTK_TYPE_BUTTON, "Add…"), "clicked");
  dialog = ADW_ALERT_DIALOG (adw_window_get_visible_dialog (window));
  name = GTK_EDITABLE (find_widget (GTK_WIDGET (dialog), ADW_TYPE_ENTRY_ROW, "Name"));
  line = GTK_EDITABLE (find_widget (GTK_WIDGET (dialog), ADW_TYPE_ENTRY_ROW, "Program and arguments"));
  gtk_editable_set_text (name, updated);
  gtk_editable_set_text (line, "echo duplicate");
  g_assert_false (adw_alert_dialog_get_response_enabled (dialog, "save"));
  respond (window, "_Cancel");

  row = find_widget (group, ADW_TYPE_ACTION_ROW, updated);
  adw_action_row_activate (ADW_ACTION_ROW (row));
  respond (window, "_Delete…");
  example = find_widget (group, GTK_TYPE_LABEL, "Add your first command");
  g_assert_nonnull (example);
  g_assert_true (gtk_widget_get_mapped (example));
  g_assert_null (custom_commands_label (ids[0]));
  g_auto (GStrv) remaining = custom_commands_ids ();
  g_assert_null (remaining[0]);
  gtk_window_destroy (GTK_WINDOW (window));
}

static char *message;
static void
on_message (const char *text)
{
  if (g_str_has_prefix (text, "TEST-DIALOG:"))
    {
      g_free (message);
      message = g_strdup (text);
    }
}

static char *
result_text (AdwWindow *window)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!adw_window_get_visible_dialog (window))
    step (deadline);
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (window));
  GtkWidget *view = find_widget (dialog, GTK_TYPE_TEXT_VIEW, NULL);
  g_assert_nonnull (view);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  char *text = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
  respond (window, "_Close");
  return text;
}

static void
test_runner (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-commands.XXXXXX", NULL);
  g_autofree char *other = g_dir_make_tmp ("commander-other.XXXXXX", NULL);
  g_autofree char *first = g_build_filename (dir, "a b ' $(echo) ;", NULL);
  g_autofree char *last = g_build_filename (dir, "z \n<file> &", NULL);
  g_assert_true (g_file_set_contents (first, "1", -1, NULL));
  g_assert_true (g_file_set_contents (last, "2", -1, NULL));
  GSettings *settings = commander_config_settings_for ("custom-commands");
  g_assert_nonnull (settings);
  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(sss)"));
  g_variant_builder_add (&builder, "(sss)", "argv", "Display",
                         "printf '<%s>' {file} {files} {dir} {other} 'a b' '$HOME' ';'");
  g_variant_builder_add (&builder, "(sss)", "cwd", "Location", "pwd");
  g_variant_builder_add (&builder, "(sss)", "large", "Large", "printf %100000d 1");
  g_variant_builder_add (&builder, "(sss)", "bad", "Missing", "commander-missing-program");
  g_variant_builder_add (&builder, "(sss)", "failed", "Failed", "false");
  g_variant_builder_add (&builder, "(sss)", "invalid", "Invalid", "{file}");
  g_assert_true (g_settings_set_value (settings, "custom-commands", g_variant_builder_end (&builder)));

  AdwWindow *window = ADW_WINDOW (adw_window_new ());
  gtk_window_present (GTK_WINDOW (window));
  g_autoptr (DirectoryModel) a = directory_model_new ();
  g_autoptr (DirectoryModel) b = directory_model_new ();
  g_autoptr (FilePanel) active = g_object_ref_sink (file_panel_new (a));
  g_autoptr (FilePanel) opposite = g_object_ref_sink (file_panel_new (b));
  g_autoptr (GFile) cwd = g_file_new_for_path (dir);
  g_autoptr (GFile) dst = g_file_new_for_path (other);

  GPrintFunc previous = g_set_print_handler (on_message);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "argv");
  g_assert_nonnull (strstr (message, "Open a local folder"));
  directory_model_set_location (a, cwd);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (directory_model_get_n_entries (a) < 3)
    step (deadline);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "argv");
  g_assert_nonnull (strstr (message, "Select at least one"));
  gtk_selection_model_select_all (file_panel_get_selection (active));
  custom_commands_run (GTK_WINDOW (window), active, opposite, "argv");
  g_assert_nonnull (strstr (message, "in the other panel"));
  directory_model_set_location (b, dst);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "invalid");
  g_assert_nonnull (strstr (message, "after the program name"));
  custom_commands_run (GTK_WINDOW (window), active, opposite, "deleted");
  g_assert_nonnull (strstr (message, "Command unavailable"));

  custom_commands_run (GTK_WINDOW (window), active, opposite, "argv");
  file_panel_unselect_all (active);
  g_autofree char *output = result_text (window);
  g_autofree char *expected = g_strdup_printf ("<%s><%s><%s><%s><%s><a b><$HOME><;>",
                                               first, first, last, dir, other);
  g_assert_cmpstr (output, ==, expected);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "cwd");
  g_autofree char *location = result_text (window);
  g_assert_cmpstr (g_strchomp (location), ==, dir);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "large");
  g_autofree char *large = result_text (window);
  g_assert_nonnull (strstr (large, "Output limited"));
  g_assert_cmpuint (strlen (large), <, 66000);

  g_clear_pointer (&message, g_free);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "bad");
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!message)
    step (deadline);
  g_assert_nonnull (strstr (message, "Could not start command"));
  g_clear_pointer (&message, g_free);
  custom_commands_run (GTK_WINDOW (window), active, opposite, "failed");
  while (!message)
    step (deadline);
  g_assert_nonnull (strstr (message, "Failed"));
  g_set_print_handler (previous);
  g_clear_pointer (&message, g_free);
  gtk_window_destroy (GTK_WINDOW (window));
  g_settings_reset (settings, "custom-commands");
  g_assert_cmpint (g_unlink (first), ==, 0);
  g_assert_cmpint (g_unlink (last), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
  g_assert_cmpint (g_rmdir (other), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  g_test_add_func ("/custom-commands/editor", test_editor);
  g_test_add_func ("/custom-commands/runner", test_runner);
  return g_test_run ();
}
