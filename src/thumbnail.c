#include "thumbnail.h"
#include "preview-formats.h"

#include <archive.h>
#include <archive_entry.h>
#include <pango/pangocairo.h>
#include <string.h>

#define IMAGE_EDGE 144
#define OFFICE_LIMIT (2 * 1024 * 1024)

ThumbnailKind
thumbnail_kind (GFileInfo *info)
{
  const char *type = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
  if (!type || g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR ||
      g_file_info_get_is_symlink (info) ||
      !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
    return THUMB_NONE;
  goffset size = g_file_info_get_size (info);
  if (g_str_has_prefix (type, "video/"))
    return THUMB_VIDEO;
  if (g_str_has_prefix (type, "image/") && size <= 32 * 1024 * 1024)
    return THUMB_IMAGE;
  if (g_content_type_is_a (type, "application/pdf") && size <= 8 * 1024 * 1024)
    return THUMB_PDF;
  if (g_str_has_prefix (type, "text/") || g_content_type_is_a (type, "application/json"))
    return THUMB_TEXT;
  if ((g_str_has_prefix (type, "application/vnd.oasis.opendocument.") ||
       g_str_has_prefix (type, "application/vnd.openxmlformats-officedocument.")) &&
      size <= 32 * 1024 * 1024)
    return THUMB_OFFICE;
  return THUMB_NONE;
}

static GdkTexture *
decode (GInputStream *stream, GCancellable *cancel)
{
  g_autoptr(GdkPixbuf) image = gdk_pixbuf_new_from_stream_at_scale (
    stream, IMAGE_EDGE, IMAGE_EDGE, TRUE, cancel, NULL);
  if (!image)
    return NULL;
  g_autoptr(GdkPixbuf) upright = gdk_pixbuf_apply_embedded_orientation (image);
  g_autoptr(GBytes) bytes = gdk_pixbuf_read_pixel_bytes (upright);
  return gdk_memory_texture_new (gdk_pixbuf_get_width (upright), gdk_pixbuf_get_height (upright),
      gdk_pixbuf_get_has_alpha (upright) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
      bytes, gdk_pixbuf_get_rowstride (upright));
}

static gboolean
video_timeout (gpointer data)
{
  g_subprocess_force_exit (data);
  return G_SOURCE_REMOVE;
}

/* A missing decoder just leaves the icon. Only try local containers, with
 * networking and playlist inputs disabled. Never invoke a shell. */
static GdkTexture *
video_frame (const char *path, GCancellable *cancel)
{
  g_autoptr(GSubprocess) child = g_subprocess_new (
    G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
    "ffmpeg", "-nostdin", "-v", "error", "-threads", "1", "-filter_threads", "1",
    "-protocol_whitelist", "file,pipe", "-format_whitelist",
    "mov,matroska,webm,avi,mpeg,mpegts,ogg,flv,asf", "-i", path, "-an", "-sn",
    "-frames:v", "1", "-vf", "scale=144:144:force_original_aspect_ratio=decrease",
    "-c:v", "png", "-threads", "1", "-f", "image2pipe", "pipe:1", NULL);
  if (!child)
    return NULL;
  g_autoptr(GSource) timeout = g_timeout_source_new_seconds (6);
  g_source_set_callback (timeout, video_timeout, g_object_ref (child), g_object_unref);
  g_source_attach (timeout, NULL);
  g_autoptr(GBytes) bytes = NULL;
  gboolean ok = g_subprocess_communicate (child, NULL, cancel, &bytes, NULL, NULL);
  g_source_destroy (timeout);
  if (!ok)
    {
      g_subprocess_force_exit (child);
      return NULL;
    }
  if (!g_subprocess_get_successful (child) || !bytes || !g_bytes_get_size (bytes))
    return NULL;
  g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes (bytes);
  return decode (stream, cancel);
}

/* Paint a small page from a bounded snippet. Use a private font map on
 * the worker, and treat document contents as plain text, never markup. */
static GdkTexture *
text_page (const char *text, gsize length)
{
  if (!length || memchr (text, 0, length))
    return NULL;
  g_autofree char *snippet = g_utf8_make_valid (text, length);
  if (!*g_strstrip (snippet))
    return NULL;
  const int width = 112, height = IMAGE_EDGE;
  cairo_surface_t *surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, width, height);
  cairo_t *cr = cairo_create (surface);
  cairo_set_source_rgb (cr, 0.99, 0.99, 0.98);
  cairo_paint (cr);
  cairo_set_source_rgb (cr, 0.15, 0.18, 0.23);
  cairo_move_to (cr, 7, 7);
  g_autoptr(PangoFontMap) fonts = pango_cairo_font_map_new ();
  g_autoptr(PangoContext) context = pango_font_map_create_context (fonts);
  g_autoptr(PangoLayout) layout = pango_layout_new (context);
  g_autoptr(PangoFontDescription) font = pango_font_description_from_string ("Sans 7");
  pango_layout_set_font_description (layout, font);
  pango_layout_set_width (layout, (width - 14) * PANGO_SCALE);
  pango_layout_set_wrap (layout, PANGO_WRAP_WORD_CHAR);
  pango_layout_set_text (layout, snippet, -1);
  pango_cairo_show_layout (cr, layout);
  cairo_destroy (cr);
  cairo_surface_flush (surface);
  int stride = cairo_image_surface_get_stride (surface);
  g_autoptr(GBytes) bytes = g_bytes_new (cairo_image_surface_get_data (surface), stride * height);
  cairo_surface_destroy (surface);
  return gdk_memory_texture_new (width, height, GDK_MEMORY_DEFAULT, bytes, stride);
}

