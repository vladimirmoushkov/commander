#include "config.h"
#include "file-grid.h"
#include "file-tags.h"
#include "git-status.h"

#include <adwaita.h>
#include <git2.h>

#define AWAIT(condition) G_STMT_START { \
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND; \
  while (!(condition) && g_get_monotonic_time () < deadline) \
    { g_main_context_iteration (NULL, FALSE); g_usleep (1000); } \
  g_assert_true (condition); \
} G_STMT_END

static void
write_fixture (GFile *root, const char *path, const char *contents)
{
  g_autoptr(GFile) file = g_file_resolve_relative_path (root, path);
  g_assert_true (g_file_set_contents (g_file_peek_path (file), contents, -1, NULL));
}

static void
remove_fixture (GFile *file)
{
  if (g_file_query_file_type (file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL) == G_FILE_TYPE_DIRECTORY)
    {
      g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
        file, "standard::name", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
      GFile *child;
      while (g_file_enumerator_iterate (en, NULL, &child, NULL, NULL) && child)
        remove_fixture (child);
    }
  g_assert_true (g_file_delete (file, NULL, NULL));
}

static void
create_repository (GFile *folder)
{
  git_repository *repo;
  git_index *index;
  git_oid tree_id, commit_id;
  git_tree *tree;
  git_signature *sig;
  g_assert_cmpint (git_repository_init (&repo, g_file_peek_path (folder), FALSE), ==, 0);
  g_assert_cmpint (git_repository_index (&index, repo), ==, 0);
  write_fixture (folder, ".gitignore", "*.log\ncache/\n");
  write_fixture (folder, "tracked", "old");
  g_assert_cmpint (git_index_add_bypath (index, "tracked"), ==, 0);
  g_assert_cmpint (git_index_write_tree (&tree_id, index), ==, 0);
  g_assert_cmpint (git_tree_lookup (&tree, repo, &tree_id), ==, 0);
  g_assert_cmpint (git_signature_now (&sig, "Tester", "fixture@example.org"), ==, 0);
  g_assert_cmpint (git_commit_create (&commit_id, repo, "HEAD", sig, sig, NULL,
                                      "Fixture", tree, 0, NULL), ==, 0);
  write_fixture (folder, "tracked", "modified");
  write_fixture (folder, "staged", "new");
  write_fixture (folder, "ignored.log", "log");
  write_fixture (folder, "a\nb.txt", "untracked");
  g_assert_cmpint (git_index_add_bypath (index, "staged"), ==, 0);
  g_assert_cmpint (git_index_write (index), ==, 0);
  git_index_free (index);
  git_signature_free (sig);
  git_tree_free (tree);
  git_repository_free (repo);
}

static void
test_git (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-git.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  create_repository (root);
  g_autoptr(GFile) sub = g_file_get_child (root, "nested [1]");
  g_autoptr(GFile) cache = g_file_get_child (root, "cache");
  g_autoptr(GFile) index = g_file_resolve_relative_path (root, ".git/index");
  g_autoptr(GBytes) before = g_file_load_bytes (index, NULL, NULL, NULL);
  g_assert_true (g_file_make_directory (sub, NULL, NULL));
  g_assert_true (g_file_make_directory (cache, NULL, NULL));
  write_fixture (cache, "object", "ignored directory");
  write_fixture (sub, "extra", "text");
  write_fixture (sub, "extra.log", "ignored");
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GHashTable) items = git_status_scan (root, cancel);
  g_assert_nonnull (items);
  g_assert_cmpstr (g_hash_table_lookup (items, "tracked"), ==, "Git modified");
  g_assert_cmpstr (g_hash_table_lookup (items, "staged"), ==, "Git staged");
  g_assert_cmpstr (g_hash_table_lookup (items, "ignored.log"), ==, "Git ignored");
  g_assert_cmpstr (g_hash_table_lookup (items, "a\nb.txt"), ==, "Git untracked");
  g_assert_cmpstr (g_hash_table_lookup (items, "nested [1]"), ==, "Git untracked");
  g_autoptr(GHashTable) nested = git_status_scan (sub, cancel);
  g_assert_nonnull (nested);
  g_assert_cmpstr (g_hash_table_lookup (nested, "extra"), ==, "Git untracked");
  g_assert_cmpstr (g_hash_table_lookup (nested, "extra.log"), ==, "Git ignored");
  g_autoptr(GHashTable) ignored = git_status_scan (cache, cancel);
  g_assert_nonnull (ignored);
  g_assert_cmpstr (g_hash_table_lookup (ignored, "object"), ==, "Git ignored");
  write_fixture (root, "staged", "modified after staging");
  g_autoptr(GHashTable) updated = git_status_scan (root, cancel);
  g_assert_cmpstr (g_hash_table_lookup (updated, "staged"), ==, "Git staged + unstaged");
  g_autoptr(GBytes) after = g_file_load_bytes (index, NULL, NULL, NULL);
  g_assert_true (g_bytes_equal (before, after));
  g_cancellable_cancel (cancel);
  g_assert_null (git_status_scan (root, cancel));
  remove_fixture (root);
}

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *text)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type))
    {
      if (!text)
        return root;
      if (GTK_IS_LABEL (root) && !g_strcmp0 (gtk_label_get_text (GTK_LABEL (root)), text))
        return root;
      if (GTK_IS_BUTTON (root) && !g_strcmp0 (gtk_button_get_label (GTK_BUTTON (root)), text))
        return root;
    }
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type, text);
      if (match)
        return match;
    }
  return NULL;
}

