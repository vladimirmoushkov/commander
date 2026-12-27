#include "config.h"
#include "preferences-file.h"
#include <glib/gstdio.h>

static void
test_roundtrip (void)
{
  GSettings *settings = commander_config_get_settings ();
  g_settings_set_string (settings, "color-scheme", "dark");
  g_settings_set_string (settings, "last-dir-a", "/secret");
  g_settings_set_boolean (settings, "git-status", TRUE);
  g_autofree char *text = preferences_export ();
  g_assert_null (strstr (text, "last-dir-a"));
  g_assert_null (strstr (text, "secret"));
  g_assert_null (strstr (text, "custom-commands"));
  g_assert_null (strstr (text, "search-history"));
  g_assert_null (strstr (text, "remote-connections"));
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) values = preferences_parse (text, strlen (text), &error);
  g_assert_no_error (error);
  g_assert_nonnull (values);
  g_settings_reset (settings, "color-scheme");
  g_settings_reset (settings, "git-status");
  g_assert_true (preferences_apply (values, &error));
  g_assert_no_error (error);
  g_autofree char *scheme = g_settings_get_string (settings, "color-scheme");
  g_assert_cmpstr (scheme, ==, "dark");
  g_assert_true (g_settings_get_boolean (settings, "git-status"));
  g_autofree char *after = preferences_export ();
  g_assert_cmpstr (text, ==, after);
}

static void
test_rejection (void)
{
  g_assert_null (preferences_parse (NULL, 0, NULL));
  const char *invalid[] = { "preview-split=9", "color-scheme='green'", "custom-commands=[]",
    "column-widths=[23]", "show-hidden=maybe", "git-status=true\ngit-status=false",
    "last-dir-a='/tmp'", "show-hidden=false\n[Other]\nkey=1" };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      g_autofree char *text = g_strconcat ("[" PREFERENCES_GROUP "]\n", invalid[i], NULL);
      g_autoptr(GError) error = NULL;
      g_assert_null (preferences_parse (text, strlen (text), &error));
      g_assert_nonnull (error);
    }
  GSettings *settings = commander_config_get_settings ();
  g_settings_set_boolean (settings, "show-hidden", FALSE);
  g_autoptr(GVariant) bad = g_variant_parse (G_VARIANT_TYPE_VARDICT,
    "{'show-hidden': <true>, 'editor-split': <200>}", NULL, NULL, NULL);
  g_assert_false (preferences_apply (bad, NULL));
  g_assert_false (g_settings_get_boolean (settings, "show-hidden"));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  commander_config_init ();
  g_test_add_func ("/preferences/roundtrip", test_roundtrip);
  g_test_add_func ("/preferences/rejection", test_rejection);
  return g_test_run ();
}
