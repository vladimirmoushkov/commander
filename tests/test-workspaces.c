#include "config.h"
#include "toolbar.h"
#include "workspaces.h"

static GtkWidget *
find_widget (GtkWidget *root, GType type)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type);
      if (match)
        return match;
    }
  return NULL;
}

static GVariant *opened;

static void
load_workspace (GtkWindow *window G_GNUC_UNUSED, GVariant *state)
{
  opened = g_variant_ref (state);
}

static void
test_workspace (void)
{
  GSettings *settings = commander_config_settings_for ("workspaces");
  GtkWidget *window = adw_window_new ();
  gtk_window_present (GTK_WINDOW (window));
  GVariantDict dict;
  g_variant_dict_init (&dict, NULL);
  g_variant_dict_insert (&dict, "view", "u", 2);
  g_autoptr (GVariant) layout = g_variant_ref_sink (g_variant_dict_end (&dict));
  workspaces_save_session (layout);
  g_autoptr (GVariant) session = workspaces_last_session ();
  g_assert_true (g_variant_equal (layout, session));
  g_settings_set_boolean (settings, "restore-session", FALSE);
  workspaces_save_session (layout);
  g_assert_null (workspaces_last_session ());
  g_assert_null (g_settings_get_user_value (settings, "last-session"));
  g_settings_reset (settings, "restore-session");

  workspaces_show (GTK_WINDOW (window), layout, load_workspace);
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  GtkWidget *name = find_widget (dialog, GTK_TYPE_ENTRY);
  gtk_editable_set_text (GTK_EDITABLE (name), "  Work <1> & home  ");
  g_signal_emit_by_name (name, "activate");
  g_autoptr (GVariant) saved = g_settings_get_value (settings, "workspaces");
  g_autoptr (GVariant) value = g_variant_lookup_value (saved, "Work <1> & home", G_VARIANT_TYPE_VARDICT);
  g_assert_nonnull (value);
  g_assert_true (g_variant_equal (value, layout));
  GtkWidget *first = find_widget (dialog, ADW_TYPE_ACTION_ROW);
  g_assert_nonnull (first);
  gtk_editable_set_text (GTK_EDITABLE (name), "Work <1> & home");
  g_signal_emit_by_name (name, "activate");
  g_assert_true (find_widget (dialog, ADW_TYPE_ACTION_ROW) == first);
  g_signal_emit_by_name (first, "activated");
  gint64 deadline = g_get_monotonic_time () + 4 * G_TIME_SPAN_SECOND;
  while (!opened)
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_true (g_variant_equal (opened, layout));
  g_clear_pointer (&opened, g_variant_unref);
  workspaces_show (GTK_WINDOW (window), layout, load_workspace);
  dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  first = find_widget (dialog, ADW_TYPE_ACTION_ROW);
  g_signal_emit_by_name (find_widget (first, GTK_TYPE_BUTTON), "clicked");
  g_autoptr (GVariant) remaining = g_settings_get_value (settings, "workspaces");
  g_assert_cmpuint (g_variant_n_children (remaining), ==, 0);
  gtk_window_destroy (GTK_WINDOW (window));
}

static void
test_toolbar (void)
{
  GtkWidget *window = adw_window_new ();
  GtkWidget *bar = toolbar_new ();
  adw_window_set_content (ADW_WINDOW (window), bar);
  gtk_widget_set_visible (bar, TRUE);
  toolbar_refresh (bar);
  gtk_window_present (GTK_WINDOW (window));
  toolbar_customize (bar);
  GtkWidget *dialog = GTK_WIDGET (adw_window_get_visible_dialog (ADW_WINDOW (window)));
  AdwSwitchRow *row = ADW_SWITCH_ROW (find_widget (dialog, ADW_TYPE_SWITCH_ROW));
  g_assert_nonnull (row);
  adw_switch_row_set_active (row, FALSE);
  GSettings *settings = commander_config_settings_for ("toolbar-items");
  g_auto (GStrv) items = g_settings_get_strv (settings, "toolbar-items");
  g_assert_false (g_strv_contains ((const char *const *) items, "new-file"));
  g_assert_true (g_strv_contains ((const char *const *) items, "properties"));
  gtk_window_destroy (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/workspace/dialog", test_workspace);
  g_test_add_func ("/workspace/toolbar", test_toolbar);
  return g_test_run ();
}
