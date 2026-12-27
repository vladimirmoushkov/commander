#pragma once

#include "panel.h"

G_BEGIN_DECLS

typedef struct
{
  char *sha256, *sha512;
} FileChecksums;

/* Reads a regular file once on a worker. Returns owned digests on success.
 * Optional progress is an atomic integer percentage. */
FileChecksums *file_checksums_read (GFile *file, gint *progress,
                                    GCancellable *cancel, GError **error);
void file_checksums_free (FileChecksums *result);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (FileChecksums, file_checksums_free)

void checksums_show (FilePanel *panel);

G_END_DECLS
