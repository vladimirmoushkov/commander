#include "places.h"
#include "bookmarks.h"
#include "config.h"
#include "dialogs.h"
#include "operation-history.h"
#include "window.h"

/* A session-only list. Never persist URLs from mounted services or include
 * transient query strings in the sidebar. */
#define MAX_RECENT 8

typedef struct
{
  FilePanel *active;
  DirectoryModel *models[2];
  GtkListBox *common;
  GtkListBox *bookmarks;
  GtkListBox *devices;
  GtkListBox *recent;
  GtkWidget *restore;
  GVolumeMonitor *monitor;
  GPtrArray *folders;
} Places;

static void
places_free (gpointer data)
{
  Places *self = data;
  g_clear_object (&self->monitor);
  g_clear_object (&self->active);
  g_object_unref (self->models[0]);
  g_object_unref (self->models[1]);
  g_ptr_array_unref (self->folders);
  g_free (self);
}

static GtkWindow *
panel_window (FilePanel *panel)
{
  return GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (panel)));
}

static gboolean
trash_root (GFile *file)
{
  if (!file || !g_file_has_uri_scheme (file, "trash"))
    return FALSE;
  g_autoptr (GFile) parent = g_file_get_parent (file);
  return parent == NULL;
}

/* A device can take a while to mount, especially with a password prompt.
 * Don't change the user's folder if they navigated in the meantime. */
typedef struct
{
  FilePanel *panel;
  GFile *before;
} OpenRequest;

static OpenRequest *
open_request (FilePanel *panel)
{
  OpenRequest *request = g_new0 (OpenRequest, 1);
  request->panel = g_object_ref (panel);
  g_set_object (&request->before, file_panel_get_location (panel));
  return request;
}

static void
open_done (OpenRequest *request, GFile *folder, GError *error)
{
  FilePanel *panel = request->panel;
  GtkWindow *window = panel_window (panel);
  if (window && file_panel_get_location (panel) == request->before)
    {
      if (folder)
        commander_window_open_folder (panel, folder);
      else if (error && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
               !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED))
        dialogs_show_message (window, "Cannot open location", error->message);
    }
  g_clear_object (&request->before);
  g_object_unref (panel);
  g_free (request);
}

static void
network_ready (GObject *object, GAsyncResult *result, gpointer data)
{
  g_autoptr (GError) error = NULL;
  gboolean ready = g_file_mount_enclosing_volume_finish (G_FILE (object), result, &error) ||
                   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED) ||
                   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  open_done (data, ready ? G_FILE (object) : NULL, error);
}

static void
mountable_ready (GObject *object, GAsyncResult *result, gpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) folder = g_file_mount_mountable_finish (G_FILE (object), result, &error);
  open_done (data, folder, error);
}

void
places_open_network (FilePanel *panel, DirEntry *entry)
{
  GFileInfo *info = dir_entry_get_info (entry);
  const char *uri = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
  g_autoptr (GMountOperation) op = gtk_mount_operation_new (panel_window (panel));
  if (uri && g_uri_peek_scheme (uri))
    {
      g_autoptr (GFile) target = g_file_new_for_uri (uri);
      g_file_mount_enclosing_volume (target, G_MOUNT_MOUNT_NONE, op, NULL,
                                     network_ready, open_request (panel));
    }
  else if (g_file_info_get_file_type (info) == G_FILE_TYPE_MOUNTABLE)
    g_file_mount_mountable (dir_entry_get_file (entry), G_MOUNT_MOUNT_NONE,
                            op, NULL, mountable_ready, open_request (panel));
  else
    file_panel_show_message (panel, "This location has no destination");
}

static void
volume_ready (GObject *object, GAsyncResult *result, gpointer data)
{
  g_autoptr (GError) error = NULL;
  g_volume_mount_finish (G_VOLUME (object), result, &error);
  g_autoptr (GMount) mount = g_volume_get_mount (G_VOLUME (object));
  g_autoptr (GFile) folder = mount ? g_mount_get_default_location (mount) : NULL;
  open_done (data, folder, error);
}

