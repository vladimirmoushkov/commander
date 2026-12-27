#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Initializes the GSettings backend. If the schema is not installed
 * (e.g. when running from the build tree) the module falls back to
 * in-memory defaults so the app still works. */
void commander_config_init (void);
gboolean commander_config_portable (const char *path, GError **error);
const char *commander_config_path (void);
/* New settings instance on the same backend for delayed writes. */
GSettings *commander_config_new_settings (void);

/* The backing GSettings object, or NULL when running on fallback
 * defaults. */
GSettings *commander_config_get_settings (void);

/* Borrowed settings, or NULL if the installed schema lacks @key. */
GSettings *commander_config_settings_for (const char *key);

gboolean commander_config_get_show_hidden (void);
void commander_config_set_show_hidden (gboolean value);

gboolean commander_config_get_confirm_delete (void);
void commander_config_set_confirm_delete (gboolean value);

gboolean commander_config_get_confirm_overwrite (void);
void commander_config_set_confirm_overwrite (gboolean value);

/* Whether the viewer and help pane open in the
 * maximized state (N2). Default FALSE; the ⛶ toggle persists the
 * user's choice here. */
gboolean commander_config_get_pane_maximized (void);
void commander_config_set_pane_maximized (gboolean value);

/* Last-seen directory of each panel (P1: "remember where I was").
 * NULL when nothing was stored yet; the caller frees the returned
 * string. Backed by the "last-dir-a"/"last-dir-b" schema keys, with
 * the same in-memory fallback as the flags above. */
char *commander_config_get_last_dir_a (void);
void commander_config_set_last_dir_a (const char *dir);

char *commander_config_get_last_dir_b (void);
void commander_config_set_last_dir_b (const char *dir);

G_END_DECLS
