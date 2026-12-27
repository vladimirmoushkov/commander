#define _GNU_SOURCE
#include "search-engine.h"

#include <string.h>

typedef struct
{
  GFile *root;
  gboolean show_hidden;
  SearchKind kind;
  SearchFlags flags;
  GPtrArray *excluded_folders, *excluded_files;
  char *name;
  GPatternSpec *glob;
  GRegex *regex;
  char *contents;
  gint64 min_size, max_size;
  gint64 from, until;
  GAsyncQueue *hits;
  guint count, skipped;
} Search;

static void
search_free (gpointer data)
{
  Search *s = data;
  g_object_unref (s->root);
  g_free (s->name);
  g_clear_pointer (&s->glob, g_pattern_spec_free);
  g_clear_pointer (&s->regex, g_regex_unref);
  g_free (s->contents);
  g_clear_pointer (&s->excluded_folders, g_ptr_array_unref);
  g_clear_pointer (&s->excluded_files, g_ptr_array_unref);
  g_async_queue_unref (s->hits);
  g_free (s);
}

static gboolean
parse_size (const char *text, gint64 *value)
{
  if (!*text)
    return TRUE;
  guint64 kib;
  if (!g_ascii_string_to_unsigned (text, 10, 0, G_MAXINT64 / 1024, &kib, NULL))
    return FALSE;
  *value = kib * 1024;
  return TRUE;
}

static gboolean
parse_date (const char *text, gboolean inclusive_end, gint64 *value)
{
  if (!*text)
    return TRUE;
  if (strlen (text) != 10 || text[4] != '-' || text[7] != '-')
    return FALSE;
  g_autofree char *iso = g_strconcat (text, "T00:00:00", NULL);
  g_autoptr (GTimeZone) zone = g_time_zone_new_local ();
  g_autoptr (GDateTime) date = g_date_time_new_from_iso8601 (iso, zone);
  if (!date)
    return FALSE;
  if (inclusive_end)
    {
      g_autoptr (GDateTime) next = g_date_time_add_days (date, 1);
      *value = next ? g_date_time_to_unix (next) : G_MAXINT64;
    }
  else
    *value = g_date_time_to_unix (date);
  return TRUE;
}

static char *
normalize_name (Search *s, const char *name)
{
  return s->flags & SEARCH_MATCH_NAME_CASE ? g_strdup (name) : g_utf8_casefold (name, -1);
}

/* A folder match prunes the entire subtree before any further I/O. */
static GPtrArray *
compile_exclusions (Search *s, const char *text)
{
  if (!text || !*text)
    return NULL;
  g_auto (GStrv) patterns = g_strsplit_set (text, ",;", -1);
  GPtrArray *result = g_ptr_array_new_with_free_func ((GDestroyNotify) g_pattern_spec_free);
  for (guint i = 0; patterns[i]; i++)
    {
      g_autofree char *glob = normalize_name (s, g_strstrip (patterns[i]));
      if (*glob)
        g_ptr_array_add (result, g_pattern_spec_new (glob));
    }
  return result;
}

static gboolean
excluded (Search *s, const char *name, GFileType type)
{
  GPtrArray *patterns = type == G_FILE_TYPE_DIRECTORY ? s->excluded_folders : s->excluded_files;
  if (!patterns)
    return FALSE;
  g_autofree char *normalized = normalize_name (s, name);
  for (guint i = 0; i < patterns->len; i++)
    if (g_pattern_spec_match_string (patterns->pdata[i], normalized))
      return TRUE;
  return FALSE;
}

