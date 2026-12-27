#include "commands.h"
#include "config.h"
#include "custom-commands.h"

#include <adwaita.h>

typedef struct
{
  const char *name;
  const char *label;
  const char *accel;
  guint ctrl_key;
} Command;

/* The last field is for plain Ctrl bindings handled by commands_lookup.
 * Context-sensitive defaults stay with the focus checks in window.c. */
/* Let commands_dispatch handle these defaults without a fixed window binding. */
#define PANEL_KEY GDK_KEY_VoidSymbol
static const Command commands[] = {
  { "new-tab", "New tab", "<Control>t", GDK_KEY_t },
  { "close-tab", "Close tab", "<Control>w", 0 },
  { "next-tab", "Next tab", "<Control>Page_Down", GDK_KEY_Page_Down },
  { "previous-tab", "Previous tab", "<Control>Page_Up", GDK_KEY_Page_Up },
  { "search-files", "Find files in subfolders", "<Control>f", 0 },
  { "recent-files", "Recently modified files", "", 0 },
  { "connections", "Remote connections", "", 0 },
  { "disk-usage", "Disk usage", "", 0 },
  { "checksums", "File checksums", "", 0 },
  { "file-tags", "File tags and colors", "", 0 },
  { "git-status", "Show Git status", "", 0 },
  { "duplicates", "Find duplicate files", "", 0 },
  { "reveal-result", "Open containing folder", "", 0 },
  { "auto-preview", "Automatic preview", "", 0 },
  { "hex", "Hex viewer", "", 0 },
  { "sync", "Compare and sync folders", "<Control>e", GDK_KEY_e },
  { "compare-files", "Compare files side by side", "<Shift>F3", 0 },
  { "archive", "Browse archive", "<Control>g", GDK_KEY_g },
  { "filter", "Filter this folder", "<Control>o", 0 },
  { "bookmarks", "Open bookmarks", "<Control>b", GDK_KEY_b },
  { "toggle-bookmark", "Add or remove bookmark", "<Control>d", GDK_KEY_d },
  { "location", "Edit location", "<Control>l", GDK_KEY_l },
  { "refresh", "Refresh folder", "<Control>r", GDK_KEY_r },
  { "show-hidden", "Toggle hidden files", "<Control>h", 0 },
  { "mkdir", "New folder", "F7", 0 },
  { "rename", "Rename", "F2", 0 },
  { "mass-rename", "Mass rename", "<Control>m", 0 },
  { "view", "View file", "F3", 0 },
  { "edit", "Edit file", "F4", 0 },
  { "cut", "Cut selection", "<Control>x", GDK_KEY_x },
  { "clipboard-copy", "Copy to clipboard", "<Control>c", GDK_KEY_c },
  { "paste", "Paste", "<Control>v", GDK_KEY_v },
  { "copy", "Copy to other panel", "F5", 0 },
  { "move", "Move to other panel", "F6", 0 },
  { "delete", "Move to Trash", "F8", 0 },
  { "select-all", "Select all", "<Control>a", 0 },
  { "unselect-all", "Clear selection", "<Shift><Control>a", 0 },
  { "invert-selection", "Invert selection", "<Control>i", 0 },
  { "transfers", "Transfer center", "", 0 },
  { "history", "Operation history", "", 0 },
  { "undo", "Undo file operation", "<Control>z", 0 },
  { "toggle-terminal", "Toggle terminal", "<Control>grave", 0 },
  { "settings", "Settings", "F9", 0 },
  { "shortcuts", "Keyboard shortcuts", "<Shift>question", 0 },
  { "help", "Help", "F1", 0 },
  { "about", "About Commander", "", 0 },
  { "palette", "Command palette", "<Control>p", GDK_KEY_p },
  { "new-file", "New empty file", "<Shift>F4", PANEL_KEY },
  { "properties", "Properties", "<Alt>Return", PANEL_KEY },
  { "folder-size", "Calculate folder size", "", 0 },
  { "open-with", "Open with…", "", 0 },
  { "duplicate", "Duplicate selection", "", 0 },
  { "copy-path", "Copy full path", "<Shift><Control>c", PANEL_KEY },
  { "copy-name", "Copy filename", "", 0 },
  { "symlink", "Create symbolic link", "", 0 },
  { "compress", "Compress selection", "", 0 },
  { "select-pattern", "Select by pattern", "KP_Add", PANEL_KEY },
  { "deselect-pattern", "Deselect by pattern", "KP_Subtract", PANEL_KEY },
  { "open-in-tab", "Open folder in new tab", "", 0 },
  { "open-in-other", "Open folder in other panel", "", 0 },
  { "folder-bookmark", "Bookmark selected folder", "", 0 },
  { "folder-terminal", "Open folder in terminal", "", 0 },
  { "places", "Show or hide Places", "", 0 },
  { "trash", "Open Trash", "", 0 },
  { "restore", "Restore from Trash", "", 0 },
  { "reopen-tab", "Reopen closed tab", "<Shift><Control>t", PANEL_KEY },
  { "pin-tab", "Pin or unpin tab", "", 0 },
  { "lock-tab", "Lock or unlock tab", "", 0 },
  { "rename-tab", "Rename tab", "", 0 },
  { "move-tab", "Move tab to other panel", "", 0 },
  { "swap-panels", "Swap panels", "", 0 },
  { "same-folder", "Show current folder in both panels", "", 0 },
  { "link-panels", "Link folder navigation", "", 0 },
  { "single-panel", "Single panel", "", 0 },
  { "workspaces", "Workspaces", "", 0 },
  { "toolbar", "Show or hide toolbar", "", 0 },
  { "customize-toolbar", "Customize toolbar", "", 0 },
  { "view-details", "Details view", "", 0 },
  { "view-compact", "Compact view", "", 0 },
  { "view-thumbnails", "Thumbnail view", "", 0 },
  { "sort-name", "Sort by name", "", 0 },
  { "sort-size", "Sort by size", "", 0 },
  { "sort-mtime", "Sort by modified date", "", 0 },
  { "sort-mode", "Sort by attributes", "", 0 },
};

