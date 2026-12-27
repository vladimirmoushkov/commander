#include "transfer-center.h"
#include <adwaita.h>

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *description)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type) &&
      (!description || g_strcmp0 (gtk_widget_get_tooltip_text (root), description) == 0))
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
test_visibility (void)
{
  GtkWidget *window = adw_window_new ();
  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *entry = gtk_entry_new ();
  GtkWidget *center = transfer_center_new ();
  GtkWidget *rows = transfer_center_rows ();
  g_assert_true (GTK_IS_BOX (rows));
  gtk_box_append (GTK_BOX (content), entry);
  gtk_box_append (GTK_BOX (content), center);
  adw_window_set_content (ADW_WINDOW (window), content);
  gtk_window_present (GTK_WINDOW (window));
  gtk_widget_grab_focus (entry);
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (window));
  g_assert_false (gtk_widget_get_visible (center));
  transfer_center_toggle ();
  g_assert_true (gtk_widget_is_visible (rows));
  g_assert_true (transfer_center_has_focus ());
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (find_widget (center, GTK_TYPE_SCROLLED_WINDOW, NULL));
  transfer_center_resize (480);
  int small = gtk_scrolled_window_get_max_content_height (scroll);
  transfer_center_resize (800);
  g_assert_cmpint (small, <, gtk_scrolled_window_get_max_content_height (scroll));
  transfer_center_toggle ();
  g_assert_false (gtk_widget_get_visible (center));
  g_assert_true (gtk_window_get_focus (GTK_WINDOW (window)) == focus);

  /* Short transfers don't shift the listing. Pauses and additional jobs
   * show immediately, preserving the original keyboard focus. */
  transfer_center_update (1, FALSE);
  g_assert_false (gtk_widget_get_visible (center));
  transfer_center_update (0, FALSE);
  transfer_center_update (1, TRUE);
  g_assert_true (gtk_widget_is_visible (rows));
  g_assert_false (transfer_center_has_focus ());
  GtkWidget *toggle = find_widget (center, GTK_TYPE_BUTTON, "Collapse transfers");
  g_assert_nonnull (toggle);
  GtkWidget *summary = find_widget (toggle, GTK_TYPE_LABEL, NULL);
  g_assert_nonnull (strstr (gtk_label_get_text (GTK_LABEL (summary)), "Paused"));
  g_signal_emit_by_name (toggle, "clicked");
  g_assert_true (gtk_widget_get_visible (center));
  g_assert_false (gtk_widget_is_visible (rows));
  transfer_center_update (0, FALSE);
  transfer_center_update (2, FALSE);
  g_assert_nonnull (strstr (gtk_label_get_text (GTK_LABEL (summary)), "1 queued"));
  g_assert_true (gtk_widget_is_visible (rows));
  transfer_center_show ();
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  GtkWidget *pause = gtk_button_new_with_label ("Pause");
  gtk_box_append (GTK_BOX (rows), row);
  gtk_box_append (GTK_BOX (row), pause);
  gtk_widget_grab_focus (pause);
  transfer_center_remove_row (row);
  g_assert_true (gtk_window_get_focus (GTK_WINDOW (window)) == toggle);
  transfer_center_update (0, FALSE);
  g_assert_true (gtk_widget_is_visible (rows));
  transfer_center_hide ();
  transfer_center_update (1, FALSE);
  gtk_window_destroy (GTK_WINDOW (window));
  g_assert_null (transfer_center_rows ());

  /* Destroying a window while the reveal timeout is pending must be safe. */
  window = adw_window_new ();
  center = transfer_center_new ();
  adw_window_set_content (ADW_WINDOW (window), center);
  transfer_center_update (1, FALSE);
  gint64 deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND * 2;
  while (!gtk_widget_get_visible (center))
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  gtk_window_destroy (GTK_WINDOW (window));
}

typedef struct
{
  guint opened, retried, destroyed;
} Counts;

static void
opened (GtkButton *button G_GNUC_UNUSED, Counts *counts)
{
  counts->opened++;
}

