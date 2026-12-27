#include "operation-history.h"
#include "dialogs.h"
#include "file-move-journal.h"
#include "mass-rename.h"
#include "operations.h"
#include "panel.h"

#include <glib/gstdio.h>
#include <sys/stat.h>
#include <errno.h>

#define HISTORY_LIMIT 32
#define SNAPSHOT_LIMIT 10000
#define NOFOLLOW G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS
#define MOVE_FLAGS (G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE)

typedef enum { COPY, MOVE, RENAME, FOLDER, TRASH } ChangeKind;

typedef struct
{
  GFile *original;
  GFile *current;
  GFile *trashinfo;
  GStatBuf parent;
} Change;

typedef struct
{
  GStatBuf stat;
  guint change_index;
} FileSnapshot;

struct _HistoryEntry
{
  ChangeKind kind;
  GPtrArray *changes;
  GHashTable *snapshot;
  char *title;
  char *detail;
  guint count;
  guint next_undo;
  gboolean unsupported;
  gboolean undone;
};

static gboolean undo_running;

static void
change_free (gpointer ptr)
{
  Change *change = ptr;
  g_clear_object (&change->original);
  g_clear_object (&change->current);
  g_clear_object (&change->trashinfo);
  g_free (change);
}

static void
entry_free (gpointer ptr)
{
  HistoryEntry *entry = ptr;
  g_ptr_array_unref (entry->changes);
  g_hash_table_unref (entry->snapshot);
  g_free (entry->title);
  g_free (entry->detail);
  g_free (entry);
}

static HistoryEntry *
entry_new (ChangeKind kind)
{
  HistoryEntry *entry = g_new0 (HistoryEntry, 1);
  entry->kind = kind;
  entry->changes = g_ptr_array_new_with_free_func (change_free);
  entry->snapshot = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  return entry;
}

/* Undo of a copied directory moves the entire tree to Trash. Check children
 * as well as the directory itself, without following symbolic links. Limit
 * memory and recursion even for arbitrarily large or inaccessible trees. */
static gboolean
remember (HistoryEntry *entry, guint index, const char *path, guint depth)
{
  FileSnapshot snapshot = { .change_index = index };
  if (path == NULL || depth > 128 ||
      g_hash_table_size (entry->snapshot) >= SNAPSHOT_LIMIT ||
      g_lstat (path, &snapshot.stat) != 0)
    return FALSE;
  g_hash_table_insert (entry->snapshot, g_strdup (path),
                       g_memdup2 (&snapshot, sizeof snapshot));
  if (entry->kind != COPY || !S_ISDIR (snapshot.stat.st_mode))
    return TRUE;

  g_autoptr(GFile) dir = g_file_new_for_path (path);
  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    dir, G_FILE_ATTRIBUTE_STANDARD_NAME, NOFOLLOW, NULL, NULL);
  if (!en)
    return FALSE;
  GFileInfo *info;
  GFile *child;
  while (g_file_enumerator_iterate (en, &info, &child, NULL, NULL))
    {
      if (child == NULL)
        return TRUE;
      if (!remember (entry, index, g_file_peek_path (child), depth + 1))
        return FALSE;
    }
  return FALSE;
}

static void
record_change (HistoryEntry **batch, ChangeKind kind, GFile *original,
               GFile *current, GFile *trashinfo, gboolean unsupported)
{
  if (!*batch)
    *batch = entry_new (kind);
  HistoryEntry *entry = *batch;
  entry->count++;
  if (entry->unsupported)
    return;
  guint index = entry->changes->len;
  Change *change = g_new0 (Change, 1);
  g_ptr_array_add (entry->changes, change);
  if (original)
    change->original = g_object_ref (original);
  if (current)
    change->current = g_object_ref (current);
  if (trashinfo)
    change->trashinfo = g_object_ref (trashinfo);

  if (unsupported || !current || !g_file_is_native (current) ||
      (original && !g_file_is_native (original)) ||
      !remember (entry, index, g_file_peek_path (current), 0) ||
      (trashinfo && !remember (entry, index, g_file_peek_path (trashinfo), 0)))
    {
      entry->unsupported = TRUE;
      return;
    }
  if (original)
    {
      g_autoptr(GFile) parent = g_file_get_parent (original);
      const char *path = parent ? g_file_peek_path (parent) : NULL;
      FileSnapshot *snapshot = g_hash_table_lookup (entry->snapshot, g_file_peek_path (current));
      if (!path || g_stat (path, &change->parent) != 0 ||
          change->parent.st_dev != snapshot->stat.st_dev)
        entry->unsupported = TRUE;
    }
}

