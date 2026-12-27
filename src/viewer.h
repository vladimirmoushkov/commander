#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define VIEWER_TYPE_PANE (viewer_pane_get_type ())

G_DECLARE_FINAL_TYPE (ViewerPane, viewer_pane, VIEWER, PANE, GtkBox)

/* Inline text pane shown below the panels (no separate windows).
 * Created hidden; viewer_pane_show() reveals it. */
GtkWidget *viewer_pane_new (void);

/* Starts a read-only preview for use inside another dialog. Append the
 * returned widget before returning to the main loop. */
GtkWidget *viewer_preview_new (GFile *file, const char *title);

/* Shows @file in the pane (read-only when editable == FALSE, with a
 * Save button otherwise). Markdown and JSON are formatted in read-only
 * mode. Images, PDF pages and archive listings are always read-only.
 * Previous/next file buttons emit "step-file" with -1 or +1. */
void viewer_pane_show (ViewerPane *self, GtkWindow *parent,
                       GFile *file, gboolean editable);

/* Explicit read-only hex and quiet selection-following entry points. */
void viewer_pane_show_hex (ViewerPane *self, GtkWindow *parent, GFile *file);
gboolean viewer_pane_follow_selection (ViewerPane *self, GtkWindow *parent, GFile *file);
gboolean viewer_file_is_image (GFile *file);

gboolean viewer_pane_is_open (ViewerPane *self);
gboolean viewer_pane_is_editable (ViewerPane *self);
gboolean viewer_pane_has_unsaved_changes (ViewerPane *self);
/* Cancels validation of a pending open request without closing the pane. */
gboolean viewer_pane_cancel_pending_open (ViewerPane *self);

/* The file the pane currently shows (borrowed; NULL once hidden).
 * The double-click toggle compares it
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

/* Requests close. A dirty editor always requires confirmation; the
 * caller can also request confirmation for a read-only view. */
void viewer_pane_request_close (ViewerPane *self, GtkWindow *parent,
                                gboolean confirm_read_only);


G_END_DECLS
