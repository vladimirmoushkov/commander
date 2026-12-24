#include "viewer.h"
#include "dialogs.h"

#include <adwaita.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtksourceview/gtksource.h>
#include <stdarg.h>
#include <string.h>

/* Files larger than this are refused instead of being loaded. */
#define MAX_LOAD_SIZE (10 * 1024 * 1024)

/* Images get a more generous file cap than text: the decode is
 * downscaled to IMAGE_MAX_DIM anyway, so the bitmap stays bounded in
 * memory while the big photos a phone produces (often > 10 MB) still
 * open. */
#define IMAGE_MAX_LOAD_SIZE (64 * 1024 * 1024)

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
  gboolean editable;
  GtkWidget *name_label;
  GtkWidget *save_button;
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
  gboolean search_active;

  GCancellable *cancellable;
  guint load_generation; /* stale-load guard, see on_load_ready() */
};

typedef struct
{
  gint offset;
  gint length;
} SearchMatch;

G_DEFINE_FINAL_TYPE (ViewerPane, viewer_pane, GTK_TYPE_BOX)

enum
{
  VIEWER_MAXIMIZE_REQUESTED,
  VIEWER_N_SIGNALS
};

static guint viewer_pane_signals[VIEWER_N_SIGNALS];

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
      out->width = ((gint32) data[16] << 24) | ((gint32) data[17] << 16) |
                   ((gint32) data[18] << 8) | data[19];
      out->height = ((gint32) data[20] << 24) | ((gint32) data[21] << 16) |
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
          if (seg_len < 2 || pos + 2 + seg_len > len)
            break;

          /* SOF0..SOF15 except DHT (0xC4), JPG (0xC8) and DAC (0xCC):
           * precision, then height, then width, big-endian u16. */
          if (marker >= 0xC0 && marker <= 0xCF &&
              marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
            {
              if (pos + 7 > len)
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
              payload[0] == 0x9d && payload[1] == 0x01 &&
              payload[2] == 0x2a)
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
              out->width = 1 + (payload[1] | (payload[2] << 8) |
                                ((payload[3] & 0x3F) << 16));
              out->height = 1 + (((payload[3] >> 6) | (payload[4] << 2) |
                                  ((payload[5] << 10) & 0x3C00)) & 0x3FFF);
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
    ? (const char *const []) { "solarized-dark", "oblivion", "kate", NULL }
    : (const char *const []) { "classic", "tango", "solarized-light", NULL };

  for (int i = 0; preferred[i] != NULL; i++)
    {
      GtkSourceStyleScheme *scheme =
        gtk_source_style_scheme_manager_get_scheme (sm, preferred[i]);
      if (scheme != NULL)
        return scheme;
    }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Loading                                                             */
/* ------------------------------------------------------------------ */

typedef struct
{
  ViewerPane *pane;
  guint generation;
} LoadData;

static void
on_load_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  LoadData *data = (LoadData *) user_data;
  ViewerPane *self = data->pane;

  g_autoptr(GError) error = NULL;
  char *contents = NULL;
  gsize length = 0;

  gboolean ok = g_file_load_contents_finish (G_FILE (source), result,
                                             &contents, &length, NULL, &error);

  /* A newer show/hide superseded this load: drop the result quietly. */
  if (data->generation != self->load_generation)
    {
      if (ok)
        g_free (contents);
      g_free (data);
      return;
    }

  if (!ok)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        dialogs_show_message (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                              "Cannot open file", error->message);
      g_free (data);
      return;
    }

  g_autofree char *owned_contents = contents;

  /* Refuse binary files instead of showing garbage. */
  gsize check_len = length < 8192 ? length : 8192;
  if (length > 0 && memchr (owned_contents, '\0', check_len) != NULL)
    {
      viewer_test_note ("binary");
      dialogs_show_message (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                            "Binary file",
                            "This file appears to be binary and cannot "
                            "be displayed as text.");
      viewer_pane_hide (self);
      g_free (data);
      return;
    }

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  gtk_text_buffer_set_text (buffer, owned_contents, (gint) length);
  /* Loading is not a user edit: start out "clean". */
  gtk_text_buffer_set_modified (buffer, FALSE);

  viewer_test_note ("text");

  /* TEST-VIEWER: lang=<id> proves the highlighting engine actually
   * attached a language (the suite greps for this); plain files emit
   * no line. */
  GtkSourceLanguage *lang =
    gtk_source_buffer_get_language (GTK_SOURCE_BUFFER (buffer));
  if (lang != NULL)
    viewer_test_note ("lang=%s", gtk_source_language_get_id (lang));

  g_free (data);
}

