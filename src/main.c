#include <adwaita.h>

#include "config.h"
#include "window.h"

static int
local_options (GApplication *application, GVariantDict *options, gpointer unused G_GNUC_UNUSED)
{
  if (g_variant_dict_contains (options, "version"))
    {
      g_print ("Commander %s\n", PROJECT_VERSION);
      return 0;
    }
  const char *path = NULL;
  if (g_variant_dict_lookup (options, "config-file", "^&ay", &path))
    {
      g_autoptr(GError) error = NULL;
      if (!*path || !commander_config_portable (path, &error))
        {
          g_printerr ("Cannot open profile: %s\n", error ? error->message : "Empty filename");
          return 1;
        }
      /* Opening a profile must never activate the normal instance or a
       * different profile. Repeated launches of this profile still focus it. */
      g_autofree char *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256, commander_config_path (), -1);
      g_autofree char *id = g_strconcat ("moushkov.vladimir.commander.profile", hash, NULL);
      g_application_set_application_id (application, id);
    }
  return -1;
}

static void
on_startup (GApplication *application, gpointer user_data)
{
  (void) application;
  (void) user_data;

  commander_config_init ();
}

static void
on_activate (GtkApplication *application, gpointer user_data)
{
  (void) user_data;

  /* Single window: re-present the existing one when the application
     is activated again (e.g. a second launch of the same instance). */
  GList *windows = gtk_application_get_windows (application);

  if (windows != NULL)
    {
      gtk_window_present (GTK_WINDOW (windows->data));
      return;
    }

  GtkWidget *window = commander_window_new (application);
  gtk_window_present (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  AdwApplication *application =
    adw_application_new ("moushkov.vladimir.commander",
                         G_APPLICATION_DEFAULT_FLAGS);

  g_application_add_main_option (G_APPLICATION (application), "version", 0,
    G_OPTION_FLAG_NONE, G_OPTION_ARG_NONE, "Print the Commander version", NULL);
  g_application_add_main_option (G_APPLICATION (application), "config-file", 0,
    G_OPTION_FLAG_NONE, G_OPTION_ARG_FILENAME, "Use a separate trusted Commander configuration", "FILE");
  g_signal_connect (application, "handle-local-options", G_CALLBACK (local_options), NULL);
  g_signal_connect (application, "startup",
                    G_CALLBACK (on_startup), NULL);
  g_signal_connect (application, "activate",
                    G_CALLBACK (on_activate), NULL);

  int status = g_application_run (G_APPLICATION (application), argc, argv);

  g_object_unref (application);
  return status;
}
