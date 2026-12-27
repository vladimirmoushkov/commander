#include "commands.h"
#include "config.h"
#include <adwaita.h>
#include "directory-model.h"
#include "file-compare.h"
#include "file-move-journal.h"
#include "operation-history.h"
#include "viewer.h"

#include <fcntl.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

static void
step_main_loop (gint64 deadline)
{
  g_assert_true (g_get_monotonic_time () < deadline);
  g_main_context_iteration (NULL, FALSE);
  g_usleep (1000);
}

static void
wait_for_editor (GtkWidget *save)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!gtk_widget_get_sensitive (save))
    step_main_loop (deadline);
}

static GtkWidget *
find_widget (GtkWidget *parent, GType type, const char *label)
{
  if (g_type_is_a (G_OBJECT_TYPE (parent), type) &&
      (label == NULL || g_strcmp0 (gtk_button_get_label (GTK_BUTTON (parent)),
                                  label) == 0))
    return parent;

  for (GtkWidget *child = gtk_widget_get_first_child (parent);
       child != NULL; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_widget (child, type, label);
      if (found != NULL)
        return found;
    }
  return NULL;
}

static void
assert_contents (const char *path, const char *expected)
{
  g_autofree char *contents = NULL;
  g_assert_true (g_file_get_contents (path, &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, expected);
}

static void
test_editor (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-editor-test.XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_autofree char *path = g_build_filename (dir, "document.txt", NULL);
  g_autofree char *other_path = g_build_filename (dir, "other.txt", NULL);
  g_assert_true (g_file_set_contents (path, "original", -1, NULL));
  g_assert_true (g_file_set_contents (other_path, "other", -1, NULL));
  g_autoptr(GFile) file = g_file_new_for_path (path);
  g_autoptr(GFile) other = g_file_new_for_path (other_path);

  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  ViewerPane *viewer = VIEWER_PANE (viewer_pane_new ());
  gtk_window_set_child (window, GTK_WIDGET (viewer));
  GtkWidget *view = find_widget (GTK_WIDGET (viewer), GTK_TYPE_TEXT_VIEW, NULL);
  GtkWidget *save = find_widget (GTK_WIDGET (viewer), GTK_TYPE_BUTTON, "Save");
  g_assert_nonnull (view);
  g_assert_nonnull (save);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));

  viewer_pane_show (viewer, window, other, TRUE);
  viewer_pane_show (viewer, window, file, TRUE);
  wait_for_editor (save);
  g_assert_true (g_file_equal (viewer_pane_get_file (viewer), file));
  gtk_text_buffer_set_text (buffer, "edited", -1);
  g_assert_true (viewer_pane_has_unsaved_changes (viewer));

  viewer_pane_request_close (viewer, window, FALSE);
  viewer_pane_show (viewer, window, other, FALSE);
  g_assert_true (viewer_pane_has_unsaved_changes (viewer));
  g_assert_true (g_file_equal (viewer_pane_get_file (viewer), file));
  assert_contents (path, "original");

  g_assert_true (gtk_widget_activate_action (view, "editor.save", NULL));
  gtk_text_buffer_set_text (buffer, "newer edit", -1);
  wait_for_editor (save);
  assert_contents (path, "edited");
  g_assert_true (viewer_pane_has_unsaved_changes (viewer));

  g_signal_emit_by_name (save, "clicked");
  wait_for_editor (save);
  assert_contents (path, "newer edit");
  g_assert_false (viewer_pane_has_unsaved_changes (viewer));

  g_usleep (2000);
  g_assert_true (g_file_set_contents (path, "external edit", -1, NULL));
  gtk_text_buffer_set_text (buffer, "unsaved editor text", -1);
  g_signal_emit_by_name (save, "clicked");
  wait_for_editor (save);
  assert_contents (path, "external edit");
  g_assert_true (viewer_pane_has_unsaved_changes (viewer));

  gtk_window_destroy (window);
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_assert_cmpint (g_unlink (other_path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
assert_selected_text (GtkTextBuffer *buffer, const char *expected)
{
  GtkTextIter start, end;
  g_assert_true (gtk_text_buffer_get_selection_bounds (buffer, &start, &end));
  g_autofree char *selected = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
  g_assert_cmpstr (selected, ==, expected);
}

static void
test_viewer_unicode_search (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-search-test.XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_autofree char *first_path = g_build_filename (dir, "first.txt", NULL);
  g_autofree char *second_path = g_build_filename (dir, "second.txt", NULL);
  g_assert_true (g_file_set_contents (first_path, "猫 x ÄPFEL et äpfel", -1, NULL));
  g_assert_true (g_file_set_contents (second_path, "äPFEL", -1, NULL));
  g_autoptr(GFile) first = g_file_new_for_path (first_path);
  g_autoptr(GFile) second = g_file_new_for_path (second_path);

  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  ViewerPane *viewer = VIEWER_PANE (viewer_pane_new ());
  gtk_window_set_child (window, GTK_WIDGET (viewer));
  GtkWidget *view = find_widget (GTK_WIDGET (viewer), GTK_TYPE_TEXT_VIEW, NULL);
  GtkWidget *save = find_widget (GTK_WIDGET (viewer), GTK_TYPE_BUTTON, "Save");
  GtkWidget *search = find_widget (GTK_WIDGET (viewer), GTK_TYPE_SEARCH_ENTRY, NULL);
  g_assert_nonnull (view);
  g_assert_nonnull (save);
  g_assert_nonnull (search);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));

  viewer_pane_show (viewer, window, first, TRUE);
  wait_for_editor (save);
  viewer_pane_open_search (viewer);
  gtk_editable_set_text (GTK_EDITABLE (search), "x");
  assert_selected_text (buffer, "x");
  gtk_editable_set_text (GTK_EDITABLE (search), "äpfel");
  assert_selected_text (buffer, "ÄPFEL");

  GtkTextTag *tag = gtk_text_tag_table_lookup (gtk_text_buffer_get_tag_table (buffer),
                                              "search-match");
  GtkTextIter second_match;
  gtk_text_buffer_get_iter_at_offset (buffer, &second_match, 13);
  g_assert_true (gtk_text_iter_starts_tag (&second_match, tag));

  viewer_pane_show (viewer, window, second, TRUE);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!g_file_equal (viewer_pane_get_file (viewer), second))
    step_main_loop (deadline);
  wait_for_editor (save);
  assert_selected_text (buffer, "äPFEL");

  gtk_text_buffer_insert_at_cursor (buffer, "prefix ", -1);
  gtk_text_buffer_get_iter_at_offset (buffer, &second_match, 7);
  g_assert_false (gtk_text_iter_has_tag (&second_match, tag));
  viewer_pane_open_search (viewer);
  assert_selected_text (buffer, "äPFEL");

  gtk_window_destroy (window);
  g_assert_cmpint (g_unlink (first_path), ==, 0);
  g_assert_cmpint (g_unlink (second_path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_compact_comparison (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-comparison-test.XXXXXX", NULL);
  g_autofree char *a = g_build_filename (dir, "first.txt", NULL);
  g_autofree char *b = g_build_filename (dir, "second.txt", NULL);
  g_autoptr (GString) text = g_string_new (NULL);
  for (int line = 1; line <= 2400; line++)
    g_string_append_printf (text, "%04d\n", line);
  g_assert_true (g_file_set_contents (a, text->str, text->len, NULL));
  g_string_replace (text, "2200", "changed", 1);
  g_assert_true (g_file_set_contents (b, text->str, text->len, NULL));
  g_autoptr (GFile) left = g_file_new_for_path (a);
  g_autoptr (GFile) right = g_file_new_for_path (b);

  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 540, 680);
  gtk_window_present (window);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (gtk_widget_get_width (GTK_WIDGET (window)) == 0)
    step_main_loop (deadline);
  file_compare_show (GTK_WIDGET (window), left, right);
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_nonnull (dialog);
  GtkWidget *view = find_widget (GTK_WIDGET (dialog), GTK_TYPE_TEXT_VIEW, NULL);
  g_assert_nonnull (view);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));
  /* The first file should span most of the dialog, with the other below. */
  while (!gtk_text_buffer_get_char_count (buffer) ||
         gtk_widget_get_width (view) <= gtk_widget_get_width (GTK_WIDGET (dialog)) * 3 / 4)
    step_main_loop (deadline);
  g_assert_cmpint (gtk_widget_get_height (view), >, 0);
  /* The first change must actually scroll into view after text layout. */
  for (;;)
    {
      GdkRectangle visible;
      GtkTextIter top, bottom;
      gtk_text_view_get_visible_rect (GTK_TEXT_VIEW (view), &visible);
      gtk_text_view_get_line_at_y (GTK_TEXT_VIEW (view), &top, visible.y, NULL);
      gtk_text_view_get_line_at_y (GTK_TEXT_VIEW (view), &bottom, visible.y + visible.height - 1, NULL);
      if (gtk_text_iter_get_line (&top) <= 2199 && gtk_text_iter_get_line (&bottom) >= 2199)
        break;
      step_main_loop (deadline);
    }
  gtk_window_destroy (window);
  g_assert_cmpint (g_unlink (a), ==, 0);
  g_assert_cmpint (g_unlink (b), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static gboolean fifo_rejected;

static void
capture_fifo_rejection (const char *message)
{
  if (g_str_has_prefix (message, "TEST-DIALOG: Cannot open file") &&
      g_strstr_len (message, -1, "Choose a regular file") != NULL)
    fifo_rejected = TRUE;
}

static void
test_viewer_rejects_fifo (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-viewer-test.XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_autofree char *path = g_build_filename (dir, "input.txt", NULL);
  g_assert_cmpint (mkfifo (path, 0600), ==, 0);
  g_autoptr(GFile) file = g_file_new_for_path (path);

  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  ViewerPane *viewer = VIEWER_PANE (viewer_pane_new ());
  gtk_window_set_child (window, GTK_WIDGET (viewer));
  fifo_rejected = FALSE;
  GPrintFunc previous_handler = g_set_print_handler (capture_fifo_rejection);
  viewer_pane_show (viewer, window, file, FALSE);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!fifo_rejected)
    step_main_loop (deadline);
  g_set_print_handler (previous_handler);
  g_assert_false (viewer_pane_is_open (viewer));
  g_assert_null (viewer_pane_get_file (viewer));

  gtk_window_destroy (window);
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

typedef struct
{
  const char *path;
  off_t size;
  gboolean grew;
  gboolean closed;
} GrowingPreview;

static void
grow_open_preview (ViewerPane *viewer, GrowingPreview *preview)
{
  (void) viewer;
  int fd = g_open (preview->path, O_WRONLY, 0);
  g_assert_cmpint (fd, >=, 0);
  /* The viewer has accepted the initial size but has yet to open its stream. */
  g_assert_cmpint (ftruncate (fd, preview->size), ==, 0);
  g_assert_cmpint (close (fd), ==, 0);
  preview->grew = TRUE;
}

static void
on_growing_preview_closed (ViewerPane *viewer, GrowingPreview *preview)
{
  (void) viewer;
  preview->closed = TRUE;
}

static void
test_viewer_caps_growing_file (gconstpointer filename)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-preview-limit.XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_autofree char *path = g_build_filename (dir, filename, NULL);
  g_assert_true (g_file_set_contents (path, "initial", -1, NULL));
  g_autoptr(GFile) file = g_file_new_for_path (path);

  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  ViewerPane *viewer = VIEWER_PANE (viewer_pane_new ());
  gtk_window_set_child (window, GTK_WIDGET (viewer));
  off_t limit = g_str_has_suffix (path, ".png") ? 64 * 1024 * 1024 : 10 * 1024 * 1024;
  GrowingPreview preview = { .path = path, .size = limit + 1 };
  g_signal_connect (viewer, "opened", G_CALLBACK (grow_open_preview), &preview);
  g_signal_connect (viewer, "closed", G_CALLBACK (on_growing_preview_closed), &preview);
  viewer_pane_show (viewer, window, file, FALSE);
  g_assert_false (preview.grew);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!preview.closed)
    step_main_loop (deadline);
  g_assert_true (preview.grew);
  g_assert_false (viewer_pane_is_open (viewer));

  gtk_window_destroy (window);
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
on_directory_loaded (DirectoryModel *model, guint *loads)
{
  (void) model;
  (*loads)++;
}

