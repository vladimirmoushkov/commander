#include "preview-formats.h"
#include "preview-table.h"

#include <archive.h>
#include <archive_entry.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <md4c.h>
#include <poppler.h>
#include <string.h>

/* Large text files remain viewable as source. Keep structured parsing,
 * indentation expansion and GTK tag application bounded independently. */
#define MAX_STRUCTURED_TEXT (512 * 1024)
#define MAX_FORMATTED_TEXT (2 * 1024 * 1024)
#define MAX_STYLES 4096
#define MAX_ENTRIES 1000
#define MAX_ARCHIVE_SCAN (128 * 1024 * 1024)
#define PDF_MAX_DIM 2400

/* Preserve the spelling of numbers, escapes and repeated keys. Serializing
 * the parser's object tree would lose information in a file preview. */
static char *
pretty_json (const char *source, gsize length)
{
  g_autoptr(JsonParser) parser = json_parser_new ();
  json_parser_set_strict (parser, TRUE);
  if (!json_parser_load_from_data (parser, source, length, NULL))
    return NULL;

  g_autoptr(GString) out = g_string_sized_new (length);
  guint depth = 0;
  char previous = 0;
  gboolean quoted = FALSE;
  for (gsize i = 0; i < length; i++)
    {
      if (out->len >= MAX_FORMATTED_TEXT)
        return NULL;
      char c = source[i];
      if (quoted)
        {
          g_string_append_c (out, c);
          if (c == '\\' && i + 1 < length)
            g_string_append_c (out, source[++i]);
          else if (c == '"')
            quoted = FALSE;
          continue;
        }
      if (g_ascii_isspace (c))
        continue;

      gboolean closing = c == ']' || c == '}';
      gboolean opened = previous == '[' || previous == '{';
      if (closing)
        {
          if (!depth)
            return NULL;
          depth--;
        }
      if (previous == ',' || opened != closing)
        {
          g_string_append_c (out, '\n');
          for (guint j = 0; j < depth; j++)
            g_string_append (out, "  ");
        }
      if ((c == '[' || c == '{') && ++depth > 128)
        return NULL;
      g_string_append_c (out, c);
      if (c == ':')
        g_string_append_c (out, ' ');
      quoted = c == '"';
      previous = c;
    }
  return g_string_free (g_steal_pointer (&out), FALSE);
}

/* No HTML interpreter or external resource loading. Formatting is a fixed
 * set of text tags indexed by Unicode character offsets, never byte offsets. */
typedef struct
{
  const char *name;
  int start, end;
} Style;

typedef struct
{
  GString *text;
  GArray *styles;
  int offset;
  int depth;
  guint lists[32];
  Style stack[64];
  guint n_open;
} Markdown;

static void
append_text (Markdown *md, const char *text, int length)
{
  g_string_append_len (md->text, text, length);
  md->offset += g_utf8_strlen (text, length);
}

static int
open_style (Markdown *md, const char *name)
{
  if (md->n_open == G_N_ELEMENTS (md->stack) || md->styles->len >= MAX_STYLES)
    return 1;
  md->stack[md->n_open++] = (Style) { name, md->offset, 0 };
  return 0;
}

static void
close_style (Markdown *md)
{
  Style span = md->stack[--md->n_open];
  span.end = md->offset;
  if (span.name && span.end > span.start)
    g_array_append_val (md->styles, span);
}

