#include "transfer-safety.h"
#include "file-move-journal.h"

#include <string.h>

#define NOFOLLOW G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS
#define CHECK_ATTRIBUTES "standard::type,standard::is-symlink,standard::symlink-target,standard::size"
#define CHUNK_SIZE (64 * 1024)

int
transfer_compare_modified (GFileInfo *a, GFileInfo *b)
{
  if (!g_file_info_has_attribute (a, G_FILE_ATTRIBUTE_TIME_MODIFIED) ||
      !g_file_info_has_attribute (b, G_FILE_ATTRIBUTE_TIME_MODIFIED))
    return 0;
  guint64 x = g_file_info_get_attribute_uint64 (a, G_FILE_ATTRIBUTE_TIME_MODIFIED);
  guint64 y = g_file_info_get_attribute_uint64 (b, G_FILE_ATTRIBUTE_TIME_MODIFIED);
  if (x != y)
    return x > y ? 1 : -1;
  /* A local filesystem may distinguish writes within a microsecond.
   * Don't invent a newer side when a remote backend only has seconds. */
  const char *fractions[] = { "time::modified-nsec", G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC };
  for (guint i = 0; i < G_N_ELEMENTS (fractions); i++)
    if (g_file_info_has_attribute (a, fractions[i]) && g_file_info_has_attribute (b, fractions[i]))
      {
        x = g_file_info_get_attribute_uint32 (a, fractions[i]);
        y = g_file_info_get_attribute_uint32 (b, fractions[i]);
        return (x > y) - (x < y);
      }
  return 0;
}

static GFileType
entry_type (GFileInfo *info)
{
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK) &&
      g_file_info_get_is_symlink (info))
    return G_FILE_TYPE_SYMBOLIC_LINK;
  return g_file_info_get_file_type (info);
}

/* read_all absorbs short reads. Remote streams need not return the same
 * number of bytes per request, even for two copies of the same file. */
static gboolean
compare_bytes (GFile *a, GFile *b, gboolean *equal,
               GCancellable *cancellable, GError **error)
{
  g_autoptr(GFileInputStream) left = g_file_read (a, cancellable, error);
  if (!left)
    return FALSE;
  g_autoptr(GFileInputStream) right = g_file_read (b, cancellable, error);
  if (!right)
    return FALSE;

  g_autofree guint8 *x = g_malloc (CHUNK_SIZE);
  g_autofree guint8 *y = g_malloc (CHUNK_SIZE);
  for (;;)
    {
      gsize nx, ny;
      if (g_cancellable_set_error_if_cancelled (cancellable, error) ||
          !g_input_stream_read_all (G_INPUT_STREAM (left), x, CHUNK_SIZE, &nx, cancellable, error) ||
          !g_input_stream_read_all (G_INPUT_STREAM (right), y, CHUNK_SIZE, &ny, cancellable, error))
        return FALSE;
      *equal = nx == ny && memcmp (x, y, nx) == 0;
      if (!*equal || nx < CHUNK_SIZE)
        return TRUE;
    }
}

static gboolean
compare_regular (GFile *a, GFileInfo *ai, GFile *b, GFileInfo *bi,
                 gboolean *equal, GCancellable *cancellable, GError **error)
{
  *equal = FALSE;
  if (entry_type (ai) != G_FILE_TYPE_REGULAR || entry_type (bi) != G_FILE_TYPE_REGULAR)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "Only regular files can be compared by content.");
      return FALSE;
    }
  if (g_file_info_has_attribute (ai, G_FILE_ATTRIBUTE_STANDARD_SIZE) &&
      g_file_info_has_attribute (bi, G_FILE_ATTRIBUTE_STANDARD_SIZE) &&
      g_file_info_get_size (ai) != g_file_info_get_size (bi))
    return TRUE;
  return compare_bytes (a, b, equal, cancellable, error);
}

