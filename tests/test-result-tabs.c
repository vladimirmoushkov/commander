#include "config.h"
#include "operations.h"
#include "panel.h"
#include "window.h"

#include <glib/gstdio.h>

static void
collect_panels (GtkWidget *root, GPtrArray *panels)
{
  if (FILE_IS_PANEL (root))
    g_ptr_array_add (panels, root);
  else
    for (GtkWidget *child = gtk_widget_get_first_child (root); child;
         child = gtk_widget_get_next_sibling (child))
      collect_panels (child, panels);
}

static void
loaded (DirectoryModel *model G_GNUC_UNUSED, gboolean *done)
{
  *done = TRUE;
}

static void
wait_for_rows (FilePanel *panel)
{
  DirectoryModel *model = file_panel_get_model (panel);
  gboolean done = FALSE;
  gulong handler = g_signal_connect (model, "loaded", G_CALLBACK (loaded), &done);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!done)
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_signal_handler_disconnect (model, handler);
}

static void
assert_selected (FilePanel *panel, GFile *file)
{
  g_assert_cmpuint (file_panel_count_selected (panel), ==, 1);
  DirEntry *entry = file_panel_get_first_selected_entry (panel);
  g_assert_true (g_file_equal (dir_entry_get_file (entry), file));
}

static void
copy_selected (FilePanel *source, FilePanel *target)
{
  operations_copy_selected (source, target);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (operations_active_jobs ())
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
}

