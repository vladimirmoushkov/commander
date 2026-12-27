#include "viewer.h"
#include "dialogs.h"
#include "archives.h"
#include "preview-formats.h"

#include <adwaita.h>
#include <libexif/exif-data.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtksourceview/gtksource.h>
#include <stdarg.h>
#include <string.h>

/* Files larger than this are refused instead of being loaded. */
#define MAX_LOAD_SIZE (10 * 1024 * 1024)

/* Allow larger binary files. Image dimensions, PDF page dimensions
 * and the archive listing have separate decoded-size limits. */
#define BINARY_MAX_LOAD_SIZE (64 * 1024 * 1024)

/* Largest dimension decoded on load. Glycin decodes at the requested
 * scale, so this bounds the bitmap (~4096² RGBA = 64 MB worst case). */
#define IMAGE_MAX_DIM 4096

/* Header slice read before decoding to learn the image's true size
 * (see show_image_async()). */
#define IMAGE_HEADER_SLICE (64 * 1024)

struct _ViewerPane
{
  GtkBox parent_instance;

  GFile *file;
  char *etag;
  gboolean editable;
  gboolean embedded;
  gboolean confirmation_pending;
  guint edit_revision;
  GtkWidget *name_label;
  GtkWidget *save_button;
  GtkWidget *max_button, *close_button, *external_button;
  GtkWidget *file_controls;
  GtkWidget *pdf_controls;
  GtkWidget *page_label;
  GtkWidget *previous_page;
  GtkWidget *next_page;
  GtkWidget *canvas, *visual_tools, *zoom_menu, *zoom_in, *zoom_out, *metadata;
  GtkWidget *video, *audio, *play;
  GdkPaintable *original;
  char *exif;
  double zoom, pan_x, pan_y;
  guint turn;
  gboolean automatic, pending_automatic;
  gboolean hex;
  guint64 file_size;
  GBytes *pdf_bytes;
  guint64 page;
  GtkWidget *text_view;
  GtkWidget *content_scroller; /* holds text_view; text mode */
  GtkWidget *picture;          /* image mode */
  GtkWidget *info_box;         /* undecodable-image fallback */
  GtkWidget *info_label;

  /* Find bar (Ctrl+F). */
  GtkWidget *search_bar;
  GtkWidget *search_entry;
  GtkWidget *search_count;
  GtkTextTag *match_tag;
  GArray *matches;      /* of SearchMatch */
  guint match_index;
  gboolean matches_applied;
  gboolean matches_stale;
  gboolean search_active;

  GCancellable *cancellable;
  GCancellable *pending_open;
  guint load_generation; /* stale-load guard, see on_load_ready() */
};

typedef struct
{
  gint start;
  gint end;
} SearchMatch;

G_DEFINE_FINAL_TYPE (ViewerPane, viewer_pane, GTK_TYPE_BOX)

enum
{
  VIEWER_MAXIMIZE_REQUESTED,
  VIEWER_STEP_FILE,
  VIEWER_OPENED,
  VIEWER_CLOSED,
  VIEWER_N_SIGNALS
};

static guint viewer_pane_signals[VIEWER_N_SIGNALS];

static void viewer_pane_hide (ViewerPane *self);
static void clear_matches (ViewerPane *self);
static void refresh_matches (ViewerPane *self);

gboolean
viewer_pane_cancel_pending_open (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);
  if (self->pending_open == NULL)
    return FALSE;
  g_cancellable_cancel (self->pending_open);
  g_clear_object (&self->pending_open);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* Test hook                                                           */
/* ------------------------------------------------------------------ */

/* One line per view for tests/run-tests.sh (grep "TEST-VIEWER"), gated
 * by the same COMMANDER_TEST_KEY env var as window.c's hooks so normal
 * runs stay quiet. */
static void
viewer_test_note (const char *fmt, ...) G_GNUC_PRINTF (1, 2);

static void
viewer_test_note (const char *fmt, ...)
{
  if (g_getenv ("COMMANDER_TEST_KEY") == NULL)
    return;

  char line[256];
  va_list args;
  va_start (args, fmt);
  g_vsnprintf (line, sizeof line, fmt, args);
  va_end (args);

  g_print ("TEST-VIEWER: %s\n", line);
  fflush (stdout);
}

/* ------------------------------------------------------------------ */
/* Image detection + header parsing                                    */
/* ------------------------------------------------------------------ */

/* Extensions routed to the image path. Glycin in this build also
 * decodes svg/avif/tiff/etc., but the viewer stays predictable: these
 * are the raster formats a file manager actually meets. */
static const char *const image_extensions[] = {
  "png", "jpg", "jpeg", "gif", "bmp", "webp", NULL
};

static gboolean
file_looks_like_image (const char *basename)
{
  const char *dot = strrchr (basename, '.');
  if (dot == NULL || dot[1] == '\0')
    return FALSE;

  for (int i = 0; image_extensions[i] != NULL; i++)
    if (g_ascii_strcasecmp (dot + 1, image_extensions[i]) == 0)
      return TRUE;

  return FALSE;
}

gboolean
viewer_file_is_image (GFile *file)
{
  g_autofree char *name = g_file_get_basename (file);
  return name && file_looks_like_image (name);
}

typedef struct
{
  gint width;
  gint height;
} ImageDimensions;

/* Reads width/height straight out of the file header. The loader
 * downscales while decoding, so the pixbuf alone can no longer tell
 * the original size (needed for the TEST-VIEWER line), and the
 * fallback pane must report dimensions even when decoding fails.
 * Handles PNG, GIF, BMP, JPEG and WEBP; returns FALSE when unknown. */
