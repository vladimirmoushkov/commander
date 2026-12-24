#include <adwaita.h>

#include "config.h"
#include "window.h"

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

  g_signal_connect (application, "startup",
                    G_CALLBACK (on_startup), NULL);
  g_signal_connect (application, "activate",
                    G_CALLBACK (on_activate), NULL);

  int status = g_application_run (G_APPLICATION (application), argc, argv);

  g_object_unref (application);
  return status;
}
