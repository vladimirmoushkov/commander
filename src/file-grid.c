#include "file-grid.h"
#include "dialogs.h"
#include "thumbnail.h"
#include "config.h"
#include "file-tags.h"

/* Visible cells request thumbnails only for local files. Recycled cells
 * invalidate the previous request, including already completed tasks. */
typedef struct
{
  GFile *file;
  ThumbnailKind kind;
} Thumbnail;

static void
thumbnail_free (gpointer data)
{
  Thumbnail *t = data;
  g_object_unref (t->file);
  g_free (t);
}

/* Keep decoding off the main task pool so large video folders cannot
 * starve searches, opening the viewer, or pending file operations. */
static void
load_thumbnail (gpointer data, gpointer user_data G_GNUC_UNUSED)
{
  g_autoptr(GTask) task = data;
  if (g_task_return_error_if_cancelled (task))
    return;
  Thumbnail *t = g_task_get_task_data (task);
  GdkTexture *texture = thumbnail_load (t->file, t->kind, g_task_get_cancellable (task));
  g_task_return_pointer (task, texture, texture ? g_object_unref : NULL);
}

static void
thumbnail_ready (GObject *image, GAsyncResult *result, gpointer data G_GNUC_UNUSED)
{
  GTask *task = G_TASK (result);
  g_autoptr (GdkTexture) texture = g_task_propagate_pointer (task, NULL);
  if (texture && g_task_get_cancellable (task) == g_object_get_data (image, "request"))
    gtk_image_set_from_paintable (GTK_IMAGE (image), GDK_PAINTABLE (texture));
}

static void
cancel_thumbnail (gpointer data)
{
  g_cancellable_cancel (data);
  g_object_unref (data);
}

static void
thumbnail_request (GtkImage *image, GFile *file, GFileInfo *info)
{
  if (!g_file_is_native (file) || g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR)
    return;
  const char *path = g_file_info_get_attribute_byte_string (info, G_FILE_ATTRIBUTE_THUMBNAIL_PATH);
  gboolean cached = path && g_file_info_get_attribute_boolean (info, G_FILE_ATTRIBUTE_THUMBNAIL_IS_VALID);
  ThumbnailKind kind = cached ? THUMB_IMAGE : thumbnail_kind (info);
  if (kind == THUMB_NONE)
    return;
  static GThreadPool *pool;
  if (!pool)
    pool = g_thread_pool_new (load_thumbnail, NULL, 2, FALSE, NULL);

  Thumbnail *t = g_new0 (Thumbnail, 1);
  t->file = cached ? g_file_new_for_path (path) : g_object_ref (file);
  t->kind = kind;
  GCancellable *cancel = g_cancellable_new ();
  g_object_set_data_full (G_OBJECT (image), "request", cancel, cancel_thumbnail);
  g_autoptr (GTask) task = g_task_new (image, cancel, thumbnail_ready, NULL);
  g_task_set_priority (task, G_PRIORITY_LOW);
  g_task_set_task_data (task, t, thumbnail_free);
  g_thread_pool_push (pool, g_steal_pointer (&task), NULL);
}

static void
size_changed (GSettings *settings, const char *key, GtkImage *image)
{
  g_autofree char *scale = settings ? g_settings_get_string (settings, key) : NULL;
  int pixels = !g_strcmp0 (scale, "large") ? 132 : !g_strcmp0 (scale, "small") ? 64 : 96;
  gtk_widget_set_size_request (GTK_WIDGET (image), pixels, pixels);
  gtk_image_set_pixel_size (image, g_object_get_data (G_OBJECT (image), "parent") ? 32 : pixels);
}

