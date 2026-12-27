#include "checksums.h"
#include "config.h"
#include "disk-usage.h"

#include <adwaita.h>
#include <glib/gstdio.h>
#include <unistd.h>

static void
test_usage (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-space.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  const char *names[] = { "folder", "folder/.hidden", "a", "hard", "soft", "loop", "fifo" };
  g_auto(GStrv) paths = g_new0 (char *, G_N_ELEMENTS (names) + 1);
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    paths[i] = g_build_filename (dir, names[i], NULL);
  g_assert_cmpint (g_mkdir (paths[0], 0700), ==, 0);
  g_assert_true (g_file_set_contents (paths[1], "hidden", -1, NULL));
  g_assert_true (g_file_set_contents (paths[2], "abc", -1, NULL));
  g_assert_cmpint (link (paths[2], paths[3]), ==, 0);
  g_assert_cmpint (symlink (paths[2], paths[4]), ==, 0);
  g_assert_cmpint (symlink (dir, paths[5]), ==, 0);
  g_assert_cmpint (mkfifo (paths[6], 0600), ==, 0);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GError) error = NULL;
  gint progress = 0;
  g_autoptr(UsageEntry) tree = disk_usage_scan (root, &progress, cancel, &error);
  g_assert_no_error (error);
  g_assert_cmpint (progress, ==, 7);
  g_assert_cmpuint (tree->children->len, ==, 2);
  g_assert_cmpuint (tree->skipped, ==, 0);
  g_assert_false (tree->limited);
  UsageEntry *first = g_ptr_array_index (tree->children, 0);
  UsageEntry *second = g_ptr_array_index (tree->children, 1);
  g_assert_cmpuint (first->bytes, >=, second->bytes);
  UsageEntry *folder = first->children ? first : second;
  g_assert_cmpstr (folder->name, ==, "folder");
  g_assert_true (folder->parent == tree);
  g_assert_cmpuint (folder->children->len, ==, 1);
  struct stat a, b;
  g_assert_cmpint (g_stat (paths[1], &a), ==, 0);
  g_assert_cmpint (g_stat (paths[2], &b), ==, 0);
  g_assert_cmpuint (folder->bytes, ==, a.st_blocks * 512);
  g_assert_cmpuint (tree->bytes, ==, (a.st_blocks + b.st_blocks) * 512);

  g_autoptr(GFile) file = g_file_new_for_path (paths[2]);
  g_autoptr(FileChecksums) hashes = file_checksums_read (file, &progress, cancel, &error);
  g_assert_no_error (error);
  g_assert_cmpint (progress, ==, 100);
  g_assert_cmpstr (hashes->sha256, ==, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  g_autofree char *strong = g_compute_checksum_for_string (G_CHECKSUM_SHA512, "abc", -1);
  g_assert_cmpstr (hashes->sha512, ==, strong);
  for (guint i = 4; i < G_N_ELEMENTS (names); i++)
    {
      g_autoptr(GFile) special = g_file_new_for_path (paths[i]);
      g_assert_null (file_checksums_read (special, NULL, cancel, &error));
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE);
      g_clear_error (&error);
    }
  g_cancellable_cancel (cancel);
  g_assert_null (disk_usage_scan (root, NULL, cancel, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  g_assert_null (file_checksums_read (file, NULL, cancel, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  for (guint i = 1; i < G_N_ELEMENTS (names); i++)
    g_assert_cmpint (g_remove (paths[i]), ==, 0);
  g_assert_cmpint (g_rmdir (paths[0]), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *label)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type) &&
      (!label || g_strcmp0 (gtk_widget_get_tooltip_text (root), label) == 0 ||
       (GTK_IS_LABEL (root) && !g_strcmp0 (gtk_label_get_text (GTK_LABEL (root)), label)) ||
       (GTK_IS_BUTTON (root) && !g_strcmp0 (gtk_button_get_label (GTK_BUTTON (root)), label))))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type, label);
      if (match)
        return match;
    }
  return NULL;
}

#define AWAIT(condition) G_STMT_START { \
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND; \
  while (!(condition)) \
    { \
      g_assert_true (g_get_monotonic_time () < deadline); \
      g_main_context_iteration (NULL, FALSE); \
      g_usleep (1000); \
    } \
} G_STMT_END

