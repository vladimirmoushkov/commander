#include "config.h"
#include "connections.h"
#include "folder-sync.h"
#include "operations.h"
#include "window.h"

static void
test_addresses (void)
{
  const char *valid[][3] = {
    { "alice@host:2222/home/alice", "sftp", "sftp://alice@host:2222/home/alice" },
    { "server/share", "smb", "smb://server/share" },
    { "smb://server/share/Team%20A", "sftp", "smb://server/share/Team%20A" },
    { "https://example.net/cloud", NULL, "davs://example.net/cloud" },
    { "http://127.0.0.1:8080/", "smb", "dav://127.0.0.1:8080/" },
    { "davs://[::1]:444", NULL, "davs://[::1]:444/" },
  };
  for (guint i = 0; i < G_N_ELEMENTS (valid); i++)
    {
      g_autofree char *parsed = connections_parse_address (valid[i][0], valid[i][1]);
      g_assert_cmpstr (parsed, ==, valid[i][2]);
    }
  const char *invalid[] = {
    "", "smb:///share", "sftp://", "ftp://server", "file:///tmp", "host:0", "bad host",
    "dav://host/#private", "davs://host/?private", "sftp://user:password@server",
    "sftp://user%3Apassword@server", "smb://user;password@server", "host\nother"
  };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    g_assert_null (connections_parse_address (invalid[i], "sftp"));
}

static GtkWidget *
lookup (GtkWidget *root, GType type, const char *label)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type))
    {
      if (!label || !g_strcmp0 (gtk_widget_get_tooltip_text (root), label) ||
          (GTK_IS_ENTRY (root) && !g_strcmp0 (gtk_entry_get_placeholder_text (GTK_ENTRY (root)), label)) ||
          (GTK_IS_BUTTON (root) && !g_strcmp0 (gtk_button_get_label (GTK_BUTTON (root)), label)) ||
          (GTK_IS_CHECK_BUTTON (root) && !g_strcmp0 (gtk_check_button_get_label (GTK_CHECK_BUTTON (root)), label)) ||
          (ADW_IS_ACTION_ROW (root) && !g_strcmp0 (adw_preferences_row_get_title (ADW_PREFERENCES_ROW (root)), label)))
        return root;
    }
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = lookup (child, type, label);
      if (match)
        return match;
    }
  return NULL;
}

static void
click (GtkWidget *root, const char *label)
{
  GtkWidget *widget = lookup (root, GTK_TYPE_BUTTON, label);
  g_assert_nonnull (widget);
  g_assert_true (gtk_widget_is_sensitive (widget));
  g_signal_emit_by_name (widget, "clicked");
}

static void
spin (void)
{
  g_main_context_iteration (NULL, FALSE);
  g_usleep (1000);
}

#define AWAIT(condition) G_STMT_START { \
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND; \
  while (!(condition) && g_get_monotonic_time () < deadline) spin (); \
  g_assert_true (condition); \
} G_STMT_END

static GtkWidget *
top (GtkWidget *window)
{
  return GTK_WIDGET (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
}

static void
check_connections (GtkWidget *window, FilePanel *panel)
{
  GSettings *settings = commander_config_settings_for ("remote-connections");
  g_assert_nonnull (settings);
  connections_show (panel);
  GtkWidget *dialog = top (window);
  g_assert_nonnull (dialog);
  GtkWidget *name = lookup (dialog, GTK_TYPE_ENTRY, "Name to save (optional)");
  GtkWidget *address = lookup (dialog, GTK_TYPE_ENTRY, "user@host:22/folder");
  gtk_editable_set_text (GTK_EDITABLE (name), "Office");
  gtk_editable_set_text (GTK_EDITABLE (address), "sftp://alice:private@files/");
  click (dialog, "Save");
  g_autoptr(GVariant) empty = g_settings_get_value (settings, "remote-connections");
  g_assert_cmpuint (g_variant_n_children (empty), ==, 0);
  gtk_editable_set_text (GTK_EDITABLE (address), "sftp://alice@files/home");
  click (dialog, "Save");
  click (dialog, "Edit Office");
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (address)), ==, "alice@files/home");
  gtk_editable_set_text (GTK_EDITABLE (address), "https://files/shared");
  GtkDropDown *protocol = GTK_DROP_DOWN (lookup (dialog, GTK_TYPE_DROP_DOWN, NULL));
  g_assert_cmpuint (gtk_drop_down_get_selected (protocol), ==, 2);
  gtk_editable_set_text (GTK_EDITABLE (name), "Team");
  click (dialog, "Update");
  g_autoptr(GVariant) updated = g_settings_get_value (settings, "remote-connections");
  g_assert_cmpuint (g_variant_n_children (updated), ==, 1);
  g_autoptr(GVariant) item = g_variant_get_child_value (updated, 0);
  g_auto(GStrv) values = g_variant_dup_strv (item, NULL);
  g_assert_cmpstr (values[0], ==, "Team");
  g_assert_cmpstr (values[1], ==, "davs://files/shared");
  adw_dialog_force_close (ADW_DIALOG (dialog));
  AWAIT (!top (window));
  connections_show (panel);
  dialog = top (window);
  click (dialog, "Remove Team");
  g_autoptr(GVariant) removed = g_settings_get_value (settings, "remote-connections");
  g_assert_cmpuint (g_variant_n_children (removed), ==, 0);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  AWAIT (!top (window));
}