static int
enter_block (MD_BLOCKTYPE type, void *detail, void *data)
{
  Markdown *md = data;
  switch (type)
    {
    case MD_BLOCK_H:
      return open_style (md, ((MD_BLOCK_H_DETAIL *) detail)->level == 1 ? "md-title" : "md-heading");
    case MD_BLOCK_CODE:
      return open_style (md, "md-code");
    case MD_BLOCK_QUOTE:
      append_text (md, "│ ", -1);
      return open_style (md, "md-em");
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
      if (md->depth == 32)
        return 1;
      md->lists[md->depth++] = type == MD_BLOCK_OL ? ((MD_BLOCK_OL_DETAIL *) detail)->start : 0;
      break;
    case MD_BLOCK_LI:
      {
        if (md->text->len && md->text->str[md->text->len - 1] != '\n')
          append_text (md, "\n", 1);
        for (int i = 1; i < md->depth; i++)
          append_text (md, "  ", 2);
        guint *next = &md->lists[md->depth - 1];
        if (*next)
          {
            g_autofree char *number = g_strdup_printf ("%u. ", (*next)++);
            append_text (md, number, -1);
          }
        else
          append_text (md, "• ", -1);
        break;
      }
    case MD_BLOCK_HR:
      append_text (md, "────────────\n", -1);
      break;
    default:
      break;
    }
  return md->text->len >= MAX_FORMATTED_TEXT;
}

static int
leave_block (MD_BLOCKTYPE type, void *detail G_GNUC_UNUSED, void *data)
{
  Markdown *md = data;
  if (type == MD_BLOCK_UL || type == MD_BLOCK_OL)
    md->depth--;
  if (type == MD_BLOCK_H || type == MD_BLOCK_CODE || type == MD_BLOCK_QUOTE)
    close_style (md);
  if (type == MD_BLOCK_P || type == MD_BLOCK_H || type == MD_BLOCK_CODE ||
      type == MD_BLOCK_LI || type == MD_BLOCK_UL || type == MD_BLOCK_OL)
    {
      if (md->text->len && md->text->str[md->text->len - 1] != '\n')
        append_text (md, "\n", 1);
      if (md->depth == 0)
        append_text (md, "\n", 1);
    }
  return md->text->len >= MAX_FORMATTED_TEXT;
}

static int
enter_span (MD_SPANTYPE type, void *detail G_GNUC_UNUSED, void *data)
{
  switch (type)
    {
    case MD_SPAN_EM: return open_style (data, "md-em");
    case MD_SPAN_STRONG: return open_style (data, "md-bold");
    case MD_SPAN_CODE: return open_style (data, "md-code");
    case MD_SPAN_DEL: return open_style (data, "md-del");
    case MD_SPAN_A: return open_style (data, "md-link");
    default: return open_style (data, NULL);
    }
}

static int
leave_span (MD_SPANTYPE type G_GNUC_UNUSED, void *detail G_GNUC_UNUSED, void *data)
{
  close_style (data);
  return 0;
}

static int
markdown_text (MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *data)
{
  Markdown *md = data;
  if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR)
    append_text (md, "\n", 1);
  else
    append_text (md, text, size);
  return md->text->len >= MAX_FORMATTED_TEXT;
}

static gboolean
format_markdown (const char *input, gsize length, FormattedPreview *output)
{
  MD_PARSER parser = {
    .flags = MD_FLAG_NOHTML | MD_FLAG_STRIKETHROUGH,
    .enter_block = enter_block, .leave_block = leave_block,
    .enter_span = enter_span, .leave_span = leave_span,
    .text = markdown_text,
  };
  g_autoptr(GString) text = g_string_sized_new (length);
  g_autoptr(GArray) styles = g_array_new (FALSE, FALSE, sizeof (Style));
  Markdown md = { .text = text, .styles = styles };
  if (md_parse (input, length, &parser, &md) != 0)
    return FALSE;
  output->text = g_string_free (g_steal_pointer (&text), FALSE);
  output->styles = g_steal_pointer (&styles);
  return TRUE;
}