static gboolean
image_header_dimensions (const guint8 *data, gsize len,
                         ImageDimensions *out)
{
  /* PNG: 8-byte signature, then IHDR with big-endian u32 dims. */
  if (len >= 24 && memcmp (data, "\x89PNG\r\n\x1a\n", 8) == 0 &&
      memcmp (data + 12, "IHDR", 4) == 0)
    {
      out->width = ((guint32) data[16] << 24) | ((guint32) data[17] << 16) |
                   ((gint32) data[18] << 8) | data[19];
      out->height = ((guint32) data[20] << 24) | ((guint32) data[21] << 16) |
                    ((gint32) data[22] << 8) | data[23];
      return out->width > 0 && out->height > 0;
    }

  /* GIF87a/89a: little-endian u16 logical screen size. */
  if (len >= 10 &&
      (memcmp (data, "GIF87a", 6) == 0 || memcmp (data, "GIF89a", 6) == 0))
    {
      out->width = data[6] | (data[7] << 8);
      out->height = data[8] | (data[9] << 8);
      return out->width > 0 && out->height > 0;
    }

  /* BMP: "BM" + DIB header. Width sits at file offset 18 in every
   * variant; height at 20 (OS/2 v2) or 22 (BITMAPINFOHEADER family),
   * and may be negative for top-down rows. */
  if (len >= 26 && data[0] == 'B' && data[1] == 'M')
    {
      guint32 header_size = data[14] | (data[15] << 8) |
                            (data[16] << 16) | ((guint32) data[17] << 24);
      if (header_size == 12)
        {
          out->width = data[18] | (data[19] << 8);
          out->height = data[20] | (data[21] << 8);
        }
      else
        {
          out->width = (gint32) (data[18] | (data[19] << 8) |
                                 (data[20] << 16) |
                                 ((guint32) data[21] << 24));
          out->height = (gint32) (data[22] | (data[23] << 8) |
                                  (data[24] << 16) |
                                  ((guint32) data[25] << 24));
          if (out->height == G_MININT32)
            return FALSE;
          if (out->height < 0)
            out->height = -out->height;
        }
      return out->width > 0 && out->height > 0;
    }

  /* JPEG: walk the marker segments to the first SOF nnn. */
  if (len >= 4 && data[0] == 0xFF && data[1] == 0xD8)
    {
      gsize pos = 2;
      while (pos + 2 <= len)
        {
          if (data[pos] != 0xFF)
            break;                          /* corrupt stream */
          guint8 marker = data[pos + 1];
          pos += 2;

          /* Standalone markers carry no length field. */
          if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
            continue;

          if (pos + 2 > len)
            break;
          guint seg_len = (data[pos] << 8) | data[pos + 1];
          if (seg_len < 2 || pos + seg_len > len)
            break;

          /* SOF0..SOF15 except DHT (0xC4), JPG (0xC8) and DAC (0xCC):
           * precision, then height, then width, big-endian u16. */
          if (marker >= 0xC0 && marker <= 0xCF &&
              marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
            {
              if (seg_len < 7)
                break;
              out->height = (data[pos + 3] << 8) | data[pos + 4];
              out->width = (data[pos + 5] << 8) | data[pos + 6];
              return out->width > 0 && out->height > 0;
            }
          if (marker == 0xDA)               /* SOS: pixel data follows */
            break;

          pos += seg_len;
        }
      return FALSE;
    }

  /* WEBP: RIFF container. VP8X carries the canvas size; the plain
   * VP8/VP8L frames carry it inside their bitstream headers. Chunk
   * layout at @pos: tag (4), size (4), payload — payload of VP8X is
   * flags(1)+reserved(3)+w-1(3)+h-1(3). */
  if (len >= 12 && memcmp (data, "RIFF", 4) == 0 &&
      memcmp (data + 8, "WEBP", 4) == 0)
    {
      gsize pos = 12;
      while (pos + 8 <= len)
        {
          guint32 chunk_size = data[pos + 4] | (data[pos + 5] << 8) |
                               (data[pos + 6] << 16) |
                               ((guint32) data[pos + 7] << 24);
          const guint8 *tag = data + pos;
          const guint8 *payload = data + pos + 8;
          if (pos + 8 + chunk_size > len)
            break;

          if (memcmp (tag, "VP8X", 4) == 0 && chunk_size >= 10)
            {
              out->width = 1 + (payload[4] | (payload[5] << 8) |
                                (payload[6] << 16));
              out->height = 1 + (payload[7] | (payload[8] << 8) |
                                 (payload[9] << 16));
              return out->width > 0 && out->height > 0;
            }
          if (memcmp (tag, "VP8 ", 4) == 0 && chunk_size >= 10 &&
              payload[3] == 0x9d && payload[4] == 0x01 &&
              payload[5] == 0x2a)
            {
              /* Lossy frame: 14-bit dims after the 3-byte start code. */
              out->width = (payload[6] | (payload[7] << 8)) & 0x3FFF;
              out->height = (payload[8] | (payload[9] << 8)) & 0x3FFF;
              return out->width > 0 && out->height > 0;
            }
          if (memcmp (tag, "VP8L", 4) == 0 && chunk_size >= 5 &&
              payload[0] == 0x2f)
            {
              /* Lossless: 14-bit width-1, then 14-bit height-1,
               * LSB-first after the 0x2f signature byte. */
              out->width = 1 + (payload[1] | ((payload[2] & 0x3F) << 8));
              out->height = 1 + ((payload[2] >> 6) | (payload[3] << 2) |
                                  ((payload[4] & 0x0F) << 10));
              return out->width > 0 && out->height > 0;
            }

          pos += 8 + chunk_size + (chunk_size & 1);  /* RIFF words */
        }
      return FALSE;
    }

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Syntax highlighting                                                 */
/* ------------------------------------------------------------------ */

/* Extension -> GtkSourceView language id (case-insensitive). Unknown
 * extensions fall through to plain text: highlighting must never be
 * load-bearing for the viewer. */
static const struct
{
  const char *ext;
  const char *lang_id;
} language_extensions[] = {
  { "c", "c" },         { "h", "c" },
  { "cpp", "cpp" },     { "cc", "cpp" },      { "cxx", "cpp" },
  { "hpp", "cpp" },     { "hh", "cpp" },
  { "sh", "sh" },       { "bash", "sh" },     { "zsh", "sh" },
  { "py", "python" },
  { "cmake", "cmake" },
  { "js", "js" },       { "mjs", "js" },      { "cjs", "js" },
  { "ts", "typescript" },
  { "json", "json" },   { "jsonc", "json" },
  { "yaml", "yaml" },   { "yml", "yaml" },
  { "toml", "toml" },
  { "ini", "ini" },     { "cfg", "ini" },
  { "md", "markdown" }, { "markdown", "markdown" },
  { "xml", "xml" },
  { "html", "html" },   { "htm", "html" },
  { "css", "css" },
  { NULL, NULL }
};

/* This trimmed install ships the GtkSourceView 5 library but not its
 * language-spec / style-scheme data (its directories hold only schema
 * files). The GtkSourceView 4 data dirs carry the same legacy XML
 * format, which GSV5 parses fine (verified), so they are appended to
 * the search paths when present. With neither available every lookup
 * returns NULL and the viewer just shows plain text — no error path. */
static void
viewer_init_highlight_data (void)
{
  static gsize done = 0;
  if (g_once_init_enter (&done))
    {
      const char *lang_dir = "/usr/share/gtksourceview-4/language-specs";
      const char *style_dir = "/usr/share/gtksourceview-4/styles";
      if (g_file_test (lang_dir, G_FILE_TEST_IS_DIR))
        gtk_source_language_manager_append_search_path (
            gtk_source_language_manager_get_default (), lang_dir);
      if (g_file_test (style_dir, G_FILE_TEST_IS_DIR))
        gtk_source_style_scheme_manager_append_search_path (
            gtk_source_style_scheme_manager_get_default (), style_dir);
      g_once_init_leave (&done, 1);
    }
}

static GtkSourceLanguage *
viewer_language_for_file (const char *basename)
{
  viewer_init_highlight_data ();
  GtkSourceLanguageManager *lm =
    gtk_source_language_manager_get_default ();

  /* Whole-name specials before the extension sweep. */
  if (g_ascii_strcasecmp (basename, "CMakeLists.txt") == 0)
    return gtk_source_language_manager_get_language (lm, "cmake");
  if (g_ascii_strcasecmp (basename, "meson.build") == 0)
    return gtk_source_language_manager_get_language (lm, "meson");

  const char *dot = strrchr (basename, '.');
  if (dot == NULL || dot[1] == '\0')
    return NULL;

  for (int i = 0; language_extensions[i].ext != NULL; i++)
    if (g_ascii_strcasecmp (dot + 1, language_extensions[i].ext) == 0)
      return gtk_source_language_manager_get_language (
          lm, language_extensions[i].lang_id);

  return NULL;
}

/* Adwaita has no single "right" SourceView scheme, so pick one that
 * matches the current colour scheme, walking a fallback list until a
 * scheme exists. NULL (none found) leaves text in the theme default —
 * still a graceful plain-text fallback. */
static GtkSourceStyleScheme *
viewer_pick_style_scheme (void)
{
  viewer_init_highlight_data ();
  GtkSourceStyleSchemeManager *sm =
    gtk_source_style_scheme_manager_get_default ();

  const char *const *preferred =
      adw_style_manager_get_dark (adw_style_manager_get_default ())
    ? (const char *const []) { "Adwaita-dark", "oblivion", "solarized-dark", NULL }
    : (const char *const []) { "Adwaita", "classic", "tango", "solarized-light", NULL };

  for (int i = 0; preferred[i] != NULL; i++)
    {
      GtkSourceStyleScheme *scheme =
        gtk_source_style_scheme_manager_get_scheme (sm, preferred[i]);
      if (scheme != NULL)
        return scheme;
    }
  return NULL;
}

static void
update_editor_colors (AdwStyleManager *manager, GParamSpec *pspec, GtkSourceBuffer *buffer)
{
  (void) manager;
  (void) pspec;
  /* Markdown and archive previews deliberately use the GTK theme. */
  if (gtk_source_buffer_get_style_scheme (buffer))
    gtk_source_buffer_set_style_scheme (buffer, viewer_pick_style_scheme ());
}

/* ------------------------------------------------------------------ */
/* Loading                                                             */
/* ------------------------------------------------------------------ */

static PreviewFormat
preview_type (GFile *file, const char *name, gboolean editable)
{
  if (file_looks_like_image (name))
    return PREVIEW_IMAGE;
  if (archives_support_file (file))
    return PREVIEW_ARCHIVE;
  g_autofree char *lower = g_ascii_strdown (name, -1);
  if (g_str_has_suffix (lower, ".ods"))
    return PREVIEW_ODS;
  if (g_str_has_suffix (lower, ".xlsx"))
    return PREVIEW_XLSX;
  if (!editable && g_str_has_suffix (lower, ".csv"))
    return PREVIEW_CSV;
  if (!editable && g_str_has_suffix (lower, ".tsv"))
    return PREVIEW_TSV;
  const char *media[] = {
    ".mp3", ".flac", ".oga", ".ogg", ".opus", ".wav", ".m4a", ".aac",
    ".mp4", ".mkv", ".webm", ".mov", ".avi", ".ogv", ".m4v", ".mpeg", ".mpg", NULL
  };
  for (guint i = 0; media[i]; i++)
    if (g_str_has_suffix (lower, media[i]))
      return PREVIEW_MEDIA;
  if (g_str_has_suffix (lower, ".pdf"))
    return PREVIEW_PDF;
  if (!editable && g_str_has_suffix (lower, ".json"))
    return PREVIEW_JSON;
  if (!editable && (g_str_has_suffix (lower, ".md") || g_str_has_suffix (lower, ".markdown")))
    return PREVIEW_MARKDOWN;
  return PREVIEW_TEXT;
}

static gboolean
binary_preview (PreviewFormat format)
{
  return format == PREVIEW_IMAGE || format == PREVIEW_PDF || format == PREVIEW_ARCHIVE ||
         format == PREVIEW_HEX || format == PREVIEW_MEDIA ||
         format == PREVIEW_XLSX || format == PREVIEW_ODS;
}

typedef struct
{
  GWeakRef pane;
  PreviewFormat format;
  FormattedPreview output;
  GBytes *cached_pdf;
  guint64 page;
  gboolean editable;
  guint64 size;
  char *etag;
} LoadData;

static void
load_data_free (gpointer user_data)
{
  LoadData *data = user_data;
  g_weak_ref_clear (&data->pane);
  g_free (data->etag);
  formatted_preview_clear (&data->output);
  g_clear_pointer (&data->cached_pdf, g_bytes_unref);
  g_free (data);
}

static void show_image_async (ViewerPane *self, GBytes *contents);
static void show_info_fallback (ViewerPane *self, guint64 size,
                                const ImageDimensions *dims, const char *reason);

static char *
stream_etag (GFileInputStream *stream, GCancellable *cancellable)
{
  g_autoptr(GFileInfo) info = g_file_input_stream_query_info (
    stream, G_FILE_ATTRIBUTE_ETAG_VALUE, cancellable, NULL);
  return info != NULL ? g_strdup (g_file_info_get_attribute_string (
                                  info, G_FILE_ATTRIBUTE_ETAG_VALUE)) : NULL;
}

#define HEX_BLOCK 4096

static char *
hex_dump (GBytes *bytes, guint64 offset)
{
  gsize length;
  const guint8 *data = g_bytes_get_data (bytes, &length);
  g_autoptr(GString) out = g_string_new (NULL);
  for (gsize i = 0; i < length; i += 16)
    {
      g_string_append_printf (out, "%08" G_GINT64_MODIFIER "X  ", offset + i);
      for (guint j = 0; j < 16; j++)
        {
          if (j == 8)
            g_string_append_c (out, ' ');
          if (i + j < length)
            g_string_append_printf (out, "%02X ", data[i + j]);
          else
            g_string_append (out, "   ");
        }
      g_string_append (out, " │ ");
      for (guint j = 0; j < 16 && i + j < length; j++)
        g_string_append_c (out, g_ascii_isprint (data[i + j]) ? data[i + j] : '.');
      g_string_append_c (out, '\n');
    }
  return g_string_free (g_steal_pointer (&out), FALSE);
}

static char *
image_metadata (GBytes *bytes)
{
  gsize length;
  const guint8 *data = g_bytes_get_data (bytes, &length);
  ExifData *exif = exif_data_new_from_data (data, length);
  g_autoptr(GString) out = g_string_new (NULL);
  if (exif)
    {
      const ExifTag tags[] = {
        EXIF_TAG_MAKE, EXIF_TAG_MODEL, EXIF_TAG_DATE_TIME_ORIGINAL,
        EXIF_TAG_EXPOSURE_TIME, EXIF_TAG_FNUMBER, EXIF_TAG_ISO_SPEED_RATINGS,
        EXIF_TAG_FOCAL_LENGTH
      };
      for (guint i = 0; i < G_N_ELEMENTS (tags); i++)
        {
          ExifEntry *entry = exif_data_get_entry (exif, tags[i]);
          char buffer[96] = { 0 };
          if (!entry || !exif_entry_get_value (entry, buffer, sizeof buffer) || !*buffer)
            continue;
          g_autofree char *value = g_utf8_make_valid (buffer, -1);
          g_strdelimit (value, "\n\r\t", ' ');
          const char *tag = exif_tag_get_title_in_ifd (tags[i], exif_entry_get_ifd (entry));
          g_string_append_printf (out, "\n%s   %s", tag ? tag : "EXIF", value);
        }
      exif_data_unref (exif);
    }
  return g_string_free (g_steal_pointer (&out), FALSE);
}

/* The task takes ownership of @bytes. The same bytes back every page
 * of an open PDF, even if the file on disk subsequently changes. */
static void
format_preview (GTask *task, LoadData *data, GBytes *bytes)
{
  if (data->format == PREVIEW_HEX)
    data->output.text = hex_dump (bytes, data->page * HEX_BLOCK);
  else if (data->format == PREVIEW_IMAGE)
    data->output.text = image_metadata (bytes);
  else if (data->format != PREVIEW_TEXT)
    {
      g_autoptr(GError) error = NULL;
      if (!preview_format (data->format, bytes, data->page, g_task_get_cancellable (task),
                           &data->output, &error))
        {
          if (error)
            {
              g_bytes_unref (bytes);
              g_task_return_error (task, g_steal_pointer (&error));
              return;
            }
          data->format = PREVIEW_TEXT;
        }
    }
  g_task_return_pointer (task, bytes, (GDestroyNotify) g_bytes_unref);
}

static void
read_preview (GTask *task, gpointer source, gpointer user_data,
              GCancellable *cancellable)
{
  LoadData *data = user_data;
  if (data->cached_pdf)
    {
      format_preview (task, data, g_steal_pointer (&data->cached_pdf));
      return;
    }
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInputStream) file_stream = g_file_read (G_FILE (source), cancellable, &error);
  if (file_stream == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  if (data->editable)
    data->etag = stream_etag (file_stream, cancellable);

  gsize limit = binary_preview (data->format) ? BINARY_MAX_LOAD_SIZE : MAX_LOAD_SIZE;
  if (data->format == PREVIEW_HEX)
    {
      limit = HEX_BLOCK;
      if (data->page > 0 && !g_seekable_seek (G_SEEKABLE (file_stream), data->page * HEX_BLOCK,
                                               G_SEEK_SET, cancellable, &error))
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
    }
  g_autoptr(GByteArray) bytes = g_byte_array_new ();
  guint8 chunk[64 * 1024];
  for (;;)
    {
      /* At the cap, read just one byte to distinguish EOF from a file
         that grew or reported the wrong size. */
      gsize available = limit - bytes->len;
      if (available == 0 && data->format == PREVIEW_HEX)
        break;
      gssize length = g_input_stream_read (G_INPUT_STREAM (file_stream), chunk,
        available > 0 ? MIN (available, sizeof chunk) : 1, cancellable, &error);
      if (length < 0)
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      if (length == 0)
        break;
      if (available == 0)
        {
          g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE,
                                   "The file exceeds the viewer's size limit.");
          return;
        }
      g_byte_array_append (bytes, chunk, length);
    }

  if (data->editable)
    {
      g_autofree char *current = stream_etag (file_stream, cancellable);
      if (current != NULL && data->etag != NULL && !g_str_equal (current, data->etag))
        {
          g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
                                   "The file changed while it was being read.");
          return;
        }
      if (data->etag == NULL)
        data->etag = g_steal_pointer (&current);
    }
  format_preview (task, data, g_byte_array_free_to_bytes (g_steal_pointer (&bytes)));
}