#define ALIASES "shortcut-aliases"
#define SHORTCUTS "panel-shortcuts"
#define CUSTOM "custom:"

static const Command *aliases[26];
/* Command name → accelerator, empty disables the panel default. */
static GHashTable *overrides;

static const Command *
builtin (const char *name)
{
  for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
    if (g_str_equal (commands[i].name, name))
      return &commands[i];
  return NULL;
}

static char *
command_label (const char *name)
{
  if (g_str_has_prefix (name, CUSTOM))
    return custom_commands_label (name + strlen (CUSTOM));
  const Command *command = builtin (name);
  return command ? g_strdup (command->label) : NULL;
}

static const char *
default_accel (const char *name)
{
  const Command *command = builtin (name);
  return command ? command->accel : "";
}

static const char *
primary (const char *name)
{
  const char *accel = g_hash_table_lookup (overrides, name);
  return accel ? accel : default_accel (name);
}

static char *
accel_label (const char *accel)
{
  guint key;
  GdkModifierType mods;
  if (!*accel || !gtk_accelerator_parse (accel, &key, &mods))
    return g_strdup ("");
  if (key == GDK_KEY_question)
    return g_strdup ("Shift+/");
  return gtk_accelerator_get_label (key, mods);
}

/* Leave type-ahead, navigation, quit and desktop shortcuts alone. */
static gboolean
assignable (guint key, GdkModifierType mods)
{
  if (key == GDK_KEY_Return && mods == GDK_ALT_MASK)
    return TRUE;
  if ((key == GDK_KEY_KP_Add || key == GDK_KEY_KP_Subtract) && mods == 0)
    return TRUE;
  if (key >= GDK_KEY_F1 && key <= GDK_KEY_F12)
    return (mods == 0 && key != GDK_KEY_F10) || mods == GDK_SHIFT_MASK;
  if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK))
    return key >= GDK_KEY_a && key <= GDK_KEY_z;
  return mods == GDK_CONTROL_MASK &&
         ((key >= GDK_KEY_a && key <= GDK_KEY_z && key != GDK_KEY_q) ||
          (key >= GDK_KEY_0 && key <= GDK_KEY_9) || key == GDK_KEY_grave ||
          key == GDK_KEY_Page_Down || key == GDK_KEY_Page_Up);
}

static const char *
override_owner (const char *accel, const char *except)
{
  GHashTableIter iter;
  gpointer name, value;
  g_hash_table_iter_init (&iter, overrides);
  while (g_hash_table_iter_next (&iter, &name, &value))
    if (g_str_equal (value, accel) && g_strcmp0 (name, except) != 0)
      return name;
  return NULL;
}

