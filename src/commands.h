#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Look up a standard Ctrl binding or extra Ctrl+Shift alias (static). */
const char *commands_lookup (guint keyval, gboolean shift);
/* From a listing only. TRUE also consumes a disabled default binding. */
gboolean commands_dispatch (GActionGroup *actions, guint keyval, GdkModifierType state);
/* The primary panel shortcut, or an empty string. Caller frees. */
char *commands_shortcut_label (const char *name);
char *commands_hint (const char *name, const char *label);
void commands_show (GtkWindow *window, GActionGroup *actions);
GtkWidget *commands_shortcut_settings (void);

G_END_DECLS
