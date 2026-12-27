#include "archives.h"

#include "archive-engine.h"
#include "dialogs.h"
#include "operation-history.h"
#include "operations.h"

#include <stdlib.h>

typedef enum { BROWSE, EXTRACT, ADD } Action;

typedef struct
{
  AdwDialog *dialog;
  GtkWindow *window;
  FilePanel *active, *other;
  GtkWidget *path, *up, *list, *status, *extract, *add, *stop, *select_all;
  GtkMultiSelection *rows;
  GFile *file, *destination;
  char *folder;
  ArchiveIndex *index;
  GList *incoming;
  gboolean testing;

  /* A single task owns access to these until its main-thread callback. */
  GCancellable *cancel;
  Action action;
  GHashTable *selection;
  GFile *backup, *stage, *extract_destination;
  ArchiveIndex *updated;
  HistoryEntry *history;
} Browser;

static guint active_jobs;

guint
archives_active_jobs (void)
{
  return active_jobs;
}

gboolean
archives_support_file (GFile *file)
{
  static const char *extensions[] = {
    ".zip", ".tar", ".gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2",
    ".tar.zst", ".tzst", ".7z", ".rar", ".cpio", ".iso"
  };
  g_autofree char *base = g_file_get_basename (file);
  if (!base)
    return FALSE;
  g_autofree char *name = g_ascii_strdown (base, -1);
  for (guint i = 0; i < G_N_ELEMENTS (extensions); i++)
    if (g_str_has_suffix (name, extensions[i]))
      return TRUE;
  return FALSE;
}

static void
browser_free (gpointer data)
{
  Browser *b = data;
  g_object_unref (b->active);
  g_object_unref (b->other);
  g_object_unref (b->file);
  g_clear_object (&b->destination);
  g_list_free_full (b->incoming, g_object_unref);
  g_free (b->folder);
  g_clear_pointer (&b->index, archive_index_free);
  g_free (b);
}

static void
status (Browser *b, const char *message)
{
  gtk_label_set_text (GTK_LABEL (b->status), message);
  if (b->testing)
    g_print ("TEST-ARCHIVE: %s\n", message);
}

static char *
row_path (Browser *b, const char *name)
{
  return *b->folder ? g_build_filename (b->folder, name, NULL) : g_strdup (name);
}

static ArchiveItem *
row_item (Browser *b, const char *name)
{
  g_autofree char *path = row_path (b, name);
  return g_hash_table_lookup (b->index->items, path);
}

static void
setup_row (GtkListItemFactory *factory G_GNUC_UNUSED, GtkListItem *item,
           Browser *b G_GNUC_UNUSED)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_margin_top (box, 8);
  gtk_widget_set_margin_bottom (box, 8);
  gtk_widget_set_margin_start (box, 12);
  gtk_widget_set_margin_end (box, 12);
  GtkWidget *name = gtk_label_new ("");
  gtk_label_set_ellipsize (GTK_LABEL (name), PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (name);
  gtk_label_set_xalign (GTK_LABEL (name), 0);
  gtk_widget_set_hexpand (name, TRUE);
  GtkWidget *detail = gtk_label_new ("");
  gtk_widget_add_css_class (detail, "dim-label");
  gtk_box_append (GTK_BOX (box), gtk_image_new ());
  gtk_box_append (GTK_BOX (box), name);
  gtk_box_append (GTK_BOX (box), detail);
  gtk_list_item_set_child (item, box);
}

static void
bind_row (GtkListItemFactory *factory G_GNUC_UNUSED, GtkListItem *item, Browser *b)
{
  const char *name = gtk_string_object_get_string (gtk_list_item_get_item (item));
  ArchiveItem *member = row_item (b, name);
  GtkWidget *box = gtk_list_item_get_child (item);
  GtkWidget *icon = gtk_widget_get_first_child (box);
  gtk_image_set_from_icon_name (GTK_IMAGE (icon), member->directory
                                ? "folder-symbolic" : "text-x-generic-symbolic");
  gtk_label_set_text (GTK_LABEL (gtk_widget_get_next_sibling (icon)), name);
  g_autofree char *size = member->directory ? NULL : g_format_size (member->size);
  gtk_label_set_text (GTK_LABEL (gtk_widget_get_last_child (box)), size ? size : "Folder  ›");
}

