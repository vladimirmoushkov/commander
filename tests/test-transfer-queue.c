#include "config.h"
#include "operations.h"
#include "panel.h"
#include "transfer-center.h"
#include "window.h"

#include <glib/gstdio.h>

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *description)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type) &&
      (!description || g_strcmp0 (gtk_button_get_label (GTK_BUTTON (root)), description) == 0 ||
       g_strcmp0 (gtk_widget_get_tooltip_text (root), description) == 0))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type, description);
      if (match)
        return match;
    }
  return NULL;
}

static void
click (GtkWidget *root, const char *description)
{
  GtkWidget *button = find_widget (root, GTK_TYPE_BUTTON, description);
  g_assert_nonnull (button);
  g_assert_true (gtk_widget_is_sensitive (button));
  gtk_widget_grab_focus (button);
  g_signal_emit_by_name (button, "clicked");
}

static void
spin (guint milliseconds)
{
  gint64 deadline = g_get_monotonic_time () + milliseconds * 1000;
  do
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  while (g_get_monotonic_time () < deadline);
}

static void
finish (void)
{
  gint64 deadline = g_get_monotonic_time () + 8 * G_TIME_SPAN_SECOND;
  while (operations_active_jobs ())
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      spin (5);
    }
  g_assert_null (gtk_widget_get_first_child (transfer_center_rows ()));
}

static void
enqueue (FilePanel *panel, GFile *dest, GFile *file, gboolean move)
{
  operations_copy_files_to (panel, dest, g_list_append (NULL, g_object_ref (file)), move);
}

static void
test_controls (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-transfer.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) dest = g_file_get_child (root, "destination");
  g_assert_true (g_file_make_directory (dest, NULL, NULL));
  g_autoptr(GFile) first = g_file_get_child (root, "first");
  g_autoptr(GFile) output = g_file_get_child (dest, "first");
  g_autoptr(GFile) second = g_file_get_child (root, "second");
  g_autoptr(GFile) copied = g_file_get_child (dest, "second");
  g_assert_true (g_file_set_contents (g_file_peek_path (first), "one", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (second), "two", -1, NULL));

  g_autoptr(AdwApplication) app = adw_application_new (
    "moushkov.vladimir.commander.tests", G_APPLICATION_NON_UNIQUE);
  g_assert_true (g_application_register (G_APPLICATION (app), NULL, NULL));
  GSettings *settings = commander_config_settings_for ("verify-copies");
  g_settings_set_boolean (settings, "verify-copies", TRUE);
  g_settings_set_string (settings, "last-dir-a", dir);
  g_settings_set_string (settings, "last-dir-b", dir);
  GtkWidget *window = commander_window_new (GTK_APPLICATION (app));
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 480);
  gtk_window_present (GTK_WINDOW (window));
  spin (200);
  FilePanel *panel = FILE_PANEL (find_widget (window, FILE_TYPE_PANEL, NULL));
  GtkWidget *rows = transfer_center_rows ();
  g_assert_nonnull (panel);

  enqueue (panel, dest, first, FALSE);
  GtkWidget *active = gtk_widget_get_first_child (rows);
  click (active, "Pause");
  gtk_window_close (GTK_WINDOW (window));
  spin (250);
  g_assert_true (gtk_widget_get_mapped (window));
  g_assert_true (transfer_center_has_focus ());
  g_assert_false (g_file_query_exists (output, NULL));

  /* Moving before copying removes the source. Whichever command runs
   * first wins, so the final state checks actual order as well as UI. */
  enqueue (panel, dest, second, FALSE);
  enqueue (panel, dest, second, TRUE);
  GtkWidget *copy = gtk_widget_get_next_sibling (active);
  GtkWidget *move = gtk_widget_get_next_sibling (copy);
  click (copy, "Move down in queue");
  g_assert_true (gtk_widget_get_next_sibling (active) == move);
  click (copy, "Move up in queue");
  g_assert_true (gtk_widget_get_next_sibling (active) == copy);
  click (move, "Move up in queue");
  g_assert_true (gtk_widget_get_next_sibling (active) == move);
  g_assert_cmpuint (operations_transfer_count (), ==, 3);
  click (active, "Resume");
  finish ();
  g_assert_true (g_file_query_exists (output, NULL));
  g_assert_true (g_file_query_exists (copied, NULL));
  g_assert_false (g_file_query_exists (second, NULL));

  /* Retry must use the captured destination, even after navigation. */
  g_assert_true (g_file_delete (copied, NULL, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (second), "retry", -1, NULL));
  file_panel_navigate (panel, root);
  click (window, "Retry");
  finish ();
  g_autofree char *contents = NULL;
  g_assert_true (g_file_get_contents (g_file_peek_path (copied), &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, "retry");
  g_autofree char *open = g_strconcat ("Open destination\n", g_file_peek_path (dest), NULL);
  click (window, open);
  spin (200);
  g_assert_true (g_file_equal (file_panel_get_location (panel), dest));

  /* Cancel must wake a paused worker without publishing the copy. */
  g_assert_true (g_file_delete (output, NULL, NULL));
  enqueue (panel, dest, first, FALSE);
  active = gtk_widget_get_first_child (rows);
  click (active, "Pause");
  spin (150);
  click (active, "Cancel");
  finish ();
  g_assert_false (g_file_query_exists (output, NULL));

  gtk_window_destroy (GTK_WINDOW (window));
  spin (50);
  g_assert_true (g_file_delete (first, NULL, NULL));
  g_assert_true (g_file_delete (second, NULL, NULL));
  g_assert_true (g_file_delete (copied, NULL, NULL));
  g_assert_true (g_file_delete (dest, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/transfers/controls", test_controls);
  return g_test_run ();
}
