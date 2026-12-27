#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Call after GTK startup, before creating the first panel. */
void appearance_init (void);

/* New preferences group with controls for both file panels. */
GtkWidget *appearance_settings (void);

G_END_DECLS
