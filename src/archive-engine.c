#include "archive-engine.h"
#include "file-move-journal.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

/* Bound decoded bytes as well as declared sizes. Raw gzip streams may
 * have no reliable length. Keep recursive staging cleanup bounded too. */
#define MAX_BYTES (G_GUINT64_CONSTANT (1) << 30)
#define MAX_ITEMS 10000
#define MAX_DEPTH 64

typedef struct archive Archive;
typedef struct archive_entry Entry;
G_DEFINE_AUTOPTR_CLEANUP_FUNC (Archive, archive_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (Entry, archive_entry_free)

typedef struct
{
  ArchiveIndex *index;
  GCancellable *cancel;
  guint64 total;
  /* During extraction only. Selection contains children of folder. */
  GHashTable *selection;
  const char *folder;
  const char *stage;
  /* During add or create. */
  Archive *writer;
  int output_fd;
} Scan;

static gboolean
fail (GError **error, const char *text)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, text);
  return FALSE;
}

static gboolean
archive_error (Archive *a, GError **error)
{
  const char *message = archive_error_string (a);
  g_autofree char *valid = g_utf8_make_valid (message ? message : "Invalid archive", -1);
  return fail (error, valid);
}

static gboolean
changed (const GStatBuf *expected, const GStatBuf *actual)
{
  return expected->st_dev != actual->st_dev || expected->st_ino != actual->st_ino ||
         expected->st_size != actual->st_size || expected->st_mtime != actual->st_mtime ||
         expected->st_mtim.tv_nsec != actual->st_mtim.tv_nsec;
}

static int
open_input (GFile *file, GStatBuf *stamp, GError **error)
{
  const char *path = g_file_peek_path (file);
  if (!path)
    {
      fail (error, "Open a local file to work with archives.");
      return -1;
    }
  g_autofd int fd = g_open (path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0);
  if (fd < 0 || fstat (fd, stamp) != 0)
    {
      fail (error, g_strerror (errno));
      return -1;
    }
  if (!S_ISREG (stamp->st_mode))
    {
      fail (error, "Only regular files can be opened or added.");
      return -1;
    }
  return g_steal_fd (&fd);
}

static gboolean
check_original (GFile *file, const GStatBuf *stamp, GError **error)
{
  GStatBuf now;
  if (g_lstat (g_file_peek_path (file), &now) != 0 || changed (stamp, &now))
    return fail (error, "The archive changed. Reopen it and try again.");
  return TRUE;
}

void
archive_index_free (ArchiveIndex *index)
{
  g_hash_table_unref (index->items);
  g_free (index);
}

/* Never use archive_write_disk or restore links, owners or device nodes.
 * All output paths start below a private directory and derive only from
 * checked components. Reject conflicting file/parent names in either order. */
static char *
normalize_path (const char *name, GError **error)
{
  if (!name || !g_utf8_validate (name, -1, NULL) || strlen (name) > 1024 ||
      name[0] == '/' || strchr (name, '\\'))
    {
      fail (error, "Unsafe or invalid archive path.");
      return NULL;
    }
  g_auto(GStrv) parts = g_strsplit (name, "/", -1);
  g_autoptr(GString) path = g_string_new (NULL);
  guint depth = 0;
  for (guint i = 0; parts[i]; i++)
    {
      const char *part = parts[i];
      if (!*part || g_str_equal (part, "."))
        continue;
      if (g_str_equal (part, "..") || ++depth > MAX_DEPTH || strlen (part) > 255 ||
          (g_ascii_isalpha (part[0]) && part[1] == ':'))
        {
          fail (error, "Unsafe or excessively deep archive path.");
          return NULL;
        }
      if (path->len)
        g_string_append_c (path, '/');
      g_string_append (path, part);
    }
  return g_string_free (g_steal_pointer (&path), FALSE);
}

static ArchiveItem *
index_path (ArchiveIndex *index, const char *path, gboolean directory,
            gboolean implicit, GError **error)
{
  ArchiveItem *item = g_hash_table_lookup (index->items, path);
  if (item)
    {
      if (item->directory && directory && (implicit || item->implicit))
        {
          item->implicit &= implicit;
          return item;
        }
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                   "“%s” already exists in the archive.", path);
      return NULL;
    }
  if (strchr (path, '/'))
    {
      g_autofree char *parent = g_path_get_dirname (path);
      if (!index_path (index, parent, TRUE, TRUE, error))
        return NULL;
    }
  if (g_hash_table_size (index->items) >= MAX_ITEMS)
    {
      fail (error, "Archive exceeds the 10,000 item limit.");
      return NULL;
    }
  item = g_new0 (ArchiveItem, 1);
  item->directory = directory;
  item->implicit = implicit;
  g_hash_table_insert (index->items, g_strdup (path), item);
  return item;
}

