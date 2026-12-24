#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DIR_TYPE_MODEL (directory_model_get_type ())

G_DECLARE_FINAL_TYPE (DirectoryModel, directory_model, DIR, MODEL, GObject)

typedef struct _FilePanel FilePanel;

/* Sort fields understood by the entry sorter. */
typedef enum {
  DIR_SORT_NAME,
  DIR_SORT_SIZE,
  DIR_SORT_MTIME,
  DIR_SORT_MODE
} DirectorySortField;

/* Creates a sorter for directory entries (transfer full). */
GtkSorter *directory_model_new_sorter (DirectorySortField field);

/* One directory entry: the GFile plus the cached GFileInfo used to
 * render the row (name, size, type, permissions, mtime). */
#define DIR_TYPE_ENTRY (dir_entry_get_type ())
G_DECLARE_FINAL_TYPE (DirEntry, dir_entry, DIR, ENTRY, GObject)

DirEntry *dir_entry_new (GFile *file, GFileInfo *info);
GFile *dir_entry_get_file (DirEntry *self);
GFileInfo *dir_entry_get_info (DirEntry *self);

/* The synthetic ".." row shown at the top of every non-root listing.
 * It navigates up when activated but is never a target for file
 * operations (copy/move/delete/rename/view/edit skip it). */
DirEntry *dir_entry_new_parent (GFile *parent);
gboolean dir_entry_is_parent (DirEntry *self);

/* Creates an empty model that must be pointed at a directory with
 * directory_model_set_location() before it loads anything. */
DirectoryModel *directory_model_new (void);

/* Sets the directory the model watches; the listing reloads
 * asynchronously and keeps watching for changes. */
void directory_model_set_location (DirectoryModel *self, GFile *location);
GFile *directory_model_get_location (DirectoryModel *self);

/* Returns the selection model used by the panel's GtkColumnView. */
GtkSelectionModel *directory_model_get_selection (DirectoryModel *self);

/* Wraps the entry store in a GtkSortListModel driven by @sorter
 * (typically the one from gtk_column_view_get_sorter()) and repoints
 * the selection model at it, so clicking column headers sorts the
 * listing. Call once per model, before the listing is shown. */
void directory_model_attach_sorter (DirectoryModel *self, GtkSorter *sorter);

/* The sorter currently driving the listing (borrowed). */
GtkSorter *directory_model_get_sorter (DirectoryModel *self);

/* Sorts the listing by @field; @ascending FALSE inverts the whole
 * order, the ".." row and the directory-first grouping included.
 * Swaps a fresh sorter into the EXISTING GtkSortListModel — the
 * selection's model chain is never rebuilt (see the desync note on
 * directory_model_attach_sorter()). */
void directory_model_set_sort_field (DirectoryModel *self,
                                     DirectorySortField field,
                                     gboolean ascending);

/* Entry at @position (borrowed, NULL if out of range). */
DirEntry *directory_model_get_entry_at (DirectoryModel *self, guint position);

/* GFile for the entry at @position (borrowed, NULL if out of range). */
GFile *directory_model_get_file_at (DirectoryModel *self, guint position);

guint directory_model_get_n_entries (DirectoryModel *self);

/* Last error message from loading the directory, or NULL. */
const char *directory_model_get_error_message (DirectoryModel *self);

/* Refresh now if the directory changed on disk (used by the timer
 * and by panel focus changes). */
void directory_model_refresh (DirectoryModel *self);

/* Force an immediate reload of the listing (after file operations). */
void directory_model_reload (DirectoryModel *self);

/* Changes the hidden-files filter and reloads when it changed. */
void directory_model_set_show_hidden (DirectoryModel *self, gboolean show_hidden);

/* Sets the name filter: entries whose file name contains @text
 * (case-insensitive substring) stay visible; NULL or "" clears it.
 * The synthetic ".." row is always kept. Selection positions become
 * invalid while filtering — callers should drop the selection. */
void directory_model_set_filter (DirectoryModel *self, const char *text);

/* TRUE while a non-empty filter is applied. */
gboolean directory_model_filter_active (DirectoryModel *self);

G_END_DECLS