static void
update_controls (Browser *b)
{
  gboolean idle = b->cancel == NULL;
  gboolean ready = idle && b->index;
  g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection (GTK_SELECTION_MODEL (b->rows));
  gtk_widget_set_sensitive (b->up, ready && *b->folder);
  gtk_widget_set_sensitive (b->list, ready);
  gtk_widget_set_sensitive (b->extract, ready && b->destination && !gtk_bitset_is_empty (selected));
  gtk_widget_set_sensitive (b->select_all, ready && g_list_model_get_n_items (G_LIST_MODEL (b->rows)));
  gtk_widget_set_sensitive (b->add, ready && b->index->writable_format && b->incoming);
  gtk_widget_set_visible (b->stop, !idle);
  adw_dialog_set_can_close (b->dialog, idle);
}

static gint
compare_names (gconstpointer left, gconstpointer right)
{
  return g_utf8_collate (*(const char *const *) left, *(const char *const *) right);
}

static void
open_folder (Browser *b, char *folder)
{
  gtk_multi_selection_set_model (b->rows, NULL);
  g_free (b->folder);
  b->folder = folder;
  g_autofree char *display = g_strconcat ("/", folder, NULL);
  gtk_label_set_text (GTK_LABEL (b->path), display);
  g_autoptr(GPtrArray) dirs = g_ptr_array_new ();
  g_autoptr(GPtrArray) files = g_ptr_array_new ();
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, b->index->items);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      const char *path = key;
      const char *slash = strrchr (path, '/');
      if (slash ? (gsize) (slash - path) != strlen (folder) || !g_str_has_prefix (path, folder)
                : *folder != 0)
        continue;
      ArchiveItem *item = value;
      g_ptr_array_add (item->directory ? dirs : files, (gpointer) (slash ? slash + 1 : path));
    }
  g_ptr_array_sort (dirs, compare_names);
  g_ptr_array_sort (files, compare_names);
  g_ptr_array_extend (dirs, files, NULL, NULL);
  guint count = dirs->len;
  g_ptr_array_add (dirs, NULL);
  g_autoptr(GtkStringList) names = gtk_string_list_new ((const char *const *) dirs->pdata);
  gtk_multi_selection_set_model (b->rows, G_LIST_MODEL (names));
  if (count)
    gtk_list_view_scroll_to (GTK_LIST_VIEW (b->list), 0, GTK_LIST_SCROLL_NONE, NULL);
  if (b->testing)
    for (guint i = 0; i < count; i++)
      g_print ("TEST-MEMBER: %s%s%s\n", folder, *folder ? "/" : "", gtk_string_list_get_string (names, i));
  g_autoptr(GString) summary = g_string_new (NULL);
  g_string_append_printf (summary, "%u %s", count, count == 1 ? "item" : "items");
  if (b->index->skipped)
    g_string_append_printf (summary, " · Omitted %u %s (links, special or encrypted files)",
                            b->index->skipped, b->index->skipped == 1 ? "entry" : "entries");
  if (!b->index->writable_format)
    g_string_append (summary, " · Read only");
  else if (!b->incoming)
    g_string_append (summary, " · Select files in the other pane before opening to add them.");
  status (b, summary->str);
  update_controls (b);
}

static void
activate_row (GtkListView *list G_GNUC_UNUSED, guint pos, Browser *b)
{
  if (b->cancel || !b->index)
    return;
  g_autoptr(GtkStringObject) row = g_list_model_get_item (G_LIST_MODEL (b->rows), pos);
  const char *name = gtk_string_object_get_string (row);
  if (row_item (b, name)->directory)
    open_folder (b, row_path (b, name));
  else
    gtk_selection_model_select_item (GTK_SELECTION_MODEL (b->rows), pos, TRUE);
}

static void
go_up (Browser *b)
{
  char *parent = strrchr (b->folder, '/') ? g_path_get_dirname (b->folder) : g_strdup ("");
  open_folder (b, parent);
}

