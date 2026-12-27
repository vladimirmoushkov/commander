#pragma once

#include "panel.h"

G_BEGIN_DECLS

/* Toggle the current folder, or manage saved folders for this pair of panes. */
void bookmarks_toggle (FilePanel *panel);
void bookmarks_show (FilePanel *active, FilePanel *other);
void bookmarks_add (FilePanel *panel, GFile *folder);

/* Ordered URI / display name pairs. The caller owns the returned variant. */
GVariant *bookmarks_list (void);

G_END_DECLS