void
preview_style_markdown (GtkTextBuffer *buffer, FormattedPreview *output)
{
  GtkTextTagTable *table = gtk_text_buffer_get_tag_table (buffer);
  if (!gtk_text_tag_table_lookup (table, "md-title"))
    {
      gtk_text_buffer_create_tag (buffer, "md-title", "scale", 1.55,
                                  "weight", PANGO_WEIGHT_BOLD, NULL);
      gtk_text_buffer_create_tag (buffer, "md-heading", "scale", 1.25,
                                  "weight", PANGO_WEIGHT_BOLD, NULL);
      gtk_text_buffer_create_tag (buffer, "md-code", "family", "monospace", NULL);
      gtk_text_buffer_create_tag (buffer, "md-em", "style", PANGO_STYLE_ITALIC, NULL);
      gtk_text_buffer_create_tag (buffer, "md-bold", "weight", PANGO_WEIGHT_BOLD, NULL);
      gtk_text_buffer_create_tag (buffer, "md-del", "strikethrough", TRUE, NULL);
      gtk_text_buffer_create_tag (buffer, "md-link", "underline", PANGO_UNDERLINE_SINGLE, NULL);
    }
  for (guint i = 0; i < output->styles->len; i++)
    {
      Style *style = &g_array_index (output->styles, Style, i);
      GtkTextIter start, end;
      gtk_text_buffer_get_iter_at_offset (buffer, &start, style->start);
      gtk_text_buffer_get_iter_at_offset (buffer, &end, style->end);
      gtk_text_buffer_apply_tag_by_name (buffer, style->name, &start, &end);
    }
}

/* Only enumerate a bounded prefix. Do not extract, follow links, or enable
 * filters backed by command-line helpers. Limit decompressed bytes too. */
static char *
archive_listing (GBytes *bytes, GCancellable *cancel, GError **error)
{
  struct archive *reader = archive_read_new ();
  archive_read_support_filter_gzip (reader);
  archive_read_support_filter_bzip2 (reader);
  archive_read_support_filter_xz (reader);
  archive_read_support_filter_zstd (reader);
  archive_read_support_format_all (reader);
  archive_read_support_format_raw (reader);
  gsize length;
  const guint8 *input = g_bytes_get_data (bytes, &length);
  g_autoptr(GString) listing = g_string_new (NULL);
  guint entries = 0;
  gsize scanned = 0;
  int status = length ? archive_read_open_memory (reader, input, length) : ARCHIVE_FATAL;
  gboolean limited = FALSE;
  while (status == ARCHIVE_OK && !limited && !g_cancellable_is_cancelled (cancel))
    {
      struct archive_entry *entry;
      status = archive_read_next_header (reader, &entry);
      if (status != ARCHIVE_OK)
        break;
      gboolean raw = archive_format (reader) == ARCHIVE_FORMAT_RAW;
      if (raw && archive_filter_code (reader, 0) != ARCHIVE_FILTER_GZIP)
        {
          status = ARCHIVE_FAILED;
          break;
        }
      const char *path = archive_entry_pathname_utf8 (entry);
      if (!path)
        path = archive_entry_pathname (entry);
      g_autofree char *name = g_utf8_make_valid (path ? path : "Unnamed entry", -1);
      g_strdelimit (name, "\r\n\t", ' ');
      g_autofree char *size = archive_entry_filetype (entry) == AE_IFDIR
                           ? g_strdup ("Folder")
                           : archive_entry_size_is_set (entry) && archive_entry_size (entry) >= 0
                           ? g_format_size (archive_entry_size (entry)) : g_strdup ("—");
      g_string_append_printf (listing, "%12s    %s\n", size, name);
      entries++;
      if (raw)
        {
          status = ARCHIVE_EOF;
          break;
        }
      limited = entries >= MAX_ENTRIES || listing->len >= MAX_FORMATTED_TEXT;
      while (!limited && !g_cancellable_is_cancelled (cancel))
        {
          const void *block;
          size_t block_size;
          la_int64_t offset;
          int result = archive_read_data_block (reader, &block, &block_size, &offset);
          if (result == ARCHIVE_EOF)
            break;
          if (result != ARCHIVE_OK)
            {
              status = result;
              break;
            }
          scanned += block_size;
          limited = scanned >= MAX_ARCHIVE_SCAN;
        }
    }
  if (limited)
    g_string_append (listing, "\nPreview limit reached. Browse the archive to see more.");
  else if (status != ARCHIVE_EOF)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           "Cannot list this archive. It may be damaged or encrypted.");
      archive_read_free (reader);
      return NULL;
    }
  archive_read_free (reader);
  if (!entries)
    g_string_append (listing, "Empty archive");
  return g_string_free (g_steal_pointer (&listing), FALSE);
}

