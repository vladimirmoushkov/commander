#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum {
  SEARCH_NAME,
  SEARCH_CONTENTS,
  SEARCH_MIN_SIZE,
  SEARCH_MAX_SIZE,
  SEARCH_FROM_DATE,
  SEARCH_TO_DATE,
  SEARCH_EXCLUDE_FOLDERS,
  SEARCH_EXCLUDE_FILES,
  SEARCH_N_FIELDS
} SearchField;

typedef enum { SEARCH_CONTAINS, SEARCH_GLOB, SEARCH_REGEX } SearchMode;
typedef enum { SEARCH_ANY, SEARCH_FILE, SEARCH_FOLDER, SEARCH_LINK } SearchKind;
typedef enum {
  SEARCH_MATCH_NAME_CASE = 1 << 0,
  SEARCH_FOLD_CONTENTS = 1 << 1
} SearchFlags;

#define SEARCH_RESULT_LIMIT 500

/* Inputs are borrowed. Returns a new task, or NULL for invalid criteria.
 * Cancel with the task's cancellable. Once completed, drain remaining
 * hits before calling g_task_propagate_int() for the skipped item count. */
GTask *search_engine_start (GFile *root, gboolean show_hidden,
                            const char *fields[SEARCH_N_FIELDS],
                            SearchMode mode, SearchKind kind, GError **error);
GTask *search_engine_start_full (GFile *root, gboolean show_hidden,
                                 const char *fields[SEARCH_N_FIELDS],
                                 SearchMode mode, SearchKind kind, SearchFlags flags,
                                 GError **error);

/* Nonblocking. Returns a new GFile reference or NULL if the queue is empty. */
GFile *search_engine_next (GTask *task);

G_END_DECLS
