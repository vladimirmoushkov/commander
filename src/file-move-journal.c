#include "file-move-journal.h"

#include <errno.h>
#include <glib/gstdio.h>

#define RENAME_FLAGS (G_FILE_COPY_NO_FALLBACK_FOR_MOVE | G_FILE_COPY_NOFOLLOW_SYMLINKS)
#define RENAME_ATTRIBUTES "standard::type,id::file,etag::value,time::modified,time::modified-usec"

typedef struct
{
  GFile *from;
  GFile *to;
  GFileInfo *info;
} FileMove;

struct _FileMoveJournal
{
  GPtrArray *moves;
};

GFile *
file_move_make_stage (GFile *parent, const char *prefix,
                      GCancellable *cancellable, GError **error)
{
  if (cancellable != NULL && g_cancellable_set_error_if_cancelled (cancellable, error))
    return NULL;

  const char *path = g_file_peek_path (parent);
  if (path != NULL)
    {
      g_autofree char *name = g_strconcat (prefix, "XXXXXX", NULL);
      g_autofree char *stage_path = g_build_filename (path, name, NULL);
      if (g_mkdtemp (stage_path) != NULL)
        return g_file_new_for_path (stage_path);

      int saved_errno = errno;
      g_set_error_literal (error, G_IO_ERROR, g_io_error_from_errno (saved_errno),
                           g_strerror (saved_errno));
      return NULL;
    }

  g_autofree char *id = g_uuid_string_random ();
  g_autofree char *name = g_strconcat (prefix, id, NULL);
  g_autoptr(GFile) stage = g_file_get_child (parent, name);
  if (!g_file_make_directory (stage, cancellable, error))
    return NULL;
  return g_steal_pointer (&stage);
}

static void
file_move_free (gpointer data)
{
  FileMove *move = data;
  g_clear_object (&move->from);
  g_object_unref (move->to);
  g_clear_object (&move->info);
  g_free (move);
}

FileMoveJournal *
file_move_journal_new (void)
{
  FileMoveJournal *journal = g_new (FileMoveJournal, 1);
  journal->moves = g_ptr_array_new_with_free_func (file_move_free);
  return journal;
}

void
file_move_journal_free (FileMoveJournal *journal)
{
  g_ptr_array_unref (journal->moves);
  g_free (journal);
}

gboolean
file_move_journal_move (FileMoveJournal *journal, GFile *from, GFile *to,
                        GError **error)
{
  g_autoptr(GFileInfo) info = g_file_query_info (
    from, RENAME_ATTRIBUTES, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
  if (info == NULL)
    return FALSE;
  if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_ID_FILE) &&
      g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ETAG_VALUE) == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "The filesystem cannot verify files for rollback");
      return FALSE;
    }
  if (!g_file_move (from, to, RENAME_FLAGS, NULL, NULL, NULL, error))
    return FALSE;

  FileMove *move = g_new (FileMove, 1);
  *move = (FileMove) { g_object_ref (from), g_object_ref (to),
                       g_steal_pointer (&info) };
  g_ptr_array_add (journal->moves, move);
  return TRUE;
}

gboolean
file_move_journal_make_directory (FileMoveJournal *journal, GFile *directory,
                                  GError **error)
{
  const char *path = g_file_peek_path (directory);
  if (path != NULL)
    {
      if (g_mkdir (path, 0700) != 0)
        {
          int saved_errno = errno;
          g_set_error_literal (error, G_IO_ERROR, g_io_error_from_errno (saved_errno),
                               g_strerror (saved_errno));
          return FALSE;
        }
    }
  else if (!g_file_make_directory (directory, NULL, error))
    return FALSE;

  FileMove *move = g_new (FileMove, 1);
  *move = (FileMove) { NULL, g_object_ref (directory),
                       g_file_query_info (directory, G_FILE_ATTRIBUTE_ID_FILE,
                                          G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                          NULL, NULL) };
  g_ptr_array_add (journal->moves, move);
  return TRUE;
}

static gboolean
same_moved_entry (GFileInfo *before, GFileInfo *current)
{
  if (g_file_info_get_file_type (before) != g_file_info_get_file_type (current))
    return FALSE;

  const char *id = g_file_info_get_attribute_string (before, G_FILE_ATTRIBUTE_ID_FILE);
  if (id == NULL)
    return g_strcmp0 (g_file_info_get_attribute_string (before, G_FILE_ATTRIBUTE_ETAG_VALUE),
                      g_file_info_get_attribute_string (current, G_FILE_ATTRIBUTE_ETAG_VALUE)) == 0;

  return g_strcmp0 (id, g_file_info_get_attribute_string (
                         current, G_FILE_ATTRIBUTE_ID_FILE)) == 0 &&
         g_file_info_get_attribute_uint64 (before, G_FILE_ATTRIBUTE_TIME_MODIFIED) ==
         g_file_info_get_attribute_uint64 (current, G_FILE_ATTRIBUTE_TIME_MODIFIED) &&
         g_file_info_get_attribute_uint32 (before, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC) ==
         g_file_info_get_attribute_uint32 (current, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
}

static gboolean
remove_created_directory (FileMove *move, GFileInfo *current, GError **error)
{
  const char *id = move->info != NULL ? g_file_info_get_attribute_string (
    move->info, G_FILE_ATTRIBUTE_ID_FILE) : NULL;
  if (id == NULL || g_file_info_get_file_type (current) != G_FILE_TYPE_DIRECTORY ||
      g_strcmp0 (id, g_file_info_get_attribute_string (current,
                                                      G_FILE_ATTRIBUTE_ID_FILE)) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                           "The new directory could not be verified");
      return FALSE;
    }

  g_autoptr(GFileEnumerator) children = g_file_enumerate_children (
    move->to, G_FILE_ATTRIBUTE_STANDARD_NAME, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
    NULL, error);
  if (children == NULL)
    return FALSE;
  g_autoptr(GFileInfo) child = g_file_enumerator_next_file (children, NULL, error);
  if (child != NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_EMPTY,
                           "The new directory contains other files");
      return FALSE;
    }
  if (*error != NULL)
    return FALSE;
  return g_file_delete (move->to, NULL, error);
}

static gboolean
undo_move (FileMove *move, GError **error)
{
  g_autoptr(GFileInfo) current = g_file_query_info (
    move->to, RENAME_ATTRIBUTES, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
  if (current == NULL)
    return FALSE;
  if (move->from == NULL)
    return remove_created_directory (move, current, error);
  if (!same_moved_entry (move->info, current))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                           "The entry changed during the operation");
      return FALSE;
    }
  return g_file_move (move->to, move->from, RENAME_FLAGS, NULL, NULL, NULL, error);
}

gboolean
file_move_journal_rollback (FileMoveJournal *journal, GError **error)
{
  g_autoptr(GError) first_error = NULL;
  for (guint i = journal->moves->len; i > 0; i--)
    {
      FileMove *move = g_ptr_array_index (journal->moves, i - 1);
      g_autoptr(GError) move_error = NULL;
      if (!undo_move (move, &move_error) && first_error == NULL)
        {
          g_autofree char *name = g_file_get_parse_name (move->to);
          g_prefix_error (&move_error, "Could not restore “%s”: ", name);
          first_error = g_steal_pointer (&move_error);
        }
    }

  if (first_error == NULL)
    return TRUE;
  g_propagate_error (error, g_steal_pointer (&first_error));
  return FALSE;
}
