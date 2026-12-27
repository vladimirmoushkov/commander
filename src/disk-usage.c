#include "disk-usage.h"
#include "dialogs.h"

#define NOFOLLOW G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS
#define ATTRS "standard::name,standard::type,standard::is-symlink,standard::allocated-size," \
              "standard::size,id::file,id::filesystem"
#define MAX_ENTRIES 250000
#define MAX_DEPTH 128
#define PAGE_SIZE 80

void
disk_usage_free (UsageEntry *entry)
{
  g_clear_pointer (&entry->children, g_ptr_array_unref);
  g_free (entry->name);
  g_free (entry);
}

static int
compare_entries (gconstpointer a, gconstpointer b)
{
  const UsageEntry *left = *(UsageEntry *const *) a, *right = *(UsageEntry *const *) b;
  if (left->bytes != right->bytes)
    return left->bytes > right->bytes ? -1 : 1;
  return strcmp (left->name, right->name);
}

typedef struct
{
  const char *filesystem;
  GHashTable *ids;
  guint count;
  gint *progress;
  GCancellable *cancel;
} Scan;

/* Account only for regular file data. Do not descend into links or other
 * filesystems, and count only one directory entry per physical file. */
static gboolean
scan_folder (Scan *scan, UsageEntry *entry, GFile *dir, guint depth, GError **error)
{
  entry->children = g_ptr_array_new_with_free_func ((GDestroyNotify) disk_usage_free);
  if (depth >= MAX_DEPTH)
    {
      entry->limited = TRUE;
      return TRUE;
    }
  g_autoptr(GError) local = NULL;
  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    dir, ATTRS, NOFOLLOW, scan->cancel, &local);
  GFileInfo *info;
  GFile *file;
  while (en && g_file_enumerator_iterate (en, &info, &file, scan->cancel, &local) && file)
    {
      if (++scan->count > MAX_ENTRIES)
        {
          entry->limited = TRUE;
          break;
        }
      if (scan->progress)
        g_atomic_int_set (scan->progress, scan->count);
      GFileType type = g_file_info_get_file_type (info);
      if (g_file_info_get_is_symlink (info) ||
          (type != G_FILE_TYPE_REGULAR && type != G_FILE_TYPE_DIRECTORY))
        continue;
      const char *fs = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM);
      if (fs && scan->filesystem && !g_str_equal (fs, scan->filesystem))
        continue;
      const char *id = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILE);
      if (id && !g_hash_table_add (scan->ids, g_strdup (id)))
        continue;

      UsageEntry *item = g_new0 (UsageEntry, 1);
      item->name = g_strdup (g_file_info_get_name (info));
      item->parent = entry;
      g_ptr_array_add (entry->children, item);
      if (type == G_FILE_TYPE_DIRECTORY)
        {
          if (!scan_folder (scan, item, file, depth + 1, error))
            return FALSE;
        }
      else if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_ALLOCATED_SIZE))
        item->bytes = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_STANDARD_ALLOCATED_SIZE);
      else if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
        {
          item->bytes = g_file_info_get_size (info);
          item->estimated = TRUE;
        }
      else
        item->skipped = 1;

      entry->bytes += item->bytes;
      entry->estimated |= item->estimated;
      entry->limited |= item->limited;
      entry->skipped += item->skipped;
      if (scan->count > MAX_ENTRIES)
        break;
    }
  if (g_cancellable_set_error_if_cancelled (scan->cancel, error))
    return FALSE;
  if (local)
    {
      if (!entry->parent)
        {
          g_propagate_error (error, g_steal_pointer (&local));
          return FALSE;
        }
      entry->skipped++;
    }
  g_ptr_array_sort (entry->children, compare_entries);
  return TRUE;
}

UsageEntry *
disk_usage_scan (GFile *folder, gint *progress, GCancellable *cancel, GError **error)
{
  g_autoptr(GFileInfo) info = g_file_query_info (folder, ATTRS, NOFOLLOW, cancel, error);
  if (!info)
    return NULL;
  if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY || g_file_info_get_is_symlink (info))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                           "Open the original folder to analyze disk usage.");
      return NULL;
    }
  g_autoptr(GHashTable) ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  const char *id = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILE);
  if (id)
    g_hash_table_add (ids, g_strdup (id));
  Scan scan = { g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM),
                ids, 0, progress, cancel };
  g_autoptr(UsageEntry) root = g_new0 (UsageEntry, 1);
  root->name = g_file_get_basename (folder);
  if (!scan_folder (&scan, root, folder, 0, error))
    return NULL;
  return g_steal_pointer (&root);
}