static void
activate_place (GtkListBox *box G_GNUC_UNUSED, GtkListBoxRow *row, Places *self)
{
  GVolume *volume = g_object_get_data (G_OBJECT (row), "volume");
  if (volume)
    {
      g_autoptr (GMountOperation) op = gtk_mount_operation_new (panel_window (self->active));
      g_volume_mount (volume, G_MOUNT_MOUNT_NONE, op, NULL, volume_ready, open_request (self->active));
      return;
    }
  g_autoptr (GFile) folder = g_object_ref (g_object_get_data (G_OBJECT (row), "folder"));
  commander_window_open_folder (self->active, folder);
}

static GtkWidget *
icon_button (const char *icon, const char *title)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_tooltip_text (button, title);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
  return button;
}

static GtkListBox *
section (GtkBox *box, const char *title, const char *icon, const char *tip,
         const char *action, Places *self)
{
  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_set_margin_start (header, 12);
  gtk_widget_set_margin_end (header, 6);
  gtk_widget_set_margin_top (header, 8);
  gtk_widget_set_size_request (header, -1, 28);
  GtkWidget *label = gtk_label_new (title);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_widget_add_css_class (label, "heading");
  gtk_box_append (GTK_BOX (header), label);
  if (icon)
    {
      GtkWidget *button = icon_button (icon, tip);
      gtk_actionable_set_action_name (GTK_ACTIONABLE (button), action);
      gtk_box_append (GTK_BOX (header), button);
    }
  gtk_box_append (box, header);

  GtkWidget *list = gtk_list_box_new ();
  gtk_widget_add_css_class (list, "navigation-sidebar");
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (list),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
  g_signal_connect (list, "row-activated", G_CALLBACK (activate_place), self);
  gtk_box_append (box, list);
  return GTK_LIST_BOX (list);
}

static GtkBox *
add_row (GtkListBox *list, const char *name, const char *icon,
         GFile *folder, GVolume *volume)
{
  GtkWidget *row = gtk_list_box_row_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *label = gtk_label_new (name);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_box_append (GTK_BOX (box), gtk_image_new_from_icon_name (icon));
  gtk_box_append (GTK_BOX (box), label);
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), box);
  if (folder)
    {
      if (g_file_is_native (folder))
        {
          g_autofree char *path = g_file_get_parse_name (folder);
          gtk_widget_set_tooltip_text (row, path);
        }
      else
        dialogs_enable_overflow_tooltip (label);
      g_object_set_data_full (G_OBJECT (row), "folder", g_object_ref (folder), g_object_unref);
    }
  else
    {
      g_autofree char *title = g_strdup_printf ("Mount %s", name);
      gtk_widget_set_tooltip_text (row, title);
      g_object_set_data_full (G_OBJECT (row), "volume", g_object_ref (volume), g_object_unref);
    }
  gtk_list_box_append (list, row);
  return GTK_BOX (box);
}

static void
highlight (Places *self)
{
  GFile *current = file_panel_get_location (self->active);
  gtk_widget_set_visible (self->restore, trash_root (current));
  GtkListBox *groups[] = {self->common, self->bookmarks, self->devices, self->recent};
  for (guint i = 0; i < G_N_ELEMENTS (groups); i++)
    for (GtkWidget *row = gtk_widget_get_first_child (GTK_WIDGET (groups[i]));
         row; row = gtk_widget_get_next_sibling (row))
      {
        GFile *folder = g_object_get_data (G_OBJECT (row), "folder");
        if (folder && current && g_file_equal (current, folder))
          gtk_widget_add_css_class (row, "accent");
        else
          gtk_widget_remove_css_class (row, "accent");
      }
}

void
places_set_active (GtkWidget *places, FilePanel *active)
{
  if (!places || !active)
    return;
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  g_set_object (&self->active, active);
  highlight (self);
}