gboolean
transfer_files_equal (GFile *a, GFile *b, gboolean *equal,
                      GCancellable *cancellable, GError **error)
{
  g_autoptr(GFileInfo) ai = g_file_query_info (a, CHECK_ATTRIBUTES, NOFOLLOW, cancellable, error);
  if (!ai)
    return FALSE;
  g_autoptr(GFileInfo) bi = g_file_query_info (b, CHECK_ATTRIBUTES, NOFOLLOW, cancellable, error);
  return bi && compare_regular (a, ai, b, bi, equal, cancellable, error);
}

static gboolean
mismatch (GFile *source, GError **error)
{
  g_autofree char *path = g_file_get_parse_name (source);
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
               "The staged copy does not match “%s”.", path);
  return FALSE;
}

/* Compare exact directory membership, including empty directories and
 * extra staged files. A pair of lookups alone can miss case collisions
 * when copying between filesystems with different name semantics. */
static gboolean
verify_directory (GFile *source, GFile *staged, GCancellable *cancellable, GError **error)
{
  g_autoptr(GHashTable) names = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GFile *dirs[] = { staged, source };
  for (guint i = 0; i < G_N_ELEMENTS (dirs); i++)
    {
      g_autoptr(GFileEnumerator) iter = g_file_enumerate_children (
        dirs[i], G_FILE_ATTRIBUTE_STANDARD_NAME, NOFOLLOW, cancellable, error);
      if (!iter)
        return FALSE;
      for (;;)
        {
          GFileInfo *info;
          GFile *child;
          if (!g_file_enumerator_iterate (iter, &info, &child, cancellable, error))
            return FALSE;
          if (!child)
            break;
          const char *name = g_file_info_get_name (info);
          if (i == 0)
            {
              g_hash_table_add (names, g_strdup (name));
              continue;
            }
          if (!g_hash_table_remove (names, name))
            return mismatch (child, error);
          g_autoptr(GFile) copy = g_file_get_child (staged, name);
          if (!transfer_verify_copy (child, copy, cancellable, error))
            return FALSE;
        }
    }

  return g_hash_table_size (names) == 0 || mismatch (source, error);
}

gboolean
transfer_verify_copy (GFile *source, GFile *staged, GCancellable *cancellable, GError **error)
{
  g_autoptr(GFileInfo) a = g_file_query_info (source, CHECK_ATTRIBUTES, NOFOLLOW, cancellable, error);
  if (!a)
    return FALSE;
  g_autoptr(GFileInfo) b = g_file_query_info (staged, CHECK_ATTRIBUTES, NOFOLLOW, cancellable, error);
  if (!b)
    return FALSE;
  if (entry_type (a) != entry_type (b))
    return mismatch (source, error);

  gboolean equal;
  switch (entry_type (a))
    {
    case G_FILE_TYPE_REGULAR:
      if (!compare_regular (source, a, staged, b, &equal, cancellable, error))
        return FALSE;
      return equal || mismatch (source, error);
    case G_FILE_TYPE_DIRECTORY:
      return verify_directory (source, staged, cancellable, error);
    case G_FILE_TYPE_SYMBOLIC_LINK:
      if (g_file_info_get_symlink_target (a) && g_file_info_get_symlink_target (b))
        return !g_strcmp0 (g_file_info_get_symlink_target (a), g_file_info_get_symlink_target (b)) ||
               mismatch (source, error);
      break;
    default:
      break;
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                       "The filesystem cannot verify this type of entry.");
  return FALSE;
}

