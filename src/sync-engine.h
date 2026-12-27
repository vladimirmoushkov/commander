#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum
{
  SYNC_ONLY_A, SYNC_ONLY_B, SYNC_NEWER_A, SYNC_NEWER_B,
  SYNC_DIFFERENT, SYNC_TYPE_CONFLICT, SYNC_UNSUPPORTED
} SyncState;

typedef struct
{
  char *relative;
  GFile *files[2];
  GFileInfo *info[2]; /* NULL on the missing side */
  char *parent_id[2];
  SyncState state;
  int from; /* 0 for A, 1 for B, -1 if this row is excluded */
} SyncEntry;

/* Blocking worker entry point. Returns an owned array of differences.
 * Missing folders are single items copied in their entirety. */
GPtrArray *sync_compare (GFile *a, GFile *b, gboolean checksum,
                         GCancellable *cancel, GError **error);

/* Validate the source and destination parents before queued work. */
gboolean sync_check_parents (SyncEntry *entry, GCancellable *cancel, GError **error);

G_END_DECLS
