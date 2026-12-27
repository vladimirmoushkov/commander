#include "duplicates.h"

#include "config.h"
#include "transfer-safety.h"
#include <adwaita.h>

#define MAX_ENTRIES 100000
#define MAX_HITS 500
#define FILE_INFO "standard::name,standard::type,standard::is-symlink,standard::is-hidden," \
                  "standard::size,id::file,etag::value,time::modified,time::modified-usec"
#define NOFOLLOW G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS

typedef struct
{
  GFile *file;
  GFileInfo *info;
} Candidate;

static void
candidate_free (gpointer data)
{
  Candidate *candidate = data;
  g_object_unref (candidate->file);
  g_object_unref (candidate->info);
  g_free (candidate);
}

void
duplicate_results_free (DuplicateResults *out)
{
  g_ptr_array_unref (out->files);
  g_array_unref (out->groups);
  g_free (out);
}

/* Never follow directory links, and count only one name per physical
 * file. A second hard link does not consume another copy's worth of space. */
static gboolean
collect (GFile *root, gboolean hidden, GPtrArray *items, DuplicateResults *out,
         gint *progress, GCancellable *cancel, GError **error)
{
  g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr(GHashTable) ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_ptr_array_add (dirs, g_object_ref (root));
  guint visited = 0;
  while (dirs->len)
    {
      g_autoptr(GFile) dir = g_ptr_array_steal_index_fast (dirs, dirs->len - 1);
      g_autoptr(GError) local = NULL;
      g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
        dir, FILE_INFO, NOFOLLOW, cancel, &local);
      GFileInfo *info;
      GFile *file;
      while (en && g_file_enumerator_iterate (en, &info, &file, cancel, &local) && file)
        {
          if (++visited > MAX_ENTRIES)
            {
              out->limited = TRUE;
              return TRUE;
            }
          if (progress)
            g_atomic_int_set (progress, visited);
          if ((!hidden && g_file_info_get_is_hidden (info)) || g_file_info_get_is_symlink (info))
            continue;
          const char *id = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILE);
          if (id && !g_hash_table_add (ids, g_strdup (id)))
            continue;
          if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
            g_ptr_array_add (dirs, g_object_ref (file));
          else if (g_file_info_get_file_type (info) == G_FILE_TYPE_REGULAR &&
                   g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
            {
              Candidate *candidate = g_new (Candidate, 1);
              candidate->file = g_object_ref (file);
              candidate->info = g_object_ref (info);
              g_ptr_array_add (items, candidate);
            }
        }
      if (local)
        {
          if (g_file_equal (dir, root) || g_error_matches (local, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            {
              g_propagate_error (error, g_steal_pointer (&local));
              return FALSE;
            }
          out->skipped++;
        }
    }
  return TRUE;
}

static gboolean
unchanged (Candidate *item, GCancellable *cancel)
{
  g_autoptr(GFileInfo) now = g_file_query_info (item->file, FILE_INFO, NOFOLLOW, cancel, NULL);
  return now && g_file_info_get_file_type (now) == G_FILE_TYPE_REGULAR &&
    !g_file_info_get_is_symlink (now) &&
    g_file_info_get_size (now) == g_file_info_get_size (item->info) &&
    !g_strcmp0 (g_file_info_get_etag (now), g_file_info_get_etag (item->info)) &&
    !g_strcmp0 (g_file_info_get_attribute_string (now, G_FILE_ATTRIBUTE_ID_FILE),
                g_file_info_get_attribute_string (item->info, G_FILE_ATTRIBUTE_ID_FILE)) &&
    g_file_info_get_attribute_uint64 (now, G_FILE_ATTRIBUTE_TIME_MODIFIED) ==
      g_file_info_get_attribute_uint64 (item->info, G_FILE_ATTRIBUTE_TIME_MODIFIED) &&
    g_file_info_get_attribute_uint32 (now, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC) ==
      g_file_info_get_attribute_uint32 (item->info, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
}

static char *
digest (Candidate *item, GCancellable *cancel)
{
  if (!unchanged (item, cancel))
    return NULL;
  g_autoptr(GFileInputStream) stream = g_file_read (item->file, cancel, NULL);
  if (!stream)
    return NULL;
  g_autoptr(GChecksum) sum = g_checksum_new (G_CHECKSUM_SHA256);
  guint8 buf[65536];
  gssize n;
  while ((n = g_input_stream_read (G_INPUT_STREAM (stream), buf, sizeof buf, cancel, NULL)) > 0)
    g_checksum_update (sum, buf, n);
  return n < 0 ? NULL : g_strdup (g_checksum_get_string (sum));
}

static int
by_size (gconstpointer a, gconstpointer b)
{
  const Candidate *left = *(Candidate *const *) a, *right = *(Candidate *const *) b;
  goffset x = g_file_info_get_size (left->info), y = g_file_info_get_size (right->info);
  if (x != y)
    return x > y ? -1 : 1;
  g_autofree char *l = g_file_get_uri (left->file);
  g_autofree char *r = g_file_get_uri (right->file);
  return strcmp (l, r);
}

static void
append_hit (DuplicateResults *out, Candidate *item, guint id)
{
  g_ptr_array_add (out->files, g_object_ref (item->file));
  g_array_append_val (out->groups, id);
}

DuplicateResults *
duplicates_scan (GFile *root, gboolean hidden, gint *progress, GCancellable *cancel, GError **error)
{
  g_autoptr(DuplicateResults) out = g_new0 (DuplicateResults, 1);
  out->files = g_ptr_array_new_with_free_func (g_object_unref);
  out->groups = g_array_new (FALSE, FALSE, sizeof (guint));
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func (candidate_free);
  if (!collect (root, hidden, items, out, progress, cancel, error))
    return NULL;

  /* Read only size collisions, largest first. Hashing narrows the
   * candidates; a byte comparison is required before reporting a match. */
  g_ptr_array_sort (items, by_size);
  for (guint start = 0, end; start < items->len; start = end)
    {
      if (g_cancellable_set_error_if_cancelled (cancel, error))
        return NULL;
      Candidate *item = g_ptr_array_index (items, start);
      goffset size = g_file_info_get_size (item->info);
      end = start + 1;
      while (end < items->len)
        {
          Candidate *next = g_ptr_array_index (items, end);
          if (g_file_info_get_size (next->info) != size)
            break;
          end++;
        }
      if (end == start + 1)
        continue;
      g_autoptr(GHashTable) buckets = g_hash_table_new_full (
        g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_ptr_array_unref);
      g_autoptr(GPtrArray) groups = g_ptr_array_new ();
      for (guint i = start; i < end; i++)
        {
          if (g_cancellable_set_error_if_cancelled (cancel, error))
            return NULL;
          Candidate *candidate = g_ptr_array_index (items, i);
          g_autofree char *hash = digest (candidate, cancel);
          if (!hash)
            {
              out->skipped++;
              continue;
            }
          GPtrArray *bucket = g_hash_table_lookup (buckets, hash);
          if (!bucket)
            {
              bucket = g_ptr_array_new ();
              g_hash_table_insert (buckets, g_steal_pointer (&hash), bucket);
              g_ptr_array_add (groups, bucket);
            }
          g_ptr_array_add (bucket, candidate);
        }
      for (guint i = 0; i < groups->len; i++)
        {
          GPtrArray *bucket = g_ptr_array_index (groups, i);
          guint id = 0;
          Candidate *first = g_ptr_array_index (bucket, 0);
          for (guint j = 1; j < bucket->len; j++)
            {
              if (g_cancellable_set_error_if_cancelled (cancel, error))
                return NULL;
              Candidate *candidate = g_ptr_array_index (bucket, j);
              gboolean equal = FALSE;
              if (!transfer_files_equal (first->file, candidate->file, &equal, cancel, NULL) ||
                  !equal || !unchanged (first, cancel) || !unchanged (candidate, cancel))
                {
                  out->skipped++;
                  continue;
                }
              if (out->files->len + (id ? 1 : 2) > MAX_HITS)
                {
                  out->limited = TRUE;
                  return g_steal_pointer (&out);
                }
              if (!id)
                {
                  id = ++out->n_groups;
                  append_hit (out, first, id);
                }
              append_hit (out, candidate, id);
              out->extra_bytes += size;
            }
        }
    }
  return g_cancellable_set_error_if_cancelled (cancel, error) ? NULL : g_steal_pointer (&out);
}

typedef struct
{
  GFile *root;
  gint progress;
  gboolean hidden;
  GWeakRef dialog;
} Scan;

typedef struct
{
  FilePanel *panel;
  GtkWidget *status, *spinner, *open;
  GTask *task;
  guint tick;
  DuplicateResults *result;
} Finder;

static void
scan_free (gpointer data)
{
  Scan *scan = data;
  g_weak_ref_clear (&scan->dialog);
  g_object_unref (scan->root);
  g_free (scan);
}

static void
scan_worker (GTask *task, gpointer unused G_GNUC_UNUSED, gpointer data, GCancellable *cancel)
{
  Scan *scan = data;
  g_autoptr(GError) error = NULL;
  DuplicateResults *out = duplicates_scan (scan->root, scan->hidden, &scan->progress, cancel, &error);
  if (out)
    g_task_return_pointer (task, out, (GDestroyNotify) duplicate_results_free);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
stop_scan (Finder *finder)
{
  g_clear_handle_id (&finder->tick, g_source_remove);
  g_cancellable_cancel (g_task_get_cancellable (finder->task));
}

static void
finder_free (gpointer data)
{
  Finder *finder = data;
  stop_scan (finder);
  g_object_unref (finder->task);
  g_object_unref (finder->panel);
  g_clear_pointer (&finder->result, duplicate_results_free);
  g_free (finder);
}

static gboolean
update_progress (gpointer data)
{
  Finder *finder = data;
  Scan *scan = g_task_get_task_data (finder->task);
  g_autofree char *message = g_strdup_printf ("Checking contents · %d entries scanned",
                                               g_atomic_int_get (&scan->progress));
  gtk_label_set_text (GTK_LABEL (finder->status), message);
  return G_SOURCE_CONTINUE;
}

static void
open_results (GtkButton *button G_GNUC_UNUSED, AdwDialog *dialog)
{
  Finder *finder = g_object_get_data (G_OBJECT (dialog), "finder");
  Scan *scan = g_task_get_task_data (finder->task);
  DuplicateResults *out = finder->result;
  if (!out || !out->files->len || !gtk_widget_get_root (GTK_WIDGET (finder->panel)))
    return;
  file_panel_open_grouped_results (finder->panel, "Duplicates", scan->root,
                                   out->files, out->groups);
  adw_dialog_close (dialog);
}

static void
scan_done (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer unused G_GNUC_UNUSED)
{
  GTask *task = G_TASK (result);
  Scan *scan = g_task_get_task_data (task);
  g_autoptr(AdwDialog) dialog = g_weak_ref_get (&scan->dialog);
  if (!dialog || g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    return;
  Finder *finder = g_object_get_data (G_OBJECT (dialog), "finder");
  g_clear_handle_id (&finder->tick, g_source_remove);
  gtk_widget_set_visible (finder->spinner, FALSE);
  g_autoptr(GError) error = NULL;
  DuplicateResults *out = finder->result = g_task_propagate_pointer (task, &error);
  if (!out)
    {
      gtk_label_set_text (GTK_LABEL (finder->status), error->message);
      return;
    }
  g_autofree char *size = g_format_size (out->extra_bytes);
  g_autoptr(GString) message = g_string_new (NULL);
  if (out->n_groups)
    g_string_append_printf (message, "%u matching files in %u group%s\nExtra copies total %s",
                            out->files->len, out->n_groups, out->n_groups == 1 ? "" : "s", size);
  else
    g_string_append (message, "No duplicates found");
  if (out->skipped)
    g_string_append_printf (message, "\n%u changed or unreadable entries skipped", out->skipped);
  if (out->limited)
    g_string_append (message, "\nPartial results. Choose a smaller folder to check more files.");
  gtk_label_set_text (GTK_LABEL (finder->status), message->str);
  gtk_widget_set_visible (finder->open, out->files->len > 0);
  if (out->files->len)
    {
      adw_dialog_set_default_widget (dialog, finder->open);
      gtk_widget_grab_focus (finder->open);
    }
}

void
duplicates_show (FilePanel *panel)
{
  GFile *root = file_panel_get_location (panel);
  if (!root)
    return;
  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Find duplicate files");
  adw_dialog_set_content_width (dialog, 440);
  Finder *finder = g_new0 (Finder, 1);
  finder->panel = g_object_ref (panel);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  finder->task = g_task_new (NULL, cancel, scan_done, NULL);
  Scan *scan = g_new0 (Scan, 1);
  scan->root = g_object_ref (root);
  scan->hidden = commander_config_get_show_hidden ();
  g_weak_ref_init (&scan->dialog, dialog);
  g_task_set_task_data (finder->task, scan, scan_free);
  g_object_set_data_full (G_OBJECT (dialog), "finder", finder, finder_free);
  g_signal_connect_swapped (dialog, "closed", G_CALLBACK (stop_scan), finder);

  GtkWidget *toolbar = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), adw_header_bar_new ());
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_start (box, 22);
  gtk_widget_set_margin_end (box, 22);
  gtk_widget_set_margin_bottom (box, 22);
  g_autofree char *path = g_file_get_parse_name (root);
  GtkWidget *location = gtk_label_new (path);
  gtk_label_set_ellipsize (GTK_LABEL (location), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_tooltip_text (location, path);
  gtk_widget_add_css_class (location, "dim-label");
  gtk_box_append (GTK_BOX (box), location);
  finder->spinner = gtk_spinner_new ();
  gtk_spinner_start (GTK_SPINNER (finder->spinner));
  gtk_box_append (GTK_BOX (box), finder->spinner);
  finder->status = gtk_label_new ("Checking files in this folder and its subfolders…");
  gtk_label_set_wrap (GTK_LABEL (finder->status), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (finder->status), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_justify (GTK_LABEL (finder->status), GTK_JUSTIFY_CENTER);
  gtk_widget_add_css_class (finder->status, "heading");
  gtk_box_append (GTK_BOX (box), finder->status);
  GtkWidget *hint = gtk_label_new ("Matches are checked byte for byte. Links are excluded. "
                                   "Review the groups before removing any files.");
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_label_set_justify (GTK_LABEL (hint), GTK_JUSTIFY_CENTER);
  gtk_box_append (GTK_BOX (box), hint);
  finder->open = gtk_button_new_with_mnemonic ("_Open duplicates in tab");
  gtk_widget_add_css_class (finder->open, "suggested-action");
  gtk_widget_set_visible (finder->open, FALSE);
  g_signal_connect (finder->open, "clicked", G_CALLBACK (open_results), dialog);
  gtk_box_append (GTK_BOX (box), finder->open);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), box);
  adw_dialog_set_child (dialog, toolbar);
  adw_dialog_present (dialog, GTK_WIDGET (panel));
  finder->tick = g_timeout_add (250, update_progress, finder);
  g_task_run_in_thread (finder->task, scan_worker);
}
