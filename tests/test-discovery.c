#include "command-menu.h"
#include "config.h"
#include "duplicates.h"
#include "file-compare.h"
#include "viewer.h"
#include "window.h"

#include <glib/gstdio.h>
#include <unistd.h>

static void
test_duplicates (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-dupes.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) sub = g_file_get_child (root, "nested");
  g_assert_true (g_file_make_directory (sub, NULL, NULL));
  const char *names[] = { "a", "nested/b", "nested/c", "d", "e", ".hidden", "hard", "soft", "loop" };
  const char *content[] = { "abcd", "abcd", "dcba", "hi", "hi", "abcd" };
  g_auto(GStrv) paths = g_new0 (char *, G_N_ELEMENTS (names) + 1);
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    {
      paths[i] = g_build_filename (dir, names[i], NULL);
      if (i < G_N_ELEMENTS (content))
        g_assert_true (g_file_set_contents (paths[i], content[i], -1, NULL));
    }
  g_assert_cmpint (link (paths[0], paths[6]), ==, 0);
  g_assert_cmpint (symlink (paths[0], paths[7]), ==, 0);
  g_assert_cmpint (symlink (dir, paths[8]), ==, 0);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GError) error = NULL;
  gint n = 0;
  g_autoptr(DuplicateResults) hits = duplicates_scan (root, FALSE, &n, cancel, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (hits->n_groups, ==, 2);
  g_assert_cmpuint (hits->files->len, ==, 4);
  g_assert_cmpuint (hits->extra_bytes, ==, 6);
  g_assert_false (hits->limited);
  g_assert_cmpint (n, ==, 10);
  for (guint i = 0; i < hits->files->len; i++)
    {
      GFile *file = g_ptr_array_index (hits->files, i);
      g_assert_cmpstr (g_file_peek_path (file), !=, paths[2]);
      g_assert_cmpuint (g_array_index (hits->groups, guint, i), ==, 1 + i / 2);
    }
  g_autoptr(DuplicateResults) all = duplicates_scan (root, TRUE, NULL, cancel, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (all->files->len, ==, 5);
  g_assert_cmpuint (all->extra_bytes, ==, 10);
  g_cancellable_cancel (cancel);
  g_assert_null (duplicates_scan (root, TRUE, NULL, cancel, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    g_assert_cmpint (g_remove (paths[i]), ==, 0);
  g_assert_true (g_file_delete (sub, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *label)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type) &&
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
spin (guint milliseconds)
{
  gint64 deadline = g_get_monotonic_time () + 1000 * milliseconds;
  do
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  while (g_get_monotonic_time () < deadline);
}

#define AWAIT(condition) G_STMT_START { \
  gint64 end = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND; \
  while (!(condition) && g_get_monotonic_time () < end) spin (10); \
  g_assert_true (condition); \
} G_STMT_END

static void
test_workflow (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-discovery.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) a = g_file_get_child (root, "a.txt");
  g_autoptr(GFile) b = g_file_get_child (root, "b.txt");
  g_assert_true (g_file_set_contents (g_file_peek_path (a), "same", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (b), "same", -1, NULL));
  g_autoptr(AdwApplication) app = adw_application_new (
    "moushkov.vladimir.commander.discovery", G_APPLICATION_NON_UNIQUE);
  g_assert_true (g_application_register (G_APPLICATION (app), NULL, NULL));
  GSettings *settings = commander_config_settings_for ("auto-preview");
  g_settings_set_string (settings, "last-dir-a", dir);
  g_settings_set_string (settings, "last-dir-b", dir);
  g_settings_set_boolean (settings, "auto-preview", FALSE);
  GtkWidget *window = commander_window_new (GTK_APPLICATION (app));
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 480);
  gtk_window_present (GTK_WINDOW (window));
  FilePanel *panel = FILE_PANEL (find_widget (window, FILE_TYPE_PANEL, NULL));
  ViewerPane *viewer = VIEWER_PANE (find_widget (window, VIEWER_TYPE_PANE, NULL));
  AWAIT (file_panel_filter_count (panel) == 2);
  g_assert_true (gtk_widget_activate_action (window, "win.about", NULL));
  AdwDialog *about = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_true (ADW_IS_ABOUT_DIALOG (about));
  g_assert_cmpstr (adw_about_dialog_get_version (ADW_ABOUT_DIALOG (about)), ==, PROJECT_VERSION);
  adw_dialog_force_close (about);
  spin (300);
  g_assert_true (gtk_widget_activate_action (window, "win.shortcuts", NULL));
  AdwDialog *guide = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  AWAIT (GTK_IS_SCROLLED_WINDOW (adw_dialog_get_focus (guide)));
  g_assert_nonnull (find_widget (GTK_WIDGET (guide), ADW_TYPE_HEADER_BAR, NULL));
  adw_dialog_force_close (guide);
  spin (300);
  g_assert_true (gtk_widget_activate_action (window, "win.duplicates", NULL));
  AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (dialog);
  GtkWidget *open = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "_Open duplicates in tab");
  g_assert_nonnull (open);
  AWAIT (gtk_widget_get_visible (open));
  g_signal_emit_by_name (open, "clicked");
  AWAIT (file_panel_is_results (panel) && file_panel_filter_count (panel) == 2 &&
         !adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window)));
  file_panel_focus (panel);
  GtkSelectionModel *selection = file_panel_get_selection (panel);
  gtk_selection_model_select_item (selection, 0, TRUE);
  spin (320);
  g_assert_false (viewer_pane_is_open (viewer));
  g_assert_true (gtk_widget_activate_action (window, "win.auto-preview", NULL));
  gtk_selection_model_select_item (selection, 1, TRUE);
  AWAIT (viewer_pane_get_file (viewer) && g_file_equal (viewer_pane_get_file (viewer), b));
  g_assert_false (viewer_pane_has_focus (viewer));
  gtk_selection_model_select_item (selection, 0, TRUE);
  AWAIT (viewer_pane_get_file (viewer) && g_file_equal (viewer_pane_get_file (viewer), a));
  g_assert_true (gtk_widget_activate_action (window, "win.edit", NULL));
  AWAIT (viewer_pane_is_editable (viewer));
  file_panel_focus (panel);
  gtk_selection_model_select_item (selection, 1, TRUE);
  spin (350);
  g_assert_true (viewer_pane_is_editable (viewer));
  g_assert_true (g_file_equal (viewer_pane_get_file (viewer), a));
  g_assert_true (gtk_widget_activate_action (window, "win.auto-preview", NULL));
  viewer_pane_request_close (viewer, GTK_WINDOW (window), FALSE);
  g_assert_true (gtk_widget_activate_action (window, "win.hex", NULL));
  AWAIT (viewer_pane_get_file (viewer) && g_file_equal (viewer_pane_get_file (viewer), b));
  g_assert_false (viewer_pane_is_editable (viewer));

  g_autoptr(GFile) image = g_file_get_child (root, "red.png");
  g_autoptr(GFile) other = g_file_get_child (root, "blue.png");
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 24, 16);
  gdk_pixbuf_fill (pixels, 0xff0000ff);
  g_assert_true (gdk_pixbuf_save (pixels, g_file_peek_path (image), "png", NULL, NULL));
  gdk_pixbuf_fill (pixels, 0x0000ffff);
  g_assert_true (gdk_pixbuf_save (pixels, g_file_peek_path (other), "png", NULL, NULL));
  file_compare_show (window, image, other);
  dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (window));
  g_assert_nonnull (dialog);
  g_assert_cmpstr (adw_dialog_get_title (dialog), ==, "Compare images");
  ViewerPane *one = VIEWER_PANE (find_widget (GTK_WIDGET (dialog), VIEWER_TYPE_PANE, NULL));
  AWAIT (viewer_pane_get_file (one) && g_file_equal (viewer_pane_get_file (one), image));
  GtkWidget *side = gtk_widget_get_parent (GTK_WIDGET (one));
  ViewerPane *two = VIEWER_PANE (find_widget (gtk_widget_get_next_sibling (side), VIEWER_TYPE_PANE, NULL));
  AWAIT (viewer_pane_get_file (two) && g_file_equal (viewer_pane_get_file (two), other));
  adw_dialog_force_close (dialog);
  spin (300);
  gtk_window_destroy (GTK_WINDOW (window));
  spin (50);
  g_assert_true (g_file_delete (image, NULL, NULL));
  g_assert_true (g_file_delete (other, NULL, NULL));
  g_assert_true (g_file_delete (a, NULL, NULL));
  g_assert_true (g_file_delete (b, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static gboolean
menu_has_action (GMenuModel *menu, const char *action)
{
  for (int i = 0; i < g_menu_model_get_n_items (menu); i++)
    {
      g_autofree char *name = NULL;
      if (g_menu_model_get_item_attribute (menu, i, G_MENU_ATTRIBUTE_ACTION, "s", &name)
          && g_str_equal (name, action))
        return TRUE;
      g_autoptr(GMenuModel) section = g_menu_model_get_item_link (menu, i, G_MENU_LINK_SECTION);
      g_autoptr(GMenuModel) submenu = g_menu_model_get_item_link (menu, i, G_MENU_LINK_SUBMENU);
      if ((section && menu_has_action (section, action)) ||
          (submenu && menu_has_action (submenu, action)))
        return TRUE;
    }
  return FALSE;
}

static void
test_menus (void)
{
  g_autoptr(GtkWidget) bar = g_object_ref_sink (command_menu_bar_new ());
  g_autoptr(GtkWidget) compact = g_object_ref_sink (gtk_menu_button_new ());
  command_menu_refresh (bar, GTK_MENU_BUTTON (compact));
  const char *actions[] = { "win.auto-preview", "win.hex", "win.duplicates", "win.recent-files",
                            "win.about", "win.shortcuts", "win.connections", "win.checksums",
                            "win.disk-usage", "win.git-status", "win.file-tags" };
  for (guint i = 0; i < G_N_ELEMENTS (actions); i++)
    {
      GtkWidget *button = gtk_widget_get_first_child (bar);
      while (button && !menu_has_action (gtk_menu_button_get_menu_model (GTK_MENU_BUTTON (button)), actions[i]))
        button = gtk_widget_get_next_sibling (button);
      g_assert_nonnull (button);
      g_assert_true (menu_has_action (gtk_menu_button_get_menu_model (GTK_MENU_BUTTON (compact)), actions[i]));
    }
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/discovery/duplicates", test_duplicates);
  g_test_add_func ("/discovery/menus", test_menus);
  g_test_add_func ("/discovery/workflow", test_workflow);
  return g_test_run ();
}