static const char *
conflict (const char *accel, const char *except)
{
  if (!*accel)
    return NULL;
  guint key;
  GdkModifierType mods;
  gtk_accelerator_parse (accel, &key, &mods);
  if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) &&
      key >= GDK_KEY_b && key <= GDK_KEY_z && aliases[key - GDK_KEY_a])
    return aliases[key - GDK_KEY_a]->name;
  for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
    if (g_str_equal (commands[i].accel, accel) &&
        !g_hash_table_contains (overrides, commands[i].name) &&
        g_strcmp0 (commands[i].name, except) != 0)
      return commands[i].name;
  return override_owner (accel, except);
}

static void
load_bindings (void)
{
  if (overrides)
    return;
  overrides = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  GVariantIter iter;
  const char *name, *accel;
  GSettings *settings = commander_config_settings_for (ALIASES);
  if (settings)
    {
      g_autoptr (GVariant) value = g_settings_get_value (settings, ALIASES);
      g_variant_iter_init (&iter, value);
      while (g_variant_iter_next (&iter, "{&s&s}", &accel, &name))
        if (accel[0] >= 'B' && accel[0] <= 'Z' && accel[1] == '\0')
          aliases[accel[0] - 'A'] = builtin (name);
    }

  settings = commander_config_settings_for (SHORTCUTS);
  if (!settings)
    return;
  g_autoptr (GVariant) value = g_settings_get_value (settings, SHORTCUTS);
  g_variant_iter_init (&iter, value);
  while (g_variant_iter_next (&iter, "{&s&s}", &name, &accel))
    {
      g_autofree char *label = command_label (name);
      if (!label || g_str_equal (name, "shortcuts"))
        continue;
      guint key;
      GdkModifierType mods;
      if (*accel && (!gtk_accelerator_parse (accel, &key, &mods) || !assignable (key, mods)))
        continue;
      char *canonical = *accel ? gtk_accelerator_name (key, mods) : g_strdup ("");
      if (g_str_equal (canonical, default_accel (name)))
        g_free (canonical);
      else
        g_hash_table_replace (overrides, g_strdup (name), canonical);
    }

  /* Reject every owner of a duplicate binding together. Otherwise the
   * hash iteration order picks which command a key would execute.
   * Allow swapped keys. Removing malformed collisions can reinstate
   * defaults that in turn conflict with other overrides. */
  g_autoptr (GPtrArray) invalid = g_ptr_array_new ();
  do
    {
      g_ptr_array_set_size (invalid, 0);
      GHashTableIter bindings;
      gpointer id, binding;
      g_hash_table_iter_init (&bindings, overrides);
      while (g_hash_table_iter_next (&bindings, &id, &binding))
        if (conflict (binding, id))
          g_ptr_array_add (invalid, id);
      for (guint i = 0; i < invalid->len; i++)
        g_hash_table_remove (overrides, g_ptr_array_index (invalid, i));
    }
  while (invalid->len);
}

char *
commands_shortcut_label (const char *name)
{
  load_bindings ();
  return accel_label (primary (name));
}

gboolean
commands_dispatch (GActionGroup *actions, guint keyval, GdkModifierType state)
{
  guint key = gdk_keyval_to_lower (keyval);
  GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask ();
  if (!assignable (key, mods))
    return FALSE;
  load_bindings ();

  g_autofree char *accel = gtk_accelerator_name (key, mods);
  const char *name = override_owner (accel, NULL);
  if (name && g_str_has_prefix (name, CUSTOM))
    {
      g_autofree char *label = command_label (name);
      if (label)
        {
          g_action_group_activate_action (actions, "custom-command",
                                          g_variant_new_string (name + strlen (CUSTOM)));
          return TRUE;
        }
      g_hash_table_remove (overrides, name);
    }
  else if (name)
    {
      g_action_group_activate_action (actions, name, NULL);
      return TRUE;
    }
  for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
    if (g_str_equal (accel, commands[i].accel))
      {
        if (g_hash_table_contains (overrides, commands[i].name))
          return TRUE;
        /* New panel shortcuts use the same registry as the palette.
         * Respect user aliases from older versions. */
        if (commands[i].ctrl_key == PANEL_KEY)
          {
            const char *alias = mods == (GDK_SHIFT_MASK | GDK_CONTROL_MASK)
                                ? commands_lookup (key, TRUE) : NULL;
            g_action_group_activate_action (actions, alias ? alias : commands[i].name, NULL);
            return TRUE;
          }
        break;
      }
  return FALSE;
}