/* ------------------------------------------------------------------ */
/* Image loading                                                       */
/* ------------------------------------------------------------------ */

typedef struct
{
  ViewerPane *pane;
  guint generation;
  guint64 file_size;
  ImageDimensions dims;   /* 0x0 when the header was unreadable */
} ImageLoadData;

/* A file with an image extension that will not decode (truncated, or
 * the extension lies): show what is known about it instead of a modal
 * dead end, with a way out to the desktop's opener. */
static void
show_image_info_fallback (ViewerPane *self, guint64 size,
                          const ImageDimensions *dims, const char *reason)
{
  g_autofree char *basename =
    g_path_get_basename (g_file_peek_path (self->file));
  g_autofree char *mime = g_content_type_guess (basename, NULL, 0, NULL);

  GString *text = g_string_new (NULL);
  g_string_append_printf (text, "%s\n", basename);
  g_string_append_printf (text, "Type: %s\n", mime != NULL ? mime : "unknown");
  g_string_append_printf (text, "Size: %s\n", g_format_size (size));
  if (dims->width > 0 && dims->height > 0)
    g_string_append_printf (text, "Dimensions: %dx%d\n",
                            dims->width, dims->height);
  g_string_append_printf (text,
                          "\nCould not display as image: %s", reason);
  gtk_label_set_text (GTK_LABEL (self->info_label), text->str);

  gtk_widget_set_visible (self->content_scroller, FALSE);
  gtk_widget_set_visible (self->picture, FALSE);
  gtk_widget_set_visible (self->info_box, TRUE);

  viewer_test_note ("image-failed");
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
  int tries;
} GeometryNote;

static gboolean
viewer_picture_geometry_note (gpointer user_data)
{
  GeometryNote *note = (GeometryNote *) user_data;
  ViewerPane *self = note->pane;

  if (!gtk_widget_get_visible (GTK_WIDGET (self)))
    {
      g_object_unref (self);
      g_free (note);
      return G_SOURCE_REMOVE;
    }

  graphene_rect_t bounds = { { 0, 0 }, { 0, 0 } };
  gboolean laid_out =
    gtk_widget_compute_bounds (self->picture, NULL, &bounds);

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
                    gtk_widget_get_width (GTK_WIDGET (
                      gtk_widget_get_root (GTK_WIDGET (self)))),
                    gtk_widget_get_height (GTK_WIDGET (
                      gtk_widget_get_root (GTK_WIDGET (self)))));

  g_object_unref (self);
  g_free (note);
  return G_SOURCE_REMOVE;
}

static void
on_image_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ImageLoadData *data = (ImageLoadData *) user_data;
  ViewerPane *self = data->pane;

  (void) source;
  g_autoptr(GError) error = NULL;
  /* at_scale_async shares the plain stream finish (no scale params). */
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_stream_finish (result, &error);

  /* A newer show/hide superseded this load: drop the result quietly. */
  if (data->generation != self->load_generation)
    {
      if (pixbuf != NULL)
        g_object_unref (pixbuf);
      g_object_unref (self);
      g_free (data);
      return;
    }

  if (pixbuf == NULL)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        show_image_info_fallback (self, data->file_size, &data->dims,
                                  error->message);
      g_object_unref (self);
      g_free (data);
      return;
    }

  /* This gdk-pixbuf build does not make GdkPixbuf a GdkPaintable, so
   * set_paintable() would be a type lie; the deprecated pixbuf setter
   * is the only valid route (it converts to a texture internally). */
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  gtk_picture_set_pixbuf (GTK_PICTURE (self->picture), pixbuf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  g_object_unref (pixbuf);

  gtk_widget_set_visible (self->content_scroller, FALSE);
  gtk_widget_set_visible (self->info_box, FALSE);
  gtk_widget_set_visible (self->picture, TRUE);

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
  GeometryNote *note = g_new0 (GeometryNote, 1);
  note->pane = self;
  g_object_ref (self);
  g_timeout_add (300, viewer_picture_geometry_note, note);

  g_object_unref (self);
  g_free (data);
}

