#include "config.h"
#include "preview-table.h"
#include "viewer.h"

#include <adwaita.h>
#include <archive.h>
#include <archive_entry.h>
#include <cairo-pdf.h>
#include <glib/gstdio.h>
#include <string.h>

static GBytes *
workbook (const char *name, const char *content, const char *shared)
{
  struct archive *zip = archive_write_new ();
  g_assert_cmpint (archive_write_set_format_zip (zip), ==, ARCHIVE_OK);
  guint8 *buffer = g_malloc (65536);
  size_t used;
  g_assert_cmpint (archive_write_open_memory (zip, buffer, 65536, &used), ==, ARCHIVE_OK);
  for (int i = 0; i < (shared ? 2 : 1); i++)
    {
      const char *xml = i ? shared : content;
      struct archive_entry *entry = archive_entry_new ();
      archive_entry_set_filetype (entry, AE_IFREG);
      archive_entry_set_pathname (entry, i ? "xl/sharedStrings.xml" : name);
      archive_entry_set_size (entry, strlen (xml));
      g_assert_cmpint (archive_write_header (zip, entry), ==, ARCHIVE_OK);
      g_assert_cmpint (archive_write_data (zip, xml, strlen (xml)), ==, strlen (xml));
      archive_entry_free (entry);
    }
  g_assert_cmpint (archive_write_close (zip), ==, ARCHIVE_OK);
  archive_write_free (zip);
  return g_bytes_new_take (buffer, used);
}

static void
test_tables (void)
{
  g_autoptr(GCancellable) token = g_cancellable_new ();
  const char *csv = "\xef\xbb\xbfName,Data,Value\r\nα,\"a, \"\"b\"\"\",\"one\ntwo\"\n";
  g_autoptr(GBytes) bytes = g_bytes_new_static (csv, strlen (csv));
  g_autofree char *table = preview_table (PREVIEW_CSV, bytes, token, NULL);
  g_assert_nonnull (strstr (table, "2 rows"));
  g_assert_nonnull (strstr (table, "3 columns"));
  g_assert_nonnull (strstr (table, "a, \"b\""));
  g_assert_nonnull (strstr (table, "one two"));
  g_autoptr(GBytes) tsv = g_bytes_new_static ("a\tb\tc", 5);
  g_autofree char *tab = preview_table (PREVIEW_TSV, tsv, token, NULL);
  g_assert_nonnull (strstr (tab, "3 columns"));
  g_autoptr(GBytes) xlsx = workbook ("xl/worksheets/sheet1.xml",
    "<worksheet><sheetData><row><c r=\"A1\" t=\"s\"><v>0</v></c>"
    "<c r=\"C1\"><f>NEVER()</f><v>42</v></c></row></sheetData></worksheet>",
    "<sst><si><t>shared &amp; text</t></si></sst>");
  g_autofree char *sheet = preview_table (PREVIEW_XLSX, xlsx, token, NULL);
  g_assert_nonnull (strstr (sheet, "3 columns"));
  g_assert_nonnull (strstr (sheet, "shared & text"));
  g_assert_nonnull (strstr (sheet, "42"));
  g_assert_null (strstr (sheet, "NEVER"));
  g_autoptr(GBytes) sparse = workbook ("xl/worksheets/sheet1.xml",
    "<worksheet><sheetData><row r=\"4\"><c r=\"B4\"><v>24</v></c></row>"
    "<row r=\"201\"><c r=\"A201\"><v>999</v></c></row></sheetData></worksheet>", NULL);
  g_autofree char *aligned = preview_table (PREVIEW_XLSX, sparse, token, NULL);
  g_assert_nonnull (strstr (aligned, "4 rows"));
  g_assert_nonnull (strstr (aligned, "  4 │    │ 24"));
  g_assert_nonnull (strstr (aligned, "Preview limit reached"));
  g_assert_null (strstr (aligned, "999"));
  g_autoptr(GBytes) ods = workbook ("content.xml",
    "<office:document><table:table><table:table-row table:number-rows-repeated=\"99999999\">"
    "<table:table-cell><text:p>data</text:p></table:table-cell></table:table-row>"
    "</table:table></office:document>", NULL);
  g_autofree char *cells = preview_table (PREVIEW_ODS, ods, token, NULL);
  g_assert_nonnull (strstr (cells, "200 rows"));
  g_assert_nonnull (strstr (cells, "Preview limit reached"));
  g_assert_nonnull (strstr (cells, "data"));
  g_autoptr(GError) error = NULL;
  g_assert_null (preview_table (PREVIEW_XLSX, bytes, token, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
}

static GtkWidget *
find_widget (GtkWidget *root, GType type, const char *tooltip)
{
  if (g_type_is_a (G_OBJECT_TYPE (root), type) &&
      (!tooltip || g_strcmp0 (gtk_widget_get_tooltip_text (root), tooltip) == 0))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *match = find_widget (child, type, tooltip);
      if (match)
        return match;
    }
  return NULL;
}

static void
click (GtkWidget *widget, const char *tooltip)
{
  GtkWidget *button = find_widget (widget, GTK_TYPE_BUTTON, tooltip);
  g_assert_nonnull (button);
  g_assert_true (gtk_widget_is_sensitive (button));
  g_signal_emit_by_name (button, "clicked");
}

static void
step (gint64 deadline)
{
  g_assert_true (g_get_monotonic_time () < deadline);
  g_main_context_iteration (NULL, FALSE);
  g_usleep (1000);
}

static void
wait_for_text (GtkWidget *viewer, const char *needle)
{
  GtkWidget *text = find_widget (viewer, GTK_TYPE_TEXT_VIEW, NULL);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (text));
  gint64 deadline = g_get_monotonic_time () + 4 * G_TIME_SPAN_SECOND;
  for (;;)
    {
      GtkTextIter start, end;
      gtk_text_buffer_get_bounds (buffer, &start, &end);
      g_autofree char *contents = gtk_text_buffer_get_text (buffer, &start, &end, TRUE);
      if (strstr (contents, needle))
        return;
      step (deadline);
    }
}

