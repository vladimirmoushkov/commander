#pragma once

#include "panel.h"

G_BEGIN_DECLS

/* Local file URI -> color and optional label. Caller owns the table. */
GHashTable *file_tags_read (void);
void file_tags_show (FilePanel *panel);

/* Bind the shared tag, Git and result context caption to a recycled cell. */
void file_tags_setup_caption (GtkListItem *item, GtkWidget *label);

G_END_DECLS
