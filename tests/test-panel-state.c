#include "config.h"
#include "file-grid.h"
#include "panel.h"

#include <adwaita.h>
#include <glib/gstdio.h>

static void
wait_for_count (FilePanel *panel, guint count)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (file_panel_filter_count (panel) != count)
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
}

static void
test_path_edit (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-address.XXXXXX", NULL);
  g_autoptr(GFile) folder = g_file_new_for_path (dir);
  g_autoptr(GFile) sub = g_file_get_child (folder, "folder");
  g_assert_true (g_file_make_directory (sub, NULL, NULL));
  g_autoptr(DirectoryModel) model = directory_model_new ();
  FilePanel *panel = file_panel_new (model);
  g_autoptr(GtkWidget) terminal = g_object_ref_sink (file_panel_get_terminal_area (panel));
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  gtk_window_set_child (window, GTK_WIDGET (panel));
  gtk_window_present (window);
  file_panel_navigate (panel, folder);
  wait_for_count (panel, 1);
  GtkSelectionModel *selection = file_panel_get_selection (panel);
  gtk_selection_model_select_item (selection, 1, TRUE);

  file_panel_edit_path (panel);
  GtkWidget *entry = gtk_widget_get_ancestor (gtk_window_get_focus (window), GTK_TYPE_ENTRY);
  g_assert_nonnull (entry);
  gtk_editable_set_text (GTK_EDITABLE (entry), "folder");
  g_signal_emit_by_name (entry, "icon-release", GTK_ENTRY_ICON_PRIMARY);
  g_assert_false (file_panel_path_editing (panel));
  g_assert_true (g_file_equal (file_panel_get_location (panel), folder));
  g_assert_true (gtk_selection_model_is_selected (selection, 1));

  file_panel_edit_path (panel);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (entry)), ==, dir);
  gtk_editable_set_text (GTK_EDITABLE (entry), "folder");
  gtk_widget_grab_focus (file_panel_get_view (panel));
  g_assert_false (file_panel_path_editing (panel));
  g_assert_true (g_file_equal (file_panel_get_location (panel), folder));

  file_panel_edit_path (panel);
  gtk_editable_set_text (GTK_EDITABLE (entry), "folder");
  g_signal_emit_by_name (entry, "icon-release", GTK_ENTRY_ICON_SECONDARY);
  g_assert_false (file_panel_path_editing (panel));
  g_assert_true (g_file_equal (file_panel_get_location (panel), sub));
  file_panel_edit_path (panel);
  file_panel_history_back (panel);
  g_assert_false (file_panel_path_editing (panel));
  g_assert_true (g_file_equal (file_panel_get_location (panel), folder));

  gtk_window_destroy (window);
  g_assert_true (g_file_delete (sub, NULL, NULL));
  g_assert_true (g_file_delete (folder, NULL, NULL));
}

