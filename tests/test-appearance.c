#include "appearance.h"
#include "config.h"
#include "dialogs.h"
#include "panel.h"
#include "viewer.h"

#include <adwaita.h>
#include <glib/gstdio.h>
#include <gtksourceview/gtksource.h>
#include <vte/vte.h>

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *name)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type) &&
      (!name || g_str_equal (name, ADW_IS_COMBO_ROW (root)
          ? adw_preferences_row_get_title (ADW_PREFERENCES_ROW (root))
          : gtk_widget_get_css_name (root))))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type, name);
      if (match)
        return match;
    }
  return NULL;
}

static void
step (gint64 deadline)
{
  g_assert_true (g_get_monotonic_time () < deadline);
  g_main_context_iteration (NULL, FALSE);
  g_usleep (1000);
}

static void
test_scheme (void)
{
  GSettings *settings = commander_config_settings_for ("color-scheme");
  g_assert_nonnull (settings);
  g_settings_set_string (settings, "color-scheme", "dark");
  appearance_init ();
  AdwStyleManager *style = adw_style_manager_get_default ();
  g_assert_true (adw_style_manager_get_dark (style));
  g_autoptr(GtkWidget) controls = g_object_ref_sink (appearance_settings ());
  AdwComboRow *scheme = ADW_COMBO_ROW (find_widget (controls, ADW_TYPE_COMBO_ROW, "Color scheme"));
  g_assert_cmpuint (adw_combo_row_get_selected (scheme), ==, 2);

  g_autofree char *dir = g_dir_make_tmp ("commander-theme.XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "source.c", NULL);
  g_assert_true (g_file_set_contents (path, "int main () {}", -1, NULL));
  g_autoptr(GFile) file = g_file_new_for_path (path);
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  GtkWidget *viewer = viewer_pane_new ();
  gtk_window_set_child (window, viewer);
  GtkWidget *editor = find_widget (viewer, GTK_SOURCE_TYPE_VIEW, NULL);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (editor));
  viewer_pane_show (VIEWER_PANE (viewer), window, file, TRUE);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!gtk_text_buffer_get_char_count (buffer))
    step (deadline);
  gtk_text_buffer_set_text (buffer, "unsaved", -1);
  GtkSourceStyleScheme *dark = gtk_source_buffer_get_style_scheme (GTK_SOURCE_BUFFER (buffer));
  adw_combo_row_set_selected (scheme, 1);
  g_assert_false (adw_style_manager_get_dark (style));
  g_autofree char *value = g_settings_get_string (settings, "color-scheme");
  g_assert_cmpstr (value, ==, "light");
  if (dark)
    g_assert_true (gtk_source_buffer_get_style_scheme (GTK_SOURCE_BUFFER (buffer)) != dark);
  g_assert_true (viewer_pane_has_unsaved_changes (VIEWER_PANE (viewer)));
  g_assert_cmpint (gtk_text_buffer_get_char_count (buffer), ==, 7);
  gtk_window_destroy (window);
  g_settings_reset (settings, "color-scheme");
  g_assert_cmpuint (adw_combo_row_get_selected (scheme), ==, 0);
  g_assert_cmpint (adw_style_manager_get_color_scheme (style), ==, ADW_COLOR_SCHEME_DEFAULT);
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

/* Measure actual rows after GTK's next layout pass. */
static int
wait_for_row (FilePanel *panel, int previous)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  for (;;)
    {
      GtkWidget *row = find_widget (file_panel_get_view (panel), GTK_TYPE_WIDGET, "row");
      int height = row ? gtk_widget_get_height (row) : 0;
      if (height > 0 && height != previous)
        return height;
      step (deadline);
    }
}

