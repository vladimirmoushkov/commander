#pragma once

#include "panel.h"

G_BEGIN_DECLS

/* Owned, NULL-terminated IDs in display order. Free with g_strfreev(). */
GStrv custom_commands_ids (void);
/* Owned name, or NULL if the command has since been deleted. */
char *custom_commands_label (const char *id);

GtkWidget *custom_commands_settings (void);
/* Called only on explicit activation. Snapshot both panels before dispatch. */
void custom_commands_run (GtkWindow *window, FilePanel *active,
                          FilePanel *other, const char *id);

G_END_DECLS