static gboolean
matches (Search *s, const char *name, GFileInfo *info, GFileType type)
{
  if ((s->kind == SEARCH_FILE && type != G_FILE_TYPE_REGULAR) ||
      (s->kind == SEARCH_FOLDER && type != G_FILE_TYPE_DIRECTORY) ||
      (s->kind == SEARCH_LINK && type != G_FILE_TYPE_SYMBOLIC_LINK))
    return FALSE;
  if (s->min_size || s->max_size != G_MAXINT64)
    {
      if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
        return FALSE;
      gint64 size = g_file_info_get_size (info);
      if (size < s->min_size || size > s->max_size)
        return FALSE;
    }
  if (s->from != G_MININT64 || s->until != G_MAXINT64)
    {
      if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
        return FALSE;
      gint64 modified = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
      if (modified < s->from || modified >= s->until)
        return FALSE;
    }
  if (s->regex)
    return g_regex_match (s->regex, name, 0, NULL);
  g_autofree char *folded = normalize_name (s, name);
  return s->glob ? g_pattern_spec_match_string (s->glob, folded)
                 : strstr (folded, s->name) != NULL;
}

/* Retain a possible partial match across reads. memmem also handles
 * embedded NULs without loading a potentially large file into memory. */
static gboolean
contains_text (Search *s, GFile *file, GCancellable *cancel)
{
  g_autoptr (GFileInputStream) stream = g_file_read (file, cancel, NULL);
  if (stream)
    {
      const gsize len = strlen (s->contents);
      /* UTF-8 input can consume up to four bytes per character of the
       * folded needle. Re-fold the overlapping raw bytes on each read
       * so a multibyte character split across buffers is not lost. */
      gboolean fold = s->flags & SEARCH_FOLD_CONTENTS;
      const gsize overlap = fold ? len * 4 : len - 1;
      g_autofree char *buffer = g_malloc (65536 + overlap);
      gsize retained = 0;
      while (!g_cancellable_is_cancelled (cancel))
        {
          gssize n = g_input_stream_read (G_INPUT_STREAM (stream), buffer + retained,
                                          65536, cancel, NULL);
          if (n == 0)
            return FALSE;
          if (n < 0)
            break;
          gsize used = retained + n;
          if (fold)
            {
              g_autofree char *valid = g_utf8_make_valid (buffer, used);
              g_autofree char *folded = g_utf8_casefold (valid, -1);
              if (strstr (folded, s->contents))
                return TRUE;
            }
          else if (memmem (buffer, used, s->contents, len))
            return TRUE;
          retained = MIN (used, overlap);
          memmove (buffer, buffer + used - retained, retained);
        }
    }
  s->skipped++;
  return FALSE;
}

#define SEARCH_ATTRIBUTES \
  "standard::name,standard::display-name,standard::type,standard::is-symlink," \
  "standard::is-hidden,standard::size,time::modified"

static void
search_worker (GTask *task, gpointer source G_GNUC_UNUSED,
               gpointer data, GCancellable *cancel)
{
  Search *s = data;
  GQueue pending = G_QUEUE_INIT;
  g_queue_push_tail (&pending, g_object_ref (s->root));
  while (!g_queue_is_empty (&pending) && s->count < SEARCH_RESULT_LIMIT &&
         !g_cancellable_is_cancelled (cancel))
    {
      g_autoptr (GFile) dir = g_queue_pop_head (&pending);
      g_autoptr (GError) error = NULL;
      g_autoptr (GFileEnumerator) iter = g_file_enumerate_children (
        dir, SEARCH_ATTRIBUTES, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, &error);
      if (!iter)
        {
          if (dir == s->root)
            {
              g_task_return_error (task, g_steal_pointer (&error));
              return;
            }
          s->skipped++;
          continue;
        }
      while (s->count < SEARCH_RESULT_LIMIT && !g_cancellable_is_cancelled (cancel))
        {
          g_autoptr (GFileInfo) info = g_file_enumerator_next_file (iter, cancel, &error);
          if (!info)
            {
              if (error)
                s->skipped++;
              break;
            }
          /* GVfs backends may omit optional attributes even when requested. */
          if (!s->show_hidden &&
              (g_file_info_get_name (info)[0] == '.' ||
               (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) &&
                g_file_info_get_is_hidden (info))))
            continue;
          gboolean symlink = g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK) &&
                             g_file_info_get_is_symlink (info);
          GFileType type = symlink
                         ? G_FILE_TYPE_SYMBOLIC_LINK : g_file_info_get_file_type (info);
          const char *name = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME);
          g_autofree char *fallback = NULL;
          if (!name)
            name = fallback = g_filename_display_name (g_file_info_get_name (info));
          if (excluded (s, name, type))
            continue;
          g_autoptr (GFile) child = g_file_enumerator_get_child (iter, info);
          if (type == G_FILE_TYPE_DIRECTORY)
            g_queue_push_tail (&pending, g_object_ref (child));
          if (matches (s, name, info, type) &&
              (!*s->contents || contains_text (s, child, cancel)))
            {
              g_async_queue_push (s->hits, g_steal_pointer (&child));
              s->count++;
            }
        }
    }
  g_queue_clear_full (&pending, g_object_unref);
  g_task_return_int (task, s->skipped);
}