/* Image and PDF views share zoom and drag controls. Zoom changes only
 * the layout size. A quarter turn is a snapshot transform of the original
 * texture, so successive rotations never resample pixels. */
static void
fit_canvas (GtkAdjustment *adjustment, ViewerPane *self)
{
  GdkPaintable *paint = gtk_picture_get_paintable (GTK_PICTURE (self->picture));
  if (!paint)
    return;
  int width = gdk_paintable_get_intrinsic_width (paint);
  int height = gdk_paintable_get_intrinsic_height (paint);
  if (width <= 0 || height <= 0)
    return;
  int w = -1, h = -1;
  if (self->zoom > 0)
    {
      w = width;
      h = height;
    }
  else if (self->pdf_bytes)
    {
      int available = gtk_adjustment_get_page_size (adjustment);
      h = available > 0 && available < width ? MAX (1, height * available / width) : height;
    }
  gtk_widget_set_size_request (self->picture, w, h);
}

static void
update_canvas (ViewerPane *self)
{
  GdkPaintable *paint = self->original;
  if (!paint)
    return;
  int width = gdk_paintable_get_intrinsic_width (paint);
  int height = gdk_paintable_get_intrinsic_height (paint);
  g_autoptr(GdkPaintable) rotated = NULL;
  if (self->turn || self->zoom)
    {
      GtkSnapshot *snapshot = gtk_snapshot_new ();
      float scale = self->zoom ? self->zoom : 1;
      float w = MAX (1, (int) ((self->turn % 2 ? height : width) * scale));
      float h = MAX (1, (int) ((self->turn % 2 ? width : height) * scale));
      gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT (w / 2, h / 2));
      gtk_snapshot_rotate (snapshot, self->turn * 90);
      gtk_snapshot_scale (snapshot, scale, scale);
      gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT (-width / 2.f, -height / 2.f));
      gdk_paintable_snapshot (paint, snapshot, width, height);
      rotated = gtk_snapshot_free_to_paintable (snapshot, &GRAPHENE_SIZE_INIT (w, h));
      paint = rotated;
    }
  gtk_picture_set_paintable (GTK_PICTURE (self->picture), paint);
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (self->canvas);
  gtk_picture_set_content_fit (GTK_PICTURE (self->picture),
                               self->zoom ? GTK_CONTENT_FIT_FILL : GTK_CONTENT_FIT_SCALE_DOWN);
  GtkAlign align = self->zoom ? GTK_ALIGN_CENTER : GTK_ALIGN_FILL;
  gtk_widget_set_halign (self->picture, align);
  gtk_widget_set_valign (self->picture, align);
  gtk_widget_set_hexpand (self->picture, !self->zoom);
  gtk_widget_set_vexpand (self->picture, !self->zoom);
  fit_canvas (gtk_scrolled_window_get_hadjustment (scroll), self);
  g_autofree char *value = self->zoom ? g_strdup_printf ("%.0f%%", self->zoom * 100) : g_strdup ("Fit");
  gtk_menu_button_set_label (GTK_MENU_BUTTON (self->zoom_menu), value);
  gtk_widget_set_sensitive (self->visual_tools, TRUE);
}

static void
zoom_by (ViewerPane *self, double factor)
{
  GdkPaintable *paint = gtk_picture_get_paintable (GTK_PICTURE (self->picture));
  if (!paint)
    return;
  double zoom = self->zoom;
  if (!zoom)
    {
      double width = gdk_paintable_get_intrinsic_width (paint);
      double height = gdk_paintable_get_intrinsic_height (paint);
      zoom = MIN (1.0, MIN (gtk_widget_get_width (self->picture) / width,
                             gtk_widget_get_height (self->picture) / height));
    }
  self->zoom = CLAMP (zoom * factor, 0.02, 8.0);
  update_canvas (self);
}

static void
on_tool (GtkButton *button, ViewerPane *self)
{
  const char *action = g_object_get_data (G_OBJECT (button), "tool");
  if (g_str_equal (action, "zoom-in-symbolic"))
    zoom_by (self, 1.25);
  else if (g_str_equal (action, "zoom-out-symbolic"))
    zoom_by (self, 0.8);
  else
    {
      if (g_str_equal (action, "object-rotate-right-symbolic"))
        self->turn = (self->turn + 1) % 4;
      else if (g_str_equal (action, "object-rotate-left-symbolic"))
        self->turn = (self->turn + 3) % 4;
      else
        self->zoom = g_str_equal (action, "zoom-original-symbolic") ? 1 : 0;
      update_canvas (self);
      gtk_menu_button_popdown (GTK_MENU_BUTTON (self->zoom_menu));
    }
}

static gboolean
on_wheel (GtkEventController *controller, double dx G_GNUC_UNUSED, double dy, ViewerPane *self)
{
  if (!(gtk_event_controller_get_current_event_state (controller) & GDK_CONTROL_MASK) || dy == 0)
    return FALSE;
  zoom_by (self, dy < 0 ? 1.25 : 0.8);
  return TRUE;
}

static void
pan_begin (GtkGestureDrag *gesture G_GNUC_UNUSED, double x G_GNUC_UNUSED,
           double y G_GNUC_UNUSED, ViewerPane *self)
{
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (self->canvas);
  self->pan_x = gtk_adjustment_get_value (gtk_scrolled_window_get_hadjustment (scroll));
  self->pan_y = gtk_adjustment_get_value (gtk_scrolled_window_get_vadjustment (scroll));
}

static void
pan_update (GtkGestureDrag *gesture G_GNUC_UNUSED, double dx, double dy, ViewerPane *self)
{
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (self->canvas);
  gtk_adjustment_set_value (gtk_scrolled_window_get_hadjustment (scroll), self->pan_x - dx);
  gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (scroll), self->pan_y - dy);
}

static GtkWidget *
tool_button (GtkWidget *row, const char *icon, const char *label, ViewerPane *self)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_set_tooltip_text (button, label);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_focus_on_click (button, FALSE);
  g_object_set_data (G_OBJECT (button), "tool", (gpointer) icon);
  g_signal_connect (button, "clicked", G_CALLBACK (on_tool), self);
  gtk_box_append (GTK_BOX (row), button);
  return button;
}