const char *
commands_lookup (guint keyval, gboolean shift)
{
  guint key = gdk_keyval_to_lower (keyval);
  load_bindings ();
  if (shift)
    {
      if (key >= GDK_KEY_b && key <= GDK_KEY_z && aliases[key - GDK_KEY_a])
        return aliases[key - GDK_KEY_a]->name;
    }
  else
    for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
      if (key && key == commands[i].ctrl_key &&
          !g_hash_table_contains (overrides, commands[i].name))
        return commands[i].name;
  return NULL;
}

char *
commands_hint (const char *name, const char *label)
{
  g_autofree char *key = commands_shortcut_label (name);
  return *key ? g_strdup_printf ("%s (%s)", label, key) : g_strdup (label);
}

typedef struct
{
  AdwComboRow *command, *letter, *alias;
  AdwActionRow *primary;
  GtkWidget *clear, *reset;
  GPtrArray *names;
} ShortcutSettings;

static void
settings_free (gpointer data)
{
  ShortcutSettings *settings = data;
  g_ptr_array_unref (settings->names);
  g_free (settings);
}

static const char *
selected_name (ShortcutSettings *settings)
{
  guint index = adw_combo_row_get_selected (settings->command);
  return index < settings->names->len ? g_ptr_array_index (settings->names, index) : NULL;
}

static void
update_alias (ShortcutSettings *settings)
{
  guint index = adw_combo_row_get_selected (settings->letter) + 1;
  if (index >= G_N_ELEMENTS (aliases))
    return;
  g_autofree char *accel = gtk_accelerator_name (GDK_KEY_a + index,
                                                 GDK_CONTROL_MASK | GDK_SHIFT_MASK);
  const char *owner = aliases[index] ? NULL : conflict (accel, NULL);
  g_autofree char *label = owner ? command_label (owner) : NULL;
  g_autofree char *message = label ? g_strdup_printf ("Primary shortcut for %s", label) : NULL;
  adw_action_row_set_subtitle (ADW_ACTION_ROW (settings->alias), message);
  gtk_widget_set_sensitive (GTK_WIDGET (settings->alias), !owner);
  adw_combo_row_set_selected (settings->alias, aliases[index] ? aliases[index] - commands + 1 : 0);
}

static void
set_alias (ShortcutSettings *settings)
{
  guint index = adw_combo_row_get_selected (settings->letter) + 1;
  guint id = adw_combo_row_get_selected (settings->alias);
  if (index >= G_N_ELEMENTS (aliases) || id > G_N_ELEMENTS (commands) ||
      !gtk_widget_get_sensitive (GTK_WIDGET (settings->alias)))
    return;
  const Command *command = id ? &commands[id - 1] : NULL;
  if (aliases[index] == command)
    return;
  aliases[index] = command;
  GSettings *config = commander_config_settings_for (ALIASES);
  if (!config)
    return;

  GVariantBuilder values;
  g_variant_builder_init (&values, G_VARIANT_TYPE ("a{ss}"));
  for (guint i = 1; i < G_N_ELEMENTS (aliases); i++)
    if (aliases[i])
      {
        char key[] = { 'A' + i, '\0' };
        g_variant_builder_add (&values, "{ss}", key, aliases[i]->name);
      }
  g_settings_set_value (config, ALIASES, g_variant_builder_end (&values));
}

static void
update_primary (ShortcutSettings *settings)
{
  const char *name = selected_name (settings);
  if (!name)
    return;
  g_autofree char *label = commands_shortcut_label (name);
  adw_action_row_set_subtitle (settings->primary, *label ? label : "Unassigned");
  gtk_widget_set_sensitive (settings->clear, *label != '\0');
  const char *owner = conflict (default_accel (name), name);
  g_autofree char *title = owner ? command_label (owner) : NULL;
  g_autofree char *message = title ? g_strdup_printf ("Default shortcut used by %s", title) : NULL;
  gtk_widget_set_sensitive (settings->reset, !owner && g_hash_table_contains (overrides, name));
  gtk_widget_set_tooltip_text (settings->reset, message ? message : "Restore default shortcut");
}

