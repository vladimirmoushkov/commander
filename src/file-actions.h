#pragma once

#include "panel.h"

G_BEGIN_DECLS

/* Run a window command against the current selection of @panel. */
void file_actions_activate (FilePanel *panel, FilePanel *other, const char *name);
guint file_actions_active_jobs (void);

G_END_DECLS
