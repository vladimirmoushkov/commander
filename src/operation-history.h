#pragma once

#include <gtk/gtk.h>

typedef struct _HistoryEntry HistoryEntry;

/* Record completed changes in a private batch on a worker thread. */
void history_record_transfer (HistoryEntry **batch, GFile *source,
                              GFile *destination, gboolean move, gboolean replaced);
void history_record_rename (HistoryEntry **batch, GFile *source, GFile *destination);
void history_record_folder (HistoryEntry **batch, GFile *folder);
void history_record_trash (HistoryEntry **batch, GFile *original, const char *id);

/* Main thread. Consumes the batch, including partial successes. */
void history_finish (GtkWindow *window, HistoryEntry *batch, const char *action,
                     GFile *location, const char *outcome);
void history_show (GtkWindow *window);
void history_undo (GtkWindow *window);
gboolean history_busy (void);
const char *history_undo_label (GtkWindow *window);