static gboolean
render_pdf (GBytes *bytes, int index, int limit, FormattedPreview *output, GError **error)
{
  g_autoptr(PopplerDocument) document = poppler_document_new_from_bytes (bytes, NULL, error);
  if (!document)
    return FALSE;
  output->pages = poppler_document_get_n_pages (document);
  g_autoptr(PopplerPage) page = index >= 0 && index < output->pages
                               ? poppler_document_get_page (document, index) : NULL;
  double width = 0, height = 0;
  if (page)
    poppler_page_get_size (page, &width, &height);
  if (!isfinite (width) || !isfinite (height) || width < 1 || height < 1)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           "This PDF page has no viewable area.");
      return FALSE;
    }

  double scale = MIN (2.0, limit / MAX (width, height));
  int w = CLAMP ((int) (width * scale), 1, limit);
  int h = CLAMP ((int) (height * scale), 1, limit);
  cairo_surface_t *surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w, h);
  cairo_t *cr = cairo_create (surface);
  cairo_set_source_rgb (cr, 1, 1, 1);
  cairo_paint (cr);
  cairo_scale (cr, scale, scale);
  poppler_page_render (page, cr);
  cairo_status_t status = cairo_status (cr);
  cairo_destroy (cr);
  if (status != CAIRO_STATUS_SUCCESS)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, cairo_status_to_string (status));
      cairo_surface_destroy (surface);
      return FALSE;
    }
  cairo_surface_flush (surface);
  int stride = cairo_image_surface_get_stride (surface);
  g_autoptr(GBytes) pixels = g_bytes_new_with_free_func (
    cairo_image_surface_get_data (surface), stride * h, (GDestroyNotify) cairo_surface_destroy, surface);
  output->page = gdk_memory_texture_new (w, h, GDK_MEMORY_DEFAULT, pixels, stride);
  return TRUE;
}

GdkTexture *
preview_pdf_thumbnail (GBytes *bytes)
{
  FormattedPreview preview = { 0 };
  return render_pdf (bytes, 0, 144, &preview, NULL) ? preview.page : NULL;
}

gboolean
preview_format (PreviewFormat format, GBytes *bytes, int page, GCancellable *cancel,
                FormattedPreview *output, GError **error)
{
  if (g_cancellable_set_error_if_cancelled (cancel, error))
    return FALSE;
  if (format == PREVIEW_PDF)
    return render_pdf (bytes, page, PDF_MAX_DIM, output, error);
  if (format == PREVIEW_CSV || format == PREVIEW_TSV || format == PREVIEW_ODS || format == PREVIEW_XLSX)
    {
      output->text = preview_table (format, bytes, cancel, error);
      return output->text != NULL;
    }
  if (format == PREVIEW_ARCHIVE)
    {
      output->text = archive_listing (bytes, cancel, error);
      return output->text != NULL;
    }
  gsize length;
  const char *text = g_bytes_get_data (bytes, &length);
  if (length == 0 || length > MAX_STRUCTURED_TEXT || !g_utf8_validate (text, length, NULL))
    return FALSE;
  if (format == PREVIEW_MARKDOWN)
    return format_markdown (text, length, output);
  if (format == PREVIEW_JSON)
    output->text = pretty_json (text, length);
  return output->text != NULL;
}

void
formatted_preview_clear (FormattedPreview *output)
{
  g_clear_pointer (&output->text, g_free);
  g_clear_pointer (&output->styles, g_array_unref);
  g_clear_object (&output->page);
}
