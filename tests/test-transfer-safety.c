#include "transfer-safety.h"

#include <glib/gstdio.h>
#include <string.h>

#define SNAPSHOT_ATTRIBUTES "standard::type,id::file,unix::mode,etag::value,standard::size," \
  "time::modified,time::modified-usec,time::modified-nsec,time::changed,time::changed-usec,time::changed-nsec"

static GFile *
temporary_folder (void)
{
  g_autoptr(GError) error = NULL;
  g_autofree char *dir = g_dir_make_tmp ("commander-transfer-XXXXXX", &error);
  g_assert_no_error (error);
  return g_file_new_for_path (dir);
}

static void
write_bytes (GFile *file, const char *bytes, gssize n)
{
  g_autoptr(GError) error = NULL;
  g_assert_true (g_file_set_contents (g_file_peek_path (file), bytes, n, &error));
  g_assert_no_error (error);
}

static void
assert_contents (GFile *file, const char *expected)
{
  g_autofree char *contents = NULL;
  gsize n;
  g_assert_true (g_file_load_contents (file, NULL, &contents, &n, NULL, NULL));
  g_assert_cmpmem (contents, n, expected, strlen (expected));
}

static GFileInfo *
snapshot (GFile *file)
{
  g_autoptr(GError) error = NULL;
  GFileInfo *info = g_file_query_info (file, SNAPSHOT_ATTRIBUTES,
                                       G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, &error);
  g_assert_no_error (error);
  return info;
}

static void
remove_entry (GFile *file)
{
  g_autoptr(GError) error = NULL;
  g_assert_true (g_file_delete (file, NULL, &error));
  g_assert_no_error (error);
}