static void
test_dense_search (void)
{
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  GtkWidget *viewer = viewer_pane_new ();
  gtk_window_set_child (window, viewer);
  GtkWidget *view = find_widget (viewer, GTK_TYPE_TEXT_VIEW, NULL);
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (view));
  GtkWidget *search = find_widget (viewer, GTK_TYPE_SEARCH_ENTRY, NULL);
  g_autoptr(GString) dense = g_string_new (NULL);
  for (int i = 0; i < 8192; i++)
    g_string_append (dense, "✓ü ");
  gtk_text_buffer_set_text (buffer, dense->str, dense->len);
  viewer_pane_open_search (VIEWER_PANE (viewer));
  gtk_editable_set_text (GTK_EDITABLE (search), "Ü");
  GtkTextTag *tag = gtk_text_tag_table_lookup (gtk_text_buffer_get_tag_table (buffer), "search-match");
  GtkTextIter first, last;
  gtk_text_buffer_get_iter_at_offset (buffer, &first, 1);
  gtk_text_buffer_get_iter_at_offset (buffer, &last, 8192 * 3 - 2);
  g_assert_true (gtk_text_iter_has_tag (&first, tag));
  g_assert_false (gtk_text_iter_has_tag (&last, tag));
  /* Shift+Enter wraps to the last match and moves the highlight batch. */
  g_autoptr(GListModel) controllers = gtk_widget_observe_controllers (search);
  gboolean handled = FALSE;
  for (guint i = 0; i < g_list_model_get_n_items (controllers) && !handled; i++)
    {
      g_autoptr(GObject) controller = g_list_model_get_item (controllers, i);
      if (GTK_IS_EVENT_CONTROLLER_KEY (controller))
        g_signal_emit_by_name (controller, "key-pressed", GDK_KEY_Return, 0,
                               GDK_SHIFT_MASK, &handled);
    }
  g_assert_true (handled);
  g_assert_true (gtk_text_iter_has_tag (&last, tag));
  g_assert_false (gtk_text_iter_has_tag (&first, tag));
  GtkTextIter start, end;
  g_assert_true (gtk_text_buffer_get_selection_bounds (buffer, &start, &end));
  g_assert_true (gtk_text_iter_equal (&start, &last));
  gtk_window_destroy (window);
}

