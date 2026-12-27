#pragma once

#include "panel.h"

G_BEGIN_DECLS

void folder_sync_show (FilePanel *active, FilePanel *other);
guint folder_sync_active_jobs (void);

G_END_DECLS