static void
load_bookmarks (GtkWidget *places)
{
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  gtk_list_box_remove_all (self->bookmarks);
  g_autoptr (GVariant) saved = bookmarks_list ();
  GVariantIter iter;
  g_variant_iter_init (&iter, saved);
  const char *uri, *name;
  while (g_variant_iter_next (&iter, "(&s&s)", &uri, &name))
    {
      g_autoptr (GFile) folder = g_file_new_for_uri (uri);
      add_row (self->bookmarks, name, "user-bookmarks-symbolic", folder, NULL);
    }
  highlight (self);
}

static void
on_loaded (DirectoryModel *model, GtkWidget *places)
{
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  GFile *folder = directory_model_get_location (model);
  highlight (self);
  if (!folder || !g_file_is_native (folder) || directory_model_get_error_message (model))
    return;
  guint index;
  if (g_ptr_array_find_with_equal_func (self->folders, folder, (GEqualFunc) g_file_equal, &index))
    {
      if (!index)
        return;
      g_ptr_array_remove_index (self->folders, index);
    }
  g_ptr_array_insert (self->folders, 0, g_object_ref (folder));
  if (self->folders->len > MAX_RECENT)
    g_ptr_array_remove_index (self->folders, MAX_RECENT);

  gtk_list_box_remove_all (self->recent);
  for (guint i = 0; i < self->folders->len; i++)
    {
      GFile *item = self->folders->pdata[i];
      g_autofree char *title = g_filename_display_basename (g_file_peek_path (item));
      add_row (self->recent, title, "folder-symbolic", item, NULL);
    }
  highlight (self);
}

static void
disconnect_done (GObject *source, GAsyncResult *result, FilePanel *panel, gboolean eject)
{
  g_autoptr (GError) error = NULL;
  if (G_IS_VOLUME (source))
    g_volume_eject_with_operation_finish (G_VOLUME (source), result, &error);
  else if (eject)
    g_mount_eject_with_operation_finish (G_MOUNT (source), result, &error);
  else
    g_mount_unmount_with_operation_finish (G_MOUNT (source), result, &error);

  if (panel_window (panel) && error &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED))
    dialogs_show_message (panel_window (panel), "Cannot disconnect device", error->message);
  g_object_unref (panel);
}

static void
eject_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  disconnect_done (source, result, data, TRUE);
}

static void
unmount_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  disconnect_done (source, result, data, FALSE);
}

static void
disconnect_device (GtkButton *button, Places *self)
{
  GObject *device = g_object_get_data (G_OBJECT (button), "device");
  g_autoptr (GMountOperation) op = gtk_mount_operation_new (panel_window (self->active));
  FilePanel *panel = g_object_ref (self->active);
  if (G_IS_VOLUME (device))
    g_volume_eject_with_operation (G_VOLUME (device), G_MOUNT_UNMOUNT_NONE, op, NULL, eject_ready, panel);
  else if (g_mount_can_eject (G_MOUNT (device)))
    g_mount_eject_with_operation (G_MOUNT (device), G_MOUNT_UNMOUNT_NONE, op, NULL, eject_ready, panel);
  else
    g_mount_unmount_with_operation (G_MOUNT (device), G_MOUNT_UNMOUNT_NONE, op, NULL, unmount_ready, panel);
}

static void
device_button (GtkBox *box, Places *self, GObject *device, gboolean eject)
{
  GtkWidget *button = icon_button ("media-eject-symbolic", eject ? "Eject" : "Unmount");
  g_object_set_data_full (G_OBJECT (button), "device", g_object_ref (device), g_object_unref);
  g_signal_connect (button, "clicked", G_CALLBACK (disconnect_device), self);
  gtk_box_append (box, button);
}