static gboolean
check_original (GFile *destination, GFileInfo *expected, GCancellable *cancellable, GError **error)
{
  static const char * const attributes[] = {
    "id::file", "unix::mode", "etag::value", "standard::size",
    "time::modified", "time::modified-usec", "time::modified-nsec",
    "time::changed", "time::changed-usec", "time::changed-nsec", NULL
  };
  if (entry_type (expected) != G_FILE_TYPE_REGULAR ||
      (!g_file_info_has_attribute (expected, G_FILE_ATTRIBUTE_ETAG_VALUE) &&
       !g_file_info_has_attribute (expected, G_FILE_ATTRIBUTE_TIME_MODIFIED)))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "Backups require a regular file with a verifiable modification time or ETag.");
      return FALSE;
    }

  g_autoptr(GFileInfo) current = g_file_query_info (
    destination, CHECK_ATTRIBUTES ",id::file,unix::mode,etag::value,time::*",
    NOFOLLOW, cancellable, error);
  if (!current)
    return FALSE;
  gboolean same = entry_type (current) == G_FILE_TYPE_REGULAR;
  for (guint i = 0; same && attributes[i]; i++)
    {
      if (!g_file_info_has_attribute (expected, attributes[i]))
        continue;
      g_autofree char *before = g_file_info_get_attribute_as_string (expected, attributes[i]);
      g_autofree char *now = g_file_info_get_attribute_as_string (current, attributes[i]);
      same = before && g_strcmp0 (before, now) == 0;
    }
  if (!same)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                         "The destination changed before the backup was ready.");
  return same;
}

/* Publish using the backend's native move without overwrite. Never
 * replace a pre-existing backup or take another planned item's name. */
static GFile *
publish_backup (GFile *payload, GFile *parent, GFile *destination,
                GHashTable *reserved, GCancellable *cancellable, GError **error)
{
  g_autofree char *base = g_file_get_basename (destination);
  g_autofree char *first = g_strconcat (base[0] == '.' ? "Backup of " : "", base, ".bak", NULL);
  for (guint i = 1; i < G_MAXUINT; i++)
    {
      if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return NULL;
      g_autofree char *name = i == 1 ? g_strdup (first) : g_strdup_printf ("%s.%u", first, i);
      g_autoptr(GFile) backup = g_file_get_child (parent, name);
      if (reserved && g_hash_table_contains (reserved, backup))
        continue;

      g_autoptr(GError) local_error = NULL;
      if (g_file_move (payload, backup,
                       G_FILE_COPY_NO_FALLBACK_FOR_MOVE | G_FILE_COPY_NOFOLLOW_SYMLINKS,
                       NULL, NULL, NULL, &local_error))
        return g_steal_pointer (&backup);
      if (!g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_EXISTS) &&
          !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY))
        {
          g_propagate_error (error, g_steal_pointer (&local_error));
          return NULL;
        }
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS, "No unused backup name was found.");
  return NULL;
}

static void
cleanup (GFile *file)
{
  g_autoptr(GError) error = NULL;
  if (!g_file_delete (file, NULL, &error) &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    g_warning ("Could not clean up backup staging: %s", error->message);
}

GFile *
transfer_backup_file (GFile *destination, GFileInfo *expected,
                      GHashTable *reserved, GCancellable *cancellable, GError **error)
{
  if (!check_original (destination, expected, cancellable, error))
    return NULL;

  g_autoptr(GFile) parent = g_file_get_parent (destination);
  if (!parent)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "There is no parent folder for a backup.");
      return NULL;
    }
  g_autoptr(GFile) stage = file_move_make_stage (parent, ".commander-backup-", cancellable, error);
  if (!stage)
    return NULL;
  g_autoptr(GFile) payload = g_file_get_child (stage, "item");
  GFile *backup = NULL;
  if (g_file_copy (destination, payload, G_FILE_COPY_ALL_METADATA | G_FILE_COPY_NOFOLLOW_SYMLINKS,
                   cancellable, NULL, NULL, error) &&
      transfer_verify_copy (destination, payload, cancellable, error) &&
      check_original (destination, expected, cancellable, error))
    backup = publish_backup (payload, parent, destination, reserved, cancellable, error);

  if (!backup)
    cleanup (payload);
  cleanup (stage);
  return backup;
}