void
history_record_transfer (HistoryEntry **batch, GFile *source,
                         GFile *destination, gboolean move, gboolean replaced)
{
  record_change (batch, move ? MOVE : COPY, move ? source : NULL,
                 destination, NULL, replaced);
}

void
history_record_rename (HistoryEntry **batch, GFile *source, GFile *destination)
{
  record_change (batch, RENAME, source, destination, NULL, FALSE);
}

void
history_record_folder (HistoryEntry **batch, GFile *folder)
{
  record_change (batch, FOLDER, NULL, folder, NULL, FALSE);
}

/* Resolve a local FreeDesktop Trash entry by its original path AND file ID.
 * An older deletion of the same name must never be restored by accident. */
void
history_record_trash (HistoryEntry **batch, GFile *original, const char *id)
{
  if (*batch && (*batch)->unsupported)
    {
      (*batch)->count++;
      return;
    }
  g_autofree char *root = g_build_filename (g_get_user_data_dir (), "Trash", NULL);
  g_autofree char *files = g_build_filename (root, "files", NULL);
  g_autoptr(GDir) dir = id ? g_dir_open (files, 0, NULL) : NULL;
  /* Most Trash entries keep their basename. Try it before scanning for
     names that had to be disambiguated. */
  g_autofree char *base = g_file_get_basename (original);
  const char *name;
  gboolean first = TRUE;
  while (dir && (name = first ? base : g_dir_read_name (dir)))
    {
      first = FALSE;
      g_autoptr(GFile) candidate = g_file_new_build_filename (files, name, NULL);
      g_autoptr(GFileInfo) info = g_file_query_info (
        candidate, G_FILE_ATTRIBUTE_ID_FILE, NOFOLLOW, NULL, NULL);
      if (!info || g_strcmp0 (id, g_file_info_get_attribute_string (
                                    info, G_FILE_ATTRIBUTE_ID_FILE)) != 0)
        continue;
      g_autofree char *meta_name = g_strconcat (name, ".trashinfo", NULL);
      g_autoptr(GFile) meta = g_file_new_build_filename (root, "info", meta_name, NULL);
      g_autoptr(GKeyFile) key = g_key_file_new ();
      if (!g_key_file_load_from_file (key, g_file_peek_path (meta), G_KEY_FILE_NONE, NULL))
        continue;
      g_autofree char *encoded = g_key_file_get_value (key, "Trash Info", "Path", NULL);
      g_autofree char *path = encoded ? g_uri_unescape_string (encoded, NULL) : NULL;
      if (path && g_strcmp0 (path, g_file_peek_path (original)) == 0)
        {
          record_change (batch, TRASH, original, candidate, meta, FALSE);
          return;
        }
    }
  record_change (batch, TRASH, original, NULL, NULL, TRUE);
}

static GPtrArray *
get_entries (GtkWindow *window)
{
  GPtrArray *entries = g_object_get_data (G_OBJECT (window), "operation-history");
  if (entries == NULL)
    {
      entries = g_ptr_array_new_with_free_func (entry_free);
      g_object_set_data_full (G_OBJECT (window), "operation-history", entries,
                              (GDestroyNotify) g_ptr_array_unref);
    }
  return entries;
}

void
history_finish (GtkWindow *window, HistoryEntry *batch, const char *action,
                GFile *location, const char *outcome)
{
  if (!window)
    {
      if (batch)
        entry_free (batch);
      return;
    }
  if (!batch)
    batch = entry_new (COPY);

  guint n = batch->count;
  g_autofree char *where = location ? g_file_get_parse_name (location) : NULL;
  g_autoptr(GDateTime) now = g_date_time_new_now_local ();
  g_autofree char *time = g_date_time_format (now, "%H:%M");
  batch->title = g_strdup_printf ("%s · %u item%s", action, n, n == 1 ? "" : "s");
  if (n == 1)
    {
      Change *first = g_ptr_array_index (batch->changes, 0);
      GFile *file = batch->kind == TRASH ? first->original : first->current;
      g_free (where);
      where = g_file_get_parse_name (file);
    }
  batch->detail = g_strdup_printf ("%s · %s%s%s%s", time, outcome ? outcome : "Completed",
                                   batch->unsupported ? " · Undo unavailable" : "",
                                   where ? " · " : "", where ? where : "");
  if (batch->unsupported)
    {
      g_ptr_array_set_size (batch->changes, 0);
      g_hash_table_remove_all (batch->snapshot);
    }
  GPtrArray *entries = get_entries (window);
  g_ptr_array_insert (entries, 0, batch);
  if (entries->len > HISTORY_LIMIT)
    g_ptr_array_remove_index (entries, entries->len - 1);
  if (g_getenv ("COMMANDER_TEST_LOG"))
    {
      g_print ("TEST-HISTORY: %s · %s\n", batch->title, batch->detail);
      fflush (stdout);
    }
}

