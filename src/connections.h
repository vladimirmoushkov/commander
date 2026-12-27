#pragma once

#include <adwaita.h>
#include "panel.h"

G_BEGIN_DECLS

void connections_show (FilePanel *panel);

/* Returns an allocated, credential-free GIO URI or NULL. */
char *connections_parse_address (const char *address, const char *scheme);

typedef void (*SyncProfileSelected) (AdwDialog *parent, GFile *a, GFile *b,
                                     guint mode, gboolean checksum);
void connections_show_profiles (AdwDialog *parent, GFile *a, GFile *b, guint mode,
                                gboolean checksum, SyncProfileSelected selected);

G_END_DECLS
