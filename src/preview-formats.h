#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef enum
{
  PREVIEW_TEXT, PREVIEW_IMAGE, PREVIEW_MARKDOWN, PREVIEW_JSON,
  PREVIEW_ARCHIVE, PREVIEW_PDF, PREVIEW_CSV, PREVIEW_TSV,
  PREVIEW_XLSX, PREVIEW_ODS, PREVIEW_HEX, PREVIEW_MEDIA
} PreviewFormat;

typedef struct
{
  char *text;
  GArray *styles;
  GdkTexture *page;
  int pages;
} FormattedPreview;

/* Worker-thread formatters. @bytes is borrowed, @output starts zeroed.
 * FALSE for JSON/Markdown leaves the original source available as a fallback. */
gboolean preview_format (PreviewFormat format, GBytes *bytes, int page,
                         GCancellable *cancel, FormattedPreview *output, GError **error);
/* First page, transfer full or NULL. Run on a worker. */
GdkTexture *preview_pdf_thumbnail (GBytes *bytes);
void formatted_preview_clear (FormattedPreview *output);

/* Apply Markdown styles to an already populated buffer on the GTK thread. */
void preview_style_markdown (GtkTextBuffer *buffer, FormattedPreview *output);

G_END_DECLS