static HistoryEntry *
latest (GtkWindow *window)
{
  GPtrArray *entries = get_entries (window);
  for (guint i = 0; i < entries->len; i++)
    {
      HistoryEntry *entry = g_ptr_array_index (entries, i);
      if (!entry->undone && entry->count)
        return entry->unsupported ? NULL : entry;
    }
  return NULL;
}

gboolean
history_busy (void)
{
  return undo_running;
}

const char *
history_undo_label (GtkWindow *window)
{
  if (undo_running || operations_active_jobs () || mass_rename_is_running ())
    return NULL;
  HistoryEntry *entry = latest (window);
  return entry ? entry->title : NULL;
}

static gboolean
same_node (GStatBuf *a, GStatBuf *b)
{
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static gboolean
verify_entry (HistoryEntry *entry, GError **error)
{
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, entry->snapshot);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      FileSnapshot *snapshot = value;
      if (snapshot->change_index < entry->next_undo)
        continue;

      GStatBuf now, *then = &snapshot->stat;
      if (g_lstat (key, &now) != 0 || !same_node (&now, then) ||
          now.st_mode != then->st_mode || now.st_size != then->st_size ||
          now.st_mtim.tv_sec != then->st_mtim.tv_sec ||
          now.st_mtim.tv_nsec != then->st_mtim.tv_nsec)
        {
          g_autofree char *name = g_filename_display_name (key);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                       "“%s” has changed or is missing.", name);
          return FALSE;
        }
    }

  for (guint i = entry->next_undo; i < entry->changes->len; i++)
    {
      Change *change = g_ptr_array_index (entry->changes, i);
      if (!change->original)
        continue;
      g_autoptr(GFile) parent = g_file_get_parent (change->original);
      GStatBuf now;
      const char *path = g_file_peek_path (change->original);
      if (g_stat (g_file_peek_path (parent), &now) != 0 ||
          !same_node (&now, &change->parent) ||
          (g_lstat (path, &now) == 0 &&
           !(entry->kind == RENAME && g_hash_table_contains (entry->snapshot, path))))
        {
          g_autofree char *name = g_file_get_parse_name (change->original);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                       "Cannot restore “%s”. Its folder changed or the name is taken.", name);
          return FALSE;
        }
    }
  return TRUE;
}

/* Stage inverse renames so a swap remains reversible in either direction. */
static gboolean
undo_rename (HistoryEntry *entry, GError **error)
{
  Change *first = g_ptr_array_index (entry->changes, 0);
  g_autoptr(GFile) parent = g_file_get_parent (first->original);
  g_autoptr(GFile) stage = file_move_make_stage (parent, ".commander-undo-", NULL, error);
  if (!stage)
    return FALSE;
  g_autoptr(FileMoveJournal) journal = file_move_journal_new ();
  for (int pass = 0; pass < 2; pass++)
    for (guint i = 0; i < entry->changes->len; i++)
      {
        Change *change = g_ptr_array_index (entry->changes, i);
        g_autofree char *name = g_file_get_basename (change->current);
        g_autoptr(GFile) tmp = g_file_get_child (stage, name);
        if (!file_move_journal_move (journal, pass ? tmp : change->current,
                                     pass ? change->original : tmp, error))
          {
            g_autoptr(GError) rollback = NULL;
            if (file_move_journal_rollback (journal, &rollback))
              g_file_delete (stage, NULL, NULL);
            else
              {
                g_autofree char *path = g_file_get_parse_name (stage);
                g_prefix_error (error, "Recovery files in “%s”. %s. ", path, rollback->message);
              }
            return FALSE;
          }
      }
  g_file_delete (stage, NULL, NULL);
  return TRUE;
}

