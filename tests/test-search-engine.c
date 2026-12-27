#include "search-engine.h"

#include <glib/gstdio.h>

static void
assert_match (GFile *root, const char *fields[SEARCH_N_FIELDS], SearchMode mode,
              SearchFlags flags, guint expected)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GTask) task = search_engine_start_full (root, TRUE, fields, mode,
                                                     SEARCH_FILE, flags, &error);
  g_assert_no_error (error);
  g_assert_nonnull (task);
  while (!g_task_get_completed (task))
    g_main_context_iteration (NULL, TRUE);

  guint count = 0;
  GFile *file;
  while ((file = search_engine_next (task)))
    {
      count++;
      g_object_unref (file);
    }
  g_assert_cmpuint (count, ==, expected);
  g_assert_cmpint (g_task_propagate_int (task, &error), ==, 0);
  g_assert_no_error (error);
}

static void
test_matching (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-search.XXXXXX", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (dir);
  g_autoptr (GFile) skip = g_file_get_child (root, "Build");
  g_assert_true (g_file_make_directory (skip, NULL, NULL));
  g_autoptr (GFile) nested = g_file_get_child (skip, "Alpha.TXT");
  g_autoptr (GFile) top = g_file_get_child (root, "alpha.txt");
  g_assert_true (g_file_set_contents (g_file_peek_path (nested), "Äpfel", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (top), "äpfel", -1, NULL));
  const char *fields[SEARCH_N_FIELDS] = { "Alpha", "", "", "", "", "", "", "" };
  const char *queries[] = { "Alpha", "Alpha*.TXT", "^Alpha[.]TXT$" };
  for (guint i = 0; i < G_N_ELEMENTS (queries); i++)
    {
      fields[SEARCH_NAME] = queries[i];
      assert_match (root, fields, i, 0, 2);
      assert_match (root, fields, i, SEARCH_MATCH_NAME_CASE, 1);
    }
  fields[SEARCH_NAME] = "";
  fields[SEARCH_CONTENTS] = "äpfel";
  assert_match (root, fields, SEARCH_CONTAINS, 0, 1);
  assert_match (root, fields, SEARCH_CONTAINS, SEARCH_FOLD_CONTENTS, 2);
  fields[SEARCH_CONTENTS] = "";
  fields[SEARCH_EXCLUDE_FOLDERS] = "cache, build;tmp";
  assert_match (root, fields, SEARCH_CONTAINS, 0, 1);
  assert_match (root, fields, SEARCH_CONTAINS, SEARCH_MATCH_NAME_CASE, 2);
  fields[SEARCH_EXCLUDE_FILES] = "*.txt, *~";
  assert_match (root, fields, SEARCH_CONTAINS, 0, 0);
  assert_match (root, fields, SEARCH_CONTAINS, SEARCH_MATCH_NAME_CASE, 1);
  g_assert_true (g_file_delete (top, NULL, NULL));
  g_assert_true (g_file_delete (nested, NULL, NULL));
  g_assert_true (g_file_delete (skip, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_stream (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-casefold.XXXXXX", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (dir);
  g_autoptr (GFile) file = g_file_get_child (root, "sample.txt");
  /* Split ß exactly at the 64 KiB boundary. A case fold can expand one
   * character into more than one, and NUL is not the end of the file. */
  g_autoptr (GString) text = g_string_sized_new (66000);
  g_string_append_c (text, '\0');
  while (text->len < 65531)
    g_string_append_c (text, 'x');
  g_string_append (text, "Straße\n");
  g_assert_true (g_file_set_contents (g_file_peek_path (file), text->str, text->len, NULL));
  const char *fields[SEARCH_N_FIELDS] = { "", "STRASSE", "", "", "", "", "", "" };
  assert_match (root, fields, SEARCH_CONTAINS, SEARCH_FOLD_CONTENTS, 1);
  assert_match (root, fields, SEARCH_CONTAINS, 0, 0);
  fields[SEARCH_CONTENTS] = "Straße";
  assert_match (root, fields, SEARCH_CONTAINS, 0, 1);
  g_assert_true (g_file_delete (file, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/search/matching", test_matching);
  g_test_add_func ("/search/utf8-stream", test_stream);
  return g_test_run ();
}
