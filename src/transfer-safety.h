#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Compare modification times at their common precision. Zero also
 * means that one timestamp was unavailable, so neither wins. */
int transfer_compare_modified (GFileInfo *a, GFileInfo *b);

/* Worker-thread operations. A successful comparison sets @equal to TRUE
 * or FALSE. An unreadable or non-regular file is a comparison error. */
gboolean transfer_files_equal (GFile *a, GFile *b, gboolean *equal,
                               GCancellable *cancellable, GError **error);

/* Compare the complete staged tree before publication. A mismatch is an
 * error. Symbolic links are compared by their targets, never traversed. */
gboolean transfer_verify_copy (GFile *source, GFile *staged,
                               GCancellable *cancellable, GError **error);

/* Return a new reference to the published sibling backup. @expected is
 * the destination snapshot. @reserved is an optional borrowed set of
 * GFile paths already allocated to other transfers in the same batch. */
GFile *transfer_backup_file (GFile *destination, GFileInfo *expected,
                             GHashTable *reserved, GCancellable *cancellable,
                             GError **error);

G_END_DECLS