typedef struct
{
  GFile *folder;
  gint progress;
  GWeakRef dialog;
} Request;

typedef struct
{
  FilePanel *panel;
  AdwDialog *dialog;
  GtkWidget *path, *summary, *list, *up, *open, *footer, *spinner, *more, *scroll;
  GTask *task;
  guint timer, visible;
  UsageEntry *tree, *current;
} Usage;

static void
request_free (gpointer data)
{
  Request *request = data;
  g_object_unref (request->folder);
  g_weak_ref_clear (&request->dialog);
  g_free (request);
}

static void
scan_worker (GTask *task, gpointer unused G_GNUC_UNUSED, gpointer data, GCancellable *cancel)
{
  Request *request = data;
  g_autoptr(GError) error = NULL;
  UsageEntry *tree = disk_usage_scan (request->folder, &request->progress, cancel, &error);
  if (tree)
    g_task_return_pointer (task, tree, (GDestroyNotify) disk_usage_free);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
stop_scan (Usage *usage)
{
  g_clear_handle_id (&usage->timer, g_source_remove);
  g_cancellable_cancel (g_task_get_cancellable (usage->task));
}

static void
usage_free (gpointer data)
{
  Usage *usage = data;
  stop_scan (usage);
  g_object_unref (usage->task);
  g_object_unref (usage->panel);
  g_clear_pointer (&usage->tree, disk_usage_free);
  g_free (usage);
}

static gboolean
update_progress (gpointer data)
{
  Usage *usage = data;
  Request *request = g_task_get_task_data (usage->task);
  g_autofree char *message = g_strdup_printf ("Scanning… %d entries", g_atomic_int_get (&request->progress));
  gtk_label_set_text (GTK_LABEL (usage->summary), message);
  return G_SOURCE_CONTINUE;
}

static GFile *
folder_for (Usage *usage, UsageEntry *entry)
{
  if (!entry->parent)
    {
      Request *request = g_task_get_task_data (usage->task);
      return g_object_ref (request->folder);
    }
  g_autoptr(GFile) parent = folder_for (usage, entry->parent);
  return g_file_get_child (parent, entry->name);
}

static void
open_folder (Usage *usage)
{
  if (!usage->current || !gtk_widget_get_root (GTK_WIDGET (usage->panel)))
    return;
  g_autoptr(GFile) folder = folder_for (usage, usage->current);
  file_panel_new_tab (usage->panel, folder);
  adw_dialog_close (usage->dialog);
}

static GtkWidget *
usage_row (UsageEntry *item)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  GtkWidget *icon = gtk_image_new_from_icon_name (item->children ? "folder-symbolic" :
                                                 "text-x-generic-symbolic");
  gtk_box_append (GTK_BOX (box), icon);
  GtkWidget *column = gtk_box_new (GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_hexpand (column, TRUE);
  gtk_box_append (GTK_BOX (box), column);
  g_autofree char *name = g_filename_display_name (item->name);
  GtkWidget *label = gtk_label_new (name);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_single_line_mode (GTK_LABEL (label), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (label);
  gtk_box_append (GTK_BOX (column), label);
  double fraction = item->parent->bytes ? (double) item->bytes / item->parent->bytes : 0;
  GtkWidget *bar = gtk_progress_bar_new ();
  gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (bar), fraction);
  gtk_box_append (GTK_BOX (column), bar);
  g_autofree char *size = g_format_size (item->bytes);
  g_autofree char *detail = g_strdup_printf ("%s%s   %.1f%%",
      item->limited || item->skipped ? "≥ " : "", size, fraction * 100);
  gtk_box_append (GTK_BOX (box), gtk_label_new (detail));
  gtk_box_append (GTK_BOX (box), gtk_image_new_from_icon_name (
    item->children ? "go-next-symbolic" : "folder-open-symbolic"));
  gtk_widget_set_margin_start (box, 10);
  gtk_widget_set_margin_end (box, 10);
  gtk_widget_set_margin_top (box, 6);
  gtk_widget_set_margin_bottom (box, 6);
  GtkWidget *row = gtk_list_box_row_new ();
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), box);
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
  const char *action = item->children ? "Inspect this folder" : "Show file in containing folder";
  gtk_widget_set_tooltip_text (row, action);
  gtk_accessible_update_property (GTK_ACCESSIBLE (row), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, action, -1);
  return row;
}

