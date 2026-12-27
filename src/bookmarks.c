#include "bookmarks.h"
#include "commands.h"
#include "config.h"
#include "dialogs.h"
#include "window.h"

/* Store ordered (location URI, display name) pairs. Older installations
 * may still have the schema that predates bookmarks. */
static GVariant *fallback;

GVariant *
bookmarks_list (void)
{
  GSettings *settings = commander_config_settings_for ("bookmarks");
  if (settings)
    return g_settings_get_value (settings, "bookmarks");
  if (!fallback)
    fallback = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("(ss)"), NULL, 0));
  return g_variant_ref (fallback);
}

/* Never carry passwords or transient query parameters into settings,
 * row titles or tooltips. Do not query or mount the target to name it. */
static char *
bookmark_uri (GFile *location)
{
  if (!location)
    return NULL;

  g_autofree char *raw = g_file_get_uri (location);
  if (g_file_is_native (location))
    return g_steal_pointer (&raw);

  g_autoptr (GUri) uri = g_uri_parse (raw, G_URI_FLAGS_ENCODED |
                                          G_URI_FLAGS_HAS_PASSWORD, NULL);
  if (!uri)
    return NULL;
  return g_uri_to_string_partial (uri, G_URI_HIDE_PASSWORD |
                                      G_URI_HIDE_QUERY | G_URI_HIDE_FRAGMENT);
}

typedef enum { ADD, REMOVE, RENAME, TOGGLE } Change;

/* Re-read before each edit, so another window's changes are preserved. */
static void
change_bookmark (GtkWindow *window, Change change, const char *target,
                 const char *new_name)
{
  if (target == NULL)
    {
      dialogs_show_message (window, "Cannot bookmark this location",
                            "Open a folder and try again.");
      return;
    }

  g_autoptr (GVariant) saved = bookmarks_list ();
  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ss)"));
  GVariantIter iter;
  g_variant_iter_init (&iter, saved);
  const char *uri, *name;
  gboolean found = FALSE;
  while (g_variant_iter_next (&iter, "(&s&s)", &uri, &name))
    {
      if (!g_str_equal (uri, target))
        g_variant_builder_add (&builder, "(ss)", uri, name);
      else
        {
          if (!found && (change == RENAME || change == ADD))
            g_variant_builder_add (&builder, "(ss)", uri,
                                   change == RENAME ? new_name : name);
          found = TRUE;
        }
    }

  if (!found && (change == ADD || change == TOGGLE))
    {
      g_autoptr (GFile) file = g_file_new_for_uri (target);
      g_autofree char *base = g_file_get_basename (file);
      g_autofree char *title = base && *base ? g_filename_display_name (base)
                                              : g_file_get_parse_name (file);
      g_variant_builder_add (&builder, "(ss)", target, title);
    }

  g_autoptr (GVariant) value = g_variant_ref_sink (g_variant_builder_end (&builder));
  GSettings *settings = commander_config_settings_for ("bookmarks");
  if (!settings)
    {
      g_clear_pointer (&fallback, g_variant_unref);
      fallback = g_variant_ref (value);
    }
  else if (!g_settings_set_value (settings, "bookmarks", value))
    {
      dialogs_show_message (window, "Could not save bookmarks",
                            "Check that your settings are writable.");
      return;
    }

  if (change == ADD)
    dialogs_toast (GTK_WIDGET (window), found ? "Already bookmarked" : "Bookmark added");
  else if (change == TOGGLE)
    dialogs_toast (GTK_WIDGET (window), found ? "Bookmark removed" : "Bookmark added");
}

void
bookmarks_add (FilePanel *panel, GFile *folder)
{
  g_autofree char *uri = bookmark_uri (folder);
  change_bookmark (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (panel))),
                   ADD, uri, NULL);
}

void
bookmarks_toggle (FilePanel *panel)
{
  g_autofree char *uri = bookmark_uri (file_panel_get_location (panel));
  change_bookmark (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (panel))),
                   TOGGLE, uri, NULL);
}

typedef struct
{
  AdwDialog *dialog;
  GtkListBox *list;
  GtkWidget *add;
  FilePanel *active;
  FilePanel *other;
  FilePanel *destination; /* borrowed from active or other */
  GFile *folder;
} Bookmarks;

static GtkWidget *populate (Bookmarks *self, int focus_index);

static void
bookmarks_free (gpointer data)
{
  Bookmarks *self = data;
  g_object_unref (self->active);
  g_object_unref (self->other);
  g_clear_object (&self->folder);
  g_free (self);
}