static void
show_image_async (ViewerPane *self, GFile *file, guint64 size)
{
  /* Header slice first, synchronously: 64 KiB is nothing locally, and
   * the true dimensions decide the decode target — GdkPixbuf's at_scale
   * happily UPSCALEs a small image to whatever box it is given, which
   * would blow the memory bound for tiny icons. */
  ImageDimensions dims = { 0, 0 };
  g_autoptr(GInputStream) hdr_stream =
    G_INPUT_STREAM (g_file_read (file, self->cancellable, NULL));
  if (hdr_stream != NULL)
    {
      g_autoptr(GBytes) slice =
        g_input_stream_read_bytes (hdr_stream, IMAGE_HEADER_SLICE,
                                   self->cancellable, NULL);
      if (slice != NULL)
        image_header_dimensions (g_bytes_get_data (slice, NULL),
                                 g_bytes_get_size (slice), &dims);
    }

  /* Exact dims when known (at_scale then does not resample); the cap
   * otherwise, and always clamped so huge images get downscaled. */
  gint target_w = dims.width > 0 ? dims.width : IMAGE_MAX_DIM;
  gint target_h = dims.height > 0 ? dims.height : IMAGE_MAX_DIM;
  if (target_w > IMAGE_MAX_DIM)
    target_w = IMAGE_MAX_DIM;
  if (target_h > IMAGE_MAX_DIM)
    target_h = IMAGE_MAX_DIM;

  g_autoptr(GInputStream) stream =
    G_INPUT_STREAM (g_file_read (file, self->cancellable, NULL));
  if (stream == NULL)
    {
      show_image_info_fallback (self, size, &dims, "Cannot read the file.");
      return;
    }

  ImageLoadData *data = g_new0 (ImageLoadData, 1);
  data->pane = self;
  data->generation = self->load_generation;
  data->file_size = size;
  data->dims = dims;
  g_object_ref (self);
  gdk_pixbuf_new_from_stream_at_scale_async (stream, target_w, target_h,
                                             TRUE, self->cancellable,
                                             on_image_ready, data);
}

/* ------------------------------------------------------------------ */
/* Saving (editor mode)                                                */
/* ------------------------------------------------------------------ */

static void
on_save_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ViewerPane *self = (ViewerPane *) user_data;

  g_autoptr(GError) error = NULL;
  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        dialogs_show_message (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                              "Save failed", error->message);
    }
  else
    {
      GtkTextBuffer *buffer =
        gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
      gtk_text_buffer_set_modified (buffer, FALSE);
    }

  gtk_widget_set_sensitive (self->save_button, TRUE);
}

static void
on_save_clicked (GtkButton *button, ViewerPane *self)
{
  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds (buffer, &start, &end);

  g_autofree char *text =
    gtk_text_buffer_get_text (buffer, &start, &end, FALSE);

  if (self->cancellable == NULL)
    return;

  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  g_file_replace_contents_async (self->file, text, strlen (text),
                                 NULL, FALSE, G_FILE_CREATE_NONE,
                                 self->cancellable, on_save_ready, self);
}

