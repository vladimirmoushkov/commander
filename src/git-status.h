#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Worker only. Returns an owned table mapping direct child names to
 * borrowed status labels. NULL for unavailable or cancelled scans. */
GHashTable *git_status_scan (GFile *folder, GCancellable *cancel);

G_END_DECLS
