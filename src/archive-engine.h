#pragma once

#include <gio/gio.h>
#include <glib/gstdio.h>

G_BEGIN_DECLS

typedef struct
{
  gboolean directory;
  gboolean implicit;
  guint64 size;
} ArchiveItem;

typedef struct
{
  GHashTable *items; /* owned relative path -> ArchiveItem, including inferred folders */
  GStatBuf stamp;
  gboolean writable_format;
  guint skipped;
} ArchiveIndex;

void archive_index_free (ArchiveIndex *index);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ArchiveIndex, archive_index_free)

/* Blocking worker APIs. All inputs are borrowed. A read or update returns
 * an owned index. Extraction returns a private staging directory owned by
 * the caller, ready to pass to operations_import_files(). */
ArchiveIndex *archive_index_read (GFile *file, GCancellable *cancel, GError **error);
/* Create a new local ZIP from @files, refusing existing destinations. */
gboolean archive_create_zip (GFile *file, GList *files, GCancellable *cancel, GError **error);
GFile *archive_extract_selection (GFile *file, const ArchiveIndex *index,
                                  const char *folder, GHashTable *selection,
                                  GCancellable *cancel, GError **error);
/* On success @backup receives the previous archive's location (owned). */
ArchiveIndex *archive_add_files (GFile *file, const ArchiveIndex *index,
                                 const char *folder, GList *files, GFile **backup,
                                 GCancellable *cancel, GError **error);

G_END_DECLS
