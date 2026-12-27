#include "dialogs.h"
#include "viewer.h"

#include <glib/gstdio.h>

/* Exercise the real alert and its nested read-only views. Keep ticking
 * the main loop while waiting for asynchronous file reads and layout. */
#define WAIT_FOR(condition) G_STMT_START {                                 \
    gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;     \
    while (!(condition) && g_get_monotonic_time () < deadline)             \
      {                                                                    \
        g_main_context_iteration (NULL, FALSE);                            \
        g_usleep (1000);                                                   \
      }                                                                    \
    g_assert_true (condition);                                             \
  } G_STMT_END

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *label)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE (root, type) &&
      (!label || g_strcmp0 (gtk_button_get_label (GTK_BUTTON (root)), label) == 0))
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

static void
decision (ConflictAction action, gboolean all, const char *name, gboolean backup, gpointer data)
{
  g_assert_cmpint (action, ==, CONFLICT_RENAME);
  g_assert_cmpstr (name, ==, "other.txt");
  g_assert_false (all);
  g_assert_false (backup);
  *(gboolean *) data = TRUE;
}

static void
test_conflict_preview (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-conflict-preview.XXXXXX", NULL);
  g_autoptr(GFile) folder = g_file_new_for_path (dir);
  g_autoptr(GFile) incoming = g_file_get_child (folder, "new.txt");
  g_autoptr(GFile) existing = g_file_get_child (folder, "old.txt");
  GFile *files[] = { incoming, existing };
  const char *contents[] = { "Incoming text", "Existing text" };
  for (guint i = 0; i < G_N_ELEMENTS (files); i++)
    g_assert_true (g_file_replace_contents (files[i], contents[i], strlen (contents[i]),
                                            NULL, FALSE, 0, NULL, NULL, NULL));
  g_autoptr(GFileInfo) a = g_file_query_info (incoming, "standard::*,time::*", 0, NULL, NULL);
  g_autoptr(GFileInfo) b = g_file_query_info (existing, "standard::*,time::*", 0, NULL, NULL);
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 480);
  gtk_window_present (window);
  gboolean renamed = FALSE;
  g_autoptr(GCancellable) token = g_cancellable_new ();
  /* The worker already rejected a name that another job has reserved. */
  g_object_set_data_full (G_OBJECT (a), "commander-name-conflict", g_strdup ("reserved.txt"), g_free);
  dialogs_transfer_conflict (window, CONFLICT_FILES, incoming, a, existing, b, 1, token,
                             decision, &renamed);
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  GtkWidget *box = adw_alert_dialog_get_extra_child (alert);
  GtkEditable *entry = GTK_EDITABLE (find_widget (box, GTK_TYPE_ENTRY, NULL));
  g_assert_cmpstr (gtk_editable_get_text (entry), ==, "reserved.txt");
  g_assert_false (adw_alert_dialog_get_response_enabled (alert, "keep-both"));
  gtk_editable_set_text (entry, "");
  g_assert_true (adw_alert_dialog_get_response_enabled (alert, "replace"));
  GtkWidget *compare = find_widget (box, GTK_TYPE_BUTTON, "Compare Con_tents");
  g_assert_nonnull (compare);
  g_signal_emit_by_name (compare, "clicked");
  WAIT_FOR (g_str_equal (gtk_button_get_label (GTK_BUTTON (compare)), "Different contents"));

  GtkWidget *both = find_widget (box, GTK_TYPE_BUTTON, "_Preview Both");
  g_assert_nonnull (both);
  g_signal_emit_by_name (both, "clicked");
  AdwDialog *preview = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_cmpstr (adw_dialog_get_title (preview), ==, "Preview both files");
  GtkWidget *pane = find_widget (GTK_WIDGET (preview), VIEWER_TYPE_PANE, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (files); i++)
    {
      g_assert_true (VIEWER_IS_PANE (pane));
      GtkTextView *view = GTK_TEXT_VIEW (find_widget (pane, GTK_TYPE_TEXT_VIEW, NULL));
      GtkTextBuffer *buffer = gtk_text_view_get_buffer (view);
      WAIT_FOR (gtk_text_buffer_get_char_count (buffer) > 0 && gtk_widget_get_height (pane) > 0);
      g_assert_false (gtk_text_view_get_editable (view));
      g_autofree char *text = NULL;
      g_object_get (buffer, "text", &text, NULL);
      g_assert_cmpstr (text, ==, contents[i]);
      pane = gtk_widget_get_next_sibling (pane);
    }
  adw_dialog_force_close (preview);
  WAIT_FOR (adw_window_get_visible_dialog (ADW_WINDOW (window)) == ADW_DIALOG (alert));

  gtk_editable_set_text (entry, "../outside");
  g_assert_false (adw_alert_dialog_get_response_enabled (alert, "keep-both"));
  gtk_editable_set_text (entry, "other.txt");
  g_assert_true (adw_alert_dialog_get_response_enabled (alert, "keep-both"));
  g_assert_false (adw_alert_dialog_get_response_enabled (alert, "replace"));
  adw_alert_dialog_set_close_response (alert, "keep-both");
  adw_dialog_force_close (ADW_DIALOG (alert));
  WAIT_FOR (renamed);
  gtk_window_destroy (window);
  g_assert_true (g_file_delete (incoming, NULL, NULL));
  g_assert_true (g_file_delete (existing, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_unsetenv ("COMMANDER_TEST_CONFIRM");
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  g_test_add_func ("/conflict/preview", test_conflict_preview);
  return g_test_run ();
}