static gboolean
reserve_bytes (Scan *s, guint64 size, GError **error)
{
  if (size > MAX_BYTES - s->total)
    return fail (error, "Uncompressed data exceeds the 1 GiB limit.");
  s->total += size;
  return TRUE;
}

static gboolean
start_writer (Scan *s, Archive *input, GError **error)
{
  int format = archive_format (input) & ARCHIVE_FORMAT_BASE_MASK;
  int filter = archive_filter_code (input, 0);
  gboolean zip = format == ARCHIVE_FORMAT_ZIP && filter == ARCHIVE_FILTER_NONE;
  gboolean tar = format == ARCHIVE_FORMAT_TAR &&
                 (filter == ARCHIVE_FILTER_NONE || filter == ARCHIVE_FILTER_GZIP ||
                  filter == ARCHIVE_FILTER_XZ || filter == ARCHIVE_FILTER_BZIP2 ||
                  filter == ARCHIVE_FILTER_ZSTD);
  s->index->writable_format = (zip || tar) && archive_filter_count (input) <= 2;
  if (!s->writer)
    return TRUE;
  if (!s->index->writable_format)
    return fail (error, "Only ZIP and TAR archives support adding files.");
  if ((zip ? archive_write_set_format_zip (s->writer)
           : archive_write_set_format_pax_restricted (s->writer)) != ARCHIVE_OK ||
      archive_write_add_filter (s->writer, filter) != ARCHIVE_OK ||
      archive_write_open_fd (s->writer, s->output_fd) != ARCHIVE_OK)
    return archive_error (s->writer, error);
  return TRUE;
}

/* Return the selected item's path relative to the currently browsed folder. */
static const char *
selected_path (Scan *s, const char *path)
{
  if (!s->selection)
    return NULL;
  if (*s->folder)
    {
      gsize len = strlen (s->folder);
      if (!g_str_has_prefix (path, s->folder) || path[len] != '/')
        return NULL;
      path += len + 1;
    }
  const char *slash = strchr (path, '/');
  g_autofree char *first = slash ? g_strndup (path, slash - path) : NULL;
  return g_hash_table_contains (s->selection, first ? first : path) ? path : NULL;
}

static gboolean
read_member (Scan *s, Archive *a, Entry *entry, const char *name, GError **error)
{
  g_autofree char *path = normalize_path (name, error);
  if (!path)
    return FALSE;
  gboolean directory = archive_entry_filetype (entry) == AE_IFDIR;
  if (!*path)
    return directory || fail (error, "Empty archive member name.");
  if (archive_entry_is_encrypted (entry) || archive_entry_symlink (entry) ||
      archive_entry_hardlink (entry) ||
      (!directory && archive_entry_filetype (entry) != AE_IFREG))
    {
      s->index->skipped++;
      s->index->writable_format = FALSE;
      if (s->writer)
        return fail (error, "Cannot rewrite archives containing links or special files.");
      return TRUE;
    }
  ArchiveItem *item = index_path (s->index, path, directory, FALSE, error);
  if (!item)
    return FALSE;
  if (archive_entry_size_is_set (entry) &&
      (guint64) archive_entry_size (entry) > MAX_BYTES - s->total)
    return fail (error, "Uncompressed data exceeds the 1 GiB limit.");

  const char *relative = selected_path (s, path);
  g_autoptr(GFileOutputStream) output = NULL;
  if (relative)
    {
      g_autofree char *dest = g_build_filename (s->stage, relative, NULL);
      g_autofree char *parent = g_path_get_dirname (dest);
      if (g_mkdir_with_parents (directory ? dest : parent, 0700) != 0)
        return fail (error, g_strerror (errno));
      if (!directory)
        {
          g_autoptr(GFile) file = g_file_new_for_path (dest);
          output = g_file_create (file, G_FILE_CREATE_PRIVATE, s->cancel, error);
          if (!output)
            return FALSE;
        }
    }

  if (s->writer && archive_write_header (s->writer, entry) != ARCHIVE_OK)
    return archive_error (s->writer, error);
  char buffer[65536];
  while (!directory)
    {
      if (g_cancellable_set_error_if_cancelled (s->cancel, error))
        return FALSE;
      la_ssize_t n = archive_read_data (a, buffer, sizeof buffer);
      if (n < 0)
        return archive_error (a, error);
      if (n == 0)
        break;
      if (!reserve_bytes (s, n, error))
        return FALSE;
      item->size += n;
      if (output && !g_output_stream_write_all (G_OUTPUT_STREAM (output), buffer, n,
                                                 NULL, s->cancel, error))
        return FALSE;
      if (s->writer && archive_write_data (s->writer, buffer, n) != n)
        return archive_error (s->writer, error);
    }
  if (!directory && archive_entry_size_is_set (entry) &&
      (guint64) archive_entry_size (entry) != item->size)
    return fail (error, "Truncated archive member.");
  if (s->writer && archive_write_finish_entry (s->writer) != ARCHIVE_OK)
    return archive_error (s->writer, error);
  return !output || g_output_stream_close (G_OUTPUT_STREAM (output), s->cancel, error);
}