static void
build_visual_tools (ViewerPane *self)
{
  self->visual_tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  self->zoom_out = tool_button (self->visual_tools, "zoom-out-symbolic", "Zoom out", self);
  self->zoom_menu = gtk_menu_button_new ();
  gtk_menu_button_set_label (GTK_MENU_BUTTON (self->zoom_menu), "Fit");
  gtk_menu_button_set_always_show_arrow (GTK_MENU_BUTTON (self->zoom_menu), TRUE);
  gtk_widget_set_tooltip_text (self->zoom_menu, "Zoom, rotation and image information");
  gtk_box_append (GTK_BOX (self->visual_tools), self->zoom_menu);
  self->zoom_in = tool_button (self->visual_tools, "zoom-in-symbolic", "Zoom in", self);
  GtkWidget *popover = gtk_popover_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
  gtk_widget_set_halign (row, GTK_ALIGN_CENTER);
  tool_button (row, "zoom-out-symbolic", "Zoom out", self);
  tool_button (row, "zoom-fit-best-symbolic", "Fit to view", self);
  tool_button (row, "zoom-original-symbolic", "Original size", self);
  tool_button (row, "zoom-in-symbolic", "Zoom in", self);
  tool_button (row, "object-rotate-left-symbolic", "Rotate left", self);
  tool_button (row, "object-rotate-right-symbolic", "Rotate right", self);
  gtk_box_append (GTK_BOX (box), row);
  GtkWidget *hint = gtk_label_new ("Ctrl + scroll to zoom   ·   Drag to pan");
  gtk_widget_add_css_class (hint, "caption");
  gtk_box_append (GTK_BOX (box), hint);
  self->metadata = gtk_label_new (NULL);
  gtk_label_set_selectable (GTK_LABEL (self->metadata), TRUE);
  gtk_label_set_wrap (GTK_LABEL (self->metadata), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (self->metadata), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_max_width_chars (GTK_LABEL (self->metadata), 36);
  gtk_box_append (GTK_BOX (box), self->metadata);
  gtk_popover_set_child (GTK_POPOVER (popover), box);
  gtk_menu_button_set_popover (GTK_MENU_BUTTON (self->zoom_menu), popover);
  gtk_widget_set_visible (self->visual_tools, FALSE);
}

static void
build_canvas (ViewerPane *self)
{
  self->picture = gtk_picture_new ();
  self->canvas = gtk_scrolled_window_new ();
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (self->canvas);
  gtk_scrolled_window_set_child (scroll, self->picture);
  g_signal_connect_object (gtk_scrolled_window_get_hadjustment (scroll),
                           "changed", G_CALLBACK (fit_canvas), self, 0);
  gtk_widget_set_vexpand (self->canvas, TRUE);
  gtk_widget_set_visible (self->canvas, FALSE);
  gtk_box_append (GTK_BOX (self), self->canvas);
  GtkEventController *wheel = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
  gtk_event_controller_set_propagation_phase (wheel, GTK_PHASE_CAPTURE);
  g_signal_connect (wheel, "scroll", G_CALLBACK (on_wheel), self);
  gtk_widget_add_controller (self->canvas, wheel);
  GtkGesture *drag = gtk_gesture_drag_new ();
  g_signal_connect (drag, "drag-begin", G_CALLBACK (pan_begin), self);
  g_signal_connect (drag, "drag-update", G_CALLBACK (pan_update), self);
  gtk_widget_add_controller (self->picture, GTK_EVENT_CONTROLLER (drag));
}

/* One failed preview must not cover the other file with an error dialog. */
static void
preview_notice (ViewerPane *self, const char *message)
{
  gtk_widget_set_visible (self->content_scroller, FALSE);
  gtk_widget_set_visible (self->pdf_controls, FALSE);
  gtk_widget_set_visible (self->canvas, FALSE);
  gtk_widget_set_visible (self->visual_tools, FALSE);
  gtk_label_set_text (GTK_LABEL (self->info_label), message);
  gtk_widget_set_visible (self->info_box, TRUE);
}

/* GtkMediaFile initializes its decoder only after explicit activation.
 * Following a selection must never start playback or acquire an audio device. */
static void
pause_media (GtkWidget *video, gpointer unused G_GNUC_UNUSED)
{
  GtkMediaStream *stream = GTK_IS_VIDEO (video) ? gtk_video_get_media_stream (GTK_VIDEO (video)) :
                           gtk_media_controls_get_media_stream (GTK_MEDIA_CONTROLS (video));
  if (stream)
    gtk_media_stream_pause (stream);
}

static void
clear_media (ViewerPane *self)
{
  pause_media (self->audio, NULL);
  gtk_media_controls_set_media_stream (GTK_MEDIA_CONTROLS (self->audio), NULL);
  gtk_widget_set_visible (self->audio, FALSE);
  pause_media (self->video, NULL);
  gtk_video_set_media_stream (GTK_VIDEO (self->video), NULL);
  gtk_widget_set_visible (self->video, FALSE);
  gtk_widget_set_visible (self->play, FALSE);
}

static void
media_error (GtkMediaStream *stream, GParamSpec *pspec G_GNUC_UNUSED, ViewerPane *self)
{
  const GError *error = gtk_media_stream_get_error (stream);
  if (error && (gtk_video_get_media_stream (GTK_VIDEO (self->video)) == stream ||
                gtk_media_controls_get_media_stream (GTK_MEDIA_CONTROLS (self->audio)) == stream))
    {
      gtk_widget_set_visible (self->audio, FALSE);
      gtk_widget_set_visible (self->video, FALSE);
      /* Backend diagnostics can include entire pipelines and source paths. */
      preview_notice (self, "Cannot play this file. It may be damaged or require another codec.");
    }
}

static void
play_media (GtkButton *button G_GNUC_UNUSED, ViewerPane *self)
{
  if (!self->file || !gtk_widget_get_visible (self->play))
    return;
  gtk_widget_set_visible (self->play, FALSE);
  g_autofree char *name = g_file_get_basename (self->file);
  g_autofree char *mime = g_content_type_guess (name, NULL, 0, NULL);
  g_autoptr(GtkMediaStream) stream = gtk_media_file_new_for_file (self->file);
  if (mime && g_str_has_prefix (mime, "audio/"))
    {
      gtk_widget_set_visible (self->audio, TRUE);
      gtk_media_controls_set_media_stream (GTK_MEDIA_CONTROLS (self->audio), stream);
    }
  else
    {
      gtk_widget_set_visible (self->video, TRUE);
      gtk_video_set_media_stream (GTK_VIDEO (self->video), stream);
    }
  g_signal_connect_object (stream, "notify::error", G_CALLBACK (media_error), self, 0);
  if (gtk_media_stream_get_error (stream))
    media_error (stream, NULL, self);
  else
    gtk_media_stream_play (stream);
}

static void
on_load_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  (void) source;
  (void) user_data;
  GTask *task = G_TASK (result);
  LoadData *data = g_task_get_task_data (task);
  g_autoptr(ViewerPane) self = g_weak_ref_get (&data->pane);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = g_task_propagate_pointer (task, &error);
  if (self == NULL || g_task_get_cancellable (task) != self->cancellable)
    return;

  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (root == NULL)
    return;

  if (bytes == NULL)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;

      gboolean oversized = g_error_matches (error, G_IO_ERROR, G_IO_ERROR_MESSAGE_TOO_LARGE);
      if (self->embedded || self->automatic)
        preview_notice (self, error->message);
      else if (binary_preview (data->format) && !oversized)
        show_info_fallback (self, data->size, &(ImageDimensions) { 0, 0 }, error->message);
      else
        {
          dialogs_show_message (GTK_WINDOW (root), oversized ? "File too large" : "Cannot open file",
                                error->message);
          viewer_pane_hide (self);
        }
      return;
    }
  if (data->format == PREVIEW_PDF)
    {
      g_clear_pointer (&self->pdf_bytes, g_bytes_unref);
      g_clear_object (&self->original);
      g_clear_pointer (&self->exif, g_free);
      self->pdf_bytes = g_steal_pointer (&bytes);
      self->page = data->page;
      g_set_object (&self->original, GDK_PAINTABLE (data->output.page));
      update_canvas (self);
      GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (self->canvas);
      gtk_adjustment_set_value (gtk_scrolled_window_get_hadjustment (scroll), 0);
      gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (scroll), 0);
      gtk_widget_set_sensitive (self->previous_page, self->page > 0);
      gtk_widget_set_sensitive (self->next_page, self->page + 1 < (guint64) data->output.pages);
      g_autofree char *label = g_strdup_printf ("%d / %d", (int) self->page + 1, data->output.pages);
      gtk_label_set_text (GTK_LABEL (self->page_label), label);
      viewer_test_note ("pdf page=%s", label);
      if (self->page == 0 && data->output.pages > 1 && g_getenv ("COMMANDER_TEST_KEY") &&
          g_getenv ("COMMANDER_TEST_PDF_NEXT"))
        g_signal_emit_by_name (self->next_page, "clicked");
      return;
    }
  if (data->format == PREVIEW_IMAGE)
    {
      self->exif = g_steal_pointer (&data->output.text);
      show_image_async (self, bytes);
      return;
    }

  if (data->format == PREVIEW_HEX)
    {
      self->page = data->page;
      guint64 pages = MAX (1, (self->file_size + HEX_BLOCK - 1) / HEX_BLOCK);
      gtk_widget_set_sensitive (self->previous_page, self->page > 0);
      gtk_widget_set_sensitive (self->next_page, self->page + 1 < pages && g_bytes_get_size (bytes) == HEX_BLOCK);
      g_autofree char *label = g_strdup_printf ("%" G_GUINT64_FORMAT " / %" G_GUINT64_FORMAT,
                                                self->page + 1, pages);
      gtk_label_set_text (GTK_LABEL (self->page_label), label);
      viewer_test_note ("hex page=%s", label);
    }

  gsize length;
  const char *contents = g_bytes_get_data (bytes, &length);
  if (data->output.text)
    {
      contents = data->output.text;
      length = strlen (contents);
    }
  else if (length == 0)
    contents = "";
  if (!g_utf8_validate (contents, (gssize) length, NULL))
    {
      viewer_test_note ("binary");
      if (self->embedded || self->automatic)
        {
          preview_notice (self, "Binary or unsupported text file. Use the hex viewer to inspect bytes.");
          return;
        }
      dialogs_show_message (GTK_WINDOW (root), "Binary or unsupported text file",
                            "This file contains binary data or text that is not UTF-8. Use the hex viewer to inspect bytes.");
      viewer_pane_hide (self);
      return;
    }

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  gboolean markdown = data->format == PREVIEW_MARKDOWN;
  if (data->format != PREVIEW_TEXT && data->format != PREVIEW_JSON)
    {
      gtk_source_buffer_set_language (GTK_SOURCE_BUFFER (buffer), NULL);
      gtk_source_buffer_set_style_scheme (GTK_SOURCE_BUFFER (buffer), NULL);
    }
  gtk_text_view_set_monospace (GTK_TEXT_VIEW (self->text_view), !markdown);
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (self->text_view),
                               markdown ? GTK_WRAP_WORD_CHAR : GTK_WRAP_NONE);
  gtk_text_buffer_set_text (buffer, contents, (gint) length);
  GtkTextIter beginning;
  gtk_text_buffer_get_start_iter (buffer, &beginning);
  gtk_text_buffer_place_cursor (buffer, &beginning);
  if (data->format == PREVIEW_HEX)
    gtk_text_view_scroll_to_iter (GTK_TEXT_VIEW (self->text_view), &beginning, 0, TRUE, 0, 0);
  if (markdown)
    {
      preview_style_markdown (buffer, &data->output);
      viewer_test_note ("markdown styles=%u", data->output.styles->len);
    }
  else if (data->format == PREVIEW_ARCHIVE)
    viewer_test_note ("archive");
  else if (data->format == PREVIEW_JSON)
    viewer_test_note ("json");
  const char *expected = g_getenv ("COMMANDER_TEST_PREVIEW_TEXT");
  if (expected && g_getenv ("COMMANDER_TEST_KEY"))
    viewer_test_note ("expected-text=%d editable=%d",
                      g_strstr_len (contents, length, expected) != NULL, self->editable);
  gtk_text_buffer_set_modified (buffer, FALSE);
  self->etag = g_steal_pointer (&data->etag);
  gtk_text_view_set_editable (GTK_TEXT_VIEW (self->text_view), self->editable);
  gtk_widget_set_sensitive (self->save_button, self->editable);
  if (self->search_active)
    refresh_matches (self);

  viewer_test_note ("text");

  /* TEST-VIEWER: lang=<id> proves the highlighting engine actually
   * attached a language (the suite greps for this); plain files emit
   * no line. */
  GtkSourceLanguage *lang =
    gtk_source_buffer_get_language (GTK_SOURCE_BUFFER (buffer));
  if (lang != NULL)
    viewer_test_note ("lang=%s", gtk_source_language_get_id (lang));
}

/* ------------------------------------------------------------------ */
/* Image loading                                                       */
/* ------------------------------------------------------------------ */

typedef struct
{
  GWeakRef pane;
  guint generation;
  guint64 file_size;
  ImageDimensions dims;   /* 0x0 when the header was unreadable */
} ImageLoadData;