/* Resolve local aliases on the worker before checking for self-extraction.
 * Queue the resolved destination so a symlink change during staging cannot
 * redirect the extraction back onto the open archive. */
static GFile *
extract_destination (Browser *b, GError **error)
{
  if (!g_file_is_native (b->destination))
    return g_object_ref (b->destination);
  g_autofree char *archive_path = realpath (g_file_peek_path (b->file), NULL);
  g_autofree char *directory_path = realpath (g_file_peek_path (b->destination), NULL);
  if (!archive_path || !directory_path)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Cannot resolve the archive or destination folder. Reopen the archive.");
      return NULL;
    }

  g_autoptr(GFile) archive = g_file_new_for_path (archive_path);
  g_autoptr(GFile) directory = g_file_new_for_path (directory_path);
  g_autofree char *relative = g_file_get_relative_path (directory, archive);
  if (relative)
    {
      char *slash = strchr (relative, '/');
      if (slash)
        *slash = '\0';
      if (g_hash_table_contains (b->selection, relative))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                               "Choose another destination to avoid overwriting the archive.");
          return NULL;
        }
    }
  return g_steal_pointer (&directory);
}

static void
worker (GTask *task, gpointer source G_GNUC_UNUSED, gpointer data, GCancellable *cancel)
{
  Browser *b = data;
  g_autoptr(GError) error = NULL;
  if (b->action == BROWSE)
    b->updated = archive_index_read (b->file, cancel, &error);
  else if (b->action == EXTRACT)
    {
      b->extract_destination = extract_destination (b, &error);
      if (b->extract_destination)
        b->stage = archive_extract_selection (b->file, b->index, b->folder, b->selection,
                                              cancel, &error);
    }
  else
    {
      b->updated = archive_add_files (b->file, b->index, b->folder, b->incoming,
                                      &b->backup, cancel, &error);
      if (b->updated)
        history_record_transfer (&b->history, NULL, b->file, FALSE, TRUE);
    }
  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE);
}

static void test_action (Browser *b);

static void
finished (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
  Browser *b = data;
  active_jobs--;
  g_autoptr(GError) error = NULL;
  gboolean ok = g_task_propagate_boolean (G_TASK (result), &error);
  g_clear_object (&b->cancel);
  if (!ok)
    {
      status (b, error->message);
      update_controls (b);
    }
  else if (b->action == EXTRACT)
    {
      GList *files = NULL;
      GHashTableIter iter;
      gpointer key;
      g_hash_table_iter_init (&iter, b->selection);
      while (g_hash_table_iter_next (&iter, &key, NULL))
        files = g_list_prepend (files, g_file_get_child (b->stage, key));
      update_controls (b);
      adw_dialog_close (b->dialog);
      operations_import_files (b->other, b->extract_destination, files, b->stage);
      g_clear_object (&b->stage);
    }
  else
    {
      gtk_multi_selection_set_model (b->rows, NULL);
      g_clear_pointer (&b->index, archive_index_free);
      b->index = g_steal_pointer (&b->updated);
      open_folder (b, g_strdup (b->folder));
      if (b->action == ADD)
        {
          g_autofree char *name = g_file_get_parse_name (b->backup);
          g_autofree char *message = g_strdup_printf ("Updated. Original saved as %s", name);
          history_finish (b->window, g_steal_pointer (&b->history), "Update archive",
                          b->file, message);
          status (b, message);
          g_clear_object (&b->backup);
          directory_model_reload (file_panel_get_model (b->active));
        }
      else if (b->testing)
        {
          test_action (b);
          return;
        }
    }
  g_clear_object (&b->extract_destination);
  g_clear_pointer (&b->selection, g_hash_table_unref);
}

static void
start (Browser *b, Action action)
{
  b->action = action;
  b->cancel = g_cancellable_new ();
  active_jobs++;
  status (b, action == BROWSE ? "Reading archive…" :
             action == EXTRACT ? "Preparing files…" : "Updating archive…");
  update_controls (b);
  g_autoptr(GTask) task = g_task_new (b->dialog, b->cancel, finished, b);
  /* A completed publication or private stage must always reach finished(). */
  g_task_set_check_cancellable (task, FALSE);
  g_task_set_task_data (task, b, NULL);
  g_task_run_in_thread (task, worker);
}

