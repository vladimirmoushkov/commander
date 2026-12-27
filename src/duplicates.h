#pragma once

#include "panel.h"

G_BEGIN_DECLS

typedef struct
{
  GPtrArray *files; /* owned GFile references, grouped by content */
  GArray *groups;   /* parallel, one-based group numbers */
  guint n_groups, skipped;
  guint64 extra_bytes;
  gboolean limited;
} DuplicateResults;

/* Blocking worker entry point. Returns an owned result or NULL on error.
 * If supplied, progress points to a gint read using g_atomic_int_get(). */
DuplicateResults *duplicates_scan (GFile *root, gboolean hidden, gint *progress,
                                   GCancellable *cancel, GError **error);
void duplicate_results_free (DuplicateResults *results);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (DuplicateResults, duplicate_results_free)

void duplicates_show (FilePanel *panel);

G_END_DECLS