static void
wait_for_listing (guint *loads, guint expected)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (*loads < expected)
    step_main_loop (deadline);
}

static void
test_directory (void)
{
  g_autofree char *path = g_dir_make_tmp ("commander-directory-test.XXXXXX", NULL);
  g_assert_nonnull (path);
  g_autoptr(GFile) dir = g_file_new_for_path (path);
  g_autoptr(GFile) missing = g_file_get_child (dir, "missing");
  g_autofree char *entry = g_build_filename (path, "entry", NULL);
  g_autofree char *new_entry = g_build_filename (path, "new-entry", NULL);
  g_assert_true (g_file_set_contents (entry, "", 0, NULL));

  g_autoptr(DirectoryModel) model = directory_model_new ();
  guint loads = 0;
  g_signal_connect (model, "loaded", G_CALLBACK (on_directory_loaded), &loads);
  directory_model_set_location (model, dir);
  wait_for_listing (&loads, 1);
  g_assert_cmpuint (directory_model_get_n_entries (model), ==, 2);

  GtkSelectionModel *selection = directory_model_get_selection (model);
  g_assert_true (gtk_selection_model_select_item (selection, 1, TRUE));
  directory_model_reload (model);
  wait_for_listing (&loads, 2);
  g_assert_true (gtk_selection_model_is_selected (selection, 1));

  g_assert_true (g_file_set_contents (new_entry, "", 0, NULL));
  directory_model_refresh (model);
  wait_for_listing (&loads, 3);
  g_assert_cmpuint (directory_model_get_n_entries (model), ==, 3);

  directory_model_set_location (model, missing);
  wait_for_listing (&loads, 4);
  g_assert_nonnull (directory_model_get_error_message (model));
  g_assert_cmpuint (directory_model_get_n_entries (model), ==, 0);

  directory_model_set_location (model, missing);
  directory_model_reload (model);
  directory_model_set_location (model, dir);
  wait_for_listing (&loads, 5);
  g_assert_null (directory_model_get_error_message (model));
  g_assert_cmpuint (directory_model_get_n_entries (model), ==, 3);

  g_assert_cmpint (g_unlink (entry), ==, 0);
  g_assert_cmpint (g_unlink (new_entry), ==, 0);
  g_assert_cmpint (g_rmdir (path), ==, 0);
}