static void
setup_cell (GtkSignalListItemFactory *factory, GtkListItem *item, FilePanel *panel)
{
  gboolean large = g_object_get_data (G_OBJECT (factory), "large") != NULL;
  GtkWidget *box = gtk_box_new (large ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *image = gtk_image_new ();
  GtkWidget *name = gtk_label_new ("");
  gtk_label_set_width_chars (GTK_LABEL (name), large ? 12 : 17);
  gtk_label_set_ellipsize (GTK_LABEL (name), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_xalign (GTK_LABEL (name), large ? 0.5 : 0);
  gtk_widget_set_hexpand (name, TRUE);
  dialogs_enable_overflow_tooltip (name);
  if (large)
    {
      GSettings *settings = commander_config_settings_for ("list-scale");
      if (settings)
        g_signal_connect_object (settings, "changed::list-scale", G_CALLBACK (size_changed), image, 0);
    }
  GtkWidget *labels = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget *context = gtk_label_new ("");
  gtk_label_set_ellipsize (GTK_LABEL (context), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_xalign (GTK_LABEL (context), large ? 0.5 : 0);
  gtk_widget_add_css_class (context, "caption");
  file_tags_setup_caption (item, context);
  dialogs_enable_overflow_tooltip (context);
  gtk_box_append (GTK_BOX (labels), name);
  gtk_box_append (GTK_BOX (labels), context);
  gtk_box_append (GTK_BOX (box), image);
  gtk_box_append (GTK_BOX (box), labels);
  gtk_list_item_set_child (item, box);
  file_panel_setup_grid_cell (panel, item, box);
}

static void
bind_cell (GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data G_GNUC_UNUSED)
{
  GtkWidget *box = gtk_list_item_get_child (item);
  GtkImage *image = GTK_IMAGE (gtk_widget_get_first_child (box));
  DirEntry *entry = gtk_list_item_get_item (item);
  if (g_object_get_data (G_OBJECT (factory), "large"))
    {
      g_object_set_data (G_OBJECT (image), "parent", GINT_TO_POINTER (dir_entry_is_parent (entry)));
      size_changed (commander_config_settings_for ("list-scale"), "list-scale", image);
    }
  GtkWidget *labels = gtk_widget_get_last_child (box);
  gtk_label_set_text (GTK_LABEL (gtk_widget_get_first_child (labels)), dir_entry_get_display_name (entry));
  if (dir_entry_is_parent (entry))
    {
      gtk_image_set_from_icon_name (image, "go-up-symbolic");
      return;
    }
  GFileInfo *info = dir_entry_get_info (entry);
  const char *type = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
  g_autoptr (GIcon) icon = type ? g_content_type_get_icon (type) : NULL;
  if (icon)
    gtk_image_set_from_gicon (image, icon);
  else
    gtk_image_set_from_icon_name (image, g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY
                                         ? "folder-symbolic" : "text-x-generic-symbolic");
  if (g_object_get_data (G_OBJECT (factory), "large"))
    thumbnail_request (image, dir_entry_get_file (entry), info);
}

static void
unbind_cell (GtkSignalListItemFactory *factory G_GNUC_UNUSED, GtkListItem *item, gpointer data G_GNUC_UNUSED)
{
  GtkWidget *image = gtk_widget_get_first_child (gtk_list_item_get_child (item));
  g_object_set_data (G_OBJECT (image), "request", NULL);
  gtk_image_clear (GTK_IMAGE (image));
}

void
file_grid_apply (FilePanel *panel, FileView mode)
{
  GtkWidget *grid = NULL;
  if (mode != VIEW_DETAILS)
    {
      GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
      if (mode == VIEW_THUMBNAILS)
        g_object_set_data (G_OBJECT (factory), "large", GINT_TO_POINTER (1));
      g_signal_connect_object (factory, "setup", G_CALLBACK (setup_cell), panel, 0);
      g_signal_connect (factory, "bind", G_CALLBACK (bind_cell), NULL);
      g_signal_connect (factory, "unbind", G_CALLBACK (unbind_cell), NULL);
      grid = gtk_grid_view_new (g_object_ref (file_panel_get_selection (panel)), factory);
      gtk_grid_view_set_min_columns (GTK_GRID_VIEW (grid), 1);
      gtk_grid_view_set_max_columns (GTK_GRID_VIEW (grid), 16);
      gtk_grid_view_set_enable_rubberband (GTK_GRID_VIEW (grid), TRUE);
    }
  file_panel_set_view (panel, grid);
}
