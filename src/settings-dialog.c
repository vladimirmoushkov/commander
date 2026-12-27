#include "settings-dialog.h"

#include "appearance.h"
#include "commands.h"
#include "config.h"
#include "preferences-file.h"
#include "custom-commands.h"

struct _SettingsDialog
{
  AdwPreferencesDialog parent_instance;
  AdwSwitchRow *hidden_switch;
};

G_DEFINE_FINAL_TYPE (SettingsDialog, settings_dialog, ADW_TYPE_PREFERENCES_DIALOG)

static guint show_hidden_changed;

static void
on_overwrite_toggled (AdwSwitchRow *row, GParamSpec *spec, gpointer data)
{
  (void) spec;
  (void) data;
  commander_config_set_confirm_overwrite (adw_switch_row_get_active (row));
}

static void
on_delete_toggled (AdwSwitchRow *row, GParamSpec *spec, gpointer data)
{
  (void) spec;
  (void) data;
  commander_config_set_confirm_delete (adw_switch_row_get_active (row));
}

static void
on_hidden_toggled (AdwSwitchRow *row, GParamSpec *spec, gpointer data)
{
  (void) spec;
  gboolean active = adw_switch_row_get_active (row);
  commander_config_set_show_hidden (active);
  g_signal_emit (data, show_hidden_changed, 0, active);
}

static AdwSwitchRow *
add_switch (SettingsDialog *self, AdwPreferencesGroup *group, const char *title,
            gboolean active, GCallback toggled)
{
  AdwSwitchRow *row = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_switch_row_set_active (row, active);
  g_signal_connect_object (row, "notify::active", toggled, self, 0);
  adw_preferences_group_add (group, GTK_WIDGET (row));
  return row;
}

static AdwPreferencesPage *
add_page (SettingsDialog *self, const char *name, const char *title,
          const char *icon, gboolean persistent)
{
  AdwPreferencesPage *page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());
  adw_preferences_page_set_name (page, name);
  adw_preferences_page_set_title (page, title);
  adw_preferences_page_set_icon_name (page, icon);
  if (!persistent)
    adw_preferences_page_set_description (page,
      "Some changes will last only until you quit. The installed settings schema is missing or outdated.");
  adw_preferences_dialog_add (ADW_PREFERENCES_DIALOG (self), page);
  return page;
}

static void
forget_searches (AdwSwitchRow *row, GParamSpec *spec G_GNUC_UNUSED, gpointer data G_GNUC_UNUSED)
{
  GSettings *settings = commander_config_settings_for ("search-history");
  if (settings && !adw_switch_row_get_active (row))
    g_settings_reset (settings, "search-history");
}

static AdwSwitchRow *
add_preference (AdwPreferencesGroup *group, const char *title, const char *key)
{
  AdwSwitchRow *row = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  GSettings *settings = commander_config_settings_for (key);
  if (settings)
    g_settings_bind (settings, key, row, "active", G_SETTINGS_BIND_DEFAULT);
  else
    {
      gtk_widget_set_sensitive (GTK_WIDGET (row), FALSE);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), "Requires the updated settings schema");
    }
  adw_preferences_group_add (group, GTK_WIDGET (row));
  return row;
}

static void
settings_dialog_init (SettingsDialog *self)
{
  adw_dialog_set_title (ADW_DIALOG (self), "Settings");
  adw_preferences_dialog_set_search_enabled (ADW_PREFERENCES_DIALOG (self), FALSE);

  AdwPreferencesPage *page = add_page (self, "general", "General", "preferences-system-symbolic",
    commander_config_settings_for ("color-scheme") && commander_config_settings_for ("row-density"));
  adw_preferences_page_add (page, ADW_PREFERENCES_GROUP (appearance_settings ()));

  AdwPreferencesGroup *files = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (files, "Files");
  self->hidden_switch = add_switch (self, files, "Show hidden files",
                                    commander_config_get_show_hidden (),
                                    G_CALLBACK (on_hidden_toggled));
  add_switch (self, files, "Ask before overwriting files",
              commander_config_get_confirm_overwrite (), G_CALLBACK (on_overwrite_toggled));
  add_preference (files, "Verify file contents after copying", "verify-copies");
  add_switch (self, files, "Ask before moving files to Trash",
              commander_config_get_confirm_delete (), G_CALLBACK (on_delete_toggled));
  add_preference (files, "Double-click opens files like Enter", "double-click-open");
  add_preference (files, "Restore tabs and panel layout on startup", "restore-session");
  add_preference (files, "Show Git status in local repositories", "git-status");
  adw_preferences_page_add (page, files);

  AdwPreferencesGroup *search = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (search, "Search and preview");
  add_preference (search, "Automatically preview the selected file", "auto-preview");
  AdwSwitchRow *remember = add_preference (search, "Save recent search criteria across sessions",
                                           "remember-searches");
  g_signal_connect (remember, "notify::active", G_CALLBACK (forget_searches), NULL);
  adw_preferences_page_add (page, search);
  adw_preferences_page_add (page, preferences_file_group ());

  page = add_page (self, "commands", "Commands", "utilities-terminal-symbolic",
                   commander_config_settings_for ("custom-commands") != NULL);
  adw_preferences_page_add (page, ADW_PREFERENCES_GROUP (custom_commands_settings ()));

  page = add_page (self, "shortcuts", "Shortcuts", "preferences-desktop-keyboard-shortcuts-symbolic",
                   commander_config_settings_for ("panel-shortcuts") != NULL);
  AdwPreferencesGroup *shortcuts = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_add (shortcuts, commands_shortcut_settings ());
  adw_preferences_page_add (page, shortcuts);
}

static void
settings_dialog_class_init (SettingsDialogClass *klass)
{
  show_hidden_changed =
    g_signal_new ("show-hidden-changed", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
                  G_TYPE_BOOLEAN);
}

SettingsDialog *
settings_dialog_open (GtkWindow *parent)
{
  g_return_val_if_fail (GTK_IS_WINDOW (parent), NULL);
  SettingsDialog *dialog = g_object_new (COMMANDER_TYPE_SETTINGS_DIALOG, NULL);
  g_object_ref_sink (dialog);
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (parent));
  return dialog;
}

void
settings_dialog_set_show_hidden (SettingsDialog *self, gboolean value)
{
  g_return_if_fail (COMMANDER_IS_SETTINGS_DIALOG (self));
  adw_switch_row_set_active (self->hidden_switch, value);
}
