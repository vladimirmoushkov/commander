#pragma once

#include <gtk/gtk.h>
#include "directory-model.h"

G_BEGIN_DECLS

#define FILE_TYPE_PANEL (file_panel_get_type ())

G_DECLARE_FINAL_TYPE (FilePanel, file_panel, FILE, PANEL, GtkBox)

FilePanel *file_panel_new (DirectoryModel *model);

DirectoryModel *file_panel_get_model (FilePanel *self);
GtkWidget *file_panel_get_view (FilePanel *self);

/* Navigates the panel to @location. */
void file_panel_navigate (FilePanel *self, GFile *location);
GFile *file_panel_get_location (FilePanel *self);

/* Gives the panel keyboard focus and refreshes its listing. */
void file_panel_focus (FilePanel *self);

void file_panel_select_all (FilePanel *self);
void file_panel_unselect_all (FilePanel *self);
void file_panel_invert_selection (FilePanel *self);
void file_panel_toggle_focused (FilePanel *self);

GtkSelectionModel *file_panel_get_selection (FilePanel *self);
guint file_panel_count_selected (FilePanel *self);

/* Returns the selected entries as a new GList of GFiles (owned
 * references, in listing order), or NULL when nothing is selected.
 * Free with g_list_free_full (list, g_object_unref). */
GList *file_panel_get_selected_files (FilePanel *self);

/* Returns the first selected entry (borrowed), or NULL when nothing
 * is selected. */
DirEntry *file_panel_get_first_selected_entry (FilePanel *self);

/* Activates the first selected entry the way Enter/open does:
 * directories navigate, executables run, other files open. */
void file_panel_open_selected (FilePanel *self);

/* Test hook: activate the first selected entry the way a genuine
 * double-click would — files toggle the F3 view (commander_window_
 * toggle_view), directories navigate. Real multi-press gestures
 * cannot be synthesised headlessly, so the suite drives this instead
 * (COMMANDER_TEST_KEY "dblclick"); the behaviour is the same code. */
void file_panel_simulate_double_click (FilePanel *self);

/* Terminal pane. Each panel owns a VTE widget; the window hosts the
 * panes in one full-width dock below the panels (only one visible at
 * a time). The panel emits "terminal-requested" when its path-bar
 * button is clicked and "terminal-closed" when its shell exits. */
GtkWidget *file_panel_get_terminal_area (FilePanel *self);
void file_panel_present_terminal (FilePanel *self);  /* spawn+show+focus */
void file_panel_withdraw_terminal (FilePanel *self); /* hide; shell lives */
void file_panel_kill_terminal (FilePanel *self);     /* X button: destroy */
gboolean file_panel_has_terminal (FilePanel *self);  /* shell alive */
gboolean file_panel_terminal_visible (FilePanel *self);
GtkWidget *file_panel_get_terminal (FilePanel *self);

/* Badge text (e.g. "A") and accent CSS class for the pane header. */
void file_panel_set_terminal_identity (FilePanel *self, const char *label,
                                       const char *css_class);

/* Compact mode: hide everything but the path bar (bottom maximized). */
void file_panel_set_compact (FilePanel *self, gboolean compact);

/* Ctrl+F find inside the panel's terminal. */
void file_panel_terminal_search_open (FilePanel *self);
void file_panel_terminal_search_close (FilePanel *self);
gboolean file_panel_terminal_search_active (FilePanel *self);

/* Shows a message in the panel's status area. */
void file_panel_show_message (FilePanel *self, const char *message);

/* Quick filter (Ctrl+O): give the panel's filter entry the focus so
 * the user can start typing; Escape inside the entry clears it. */
void file_panel_focus_filter (FilePanel *self);

/* Sets the filter entry's text programmatically (fires the same
 * filtering as typing); used by the headless test hooks. */
void file_panel_set_filter_text (FilePanel *self, const char *text);

/* Entries currently visible in the listing (filter applied, synthetic
 * ".." row excluded) — for tests and the status line. */
guint file_panel_filter_count (FilePanel *self);
gboolean file_panel_filter_active (FilePanel *self);

/* Back/forward navigation history (per panel, capped). The window
 * wires Alt+Left / Alt+Right to these; the path bar has matching ‹ ›
 * buttons that are hidden in compact mode. */
void file_panel_history_back (FilePanel *self);
void file_panel_history_forward (FilePanel *self);
gboolean file_panel_can_go_back (FilePanel *self);
gboolean file_panel_can_go_forward (FilePanel *self);
guint file_panel_history_back_depth (FilePanel *self);
guint file_panel_history_forward_depth (FilePanel *self);

/* Visible sorting. set_sort() drives the listing the same way a
 * column-header click does (through the view's sorter, so the
 * headers' arrow indicators stay in sync); the field/direction
 * getters report the current state for tests. */
void file_panel_set_sort (FilePanel *self, DirectorySortField field,
                          gboolean ascending);
DirectorySortField file_panel_get_sort_field (FilePanel *self);
gboolean file_panel_sort_ascending (FilePanel *self);

/* Type-ahead jump (U3): feed one keyval through the listing's
 * jump-to-match logic. Bypasses the focus/modifier checks of the key
 * controller, so the headless test hooks can drive it directly. */
void file_panel_simulate_type (FilePanel *self, guint keyval);

/* TRUE while the panel's address is in edit mode (the breadcrumb
 * segments are inline GtkEntries; pencil toggle / label click / test
 * hook); FALSE while it shows the path label. The window-level key
 * guards consult this so they never steal text keys from the strip. */
gboolean file_panel_path_editing (FilePanel *self);

/* Test hook: run the real address-edit flow — open the segment
 * entries, split @text into path components across them, then commit
 * with Enter (confirm=TRUE; navigates through the regular path) or
 * cancel with Escape (confirm=FALSE; reverts to the buttons, path
 * unchanged). */
void file_panel_test_edit_path (FilePanel *self, const char *text,
                                gboolean confirm);

/* One-line state dump for TEST-STATE: "hist=BACK/FWD sort=FIELD/asc|desc".
 * The string belongs to the panel and stays valid until the next call
 * on the same panel. */
const char *file_panel_debug_state (FilePanel *self);

/* Clipboard interchange (Ctrl+C / Ctrl+V): copy the selection to the
 * clipboard as a text/uri-list, or paste such a list into this
 * panel's directory. */
void file_panel_copy_selection (FilePanel *self);
void file_panel_paste_from_clipboard (FilePanel *self);

G_END_DECLS