static void
show_page (Usage *usage)
{
  GPtrArray *items = usage->current->children;
  guint end = MIN (items->len, usage->visible + PAGE_SIZE);
  for (; usage->visible < end; usage->visible++)
    gtk_list_box_append (GTK_LIST_BOX (usage->list), usage_row (g_ptr_array_index (items, usage->visible)));
  gtk_widget_set_visible (usage->more, usage->visible < items->len);
}

static void
show_folder (Usage *usage, UsageEntry *entry)
{
  usage->current = entry;
  usage->visible = 0;
  g_autoptr(GFile) folder = folder_for (usage, entry);
  g_autofree char *path = g_file_get_parse_name (folder);
  gtk_label_set_text (GTK_LABEL (usage->path), path);
  g_autofree char *size = g_format_size (entry->bytes);
  g_autoptr(GString) summary = g_string_new (size);
  g_string_append_printf (summary, " %s · %u item%s",
                          entry->estimated ? "estimated" : "on disk", entry->children->len,
                          entry->children->len == 1 ? "" : "s");
  if (entry->skipped)
    g_string_append_printf (summary, " · %u unreadable", entry->skipped);
  if (entry->limited)
    g_string_append (summary, " · Scan limit reached");
  gtk_label_set_text (GTK_LABEL (usage->summary), summary->str);
  gtk_widget_set_sensitive (usage->up, entry->parent != NULL);
  gtk_widget_set_visible (usage->footer, TRUE);
  gtk_widget_grab_focus (entry->parent ? usage->up : usage->open);
  gtk_list_box_remove_all (GTK_LIST_BOX (usage->list));
  show_page (usage);
  gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (
    GTK_SCROLLED_WINDOW (usage->scroll)), 0);
  gtk_widget_set_visible (usage->scroll, TRUE);
}

static void
drill_down (GtkListBox *box G_GNUC_UNUSED, GtkListBoxRow *row, Usage *usage)
{
  guint index = gtk_list_box_row_get_index (row);
  UsageEntry *entry = g_ptr_array_index (usage->current->children, index);
  if (entry->children)
    show_folder (usage, entry);
  else if (gtk_widget_get_root (GTK_WIDGET (usage->panel)))
    {
      g_autoptr(GFile) folder = folder_for (usage, usage->current);
      g_autoptr(GFile) file = g_file_get_child (folder, entry->name);
      file_panel_reveal (usage->panel, file);
      adw_dialog_close (usage->dialog);
    }
}

static void
go_up (Usage *usage)
{
  if (usage->current && usage->current->parent)
    show_folder (usage, usage->current->parent);
}