static void
load_devices (GtkWidget *places)
{
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  if (!gtk_widget_get_mapped (places))
    return;
  gtk_list_box_remove_all (self->devices);
  g_autoptr (GFile) root = g_file_new_for_path ("/");
  add_row (self->devices, "File System", "drive-harddisk-symbolic", root, NULL);
  GList *mounts = g_volume_monitor_get_mounts (self->monitor);
  for (GList *l = mounts; l; l = l->next)
    {
      GMount *mount = l->data;
      if (g_mount_is_shadowed (mount))
        continue;
      g_autoptr (GFile) folder = g_mount_get_default_location (mount);
      if (g_file_equal (root, folder) || g_file_has_uri_scheme (folder, "trash") ||
          g_file_has_uri_scheme (folder, "network"))
        continue;
      g_autofree char *name = g_mount_get_name (mount);
      GtkBox *row = add_row (self->devices, name, g_file_is_native (folder)
                             ? "drive-harddisk-symbolic" : "folder-remote-symbolic", folder, NULL);
      if (g_mount_can_eject (mount) || g_mount_can_unmount (mount))
        device_button (row, self, G_OBJECT (mount), g_mount_can_eject (mount));
    }
  g_list_free_full (mounts, g_object_unref);
  GList *volumes = g_volume_monitor_get_volumes (self->monitor);
  for (GList *l = volumes; l; l = l->next)
    {
      GVolume *volume = l->data;
      g_autoptr (GMount) mount = g_volume_get_mount (volume);
      if (mount || !g_volume_can_mount (volume))
        continue;
      g_autofree char *name = g_volume_get_name (volume);
      GtkBox *row = add_row (self->devices, name, "drive-removable-media-symbolic", NULL, volume);
      if (g_volume_can_eject (volume))
        device_button (row, self, G_OBJECT (volume), TRUE);
    }
  g_list_free_full (volumes, g_object_unref);
  highlight (self);
}

static void
test_activate (gpointer data)
{
  g_autoptr (GtkWidget) places = data;
  if (!gtk_widget_get_root (places))
    return;
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  const char *target = g_getenv ("COMMANDER_TEST_PLACE");
  GtkListBox *list = g_str_equal (target, "bookmarks") ? self->bookmarks :
                     g_str_equal (target, "recent") ? self->recent : self->common;
  GtkListBoxRow *row = gtk_list_box_get_row_at_index (list, 0);
  if (row)
    {
      g_print ("TEST-PLACES: open %s\n", target);
      g_signal_emit_by_name (list, "row-activated", row);
    }
}

static void
mount_removed (GVolumeMonitor *monitor G_GNUC_UNUSED, GMount *mount, GtkWidget *places)
{
  /* The mtime poll alone cannot detect removal on backends that don't
   * supply timestamps. Discard stale rows even if the sidebar was hidden. */
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  g_autoptr (GFile) root = g_mount_get_root (mount);
  for (guint i = 0; i < G_N_ELEMENTS (self->models); i++)
    {
      GFile *folder = directory_model_get_location (self->models[i]);
      if (folder && (g_file_equal (folder, root) || g_file_has_prefix (folder, root)))
        directory_model_reload (self->models[i]);
    }
}

static void
mapped (GtkWidget *places)
{
  Places *self = g_object_get_data (G_OBJECT (places), "places");
  if (!self->monitor)
    {
      self->monitor = g_volume_monitor_get ();
      g_signal_connect_object (self->monitor, "mount-removed", G_CALLBACK (mount_removed), places, 0);
      const char *signals[] = { "mount-added", "mount-removed", "mount-changed",
                                "volume-added", "volume-removed", "volume-changed" };
      for (guint i = 0; i < G_N_ELEMENTS (signals); i++)
        g_signal_connect_object (self->monitor, signals[i], G_CALLBACK (load_devices),
                                 places, G_CONNECT_SWAPPED);
    }
  load_devices (places);
  load_bookmarks (places);
  if (g_getenv ("COMMANDER_TEST_KEY") && g_getenv ("COMMANDER_TEST_PLACE"))
    g_idle_add_once (test_activate, g_object_ref (places));
}