/* Unsupported binary preview: show file information and the desktop opener. */
static void
show_info_fallback (ViewerPane *self, guint64 size,
                    const ImageDimensions *dims, const char *reason)
{
  if (self->embedded)
    {
      preview_notice (self, reason);
      return;
    }
  g_autofree char *filename = g_file_get_basename (self->file);
  g_autofree char *basename = g_filename_display_name (filename);
  g_autofree char *mime = g_content_type_guess (basename, NULL, 0, NULL);
  g_autofree char *formatted_size = g_format_size (size);

  g_autoptr(GString) text = g_string_new (NULL);
  g_string_append_printf (text, "%s\n", basename);
  g_string_append_printf (text, "Type: %s\n", mime != NULL ? mime : "unknown");
  g_string_append_printf (text, "Size: %s\n", formatted_size);
  if (dims->width > 0 && dims->height > 0)
    g_string_append_printf (text, "Dimensions: %dx%d\n",
                            dims->width, dims->height);
  g_string_append_printf (text,
                          "\nCould not preview this file: %s", reason);
  gtk_label_set_text (GTK_LABEL (self->info_label), text->str);

  gtk_widget_set_visible (self->content_scroller, FALSE);
  gtk_widget_set_visible (self->visual_tools, FALSE);
  gtk_widget_set_visible (self->info_box, TRUE);

  gtk_widget_set_visible (self->canvas, FALSE);
  gtk_widget_set_visible (self->pdf_controls, FALSE);
  viewer_test_note (file_looks_like_image (basename) ? "image-failed" : "preview-failed");
}

static void
on_open_external_clicked (GtkButton *button, ViewerPane *self)
{
  (void) button;

  const char *path = g_file_peek_path (self->file);
  if (path == NULL)
    {
      dialogs_show_message (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                            "Cannot open file",
                            "Remote files cannot be opened externally.");
      return;
    }

  /* Same shape as operations_run_file(), but via xdg-open: the viewer
   * has no FilePanel to hand that function, and "running" an image is
   * never what the user means. Fire-and-forget: the opener is a
   * separate program whose lifetime is not ours. */
  GSubprocessLauncher *launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_NONE);
  g_autoptr(GError) error = NULL;
  const gchar *argv[] = { "xdg-open", path, NULL };
  GSubprocess *subprocess =
    g_subprocess_launcher_spawnv (launcher, argv, &error);

  /* spawnv() does not consume the launcher. */
  g_object_unref (launcher);

  if (subprocess == NULL)
    dialogs_show_message (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                          "Cannot open file", error->message);
  else
    g_object_unref (subprocess);
}

/* One-shot TEST-VIEWER geometry line; see on_image_ready() for why
 * the suite asserts on numbers instead of pixels. Holds a ref.
 * Retries until the first layout landed (llvmpipe under Xvfb is slow),
 * at most ~10 tries. */
typedef struct
{
  ViewerPane *pane;
  guint generation;
  int tries;
} GeometryNote;

static gboolean
viewer_picture_geometry_note (gpointer user_data)
{
  GeometryNote *note = (GeometryNote *) user_data;
  ViewerPane *self = note->pane;
  GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (self)));

  if (note->generation != self->load_generation ||
      root == NULL ||
      !gtk_widget_get_visible (GTK_WIDGET (self)))
    {
      g_object_unref (self);
      g_free (note);
      return G_SOURCE_REMOVE;
    }

  graphene_rect_t bounds = { { 0, 0 }, { 0, 0 } };
  gboolean laid_out = gtk_widget_get_mapped (self->picture) &&
    gtk_widget_compute_bounds (self->picture, root, &bounds) &&
    bounds.size.width > 0 && bounds.size.height > 0;

  if (!laid_out && ++note->tries < 10)
    return G_SOURCE_CONTINUE;   /* not laid out yet; try again */

  gint min_w, nat_w, min_h, nat_h;
  gtk_widget_measure (self->picture, GTK_ORIENTATION_HORIZONTAL, -1,
                      &min_w, &nat_w, NULL, NULL);
  gtk_widget_measure (self->picture, GTK_ORIENTATION_VERTICAL, -1,
                      &min_h, &nat_h, NULL, NULL);
  viewer_test_note ("picture alloc=%dx%d natural=%dx%d mapped=%d "
                    "laid=%d root=%dx%d",
                    (gint) bounds.size.width, (gint) bounds.size.height,
                    nat_w, nat_h,
                    gtk_widget_get_mapped (self->picture), laid_out,
                    gtk_widget_get_width (root), gtk_widget_get_height (root));

  g_object_unref (self);
  g_free (note);
  return G_SOURCE_REMOVE;
}

static void
on_image_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autofree ImageLoadData *data = user_data;
  g_autoptr(ViewerPane) self = g_weak_ref_get (&data->pane);
  g_weak_ref_clear (&data->pane);

  (void) source;
  g_autoptr(GError) error = NULL;
  /* at_scale_async shares the plain stream finish (no scale params). */
  g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new_from_stream_finish (result, &error);

  /* A newer show/hide superseded this load: drop the result quietly. */
  if (self == NULL || data->generation != self->load_generation ||
      gtk_widget_get_root (GTK_WIDGET (self)) == NULL)
    return;

  if (pixbuf == NULL)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        show_info_fallback (self, data->file_size, &data->dims,
                                  error->message);
      return;
    }

  /* Match the automatic camera orientation used in thumbnail view. */
  g_autoptr(GdkPixbuf) upright = gdk_pixbuf_apply_embedded_orientation (pixbuf);
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  self->original = GDK_PAINTABLE (gdk_texture_new_for_pixbuf (upright));
  G_GNUC_END_IGNORE_DEPRECATIONS
  g_autofree char *size = g_format_size (data->file_size);
  g_autofree char *metadata = g_strdup_printf ("%d × %d px   ·   %s%s",
    data->dims.width > 0 ? data->dims.width : gdk_pixbuf_get_width (pixbuf),
    data->dims.height > 0 ? data->dims.height : gdk_pixbuf_get_height (pixbuf),
    size, self->exif ? self->exif : "");
  gtk_label_set_text (GTK_LABEL (self->metadata), metadata);
  update_canvas (self);

  /* Original dimensions when the header told us, decoded size else. */
  viewer_test_note ("image %dx%d",
                    data->dims.width > 0 ? data->dims.width
                                         : gdk_pixbuf_get_width (pixbuf),
                    data->dims.height > 0 ? data->dims.height
                                          : gdk_pixbuf_get_height (pixbuf));

  /* Geometry follow-up once the first frame landed: alloc vs natural
   * decides what SCALE_DOWN paints (this build's gtkenums.h: scaled
   * down to fit if needed, original size otherwise) — the suite has
   * no pixel capture under Xvfb, so it asserts on these numbers. */
  if (g_getenv ("COMMANDER_TEST_KEY") != NULL)
    {
      GeometryNote *note = g_new0 (GeometryNote, 1);
      note->pane = g_object_ref (self);
      note->generation = self->load_generation;
      g_timeout_add (300, viewer_picture_geometry_note, note);
    }
}

static void
show_image_async (ViewerPane *self, GBytes *contents)
{
  /* Use the header of the same capped input that will be decoded. */
  gsize size;
  const guint8 *header = g_bytes_get_data (contents, &size);
  ImageDimensions dims = { 0, 0 };
  if (size && !image_header_dimensions (header, MIN (size, IMAGE_HEADER_SLICE), &dims))
    dims = (ImageDimensions) { 0, 0 };

  /* Exact dims when known (at_scale then does not resample); the cap
   * otherwise, and always clamped so huge images get downscaled. */
  gint target_w = dims.width > 0 ? dims.width : IMAGE_MAX_DIM;
  gint target_h = dims.height > 0 ? dims.height : IMAGE_MAX_DIM;
  if (target_w > IMAGE_MAX_DIM)
    target_w = IMAGE_MAX_DIM;
  if (target_h > IMAGE_MAX_DIM)
    target_h = IMAGE_MAX_DIM;

  g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes (contents);

  ImageLoadData *data = g_new0 (ImageLoadData, 1);
  g_weak_ref_init (&data->pane, self);
  data->generation = self->load_generation;
  data->file_size = size;
  data->dims = dims;
  gdk_pixbuf_new_from_stream_at_scale_async (stream, target_w, target_h,
                                             TRUE, self->cancellable,
                                             on_image_ready, data);
}

/* ------------------------------------------------------------------ */
/* Saving (editor mode)                                                */
/* ------------------------------------------------------------------ */

typedef struct
{
  ViewerPane *pane;
  guint generation;
  guint revision;
} SaveData;

static void
on_editor_changed (GtkTextBuffer *buffer, ViewerPane *self)
{
  (void) buffer;
  self->edit_revision++;
  if (self->search_active && !self->matches_stale)
    {
      /* Offsets no longer describe the edited text. Recompute on Find,
       * without moving the caret out from under the user as they type. */
      clear_matches (self);
      self->matches_stale = TRUE;
    }
}

static void
update_editor_title (GtkTextBuffer *buffer, ViewerPane *self)
{
  if (!viewer_pane_is_editable (self))
    return;
  g_autofree char *basename = g_file_get_basename (self->file);
  g_autofree char *display = g_filename_display_name (basename);
  g_autofree char *title = g_strdup_printf ("%s%s — editing",
    gtk_text_buffer_get_modified (buffer) ? "Unsaved · " : "", display);
  gtk_label_set_text (GTK_LABEL (self->name_label), title);
}

static void
on_save_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autofree SaveData *data = user_data;
  g_autoptr(ViewerPane) self = data->pane;
  g_autoptr(GError) error = NULL;
  g_autofree char *etag = NULL;
  gboolean saved = g_file_replace_contents_finish (G_FILE (source), result,
                                                     &etag, &error);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (data->generation != self->load_generation || root == NULL)
    return;

  if (!saved)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
        dialogs_show_message (GTK_WINDOW (root), "File changed on disk",
                              "Your edits are still open. Reopening the file "
                              "will load the current version from disk.");
      else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        dialogs_show_message (GTK_WINDOW (root), "Save failed", error->message);
    }
  else
    {
      g_free (self->etag);
      self->etag = g_steal_pointer (&etag);
      if (data->revision == self->edit_revision)
        {
          GtkTextBuffer *buffer =
            gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
          gtk_text_buffer_set_modified (buffer, FALSE);
        }
    }

  gtk_widget_set_sensitive (self->save_button, TRUE);
}

static void
on_save_clicked (GtkButton *button, ViewerPane *self)
{
  if (!gtk_widget_get_sensitive (GTK_WIDGET (button)) || self->file == NULL)
    return;

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds (buffer, &start, &end);

  char *text = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
  g_autoptr(GBytes) contents = g_bytes_new_take (text, strlen (text));
  SaveData *data = g_new (SaveData, 1);
  *data = (SaveData) { g_object_ref (self), self->load_generation,
                       self->edit_revision };

  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  g_file_replace_contents_bytes_async (self->file, contents, self->etag,
                                       FALSE, G_FILE_CREATE_NONE,
                                       self->cancellable, on_save_ready, data);
}

static void
save_editor (GtkWidget *widget, const char *action, GVariant *parameter)
{
  (void) action;
  (void) parameter;
  ViewerPane *self = VIEWER_PANE (widget);
  if (viewer_pane_has_unsaved_changes (self))
    on_save_clicked (GTK_BUTTON (self->save_button), self);
}

static void
on_close_clicked (GtkButton *button, ViewerPane *self)
{
  (void) button;
  viewer_pane_request_close (self,
    GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))), FALSE);
}