static ArchiveIndex *
scan (Scan *s, GFile *file, const ArchiveIndex *expected, GError **error)
{
  g_autoptr(ArchiveIndex) index = g_new0 (ArchiveIndex, 1);
  s->index = index;
  index->items = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_autofd int fd = open_input (file, &index->stamp, error);
  if (fd < 0)
    return NULL;
  if (expected && changed (&expected->stamp, &index->stamp))
    {
      fail (error, "The archive changed. Reopen it and try again.");
      return NULL;
    }

  g_autoptr(Archive) a = archive_read_new ();
  archive_read_support_filter_gzip (a);
  archive_read_support_filter_bzip2 (a);
  archive_read_support_filter_xz (a);
  archive_read_support_filter_zstd (a);
  archive_read_support_format_zip (a);
  archive_read_support_format_tar (a);
  archive_read_support_format_7zip (a);
  archive_read_support_format_rar (a);
  archive_read_support_format_rar5 (a);
  archive_read_support_format_cpio (a);
  archive_read_support_format_iso9660 (a);
  /* Only allow fallback to a raw stream for standalone .gz files. */
  g_autofree char *base = g_file_get_basename (file);
  g_autofree char *lower = g_ascii_strdown (base, -1);
  if (g_str_has_suffix (lower, ".gz") && !g_str_has_suffix (lower, ".tar.gz"))
    {
      archive_read_support_format_raw (a);
      base[strlen (base) - 3] = 0;
    }
  if (archive_read_open_fd (a, fd, 65536) != ARCHIVE_OK)
    {
      archive_error (a, error);
      return NULL;
    }

  guint headers = 0;
  while (!g_cancellable_set_error_if_cancelled (s->cancel, error))
    {
      Entry *entry;
      int rc = archive_read_next_header (a, &entry);
      if (rc != ARCHIVE_OK && rc != ARCHIVE_EOF)
        {
          archive_error (a, error);
          return NULL;
        }
      if (!headers && !start_writer (s, a, error))
        return NULL;
      if (rc == ARCHIVE_EOF)
        {
          if (g_cancellable_set_error_if_cancelled (s->cancel, error) ||
              !check_original (file, &index->stamp, error))
            return NULL;
          return g_steal_pointer (&index);
        }
      if (++headers > MAX_ITEMS)
        {
          fail (error, "Archive exceeds the 10,000 item limit.");
          return NULL;
        }
      gboolean raw = archive_format (a) == ARCHIVE_FORMAT_RAW;
      if (raw && archive_filter_code (a, 0) != ARCHIVE_FILTER_GZIP)
        {
          fail (error, "Not a gzip stream.");
          return NULL;
        }
      if (!read_member (s, a, entry, raw ? base : archive_entry_pathname_utf8 (entry), error))
        return NULL;
    }
  return NULL;
}

ArchiveIndex *
archive_index_read (GFile *file, GCancellable *cancel, GError **error)
{
  Scan s = { .cancel = cancel };
  return scan (&s, file, NULL, error);
}

static void
discard_tree (const char *path)
{
  g_autoptr(GDir) dir = g_dir_open (path, 0, NULL);
  if (dir)
    {
      const char *name;
      while ((name = g_dir_read_name (dir)))
        {
          g_autofree char *child = g_build_filename (path, name, NULL);
          GStatBuf st;
          if (!g_lstat (child, &st) && S_ISDIR (st.st_mode))
            discard_tree (child);
          else
            g_unlink (child);
        }
    }
  g_rmdir (path);
}

