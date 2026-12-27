#pragma once

#include <adwaita.h>

#define PREFERENCES_GROUP "Commander v1"

/* Only portable preferences. Never load command templates, saved locations
 * or session data through the import dialog. */
char *preferences_export (void);
GVariant *preferences_parse (const char *contents, gsize length, GError **error);
gboolean preferences_apply (GVariant *values, GError **error);
AdwPreferencesGroup *preferences_file_group (void);
