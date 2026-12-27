#pragma once

#include <adwaita.h>

/* Snapshots are a{sv} dictionaries. Return a full reference or NULL. */
GVariant *workspaces_last_session (void);
void workspaces_save_session (GVariant *state);
typedef void (*WorkspaceOpen) (GtkWindow *window, GVariant *state);
void workspaces_show (GtkWindow *window, GVariant *current, WorkspaceOpen open);