static GtkWindow *
parent_window (Bookmarks *self)
{
  return GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self->dialog)));
}

static void
add_current (GtkButton *button, Bookmarks *self)
{
  (void) button;
  g_autofree char *uri = bookmark_uri (file_panel_get_location (self->active));
  change_bookmark (parent_window (self), ADD, uri, NULL);
  populate (self, G_MAXINT);
}

/* Wait for the dialog to release focus before activating the destination. */
static void
on_closed (AdwDialog *dialog, Bookmarks *self)
{
  (void) dialog;
  if (self->folder)
    commander_window_open_folder (self->destination, self->folder);
}

static void
open_bookmark (GtkWidget *widget, Bookmarks *self)
{
  if (self->folder)
    return;
  GtkWidget *row = gtk_widget_get_ancestor (widget, ADW_TYPE_ACTION_ROW);
  const char *uri = g_object_get_data (G_OBJECT (row), "uri");
  self->folder = g_file_new_for_uri (uri);
  self->destination = ADW_IS_ACTION_ROW (widget) ? self->active : self->other;
  adw_dialog_close (self->dialog);
}

static void
remove_bookmark (GtkButton *button, Bookmarks *self)
{
  GtkWidget *row = gtk_widget_get_ancestor (GTK_WIDGET (button), ADW_TYPE_ACTION_ROW);
  const char *uri = g_object_get_data (G_OBJECT (row), "uri");
  change_bookmark (parent_window (self), REMOVE, uri, NULL);
  populate (self, gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (row)));
}

typedef struct
{
  AdwDialog *dialog;
  char *uri;
  int index;
} Rename;

static void
rename_done (const char *name, gpointer data)
{
  Rename *rename = data;
  Bookmarks *self = g_object_get_data (G_OBJECT (rename->dialog), "bookmarks");
  if (name && parent_window (self))
    {
      g_autofree char *trimmed = g_strstrip (g_strdup (name));
      if (*trimmed)
        {
          change_bookmark (parent_window (self), RENAME, rename->uri, trimmed);
          populate (self, rename->index);
        }
      else
        dialogs_show_message (parent_window (self), "Bookmark name is empty",
                              "Enter a name for the bookmark.");
    }
  g_object_unref (rename->dialog);
  g_free (rename->uri);
  g_free (rename);
}

static void
rename_bookmark (GtkButton *button, Bookmarks *self)
{
  GtkWidget *row = gtk_widget_get_ancestor (GTK_WIDGET (button), ADW_TYPE_ACTION_ROW);
  Rename *rename = g_new0 (Rename, 1);
  rename->dialog = g_object_ref (self->dialog);
  rename->uri = g_strdup (g_object_get_data (G_OBJECT (row), "uri"));
  rename->index = gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (row));
  dialogs_prompt_text (parent_window (self), "Rename Bookmark",
                       adw_preferences_row_get_title (ADW_PREFERENCES_ROW (row)),
                       rename_done, rename);
}

static GtkWidget *
row_button (AdwActionRow *row, const char *icon, const char *label,
            GCallback callback, Bookmarks *self)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_set_tooltip_text (button, label);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  g_signal_connect (button, "clicked", callback, self);
  adw_action_row_add_suffix (row, button);
  return button;
}

