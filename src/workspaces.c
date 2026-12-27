#include "workspaces.h"

#include "config.h"
#include "dialogs.h"

static GVariant *temporary;

static gboolean
restore_enabled (void)
{
  GSettings *settings = commander_config_settings_for ("restore-session");
  return settings && g_settings_get_boolean (settings, "restore-session");
}

GVariant *
workspaces_last_session (void)
{
  GSettings *settings = commander_config_settings_for ("last-session");
  if (!settings || !restore_enabled ())
    return NULL;
  return g_settings_get_value (settings, "last-session");
}

void
workspaces_save_session (GVariant *state)
{
  GSettings *settings = commander_config_settings_for ("last-session");
  if (!settings)
    return;
  if (state && restore_enabled ())
    g_settings_set_value (settings, "last-session", state);
  else
    g_settings_reset (settings, "last-session");
}

typedef struct
{
  AdwDialog *dialog;
  GtkEntry *name;
  GtkListBox *list;
  GtkLabel *status;
  GVariant *current;
  GVariant *pending;
  WorkspaceOpen open;
} WorkspaceDialog;

static void
workspace_free (gpointer data)
{
  WorkspaceDialog *d = data;
  g_clear_pointer (&d->current, g_variant_unref);
  g_clear_pointer (&d->pending, g_variant_unref);
  g_free (d);
}

static GVariant *
load_saved (void)
{
  GSettings *settings = commander_config_settings_for ("workspaces");
  if (settings)
    return g_settings_get_value (settings, "workspaces");
  if (!temporary)
    temporary = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0));
  return g_variant_ref (temporary);
}

static void populate (WorkspaceDialog *d);

static void
change_saved (WorkspaceDialog *d, const char *name, gboolean remove)
{
  g_autoptr (GVariant) saved = load_saved ();
  g_auto (GVariantDict) dict;
  g_variant_dict_init (&dict, saved);
  if (remove)
    g_variant_dict_remove (&dict, name);
  else
    {
      if (!*name || g_variant_dict_contains (&dict, name))
        {
          gtk_label_set_text (d->status, *name ? "That name is taken. Choose a different name."
                                               : "Enter a workspace name.");
          gtk_widget_grab_focus (GTK_WIDGET (d->name));
          return;
        }
      g_variant_dict_insert_value (&dict, name, d->current);
    }
  g_autoptr (GVariant) updated = g_variant_ref_sink (g_variant_dict_end (&dict));
  GSettings *settings = commander_config_settings_for ("workspaces");
  if (settings && !g_settings_set_value (settings, "workspaces", updated))
    {
      gtk_label_set_text (d->status, "Could not save workspaces.");
      return;
    }
  if (!settings)
    {
      g_clear_pointer (&temporary, g_variant_unref);
      temporary = g_variant_ref (updated);
    }
  gtk_label_set_text (d->status, remove ? "Workspace removed." :
                      settings ? "Workspace saved." : "Saved until you quit. Update the settings schema to keep it.");
  if (!remove)
    gtk_editable_set_text (GTK_EDITABLE (d->name), "");
  populate (d);
}

static void
save_current (WorkspaceDialog *d)
{
  g_autofree char *name = g_strdup (gtk_editable_get_text (GTK_EDITABLE (d->name)));
  if (d->current)
    change_saved (d, g_strstrip (name), FALSE);
}

static void
open_saved (AdwActionRow *row, WorkspaceDialog *d)
{
  if (d->pending)
    return;
  d->pending = g_variant_ref (g_object_get_data (G_OBJECT (row), "workspace"));
  adw_dialog_close (d->dialog);
}

static void
after_closed (AdwDialog *dialog, GtkWindow *window)
{
  WorkspaceDialog *d = g_object_get_data (G_OBJECT (dialog), "workspaces");
  if (d->pending && gtk_widget_get_mapped (GTK_WIDGET (window)))
    d->open (window, d->pending);
}

static void
remove_saved (GtkButton *button, WorkspaceDialog *d)
{
  change_saved (d, g_object_get_data (G_OBJECT (button), "name"), TRUE);
}