static void
test_webp (void)
{
  /* Same 12 × 5 pixels, in VP8 and VP8L. Small images should retain
   * their original resolution at 100% in the viewer. */
  const char *samples[] = {
    "UklGRiQAAABXRUJQVlA4IBgAAAAwAQCdASoMAAUAAkA4JaQAA3AA/vucwAA=",
    "UklGRhoAAABXRUJQVlA4TA4AAAAvCwABAAcQEf0PRET/Aw=="
  };
  g_autofree char *dir = g_dir_make_tmp ("commander-webp.XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "preview.webp", NULL);
  g_autoptr(GFile) file = g_file_new_for_path (path);
  for (guint i = 0; i < G_N_ELEMENTS (samples); i++)
    {
      gsize size;
      g_autofree guchar *data = g_base64_decode (samples[i], &size);
      g_assert_true (g_file_set_contents (path, (char *) data, size, NULL));
      GtkWindow *window = GTK_WINDOW (gtk_window_new ());
      GtkWidget *viewer = viewer_pane_new ();
      gtk_window_set_child (window, viewer);
      gtk_window_present (window);
      GtkPicture *picture = GTK_PICTURE (find_widget (viewer, GTK_TYPE_PICTURE, NULL));
      viewer_pane_show (VIEWER_PANE (viewer), window, file, FALSE);
      gint64 deadline = g_get_monotonic_time () + 4 * G_TIME_SPAN_SECOND;
      while (!gtk_picture_get_paintable (picture))
        step (deadline);
      GdkPaintable *paint = gtk_picture_get_paintable (picture);
      g_assert_cmpint (gdk_paintable_get_intrinsic_width (paint), ==, 12);
      g_assert_cmpint (gdk_paintable_get_intrinsic_height (paint), ==, 5);
      gtk_window_destroy (window);
    }
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_viewer (void)
{
  g_autofree char *dir = g_dir_make_tmp ("commander-rich.XXXXXX", NULL);
  g_autoptr(GFile) folder = g_file_new_for_path (dir);
  g_autoptr(GFile) file = g_file_get_child (folder, "sample.bin");
  g_autoptr(GFile) pdf = g_file_get_child (folder, "sample.pdf");
  g_autoptr(GFile) csv = g_file_get_child (folder, "sample.csv");
  g_autoptr(GFile) media = g_file_get_child (folder, "sample.mp4");
  char binary[4100] = { 0 };
  memcpy (binary + 4096, "tail", 4);
  g_assert_true (g_file_set_contents (g_file_peek_path (file), binary, sizeof binary, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (csv), "a,b\n1,2", -1, NULL));
  g_assert_true (g_file_set_contents (g_file_peek_path (media), "", -1, NULL));
  cairo_surface_t *surface = cairo_pdf_surface_create (g_file_peek_path (pdf), 320, 480);
  cairo_surface_show_page (surface);
  cairo_surface_destroy (surface);
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());
  GtkWidget *viewer = viewer_pane_new ();
  ViewerPane *pane = VIEWER_PANE (viewer);
  gtk_window_set_default_size (window, 640, 480);
  gtk_window_set_child (window, viewer);
  gtk_window_present (window);
  viewer_pane_show_hex (pane, window, file);
  g_assert_false (viewer_pane_follow_selection (pane, window, csv));
  wait_for_text (viewer, "00000000  00 00");
  g_assert_false (viewer_pane_is_editable (pane));
  click (viewer, "Next page");
  wait_for_text (viewer, "00001000  74 61 69 6C");
  click (viewer, "Previous page");
  wait_for_text (viewer, "00000000  00 00");

  viewer_pane_show (pane, window, pdf, FALSE);
  GtkWidget *zoom = find_widget (viewer, GTK_TYPE_BUTTON, "Zoom in");
  gint64 deadline = g_get_monotonic_time () + 4 * G_TIME_SPAN_SECOND;
  while (!g_file_equal (viewer_pane_get_file (pane), pdf) || !gtk_widget_is_sensitive (zoom))
    step (deadline);
  GtkPicture *picture = GTK_PICTURE (find_widget (viewer, GTK_TYPE_PICTURE, NULL));
  GdkPaintable *page = gtk_picture_get_paintable (picture);
  g_assert_nonnull (page);
  int width = gdk_paintable_get_intrinsic_width (page);
  int height = gdk_paintable_get_intrinsic_height (page);
  g_assert_cmpint (height, >, width);
  click (viewer, "Rotate right");
  page = gtk_picture_get_paintable (picture);
  g_assert_cmpint (gdk_paintable_get_intrinsic_width (page), ==, height);
  click (viewer, "Original size");
  click (viewer, "Zoom in");
  int w, h;
  gtk_widget_get_size_request (GTK_WIDGET (picture), &w, &h);
  g_assert_cmpint (w, >, height);
  click (viewer, "Fit to view");

  viewer_pane_show (pane, window, media, FALSE);
  while (!g_file_equal (viewer_pane_get_file (pane), media))
    step (deadline);
  GtkVideo *video = GTK_VIDEO (find_widget (viewer, GTK_TYPE_VIDEO, NULL));
  g_assert_false (gtk_video_get_autoplay (video));
  g_assert_null (gtk_video_get_media_stream (video));
  g_assert_true (viewer_pane_follow_selection (pane, window, csv));
  wait_for_text (viewer, "2 columns");
  viewer_pane_show (pane, window, csv, TRUE);
  g_assert_false (viewer_pane_follow_selection (pane, window, pdf));
  wait_for_text (viewer, "a,b\n1,2");
  g_assert_true (viewer_pane_is_editable (pane));
  g_assert_false (viewer_pane_follow_selection (pane, window, pdf));
  gtk_window_destroy (window);
  g_assert_true (g_file_delete (file, NULL, NULL));
  g_assert_true (g_file_delete (csv, NULL, NULL));
  g_assert_true (g_file_delete (media, NULL, NULL));
  g_assert_true (g_file_delete (pdf, NULL, NULL));
  g_assert_cmpint (g_rmdir (dir), ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  commander_config_init ();
  g_test_add_func ("/previews/tables", test_tables);
  g_test_add_func ("/previews/dense-search", test_dense_search);
  g_test_add_func ("/previews/webp", test_webp);
  g_test_add_func ("/previews/rich-viewer", test_viewer);
  return g_test_run ();
}