static void
on_maximize_clicked (GtkButton *button, ViewerPane *self)
{
  (void) button;
  g_signal_emit (self, viewer_pane_signals[VIEWER_MAXIMIZE_REQUESTED], 0);
}

/* ------------------------------------------------------------------ */
/* Find (Ctrl+F)                                                       */
/* ------------------------------------------------------------------ */

static void
clear_highlights (ViewerPane *self)
{
  if (self->match_tag != NULL && self->matches_applied)
    {
      self->matches_applied = FALSE;
      GtkTextBuffer *buffer =
        gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
      GtkTextIter start, end;
      gtk_text_buffer_get_bounds (buffer, &start, &end);
      gtk_text_buffer_remove_tag (buffer, self->match_tag, &start, &end);
    }
}

static void
clear_matches (ViewerPane *self)
{
  if (self->matches != NULL)
    g_array_set_size (self->matches, 0);
  self->match_index = 0;
  clear_highlights (self);
  gtk_label_set_text (GTK_LABEL (self->search_count), "");
}

/* Dense search terms (e.g. a digit in a hex dump) can generate thousands
 * of GTK tag ranges per keystroke. Keep all matches navigable but paint
 * only the current batch, updating it on wraparound or a page crossing. */
#define HIGHLIGHT_BATCH 512

static void
goto_match (ViewerPane *self, gint delta)
{
  guint n = self->matches != NULL ? self->matches->len : 0;
  if (n == 0)
    return;

  guint old_batch = self->match_index / HIGHLIGHT_BATCH;
  self->match_index = (self->match_index + delta + n) % n;

  SearchMatch *m = &g_array_index (self->matches, SearchMatch,
                                   self->match_index);
  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  GtkTextIter s, e;
  guint batch = self->match_index / HIGHLIGHT_BATCH;
  if (!self->matches_applied || old_batch != batch)
    {
      clear_highlights (self);
      guint first = batch * HIGHLIGHT_BATCH;
      GtkTextIter cursor;
      gint offset = g_array_index (self->matches, SearchMatch, first).start;
      gtk_text_buffer_get_iter_at_offset (buffer, &cursor, offset);
      for (guint i = first; i < MIN (n, first + HIGHLIGHT_BATCH); i++)
        {
          SearchMatch hit = g_array_index (self->matches, SearchMatch, i);
          gtk_text_iter_forward_chars (&cursor, hit.start - offset);
          s = cursor;
          gtk_text_iter_forward_chars (&cursor, hit.end - hit.start);
          gtk_text_buffer_apply_tag (buffer, self->match_tag, &s, &cursor);
          offset = hit.end;
        }
      self->matches_applied = TRUE;
    }
  gtk_text_buffer_get_iter_at_offset (buffer, &s, m->start);
  gtk_text_buffer_get_iter_at_offset (buffer, &e, m->end);
  gtk_text_buffer_select_range (buffer, &s, &e);

  gtk_text_view_scroll_to_mark (GTK_TEXT_VIEW (self->text_view),
                                gtk_text_buffer_get_insert (buffer),
                                0.0, TRUE, 0.0, 0.5);

  g_autofree char *label =
    g_strdup_printf ("%u/%u", self->match_index + 1, n);
  gtk_label_set_text (GTK_LABEL (self->search_count), label);
}

static void
add_match (ViewerPane *self, gint start, gint end)
{
  SearchMatch match = { start, end };
  if (self->matches == NULL)
    self->matches = g_array_new (FALSE, FALSE, sizeof (SearchMatch));
  g_array_append_val (self->matches, match);
}

static void
refresh_matches (ViewerPane *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->search_entry));

  clear_matches (self);
  self->matches_stale = FALSE;

  if (text == NULL || *text == '\0')
    return;

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  g_autofree char *escaped = g_regex_escape_string (text, -1);
  g_autoptr(GRegex) pattern = g_regex_new (escaped, G_REGEX_CASELESS | G_REGEX_OPTIMIZE,
                                         0, NULL);
  if (pattern != NULL)
    {
      /* Search all matches without case-folding the rest of the line
         again for each hit. Advance from the last match in UTF-8 units. */
      g_autofree char *contents = gtk_text_buffer_get_text (buffer, &start, &end, TRUE);
      g_autoptr(GMatchInfo) hits = NULL;
      g_regex_match (pattern, contents, 0, &hits);
      const char *scan = contents;
      gint offset = 0;
      while (g_match_info_matches (hits))
        {
          gint byte_start, byte_end;
          g_match_info_fetch_pos (hits, 0, &byte_start, &byte_end);
          const char *match_start = contents + byte_start;
          const char *match_end = contents + byte_end;
          gint position = offset + g_utf8_pointer_to_offset (scan, match_start);
          offset = position + g_utf8_pointer_to_offset (match_start, match_end);
          add_match (self, position, offset);
          scan = match_end;
          if (!g_match_info_next (hits, NULL))
            break;
        }
    }
  else
    {
      /* Very long literal queries can exceed the regex compiler's limit. */
      GtkTextIter cursor = start;
      while (gtk_text_iter_forward_search (&cursor, text, GTK_TEXT_SEARCH_CASE_INSENSITIVE,
                                           &start, &end, NULL))
        {
          add_match (self, gtk_text_iter_get_offset (&start), gtk_text_iter_get_offset (&end));
          cursor = end;
        }
    }

  if (self->matches == NULL || self->matches->len == 0)
    gtk_label_set_text (GTK_LABEL (self->search_count), "0");
  else
    {
      self->match_index = 0;
      goto_match (self, 0);
    }
}

static void
on_search_changed (GtkEditable *entry, ViewerPane *self)
{
  (void) entry;
  refresh_matches (self);
}

static gboolean
on_search_key (GtkEventControllerKey *controller, guint keyval,
               guint keycode, GdkModifierType state, gpointer user_data)
{
  (void) controller;
  (void) keycode;
  ViewerPane *self = (ViewerPane *) user_data;

  if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
    {
      if (self->matches_stale)
        refresh_matches (self);
      else
        goto_match (self, (state & GDK_SHIFT_MASK) != 0 ? -1 : 1);
      return TRUE;
    }

  return FALSE;
}

void
viewer_pane_open_search (ViewerPane *self)
{
  g_return_if_fail (VIEWER_IS_PANE (self));
  if (!gtk_widget_get_visible (self->content_scroller))
    return;

  self->search_active = TRUE;
  gtk_widget_set_visible (self->search_bar, TRUE);
  gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (self->search_bar), TRUE);
  refresh_matches (self);
  gtk_widget_grab_focus (self->search_entry);
  gtk_editable_select_region (GTK_EDITABLE (self->search_entry), 0, -1);
}

void
viewer_pane_close_search (ViewerPane *self)
{
  g_return_if_fail (VIEWER_IS_PANE (self));

  self->search_active = FALSE;
  gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (self->search_bar), FALSE);
  gtk_widget_set_visible (self->search_bar, FALSE);
  clear_matches (self);
  gtk_widget_grab_focus (self->text_view);
}

gboolean
viewer_pane_search_active (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);
  return self->search_active;
}


/* ------------------------------------------------------------------ */
/* Closing and replacing the viewer                                   */
/* ------------------------------------------------------------------ */

gboolean
viewer_pane_has_unsaved_changes (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  return self->file != NULL && self->editable &&
         gtk_text_buffer_get_modified (buffer);
}

static void
on_request_close_done (gboolean confirmed, gpointer user_data)
{
  g_autoptr(ViewerPane) self = user_data;
  self->confirmation_pending = FALSE;
  if (confirmed && gtk_widget_get_root (GTK_WIDGET (self)) != NULL)
    viewer_pane_hide (self);
}

void
viewer_pane_request_close (ViewerPane *self, GtkWindow *parent,
                           gboolean confirm_read_only)
{
  g_return_if_fail (VIEWER_IS_PANE (self));

  viewer_pane_cancel_pending_open (self);
  if (self->confirmation_pending || self->file == NULL)
    return;

  if (viewer_pane_has_unsaved_changes (self))
    {
      self->confirmation_pending = TRUE;
      dialogs_confirm (parent, "Discard unsaved changes?",
                       "The file has unsaved changes. Close anyway?",
                       TRUE, "Discard Changes", on_request_close_done,
                       g_object_ref (self));
      return;
    }

  if (confirm_read_only && !self->editable)
    {
      self->confirmation_pending = TRUE;
      dialogs_confirm (parent, "Close viewer?", "",
                       FALSE, "Close", on_request_close_done,
                       g_object_ref (self));
      return;
    }

  viewer_pane_hide (self);
}

/* ------------------------------------------------------------------ */
/* Focus query                                                         */
/* ------------------------------------------------------------------ */

static gboolean
 subtree_has_focus (GtkWidget *widget)
{
  if (gtk_widget_has_focus (widget))
    return TRUE;

  for (GtkWidget *child = gtk_widget_get_first_child (widget);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    if (subtree_has_focus (child))
      return TRUE;

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* GObject boilerplate                                                 */
/* ------------------------------------------------------------------ */

static void
viewer_pane_dispose (GObject *object)
{
  ViewerPane *self = (ViewerPane *) object;

  viewer_pane_cancel_pending_open (self);
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->file);
  g_clear_pointer (&self->pdf_bytes, g_bytes_unref);
  g_clear_object (&self->original);
  g_clear_pointer (&self->exif, g_free);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->etag, g_free);
  g_clear_pointer (&self->matches, g_array_unref);

  G_OBJECT_CLASS (viewer_pane_parent_class)->dispose (object);
}

