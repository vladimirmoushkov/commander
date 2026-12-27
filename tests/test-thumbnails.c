#include "config.h"
#include "file-grid.h"
#include "thumbnail.h"

#include <adwaita.h>
#include <archive.h>
#include <archive_entry.h>
#include <glib/gstdio.h>

static void
write_document (const char *path)
{
  const char *xml = "<document><p>First line</p><p>Sample document</p></document>";
  struct archive *zip = archive_write_new ();
  g_assert_cmpint (archive_write_set_format_zip (zip), ==, ARCHIVE_OK);
  g_assert_cmpint (archive_write_open_filename (zip, path), ==, ARCHIVE_OK);
  struct archive_entry *entry = archive_entry_new ();
  archive_entry_set_pathname (entry, "word/document.xml");
  archive_entry_set_size (entry, strlen (xml));
  archive_entry_set_filetype (entry, AE_IFREG);
  g_assert_cmpint (archive_write_header (zip, entry), ==, ARCHIVE_OK);
  g_assert_cmpint (archive_write_data (zip, xml, strlen (xml)), ==, strlen (xml));
  archive_entry_free (entry);
  g_assert_cmpint (archive_write_free (zip), ==, ARCHIVE_OK);
}

static void
check (GFile *file, ThumbnailKind expected)
{
  g_autoptr(GFileInfo) info = g_file_query_info (
    file, "standard::*", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
  g_assert_nonnull (info);
  g_assert_cmpuint (thumbnail_kind (info), ==, expected);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GdkTexture) texture = thumbnail_load (file, expected, cancel);
  g_assert_nonnull (texture);
  g_assert_cmpint (gdk_texture_get_width (texture), <=, 144);
  g_assert_cmpint (gdk_texture_get_height (texture), <=, 144);
  g_cancellable_cancel (cancel);
  g_assert_null (thumbnail_load (file, expected, cancel));
}

static int
count_textures (GtkWidget *root)
{
  int n = GTK_IS_IMAGE (root) && GDK_IS_TEXTURE (gtk_image_get_paintable (GTK_IMAGE (root)));
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    n += count_textures (child);
  return n;
}

static void
test_documents (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-grid.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) text = g_file_get_child (root, "note.txt");
  g_autoptr(GFile) doc = g_file_get_child (root, "document.docx");
  g_autoptr(GFile) png = g_file_get_child (root, "test.png");
  g_autoptr(GFile) link = g_file_get_child (root, "link.png");
  g_assert_true (g_file_set_contents (g_file_peek_path (text), "Text sample", -1, NULL));
  write_document (g_file_peek_path (doc));
  g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_new (GDK_COLORSPACE_RGB, TRUE, 8, 320, 240);
  gdk_pixbuf_fill (pixels, 0x80ccffff);
  g_assert_true (gdk_pixbuf_save (pixels, g_file_peek_path (png), "png", NULL, NULL));
  check (png, THUMB_IMAGE);
  check (doc, THUMB_OFFICE);
  check (text, THUMB_TEXT);
  g_assert_true (g_file_make_symbolic_link (link, g_file_peek_path (png), NULL, NULL));
  g_assert_null (thumbnail_load (link, THUMB_IMAGE, NULL));

  /* Exercise cell recycling while jobs are still in flight. */
  g_autoptr(DirectoryModel) model = directory_model_new ();
  FilePanel *panel = file_panel_new (model);
  g_autoptr(GtkWidget) terminal = g_object_ref_sink (file_panel_get_terminal_area (panel));
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  gtk_window_set_default_size (window, 640, 480);
  gtk_window_set_child (window, GTK_WIDGET (panel));
  gtk_window_present (window);
  file_panel_navigate (panel, root);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (file_panel_filter_count (panel) != 4)
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  for (int i = 0; i < 3; i++)
    {
      file_grid_apply (panel, VIEW_THUMBNAILS);
      file_panel_set_filter_text (panel, "png");
      file_grid_apply (panel, VIEW_COMPACT);
      file_panel_set_filter_text (panel, "");
    }
  file_grid_apply (panel, VIEW_THUMBNAILS);
  g_settings_set_string (commander_config_settings_for ("list-scale"), "list-scale", "large");
  while (count_textures (file_panel_get_view (panel)) < 3)
    {
      g_assert_true (g_get_monotonic_time () < deadline);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  gtk_window_destroy (window);
  g_assert_true (g_file_delete (link, NULL, NULL));
  g_assert_true (g_file_delete (png, NULL, NULL));
  g_assert_true (g_file_delete (doc, NULL, NULL));
  g_assert_true (g_file_delete (text, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_video (void)
{
  g_autofree char *ffmpeg = g_find_program_in_path ("ffmpeg");
  if (!ffmpeg)
    {
      g_test_skip ("FFmpeg unavailable");
      return;
    }
  g_autofree char *dir = g_dir_make_tmp ("commander-video.XXXXXX", NULL);
  g_autoptr(GFile) root = g_file_new_for_path (dir);
  g_autoptr(GFile) video = g_file_get_child (root, "short test.mp4");
  g_autoptr(GSubprocess) process = g_subprocess_new (
    G_SUBPROCESS_FLAGS_NONE, NULL, ffmpeg, "-v", "error", "-f", "lavfi", "-i",
    "color=red:size=160x90:rate=5", "-t", "0.4", "-c:v", "mpeg4",
    g_file_peek_path (video), NULL);
  g_assert_nonnull (process);
  g_assert_true (g_subprocess_wait_check (process, NULL, NULL));
  check (video, THUMB_VIDEO);
  g_assert_true (g_file_delete (video, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/thumbnails/documents", test_documents);
  g_test_add_func ("/thumbnails/video", test_video);
  return g_test_run ();
}