static void
assert_mismatch (GFile *source, GFile *copy)
{
  g_autoptr(GError) error = NULL;
  g_assert_false (transfer_verify_copy (source, copy, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
}

static void
test_modified (void)
{
  g_autoptr(GFileInfo) left = g_file_info_new ();
  g_autoptr(GFileInfo) right = g_file_info_new ();
  g_file_info_set_attribute_uint64 (left, "time::modified", 100);
  g_file_info_set_attribute_uint32 (left, "time::modified-usec", 1);
  g_file_info_set_attribute_uint32 (left, "time::modified-nsec", 1200);
  g_assert_cmpint (transfer_compare_modified (left, right), ==, 0);
  g_file_info_set_attribute_uint64 (right, "time::modified", 100);
  g_assert_cmpint (transfer_compare_modified (left, right), ==, 0);
  g_file_info_set_attribute_uint32 (right, "time::modified-usec", 2);
  g_assert_cmpint (transfer_compare_modified (left, right), <, 0);
  g_file_info_set_attribute_uint32 (right, "time::modified-usec", 1);
  g_file_info_set_attribute_uint32 (right, "time::modified-nsec", 1100);
  g_assert_cmpint (transfer_compare_modified (left, right), >, 0);
  g_assert_cmpint (transfer_compare_modified (right, left), <, 0);
}

static void
test_bytes (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) a = g_file_get_child (dir, "source");
  g_autoptr(GFile) b = g_file_get_child (dir, "copy");
  g_autoptr(GError) error = NULL;
  const gsize n = 3 * 65536;
  g_autofree char *bytes = g_malloc0 (n);
  bytes[n - 1] = 'a';
  gboolean equal;

  write_bytes (a, "", 0);
  write_bytes (b, "", 0);
  g_assert_true (transfer_files_equal (a, b, &equal, NULL, &error));
  g_assert_true (equal);
  write_bytes (a, bytes, n);
  write_bytes (b, bytes, n);
  g_assert_true (transfer_files_equal (a, b, &equal, NULL, &error));
  g_assert_true (equal);
  g_assert_true (transfer_verify_copy (a, b, NULL, &error));
  bytes[n - 1] = 'b';
  write_bytes (b, bytes, n);
  g_assert_true (transfer_files_equal (a, b, &equal, NULL, &error));
  g_assert_false (equal);
  assert_mismatch (a, b);
  write_bytes (b, bytes, n - 1);
  g_assert_true (transfer_files_equal (a, b, &equal, NULL, &error));
  g_assert_false (equal);
  assert_mismatch (a, b);
  remove_entry (b);
  g_assert_false (transfer_files_equal (a, b, &equal, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  remove_entry (a);
  remove_entry (dir);
}

static void
test_directory (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) a = g_file_get_child (dir, "source");
  g_autoptr(GFile) b = g_file_get_child (dir, "copy");
  g_autoptr(GFile) d = g_file_get_child (a, "nested");
  g_autoptr(GFile) e = g_file_get_child (b, "nested");
  g_autoptr(GFile) x = g_file_get_child (d, ".file");
  g_autoptr(GFile) y = g_file_get_child (e, ".file");
  g_autoptr(GFile) z = g_file_get_child (e, ".FILE");
  g_autoptr(GError) error = NULL;

  g_assert_true (g_file_make_directory_with_parents (d, NULL, &error));
  g_assert_true (g_file_make_directory_with_parents (e, NULL, &error));
  g_assert_true (transfer_verify_copy (a, b, NULL, &error));
  write_bytes (x, "data", -1);
  assert_mismatch (a, b);
  write_bytes (z, "data", -1);
  assert_mismatch (a, b);
  write_bytes (y, "data", -1);
  assert_mismatch (a, b);
  remove_entry (z);
  g_assert_true (transfer_verify_copy (a, b, NULL, &error));
  write_bytes (y, "DATA", -1);
  assert_mismatch (a, b);
  remove_entry (x);
  remove_entry (y);
  remove_entry (d);
  write_bytes (d, "data", -1);
  assert_mismatch (a, b);
  remove_entry (d);
  remove_entry (e);
  remove_entry (a);
  remove_entry (b);
  remove_entry (dir);
}

static void
test_links (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) a = g_file_get_child (dir, "source");
  g_autoptr(GFile) b = g_file_get_child (dir, "copy");
  g_autoptr(GError) error = NULL;
  gboolean equal;
  g_assert_true (g_file_make_symbolic_link (a, "missing", NULL, &error));
  g_assert_true (g_file_make_symbolic_link (b, "missing", NULL, &error));
  g_assert_true (transfer_verify_copy (a, b, NULL, &error));
  g_assert_false (transfer_files_equal (a, b, &equal, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_clear_error (&error);
  remove_entry (b);
  g_assert_true (g_file_make_symbolic_link (b, "other", NULL, &error));
  assert_mismatch (a, b);
  remove_entry (b);
  write_bytes (b, "missing", -1);
  assert_mismatch (a, b);
  remove_entry (a);
  remove_entry (b);
  remove_entry (dir);
}

static void
test_backup (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) original = g_file_get_child (dir, "notes.txt");
  g_autoptr(GFile) old = g_file_get_child (dir, "notes.txt.bak");
  g_autoptr(GFile) planned = g_file_get_child (dir, "notes.txt.bak.2");
  g_autoptr(GFile) link = g_file_get_child (dir, "notes.txt.bak.3");
  g_autoptr(GFile) next = g_file_get_child (dir, "notes.txt.bak.4");
  g_autoptr(GHashTable) reserved = g_hash_table_new (g_file_hash, (GEqualFunc) g_file_equal);
  g_hash_table_add (reserved, planned);

  g_autoptr(GError) error = NULL;
  write_bytes (original, "original", -1);
  write_bytes (old, "older", -1);
  g_assert_true (g_file_make_symbolic_link (link, "missing", NULL, &error));
  g_autoptr(GFileInfo) expected = snapshot (original);
  g_autoptr(GFile) backup = transfer_backup_file (original, expected, reserved, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (g_file_equal (next, backup));
  assert_contents (old, "older");
  assert_contents (original, "original");
  write_bytes (original, "new", -1);
  assert_contents (backup, "original");
  remove_entry (original);
  remove_entry (backup);
  remove_entry (old);
  remove_entry (link);
  remove_entry (dir);
}

static void
test_backup_stale (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) original = g_file_get_child (dir, ".notes");
  g_autoptr(GError) error = NULL;

  write_bytes (original, "original", -1);
  g_autoptr(GFileInfo) expected = snapshot (original);
  write_bytes (original, "modified", -1);
  g_assert_null (transfer_backup_file (original, expected, NULL, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_BUSY);
  g_clear_error (&error);
  assert_contents (original, "modified");
  g_autoptr(GFileInfo) updated = snapshot (original);
  g_autoptr(GFile) backup = transfer_backup_file (original, updated, NULL, NULL, &error);
  g_assert_no_error (error);
  g_autofree char *name = g_file_get_basename (backup);
  g_assert_false (g_str_has_prefix (name, "."));
  remove_entry (original);
  g_assert_true (g_file_make_symbolic_link (original, name, NULL, &error));
  g_assert_null (transfer_backup_file (original, updated, NULL, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_BUSY);
  g_clear_error (&error);
  g_autoptr(GFileInfo) symlink = snapshot (original);
  g_assert_null (transfer_backup_file (original, symlink, NULL, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  assert_contents (backup, "modified");
  remove_entry (original);
  remove_entry (backup);
  remove_entry (dir);
}

static void
test_cancel (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) a = g_file_get_child (dir, "source");
  g_autoptr(GFile) b = g_file_get_child (dir, "copy");
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_cancellable_cancel (cancel);
  g_autoptr(GError) error = NULL;
  gboolean equal;

  write_bytes (a, "original", -1);
  write_bytes (b, "copy", -1);
  g_autoptr(GFileInfo) expected = snapshot (a);
  g_assert_false (transfer_files_equal (a, b, &equal, cancel, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  g_assert_false (transfer_verify_copy (a, b, cancel, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  g_assert_null (transfer_backup_file (a, expected, NULL, cancel, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  assert_contents (a, "original");
  assert_contents (b, "copy");
  remove_entry (a);
  remove_entry (b);
  remove_entry (dir);
}

/* Looking up a reserved backup name is the first step of publication.
 * Cancel at that boundary, once the staged copy has been verified. */
static guint
cancel_on_lookup (gconstpointer file)
{
  GCancellable *cancel = g_cancellable_get_current ();
  if (cancel)
    g_cancellable_cancel (cancel);
  return g_file_hash (file);
}

static void
test_cancel_staged_backup (void)
{
  g_autoptr(GFile) dir = temporary_folder ();
  g_autoptr(GFile) file = g_file_get_child (dir, "report");
  g_autoptr(GFile) planned = g_file_get_child (dir, "report.bak");
  g_autoptr(GHashTable) reserved = g_hash_table_new (cancel_on_lookup, (GEqualFunc) g_file_equal);
  g_hash_table_add (reserved, planned);
  write_bytes (file, "original", -1);
  g_autoptr(GFileInfo) expected = snapshot (file);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GError) error = NULL;
  g_cancellable_push_current (cancel);
  g_assert_null (transfer_backup_file (file, expected, reserved, cancel, &error));
  g_cancellable_pop_current (cancel);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  assert_contents (file, "original");
  remove_entry (file);
  remove_entry (dir); /* Fails if a backup or staging directory remains. */
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/transfer/modified", test_modified);
  g_test_add_func ("/transfer/bytes", test_bytes);
  g_test_add_func ("/transfer/directory", test_directory);
  g_test_add_func ("/transfer/links", test_links);
  g_test_add_func ("/transfer/backup", test_backup);
  g_test_add_func ("/transfer/stale", test_backup_stale);
  g_test_add_func ("/transfer/cancel", test_cancel);
  g_test_add_func ("/transfer/cancel-staged-backup", test_cancel_staged_backup);
  return g_test_run ();
}