/* Return the requested test action, if any, for activation after present(). */
static GtkWidget *
populate (Bookmarks *self, int focus_index)
{
  const char *action = g_getenv ("COMMANDER_TEST_BOOKMARK_ACTION");
  GtkWidget *target = g_strcmp0 (action, "add") == 0 ? self->add : NULL;
  gtk_list_box_remove_all (self->list);
  g_autofree char *current = bookmark_uri (file_panel_get_location (self->active));
  gboolean bookmarked = FALSE;
  g_autoptr (GVariant) saved = bookmarks_list ();
  GVariantIter iter;
  g_variant_iter_init (&iter, saved);
  const char *uri, *name;
  while (g_variant_iter_next (&iter, "(&s&s)", &uri, &name))
    {
      bookmarked |= g_strcmp0 (uri, current) == 0;
      g_autoptr (GFile) file = g_file_new_for_uri (uri);
      g_autofree char *path = g_file_get_parse_name (file);
      AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), name);
      adw_action_row_set_subtitle (row, path);
      adw_action_row_set_title_lines (row, 1);
      adw_action_row_set_subtitle_lines (row, 1);
      gtk_widget_set_tooltip_text (GTK_WIDGET (row), path);
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      g_object_set_data_full (G_OBJECT (row), "uri", g_strdup (uri), g_free);
      g_signal_connect (row, "activated", G_CALLBACK (open_bookmark), self);
      GtkWidget *other = row_button (row, "view-dual-symbolic", "Open in other pane",
                                     G_CALLBACK (open_bookmark), self);
      GtkWidget *rename = row_button (row, "document-edit-symbolic", "Rename bookmark",
                                      G_CALLBACK (rename_bookmark), self);
      GtkWidget *remove = row_button (row, "list-remove-symbolic", "Remove bookmark",
                                      G_CALLBACK (remove_bookmark), self);
      gtk_list_box_append (self->list, GTK_WIDGET (row));

      if (action && gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (row)) == 0)
        {
          if (g_str_equal (action, "open"))
            target = GTK_WIDGET (row);
          else if (g_str_equal (action, "other"))
            target = other;
          else if (g_str_equal (action, "rename"))
            target = rename;
          else if (g_str_equal (action, "remove"))
            target = remove;
        }
    }
  gtk_button_set_label (GTK_BUTTON (self->add), bookmarked ? "Current folder bookmarked"
                                                          : "Bookmark current folder");
  gtk_widget_set_sensitive (self->add, current && !bookmarked);
  int last = (int) g_variant_n_children (saved) - 1;
  GtkListBoxRow *focus = last >= 0 ? gtk_list_box_get_row_at_index (self->list,
                                                                  MIN (focus_index, last))
                                  : NULL;
  adw_dialog_set_focus (self->dialog, focus ? GTK_WIDGET (focus) : self->add);
  return target;
}

void
bookmarks_show (FilePanel *active, FilePanel *other)
{
  Bookmarks *self = g_new0 (Bookmarks, 1);
  self->active = g_object_ref (active);
  self->other = g_object_ref (other);
  self->dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (self->dialog), "bookmarks", self, bookmarks_free);
  g_signal_connect (self->dialog, "closed", G_CALLBACK (on_closed), self);
  adw_dialog_set_title (self->dialog, "Bookmarks");
  adw_dialog_set_content_width (self->dialog, 520);
  adw_dialog_set_content_height (self->dialog, 420);

  AdwToolbarView *view = ADW_TOOLBAR_VIEW (adw_toolbar_view_new ());
  adw_toolbar_view_add_top_bar (view, adw_header_bar_new ());
  adw_dialog_set_child (self->dialog, GTK_WIDGET (view));

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_top (box, 12);
  gtk_widget_set_margin_bottom (box, 16);
  self->add = gtk_button_new ();
  g_autofree char *hint = commands_hint ("toggle-bookmark", "Toggle current bookmark");
  gtk_widget_set_tooltip_text (self->add, hint);
  g_signal_connect (self->add, "clicked", G_CALLBACK (add_current), self);
  gtk_box_append (GTK_BOX (box), self->add);

  self->list = GTK_LIST_BOX (gtk_list_box_new ());
  gtk_list_box_set_selection_mode (self->list, GTK_SELECTION_NONE);
  gtk_widget_add_css_class (GTK_WIDGET (self->list), "boxed-list");
  GtkWidget *empty = adw_status_page_new ();
  adw_status_page_set_icon_name (ADW_STATUS_PAGE (empty), "bookmark-new-symbolic");
  adw_status_page_set_title (ADW_STATUS_PAGE (empty), "No bookmarks yet");
  g_autofree char *shortcut = commands_shortcut_label ("toggle-bookmark");
  g_autofree char *description = *shortcut ?
    g_strdup_printf ("Press %s in a panel to save its folder.", shortcut) :
    g_strdup ("Add the current folder using the button above.");
  adw_status_page_set_description (ADW_STATUS_PAGE (empty), description);
  gtk_list_box_set_placeholder (self->list, empty);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->list));
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), box);
  adw_toolbar_view_set_content (view, scroll);
  GtkWidget *target = populate (self, 0);
  adw_dialog_present (self->dialog, GTK_WIDGET (active));

  if (target && g_getenv ("COMMANDER_TEST_KEY"))
    {
      if (ADW_IS_ACTION_ROW (target))
        adw_action_row_activate (ADW_ACTION_ROW (target));
      else if (gtk_widget_is_sensitive (target))
        g_signal_emit_by_name (target, "clicked");
    }
}
