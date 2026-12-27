#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef enum
{
  TRANSFER_COMPLETED,
  TRANSFER_SKIPPED,
  TRANSFER_FAILED,
  TRANSFER_CANCELLED
} TransferResult;

/* The center belongs to the single main window. The queue owns its live
 * rows and adds/removes them in the borrowed box returned by rows(). */
GtkWidget *transfer_center_new (void);
GtkWidget *transfer_center_rows (void);
void transfer_center_remove_row (GtkWidget *row);
void transfer_center_update (guint count, gboolean paused);
void transfer_center_resize (int window_height);
void transfer_center_toggle (void);
void transfer_center_show (void);
void transfer_center_hide (void);
gboolean transfer_center_has_focus (void);

/* All strings and @destination are borrowed. Both optional callbacks are
 * GtkButton::clicked handlers. Takes ownership of @data until the record
 * is cleared, evicted from recent transfers or the window is destroyed. */
void transfer_center_record (TransferResult result, const char *title,
                             const char *detail, GFile *destination,
                             GCallback open_cb, GCallback retry_cb,
                             gpointer data, GDestroyNotify destroy);

G_END_DECLS
