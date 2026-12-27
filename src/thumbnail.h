#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef enum {
  THUMB_NONE, THUMB_IMAGE, THUMB_PDF, THUMB_VIDEO, THUMB_TEXT, THUMB_OFFICE
} ThumbnailKind;

/* Local files only. Pass the file's metadata, without following links.
 * The loader runs on a worker and returns a new texture or NULL. */
ThumbnailKind thumbnail_kind (GFileInfo *info);
GdkTexture *thumbnail_load (GFile *file, ThumbnailKind kind, GCancellable *cancel);

G_END_DECLS