static void
test_ui (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-tags.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  create_repository (root);
  GSettings *settings = commander_config_settings_for ("git-status");
  g_assert_false (g_settings_get_boolean (settings, "git-status"));
  g_autoptr(DirectoryModel) model = directory_model_new ();
  FilePanel *panel = file_panel_new (model);
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 480);
  adw_window_set_content (ADW_WINDOW (window), GTK_WIDGET (panel));
  gtk_window_present (window);
  file_panel_navigate (panel, root);
  AWAIT (file_panel_filter_count (panel) == 4);
  GtkWidget *view = file_panel_get_view (panel);
  g_assert_null (find_widget (view, GTK_TYPE_LABEL, "Git staged"));
  g_settings_set_boolean (settings, "git-status", TRUE);
  AWAIT (find_widget (view, GTK_TYPE_LABEL, "Git staged") != NULL);

  file_panel_set_filter_text (panel, "ed");
  g_assert_cmpuint (file_panel_filter_count (panel), ==, 3);
  file_panel_select_all (panel);
  file_tags_show (panel);
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  g_assert_nonnull (dialog);
  GtkWidget *entry = find_widget (dialog, GTK_TYPE_ENTRY, NULL);
  GtkWidget *blue = find_widget (dialog, GTK_TYPE_LABEL, "● Blue");
  g_assert_nonnull (blue);
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (gtk_widget_get_parent (blue)), TRUE);
  gtk_editable_set_text (GTK_EDITABLE (entry), "Review & <todo>");
  GtkWidget *apply = find_widget (dialog, GTK_TYPE_BUTTON, "_Apply tag");
  g_signal_emit_by_name (apply, "clicked");
  AWAIT (!adw_window_get_visible_dialog (ADW_WINDOW (window)));
  g_autoptr(GHashTable) tags = file_tags_read ();
  g_assert_cmpuint (g_hash_table_size (tags), ==, 3);
  file_panel_set_filter_text (panel, "tag:");
  g_assert_cmpuint (file_panel_filter_count (panel), ==, 3);
  file_panel_set_filter_text (panel, "TAG:review");
  g_assert_cmpuint (file_panel_filter_count (panel), ==, 3);
  file_panel_set_filter_text (panel, "tag:blue");
  const char *caption = "● Blue: Review & <todo>  ·  Git modified";
  AWAIT (find_widget (view, GTK_TYPE_LABEL, caption) != NULL);
  for (FileView i = VIEW_COMPACT; i <= VIEW_THUMBNAILS; i++)
    {
      file_grid_apply (panel, i);
      AWAIT (find_widget (file_panel_get_view (panel), GTK_TYPE_LABEL, caption) != NULL);
    }
  g_settings_set_boolean (settings, "git-status", FALSE);
  AWAIT (find_widget (file_panel_get_view (panel), GTK_TYPE_LABEL, "● Blue: Review & <todo>") != NULL);

  /* A fresh load must restore tags before the active filter is applied.
   * Toggling Git during navigation must not leave a stale caption. */
  g_settings_set_boolean (settings, "git-status", TRUE);
  file_panel_new_tab (panel, root);
  g_settings_set_boolean (settings, "git-status", FALSE);
  AWAIT (file_panel_filter_count (panel) == 4);
  file_panel_set_filter_text (panel, "tag:blue");
  g_assert_cmpuint (file_panel_filter_count (panel), ==, 3);
  file_panel_cycle_tab (panel, -1);
  AWAIT (file_panel_filter_count (panel) == 3);
  AWAIT (find_widget (file_panel_get_view (panel), GTK_TYPE_LABEL, "● Blue: Review & <todo>") != NULL);
  file_panel_select_all (panel);
  file_tags_show (panel);
  dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  g_assert_nonnull (dialog);
  entry = find_widget (dialog, GTK_TYPE_ENTRY, NULL);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (entry)), ==, "Review & <todo>");
  GtkWidget *clear = find_widget (dialog, GTK_TYPE_BUTTON, "_Clear tag");
  g_signal_emit_by_name (clear, "clicked");
  AWAIT (!adw_window_get_visible_dialog (ADW_WINDOW (window)));
  g_assert_cmpuint (file_panel_filter_count (panel), ==, 0);
  g_autoptr(GHashTable) empty = file_tags_read ();
  g_assert_cmpuint (g_hash_table_size (empty), ==, 0);
  file_panel_set_filter_text (panel, "");
  g_assert_cmpuint (file_panel_filter_count (panel), ==, 4);
  g_settings_set_boolean (settings, "git-status", TRUE);
  g_settings_set_boolean (settings, "git-status", FALSE);
  gtk_window_destroy (window);
  remove_fixture (root);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  git_libgit2_init ();
  g_test_add_func ("/git/status", test_git);
  g_test_add_func ("/git/tags", test_ui);
  return g_test_run ();
}