static void
on_close_clicked (GtkButton *button, ViewerPane *self)
{
  (void) button;
  viewer_pane_hide (self);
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
clear_matches (ViewerPane *self)
{
  if (self->matches != NULL)
    g_array_set_size (self->matches, 0);
  self->match_index = 0;
  if (self->match_tag != NULL && self->matches_applied)
    {
      self->matches_applied = FALSE;
      GtkTextBuffer *buffer =
        gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
      GtkTextIter start, end;
      gtk_text_buffer_get_bounds (buffer, &start, &end);
      gtk_text_buffer_remove_tag (buffer, self->match_tag, &start, &end);
    }
  gtk_label_set_text (GTK_LABEL (self->search_count), "");
}

static void
goto_match (ViewerPane *self, gint delta)
{
  guint n = self->matches != NULL ? self->matches->len : 0;
  if (n == 0)
    return;

  self->match_index = (self->match_index + delta + (guint) n) % n;

  SearchMatch *m = &g_array_index (self->matches, SearchMatch,
                                   self->match_index);
  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  GtkTextIter s, e;
  gtk_text_buffer_get_iter_at_offset (buffer, &s, m->offset);
  gtk_text_buffer_get_iter_at_offset (buffer, &e, m->offset + m->length);
  gtk_text_buffer_select_range (buffer, &s, &e);

  gtk_text_view_scroll_to_mark (GTK_TEXT_VIEW (self->text_view),
                                gtk_text_buffer_get_insert (buffer),
                                0.0, TRUE, 0.0, 0.5);

  g_autofree char *label =
    g_strdup_printf ("%u/%u", self->match_index + 1, n);
  gtk_label_set_text (GTK_LABEL (self->search_count), label);
}

static void
on_search_changed (GtkEditable *entry, gpointer user_data)
{
  ViewerPane *self = (ViewerPane *) user_data;
  const char *text = gtk_editable_get_text (entry);

  clear_matches (self);

  if (text == NULL || *text == '\0')
    return;

  /* One pass over the whole buffer, then map offsets back to iters.
     Case-insensitive on ASCII; fine for the text files this opens. */
  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  g_autofree char *all = gtk_text_buffer_get_text (buffer, &start, &end,
                                                   FALSE);
  gsize len = strlen (all);

  if (len > 0)
    {
      const char *hay = all;
      const char *found;
      while ((found = strcasestr (hay, text)) != NULL)
        {
          SearchMatch m = {
            .offset = (gint) (found - all),
            .length = (gint) strlen (text),
          };
          if (self->matches == NULL)
            self->matches = g_array_new (FALSE, FALSE, sizeof (SearchMatch));
          g_array_append_val (self->matches, m);

          GtkTextIter s, e;
          gtk_text_buffer_get_iter_at_offset (buffer, &s, m.offset);
          gtk_text_buffer_get_iter_at_offset (buffer, &e,
                                              m.offset + m.length);
          gtk_text_buffer_apply_tag (buffer, self->match_tag, &s, &e);
          self->matches_applied = TRUE;

          hay = found + m.length;
          if (hay >= all + len)
            break;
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

static gboolean
on_search_key (GtkEventControllerKey *controller, guint keyval,
               guint keycode, GdkModifierType state, gpointer user_data)
{
  (void) controller;
  (void) keycode;
  ViewerPane *self = (ViewerPane *) user_data;

  if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
    {
      goto_match (self, (state & GDK_SHIFT_MASK) != 0 ? -1 : 1);
      return TRUE;
    }

  return FALSE;
}

void
viewer_pane_open_search (ViewerPane *self)
{
  g_return_if_fail (VIEWER_IS_PANE (self));

  self->search_active = TRUE;
  gtk_widget_set_visible (self->search_bar, TRUE);
  gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (self->search_bar), TRUE);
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
/* Confirmed close (Ctrl+W / Super+W)                                  */
/* ------------------------------------------------------------------ */

typedef struct
{
  ViewerPane *pane;
  GFunc on_closed;
  gpointer on_closed_data;
} ViewerCloseData;

static void
on_request_close_done (gboolean confirmed, gpointer user_data)
{
  ViewerCloseData *data = (ViewerCloseData *) user_data;

  if (confirmed)
    viewer_pane_hide (data->pane);

  if (data->on_closed != NULL)
    data->on_closed (NULL, data->on_closed_data);

  g_free (data);
}

void
viewer_pane_request_close (ViewerPane *self, GtkWindow *parent,
                           GFunc on_closed, gpointer on_closed_data)
{
  g_return_if_fail (VIEWER_IS_PANE (self));

  if (self->search_active)
    {
      viewer_pane_close_search (self);
      return;
    }

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));

  if (self->editable && gtk_text_buffer_get_modified (buffer))
    {
      ViewerCloseData *data = g_new0 (ViewerCloseData, 1);
      data->pane = self;
      data->on_closed = on_closed;
      data->on_closed_data = on_closed_data;
      dialogs_confirm (parent, "Discard unsaved changes?",
                       "The file has unsaved changes. Close anyway?",
                       TRUE, "Close", on_request_close_done, data);
      return;
    }

  if (!self->editable)
    {
      ViewerCloseData *data = g_new0 (ViewerCloseData, 1);
      data->pane = self;
      data->on_closed = on_closed;
      data->on_closed_data = on_closed_data;
      dialogs_confirm (parent, "Close viewer?", "",
                       FALSE, "Close", on_request_close_done, data);
      return;
    }

  viewer_pane_hide (self);

  if (on_closed != NULL)
    on_closed (NULL, on_closed_data);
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

  g_clear_object (&self->file);
  g_clear_object (&self->cancellable);

  G_OBJECT_CLASS (viewer_pane_parent_class)->dispose (object);
}

static void
viewer_pane_class_init (ViewerPaneClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = viewer_pane_dispose;

  viewer_pane_signals[VIEWER_MAXIMIZE_REQUESTED] =
    g_signal_new ("maximize-requested", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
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
  gtk_widget_set_tooltip_text (self->save_button, "Save the file");
  gtk_widget_set_visible (self->save_button, FALSE);
  g_signal_connect (self->save_button, "clicked",
                    G_CALLBACK (on_save_clicked), self);

  GtkWidget *max_button = gtk_button_new_from_icon_name (
    "view-fullscreen-symbolic");
  gtk_widget_set_tooltip_text (max_button, "Maximize the bottom area");
  gtk_widget_set_valign (max_button, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (max_button, "flat");
  g_signal_connect (max_button, "clicked",
                    G_CALLBACK (on_maximize_clicked), self);

  GtkWidget *close_button = gtk_button_new_from_icon_name ("window-close-symbolic");
  gtk_widget_set_tooltip_text (close_button, "Close the pane (Esc)");
  g_signal_connect (close_button, "clicked",
                    G_CALLBACK (on_close_clicked), self);

  gtk_box_append (GTK_BOX (header), self->name_label);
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
                                "background", "#8f5d00",
                                "background-set", TRUE, NULL);

  self->content_scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->content_scroller),
                                  GTK_POLICY_AUTOMATIC,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (self->content_scroller, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->content_scroller),
                                 self->text_view);
  gtk_box_append (GTK_BOX (self), self->content_scroller);

  /* Image mode: SCALE_DOWN fits the pane only when needed — a small
   * image stays at natural size (1:1, centered), a large one is
   * downscaled with the aspect ratio kept (keep-aspect default TRUE);
   * can-shrink lets the widget shrink in panes smaller than the image.
   * Load-side downscaling (IMAGE_MAX_DIM) bounds decode memory. */
  self->picture = gtk_picture_new ();
  gtk_picture_set_content_fit (GTK_PICTURE (self->picture),
                               GTK_CONTENT_FIT_SCALE_DOWN);
  gtk_picture_set_can_shrink (GTK_PICTURE (self->picture), TRUE);
  gtk_widget_set_hexpand (self->picture, TRUE);
  gtk_widget_set_vexpand (self->picture, TRUE);
  gtk_widget_set_visible (self->picture, FALSE);
  gtk_box_append (GTK_BOX (self), self->picture);

  /* Fallback for files with an image extension that will not decode. */
  self->info_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_valign (self->info_box, GTK_ALIGN_CENTER);
  gtk_widget_set_vexpand (self->info_box, TRUE);

  self->info_label = gtk_label_new ("");
  gtk_label_set_wrap (GTK_LABEL (self->info_label), TRUE);
  gtk_label_set_xalign (GTK_LABEL (self->info_label), 0.5);
  gtk_label_set_selectable (GTK_LABEL (self->info_label), TRUE);
  gtk_box_append (GTK_BOX (self->info_box), self->info_label);

  GtkWidget *open_ext_button = gtk_button_new_with_label ("Open externally");
  gtk_widget_set_halign (open_ext_button, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (open_ext_button,
                               "Open the file with the desktop's default app");
  g_signal_connect (open_ext_button, "clicked",
                    G_CALLBACK (on_open_external_clicked), self);
  gtk_box_append (GTK_BOX (self->info_box), open_ext_button);

  gtk_widget_set_visible (self->info_box, FALSE);
  gtk_box_append (GTK_BOX (self), self->info_box);

  /* The pane is hidden until a file is opened in it. */
  gtk_widget_set_size_request (GTK_WIDGET (self), -1, 220);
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

void
viewer_pane_show (ViewerPane *self, GtkWindow *parent,
                  GFile *file, gboolean editable)
{
  g_return_if_fail (VIEWER_IS_PANE (self));
  g_return_if_fail (G_IS_FILE (file));

  /* Quick size check before committing to the pane. */
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info =
    g_file_query_info (file, G_FILE_ATTRIBUTE_STANDARD_SIZE,
                       G_FILE_QUERY_INFO_NONE, NULL, &error);
  if (info == NULL)
    {
      dialogs_show_message (parent, "Cannot open file", error->message);
      return;
    }

  guint64 size = g_file_info_get_size (info);

  g_autofree char *basename =
    g_path_get_basename (g_file_peek_path (file));
  gboolean is_image = file_looks_like_image (basename);

  guint64 size_limit = is_image ? IMAGE_MAX_LOAD_SIZE : MAX_LOAD_SIZE;
  if (size > size_limit)
    {
      g_autofree char *body =
        g_strdup_printf ("The file is too large to view (%s).",
                         g_format_size (size));
      dialogs_show_message (parent, "File too large", body);
      return;
    }

  /* Supersede any in-flight load. */
  self->load_generation++;
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();

  g_set_object (&self->file, file);
  /* Images are never editable — even via F4 there is nothing sane to
   * write back into a decoded bitmap. */
  self->editable = is_image ? FALSE : editable;

  g_autofree char *title =
    g_strdup_printf ("%s%s", basename, self->editable ? " — editing" : "");
  gtk_label_set_text (GTK_LABEL (self->name_label), title);
  gtk_widget_set_visible (self->save_button, self->editable);
  gtk_text_view_set_editable (GTK_TEXT_VIEW (self->text_view), self->editable);
  gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (self->text_view),
                                    self->editable);

  GtkTextBuffer *buffer =
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (self->text_view));
  gtk_text_buffer_set_text (buffer, "", 0);

  /* Mode switch up front so an image never flashes an empty editor. */
  gtk_widget_set_visible (self->content_scroller, !is_image);
  gtk_widget_set_visible (self->picture, is_image);
  gtk_widget_set_visible (self->info_box, FALSE);
  if (is_image)
    gtk_picture_set_paintable (GTK_PICTURE (self->picture), NULL);

  gtk_widget_set_visible (GTK_WIDGET (self), TRUE);

  if (is_image)
    {
      show_image_async (self, file, size);
      return;
    }

  /* Syntax highlighting: the language comes from the file name. A
   * NULL result (unknown extension, or no language data installed)
   * clears any language left over from a previously shown file, so
   * plain text stays the fallback for both cases. */
  GtkSourceBuffer *source_buffer = GTK_SOURCE_BUFFER (buffer);
  gtk_source_buffer_set_language (source_buffer,
                                  viewer_language_for_file (basename));
  gtk_source_buffer_set_style_scheme (source_buffer,
                                      viewer_pick_style_scheme ());

  LoadData *data = g_new0 (LoadData, 1);
  data->pane = self;
  data->generation = self->load_generation;
  g_object_ref (self);
  g_file_load_contents_async (file, self->cancellable, on_load_ready, data);
}

void
viewer_pane_hide (ViewerPane *self)
{
  g_return_if_fail (VIEWER_IS_PANE (self));

  self->load_generation++;
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->file);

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
  gtk_picture_set_paintable (GTK_PICTURE (self->picture), NULL);
  gtk_widget_set_visible (self->picture, FALSE);
  gtk_widget_set_visible (self->info_box, FALSE);
  gtk_widget_set_visible (self->content_scroller, TRUE);

  gtk_widget_set_visible (GTK_WIDGET (self), FALSE);
}

gboolean
viewer_pane_is_open (ViewerPane *self)
{
  g_return_val_if_fail (VIEWER_IS_PANE (self), FALSE);
  return gtk_widget_get_visible (GTK_WIDGET (self));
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