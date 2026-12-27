#pragma once

#include "panel.h"

G_BEGIN_DECLS

GtkWidget *places_new (FilePanel *a, FilePanel *b);
void places_set_active (GtkWidget *places, FilePanel *active);
void places_open_network (FilePanel *panel, DirEntry *entry);
void places_restore (FilePanel *panel);
gboolean places_busy (void);

G_END_DECLS