GFile *
archive_extract_selection (GFile *file, const ArchiveIndex *index,
                           const char *folder, GHashTable *selection,
                           GCancellable *cancel, GError **error)
{
  g_autofree char *stage = g_dir_make_tmp ("commander-extract-XXXXXX", error);
  if (!stage)
    return NULL;
  Scan s = { .cancel = cancel, .selection = selection, .folder = folder, .stage = stage };
  g_autoptr(ArchiveIndex) result = scan (&s, file, index, error);
  if (!result)
    {
      discard_tree (stage);
      return NULL;
    }
  return g_file_new_for_path (stage);
}

/* Never add links or device nodes. Opening via open_input() also guards
 * against a file changing to a pipe or symlink after the initial stat. */
static gboolean
append_path (Scan *s, GFile *source, const char *folder, GFile *archive, GError **error)
{
  if (g_cancellable_set_error_if_cancelled (s->cancel, error))
    return FALSE;
  if (g_file_equal (source, archive) || g_file_has_prefix (archive, source))
    return fail (error, "Cannot add the archive or its parent to itself.");
  const char *path = g_file_peek_path (source);
  GStatBuf stamp;
  if (!path || g_lstat (path, &stamp) || !(S_ISREG (stamp.st_mode) || S_ISDIR (stamp.st_mode)))
    return fail (error, "Select local files or folders without links or special files.");

  g_autofree char *name = g_file_get_basename (source);
  g_autofree char *entry_path = *folder ? g_build_filename (folder, name, NULL) : g_strdup (name);
  g_autofree char *member = normalize_path (entry_path, error);
  if (!member)
    return FALSE;
  gboolean directory = S_ISDIR (stamp.st_mode);
  if (g_hash_table_contains (s->index->items, member))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                   "“%s” already exists in the archive.", member);
      return FALSE;
    }
  ArchiveItem *item = index_path (s->index, member, directory, FALSE, error);
  if (!item)
    return FALSE;
  g_autofd int fd = -1;
  if (!directory)
    {
      fd = open_input (source, &stamp, error);
      if (fd < 0 || !reserve_bytes (s, stamp.st_size, error))
        return FALSE;
      item->size = stamp.st_size;
    }
  g_autoptr(Entry) entry = archive_entry_new ();
  archive_entry_set_pathname_utf8 (entry, member);
  archive_entry_set_mode (entry, (stamp.st_mode & 0777) | (directory ? AE_IFDIR : AE_IFREG));
  archive_entry_set_size (entry, item->size);
  archive_entry_set_mtime (entry, stamp.st_mtime, stamp.st_mtim.tv_nsec);
  if (archive_write_header (s->writer, entry) != ARCHIVE_OK)
    return archive_error (s->writer, error);

  char buffer[65536];
  guint64 remaining = item->size;
  while (remaining)
    {
      if (g_cancellable_set_error_if_cancelled (s->cancel, error))
        return FALSE;
      ssize_t n = read (fd, buffer, MIN (sizeof buffer, remaining));
      if (n <= 0)
        return fail (error, n < 0 ? g_strerror (errno) : "File changed while being added.");
      if (archive_write_data (s->writer, buffer, n) != n)
        return archive_error (s->writer, error);
      remaining -= n;
    }
  if (archive_write_finish_entry (s->writer) != ARCHIVE_OK)
    return archive_error (s->writer, error);
  if (directory)
    {
      g_autoptr(GFileEnumerator) children = g_file_enumerate_children (
        source, G_FILE_ATTRIBUTE_STANDARD_NAME, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
        s->cancel, error);
      if (!children)
        return FALSE;
      GFile *child;
      do
        {
          if (!g_file_enumerator_iterate (children, NULL, &child, s->cancel, error))
            return FALSE;
          if (child && !append_path (s, child, member, archive, error))
            return FALSE;
        }
      while (child);
    }
  GStatBuf now;
  if (g_lstat (path, &now) || changed (&stamp, &now))
    return fail (error, "File changed while being added.");
  return TRUE;
}