static void
save_primary (ShortcutSettings *settings, const char *accel)
{
  const char *name = selected_name (settings);
  if (!name || conflict (accel, name))
    return;
  if (g_str_equal (default_accel (name), accel))
    g_hash_table_remove (overrides, name);
  else
    g_hash_table_replace (overrides, g_strdup (name), g_strdup (accel));

  GSettings *config = commander_config_settings_for (SHORTCUTS);
  if (config)
    {
      GVariantBuilder values;
      g_variant_builder_init (&values, G_VARIANT_TYPE ("a{ss}"));
      GHashTableIter iter;
      gpointer key, value;
      g_hash_table_iter_init (&iter, overrides);
      while (g_hash_table_iter_next (&iter, &key, &value))
        g_variant_builder_add (&values, "{ss}", key, value);
      g_settings_set_value (config, SHORTCUTS, g_variant_builder_end (&values));
    }
  update_primary (settings);
  update_alias (settings);
}

static void
reset_primary (ShortcutSettings *settings)
{
  save_primary (settings, default_accel (selected_name (settings)));
}

static void
clear_primary (ShortcutSettings *settings)
{
  save_primary (settings, "");
}

static gboolean
capture_key (GtkEventControllerKey *keys, guint key, guint code,
             GdkModifierType state, AdwAlertDialog *dialog)
{
  (void) code;
  GdkEvent *event = gtk_event_controller_get_current_event (GTK_EVENT_CONTROLLER (keys));
  if (event && gdk_key_event_is_modifier (event))
    return TRUE;
  if (key == GDK_KEY_Escape || (key == GDK_KEY_Return && !(state & GDK_ALT_MASK)) || key == GDK_KEY_KP_Enter ||
      key == GDK_KEY_Tab || key == GDK_KEY_ISO_Left_Tab || key == GDK_KEY_space)
    return FALSE;
  key = gdk_keyval_to_lower (key);
  GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask ();
  const char *name = g_object_get_data (G_OBJECT (dialog), "command");
  char *accel = assignable (key, mods) ? gtk_accelerator_name (key, mods) : NULL;
  const char *owner = accel ? conflict (accel, name) : NULL;
  g_autofree char *label = owner ? command_label (owner) : NULL;
  g_autofree char *shortcut = accel ? accel_label (accel) : NULL;
  g_autofree char *message = label ? g_strdup_printf ("%s is used by %s", shortcut, label) : NULL;
  GtkWidget *feedback = adw_alert_dialog_get_extra_child (dialog);
  gtk_label_set_text (GTK_LABEL (feedback), message ? message :
                      shortcut ? shortcut : "Unavailable shortcut. Try another combination.");
  gboolean valid = accel && !owner;
  adw_alert_dialog_set_response_enabled (dialog, "set", valid);
  if (valid)
    {
      gtk_widget_remove_css_class (feedback, "error");
      /* Set starts disabled. Move focus there so Enter confirms and
       * keyboard users can still Tab back to Cancel. */
      GtkWidget *button = adw_dialog_get_default_widget (ADW_DIALOG (dialog));
      if (button)
        gtk_widget_grab_focus (button);
    }
  else
    gtk_widget_add_css_class (feedback, "error");
  g_object_set_data_full (G_OBJECT (dialog), "accelerator", accel, g_free);
  return TRUE;
}

static void
capture_response (AdwAlertDialog *dialog, const char *response, GtkWidget *box)
{
  ShortcutSettings *settings = g_object_get_data (G_OBJECT (box), "settings");
  const char *accel = g_object_get_data (G_OBJECT (dialog), "accelerator");
  if (g_str_equal (response, "set") && accel &&
      g_strcmp0 (selected_name (settings), g_object_get_data (G_OBJECT (dialog), "command")) == 0)
    save_primary (settings, accel);
}

