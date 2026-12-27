#pragma once

#include "panel.h"

G_BEGIN_DECLS

gboolean archives_support_file (GFile *file);
/* Browse the first selected file or the explicitly activated @file, borrowed. */
void archives_show (FilePanel *active, FilePanel *other);
void archives_show_file (FilePanel *active, FilePanel *other, GFile *file);
guint archives_active_jobs (void);

G_END_DECLS