GtkWidget *
places_new (FilePanel *a, FilePanel *b)
{
  GtkWidget *places = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (places), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (places, TRUE);
  Places *self = g_new0 (Places, 1);
  self->active = g_object_ref (a);
  self->folders = g_ptr_array_new_with_free_func (g_object_unref);
  g_object_set_data_full (G_OBJECT (places), "places", self, places_free);

  GtkBox *box = GTK_BOX (gtk_box_new (GTK_ORIENTATION_VERTICAL, 0));
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (places), GTK_WIDGET (box));
  self->common = section (box, "Places", "window-close-symbolic", "Hide places", "win.places", self);
  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
  add_row (self->common, "Home", "user-home-symbolic", home, NULL);

  const struct { GUserDirectory id; const char *name; const char *icon; } specials[] = {
    { G_USER_DIRECTORY_DOWNLOAD, "Downloads", "folder-download-symbolic" },
    { G_USER_DIRECTORY_DOCUMENTS, "Documents", "folder-documents-symbolic" },
    { G_USER_DIRECTORY_PICTURES, "Pictures", "folder-pictures-symbolic" },
    { G_USER_DIRECTORY_MUSIC, "Music", "folder-music-symbolic" },
    { G_USER_DIRECTORY_VIDEOS, "Videos", "folder-videos-symbolic" }
  };
  for (guint i = 0; i < G_N_ELEMENTS (specials); i++)
    {
      const char *path = g_get_user_special_dir (specials[i].id);
      if (path && !g_str_equal (path, g_get_home_dir ()))
        {
          g_autoptr (GFile) folder = g_file_new_for_path (path);
          add_row (self->common, specials[i].name, specials[i].icon, folder, NULL);
        }
    }

  g_autoptr (GFile) network = g_file_new_for_uri ("network:///");
  g_autoptr (GFile) trash = g_file_new_for_uri ("trash:///");
  add_row (self->common, "Network", "network-workgroup-symbolic", network, NULL);
  add_row (self->common, "Trash", "user-trash-symbolic", trash, NULL);
  self->restore = gtk_button_new_with_label ("Restore selected");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (self->restore), "win.restore");
  gtk_widget_set_visible (self->restore, FALSE);
  gtk_box_append (box, self->restore);

  self->bookmarks = section (box, "Bookmarks", "document-edit-symbolic",
                             "Manage bookmarks", "win.bookmarks", self);
  self->devices = section (box, "Devices", NULL, NULL, NULL, self);
  self->recent = section (box, "Recent folders", NULL, NULL, NULL, self);
  GSettings *settings = commander_config_settings_for ("bookmarks");
  if (settings)
    g_signal_connect_object (settings, "changed::bookmarks",
                             G_CALLBACK (load_bookmarks), places, G_CONNECT_SWAPPED);
  self->models[0] = g_object_ref (file_panel_get_model (a));
  self->models[1] = g_object_ref (file_panel_get_model (b));
  for (guint i = 0; i < G_N_ELEMENTS (self->models); i++)
    g_signal_connect_object (self->models[i], "loaded", G_CALLBACK (on_loaded), places, 0);
  g_signal_connect (places, "map", G_CALLBACK (mapped), NULL);
  return places;
}

/* Only direct Trash children carry an original path. Keep the listed
 * identity and recheck it on the worker so a stale row cannot pick up a
 * later deletion with the same name. The backend must support a real move. */
typedef struct
{
  FilePanel *panel;
  GPtrArray *entries;
  HistoryEntry *history;
  guint completed;
} Restore;

static gboolean restoring;

gboolean
places_busy (void)
{
  return restoring;
}

static void
restore_free (gpointer data)
{
  Restore *job = data;
  g_object_unref (job->panel);
  g_ptr_array_unref (job->entries);
  g_free (job);
}

static const char *
original_path (GFileInfo *info)
{
  return g_file_info_get_attribute_byte_string (info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH);
}

static gboolean
restore_one (DirEntry *entry, Restore *job, GError **error)
{
  GFile *source = dir_entry_get_file (entry);
  GFileInfo *listed = dir_entry_get_info (entry);
  const char *path = original_path (listed);
  const char *id = g_file_info_get_attribute_string (listed, G_FILE_ATTRIBUTE_ID_FILE);
  if (!id || !path || !g_path_is_absolute (path))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "Cannot verify the original location. Copy this item out of Trash instead.");
      return FALSE;
    }

  g_autoptr (GFileInfo) current = g_file_query_info (
    source, "trash::orig-path,id::file", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
  if (!current)
    return FALSE;
  if (g_strcmp0 (path, original_path (current)) ||
      g_strcmp0 (id, g_file_info_get_attribute_string (current, G_FILE_ATTRIBUTE_ID_FILE)))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "This Trash item changed. Refresh and try again.");
      return FALSE;
    }

  g_autoptr (GFile) target = g_file_new_for_path (path);
  if (!g_file_move (source, target, G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE,
                    NULL, NULL, NULL, error))
    {
      g_autofree char *display = g_file_get_parse_name (target);
      g_prefix_error (error, "Cannot restore “%s”. ", display);
      return FALSE;
    }
  history_record_transfer (&job->history, source, target, TRUE, FALSE);
  return TRUE;
}

