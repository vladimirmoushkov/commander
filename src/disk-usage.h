#pragma once

#include "panel.h"

G_BEGIN_DECLS

typedef struct _UsageEntry UsageEntry;
struct _UsageEntry
{
  char *name;
  guint64 bytes;
  guint skipped;
  gboolean estimated, limited;
  UsageEntry *parent;
  GPtrArray *children; /* Owned UsageEntry objects in descending size order, NULL for a file */
};

/* Blocking worker entry point. Returns an owned tree. Optional progress
 * points to a counter read with g_atomic_int_get(). */
UsageEntry *disk_usage_scan (GFile *folder, gint *progress, GCancellable *cancel, GError **error);
void disk_usage_free (UsageEntry *entry);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (UsageEntry, disk_usage_free)

void disk_usage_show (FilePanel *panel);

G_END_DECLS
