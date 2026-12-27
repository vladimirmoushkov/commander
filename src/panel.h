#pragma once

#include <gtk/gtk.h>
#include "directory-model.h"

G_BEGIN_DECLS

#define FILE_TYPE_PANEL (file_panel_get_type ())

G_DECLARE_FINAL_TYPE (FilePanel, file_panel, FILE, PANEL, GtkBox)

FilePanel *file_panel_new (DirectoryModel *model);

DirectoryModel *file_panel_get_model (FilePanel *self);
GtkWidget *file_panel_get_view (FilePanel *self);
/* Adopt a newly created grid, or NULL to show the original details view. */
void file_panel_set_view (FilePanel *self, GtkWidget *view);
void file_panel_setup_grid_cell (FilePanel *self, GtkListItem *item, GtkWidget *cell);
void file_panel_scroll_to (FilePanel *self, guint index, GtkListScrollFlags flags);

/* Navigates the panel to @location. */
void file_panel_navigate (FilePanel *self, GFile *location);
GFile *file_panel_get_location (FilePanel *self);
/* Show the parent folder and select @file (borrowed) when loaded. */
void file_panel_reveal (FilePanel *self, GFile *file);

/* Folder tabs share the panel's view. @location is borrowed, NULL opens
 * the current folder. Closing the last tab is a no-op. Index is zero-based. */
void file_panel_new_tab (FilePanel *self, GFile *location);
/* Results tabs snapshot borrowed paths, retaining the search root for
 * navigation only. Optional groups are parallel, 1-based guint IDs. */
void file_panel_open_results (FilePanel *self, const char *title, GFile *root,
                              GPtrArray *files);
void file_panel_open_grouped_results (FilePanel *self, const char *title, GFile *root,
                                      GPtrArray *files, GArray *groups);
gboolean file_panel_is_results (FilePanel *self);
void file_panel_reveal_result (FilePanel *self);
void file_panel_close_tab (FilePanel *self);
void file_panel_cycle_tab (FilePanel *self, int delta);
guint file_panel_tab_count (FilePanel *self);
guint file_panel_tab_index (FilePanel *self);
void file_panel_reopen_tab (FilePanel *self);
void file_panel_toggle_pin (FilePanel *self);
void file_panel_toggle_lock (FilePanel *self);
void file_panel_rename_tab (FilePanel *self);
void file_panel_move_tab (FilePanel *self, FilePanel *target);
gboolean file_panel_tab_pinned (FilePanel *self);
gboolean file_panel_tab_locked (FilePanel *self);

/* Active index and ordered tabs (URI, name, sort, ascending, pinned,
 * locked, filter text, filter visible). Snapshot returns a full reference
 * or NULL if a location cannot be saved. Both readers borrow @state. */
#define FILE_PANEL_STATE_TYPE "(ua(ssubbbsb))"
GVariant *file_panel_snapshot (FilePanel *self);
gboolean file_panel_state_valid (GVariant *state);
gboolean file_panel_restore (FilePanel *self, GVariant *state);

/* Gives the panel keyboard focus and refreshes its listing. */
void file_panel_focus (FilePanel *self);

/* Update source/destination styling and adapt controls to the allocation. */
void file_panel_set_active (FilePanel *self, gboolean active);
void file_panel_update_layout (FilePanel *self);
void file_panel_update_shortcuts (FilePanel *self);

/* Open the full, editable address, including remote URIs (Ctrl+L). */
void file_panel_edit_path (FilePanel *self);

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

/* Back/forward navigation history (per tab, capped). The window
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

/* Keep window shortcuts from intercepting address-entry keystrokes. */
gboolean file_panel_path_editing (FilePanel *self);

/* Test hook: edit the address, then commit with Enter or cancel. */
void file_panel_test_edit_path (FilePanel *self, const char *text,
                                gboolean confirm);

/* One-line state dump for TEST-STATE: "hist=BACK/FWD sort=FIELD/asc|desc".
 * The string belongs to the panel and stays valid until the next call
 * on the same panel. */
const char *file_panel_debug_state (FilePanel *self);

/* Clipboard interchange. Cut marks the provider for a single move on
 * paste in Commander. Other file lists are always copied. */
void file_panel_cut_selection (FilePanel *self);
void file_panel_copy_selection (FilePanel *self);
void file_panel_paste_from_clipboard (FilePanel *self);

G_END_DECLS