static void
test_results (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-result-tabs.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) left = g_file_get_child (root, "Left");
  g_autoptr(GFile) right = g_file_get_child (root, "Right");
  g_autoptr(GFile) out = g_file_get_child (root, "Out");
  g_assert_true (g_file_make_directory (left, NULL, NULL));
  g_assert_true (g_file_make_directory (right, NULL, NULL));
  g_assert_true (g_file_make_directory (out, NULL, NULL));
  g_autoptr(GFile) first = g_file_get_child (left, "a.txt");
  g_autoptr(GFile) second = g_file_get_child (right, "a.txt");
  g_autoptr(GFile) third = g_file_get_child (right, "b.txt");
  g_autoptr(GFile) fourth = g_file_get_child (root, "top");
  g_assert_true (g_file_set_contents (g_file_peek_path (first), "one", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (second), "two", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (third), "two", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (fourth), "one", -1, NULL));

  g_autoptr(AdwApplication) app = adw_application_new (
    "moushkov.vladimir.commander.resulttests", G_APPLICATION_NON_UNIQUE);
  g_assert_true (g_application_register (G_APPLICATION (app), NULL, NULL));
  GSettings *settings = commander_config_settings_for ("last-dir-a");
  g_settings_set_string (settings, "last-dir-a", dir);
  g_settings_set_string (settings, "last-dir-b", g_file_peek_path (out));
  GtkWidget *window = commander_window_new (GTK_APPLICATION (app));
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 480);
  gtk_window_present (GTK_WINDOW (window));
  g_autoptr(GPtrArray) panels = g_ptr_array_new ();
  collect_panels (window, panels);
  g_assert_cmpuint (panels->len, ==, 2);
  FilePanel *source = g_ptr_array_index (panels, 0);
  FilePanel *target = g_ptr_array_index (panels, 1);
  g_assert_true (g_file_equal (file_panel_get_location (source), root));
  g_assert_true (g_file_equal (file_panel_get_location (target), out));
  DirectoryModel *model = file_panel_get_model (source);
  GtkSelectionModel *selection = file_panel_get_selection (source);

  /* The caller can change its array immediately. Equal basenames are
   * separate hits; duplicate paths never select an item twice. */
  g_autoptr(GPtrArray) paths = g_ptr_array_new ();
  g_ptr_array_add (paths, first);
  g_ptr_array_add (paths, second);
  g_ptr_array_add (paths, second);
  g_ptr_array_add (paths, third);
  file_panel_open_results (source, "Documents", root, paths);
  g_ptr_array_set_size (paths, 0);
  wait_for_rows (source);
  g_assert_true (file_panel_is_results (source));
  g_assert_true (file_panel_tab_locked (source));
  g_assert_cmpuint (file_panel_tab_count (source), ==, 2);
  g_assert_cmpuint (directory_model_get_n_entries (model), ==, 3);
  file_panel_set_filter_text (source, "right");
  g_assert_cmpuint (file_panel_filter_count (source), ==, 2);
  file_panel_set_filter_text (source, "");
  for (guint i = 0; i < 3; i++)
    {
      GFile *file = directory_model_get_file_at (model, i);
      if (g_file_equal (file, first) || g_file_equal (file, third))
        gtk_selection_model_select_item (selection, i, FALSE);
    }
  g_assert_cmpuint (file_panel_count_selected (source), ==, 2);
  copy_selected (source, target);
  g_autoptr(GFile) copied_a = g_file_get_child (out, "a.txt");
  g_autoptr(GFile) copied_b = g_file_get_child (out, "b.txt");
  g_autofree char *contents = NULL;
  g_assert_true (g_file_get_contents (g_file_peek_path (copied_a), &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, "one");
  g_clear_pointer (&contents, g_free);
  g_assert_true (g_file_get_contents (g_file_peek_path (copied_b), &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, "two");

  /* Selecting both copies should not let the second one replace the
   * first. The regular queue assigns an unused destination name. */
  g_assert_true (g_file_delete (copied_a, NULL, NULL));
  file_panel_set_filter_text (source, "a.txt");
  file_panel_select_all (source);
  copy_selected (source, target);
  g_autoptr(GFile) other = g_file_get_child (out, "a (2).txt");
  g_autofree char *a = NULL, *b = NULL;
  g_assert_true (g_file_get_contents (g_file_peek_path (copied_a), &a, NULL, NULL));
  g_assert_true (g_file_get_contents (g_file_peek_path (other), &b, NULL, NULL));
  g_assert_true ((g_str_equal (a, "one") && g_str_equal (b, "two")) ||
                 (g_str_equal (a, "two") && g_str_equal (b, "one")));

  file_panel_set_filter_text (source, "left");
  file_panel_select_all (source);
  assert_selected (source, first);
  file_panel_cycle_tab (source, -1);
  file_panel_cycle_tab (source, 1);
  wait_for_rows (source);
  g_assert_true (selection == file_panel_get_selection (source));
  g_assert_cmpuint (file_panel_filter_count (source), ==, 1);
  assert_selected (source, first);
  file_panel_set_filter_text (source, "");
  for (guint i = 0; i < 3; i++)
    if (g_file_equal (directory_model_get_file_at (model, i), first))
      gtk_selection_model_select_item (selection, i, TRUE);
  directory_model_reload (model);
  wait_for_rows (source);
  assert_selected (source, first);
  file_panel_reveal_result (source);
  /* Do not lose an in-flight reveal if another tab is visited before
   * the containing folder finishes loading. */
  file_panel_cycle_tab (source, -1);
  file_panel_cycle_tab (source, 1);
  wait_for_rows (source);
  g_assert_false (file_panel_is_results (source));
  g_assert_true (g_file_equal (file_panel_get_location (source), left));
  assert_selected (source, first);
  g_autoptr(GVariant) saved = file_panel_snapshot (source);
  g_assert_true (file_panel_state_valid (saved));
  g_autoptr(GVariant) tabs = g_variant_get_child_value (saved, 1);
  g_assert_cmpuint (g_variant_n_children (tabs), ==, 2);
  guint index;
  g_variant_get_child (saved, 0, "u", &index);
  g_assert_cmpuint (index, ==, 1);
  file_panel_close_tab (source);
  file_panel_close_tab (source);
  file_panel_reopen_tab (source);
  wait_for_rows (source);
  g_assert_true (file_panel_is_results (source));
  assert_selected (source, first);

  g_autoptr(GArray) groups = g_array_new (FALSE, FALSE, sizeof (guint));
  guint ids[] = {2, 1, 1, 2};
  g_array_append_vals (groups, ids, G_N_ELEMENTS (ids));
  g_ptr_array_add (paths, first);
  g_ptr_array_add (paths, second);
  g_ptr_array_add (paths, third);
  g_ptr_array_add (paths, fourth);
  file_panel_open_grouped_results (source, "Duplicates", root, paths, groups);
  g_array_set_size (groups, 0);
  wait_for_rows (source);
  for (guint i = 0; i < 4; i++)
    {
      const char *context = dir_entry_get_context (directory_model_get_entry_at (model, i));
      g_assert_true (g_str_has_prefix (context, i < 2 ? "Group 1" : "Group 2"));
    }
  file_panel_move_tab (source, target);
  wait_for_rows (target);
  g_assert_true (file_panel_is_results (target));
  file_panel_set_filter_text (target, "top");
  file_panel_select_all (target);
  assert_selected (target, fourth);
  file_panel_reveal_result (target);
  wait_for_rows (target);
  g_assert_false (file_panel_is_results (target));
  g_assert_true (g_file_equal (file_panel_get_location (target), root));
  assert_selected (target, fourth);
  file_panel_close_tab (target);
  file_panel_cycle_tab (target, -1);
  file_panel_close_tab (target);
  wait_for_rows (target);
  g_assert_true (file_panel_is_results (target));
  g_assert_cmpuint (file_panel_tab_count (target), ==, 1);
  /* If all regular tabs were closed, persist just the search root.
   * Never serialize result paths, the search title or the quick filter. */
  g_autoptr(GVariant) fallback = file_panel_snapshot (target);
  g_assert_true (file_panel_state_valid (fallback));
  g_assert_true (file_panel_restore (target, fallback));
  wait_for_rows (target);
  g_assert_false (file_panel_is_results (target));
  g_assert_false (file_panel_filter_active (target));
  g_assert_true (g_file_equal (file_panel_get_location (target), root));

  /* Removing a hit with the same basename as another must never select
   * the remaining file when the results are reloaded. */
  g_assert_true (g_file_delete (first, NULL, NULL));
  directory_model_reload (model);
  wait_for_rows (source);
  g_assert_cmpuint (file_panel_count_selected (source), ==, 0);
  g_assert_cmpuint (file_panel_filter_count (source), ==, 2);
  g_assert_nonnull (directory_model_get_error_message (model));
  gtk_window_destroy (GTK_WINDOW (window));
  GFile *remove[] = {second, third, fourth, copied_a, copied_b, other, left, right, out, root};
  for (guint i = 0; i < G_N_ELEMENTS (remove); i++)
    g_assert_true (g_file_delete (remove[i], NULL, NULL));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/results/working-tabs", test_results);
  return g_test_run ();
}