static void
viewer_pane_class_init (ViewerPaneClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  gtk_widget_class_install_action (widget_class, "editor.save", NULL, save_editor);
  gtk_widget_class_add_binding_action (widget_class, GDK_KEY_s, GDK_CONTROL_MASK,
                                       "editor.save", NULL);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = viewer_pane_dispose;

  viewer_pane_signals[VIEWER_MAXIMIZE_REQUESTED] =
    g_signal_new ("maximize-requested", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  viewer_pane_signals[VIEWER_STEP_FILE] =
    g_signal_new ("step-file", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_INT);
  viewer_pane_signals[VIEWER_OPENED] =
    g_signal_new ("opened", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  viewer_pane_signals[VIEWER_CLOSED] =
    g_signal_new ("closed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
on_step_file (GtkButton *button, ViewerPane *self)
{
  gboolean previous = GTK_WIDGET (button) == gtk_widget_get_first_child (self->file_controls);
  g_signal_emit (self, viewer_pane_signals[VIEWER_STEP_FILE], 0, previous ? -1 : 1);
}

static void
on_step_page (GtkButton *button, ViewerPane *self)
{
  if ((!self->hex && !self->pdf_bytes) || !gtk_widget_get_sensitive (GTK_WIDGET (button)))
    return;
  gtk_widget_set_sensitive (self->previous_page, FALSE);
  gtk_widget_set_sensitive (self->next_page, FALSE);
  gtk_label_set_text (GTK_LABEL (self->page_label), "…");
  LoadData *data = g_new0 (LoadData, 1);
  g_weak_ref_init (&data->pane, self);
  data->format = self->hex ? PREVIEW_HEX : PREVIEW_PDF;
  data->cached_pdf = self->hex ? NULL : g_bytes_ref (self->pdf_bytes);
  data->size = self->file_size;
  data->page = self->page + (GTK_WIDGET (button) == self->next_page ? 1 : -1);
  g_autoptr(GTask) task = g_task_new (self->file, self->cancellable, on_load_ready, NULL);
  g_task_set_task_data (task, data, load_data_free);
  g_task_run_in_thread (task, read_preview);
}

static GtkWidget *
step_button (GtkWidget *box, const char *icon, const char *label, GCallback callback,
             ViewerPane *self)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_tooltip_text (button, label);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  gtk_widget_set_focus_on_click (button, FALSE);
  g_signal_connect (button, "clicked", callback, self);
  gtk_box_append (GTK_BOX (box), button);
  return button;
}

static void
viewer_pane_init (ViewerPane *self)
{
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self),
                                  GTK_ORIENTATION_VERTICAL);
  gtk_box_set_spacing (GTK_BOX (self), 4);
  gtk_widget_set_margin_start (GTK_WIDGET (self), 6);
  gtk_widget_set_margin_end (GTK_WIDGET (self), 6);
  gtk_widget_set_margin_top (GTK_WIDGET (self), 4);
  gtk_widget_set_margin_bottom (GTK_WIDGET (self), 4);

  /* Header row: file name + (in edit mode) Save, plus a Close button. */
  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);

  self->name_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->name_label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (self->name_label),
                           PANGO_ELLIPSIZE_START);
  gtk_widget_add_css_class (self->name_label, "heading");
  gtk_widget_set_hexpand (self->name_label, TRUE);

  self->save_button = gtk_button_new_with_label ("Save");
  gtk_widget_add_css_class (self->save_button, "suggested-action");
  gtk_widget_set_tooltip_text (self->save_button, "Save the file (Ctrl+S)");
  gtk_widget_set_visible (self->save_button, FALSE);
  gtk_widget_set_sensitive (self->save_button, FALSE);
  g_signal_connect (self->save_button, "clicked",
                    G_CALLBACK (on_save_clicked), self);

  GtkWidget *max_button = self->max_button = gtk_button_new_from_icon_name (
    "view-fullscreen-symbolic");
  gtk_widget_set_tooltip_text (max_button, "Maximize the bottom area");
  gtk_widget_set_valign (max_button, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (max_button, "flat");
  g_signal_connect (max_button, "clicked",
                    G_CALLBACK (on_maximize_clicked), self);

  GtkWidget *close_button = self->close_button = gtk_button_new_from_icon_name ("window-close-symbolic");
  gtk_widget_set_tooltip_text (close_button, "Close the pane (Esc)");
  g_signal_connect (close_button, "clicked",
                    G_CALLBACK (on_close_clicked), self);

  self->file_controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  step_button (self->file_controls, "go-previous-symbolic", "Previous file (Left)",
               G_CALLBACK (on_step_file), self);
  step_button (self->file_controls, "go-next-symbolic", "Next file (Right)",
               G_CALLBACK (on_step_file), self);
  self->pdf_controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  self->previous_page = step_button (self->pdf_controls, "go-up-symbolic", "Previous page",
                                     G_CALLBACK (on_step_page), self);
  self->page_label = gtk_label_new ("");
  gtk_box_append (GTK_BOX (self->pdf_controls), self->page_label);
  self->next_page = step_button (self->pdf_controls, "go-down-symbolic", "Next page",
                                 G_CALLBACK (on_step_page), self);
  gtk_widget_set_visible (self->pdf_controls, FALSE);
  gtk_box_append (GTK_BOX (header), self->name_label);
  gtk_box_append (GTK_BOX (header), self->pdf_controls);
  build_visual_tools (self);
  gtk_box_append (GTK_BOX (header), self->visual_tools);
  gtk_box_append (GTK_BOX (header), self->file_controls);
  gtk_box_append (GTK_BOX (header), self->save_button);
  gtk_box_append (GTK_BOX (header), max_button);
  gtk_box_append (GTK_BOX (header), close_button);
  gtk_box_append (GTK_BOX (self), header);

  /* Find bar (Ctrl+F): entry + match counter. */
  self->search_bar = gtk_search_bar_new ();
  {
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    self->search_entry = gtk_search_entry_new ();
    gtk_widget_set_hexpand (self->search_entry, TRUE);
    g_signal_connect (self->search_entry, "changed",
                      G_CALLBACK (on_search_changed), self);
    GtkEventController *keys = gtk_event_controller_key_new ();
    g_signal_connect (keys, "key-pressed",
                      G_CALLBACK (on_search_key), self);
    gtk_widget_add_controller (self->search_entry, keys);

    self->search_count = gtk_label_new ("");
    gtk_widget_add_css_class (self->search_count, "dim-label");

    gtk_box_append (GTK_BOX (row), self->search_entry);
    gtk_box_append (GTK_BOX (row), self->search_count);
    gtk_search_bar_set_child (GTK_SEARCH_BAR (self->search_bar), row);
  }
  gtk_widget_set_visible (self->search_bar, FALSE);
  gtk_box_append (GTK_BOX (self), self->search_bar);

  /* GtkSourceView instead of a plain GtkTextView: syntax highlighting
   * runs incrementally on worker threads inside GtkSourceBuffer, so
   * even a 10 MB file (the text cap above) never blocks the main
   * loop — no extra size cap or chunking needed on our side. Search
   * tags below are registered on this (source) buffer like before. */
  self->text_view = GTK_WIDGET (gtk_source_view_new ());
  g_signal_connect_object (adw_style_manager_get_default (), "notify::dark",
                           G_CALLBACK (update_editor_colors),
                           gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view)), 0);
  g_signal_connect_object (gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view)),
                           "changed", G_CALLBACK (on_editor_changed), self, 0);
  g_signal_connect_object (gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view)),
                           "modified-changed", G_CALLBACK (update_editor_title), self, 0);
  gtk_text_view_set_monospace (GTK_TEXT_VIEW (self->text_view), TRUE);
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (self->text_view), GTK_WRAP_NONE);
  gtk_text_view_set_left_margin (GTK_TEXT_VIEW (self->text_view), 12);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (self->text_view), 12);
  gtk_text_view_set_top_margin (GTK_TEXT_VIEW (self->text_view), 8);
  gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (self->text_view), 8);

  /* This GTK build only accepts buffer-registered tags. */
  self->match_tag =
    gtk_text_buffer_create_tag (gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view)),
                                "search-match",
                                "background", "#f9d65c",
                                "foreground", "#241f31", NULL);

  self->content_scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->content_scroller),
                                  GTK_POLICY_AUTOMATIC,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (self->content_scroller, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->content_scroller),
                                 self->text_view);
  gtk_box_append (GTK_BOX (self), self->content_scroller);

  build_canvas (self);
  self->play = gtk_button_new_with_label ("Play media");
  gtk_widget_set_halign (self->play, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->play, GTK_ALIGN_CENTER);
  gtk_widget_set_vexpand (self->play, TRUE);
  gtk_widget_set_visible (self->play, FALSE);
  g_signal_connect (self->play, "clicked", G_CALLBACK (play_media), self);
  gtk_box_append (GTK_BOX (self), self->play);
  self->audio = gtk_media_controls_new (NULL);
  gtk_widget_set_vexpand (self->audio, TRUE);
  gtk_widget_set_valign (self->audio, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (self->audio, FALSE);
  g_signal_connect (self->audio, "unmap", G_CALLBACK (pause_media), NULL);
  gtk_box_append (GTK_BOX (self), self->audio);
  self->video = gtk_video_new ();
  gtk_video_set_autoplay (GTK_VIDEO (self->video), FALSE);
  gtk_widget_set_vexpand (self->video, TRUE);
  gtk_widget_set_visible (self->video, FALSE);
  g_signal_connect (self->video, "unmap", G_CALLBACK (pause_media), NULL);
  gtk_box_append (GTK_BOX (self), self->video);

  /* Fallback for files with an unsupported or damaged format. */
  self->info_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_valign (self->info_box, GTK_ALIGN_CENTER);
  gtk_widget_set_vexpand (self->info_box, TRUE);

  self->info_label = gtk_label_new ("");
  gtk_label_set_wrap (GTK_LABEL (self->info_label), TRUE);
  gtk_label_set_xalign (GTK_LABEL (self->info_label), 0.5);
  gtk_label_set_selectable (GTK_LABEL (self->info_label), TRUE);
  gtk_box_append (GTK_BOX (self->info_box), self->info_label);

  GtkWidget *open_ext_button = self->external_button = gtk_button_new_with_label ("Open externally");
  gtk_widget_set_halign (open_ext_button, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (open_ext_button,
                               "Open the file with the desktop's default app");
  g_signal_connect (open_ext_button, "clicked",
                    G_CALLBACK (on_open_external_clicked), self);
  gtk_box_append (GTK_BOX (self->info_box), open_ext_button);

  gtk_widget_set_visible (self->info_box, FALSE);
  gtk_box_append (GTK_BOX (self), self->info_box);

  /* The pane is hidden until a file is opened in it. */
  gtk_widget_set_size_request (GTK_WIDGET (self), -1, 110);
  gtk_widget_set_visible (GTK_WIDGET (self), FALSE);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

GtkWidget *
viewer_pane_new (void)
{
  return GTK_WIDGET (g_object_new (VIEWER_TYPE_PANE, NULL));
}

static void
begin_preview (ViewerPane *self, GFile *file, gboolean editable,
               const char *basename, PreviewFormat format, guint64 size)
{
  /* Supersede any in-flight load. */
  self->load_generation++;
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();
  g_clear_pointer (&self->etag, g_free);

  g_set_object (&self->file, file);
  gboolean is_pdf = format == PREVIEW_PDF;
  gboolean is_image = format == PREVIEW_IMAGE;
  self->editable = editable && !binary_preview (format);
  g_clear_pointer (&self->pdf_bytes, g_bytes_unref);
  g_clear_object (&self->original);
  g_clear_pointer (&self->exif, g_free);
  clear_media (self);
  gtk_widget_set_visible (self->visual_tools, FALSE);
  gtk_widget_set_visible (self->file_controls, !self->editable && !self->embedded);
  self->zoom = self->turn = 0;
  self->file_size = size;
  self->hex = format == PREVIEW_HEX;
  gboolean media = format == PREVIEW_MEDIA;
  gtk_widget_set_visible (self->canvas, is_pdf || is_image);
  gtk_widget_set_visible (self->visual_tools, is_pdf || is_image);
  gtk_widget_set_sensitive (self->visual_tools, FALSE);
  gtk_label_set_text (GTK_LABEL (self->metadata), "");
  gtk_widget_set_visible (self->metadata, is_image);
  gtk_widget_set_visible (self->pdf_controls, is_pdf || self->hex);
  gtk_widget_set_sensitive (self->next_page, FALSE);
  gtk_widget_set_sensitive (self->previous_page, FALSE);
  gtk_label_set_text (GTK_LABEL (self->page_label), "…");

  if (!self->embedded)
    gtk_label_set_text (GTK_LABEL (self->name_label), basename);
  gtk_widget_set_visible (self->save_button, self->editable);
  gtk_widget_set_sensitive (self->save_button, FALSE);
  gtk_text_view_set_editable (GTK_TEXT_VIEW (self->text_view), FALSE);
  gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (self->text_view),
                                    self->editable);

  if (self->search_active && (is_image || is_pdf || media))
    viewer_pane_close_search (self);
  clear_matches (self);
  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  gtk_text_buffer_set_text (buffer, "", 0);
  gtk_text_buffer_set_modified (buffer, FALSE);
  update_editor_title (buffer, self);

  /* Mode switch up front so an image never flashes an empty editor. */
  gtk_widget_set_visible (self->content_scroller, !is_image && !is_pdf && !media);
  gtk_widget_set_visible (self->info_box, FALSE);
  gtk_picture_set_paintable (GTK_PICTURE (self->picture), NULL);

  if (media)
    {
      gtk_widget_set_visible (self->play, TRUE);
      gtk_widget_set_visible (GTK_WIDGET (self), TRUE);
      g_signal_emit (self, viewer_pane_signals[VIEWER_OPENED], 0);
      viewer_test_note ("media");
      return;
    }
  if (!is_image && !is_pdf)
    {
      /* Clear the language from any previous file when the name has
         no matching syntax definition. */
      GtkSourceBuffer *source_buffer = GTK_SOURCE_BUFFER (buffer);
      gtk_source_buffer_set_language (source_buffer, viewer_language_for_file (basename));
      gtk_source_buffer_set_style_scheme (source_buffer, viewer_pick_style_scheme ());
    }

  LoadData *data = g_new0 (LoadData, 1);
  g_weak_ref_init (&data->pane, self);
  data->format = format;
  data->editable = self->editable;
  data->size = size;
  g_autoptr(GTask) task = g_task_new (file, self->cancellable, on_load_ready, NULL);
  g_task_set_task_data (task, data, load_data_free);

  gtk_widget_set_visible (GTK_WIDGET (self), TRUE);
  g_signal_emit (self, viewer_pane_signals[VIEWER_OPENED], 0);
  if (self->editable && !self->search_active)
    gtk_widget_grab_focus (self->text_view);
  if (self->cancellable == g_task_get_cancellable (task))
    g_task_run_in_thread (task, read_preview);
}

typedef struct
{
  GWeakRef pane;
  GCancellable *cancellable;
  guint revision;
  gboolean editable, hex, automatic;
} PreviewOpen;

static void
on_preview_info_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autofree PreviewOpen *open = user_data;
  g_autoptr(ViewerPane) self = g_weak_ref_get (&open->pane);
  g_autoptr(GCancellable) token = open->cancellable;
  g_weak_ref_clear (&open->pane);
  g_autoptr(GError) error = NULL;
  GFile *file = G_FILE (source);
  g_autoptr(GFileInfo) info = g_file_query_info_finish (file, result, &error);
  if (self == NULL || token != self->pending_open)
    return;
  g_clear_object (&self->pending_open);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (root == NULL || self->confirmation_pending ||
      (open->revision != self->edit_revision && viewer_pane_has_unsaved_changes (self)))
    return;

  GtkWindow *parent = GTK_WINDOW (root);
  if (info == NULL)
    {
      if (open->automatic)
        viewer_pane_hide (self);
      else if (self->embedded)
        preview_notice (self, error->message);
      else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        dialogs_show_message (parent, "Cannot open file", error->message);
      return;
    }

  if (g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_STANDARD_TYPE) != G_FILE_TYPE_REGULAR)
    {
      if (open->automatic)
        viewer_pane_hide (self);
      else if (self->embedded)
        preview_notice (self, "This is no longer a regular file.");
      else
        dialogs_show_message (parent, "Cannot open file",
                              "Choose a regular file to open in the viewer.");
      return;
    }

  guint64 size = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_STANDARD_SIZE);
  g_autofree char *file_name = g_file_get_basename (file);
  g_autofree char *basename = g_filename_display_name (file_name);
  PreviewFormat format = open->hex ? PREVIEW_HEX : preview_type (file, basename, open->editable);
  if (format != PREVIEW_MEDIA && format != PREVIEW_HEX &&
      size > (binary_preview (format) ? BINARY_MAX_LOAD_SIZE : MAX_LOAD_SIZE))
    {
      g_autofree char *formatted_size = g_format_size (size);
      g_autofree char *body = g_strdup_printf ("The file is too large to view (%s).", formatted_size);
      if (open->automatic)
        viewer_pane_hide (self);
      else if (self->embedded)
        preview_notice (self, body);
      else
        dialogs_show_message (parent, "File too large", body);
      return;
    }

  self->automatic = open->automatic;
  begin_preview (self, file, open->editable, basename, format, size);
}

