#pragma once

#include "panel.h"

G_BEGIN_DECLS

/* Search below the active panel's current folder. Both panels are borrowed. */
void file_search_show (FilePanel *active, FilePanel *other);
void file_search_recent (FilePanel *active, FilePanel *other);

G_END_DECLS