static void
test_workflow (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-disk-tools.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) sub = g_file_get_child (root, "Folder");
  g_autoptr(GFile) a = g_file_get_child (sub, "a.txt");
  g_autoptr(GFile) b = g_file_get_child (sub, "b.txt");
  g_assert_true (g_file_make_directory (sub, NULL, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (a), "abc", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (b), "def", -1, NULL));

  AdwWindow *window = ADW_WINDOW (adw_window_new ());
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 480);
  g_autoptr(DirectoryModel) model = directory_model_new ();
  FilePanel *panel = file_panel_new (model);
  adw_window_set_content (window, GTK_WIDGET (panel));
  gtk_window_present (GTK_WINDOW (window));
  file_panel_navigate (panel, root);
  AWAIT (file_panel_filter_count (panel) == 1);

  disk_usage_show (panel);
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (window));
  g_assert_nonnull (dialog);
  AWAIT (find_widget (dialog, GTK_TYPE_LABEL, "Folder"));
  GtkListBox *list = GTK_LIST_BOX (find_widget (dialog, GTK_TYPE_LIST_BOX, NULL));
  GtkWidget *up = find_widget (dialog, GTK_TYPE_BUTTON, "Parent folder");
  g_assert_nonnull (up);
  g_assert_false (gtk_widget_get_sensitive (up));
  g_signal_emit_by_name (list, "row-activated", gtk_list_box_get_row_at_index (list, 0));
  g_assert_nonnull (find_widget (dialog, GTK_TYPE_LABEL, "a.txt"));
  g_assert_true (gtk_widget_get_sensitive (up));
  g_signal_emit_by_name (up, "clicked");
  g_assert_nonnull (find_widget (dialog, GTK_TYPE_LABEL, "Folder"));
  g_signal_emit_by_name (list, "row-activated", gtk_list_box_get_row_at_index (list, 0));
  g_signal_emit_by_name (find_widget (dialog, GTK_TYPE_BUTTON, "_Open folder in tab"), "clicked");
  AWAIT (!adw_window_get_visible_dialog (window) && file_panel_filter_count (panel) == 2);
  g_assert_true (g_file_equal (file_panel_get_location (panel), sub));
  g_assert_cmpuint (file_panel_tab_count (panel), ==, 2);

  file_panel_select_all (panel);
  checksums_show (panel);
  dialog = GTK_WIDGET (adw_window_get_visible_dialog (window));
  g_assert_nonnull (dialog);
  AWAIT (find_widget (dialog, GTK_TYPE_LABEL, "2 checksums ready"));
  GtkEditable *input = GTK_EDITABLE (find_widget (dialog, GTK_TYPE_ENTRY, NULL));
  gtk_editable_set_text (input, "abc");
  g_assert_nonnull (find_widget (dialog, GTK_TYPE_LABEL, "Enter 64 hexadecimal characters"));
  g_autofree char *digest = g_compute_checksum_for_string (G_CHECKSUM_SHA256, "abc", -1);
  g_autofree char *upper = g_ascii_strup (digest, -1);
  gtk_editable_set_text (input, upper);
  g_assert_nonnull (find_widget (dialog, GTK_TYPE_LABEL, "1 of 2 checksums match"));
  GtkWidget *match = find_widget (dialog, GTK_TYPE_LABEL, digest);
  g_assert_true (gtk_widget_has_css_class (match, "success"));
  g_signal_emit_by_name (find_widget (dialog, GTK_TYPE_BUTTON, "Copy checksum"), "clicked");
  GdkClipboard *clipboard = gtk_widget_get_clipboard (dialog);
  GValue value = G_VALUE_INIT;
  g_value_init (&value, G_TYPE_STRING);
  g_assert_true (gdk_content_provider_get_value (gdk_clipboard_get_content (clipboard), &value, NULL));
  g_assert_cmpstr (g_value_get_string (&value), ==, digest);
  g_value_unset (&value);
  GtkDropDown *algorithm = GTK_DROP_DOWN (find_widget (dialog, GTK_TYPE_DROP_DOWN, NULL));
  gtk_drop_down_set_selected (algorithm, 1);
  g_assert_nonnull (find_widget (dialog, GTK_TYPE_LABEL, "Enter 128 hexadecimal characters"));
  g_autofree char *other = g_compute_checksum_for_string (G_CHECKSUM_SHA512, "xyz", -1);
  gtk_editable_set_text (input, other);
  g_assert_nonnull (find_widget (dialog, GTK_TYPE_LABEL, "No checksum matches"));
  adw_dialog_force_close (ADW_DIALOG (dialog));
  AWAIT (!adw_window_get_visible_dialog (window));

  /* Keyboard users can move from a large file directly to its listing.
   * Never open the file in another app or keep the prior selection. */
  disk_usage_show (panel);
  dialog = GTK_WIDGET (adw_window_get_visible_dialog (window));
  AWAIT (find_widget (dialog, GTK_TYPE_LABEL, "b.txt"));
  list = GTK_LIST_BOX (find_widget (dialog, GTK_TYPE_LIST_BOX, NULL));
  GtkListBoxRow *row = gtk_list_box_get_row_at_index (list, 1);
  g_assert_true (gtk_widget_get_focusable (GTK_WIDGET (row)));
  g_assert_true (gtk_list_box_row_get_activatable (row));
  g_signal_emit_by_name (list, "row-activated", row);
  AWAIT (!adw_window_get_visible_dialog (window) && file_panel_count_selected (panel) == 1);
  g_assert_true (g_file_equal (dir_entry_get_file (file_panel_get_first_selected_entry (panel)), b));
  g_assert_cmpuint (file_panel_tab_count (panel), ==, 2);

  disk_usage_show (panel);
  adw_dialog_force_close (adw_window_get_visible_dialog (window));
  AWAIT (!adw_window_get_visible_dialog (window));
  checksums_show (panel);
  adw_dialog_force_close (adw_window_get_visible_dialog (window));
  AWAIT (!adw_window_get_visible_dialog (window));
  gtk_window_destroy (GTK_WINDOW (window));
  g_assert_true (g_file_delete (a, NULL, NULL));
  g_assert_true (g_file_delete (b, NULL, NULL));
  g_assert_true (g_file_delete (sub, NULL, NULL));
  g_assert_true (g_file_delete (root, NULL, NULL));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/disk-tools/files", test_usage);
  g_test_add_func ("/disk-tools/workflow", test_workflow);
  return g_test_run ();
}