static void
scan_done (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer unused G_GNUC_UNUSED)
{
  GTask *task = G_TASK (result);
  Request *request = g_task_get_task_data (task);
  g_autoptr(AdwDialog) dialog = g_weak_ref_get (&request->dialog);
  if (!dialog || g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    return;
  Usage *usage = g_object_get_data (G_OBJECT (dialog), "usage");
  g_clear_handle_id (&usage->timer, g_source_remove);
  gtk_widget_set_visible (usage->spinner, FALSE);
  g_autoptr(GError) error = NULL;
  usage->tree = g_task_propagate_pointer (task, &error);
  if (usage->tree)
    show_folder (usage, usage->tree);
  else
    gtk_label_set_text (GTK_LABEL (usage->summary), error->message);
}

void
disk_usage_show (FilePanel *panel)
{
  GFile *folder = file_panel_get_location (panel);
  if (!folder)
    return;
  Usage *usage = g_new0 (Usage, 1);
  usage->panel = g_object_ref (panel);
  AdwDialog *dialog = usage->dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Disk usage");
  adw_dialog_set_content_width (dialog, 600);
  adw_dialog_set_content_height (dialog, 550);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  usage->task = g_task_new (NULL, cancel, scan_done, NULL);
  Request *request = g_new0 (Request, 1);
  request->folder = g_object_ref (folder);
  g_weak_ref_init (&request->dialog, dialog);
  g_task_set_task_data (usage->task, request, request_free);
  g_object_set_data_full (G_OBJECT (dialog), "usage", usage, usage_free);
  g_signal_connect_swapped (dialog, "closed", G_CALLBACK (stop_scan), usage);

  GtkWidget *toolbar = adw_toolbar_view_new ();
  GtkWidget *header = adw_header_bar_new ();
  usage->up = gtk_button_new_from_icon_name ("go-up-symbolic");
  gtk_widget_set_tooltip_text (usage->up, "Parent folder");
  gtk_accessible_update_property (GTK_ACCESSIBLE (usage->up), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  "Parent folder", -1);
  gtk_widget_set_sensitive (usage->up, FALSE);
  g_signal_connect_swapped (usage->up, "clicked", G_CALLBACK (go_up), usage);
  adw_header_bar_pack_start (ADW_HEADER_BAR (header), usage->up);
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start (box, 12);
  gtk_widget_set_margin_end (box, 12);
  gtk_widget_set_margin_bottom (box, 12);
  g_autofree char *path = g_file_get_parse_name (folder);
  usage->path = gtk_label_new (path);
  gtk_label_set_ellipsize (GTK_LABEL (usage->path), PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (usage->path);
  gtk_box_append (GTK_BOX (box), usage->path);
  usage->summary = gtk_label_new ("Scanning…");
  gtk_label_set_wrap (GTK_LABEL (usage->summary), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (usage->summary), PANGO_WRAP_WORD_CHAR);
  gtk_widget_add_css_class (usage->summary, "heading");
  gtk_box_append (GTK_BOX (box), usage->summary);
  usage->spinner = gtk_spinner_new ();
  gtk_spinner_start (GTK_SPINNER (usage->spinner));
  gtk_box_append (GTK_BOX (box), usage->spinner);
  GtkWidget *scroll = usage->scroll = gtk_scrolled_window_new ();
  gtk_widget_set_visible (scroll, FALSE);
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  usage->list = gtk_list_box_new ();
  gtk_list_box_set_placeholder (GTK_LIST_BOX (usage->list), gtk_label_new ("No files to display"));
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (usage->list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (usage->list, "boxed-list");
  g_signal_connect (usage->list, "row-activated", G_CALLBACK (drill_down), usage);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), usage->list);
  gtk_box_append (GTK_BOX (box), scroll);
  usage->footer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_visible (usage->footer, FALSE);
  gtk_box_append (GTK_BOX (box), usage->footer);
  GtkWidget *hint = gtk_label_new ("Includes hidden files. Each file counts once. "
                                   "Symbolic links and other filesystems are excluded.");
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_widget_add_css_class (hint, "dim-label");
  gtk_widget_add_css_class (hint, "caption");
  gtk_box_append (GTK_BOX (usage->footer), hint);
  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign (buttons, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (usage->footer), buttons);
  usage->more = gtk_button_new_with_mnemonic ("Show _more");
  g_signal_connect_swapped (usage->more, "clicked", G_CALLBACK (show_page), usage);
  gtk_box_append (GTK_BOX (buttons), usage->more);
  usage->open = gtk_button_new_with_mnemonic ("_Open folder in tab");
  g_signal_connect_swapped (usage->open, "clicked", G_CALLBACK (open_folder), usage);
  gtk_widget_add_css_class (usage->open, "suggested-action");
  gtk_box_append (GTK_BOX (buttons), usage->open);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), box);
  adw_dialog_set_child (dialog, toolbar);
  adw_dialog_present (dialog, GTK_WIDGET (panel));
  usage->timer = g_timeout_add (200, update_progress, usage);
  g_task_run_in_thread (usage->task, scan_worker);
}