static void
restore_worker (GTask *task, gpointer source G_GNUC_UNUSED,
                gpointer data, GCancellable *cancellable G_GNUC_UNUSED)
{
  Restore *job = data;
  g_autoptr (GError) error = NULL;
  for (; job->completed < job->entries->len; job->completed++)
    if (!restore_one (job->entries->pdata[job->completed], job, &error))
      {
        g_task_return_error (task, g_steal_pointer (&error));
        return;
      }
  g_task_return_boolean (task, TRUE);
}

static void
restore_done (GObject *object, GAsyncResult *result, gpointer data G_GNUC_UNUSED)
{
  FilePanel *panel = FILE_PANEL (object);
  GtkWindow *window = panel_window (panel);
  restoring = FALSE;
  Restore *job = g_task_get_task_data (G_TASK (result));
  g_autoptr (GError) error = NULL;
  g_task_propagate_boolean (G_TASK (result), &error);
  if (job->history)
    history_finish (window, job->history, "Restore", NULL, error ? "Partially restored" : NULL);
  if (!window)
    return;
  if (trash_root (file_panel_get_location (panel)))
    directory_model_reload (file_panel_get_model (panel));
  g_autofree char *summary = g_strdup_printf ("Restored %u of %u", job->completed, job->entries->len);
  if (error)
    dialogs_show_message (window, summary, error->message);
  else
    dialogs_toast (GTK_WIDGET (window), summary);
}

static void
restore_confirmed (gboolean accepted, gpointer data)
{
  Restore *job = data;
  if (!accepted || !panel_window (job->panel) || restoring || history_busy ())
    {
      if (accepted && panel_window (job->panel))
        file_panel_show_message (job->panel, "Wait for the current operation to finish.");
      restore_free (job);
      return;
    }
  restoring = TRUE;
  g_autoptr (GTask) task = g_task_new (job->panel, NULL, restore_done, NULL);
  g_task_set_task_data (task, job, restore_free);
  g_task_run_in_thread (task, restore_worker);
}

void
places_restore (FilePanel *panel)
{
  if (!trash_root (file_panel_get_location (panel)) || !file_panel_count_selected (panel))
    {
      file_panel_show_message (panel, "Select items at the top level of Trash to restore them.");
      return;
    }
  Restore *job = g_new0 (Restore, 1);
  job->panel = g_object_ref (panel);
  job->entries = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (file_panel_get_selection (panel));
  GtkBitsetIter iter;
  guint pos;
  for (gboolean more = gtk_bitset_iter_init_first (&iter, selected, &pos); more;
       more = gtk_bitset_iter_next (&iter, &pos))
    {
      DirEntry *entry = directory_model_get_entry_at (file_panel_get_model (panel), pos);
      if (entry && !dir_entry_is_parent (entry))
        g_ptr_array_add (job->entries, g_object_ref (entry));
    }
  g_autofree char *heading = g_strdup_printf ("Restore %u item%s from Trash?", job->entries->len,
                                             job->entries->len == 1 ? "" : "s");
  const char *path = job->entries->len == 1 ? original_path (dir_entry_get_info (job->entries->pdata[0])) : NULL;
  g_autofree char *display = path ? g_filename_display_name (path) : NULL;
  g_autofree char *body = g_strdup_printf ("Restore to %s. Existing files will be kept.",
                                          display ? display : "the original locations");
  dialogs_confirm (panel_window (panel), heading, body, FALSE, "Restore", restore_confirmed, job);
}
