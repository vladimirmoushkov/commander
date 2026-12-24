#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define VIEWER_TYPE_PANE (viewer_pane_get_type ())

G_DECLARE_FINAL_TYPE (ViewerPane, viewer_pane, VIEWER, PANE, GtkBox)

/* Inline text pane shown below the panels (no separate windows).
 * Created hidden; viewer_pane_show() reveals it. */
GtkWidget *viewer_pane_new (void);

/* Shows @file in the pane (read-only when editable == FALSE, with a
 * Save button otherwise). Image files (png/jpg/jpeg/gif/bmp/webp, any
 * case) are decoded and shown fitted to the pane instead; images are
 * never editable. Errors are reported in @parent. */
void viewer_pane_show (ViewerPane *self, GtkWindow *parent,
                       GFile *file, gboolean editable);

void viewer_pane_hide (ViewerPane *self);
gboolean viewer_pane_is_open (ViewerPane *self);

/* The file the pane currently shows (borrowed; NULL once hidden —
 * viewer_pane_hide() drops it). The double-click toggle compares it
 * against the clicked entry to decide open vs. close. */
GFile *viewer_pane_get_file (ViewerPane *self);

/* TRUE when keyboard focus is inside the pane (used to let Tab reach
 * the text view while editing). */
gboolean viewer_pane_has_focus (ViewerPane *self);

/* Ctrl+F find: opens the search bar, closes it, and reports whether
 * it is currently open. */
void viewer_pane_open_search (ViewerPane *self);
void viewer_pane_close_search (ViewerPane *self);
gboolean viewer_pane_search_active (ViewerPane *self);

/* Closes the pane, asking for confirmation first when the user would
 * lose data (unsaved edits) or is closing a read-only view. @on_closed
 * (when given) runs after the pane has actually hidden. */
void viewer_pane_request_close (ViewerPane *self, GtkWindow *parent,
                                GFunc on_closed, gpointer on_closed_data);


G_END_DECLS