static void
record_shortcut (GtkWidget *box)
{
  ShortcutSettings *settings = g_object_get_data (G_OBJECT (box), "settings");
  const char *name = selected_name (settings);
  g_autofree char *label = command_label (name);
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (
    label, "Press a function key or Ctrl with a letter or digit. "
           "Shift works with letters and function keys. Esc cancels."));
  g_object_set_data_full (G_OBJECT (dialog), "command", g_strdup (name), g_free);
  GtkWidget *feedback = gtk_label_new ("Waiting for shortcut…");
  gtk_label_set_wrap (GTK_LABEL (feedback), TRUE);
  gtk_label_set_justify (GTK_LABEL (feedback), GTK_JUSTIFY_CENTER);
  gtk_widget_add_css_class (feedback, "heading");
  adw_alert_dialog_set_extra_child (dialog, feedback);
  adw_alert_dialog_add_responses (dialog, "cancel", "Cancel", "set", "Set Shortcut", NULL);
  adw_alert_dialog_set_response_appearance (dialog, "set", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response (dialog, "set");
  adw_alert_dialog_set_close_response (dialog, "cancel");
  adw_alert_dialog_set_response_enabled (dialog, "set", FALSE);
  g_signal_connect_object (dialog, "response", G_CALLBACK (capture_response), box, 0);
  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect (keys, "key-pressed", G_CALLBACK (capture_key), dialog);
  gtk_widget_add_controller (GTK_WIDGET (dialog), keys);
  adw_dialog_present (ADW_DIALOG (dialog), box);
}

/* Refresh saved commands on returning from their settings page. */
static void
refresh_commands (ShortcutSettings *settings)
{
  g_autofree char *previous = g_strdup (selected_name (settings));
  g_ptr_array_set_size (settings->names, 0);
  g_autoptr (GtkStringList) labels = gtk_string_list_new (NULL);
  g_auto (GStrv) ids = custom_commands_ids ();
  for (guint i = 0; ids && ids[i]; i++)
    {
      g_autofree char *label = custom_commands_label (ids[i]);
      g_autofree char *title = g_strdup_printf ("Custom · %s", label);
      gtk_string_list_append (labels, title);
      g_ptr_array_add (settings->names, g_strconcat (CUSTOM, ids[i], NULL));
    }
  for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
    if (!g_str_equal (commands[i].name, "shortcuts"))
      {
        gtk_string_list_append (labels, commands[i].label);
        g_ptr_array_add (settings->names, g_strdup (commands[i].name));
      }
  GHashTableIter iter;
  gpointer name;
  g_hash_table_iter_init (&iter, overrides);
  while (g_hash_table_iter_next (&iter, &name, NULL))
    if (g_str_has_prefix (name, CUSTOM) &&
        !g_ptr_array_find_with_equal_func (settings->names, name, g_str_equal, NULL))
      g_hash_table_iter_remove (&iter);
  guint index;
  adw_combo_row_set_model (settings->command, G_LIST_MODEL (labels));
  if (previous && g_ptr_array_find_with_equal_func (settings->names, previous, g_str_equal, &index))
    adw_combo_row_set_selected (settings->command, index);
  update_primary (settings);
  update_alias (settings);
}

