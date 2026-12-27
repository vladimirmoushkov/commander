#pragma once

#include "preview-formats.h"

/* Worker only. Returns a newly allocated, bounded, monospaced table.
 * Office previews read cached values from the first sheet only. */
char *preview_table (PreviewFormat format, GBytes *bytes,
                     GCancellable *cancel, GError **error);
