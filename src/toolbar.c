#include "toolbar.h"
#include "config.h"
#include "commands.h"

static const struct
{
  const char *name;
  const char *icon;
  const char *title;
} tools[] = {
  { "new-file", "document-new-symbolic", "New file" },
  { "mkdir", "folder-new-symbolic", "New folder" },
  { "refresh", "view-refresh-symbolic", "Refresh" },
  { "copy-path", "edit-copy-symbolic", "Copy path" },
  { "properties", "document-properties-symbolic", "Properties" },
  { "swap-panels", "object-flip-horizontal-symbolic", "Swap panels" },
  { "same-folder", "folder-open-symbolic", "Show current folder in both panels" },
  { "link-panels", "insert-link-symbolic", "Link navigation" },
  { "workspaces", "view-grid-symbolic", "Workspaces" },
  { "single-panel", "view-fullscreen-symbolic", "Single panel" },
  { "duplicate", "edit-copy-symbolic", "Duplicate" },
  { "show-hidden", "view-reveal-symbolic", "Show hidden files" },
  { "view-details", "view-list-symbolic", "Details" },
  { "view-compact", "view-more-horizontal-symbolic", "Compact" },
  { "view-thumbnails", "view-grid-symbolic", "Thumbnails" },
  { "trash", "user-trash-symbolic", "Open Trash" },
  { "connections", "network-server-symbolic", "Remote connections" },
  { "disk-usage", "drive-harddisk-symbolic", "Disk usage" },
  { "checksums", "emblem-ok-symbolic", "File checksums" },
  { "file-tags", "tag-symbolic", "File tags and colors" },
  { "palette", "system-run-symbolic", "Command palette" },
};

static char **fallback;

static char **
current_items (void)
{
  GSettings *settings = commander_config_settings_for ("toolbar-items");
  if (settings)
    return g_settings_get_strv (settings, "toolbar-items");
  if (fallback)
    return g_strdupv (fallback);
  return g_strsplit ("new-file mkdir refresh copy-path properties swap-panels same-folder link-panels workspaces", " ", -1);
}

static GtkWidget *
tool_button (const char *name, const char *icon, const char *title)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_focus_on_click (button, FALSE);
  g_autofree char *action = g_strconcat ("win.", name, NULL);
  gtk_actionable_set_action_name (GTK_ACTIONABLE (button), action);
  g_autofree char *hint = commands_hint (name, title);
  gtk_widget_set_tooltip_text (button, hint);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
  return button;
}

void
toolbar_refresh (GtkWidget *toolbar)
{
  GtkBox *box = g_object_get_data (G_OBJECT (toolbar), "buttons");
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (box))))
    gtk_box_remove (box, child);
  g_auto (GStrv) items = current_items ();
  for (guint i = 0; i < G_N_ELEMENTS (tools); i++)
    if (g_strv_contains ((const char *const *) items, tools[i].name))
      gtk_box_append (box, tool_button (tools[i].name, tools[i].icon, tools[i].title));
}

GtkWidget *
toolbar_new (void)
{
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_add_css_class (bar, "toolbar");
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
  gtk_widget_set_hexpand (scroll, TRUE);
  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 3);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), buttons);
  g_object_set_data (G_OBJECT (bar), "buttons", buttons);
  gtk_box_append (GTK_BOX (bar), scroll);
  gtk_box_append (GTK_BOX (bar), tool_button ("customize-toolbar", "emblem-system-symbolic", "Customize toolbar"));
  gtk_widget_set_visible (bar, FALSE);
  return bar;
}

static void
save_items (AdwSwitchRow *row, GParamSpec *spec G_GNUC_UNUSED, GtkWidget *toolbar)
{
  GList *rows = g_object_get_data (G_OBJECT (gtk_widget_get_ancestor (
    GTK_WIDGET (row), ADW_TYPE_PREFERENCES_DIALOG)), "items");
  const char *items[G_N_ELEMENTS (tools) + 1] = { NULL };
  guint n = 0;
  for (GList *l = rows; l; l = l->next)
    if (adw_switch_row_get_active (l->data))
      items[n++] = g_object_get_data (l->data, "id");
  GSettings *settings = commander_config_settings_for ("toolbar-items");
  if (settings)
    g_settings_set_strv (settings, "toolbar-items", items);
  else
    {
      g_strfreev (fallback);
      fallback = g_strdupv ((char **) items);
    }
  toolbar_refresh (toolbar);
}

void
toolbar_customize (GtkWidget *toolbar)
{
  AdwPreferencesDialog *dialog = ADW_PREFERENCES_DIALOG (adw_preferences_dialog_new ());
  adw_dialog_set_title (ADW_DIALOG (dialog), "Customize toolbar");
  AdwPreferencesPage *page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());
  adw_preferences_dialog_add (dialog, page);
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_page_add (page, group);
  g_auto (GStrv) items = current_items ();
  GList *rows = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (tools); i++)
    {
      AdwSwitchRow *row = ADW_SWITCH_ROW (adw_switch_row_new ());
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), tools[i].title);
      adw_action_row_add_prefix (ADW_ACTION_ROW (row), gtk_image_new_from_icon_name (tools[i].icon));
      adw_switch_row_set_active (row, g_strv_contains ((const char *const *) items, tools[i].name));
      adw_preferences_group_add (group, GTK_WIDGET (row));
      g_object_set_data (G_OBJECT (row), "id", (gpointer) tools[i].name);
      rows = g_list_prepend (rows, row);
      g_signal_connect_object (row, "notify::active", G_CALLBACK (save_items), toolbar, 0);
    }
  g_object_set_data_full (G_OBJECT (dialog), "items", g_list_reverse (rows), (GDestroyNotify) g_list_free);
  adw_dialog_present (ADW_DIALOG (dialog), toolbar);
}