static AdwComboRow *
combo (AdwPreferencesGroup *group, const char *title, GtkStringList *items)
{
  AdwComboRow *row = ADW_COMBO_ROW (adw_combo_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_combo_row_set_enable_search (row, TRUE);
  if (items)
    adw_combo_row_set_model (row, G_LIST_MODEL (items));
  adw_preferences_group_add (group, GTK_WIDGET (row));
  return row;
}

GtkWidget *
commands_shortcut_settings (void)
{
  load_bindings ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 24);
  ShortcutSettings *settings = g_new0 (ShortcutSettings, 1);
  settings->names = g_ptr_array_new_with_free_func (g_free);
  g_object_set_data_full (G_OBJECT (box), "settings", settings, settings_free);
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, "Panel shortcuts");
  adw_preferences_group_set_description (group,
    "Choose a command and record its shortcut for file listings. "
    "Other views keep their standard keys.");
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (group));
  settings->command = combo (group, "Command", NULL);
  adw_combo_row_set_use_subtitle (settings->command, TRUE);

  AdwActionRow *row = settings->primary = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), "Shortcut");
  adw_preferences_group_add (group, GTK_WIDGET (row));
  GtkWidget *change = gtk_button_new_with_label ("Change");
  settings->clear = gtk_button_new_from_icon_name ("edit-clear-symbolic");
  gtk_widget_set_tooltip_text (settings->clear, "Clear shortcut");
  settings->reset = gtk_button_new_from_icon_name ("edit-undo-symbolic");
  GtkWidget *buttons[] = { change, settings->clear, settings->reset };
  for (guint i = 0; i < G_N_ELEMENTS (buttons); i++)
    {
      gtk_widget_set_valign (buttons[i], GTK_ALIGN_CENTER);
      adw_action_row_add_suffix (row, buttons[i]);
    }
  adw_action_row_set_activatable_widget (row, change);
  g_signal_connect_swapped (change, "clicked", G_CALLBACK (record_shortcut), box);
  g_signal_connect_swapped (settings->clear, "clicked", G_CALLBACK (clear_primary), settings);
  g_signal_connect_swapped (settings->reset, "clicked", G_CALLBACK (reset_primary), settings);
  g_signal_connect_swapped (settings->command, "notify::selected", G_CALLBACK (update_primary), settings);

  group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, "Extra shortcuts");
  adw_preferences_group_set_description (group,
    "Assign an additional key combination to a built-in command.");
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (group));
  g_autoptr (GtkStringList) keys = gtk_string_list_new (NULL);
  for (char c = 'B'; c <= 'Z'; c++)
    {
      g_autofree char *key = g_strdup_printf ("Ctrl+Shift+%c", c);
      gtk_string_list_append (keys, key);
    }
  g_autoptr (GtkStringList) actions = gtk_string_list_new (NULL);
  gtk_string_list_append (actions, "Unassigned");
  for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
    gtk_string_list_append (actions, commands[i].label);
  settings->letter = combo (group, "Extra shortcut", keys);
  settings->alias = combo (group, "Panel command", actions);
  g_signal_connect_swapped (settings->letter, "notify::selected", G_CALLBACK (update_alias), settings);
  g_signal_connect_swapped (settings->alias, "notify::selected", G_CALLBACK (set_alias), settings);
  g_signal_connect_swapped (box, "map", G_CALLBACK (refresh_commands), settings);
  refresh_commands (settings);
  return box;
}

typedef struct
{
  AdwDialog *dialog;
  GtkListBox *list;
} Palette;

static void
run_command (AdwDialog *dialog, GtkWindow *window)
{
  const char *name = g_object_get_data (G_OBJECT (dialog), "pending");
  if (name && g_str_has_prefix (name, CUSTOM))
    gtk_widget_activate_action (GTK_WIDGET (window), "win.custom-command", "s", name + strlen (CUSTOM));
  else if (name)
    {
      g_autofree char *action = g_strconcat ("win.", name, NULL);
      gtk_widget_activate_action (GTK_WIDGET (window), action, NULL);
    }
}

static void
choose (GtkListBox *list, GtkListBoxRow *row, Palette *palette)
{
  (void) list;
  if (!row || !gtk_widget_get_visible (GTK_WIDGET (row)))
    return;
  const char *name = g_object_get_data (G_OBJECT (row), "command");
  g_object_set_data_full (G_OBJECT (palette->dialog), "pending", g_strdup (name), g_free);
  adw_dialog_close (palette->dialog);
}

static void
submit (GtkSearchEntry *entry, Palette *palette)
{
  (void) entry;
  choose (palette->list, gtk_list_box_get_selected_row (palette->list), palette);
}

static void
filter (GtkEditable *entry, Palette *palette)
{
  const char *query = gtk_editable_get_text (entry);
  GtkListBoxRow *first = NULL;
  GtkListBoxRow *row;
  for (int i = 0; (row = gtk_list_box_get_row_at_index (palette->list, i)); i++)
    {
      const char *name = g_object_get_data (G_OBJECT (row), "command");
      const char *title = adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row));
      gboolean match = !*query || g_str_match_string (query, title, TRUE) ||
                       (!g_str_has_prefix (name, CUSTOM) && g_str_match_string (query, name, TRUE));
      gtk_widget_set_visible (GTK_WIDGET (row), match);
      if (match && !first)
        first = row;
    }
  gtk_list_box_select_row (palette->list, first);
  GtkAdjustment *adj = gtk_list_box_get_adjustment (palette->list);
  if (adj)
    gtk_adjustment_set_value (adj, 0);
}

static gboolean
search_key (GtkEventControllerKey *keys, guint key, guint code,
            GdkModifierType modifiers, Palette *palette)
{
  (void) keys;
  (void) code;
  (void) modifiers;
  if (key != GDK_KEY_Down && key != GDK_KEY_Up)
    return FALSE;
  GtkListBoxRow *row = gtk_list_box_get_selected_row (palette->list);
  if (row)
    {
      gtk_widget_grab_focus (GTK_WIDGET (row));
      gtk_widget_child_focus (GTK_WIDGET (palette->list),
                              key == GDK_KEY_Down ? GTK_DIR_DOWN : GTK_DIR_UP);
    }
  return TRUE;
}