static void
test_overflow_tooltip (void)
{
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  GtkWidget *label = gtk_label_new ("Ready");
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  dialogs_enable_overflow_tooltip (label);
  gtk_window_set_child (window, label);
  gtk_window_set_default_size (window, 150, 60);
  gtk_window_present (window);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (gtk_widget_get_width (label) == 0)
    step (deadline);

  g_autoptr (GtkTooltip) tooltip = g_object_new (GTK_TYPE_TOOLTIP, NULL);
  gboolean show = FALSE;
  g_signal_emit_by_name (label, "query-tooltip", 0, 0, FALSE, tooltip, &show);
  g_assert_false (show);
  gtk_label_set_text (GTK_LABEL (label), "A folder name that cannot fit in a narrow window");
  while (!pango_layout_is_ellipsized (gtk_label_get_layout (GTK_LABEL (label))))
    step (deadline);
  g_signal_emit_by_name (label, "query-tooltip", 0, 0, FALSE, tooltip, &show);
  g_assert_true (show);
  gtk_window_destroy (window);
}

static void
test_panels (void)
{
  appearance_init ();
  GSettings *settings = commander_config_settings_for ("row-density");
  g_assert_nonnull (settings);
  g_autoptr(GtkWidget) controls = g_object_ref_sink (appearance_settings ());
  AdwComboRow *density = ADW_COMBO_ROW (find_widget (controls, ADW_TYPE_COMBO_ROW, "File list density"));
  g_assert_cmpuint (adw_combo_row_get_selected (density), ==, 1);
  g_autofree char *dir = g_dir_make_tmp ("commander-density.XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "file", NULL);
  g_assert_true (g_file_set_contents (path, "", -1, NULL));
  g_autoptr(GFile) folder = g_file_new_for_path (dir);
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_window_set_child (window, box);
  FilePanel *panels[2];
  for (guint i = 0; i < G_N_ELEMENTS (panels); i++)
    {
      g_autoptr(DirectoryModel) model = directory_model_new ();
      panels[i] = file_panel_new (model);
      gtk_box_append (GTK_BOX (box), GTK_WIDGET (panels[i]));
      gtk_box_append (GTK_BOX (box), file_panel_get_terminal_area (panels[i]));
      file_panel_navigate (panels[i], folder);
    }
  gtk_window_present (window);
  int normal = wait_for_row (panels[0], 0);
  for (guint i = 0; i < G_N_ELEMENTS (panels); i++)
    {
      g_assert_cmpint (wait_for_row (panels[i], 0), ==, normal);
      file_panel_select_all (panels[i]);
    }
  adw_combo_row_set_selected (density, 0);
  int compact = wait_for_row (panels[0], normal);
  g_assert_cmpint (compact, <, normal);
  g_assert_cmpint (wait_for_row (panels[1], normal), ==, compact);
  g_autofree char *value = g_settings_get_string (settings, "row-density");
  g_assert_cmpstr (value, ==, "compact");
  g_settings_set_string (settings, "row-density", "comfortable");
  g_assert_cmpuint (adw_combo_row_get_selected (density), ==, 2);
  int comfortable = wait_for_row (panels[1], compact);
  g_assert_cmpint (comfortable, >, normal);
  g_test_message ("File row heights %d, %d, %d", compact, normal, comfortable);
  g_settings_reset (settings, "row-density");
  g_assert_cmpint (wait_for_row (panels[1], comfortable), ==, normal);
  for (guint i = 0; i < G_N_ELEMENTS (panels); i++)
    g_assert_cmpuint (file_panel_count_selected (panels[i]), ==, 1);

  VteTerminal *term = VTE_TERMINAL (file_panel_get_terminal (panels[0]));
  GdkRGBA bg;
  g_settings_set_string (settings, "color-scheme", "dark");
  vte_terminal_get_color_background_for_draw (term, &bg);
  g_assert_cmpfloat (bg.red, <, 0.3);
  g_settings_set_string (settings, "color-scheme", "light");
  vte_terminal_get_color_background_for_draw (term, &bg);
  g_assert_cmpfloat (bg.red, >, 0.7);
  gtk_window_destroy (window);
  g_settings_reset (settings, "color-scheme");
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  g_test_add_func ("/appearance/scheme", test_scheme);
  g_test_add_func ("/appearance/panels", test_panels);
  g_test_add_func ("/appearance/overflow-tooltip", test_overflow_tooltip);
  return g_test_run ();
}