static void
test_rollback_preserves_occupied_name (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-rollback-test.XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_autofree char *source_path = g_build_filename (dir, "source", NULL);
  g_autofree char *staging_path = g_build_filename (dir, "staged", NULL);
  g_assert_true (g_file_set_contents (source_path, "original", -1, NULL));
  g_autoptr(GFile) source = g_file_new_for_path (source_path);
  g_autoptr(GFile) staged = g_file_new_for_path (staging_path);
  g_autoptr(FileMoveJournal) journal = file_move_journal_new ();
  g_autoptr(GError) error = NULL;
  g_assert_true (file_move_journal_move (journal, source, staged, &error));
  g_assert_no_error (error);

  g_assert_true (g_file_set_contents (source_path, "external file", -1, NULL));
  g_assert_false (file_move_journal_rollback (journal, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS);
  assert_contents (source_path, "external file");
  assert_contents (staging_path, "original");

  g_assert_cmpint (g_unlink (source_path), ==, 0);
  g_assert_cmpint (g_unlink (staging_path), ==, 0);

  g_clear_error (&error);
  g_clear_pointer (&journal, file_move_journal_free);
  journal = file_move_journal_new ();
  g_assert_true (file_move_journal_make_directory (journal, source, &error));
  g_assert_no_error (error);
  g_autofree char *child = g_build_filename (source_path, "external", NULL);
  g_assert_true (g_file_set_contents (child, "external nested file", -1, NULL));
  g_assert_false (file_move_journal_rollback (journal, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_EMPTY);
  assert_contents (child, "external nested file");
  g_assert_cmpint (g_unlink (child), ==, 0);
  g_assert_cmpint (g_rmdir (source_path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
undo_and_wait (GtkWindow *window)
{
  history_undo (window);
  g_assert_true (history_busy ());
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (history_busy ())
    step_main_loop (deadline);
}

static void
test_retry_partial_undo (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-undo-test.XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_autofree char *first_parent = g_build_filename (dir, "first", NULL);
  g_autofree char *second_parent = g_build_filename (dir, "second", NULL);
  g_assert_cmpint (g_mkdir (second_parent, 0500), ==, 0);
  if (g_access (second_parent, W_OK) == 0)
    {
      g_assert_cmpint (g_rmdir (second_parent), ==, 0);
      g_assert_cmpint (g_rmdir (dir), ==, 0);
      g_test_skip ("Test requires a user subject to directory write permissions");
      return;
    }
  g_assert_cmpint (g_mkdir (first_parent, 0700), ==, 0);

  g_autofree char *first_original = g_build_filename (first_parent, "a.txt", NULL);
  g_autofree char *second_original = g_build_filename (second_parent, "b.txt", NULL);
  g_autofree char *first_current = g_build_filename (dir, "a.txt", NULL);
  g_autofree char *second_current = g_build_filename (dir, "b.txt", NULL);
  g_assert_true (g_file_set_contents (first_current, "first", -1, NULL));
  g_assert_true (g_file_set_contents (second_current, "second", -1, NULL));

  g_autoptr(GFile) first_from = g_file_new_for_path (first_original);
  g_autoptr(GFile) second_from = g_file_new_for_path (second_original);
  g_autoptr(GFile) first_to = g_file_new_for_path (first_current);
  g_autoptr(GFile) second_to = g_file_new_for_path (second_current);
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  HistoryEntry *batch = NULL;
  history_record_transfer (&batch, first_from, first_to, TRUE, FALSE);
  history_record_transfer (&batch, second_from, second_to, TRUE, FALSE);
  history_finish (window, batch, "Move", NULL, "Completed");

  undo_and_wait (window);
  assert_contents (first_original, "first");
  assert_contents (second_current, "second");
  g_assert_false (g_file_test (first_current, G_FILE_TEST_EXISTS));
  g_assert_false (g_file_test (second_original, G_FILE_TEST_EXISTS));

  /* The remaining file still has to match its original snapshot. */
  g_assert_cmpint (g_chmod (second_parent, 0700), ==, 0);
  g_autofree char *backup = g_build_filename (dir, "backup.txt", NULL);
  g_assert_cmpint (g_rename (second_current, backup), ==, 0);
  g_assert_true (g_file_set_contents (second_current, "replacement", -1, NULL));
  undo_and_wait (window);
  assert_contents (second_current, "replacement");
  g_assert_false (g_file_test (second_original, G_FILE_TEST_EXISTS));
  g_assert_cmpint (g_rename (backup, second_current), ==, 0);

  undo_and_wait (window);
  assert_contents (first_original, "first");
  assert_contents (second_original, "second");
  g_assert_false (g_file_test (second_current, G_FILE_TEST_EXISTS));
  g_assert_null (history_undo_label (window));

  gtk_window_destroy (window);
  g_assert_cmpint (g_unlink (first_original), ==, 0);
  g_assert_cmpint (g_unlink (second_original), ==, 0);
  g_assert_cmpint (g_rmdir (first_parent), ==, 0);
  g_assert_cmpint (g_rmdir (second_parent), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
count_activation (GSimpleAction *action, GVariant *arg, guint *count)
{
  (void) action;
  (void) arg;
  (*count)++;
}

static void
test_palette (void)
{
  GtkWidget *window = adw_window_new ();
  g_autoptr (GSimpleActionGroup) actions = g_simple_action_group_new ();
  g_autoptr (GSimpleAction) tab = g_simple_action_new ("new-tab", NULL);
  g_autoptr (GSimpleAction) filter = g_simple_action_new ("filter", NULL);
  guint count = 0;
  g_signal_connect (filter, "activate", G_CALLBACK (count_activation), &count);
  g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (tab));
  g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (filter));
  gtk_widget_insert_action_group (window, "win", G_ACTION_GROUP (actions));
  gtk_window_present (GTK_WINDOW (window));
  commands_show (GTK_WINDOW (window), G_ACTION_GROUP (actions));
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  g_assert_nonnull (dialog);
  GtkWidget *entry = find_widget (dialog, GTK_TYPE_SEARCH_ENTRY, NULL);
  g_assert_nonnull (entry);
  gtk_editable_set_text (GTK_EDITABLE (entry), "no matches");
  g_signal_emit_by_name (entry, "activate");
  g_assert_cmpuint (count, ==, 0);
  gtk_editable_set_text (GTK_EDITABLE (entry), "FiLt");
  g_signal_emit_by_name (entry, "activate");
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (!count)
    step_main_loop (deadline);
  g_assert_cmpuint (count, ==, 1);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
capture_command (GSimpleAction *action, GVariant *arg, char **id)
{
  (void) action;
  g_assert_null (*id);
  *id = g_variant_dup_string (arg, NULL);
}

static void
test_saved_palette (void)
{
  GSettings *config = commander_config_settings_for ("custom-commands");
  GVariantBuilder entries;
  g_variant_builder_init (&entries, G_VARIANT_TYPE ("a(sss)"));
  g_variant_builder_add (&entries, "(sss)", "first", "First", "true");
  g_variant_builder_add (&entries, "(sss)", "second", "Second <x> & y", "true");
  g_assert_true (g_settings_set_value (config, "custom-commands", g_variant_builder_end (&entries)));
  GtkWidget *window = adw_window_new ();
  g_autoptr (GSimpleActionGroup) actions = g_simple_action_group_new ();
  g_autoptr (GSimpleAction) custom = g_simple_action_new ("custom-command", G_VARIANT_TYPE_STRING);
  g_autofree char *id = NULL;
  g_signal_connect (custom, "activate", G_CALLBACK (capture_command), &id);
  g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (custom));
  gtk_widget_insert_action_group (window, "win", G_ACTION_GROUP (actions));
  gtk_window_present (GTK_WINDOW (window));
  commands_show (GTK_WINDOW (window), G_ACTION_GROUP (actions));
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  GtkWidget *entry = find_widget (dialog, GTK_TYPE_SEARCH_ENTRY, NULL);
  gtk_editable_set_text (GTK_EDITABLE (entry), "second");
  g_assert_null (id);
  g_signal_emit_by_name (entry, "activate");
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (!id)
    step_main_loop (deadline);
  g_assert_cmpstr (id, ==, "second");
  gtk_window_destroy (GTK_WINDOW (window));
  g_settings_reset (config, "custom-commands");
}

static void
test_bindings (void)
{
  g_autoptr (GtkWidget) controls = g_object_ref_sink (commands_shortcut_settings ());
  GtkWidget *group = gtk_widget_get_last_child (controls);
  AdwComboRow *letter = ADW_COMBO_ROW (find_widget (group, ADW_TYPE_COMBO_ROW, NULL));
  AdwComboRow *choice = ADW_COMBO_ROW (gtk_widget_get_next_sibling (GTK_WIDGET (letter)));
  adw_combo_row_set_selected (letter, 'J' - 'B');
  adw_combo_row_set_selected (choice, 1);
  g_assert_cmpstr (commands_lookup (GDK_KEY_J, TRUE), ==, "new-tab");
  g_assert_null (commands_lookup (GDK_KEY_j, FALSE));
  g_assert_null (commands_lookup (GDK_KEY_A, TRUE));
  adw_combo_row_set_selected (letter, 0);
  g_assert_cmpuint (adw_combo_row_get_selected (choice), ==, 0);
  adw_combo_row_set_selected (letter, 'J' - 'B');
  g_assert_cmpuint (adw_combo_row_get_selected (choice), ==, 1);
  adw_combo_row_set_selected (choice, 0);
  g_assert_null (commands_lookup (GDK_KEY_J, TRUE));
  g_assert_cmpstr (commands_lookup (GDK_KEY_t, FALSE), ==, "new-tab");
}

static void
test_primary_binding (void)
{
  GtkWidget *window = adw_window_new ();
  GtkWidget *controls = commands_shortcut_settings ();
  adw_window_set_content (ADW_WINDOW (window), controls);
  gtk_window_present (GTK_WINDOW (window));
  GtkWidget *change = find_widget (controls, GTK_TYPE_BUTTON, "Change");
  GtkWidget *clear = gtk_widget_get_next_sibling (change);
  GtkWidget *reset = gtk_widget_get_next_sibling (clear);
  g_assert_false (gtk_widget_get_sensitive (reset));
  g_signal_emit_by_name (change, "clicked");

  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_true (ADW_IS_ALERT_DIALOG (dialog));
  GtkWidget *set = adw_dialog_get_default_widget (dialog);
  gint64 deadline = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;
  while (!gtk_widget_get_mapped (set))
    step_main_loop (deadline);
  g_autoptr (GListModel) controllers = gtk_widget_observe_controllers (GTK_WIDGET (dialog));
  gboolean recorded = FALSE;
  for (guint i = 0; i < g_list_model_get_n_items (controllers); i++)
    {
      g_autoptr (GtkEventController) keys = g_list_model_get_item (controllers, i);
      if (!GTK_IS_EVENT_CONTROLLER_KEY (keys) ||
          gtk_event_controller_get_propagation_phase (keys) != GTK_PHASE_CAPTURE)
        continue;
      gboolean handled = FALSE;
      g_signal_emit_by_name (keys, "key-pressed", GDK_KEY_F3, 0, 0, &handled);
      if (!handled)
        continue;
      g_assert_false (gtk_widget_get_sensitive (set));
      g_signal_emit_by_name (keys, "key-pressed", GDK_KEY_A, 0,
                             GDK_CONTROL_MASK | GDK_SHIFT_MASK, &handled);
      g_assert_false (gtk_widget_get_sensitive (set));
      g_signal_emit_by_name (keys, "key-pressed", GDK_KEY_q, 0, GDK_CONTROL_MASK, &handled);
      g_assert_false (gtk_widget_get_sensitive (set));
      g_signal_emit_by_name (keys, "key-pressed", GDK_KEY_j, 0, GDK_CONTROL_MASK, &handled);
      g_assert_true (gtk_widget_get_sensitive (set));
      g_signal_emit_by_name (set, "clicked");
      recorded = TRUE;
      break;
    }
  g_assert_true (recorded);
  while (!gtk_widget_get_sensitive (reset))
    step_main_loop (deadline);

  g_autoptr (GSimpleActionGroup) actions = g_simple_action_group_new ();
  g_autoptr (GSimpleAction) tab = g_simple_action_new ("new-tab", NULL);
  guint count = 0;
  g_signal_connect (tab, "activate", G_CALLBACK (count_activation), &count);
  g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (tab));
  GActionGroup *group = G_ACTION_GROUP (actions);
  g_assert_true (commands_dispatch (group, GDK_KEY_t, GDK_CONTROL_MASK));
  g_assert_cmpuint (count, ==, 0);
  g_assert_true (commands_dispatch (group, GDK_KEY_j, GDK_CONTROL_MASK));
  g_assert_cmpuint (count, ==, 1);
  g_signal_emit_by_name (clear, "clicked");
  g_assert_false (commands_dispatch (group, GDK_KEY_j, GDK_CONTROL_MASK));
  g_assert_true (commands_dispatch (group, GDK_KEY_t, GDK_CONTROL_MASK));
  g_autofree char *hint = commands_hint ("new-tab", "New tab");
  g_assert_cmpstr (hint, ==, "New tab");
  g_signal_emit_by_name (reset, "clicked");
  g_assert_false (commands_dispatch (group, GDK_KEY_t, GDK_CONTROL_MASK));
  g_assert_false (gtk_widget_get_sensitive (reset));
  gtk_window_destroy (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  g_test_add_func ("/commands/palette", test_palette);
  g_test_add_func ("/commands/saved-palette", test_saved_palette);
  g_test_add_func ("/commands/extra-bindings", test_bindings);
  g_test_add_func ("/commands/primary-binding", test_primary_binding);
  g_test_add_func ("/editor/dirty-state-and-save", test_editor);
  g_test_add_func ("/viewer/unicode-search", test_viewer_unicode_search);
  g_test_add_func ("/viewer/compact-comparison", test_compact_comparison);
  g_test_add_func ("/viewer/rejects-fifo", test_viewer_rejects_fifo);
  g_test_add_data_func ("/viewer/caps-growing-text", "preview.txt", test_viewer_caps_growing_file);
  g_test_add_data_func ("/viewer/caps-growing-image", "preview.png", test_viewer_caps_growing_file);
  g_test_add_func ("/directory/reload-and-errors", test_directory);
  g_test_add_func ("/files/rollback-preserves-occupied-name",
                   test_rollback_preserves_occupied_name);
  g_test_add_func ("/history/retry-partial-undo", test_retry_partial_undo);
  return g_test_run ();
}