static void
add_command (GtkListBox *list, const char *name, const char *label, const Command *command)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), label);
  if (!command)
    adw_action_row_set_subtitle (row, "Custom command");
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
  g_autofree char *shortcut = commands_shortcut_label (name);
  g_autoptr (GString) bindings = g_string_new (shortcut);
  for (guint j = 1; command && j < G_N_ELEMENTS (aliases); j++)
    if (aliases[j] == command)
      g_string_append_printf (bindings, "%sCtrl+Shift+%c",
                              bindings->len ? ", " : "", 'A' + j);
  GtkWidget *hint = gtk_label_new (bindings->str);
  gtk_label_set_max_width_chars (GTK_LABEL (hint), 23);
  gtk_label_set_ellipsize (GTK_LABEL (hint), PANGO_ELLIPSIZE_END);
  if (bindings->len)
    gtk_widget_set_tooltip_text (hint, bindings->str);
  gtk_widget_add_css_class (hint, "dim-label");
  adw_action_row_add_suffix (row, hint);
  g_object_set_data_full (G_OBJECT (row), "command", g_strdup (name), g_free);
  gtk_list_box_append (list, GTK_WIDGET (row));
}

void
commands_show (GtkWindow *window, GActionGroup *actions)
{
  load_bindings ();
  Palette *palette = g_new0 (Palette, 1);
  AdwDialog *dialog = palette->dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (dialog), "palette", palette, g_free);
  adw_dialog_set_title (dialog, "Command palette");
  adw_dialog_set_content_width (dialog, 450);
  adw_dialog_set_content_height (dialog, 470);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_top (box, 12);
  gtk_widget_set_margin_bottom (box, 12);
  gtk_widget_set_margin_start (box, 12);
  gtk_widget_set_margin_end (box, 12);
  adw_dialog_set_child (dialog, box);

  GtkWidget *search = gtk_search_entry_new ();
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (search), "Find a command");
  gtk_search_entry_set_key_capture_widget (GTK_SEARCH_ENTRY (search), box);
  gtk_box_append (GTK_BOX (box), search);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_box_append (GTK_BOX (box), scroll);
  GtkListBox *list = palette->list = GTK_LIST_BOX (gtk_list_box_new ());
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), GTK_WIDGET (list));
  gtk_list_box_set_placeholder (list, gtk_label_new ("No matching commands"));
  gtk_widget_add_css_class (GTK_WIDGET (list), "boxed-list");

  for (guint i = 0; i < G_N_ELEMENTS (commands); i++)
    {
      const Command *command = &commands[i];
      if (g_action_group_has_action (actions, command->name) &&
          g_action_group_get_action_enabled (actions, command->name) &&
          !g_str_equal (command->name, "palette"))
        add_command (list, command->name, command->label, command);
    }
  if (g_action_group_has_action (actions, "custom-command") &&
      g_action_group_get_action_enabled (actions, "custom-command"))
    {
      g_auto (GStrv) ids = custom_commands_ids ();
      for (guint i = 0; ids && ids[i]; i++)
        {
          g_autofree char *name = g_strconcat (CUSTOM, ids[i], NULL);
          g_autofree char *label = custom_commands_label (ids[i]);
          add_command (list, name, label, NULL);
        }
    }
  g_signal_connect (list, "row-activated", G_CALLBACK (choose), palette);
  g_signal_connect (search, "changed", G_CALLBACK (filter), palette);
  g_signal_connect (search, "activate", G_CALLBACK (submit), palette);
  g_signal_connect_swapped (search, "stop-search", G_CALLBACK (adw_dialog_close), dialog);
  g_signal_connect_object (dialog, "closed", G_CALLBACK (run_command), window, 0);
  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect (keys, "key-pressed", G_CALLBACK (search_key), palette);
  gtk_widget_add_controller (search, keys);
  filter (GTK_EDITABLE (search), palette);
  adw_dialog_set_focus (dialog, search);
  adw_dialog_present (dialog, GTK_WIDGET (window));
}