static void
collect_text (GMarkupParseContext *context G_GNUC_UNUSED, const char *text, gsize length,
              gpointer data, GError **error G_GNUC_UNUSED)
{
  GString *snippet = data;
  if (snippet->len >= 2048 || !length)
    return;
  g_string_append_len (snippet, text, MIN (length, 2048 - snippet->len));
  g_string_append_c (snippet, ' ');
}

/* Prefer embedded artwork, with a fallback to the first text in an
 * Office document. Read ZIP entries in memory, without extracting paths. */
static GdkTexture *
office_page (const char *path, GCancellable *cancel)
{
  struct archive *zip = archive_read_new ();
  archive_read_support_format_zip (zip);
  struct archive_entry *entry;
  GdkTexture *texture = NULL;
  g_autoptr(GString) snippet = g_string_new (NULL);
  gboolean ok = archive_read_open_filename (zip, path, 65536) == ARCHIVE_OK;
  for (int i = 0; ok && i < 2048 && !g_cancellable_is_cancelled (cancel) &&
       archive_read_next_header (zip, &entry) == ARCHIVE_OK; i++)
    {
      const char *name = archive_entry_pathname (entry);
      if (!name || archive_entry_filetype (entry) != AE_IFREG ||
          archive_entry_size (entry) <= 0 || archive_entry_size (entry) > OFFICE_LIMIT)
        continue;
      gboolean artwork = g_str_equal (name, "Thumbnails/thumbnail.png") ||
                         g_str_equal (name, "docProps/thumbnail.jpeg");
      if (!artwork && (snippet->len || !(g_str_equal (name, "content.xml") ||
           g_str_equal (name, "word/document.xml") || g_str_equal (name, "xl/sharedStrings.xml") ||
           g_str_equal (name, "ppt/slides/slide1.xml"))))
        continue;
      gsize size = archive_entry_size (entry);
      g_autofree char *buf = g_malloc (size);
      if (archive_read_data (zip, buf, size) != (la_ssize_t) size)
        continue;
      if (artwork)
        {
          g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_data (buf, size, NULL);
          texture = decode (stream, cancel);
          if (texture)
            break;
        }
      else
        {
          const GMarkupParser parser = { .text = collect_text };
          g_autoptr(GMarkupParseContext) ctx =
            g_markup_parse_context_new (&parser, 0, snippet, NULL);
          g_markup_parse_context_parse (ctx, buf, MIN (size, 65536), NULL);
        }
    }
  archive_read_free (zip);
  return texture ? texture : text_page (snippet->str, snippet->len);
}

GdkTexture *
thumbnail_load (GFile *file, ThumbnailKind kind, GCancellable *cancel)
{
  const char *path = g_file_peek_path (file);
  if (!path || kind == THUMB_NONE || g_cancellable_is_cancelled (cancel) ||
      g_file_query_file_type (file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel) != G_FILE_TYPE_REGULAR)
    return NULL;
  if (kind == THUMB_VIDEO)
    return video_frame (path, cancel);
  if (kind == THUMB_OFFICE)
    return office_page (path, cancel);
  g_autoptr(GFileInputStream) stream = g_file_read (file, cancel, NULL);
  if (!stream)
    return NULL;
  if (kind == THUMB_IMAGE)
    return decode (G_INPUT_STREAM (stream), cancel);
  if (kind == THUMB_TEXT)
    {
      char buf[2048];
      gssize n = g_input_stream_read (G_INPUT_STREAM (stream), buf, sizeof buf, cancel, NULL);
      return n > 0 ? text_page (buf, n) : NULL;
    }
  g_autoptr(GByteArray) buffer = g_byte_array_new ();
  guint8 chunk[65536];
  gssize n;
  while ((n = g_input_stream_read (G_INPUT_STREAM (stream), chunk, sizeof chunk, cancel, NULL)) > 0)
    {
      if (buffer->len + n > 8 * 1024 * 1024)
        return NULL;
      g_byte_array_append (buffer, chunk, n);
    }
  if (n || g_cancellable_is_cancelled (cancel))
    return NULL;
  g_autoptr(GBytes) bytes = g_byte_array_free_to_bytes (g_steal_pointer (&buffer));
  return preview_pdf_thumbnail (bytes);
}