static void
test_reorder (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-panel-order.XXXXXX", NULL);
  g_autoptr(GFile) folder = g_file_new_for_path (dir);
  g_autoptr(GFile) sub = g_file_get_child (folder, "folder");
  g_autoptr(GFile) large = g_file_get_child (folder, "b");
  g_autoptr(GFile) small = g_file_get_child (folder, "a");
  g_autoptr(GFile) hidden = g_file_get_child (folder, ".hidden");
  g_assert_true (g_file_make_directory (sub, NULL, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (small), "a", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (large), "bbb", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (hidden), "xx", -1, NULL));
  g_autoptr(DirectoryModel) model = directory_model_new ();
  FilePanel *panel = file_panel_new (model);
  g_autoptr(GtkWidget) terminal = g_object_ref_sink (file_panel_get_terminal_area (panel));
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  gtk_window_set_child (window, GTK_WIDGET (panel));
  gtk_window_present (window);
  file_panel_navigate (panel, folder);
  wait_for_count (panel, 3);
  GtkSelectionModel *selection = file_panel_get_selection (panel);
  g_assert_true (gtk_selection_model_select_item (selection, 2, TRUE));
  g_assert_true (g_file_equal (directory_model_get_file_at (model, 2), small));
  file_panel_set_sort (panel, DIR_SORT_SIZE, FALSE);
  g_assert_true (dir_entry_is_parent (directory_model_get_entry_at (model, 0)));
  g_assert_true (g_file_equal (directory_model_get_file_at (model, 1), sub));
  g_assert_true (g_file_equal (directory_model_get_file_at (model, 2), large));
  g_assert_true (g_file_equal (directory_model_get_file_at (model, 3), small));
  g_assert_cmpuint (file_panel_count_selected (panel), ==, 1);
  g_assert_true (gtk_selection_model_is_selected (selection, 3));
  directory_model_set_show_hidden (model, TRUE);
  wait_for_count (panel, 4);
  g_assert_true (gtk_selection_model_is_selected (selection, 4));
  g_assert_true (gtk_selection_model_select_item (selection, 3, FALSE));
  directory_model_set_show_hidden (model, FALSE);
  wait_for_count (panel, 3);
  g_assert_cmpuint (file_panel_count_selected (panel), ==, 1);
  g_assert_true (gtk_selection_model_is_selected (selection, 3));

  /* A fast type-ahead jump after entering a folder starts a new prefix. */
  g_autoptr(GFile) inside = g_file_get_child (sub, "inside");
  g_assert_true (g_file_set_contents (g_file_peek_path (inside), "x", -1, NULL));
  file_panel_simulate_type (panel, GDK_KEY_f);
  g_assert_true (gtk_selection_model_is_selected (selection, 1));
  file_panel_navigate (panel, sub);
  wait_for_count (panel, 1);
  file_panel_simulate_type (panel, GDK_KEY_i);
  g_assert_true (gtk_selection_model_is_selected (selection, 1));

  gtk_window_destroy (window);
  GFile *remove[] = {inside, sub, small, large, hidden, folder};
  for (guint i = 0; i < G_N_ELEMENTS (remove); i++)
    g_assert_true (g_file_delete (remove[i], NULL, NULL));
}