static void
show_file (ViewerPane *self, GFile *file, gboolean editable, gboolean hex, gboolean automatic)
{
  /* Metadata failure leaves the existing view and any save alone. */
  viewer_pane_cancel_pending_open (self);
  self->pending_open = g_cancellable_new ();
  PreviewOpen *open = g_new0 (PreviewOpen, 1);
  g_weak_ref_init (&open->pane, self);
  open->cancellable = g_object_ref (self->pending_open);
  open->revision = self->edit_revision;
  open->editable = editable;
  open->automatic = self->pending_automatic = automatic;
  open->hex = hex;
  g_file_query_info_async (file, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
                           (self->embedded || automatic) ? G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS : G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT,
                           self->pending_open, on_preview_info_ready, open);
}

GtkWidget *
viewer_preview_new (GFile *file, const char *title)
{
  ViewerPane *self = VIEWER_PANE (viewer_pane_new ());
  self->embedded = TRUE;
  gtk_widget_set_size_request (GTK_WIDGET (self), -1, -1);
  gtk_label_set_text (GTK_LABEL (self->name_label), title);
  gtk_widget_set_visible (self->max_button, FALSE);
  gtk_widget_set_visible (self->close_button, FALSE);
  gtk_widget_set_visible (self->external_button, FALSE);
  gtk_widget_set_visible (self->file_controls, FALSE);
  gtk_label_set_wrap_mode (GTK_LABEL (self->info_label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_lines (GTK_LABEL (self->info_label), 4);
  gtk_label_set_ellipsize (GTK_LABEL (self->info_label), PANGO_ELLIPSIZE_END);
  dialogs_enable_overflow_tooltip (self->info_label);
  preview_notice (self, "Loading…");
  gtk_widget_set_visible (GTK_WIDGET (self), TRUE);
  gtk_widget_set_visible (self->zoom_in, FALSE);
  gtk_widget_set_visible (self->zoom_out, FALSE);
  show_file (self, file, FALSE, FALSE, FALSE);
  return GTK_WIDGET (self);
}

typedef struct
{
  ViewerPane *pane;
  GFile *file;
  gboolean editable, hex;
} ViewerOpenData;

static void
on_replace_confirmed (gboolean confirmed, gpointer user_data)
{
  g_autofree ViewerOpenData *data = user_data;
  g_autoptr(ViewerPane) self = data->pane;
  g_autoptr(GFile) file = data->file;
  self->confirmation_pending = FALSE;

  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (confirmed && root != NULL)
    show_file (self, file, data->editable, data->hex, FALSE);
}

static void
request_open (ViewerPane *self, GtkWindow *parent, GFile *file, gboolean editable, gboolean hex)
{
  g_return_if_fail (VIEWER_IS_PANE (self));
  g_return_if_fail (G_IS_FILE (file));

  if (self->confirmation_pending)
    return;

  viewer_pane_cancel_pending_open (self);
  if (!viewer_pane_has_unsaved_changes (self))
    {
      show_file (self, file, editable, hex, FALSE);
      return;
    }

  if (editable && g_file_equal (self->file, file))
    {
      g_signal_emit (self, viewer_pane_signals[VIEWER_OPENED], 0);
      gtk_widget_grab_focus (self->text_view);
      return;
    }

  self->confirmation_pending = TRUE;
  ViewerOpenData *data = g_new (ViewerOpenData, 1);
  *data = (ViewerOpenData) { g_object_ref (self), g_object_ref (file), editable, hex };
  dialogs_confirm (parent, "Discard unsaved changes?",
                   "The file has unsaved changes. Open another view anyway?",
                   TRUE, "Discard Changes", on_replace_confirmed, data);
}

void
viewer_pane_show (ViewerPane *self, GtkWindow *parent, GFile *file, gboolean editable)
{
  request_open (self, parent, file, editable, FALSE);
}

void
viewer_pane_show_hex (ViewerPane *self, GtkWindow *parent, GFile *file)
{
  request_open (self, parent, file, FALSE, TRUE);
}

gboolean
viewer_pane_follow_selection (ViewerPane *self, GtkWindow *parent G_GNUC_UNUSED, GFile *file)
{
  if (self->confirmation_pending || viewer_pane_is_editable (self) ||
      (self->pending_open && !self->pending_automatic) || self->search_active)
    return FALSE;
  show_file (self, file, FALSE, FALSE, TRUE);
  return TRUE;
}

static void
viewer_pane_hide (ViewerPane *self)
{
  g_return_if_fail (VIEWER_IS_PANE (self));

  viewer_pane_cancel_pending_open (self);
  self->load_generation++;
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->file);
  g_clear_pointer (&self->pdf_bytes, g_bytes_unref);
  g_clear_object (&self->original);
  g_clear_pointer (&self->exif, g_free);
  g_clear_pointer (&self->etag, g_free);
  gtk_widget_set_sensitive (self->save_button, FALSE);

  if (self->search_active)
    {
      self->search_active = FALSE;
      gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (self->search_bar),
                                      FALSE);
      gtk_widget_set_visible (self->search_bar, FALSE);
    }
  clear_matches (self);

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  gtk_text_buffer_set_text (buffer, "", 0);

  /* Back to text mode for the next file, and drop any bitmap. */
  clear_media (self);
  gtk_widget_set_visible (self->visual_tools, FALSE);
  gtk_widget_set_visible (self->canvas, FALSE);
  gtk_widget_set_visible (self->pdf_controls, FALSE);
  gtk_picture_set_paintable (GTK_PICTURE (self->picture), NULL);

  gtk_widget_set_visible (self->info_box, FALSE);
  gtk_widget_set_visible (self->content_scroller, TRUE);

  gtk_widget_set_visible (GTK_WIDGET (self), FALSE);
  g_signal_emit (self, viewer_pane_signals[VIEWER_CLOSED], 0);
}

gboolean
viewer_pane_is_open (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);
  return gtk_widget_get_visible (GTK_WIDGET (self));
}

gboolean
viewer_pane_is_editable (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);
  return self->file != NULL && self->editable;
}

GFile *
viewer_pane_get_file (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), NULL);
  return self->file;
}

gboolean
viewer_pane_has_focus (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);
  return subtree_has_focus (GTK_WIDGET (self));
}