static void
stop (Browser *b)
{
  g_cancellable_cancel (b->cancel);
}

static void
extract (Browser *b)
{
  if (b->cancel || !b->destination)
    return;
  b->selection = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GtkSelectionModel *rows = GTK_SELECTION_MODEL (b->rows);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (rows)); i++)
    if (gtk_selection_model_is_selected (rows, i))
      {
        g_autoptr(GtkStringObject) item = g_list_model_get_item (G_LIST_MODEL (rows), i);
        const char *name = gtk_string_object_get_string (item);
        g_hash_table_add (b->selection, g_strdup (name));
      }
  if (!g_hash_table_size (b->selection))
    {
      g_clear_pointer (&b->selection, g_hash_table_unref);
      return;
    }
  start (b, EXTRACT);
}

static void
add_confirmed (gboolean accepted, gpointer data)
{
  AdwDialog *dialog = data;
  Browser *b = g_object_get_data (G_OBJECT (dialog), "archive-browser");
  if (accepted && gtk_widget_get_root (GTK_WIDGET (dialog)))
    start (b, ADD);
  g_object_unref (dialog);
}

static void
add (Browser *b)
{
  if (b->cancel || !b->incoming || !b->index->writable_format)
    return;
  g_autofree char *message = g_strdup_printf (
    "Add %u selected items from the other pane to /%s? Existing entries will not "
    "be overwritten. A .bak copy of the original will remain beside the archive.",
    g_list_length (b->incoming), b->folder);
  dialogs_confirm (b->window, "Update archive?", message, FALSE, "Add",
                   add_confirmed, g_object_ref (b->dialog));
}

static void
test_action (Browser *b)
{
  const char *folder = g_getenv ("COMMANDER_TEST_ARCHIVE_FOLDER");
  const char *extract_name = g_getenv ("COMMANDER_TEST_ARCHIVE_EXTRACT");
  if (folder)
    {
      g_auto(GStrv) parts = g_strsplit (folder, "/", -1);
      for (guint p = 0; parts[p]; p++)
        {
          GtkStringList *names = GTK_STRING_LIST (gtk_multi_selection_get_model (b->rows));
          guint pos = gtk_string_list_find (names, parts[p]);
          if (pos == GTK_INVALID_LIST_POSITION || !row_item (b, parts[p])->directory)
            return;
          activate_row (GTK_LIST_VIEW (b->list), pos, b);
        }
    }
  if (extract_name)
    {
      GtkStringList *names = GTK_STRING_LIST (gtk_multi_selection_get_model (b->rows));
      guint pos = gtk_string_list_find (names, extract_name);
      if (pos != GTK_INVALID_LIST_POSITION)
        {
          gtk_selection_model_select_item (GTK_SELECTION_MODEL (b->rows), pos, TRUE);
          extract (b);
        }
    }
  else if (g_getenv ("COMMANDER_TEST_ARCHIVE_ADD"))
    add (b);
}

