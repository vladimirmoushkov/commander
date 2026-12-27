#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Read-only comparison. The dialog takes its own references to both files. */
void file_compare_show (GtkWidget *parent, GFile *left, GFile *right);

G_END_DECLS
