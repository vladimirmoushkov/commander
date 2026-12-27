#pragma once

#include <adwaita.h>

G_BEGIN_DECLS

typedef struct _FilePanel FilePanel;

void commander_window_open_archive (FilePanel *panel, GFile *file);
void commander_window_folder_terminal (FilePanel *panel, GFile *folder);
void commander_window_open_folder (FilePanel *panel, GFile *folder);

/* Activate @panel and select @file in its containing directory. */
void commander_window_reveal (FilePanel *panel, GFile *file);

#define COMMANDER_TYPE_WINDOW (commander_window_get_type ())

G_DECLARE_FINAL_TYPE (CommanderWindow, commander_window, COMMANDER, WINDOW,
                      AdwApplicationWindow)

/* Creates a new Commander window attached to @app. */
GtkWidget *commander_window_new (GtkApplication *app);

/* Shows @file in the window's inline viewer pane (read-only when
 * editable == FALSE, with a Save button otherwise). */
void commander_window_show_viewer (CommanderWindow *self, GFile *file,
                                   gboolean editable);

/* The F3 "View" code path for one specific file — what a double-click
 * on a listing entry runs: shows @file in the viewer pane and brings
 * the bottom area to it. When the viewer is open on exactly @file,
 * closes it instead (the double-click toggle); any other state
 * (re)opens the file. */
void commander_window_toggle_view (CommanderWindow *self, GFile *file);

G_END_DECLS