GTask *
search_engine_start (GFile *root, gboolean show_hidden,
                     const char *fields[SEARCH_N_FIELDS],
                     SearchMode mode, SearchKind kind, GError **error)
{
  return search_engine_start_full (root, show_hidden, fields, mode, kind, 0, error);
}

GTask *
search_engine_start_full (GFile *root, gboolean show_hidden,
                          const char *fields[SEARCH_N_FIELDS],
                          SearchMode mode, SearchKind kind, SearchFlags flags,
                          GError **error)
{
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_autoptr (GTask) task = g_task_new (NULL, cancel, NULL, NULL);
  Search *s = g_new0 (Search, 1);
  g_task_set_task_data (task, s, search_free);
  s->hits = g_async_queue_new_full (g_object_unref);
  s->root = g_object_ref (root);
  s->show_hidden = show_hidden;
  s->kind = kind;
  s->flags = flags;
  s->excluded_folders = compile_exclusions (s, fields[SEARCH_EXCLUDE_FOLDERS]);
  s->excluded_files = compile_exclusions (s, fields[SEARCH_EXCLUDE_FILES]);
  s->contents = flags & SEARCH_FOLD_CONTENTS ? g_utf8_casefold (fields[SEARCH_CONTENTS], -1)
                                            : g_strdup (fields[SEARCH_CONTENTS]);
  s->max_size = s->until = G_MAXINT64;
  s->from = G_MININT64;
  if (!parse_size (fields[SEARCH_MIN_SIZE], &s->min_size) ||
      !parse_size (fields[SEARCH_MAX_SIZE], &s->max_size) ||
      s->min_size > s->max_size)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "Enter a valid size range in whole KiB.");
      return NULL;
    }
  if (!parse_date (fields[SEARCH_FROM_DATE], FALSE, &s->from) ||
      !parse_date (fields[SEARCH_TO_DATE], TRUE, &s->until) ||
      s->from >= s->until)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "Enter a valid date range using YYYY-MM-DD.");
      return NULL;
    }
  if (*s->contents || *fields[SEARCH_MIN_SIZE] || *fields[SEARCH_MAX_SIZE])
    {
      if (kind == SEARCH_FOLDER || kind == SEARCH_LINK)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                               "Size and content filters apply only to regular files.");
          return NULL;
        }
      s->kind = SEARCH_FILE;
    }
  if (*fields[SEARCH_NAME] && mode == SEARCH_REGEX)
    {
      GRegexCompileFlags options = flags & SEARCH_MATCH_NAME_CASE ? 0 : G_REGEX_CASELESS;
      s->regex = g_regex_new (fields[SEARCH_NAME], options, 0, error);
      if (!s->regex)
        return NULL;
    }
  else
    {
      s->name = normalize_name (s, fields[SEARCH_NAME]);
      if (*s->name && mode == SEARCH_GLOB)
        s->glob = g_pattern_spec_new (s->name);
    }
  g_task_run_in_thread (task, search_worker);
  return g_steal_pointer (&task);
}

GFile *
search_engine_next (GTask *task)
{
  Search *s = g_task_get_task_data (task);
  return g_async_queue_try_pop (s->hits);
}
