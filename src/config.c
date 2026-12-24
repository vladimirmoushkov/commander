#include "config.h"

#define SCHEMA_ID "moushkov.vladimir.commander"

static GSettings *settings;
static gboolean using_fallback;

/* The looked-up schema, kept for g_settings_schema_has_key() checks:
   a stale compiled schema (build tree, not recompiled) must not make
   the app spam "No such key" criticals — missing keys fall back to
   the in-memory values below instead. Boxed type: never unreffed
   within the process lifetime, on purpose. */
static GSettingsSchema *schema;

/* Fallback values used when the schema is unavailable. */
static gboolean fb_show_hidden;
static gboolean fb_confirm_delete = TRUE;
static gboolean fb_confirm_overwrite = TRUE;
static gboolean fb_pane_maximized = TRUE;   /* N2: bottom pans full by
                                             * default until toggled */
static char *fb_last_dir_a;   /* owned; NULL until set */
static char *fb_last_dir_b;

/* True when @key is in the (installed or stale) compiled schema. */
static gboolean
key_exists (const char *key)
{
  return schema != NULL && g_settings_schema_has_key (schema, key);
}

void
commander_config_init (void)
{
  if (settings != NULL || using_fallback)
    return;

  /* g_settings_new() aborts when the schema is not installed, so look
     it up first and fall back to in-memory defaults when running from
     the build tree without an installed schema. */
  GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
  schema = source != NULL
               ? g_settings_schema_source_lookup (source, SCHEMA_ID, TRUE)
               : NULL;

  if (schema == NULL)
    {
      using_fallback = TRUE;
      g_warning ("Commander: GSettings schema '%s' not found, "
                 "using default configuration", SCHEMA_ID);
      return;
    }

  /* GSettingsSchema is a boxed type, not a GObject: the reference from
     the lookup above is kept in the file-scope @schema for the
     has_key() checks, and never released (the process lives with the
     schema). */
  settings = g_settings_new (SCHEMA_ID);
}

GSettings *
commander_config_get_settings (void)
{
  commander_config_init ();
  return settings;
}

gboolean
commander_config_get_show_hidden (void)
{
  if (settings != NULL)
    return g_settings_get_boolean (settings, "show-hidden");
  return fb_show_hidden;
}

void
commander_config_set_show_hidden (gboolean value)
{
  if (settings != NULL)
    g_settings_set_boolean (settings, "show-hidden", value);
  else
    fb_show_hidden = value;
}

gboolean
commander_config_get_confirm_delete (void)
{
  if (settings != NULL)
    return g_settings_get_boolean (settings, "confirm-delete");
  return fb_confirm_delete;
}

void
commander_config_set_confirm_delete (gboolean value)
{
  if (settings != NULL)
    g_settings_set_boolean (settings, "confirm-delete", value);
  else
    fb_confirm_delete = value;
}

gboolean
commander_config_get_confirm_overwrite (void)
{
  if (settings != NULL)
    return g_settings_get_boolean (settings, "confirm-overwrite");
  return fb_confirm_overwrite;
}

void
commander_config_set_confirm_overwrite (gboolean value)
{
  if (settings != NULL)
    g_settings_set_boolean (settings, "confirm-overwrite", value);
  else
    fb_confirm_overwrite = value;
}

/* --- Bottom-pane maximize state (N2) ---------------------------------
 * Same schema-or-fallback pattern, with the key_exists() guard: a
 * stale compiled schema (installed before this key existed) must not
 * produce "No such key" criticals — it falls back to the in-memory
 * value instead (default: maximized). */

gboolean
commander_config_get_pane_maximized (void)
{
  commander_config_init ();
  if (settings != NULL && key_exists ("pane-maximized"))
    return g_settings_get_boolean (settings, "pane-maximized");
  return fb_pane_maximized;
}

void
commander_config_set_pane_maximized (gboolean value)
{
  commander_config_init ();
  if (settings != NULL && key_exists ("pane-maximized"))
    g_settings_set_boolean (settings, "pane-maximized", value);
  else
    fb_pane_maximized = value;
}

/* --- Last-seen panel directories (P1) --------------------------------
 * Same schema-or-fallback pattern as the flags above; the extra
 * has_key() guard keeps a stale compiled schema from producing
 * "No such key" criticals (see key_exists()). Unset string keys read
 * back as "", normalized to NULL so callers see one "nothing stored"
 * value. */

static char *
get_last_dir (const char *key, char *fallback)
{
  commander_config_init ();
  if (settings != NULL && key_exists (key))
    {
      char *value = g_settings_get_string (settings, key);
      if (value != NULL && *value == '\0')
        {
          g_free (value);
          return NULL;
        }
      return value;
    }
  return g_strdup (fallback);   /* g_strdup (NULL) == NULL */
}

static void
set_last_dir (const char *key, const char *value, char **fallback)
{
  commander_config_init ();
  if (settings != NULL && key_exists (key))
    g_settings_set_string (settings, key, value != NULL ? value : "");
  else
    {
      g_free (*fallback);
      *fallback = g_strdup (value);
    }
}

char *
commander_config_get_last_dir_a (void)
{
  return get_last_dir ("last-dir-a", fb_last_dir_a);
}

void
commander_config_set_last_dir_a (const char *dir)
{
  set_last_dir ("last-dir-a", dir, &fb_last_dir_a);
}

char *
commander_config_get_last_dir_b (void)
{
  return get_last_dir ("last-dir-b", fb_last_dir_b);
}

void
commander_config_set_last_dir_b (const char *dir)
{
  set_last_dir ("last-dir-b", dir, &fb_last_dir_b);
}