static void
retried (GtkButton *button G_GNUC_UNUSED, Counts *counts)
{
  counts->retried++;
}

static void
destroyed (gpointer data)
{
  Counts *counts = data;
  counts->destroyed++;
}

static void
test_results (void)
{
  Counts counts = { 0 };
  GtkWidget *window = adw_window_new ();
  GtkWidget *center = transfer_center_new ();
  adw_window_set_content (ADW_WINDOW (window), center);
  gtk_window_set_default_size (GTK_WINDOW (window), 320, 220);
  gtk_window_present (GTK_WINDOW (window));
  g_autoptr (GFile) folder = g_file_new_for_path ("/tmp");
  g_autofree char *path = g_strnfill (512, 'a');
  transfer_center_record (TRANSFER_FAILED, path, path, folder, G_CALLBACK (opened),
                          G_CALLBACK (retried), &counts, destroyed);
  g_assert_true (gtk_widget_get_visible (center));
  g_assert_false (gtk_widget_is_visible (transfer_center_rows ()));
  transfer_center_show ();
  int minimum;
  gtk_widget_measure (center, GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
  g_assert_cmpint (minimum, <=, 320);
  GtkWidget *open = find_widget (center, GTK_TYPE_BUTTON, "Open destination\n/tmp");
  g_assert_nonnull (open);
  GtkWidget *retry = gtk_widget_get_prev_sibling (open);
  g_assert_cmpstr (gtk_button_get_label (GTK_BUTTON (retry)), ==, "Retry");
  g_signal_emit_by_name (open, "clicked");
  g_signal_emit_by_name (retry, "clicked");
  g_assert_cmpuint (counts.opened, ==, 1);
  g_assert_cmpuint (counts.retried, ==, 1);
  g_assert_cmpuint (counts.destroyed, ==, 0);

  GtkWidget *more = find_widget (center, GTK_TYPE_BUTTON, "Show transfer details");
  g_signal_emit_by_name (more, "clicked");
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  GtkWidget *view = find_widget (GTK_WIDGET (dialog), GTK_TYPE_TEXT_VIEW, NULL);
  g_assert_false (gtk_text_view_get_editable (GTK_TEXT_VIEW (view)));
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));
  g_assert_cmpint (gtk_text_buffer_get_char_count (buffer), ==, 2 * 512 + 2);
  adw_dialog_force_close (dialog);

  for (int i = 0; i < 32; i++)
    transfer_center_record (TRANSFER_COMPLETED, "Copy", "Done", NULL, NULL, NULL,
                            &counts, destroyed);
  g_assert_cmpuint (counts.destroyed, ==, 1);
  GtkWidget *clear = find_widget (center, GTK_TYPE_BUTTON, "Clear recent transfers");
  g_signal_emit_by_name (clear, "clicked");
  g_assert_cmpuint (counts.destroyed, ==, 33);
  transfer_center_hide ();
  transfer_center_record (TRANSFER_SKIPPED, "Copy", "a.txt", NULL, NULL, NULL,
                          &counts, destroyed);
  g_assert_true (gtk_widget_get_visible (center));
  GtkWidget *dismiss = find_widget (center, GTK_TYPE_BUTTON, "Dismiss transfer summary");
  g_signal_emit_by_name (dismiss, "clicked");
  g_assert_false (gtk_widget_get_visible (center));
  g_assert_cmpuint (counts.destroyed, ==, 33);
  gtk_window_destroy (GTK_WINDOW (window));
  g_assert_cmpuint (counts.destroyed, ==, 34);
  transfer_center_record (TRANSFER_CANCELLED, "Move", "b.txt", NULL, NULL, NULL,
                          &counts, destroyed);
  g_assert_cmpuint (counts.destroyed, ==, 35);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  g_test_add_func ("/transfer-center/visibility", test_visibility);
  g_test_add_func ("/transfer-center/results", test_results);
  return g_test_run ();
}