static void
undo_worker (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  (void) source;
  (void) cancellable;
  HistoryEntry *entry = task_data;
  g_autoptr(GError) error = NULL;
  if (!verify_entry (entry, &error))
    goto failed;
  if (entry->kind == RENAME)
    {
      if (!undo_rename (entry, &error))
        goto failed;
    }
  else
    /* Each successful inverse is final, even if a later one fails. */
    for (; entry->next_undo < entry->changes->len; entry->next_undo++)
      {
        Change *change = g_ptr_array_index (entry->changes, entry->next_undo);
        gboolean ok;
        if (entry->kind == FOLDER)
          {
            ok = g_rmdir (g_file_peek_path (change->current)) == 0;
            if (!ok)
              {
                int saved = errno;
                g_set_error_literal (&error, G_IO_ERROR, g_io_error_from_errno (saved),
                                     g_strerror (saved));
              }
          }
        else if (entry->kind == COPY)
          ok = g_file_trash (change->current, NULL, &error);
        else
          ok = g_file_move (change->current, change->original, MOVE_FLAGS,
                            NULL, NULL, NULL, &error);
        if (!ok)
          goto failed;
        if (change->trashinfo)
          g_file_delete (change->trashinfo, NULL, NULL);
      }
  g_task_return_boolean (task, TRUE);
  return;
failed:
  if (entry->next_undo > 0)
    g_prefix_error (&error, "%u of %u items restored. ",
                    entry->next_undo, entry->changes->len);
  g_task_return_error (task, g_steal_pointer (&error));
}

static void
refresh_panels (GtkWidget *widget)
{
  if (FILE_IS_PANEL (widget))
    {
      directory_model_reload (file_panel_get_model (FILE_PANEL (widget)));
      return;
    }
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    refresh_panels (child);
}

static void
undo_done (GObject *object, GAsyncResult *result, gpointer data)
{
  (void) data;
  HistoryEntry *entry = g_task_get_task_data (G_TASK (result));
  g_autoptr(GError) error = NULL;
  undo_running = FALSE;
  if (g_task_propagate_boolean (G_TASK (result), &error))
    {
      entry->undone = TRUE;
      g_ptr_array_set_size (entry->changes, 0);
      g_hash_table_remove_all (entry->snapshot);
      dialogs_toast (GTK_WIDGET (object), "Operation undone");
      if (g_getenv ("COMMANDER_TEST_LOG"))
        g_print ("TEST-UNDO: %s\n", entry->title);
    }
  else
    dialogs_show_message (GTK_WINDOW (object), "Cannot undo operation", error->message);
  refresh_panels (GTK_WIDGET (object));
}

void
history_undo (GtkWindow *window)
{
  if (!history_undo_label (window))
    {
      dialogs_toast (GTK_WIDGET (window), "No operation available to undo");
      return;
    }

  HistoryEntry *entry = latest (window);
  undo_running = TRUE;
  g_autoptr(GTask) task = g_task_new (window, NULL, undo_done, NULL);
  g_task_set_task_data (task, entry, NULL);
  g_task_run_in_thread (task, undo_worker);
}

void
history_show (GtkWindow *window)
{
  GPtrArray *entries = get_entries (window);
  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Operation history");
  adw_dialog_set_content_width (dialog, 520);
  adw_dialog_set_content_height (dialog, 420);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (box), adw_header_bar_new ());
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (scroll, TRUE);
  GtkWidget *list = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start (list, 16);
  gtk_widget_set_margin_end (list, 16);
  gtk_widget_set_margin_top (list, 12);
  gtk_widget_set_margin_bottom (list, 16);
  gtk_box_append (GTK_BOX (list), gtk_label_new ("Last 32 operations in this window"));
  for (guint i = 0; i < entries->len; i++)
    {
      HistoryEntry *item = g_ptr_array_index (entries, i);
      g_autofree char *title = g_strdup_printf ("%s%s", item->title,
                                               item->undone ? " · Undone" : "");
      GtkWidget *row = gtk_label_new (title);
      gtk_widget_add_css_class (row, "heading");
      gtk_label_set_xalign (GTK_LABEL (row), 0);
      gtk_box_append (GTK_BOX (list), row);
      GtkWidget *detail = gtk_label_new (item->detail);
      gtk_label_set_xalign (GTK_LABEL (detail), 0);
      gtk_label_set_wrap (GTK_LABEL (detail), TRUE);
      gtk_label_set_wrap_mode (GTK_LABEL (detail), PANGO_WRAP_WORD_CHAR);
      gtk_widget_add_css_class (detail, "dim-label");
      gtk_box_append (GTK_BOX (list), detail);
      gtk_box_append (GTK_BOX (list), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
    }
  if (!entries->len)
    gtk_box_append (GTK_BOX (list), gtk_label_new ("No file operations yet"));
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), list);
  gtk_box_append (GTK_BOX (box), scroll);
  adw_dialog_set_child (dialog, box);
  adw_dialog_present (dialog, GTK_WIDGET (window));
}