void
archives_show_file (FilePanel *active, FilePanel *other, GFile *file)
{
  if (!file || !archives_support_file (file))
    {
      file_panel_show_message (active, "Select a ZIP, TAR, GZ or other supported archive.");
      return;
    }
  Browser *b = g_new0 (Browser, 1);
  b->window = GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (active)));
  b->active = g_object_ref (active);
  b->other = g_object_ref (other);
  b->file = g_object_ref (file);
  b->folder = g_strdup ("");
  b->testing = g_getenv ("COMMANDER_TEST_KEY") && g_getenv ("COMMANDER_TEST_LOG");
  if (!file_panel_is_results (other))
    g_set_object (&b->destination, file_panel_get_location (other));
  if (b->testing && g_getenv ("COMMANDER_TEST_ARCHIVE_ADD"))
    file_panel_select_all (other);
  b->incoming = file_panel_get_selected_files (other);

  AdwDialog *dialog = b->dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (dialog), "archive-browser", b, browser_free);
  g_autofree char *base = g_file_get_basename (file);
  g_autofree char *title = g_filename_display_name (base);
  adw_dialog_set_title (dialog, title);
  adw_dialog_set_content_width (dialog, 640);
  adw_dialog_set_content_height (dialog, 520);
  AdwToolbarView *view = ADW_TOOLBAR_VIEW (adw_toolbar_view_new ());
  adw_toolbar_view_add_top_bar (view, adw_header_bar_new ());
  adw_dialog_set_child (dialog, GTK_WIDGET (view));

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_bottom (box, 16);
  adw_toolbar_view_set_content (view, box);
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append (GTK_BOX (box), bar);
  b->up = gtk_button_new_from_icon_name ("go-up-symbolic");
  gtk_widget_set_tooltip_text (b->up, "Parent folder");
  g_signal_connect_swapped (b->up, "clicked", G_CALLBACK (go_up), b);
  gtk_box_append (GTK_BOX (bar), b->up);
  b->path = gtk_label_new ("/");
  gtk_label_set_xalign (GTK_LABEL (b->path), 0);
  gtk_widget_add_css_class (b->path, "heading");
  gtk_widget_set_hexpand (b->path, TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (b->path), PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (b->path);
  gtk_box_append (GTK_BOX (bar), b->path);
  b->select_all = gtk_button_new_with_label ("Select all");
  gtk_box_append (GTK_BOX (bar), b->select_all);
  b->stop = gtk_button_new_with_label ("Stop");
  g_signal_connect_swapped (b->stop, "clicked", G_CALLBACK (stop), b);
  gtk_box_append (GTK_BOX (bar), b->stop);

  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (factory, "setup", G_CALLBACK (setup_row), b);
  g_signal_connect (factory, "bind", G_CALLBACK (bind_row), b);
  b->rows = gtk_multi_selection_new (NULL);
  g_signal_connect_swapped (b->rows, "selection-changed", G_CALLBACK (update_controls), b);
  g_signal_connect_swapped (b->select_all, "clicked",
                            G_CALLBACK (gtk_selection_model_select_all), b->rows);
  b->list = gtk_list_view_new (GTK_SELECTION_MODEL (b->rows), factory);
  g_signal_connect (b->list, "activate", G_CALLBACK (activate_row), b);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), b->list);
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_box_append (GTK_BOX (box), scroll);

  b->status = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (b->status), 0);
  gtk_label_set_wrap (GTK_LABEL (b->status), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (b->status), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_lines (GTK_LABEL (b->status), 3);
  gtk_label_set_ellipsize (GTK_LABEL (b->status), PANGO_ELLIPSIZE_END);
  gtk_box_append (GTK_BOX (box), b->status);
  GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append (GTK_BOX (box), actions);
  g_autofree char *label = b->incoming
    ? g_strdup_printf ("Add from other pane (%u)", g_list_length (b->incoming))
    : g_strdup ("Add from other pane");
  b->add = gtk_button_new_with_label (label);
  g_signal_connect_swapped (b->add, "clicked", G_CALLBACK (add), b);
  gtk_box_append (GTK_BOX (actions), b->add);
  b->extract = gtk_button_new_with_label ("Extract to other pane");
  gtk_widget_add_css_class (b->extract, "suggested-action");
  gtk_widget_set_hexpand (b->extract, TRUE);
  gtk_widget_set_halign (b->extract, GTK_ALIGN_END);
  if (b->destination)
    {
      g_autofree char *dest = g_file_get_parse_name (b->destination);
      gtk_widget_set_tooltip_text (b->extract, dest);
    }
  g_signal_connect_swapped (b->extract, "clicked", G_CALLBACK (extract), b);
  gtk_box_append (GTK_BOX (actions), b->extract);
  start (b, BROWSE);
  adw_dialog_present (dialog, GTK_WIDGET (active));
}

void
archives_show (FilePanel *active, FilePanel *other)
{
  DirEntry *entry = file_panel_get_first_selected_entry (active);
  archives_show_file (active, other, entry ? dir_entry_get_file (entry) : NULL);
}