static void
test_workflow (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-connections.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) a = g_file_get_child (root, "first");
  g_autoptr(GFile) b = g_file_get_child (root, "second");
  g_autoptr(GFile) extra = g_file_get_child (root, "extra");
  g_assert_true (g_file_make_directory (a, NULL, NULL));
  g_assert_true (g_file_make_directory (b, NULL, NULL));
  g_assert_true (g_file_make_directory (extra, NULL, NULL));
  g_autoptr(AdwApplication) app = adw_application_new (
    "moushkov.vladimir.commander.connections", G_APPLICATION_NON_UNIQUE);
  g_assert_true (g_application_register (G_APPLICATION (app), NULL, NULL));
  GSettings *settings = commander_config_settings_for ("sync-profiles");
  g_assert_nonnull (settings);
  g_settings_set_string (settings, "last-dir-a", g_file_peek_path (a));
  g_settings_set_string (settings, "last-dir-b", g_file_peek_path (b));
  GtkWidget *window = commander_window_new (GTK_APPLICATION (app));
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 480);
  gtk_window_present (GTK_WINDOW (window));
  FilePanel *panel = FILE_PANEL (lookup (window, FILE_TYPE_PANEL, NULL));
  AWAIT (g_file_equal (file_panel_get_location (panel), a));
  check_connections (window, panel);

  g_assert_true (gtk_widget_activate_action (window, "win.sync", NULL));
  GtkWidget *dialog = top (window);
  g_assert_nonnull (dialog);
  GtkDropDown *mode = GTK_DROP_DOWN (lookup (dialog, GTK_TYPE_DROP_DOWN, NULL));
  GtkCheckButton *checksum = GTK_CHECK_BUTTON (lookup (dialog, GTK_TYPE_CHECK_BUTTON, "SHA-256"));
  gtk_drop_down_set_selected (mode, 1);
  gtk_check_button_set_active (checksum, TRUE);
  click (dialog, "_Profiles");
  GtkWidget *profiles = top (window);
  g_assert_true (profiles != dialog);
  GtkWidget *name = lookup (profiles, GTK_TYPE_ENTRY, "Profile name");
  gtk_editable_set_text (GTK_EDITABLE (name), "Documents");
  click (profiles, "Save profile");
  g_autoptr(GVariant) saved = g_settings_get_value (settings, "sync-profiles");
  g_assert_cmpuint (g_variant_n_children (saved), ==, 1);
  adw_dialog_force_close (ADW_DIALOG (profiles));
  AWAIT (top (window) == dialog);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  AWAIT (!top (window) && !folder_sync_active_jobs ());

  /* Saved plans never cache rows. Add a new file, navigate away, then
   * reload the saved directions and verify that a fresh preview appears. */
  g_autoptr(GFile) incoming = g_file_get_child (b, "new.txt");
  g_autoptr(GFile) output = g_file_get_child (a, "new.txt");
  g_assert_true (g_file_set_contents (g_file_peek_path (incoming), "new", -1, NULL));
  file_panel_navigate (panel, extra);
  g_assert_true (gtk_widget_activate_action (window, "win.sync", NULL));
  dialog = top (window);
  click (dialog, "_Profiles");
  profiles = top (window);
  GtkWidget *row = lookup (profiles, ADW_TYPE_ACTION_ROW, "Documents");
  g_assert_nonnull (row);
  adw_action_row_activate (ADW_ACTION_ROW (row));
  AWAIT (top (window) == dialog && !folder_sync_active_jobs ());
  g_assert_true (g_file_equal (file_panel_get_location (panel), a));
  g_assert_cmpuint (file_panel_tab_count (panel), ==, 2);
  mode = GTK_DROP_DOWN (lookup (dialog, GTK_TYPE_DROP_DOWN, NULL));
  checksum = GTK_CHECK_BUTTON (lookup (dialog, GTK_TYPE_CHECK_BUTTON, "SHA-256"));
  g_assert_cmpuint (gtk_drop_down_get_selected (mode), ==, 1);
  g_assert_true (gtk_check_button_get_active (checksum));
  g_assert_nonnull (lookup (dialog, ADW_TYPE_ACTION_ROW, "new.txt"));
  g_assert_false (g_file_query_exists (output, NULL));
  click (dialog, "Apply selected");
  AWAIT (!top (window) && !operations_active_jobs () && g_file_query_exists (output, NULL));
  gtk_window_destroy (GTK_WINDOW (window));
  g_assert_true (g_file_delete (output, NULL, NULL));
  g_assert_true (g_file_delete (incoming, NULL, NULL));
  g_assert_true (g_file_delete (extra, NULL, NULL));
  g_assert_true (g_file_delete (a, NULL, NULL));
  g_assert_true (g_file_delete (b, NULL, NULL));
  g_assert_true (g_file_delete (root, NULL, NULL));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/connections/addresses", test_addresses);
  g_test_add_func ("/connections/workflow", test_workflow);
  return g_test_run ();
}
