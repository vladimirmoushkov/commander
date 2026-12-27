#pragma once

#include <adwaita.h>

G_BEGIN_DECLS

#define COMMANDER_TYPE_SETTINGS_DIALOG (settings_dialog_get_type ())

G_DECLARE_FINAL_TYPE (SettingsDialog, settings_dialog, COMMANDER,
                      SETTINGS_DIALOG, AdwPreferencesDialog)

/* Opens the settings dialog (the window wires this to F9) and returns
 * it (transfer full — the window keeps it until "closed"). Writes the
 * switches straight to the config; for "show hidden files" it also
 * emits "show-hidden-changed" (gboolean) so the window can re-apply
 * the setting to both directory models immediately. */
SettingsDialog *settings_dialog_open (GtkWindow *parent);

/* Flips the hidden-files switch programmatically (fires the same
 * signal path as clicking it); used by the headless test hooks. */
void settings_dialog_set_show_hidden (SettingsDialog *self, gboolean value);

G_END_DECLS