static void
test_panel_state (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-panel-state.XXXXXX", NULL);
  g_autoptr(GFile) folder = g_file_new_for_path (dir);
  g_autoptr(GFile) other = g_file_get_child (folder, "other");
  g_assert_true (g_file_make_directory (other, NULL, NULL));
  g_autoptr(DirectoryModel) model = directory_model_new ();
  FilePanel *panel = file_panel_new (model);
  g_autoptr(GtkWidget) terminal = g_object_ref_sink (file_panel_get_terminal_area (panel));
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  gtk_window_set_child (window, GTK_WIDGET (panel));
  gtk_window_present (window);
  file_panel_navigate (panel, folder);
  file_panel_set_sort (panel, DIR_SORT_SIZE, FALSE);
  file_panel_set_filter_text (panel, "oth");
  file_panel_toggle_pin (panel);
  file_panel_toggle_lock (panel);
  file_panel_navigate (panel, other);
  g_assert_cmpuint (file_panel_tab_count (panel), ==, 2);
  file_panel_set_sort (panel, DIR_SORT_MTIME, TRUE);
  file_panel_cycle_tab (panel, -1);

  g_autoptr(GVariant) saved = file_panel_snapshot (panel);
  g_assert_true (file_panel_state_valid (saved));
  g_autoptr(GVariant) malformed = g_variant_parse (
    G_VARIANT_TYPE (FILE_PANEL_STATE_TYPE), "(4, [])", NULL, NULL, NULL);
  g_assert_false (file_panel_restore (panel, malformed));
  g_assert_true (file_panel_tab_pinned (panel));
  file_panel_toggle_lock (panel);
  file_panel_set_filter_text (panel, NULL);
  file_panel_cycle_tab (panel, 1);
  file_panel_close_tab (panel);
  g_assert_cmpuint (file_panel_tab_count (panel), ==, 1);
  g_assert_true (file_panel_restore (panel, saved));
  g_assert_true (file_panel_tab_pinned (panel));
  g_assert_true (file_panel_tab_locked (panel));
  g_assert_true (file_panel_filter_active (panel));
  g_assert_cmpuint (file_panel_get_sort_field (panel), ==, DIR_SORT_SIZE);
  g_assert_false (file_panel_sort_ascending (panel));
  g_autoptr(GVariant) restored = file_panel_snapshot (panel);
  g_assert_true (g_variant_equal (saved, restored));
  file_panel_cycle_tab (panel, 1);
  g_assert_true (g_file_equal (other, file_panel_get_location (panel)));
  g_assert_cmpuint (file_panel_get_sort_field (panel), ==, DIR_SORT_MTIME);
  g_assert_false (file_panel_filter_active (panel));

  GtkWidget *details = file_panel_get_view (panel);
  GtkSelectionModel *selection = file_panel_get_selection (panel);
  file_grid_apply (panel, VIEW_THUMBNAILS);
  g_assert_true (GTK_IS_GRID_VIEW (file_panel_get_view (panel)));
  file_grid_apply (panel, VIEW_COMPACT);
  g_assert_true (selection == gtk_grid_view_get_model (GTK_GRID_VIEW (file_panel_get_view (panel))));
  file_grid_apply (panel, VIEW_DETAILS);
  g_assert_true (details == file_panel_get_view (panel));
  g_assert_true (selection == gtk_column_view_get_model (GTK_COLUMN_VIEW (details)));

  GListModel *columns = gtk_column_view_get_columns (GTK_COLUMN_VIEW (details));
  g_autoptr(GtkColumnViewColumn) column = g_list_model_get_item (columns, DIR_SORT_SIZE);
  g_assert_true (gtk_column_view_column_get_resizable (column));
  gtk_column_view_column_set_fixed_width (column, 141);
  GSettings *settings = commander_config_settings_for ("column-widths");
  g_autoptr(GVariant) widths = g_settings_get_value (settings, "column-widths");
  int size;
  g_variant_get_child (widths, DIR_SORT_SIZE, "i", &size);
  g_assert_cmpint (size, ==, 141);
  g_assert_true (gtk_widget_activate_action (details, "columns.reset", NULL));
  g_assert_cmpint (gtk_column_view_column_get_fixed_width (column), ==, 90);

  /* The inactive remote tab stays lazy. URI details that are useful
   * only for the current connection must not be written into a session. */
  g_autofree char *uri = g_file_get_uri (folder);
  GVariantBuilder tabs;
  g_variant_builder_init (&tabs, G_VARIANT_TYPE ("a(ssubbbsb)"));
  g_variant_builder_add (&tabs, "(ssubbbsb)", uri, "Notes", 0u, TRUE, FALSE, FALSE, "", FALSE);
  g_variant_builder_add (&tabs, "(ssubbbsb)", "sftp://user:example@host.invalid/path?query#part",
                         "Remote", 0u, TRUE, FALSE, FALSE, "", FALSE);
  g_autoptr(GVariant) named = g_variant_ref_sink (g_variant_new (FILE_PANEL_STATE_TYPE, 0u, &tabs));
  g_assert_true (file_panel_restore (panel, named));
  g_autoptr(GVariant) clean = file_panel_snapshot (panel);
  g_autofree char *state = g_variant_print (clean, FALSE);
  g_assert_nonnull (strstr (state, "Notes"));
  g_assert_nonnull (strstr (state, "Remote"));
  g_assert_null (strstr (state, "example"));
  g_assert_null (strstr (state, "query"));
  g_assert_null (strstr (state, "part"));

  gtk_window_destroy (window);
  g_assert_true (g_file_delete (other, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/panel/path-edit", test_path_edit);
  g_test_add_func ("/panel/reorder", test_reorder);
  g_test_add_func ("/panel/state-and-views", test_panel_state);
  return g_test_run ();
}