static void
populate (WorkspaceDialog *d)
{
  gtk_list_box_remove_all (d->list);
  g_autoptr (GVariant) saved = load_saved ();
  GVariantIter iter;
  const char *name;
  GVariant *state;
  g_variant_iter_init (&iter, saved);
  while (g_variant_iter_next (&iter, "{&sv}", &name, &state))
    {
      AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), name);
      adw_action_row_set_title_lines (row, 1);
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      g_object_set_data_full (G_OBJECT (row), "workspace", state, (GDestroyNotify) g_variant_unref);
      g_signal_connect (row, "activated", G_CALLBACK (open_saved), d);
      GtkWidget *remove = gtk_button_new_from_icon_name ("user-trash-symbolic");
      gtk_widget_set_tooltip_text (remove, "Remove saved workspace");
      gtk_widget_set_valign (remove, GTK_ALIGN_CENTER);
      gtk_widget_add_css_class (remove, "flat");
      g_object_set_data_full (G_OBJECT (remove), "name", g_strdup (name), g_free);
      g_signal_connect (remove, "clicked", G_CALLBACK (remove_saved), d);
      adw_action_row_add_suffix (row, remove);
      gtk_list_box_append (d->list, GTK_WIDGET (row));
    }
}

void
workspaces_show (GtkWindow *window, GVariant *current, WorkspaceOpen open)
{
  WorkspaceDialog *d = g_new0 (WorkspaceDialog, 1);
  d->dialog = adw_dialog_new ();
  d->current = current ? g_variant_ref (current) : NULL;
  d->open = open;
  g_object_set_data_full (G_OBJECT (d->dialog), "workspaces", d, workspace_free);
  g_signal_connect_object (d->dialog, "closed", G_CALLBACK (after_closed), window, 0);
  adw_dialog_set_title (d->dialog, "Workspaces");
  adw_dialog_set_content_width (d->dialog, 460);
  adw_dialog_set_content_height (d->dialog, 420);
  GtkWidget *view = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (view), adw_header_bar_new ());
  GtkBox *box = GTK_BOX (gtk_box_new (GTK_ORIENTATION_VERTICAL, 12));
  gtk_widget_set_margin_start (GTK_WIDGET (box), 18);
  gtk_widget_set_margin_end (GTK_WIDGET (box), 18);
  gtk_widget_set_margin_top (GTK_WIDGET (box), 12);
  gtk_widget_set_margin_bottom (GTK_WIDGET (box), 18);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (view), GTK_WIDGET (box));
  adw_dialog_set_child (d->dialog, view);
  GtkWidget *hint = gtk_label_new ("Save both panels, tabs, filters and layout. Opening a workspace replaces the current tabs.");
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_label_set_xalign (GTK_LABEL (hint), 0);
  gtk_box_append (box, hint);
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append (box, bar);
  d->name = GTK_ENTRY (gtk_entry_new ());
  gtk_entry_set_placeholder_text (d->name, "Workspace name");
  gtk_entry_set_max_length (d->name, 80);
  gtk_widget_set_hexpand (GTK_WIDGET (d->name), TRUE);
  gtk_box_append (GTK_BOX (bar), GTK_WIDGET (d->name));
  GtkWidget *save = gtk_button_new_with_label ("Save");
  gtk_widget_add_css_class (save, "suggested-action");
  gtk_box_append (GTK_BOX (bar), save);
  gtk_widget_set_sensitive (bar, current != NULL);
  g_signal_connect_swapped (save, "clicked", G_CALLBACK (save_current), d);
  g_signal_connect_swapped (d->name, "activate", G_CALLBACK (save_current), d);
  d->status = GTK_LABEL (gtk_label_new (current ? "Saved workspaces" : "One or more tabs cannot be saved."));
  gtk_label_set_wrap (d->status, TRUE);
  gtk_label_set_xalign (d->status, 0);
  gtk_widget_add_css_class (GTK_WIDGET (d->status), "dim-label");
  gtk_box_append (box, GTK_WIDGET (d->status));
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_box_append (box, scroll);
  d->list = GTK_LIST_BOX (gtk_list_box_new ());
  gtk_widget_add_css_class (GTK_WIDGET (d->list), "boxed-list");
  gtk_list_box_set_selection_mode (d->list, GTK_SELECTION_NONE);
  GtkWidget *empty = gtk_label_new ("No saved workspaces yet");
  gtk_widget_add_css_class (empty, "dim-label");
  gtk_list_box_set_placeholder (d->list, empty);
  gtk_widget_set_valign (GTK_WIDGET (d->list), GTK_ALIGN_START);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), GTK_WIDGET (d->list));
  populate (d);
  adw_dialog_present (d->dialog, GTK_WIDGET (window));
}
