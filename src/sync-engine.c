#include "sync-engine.h"
#include "operations.h"
#include "transfer-safety.h"

#include <stdlib.h>
#include <string.h>

/* Bound both recursion and the number of rows shown at once. Never expose
 * a partial plan when a scan fails or would exceed these limits. */
#define MAX_DEPTH 128
#define MAX_DIFFERENCES 2000
#define NOFOLLOW G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS

static void
entry_free (gpointer data)
{
  SyncEntry *entry = data;
  for (int i = 0; i < 2; i++)
    {
      g_clear_object (&entry->files[i]);
      g_clear_object (&entry->info[i]);
      g_free (entry->parent_id[i]);
    }
  g_free (entry->relative);
  g_free (entry);
}

static GFileType
entry_type (GFileInfo *info)
{
  if (!info)
    return G_FILE_TYPE_UNKNOWN;
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK) &&
      g_file_info_get_is_symlink (info))
    return G_FILE_TYPE_SYMBOLIC_LINK;
  return g_file_info_get_file_type (info);
}

/* Never follow a replaced subdirectory on the way to a previewed path.
 * For local folders check the whole resolved path, including the roots.
 * GVfs does not necessarily expose stable file IDs, so also check types. */
static GFileInfo *
check_directory (GFile *file, GCancellable *cancel, GError **error)
{
  const char *path = g_file_peek_path (file);
  if (path)
    {
      g_autofree char *resolved = realpath (path, NULL);
      if (resolved && !g_str_equal (path, resolved))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                               "Open the original folders instead of symbolic links.");
          return NULL;
        }
    }
  g_autoptr (GFileInfo) info = g_file_query_info (
    file, "standard::type,standard::is-symlink,id::file", NOFOLLOW, cancel, error);
  if (!info)
    return NULL;
  if (entry_type (info) != G_FILE_TYPE_DIRECTORY)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                           "A folder was replaced. Compare again.");
      return NULL;
    }
  return g_steal_pointer (&info);
}

gboolean
sync_check_parents (SyncEntry *entry, GCancellable *cancel, GError **error)
{
  for (int i = 0; i < 2; i++)
    {
      g_autoptr (GFile) dir = g_file_get_parent (entry->files[i]);
      g_autoptr (GFileInfo) info = check_directory (dir, cancel, error);
      if (!info)
        return FALSE;
      if (entry->parent_id[i] &&
          g_strcmp0 (entry->parent_id[i],
                     g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILE)))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                               "A folder changed since comparison. Compare again.");
          return FALSE;
        }
      if (!g_file_is_native (dir))
        for (const char *p = entry->relative; (p = strchr (p, '/')); p++)
          {
            GFile *parent = g_file_get_parent (dir);
            g_object_unref (dir);
            dir = parent;
            g_autoptr (GFileInfo) ancestor = check_directory (dir, cancel, error);
            if (!ancestor)
              return FALSE;
          }
    }
  return TRUE;
}

static char *
digest (GFile *file, GCancellable *cancel, GError **error)
{
  g_autoptr (GFileInputStream) stream = g_file_read (file, cancel, error);
  if (!stream)
    return NULL;
  g_autoptr (GChecksum) checksum = g_checksum_new (G_CHECKSUM_SHA256);
  guint8 buffer[65536];
  gssize n;
  while ((n = g_input_stream_read (G_INPUT_STREAM (stream), buffer, sizeof buffer,
                                   cancel, error)) > 0)
    g_checksum_update (checksum, buffer, n);
  return n < 0 ? NULL : g_strdup (g_checksum_get_string (checksum));
}

static GHashTable *
children (GFile *dir, GCancellable *cancel, GError **error)
{
  g_autoptr (GFileEnumerator) iter = g_file_enumerate_children (
    dir, TRANSFER_ATTRIBUTES ",standard::name,standard::is-symlink",
    NOFOLLOW, cancel, error);
  if (!iter)
    return NULL;
  g_autoptr (GHashTable) entries = g_hash_table_new_full (
    g_str_hash, g_str_equal, NULL, g_object_unref);
  GFileInfo *info;
  while ((info = g_file_enumerator_next_file (iter, cancel, error)))
    g_hash_table_insert (entries, (gpointer) g_file_info_get_name (info), info);
  return *error ? NULL : g_steal_pointer (&entries);
}

typedef struct
{
  GPtrArray *entries;
  gboolean checksum;
  GCancellable *cancel;
} Scan;