static ArchiveIndex *
rewrite (GFile *file, const ArchiveIndex *index, const char *folder, GList *files,
         GFile *output, GCancellable *cancel, GError **error)
{
  g_autofd int fd = g_open (g_file_peek_path (output), O_CREAT | O_EXCL | O_WRONLY |
                            O_CLOEXEC, 0600);
  if (fd < 0)
    {
      fail (error, g_strerror (errno));
      return NULL;
    }
  g_autoptr(Archive) writer = archive_write_new ();
  Scan s = { .cancel = cancel, .writer = writer, .output_fd = fd };
  g_autoptr(ArchiveIndex) updated = NULL;
  if (index)
    updated = scan (&s, file, index, error);
  else
    {
      if (archive_write_set_format_zip (writer) != ARCHIVE_OK ||
          archive_write_open_fd (writer, fd) != ARCHIVE_OK)
        {
          archive_error (writer, error);
          return NULL;
        }
      s.index = updated = g_new0 (ArchiveIndex, 1);
      updated->items = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
      updated->writable_format = TRUE;
    }
  if (!updated)
    return NULL;
  for (GList *p = files; p; p = p->next)
    if (!append_path (&s, p->data, folder, file, error))
      return NULL;
  if (archive_write_close (writer) != ARCHIVE_OK)
    {
      archive_error (writer, error);
      return NULL;
    }
  if ((index && fchmod (fd, index->stamp.st_mode & 0777)) || fsync (fd) ||
      fstat (fd, &updated->stamp))
    {
      fail (error, g_strerror (errno));
      return NULL;
    }
  if (!g_close (g_steal_fd (&fd), error))
    return NULL;
  return g_steal_pointer (&updated);
}

gboolean
archive_create_zip (GFile *file, GList *files, GCancellable *cancel, GError **error)
{
  g_autoptr(GFile) parent = g_file_get_parent (file);
  if (!parent || !g_file_is_native (parent) || !files)
    return fail (error, "Select local files or folders to create an archive.");
  if (g_file_query_exists (file, cancel))
    return fail (error, "An item already exists with this name.");
  g_autoptr(GFile) stage = file_move_make_stage (parent, ".commander-archive-", cancel, error);
  if (!stage)
    return FALSE;
  g_autoptr(GFile) output = g_file_get_child (stage, "new.zip");
  g_autoptr(ArchiveIndex) created = rewrite (file, NULL, "", files, output, cancel, error);
  gboolean ok = created && !g_cancellable_set_error_if_cancelled (cancel, error) &&
    g_file_move (output, file, G_FILE_COPY_NO_FALLBACK_FOR_MOVE | G_FILE_COPY_NOFOLLOW_SYMLINKS,
                 NULL, NULL, NULL, error);
  if (!ok)
    g_file_delete (output, NULL, NULL);
  g_file_delete (stage, NULL, NULL);
  return ok;
}

ArchiveIndex *
archive_add_files (GFile *file, const ArchiveIndex *index, const char *folder,
                   GList *files, GFile **backup, GCancellable *cancel, GError **error)
{
  g_autoptr(GFile) parent = g_file_get_parent (file);
  g_autoptr(GFile) stage = file_move_make_stage (parent, ".commander-archive-", cancel, error);
  if (!stage)
    return NULL;
  g_autoptr(GFile) output = g_file_get_child (stage, "updated");
  g_autoptr(ArchiveIndex) updated = rewrite (file, index, folder, files, output, cancel, error);
  g_autoptr(FileMoveJournal) journal = file_move_journal_new ();
  g_autofree char *base = g_file_get_basename (file);
  g_autoptr(GFile) saved = NULL;
  if (updated && !g_cancellable_set_error_if_cancelled (cancel, error) &&
      check_original (file, &index->stamp, error))
    {
      /* Keep the original in case of metadata differences. Never replace
       * an earlier backup or discard the original on publication failure. */
      for (guint n = 1; n <= 100; n++)
        {
          g_autofree char *suffix = n == 1 ? g_strdup (".bak") : g_strdup_printf (".bak-%u", n);
          g_autofree char *name = g_strconcat (base, suffix, NULL);
          g_clear_object (&saved);
          saved = g_file_get_child (parent, name);
          if (!g_file_query_exists (saved, NULL))
            break;
        }
      if (file_move_journal_move (journal, file, saved, error) &&
          check_original (saved, &index->stamp, error) &&
          file_move_journal_move (journal, output, file, error))
        {
          *backup = g_steal_pointer (&saved);
          g_file_delete (stage, NULL, NULL);
          return g_steal_pointer (&updated);
        }
      g_autoptr(GError) rollback = NULL;
      if (!file_move_journal_rollback (journal, &rollback))
        g_prefix_error (error, "%s. Original retained at %s. ", rollback->message,
                        g_file_peek_path (saved));
    }
  g_file_delete (output, NULL, NULL);
  g_file_delete (stage, NULL, NULL);
  return NULL;
}