static gboolean
compare_dir (Scan *scan, GFile *a, GFile *b, const char *relative,
             guint depth, GError **error)
{
  if (depth > MAX_DEPTH)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "The folder tree is too deep. Compare a subfolder instead.");
      return FALSE;
    }
  g_autoptr (GFileInfo) parent_a = check_directory (a, scan->cancel, error);
  if (!parent_a)
    return FALSE;
  g_autoptr (GFileInfo) parent_b = check_directory (b, scan->cancel, error);
  if (!parent_b)
    return FALSE;
  const char *id_a = g_file_info_get_attribute_string (parent_a, G_FILE_ATTRIBUTE_ID_FILE);
  const char *id_b = g_file_info_get_attribute_string (parent_b, G_FILE_ATTRIBUTE_ID_FILE);
  if ((id_a && !g_strcmp0 (id_a, id_b)) || g_file_equal (a, b) ||
      g_file_has_prefix (a, b) || g_file_has_prefix (b, a))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "Choose separate folders. Neither can contain the other.");
      return FALSE;
    }

  g_autoptr (GHashTable) left = children (a, scan->cancel, error);
  if (!left)
    return FALSE;
  g_autoptr (GHashTable) right = children (b, scan->cancel, error);
  if (!right)
    return FALSE;
  GHashTable *sides[] = { left, right };
  for (int side = 0; side < 2; side++)
    {
      GHashTableIter iter;
      gpointer key;
      g_hash_table_iter_init (&iter, sides[side]);
      while (g_hash_table_iter_next (&iter, &key, NULL))
        {
          if (g_cancellable_set_error_if_cancelled (scan->cancel, error))
            return FALSE;
          const char *name = key;
          GFileInfo *x = g_hash_table_lookup (left, name);
          if (side && x)
            continue;
          GFileInfo *y = g_hash_table_lookup (right, name);
          GFileType tx = entry_type (x), ty = entry_type (y);
          g_autoptr (GFile) fa = g_file_get_child (a, name);
          g_autoptr (GFile) fb = g_file_get_child (b, name);
          g_autofree char *path = g_build_filename (relative, name, NULL);
          SyncState state;
          if (tx == G_FILE_TYPE_DIRECTORY && ty == G_FILE_TYPE_DIRECTORY)
            {
              if (!compare_dir (scan, fa, fb, path, depth + 1, error))
                return FALSE;
              continue;
            }
          if ((x && tx != G_FILE_TYPE_REGULAR && tx != G_FILE_TYPE_DIRECTORY) ||
              (y && ty != G_FILE_TYPE_REGULAR && ty != G_FILE_TYPE_DIRECTORY))
            state = SYNC_UNSUPPORTED;
          else if (!x || !y)
            state = x ? SYNC_ONLY_A : SYNC_ONLY_B;
          else if (tx != ty)
            state = SYNC_TYPE_CONFLICT;
          else
            {
              int modified = transfer_compare_modified (x, y);
              gboolean known = g_file_info_has_attribute (x, G_FILE_ATTRIBUTE_STANDARD_SIZE) &&
                               g_file_info_has_attribute (y, G_FILE_ATTRIBUTE_STANDARD_SIZE);
              gboolean same_size = known && g_file_info_get_size (x) == g_file_info_get_size (y);
              if (scan->checksum && (same_size || !known))
                {
                  g_autofree char *first = digest (fa, scan->cancel, error);
                  if (!first)
                    return FALSE;
                  g_autofree char *second = digest (fb, scan->cancel, error);
                  if (!second)
                    return FALSE;
                  if (g_str_equal (first, second))
                    continue;
                }
              else if (same_size && !modified &&
                       g_file_info_has_attribute (x, G_FILE_ATTRIBUTE_TIME_MODIFIED) &&
                       g_file_info_has_attribute (y, G_FILE_ATTRIBUTE_TIME_MODIFIED))
                continue;
              state = modified > 0 ? SYNC_NEWER_A : modified < 0 ? SYNC_NEWER_B
                                                               : SYNC_DIFFERENT;
            }

          if (scan->entries->len >= MAX_DIFFERENCES)
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                   "Over 2,000 differences. Compare a smaller folder.");
              return FALSE;
            }
          SyncEntry *entry = g_new0 (SyncEntry, 1);
          entry->state = state;
          entry->relative = g_steal_pointer (&path);
          entry->files[0] = g_steal_pointer (&fa);
          entry->files[1] = g_steal_pointer (&fb);
          entry->info[0] = x ? g_object_ref (x) : NULL;
          entry->info[1] = y ? g_object_ref (y) : NULL;
          entry->parent_id[0] = g_strdup (id_a);
          entry->parent_id[1] = g_strdup (id_b);
          entry->from = -1;
          g_ptr_array_add (scan->entries, entry);
        }
    }
  return TRUE;
}

static gint
by_path (gconstpointer a, gconstpointer b)
{
  const SyncEntry *x = *(SyncEntry * const *) a, *y = *(SyncEntry * const *) b;
  return strcmp (x->relative, y->relative);
}

GPtrArray *
sync_compare (GFile *a, GFile *b, gboolean checksum, GCancellable *cancel, GError **error)
{
  g_autoptr (GPtrArray) entries = g_ptr_array_new_with_free_func (entry_free);
  Scan scan = { entries, checksum, cancel };
  if (!compare_dir (&scan, a, b, "", 0, error))
    return NULL;
  g_ptr_array_sort (entries, by_path);
  return g_steal_pointer (&entries);
}
