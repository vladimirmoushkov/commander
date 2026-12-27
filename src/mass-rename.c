#include "mass-rename.h"

#include "panel.h"
#include "directory-model.h"
#include "dialogs.h"
#include "file-move-journal.h"
#include "operation-history.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Headless test automation                                            */
/*                                                                     */
/* COMMANDER_TEST_MRENAME=<mask> (set together with COMMANDER_TEST_KEY */
/* — see the hook block in window.c) opens this dialog right after     */
/* startup. The dialog then applies the mask straight from the         */
/* environment instead of showing itself, exactly like                 */
/* COMMANDER_TEST_ANSWER does for text prompts. The outcome is printed */
/* as a TEST-MRENAME: line; the resulting file names show up in the    */
/* final TEST-SRC dump.                                                */
/* ------------------------------------------------------------------ */

static GtkWindow *
panel_window (FilePanel *panel)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (GTK_IS_WINDOW (root))
    return GTK_WINDOW (root);
  return NULL;
}

/* One "old → new" row of the preview. */
typedef struct
{
  GFile *file;      /* borrowed: owned by MRenameData->files */
  char *old_name;   /* owned */
  char *new_name;   /* owned */
} MRenameItem;

typedef struct
{
  AdwDialog *dialog;    /* NULL in test mode */
  FilePanel *panel;
  GFile *directory;
  GtkWidget *entry, *find, *replace, *letter_case;
  GtkWidget *list_box;
  GtkWidget *apply_button;
  GtkWidget *status;
  GCancellable *scan;
  GHashTable *existing; /* snapshot of names, including hidden and filtered entries */
  GList *files;         /* owned GFiles, in listing (sort) order */
  GList *items;         /* MRenameItem *, rebuilt on every mask change */
  gboolean preview_ok;  /* FALSE when a name is empty or would collide */
  gboolean applied;
  HistoryEntry *history;
} MRenameData;

static gboolean rename_running;

gboolean
mass_rename_is_running (void)
{
  return rename_running;
}

static void
mrrename_item_free (gpointer p)
{
  MRenameItem *item = (MRenameItem *) p;
  g_free (item->old_name);
  g_free (item->new_name);
  g_free (item);
}

static void
mass_rename_data_free (gpointer user_data)
{
  MRenameData *data = user_data;
  g_list_free_full (data->items, mrrename_item_free);
  g_list_free_full (data->files, g_object_unref);
  g_clear_object (&data->scan);
  g_clear_pointer (&data->existing, g_hash_table_unref);
  g_clear_object (&data->directory);
  g_object_unref (data->panel);
  g_free (data);
}

/* Splits a file name into base and extension ("img.png" → "img",
 * ".png"). A leading dot belongs to the base name: ".config" has no
 * extension, matching common file-manager behaviour. */
static void
split_name (const char *name, char **base, char **ext)
{
  const char *dot = strrchr (name, '.');

  if (dot != NULL && dot != name)
    {
      *base = g_strndup (name, (size_t) (dot - name));
      *ext = g_strdup (dot);
    }
  else
    {
      *base = g_strdup (name);
      *ext = g_strdup ("");
    }
}

/* Expands the mask: {n} = 1-based index, {name} = base without
 * extension, {ext} = extension with the dot; everything else —
 * including unrecognised {...} sequences — is literal. */
static char *
expand_mask (const char *mask, guint index,
             const char *base, const char *ext)
{
  GString *out = g_string_new (NULL);

  for (const char *p = mask; *p != '\0'; )
    {
      if (g_str_has_prefix (p, "{n}"))
        {
          g_string_append_printf (out, "%u", index);
          p += 3;
        }
      else if (g_str_has_prefix (p, "{n:") && p[3] >= '1' && p[3] <= '9' && p[4] == '}')
        {
          g_string_append_printf (out, "%0*u", p[3] - '0', index);
          p += 5;
        }
      else if (g_str_has_prefix (p, "{name}"))
        {
          g_string_append (out, base);
          p += strlen ("{name}");
        }
      else if (g_str_has_prefix (p, "{ext}"))
        {
          g_string_append (out, ext);
          p += strlen ("{ext}");
        }
      else
        {
          g_string_append_c (out, *p++);
        }
    }

  return g_string_free (out, FALSE);
}

/* Rebuilds the "old → new" mapping from @mask and refreshes the
   preview. @preview_ok is FALSE when the mask would produce an empty
   name, a name containing a path separator, two selected files mapped
   onto the same name, or a clash with a file that is not being
   renamed — Apply stays disabled in every such case. */
static void
rebuild_preview (MRenameData *data, const char *mask)
{
  g_list_free_full (data->items, mrrename_item_free);
  data->items = NULL;
  if (!data->existing)
    return;
  const char *problem = NULL;
  const char *conflict = NULL;

  g_autoptr(GHashTable) old_names = g_hash_table_new (g_str_hash, g_str_equal);
  g_autoptr(GHashTable) new_names = g_hash_table_new (g_str_hash, g_str_equal);
  const char *find = data->find ? gtk_editable_get_text (GTK_EDITABLE (data->find)) :
                                 g_getenv ("COMMANDER_TEST_RENAME_FIND");
  const char *replace = data->replace ? gtk_editable_get_text (GTK_EDITABLE (data->replace)) :
                                       g_getenv ("COMMANDER_TEST_RENAME_REPLACE");
  guint letter_case = data->letter_case ? gtk_drop_down_get_selected (GTK_DROP_DOWN (data->letter_case)) :
    !g_strcmp0 (g_getenv ("COMMANDER_TEST_RENAME_CASE"), "lower") ? 1 :
    !g_strcmp0 (g_getenv ("COMMANDER_TEST_RENAME_CASE"), "upper") ? 2 : 0;
  guint index = 0, changed = 0;
  for (GList *l = data->files; l != NULL; l = l->next)
    {
      GFile *file = (GFile *) l->data;
      g_autofree char *old_name = g_file_get_basename (file);
      g_autofree char *base = NULL;
      g_autofree char *ext = NULL;
      split_name (old_name, &base, &ext);
      index++;

      MRenameItem *item = g_new0 (MRenameItem, 1);
      item->file = file;
      item->old_name = g_strdup (old_name);
      if (find && *find)
        {
          GString *text = g_string_new (base);
          g_string_replace (text, find, replace ? replace : "", 0);
          g_free (base);
          base = g_string_free (text, FALSE);
        }
      if (letter_case && g_utf8_validate (base, -1, NULL))
        {
          char *converted = letter_case == 1 ? g_utf8_strdown (base, -1) : g_utf8_strup (base, -1);
          g_free (base);
          base = converted;
        }
      item->new_name = expand_mask (mask, index, base, ext);
      changed += !g_str_equal (item->old_name, item->new_name);
      g_hash_table_add (old_names, item->old_name);
      data->items = g_list_prepend (data->items, item);
    }
  data->items = g_list_reverse (data->items);

  /* Validate the whole mapping before anything can be applied. */
  for (GList *l = data->items; l != NULL; l = l->next)
    {
      MRenameItem *item = (MRenameItem *) l->data;

      if (!*item->new_name || strchr (item->new_name, '/') ||
          g_str_equal (item->new_name, ".") || g_str_equal (item->new_name, ".."))
        problem = "Choose a nonempty filename without path components.";
      else if (!g_hash_table_add (new_names, item->new_name))
        problem = "More than one item would have the same name.";
      else if (!g_hash_table_contains (old_names, item->new_name) &&
               g_hash_table_contains (data->existing, item->new_name))
        problem = "An unselected item already has this name.";
      if (problem)
        {
          conflict = item->new_name;
          break;
        }
    }
  data->preview_ok = problem == NULL;

  /* Test mode has no widgets; the UI refresh below is a no-op then. */
  if (data->list_box == NULL)
    return;

  if (problem)
    {
      g_autofree char *display = g_filename_display_name (conflict);
      g_autofree char *reason = *display ? g_strdup_printf ("%s  %s", problem, display)
                                          : g_strdup (problem);
      gtk_label_set_text (GTK_LABEL (data->status), reason);
      gtk_widget_add_css_class (data->status, "error");
    }
  else
    {
      g_autofree char *message = g_strdup_printf ("%u of %u names will change", changed, index);
      gtk_label_set_text (GTK_LABEL (data->status), message);
      gtk_widget_remove_css_class (data->status, "error");
    }

  gtk_list_box_remove_all (GTK_LIST_BOX (data->list_box));
  for (GList *l = data->items; l != NULL; l = l->next)
    {
      MRenameItem *item = (MRenameItem *) l->data;

      GtkWidget *row = gtk_list_box_row_new ();
      g_autofree char *old_name = g_filename_display_name (item->old_name);
      g_autofree char *new_name = g_filename_display_name (item->new_name);
      g_autofree char *text = g_strdup_printf ("%s  →  %s", old_name, new_name);
      GtkWidget *label = gtk_label_new (text);
      gtk_label_set_xalign (GTK_LABEL (label), 0.0);
      gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
      gtk_widget_set_hexpand (label, TRUE);
      dialogs_enable_overflow_tooltip (label);
      if (g_strcmp0 (conflict, item->new_name) == 0)
        gtk_widget_add_css_class (label, "error");
      gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), label);
      gtk_list_box_append (GTK_LIST_BOX (data->list_box), row);
    }

  gtk_widget_set_sensitive (data->apply_button,
                            changed > 0 && data->preview_ok);
}

static gboolean
rename_phase (GPtrArray *changes, GFile *directory, GFile *stage,
              FileMoveJournal *journal, gboolean publish, GError **error)
{
  for (guint i = 0; i < changes->len; i++)
    {
      MRenameItem *item = g_ptr_array_index (changes, i);
      g_autoptr(GFile) temporary = g_file_get_child (stage, item->old_name);
      g_autoptr(GFile) target = g_file_get_child (directory, item->new_name);
      if (!file_move_journal_move (journal, publish ? temporary : item->file,
                                    publish ? target : temporary, error))
        {
          g_autofree char *old_name = g_filename_display_name (item->old_name);
          g_autofree char *new_name = g_filename_display_name (item->new_name);
          g_prefix_error (error, "“%s” → “%s”: ", old_name, new_name);
          return FALSE;
        }
    }
  return TRUE;
}

static void
rename_worker (GTask *task, gpointer source_object, gpointer task_data,
               GCancellable *cancellable)
{
  (void) source_object;
  MRenameData *data = task_data;
  g_autoptr(GPtrArray) changes = g_ptr_array_new ();
  for (GList *l = data->items; l != NULL; l = l->next)
    {
      MRenameItem *item = l->data;
      if (!g_str_equal (item->old_name, item->new_name))
        g_ptr_array_add (changes, item);
    }
  if (changes->len == 0)
    {
      g_task_return_int (task, 0);
      return;
    }

  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) stage = file_move_make_stage (data->directory, ".commander-rename-",
                                                cancellable, &error);
  if (stage == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  /* Vacate the original names first so swaps and cycles need no overwrite. */
  g_autoptr(FileMoveJournal) journal = file_move_journal_new ();
  gboolean renamed =
    rename_phase (changes, data->directory, stage, journal, FALSE, &error) &&
    rename_phase (changes, data->directory, stage, journal, TRUE, &error);
  g_autoptr(GError) rollback_error = NULL;
  if (!renamed && !file_move_journal_rollback (journal, &rollback_error))
    {
      g_autofree char *path = g_file_get_parse_name (stage);
      g_prefix_error (&error, "Rollback incomplete. Recovery files are in “%s”. %s. ",
                      path, rollback_error->message);
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  g_autoptr(GError) cleanup_error = NULL;
  if (!g_file_delete (stage, NULL, &cleanup_error))
    {
      g_autofree char *path = g_file_get_parse_name (stage);
      g_warning ("Could not remove rename staging directory “%s”: %s",
                 path, cleanup_error->message);
    }

  if (renamed)
    {
      for (guint i = 0; i < changes->len; i++)
        {
          MRenameItem *item = g_ptr_array_index (changes, i);
          g_autoptr(GFile) target = g_file_get_child (data->directory, item->new_name);
          history_record_rename (&data->history, item->file, target);
        }
      g_task_return_int (task, changes->len);
    }
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

/* Reloads every panel widget under @root that shows @dir — usually
   both panes point at the same directory and a stale listing would
   keep showing the old names. */
static void
reload_widgets_at (GtkWidget *widget, FilePanel *owner, GFile *dir)
{
  if (FILE_IS_PANEL (widget) && widget != GTK_WIDGET (owner))
    {
      GFile *loc = file_panel_get_location (FILE_PANEL (widget));
      if (loc != NULL && g_file_equal (loc, dir))
        directory_model_reload (
          file_panel_get_model (FILE_PANEL (widget)));
    }

  for (GtkWidget *child = gtk_widget_get_first_child (widget);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    reload_widgets_at (child, owner, dir);
}

static void
reload_panels_at (FilePanel *panel, GFile *dir)
{
  GFile *location = file_panel_get_location (panel);
  if (location != NULL && g_file_equal (location, dir))
    directory_model_reload (file_panel_get_model (panel));

  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (root != NULL)
    reload_widgets_at (GTK_WIDGET (root), panel, dir);
}

static void
on_rename_batch_done (GObject *source_object, GAsyncResult *result,
                      gpointer user_data)
{
  (void) source_object;
  (void) user_data;
  GTask *task = G_TASK (result);
  MRenameData *data = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  gssize count = g_task_propagate_int (task, &error);
  rename_running = FALSE;
  history_finish (panel_window (data->panel), data->history, "Mass rename",
                  data->directory, error ? "Failed" : NULL);
  reload_panels_at (data->panel, data->directory);

  if (error != NULL)
    {
      file_panel_show_message (data->panel, error->message);
      dialogs_show_message (panel_window (data->panel), "Mass rename failed",
                            error->message);
      return;
    }

  g_autofree char *message =
    count == 1 ? g_strdup ("Renamed 1 item") :
    g_strdup_printf ("Renamed %" G_GSSIZE_FORMAT " items", count);
  file_panel_show_message (data->panel, message);

  if (g_getenv ("COMMANDER_TEST_MRENAME") != NULL)
    g_print ("TEST-MRENAME: renamed %" G_GSSIZE_FORMAT " of %u\n",
             count, g_list_length (data->files));
}

static void
start_mass_rename (MRenameData *data)
{
  if (!data->preview_ok || rename_running || history_busy ())
    {
      mass_rename_data_free (data);
      return;
    }

  rename_running = TRUE;
  file_panel_show_message (data->panel, "Renaming files…");
  g_autoptr(GTask) task = g_task_new (NULL, NULL, on_rename_batch_done, NULL);
  g_task_set_task_data (task, data, mass_rename_data_free);
  g_task_run_in_thread (task, rename_worker);
}

/* ------------------------------------------------------------------ */
/* Dialog wiring                                                       */
/* ------------------------------------------------------------------ */

/* Read the directory once, off the GTK thread. Typing in the mask
 * entry then needs only in-memory lookups. The move journal still
 * refuses to overwrite anything that appeared after this scan. */
static void
scan_worker (GTask *task, gpointer source, gpointer user_data, GCancellable *cancel)
{
  (void) user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    G_FILE (source), G_FILE_ATTRIBUTE_STANDARD_NAME,
    G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, &error);
  g_autoptr(GHashTable) names = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GFileInfo *info;
  while (en && g_file_enumerator_iterate (en, &info, NULL, cancel, &error) && info)
    g_hash_table_add (names, g_strdup (g_file_info_get_name (info)));
  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_pointer (task, g_steal_pointer (&names), (GDestroyNotify) g_hash_table_unref);
}

static void
on_scan_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  (void) source;
  MRenameData *data = user_data;
  if (!data->dialog)
    rename_running = FALSE; /* test automation */
  if (g_cancellable_is_cancelled (data->scan))
    {
      mass_rename_data_free (data);
      return;
    }
  g_clear_object (&data->scan);
  g_autoptr(GError) error = NULL;
  data->existing = g_task_propagate_pointer (G_TASK (result), &error);
  if (error)
    {
      if (data->dialog)
        {
          gtk_label_set_text (GTK_LABEL (data->status), error->message);
          gtk_widget_add_css_class (data->status, "error");
        }
      else
        {
          dialogs_show_message (panel_window (data->panel), "Mass rename failed", error->message);
          mass_rename_data_free (data);
        }
      return;
    }

  if (data->dialog)
    rebuild_preview (data, gtk_editable_get_text (GTK_EDITABLE (data->entry)));
  else
    {
      rebuild_preview (data, g_getenv ("COMMANDER_TEST_MRENAME"));
      if (data->preview_ok)
        start_mass_rename (data);
      else
        {
          g_print ("TEST-MRENAME: collision — nothing renamed\n");
          mass_rename_data_free (data);
        }
    }
}

static void
scan_names (MRenameData *data)
{
  data->scan = g_cancellable_new ();
  g_autoptr(GTask) task = g_task_new (data->directory, data->scan, on_scan_done, data);
  g_task_run_in_thread (task, scan_worker);
}

static void
on_mask_changed (MRenameData *data)
{
  rebuild_preview (data, gtk_editable_get_text (GTK_EDITABLE (data->entry)));
}

static GtkWidget *
rename_entry (MRenameData *data, const char *label)
{
  GtkWidget *entry = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (entry), label);
  gtk_entry_set_max_length (GTK_ENTRY (entry), 255);
  gtk_editable_set_width_chars (GTK_EDITABLE (entry), 6);
  gtk_widget_set_hexpand (entry, TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
  g_signal_connect_swapped (entry, "changed", G_CALLBACK (on_mask_changed), data);
  return entry;
}

static void
on_apply_clicked (GtkButton *button, gpointer user_data)
{
  MRenameData *data = (MRenameData *) user_data;
  (void) button;

  /* Apply after the dialog is gone, from the "closed" handler, so the
     UI never lingers over a rename in progress. */
  data->applied = TRUE;
  adw_dialog_close (data->dialog);
}

static void
on_cancel_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  adw_dialog_close (((MRenameData *) user_data)->dialog);
}

static void
on_mrename_closed (AdwDialog *dialog, gpointer user_data)
{
  MRenameData *data = (MRenameData *) user_data;
  (void) dialog;

  /* The dialog is owned by the window (present() sank the floating
     reference), so it must not be unrefed here — see dialogs.c. */
  if (data->scan)
    g_cancellable_cancel (data->scan); /* on_scan_done releases data */
  else if (data->applied)
    start_mass_rename (data);
  else
    mass_rename_data_free (data);
}

void
mass_rename_selected (FilePanel *panel)
{
  g_return_if_fail (FILE_IS_PANEL (panel));

  if (rename_running)
    {
      file_panel_show_message (panel, "A mass rename is already in progress");
      return;
    }

  if (file_panel_is_results (panel))
    {
      file_panel_show_message (panel, "Open a folder before using mass rename");
      return;
    }
  GList *files = file_panel_get_selected_files (panel);
  if (files == NULL)
    {
      file_panel_show_message (panel, "Nothing selected");
      return;
    }

  MRenameData *data = g_new0 (MRenameData, 1);
  data->panel = g_object_ref (panel);
  data->directory = g_file_get_parent (files->data);
  data->files = files;

  /* Test automation: apply the mask straight from the environment
     instead of showing the dialog (see the hook block at the top). */
  if (g_getenv ("COMMANDER_TEST_MRENAME"))
    {
      rename_running = TRUE;
      scan_names (data);
      return;
    }

  /* ---- The real dialog (same pattern as dialogs_prompt_text) ---- */

  AdwDialog *dialog = adw_dialog_new ();
  data->dialog = dialog;
  adw_dialog_set_title (dialog, "Mass rename");

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  gtk_widget_set_margin_top (box, 18);
  gtk_widget_set_margin_bottom (box, 18);
  adw_dialog_set_content_width (dialog, 530);

  GtkWidget *title_label = gtk_label_new ("Mass rename");
  gtk_label_set_xalign (GTK_LABEL (title_label), 0.0);
  gtk_widget_add_css_class (title_label, "title-2");

  /* Document the mask format right where it is typed. */
  GtkWidget *hint =
    gtk_label_new ("{name} is the base name, {ext} includes the dot. "
                   "Use {n} for numbering or {n:3} for 001, 002…");
  gtk_label_set_xalign (GTK_LABEL (hint), 0.0);
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_widget_add_css_class (hint, "dim-label");

  data->entry = rename_entry (data, "Rename mask");
  gtk_editable_set_text (GTK_EDITABLE (data->entry), "{name}{ext}");
  GtkWidget *tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  data->find = rename_entry (data, "Find in name");
  data->replace = rename_entry (data, "Replace with");
  const char *cases[] = { "Keep case", "lowercase", "UPPERCASE", NULL };
  data->letter_case = gtk_drop_down_new_from_strings (cases);
  gtk_accessible_update_property (GTK_ACCESSIBLE (data->letter_case),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "Base name case", -1);
  g_signal_connect_swapped (data->letter_case, "notify::selected", G_CALLBACK (on_mask_changed), data);
  gtk_box_append (GTK_BOX (tools), data->find);
  gtk_box_append (GTK_BOX (tools), data->replace);
  gtk_box_append (GTK_BOX (tools), data->letter_case);

  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (scroll), 85);
  gtk_widget_set_vexpand (scroll, TRUE);
  data->list_box = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (data->list_box),
                                   GTK_SELECTION_NONE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll),
                                 data->list_box);

  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign (buttons, GTK_ALIGN_END);
  gtk_widget_set_margin_top (buttons, 6);

  GtkWidget *cancel_button = gtk_button_new_with_label ("Cancel");
  data->apply_button = gtk_button_new_with_label ("Rename");
  gtk_widget_add_css_class (data->apply_button, "suggested-action");
  gtk_widget_set_sensitive (data->apply_button, FALSE);
  g_signal_connect (cancel_button, "clicked",
                    G_CALLBACK (on_cancel_clicked), data);
  g_signal_connect (data->apply_button, "clicked",
                    G_CALLBACK (on_apply_clicked), data);

  gtk_box_append (GTK_BOX (buttons), cancel_button);
  gtk_box_append (GTK_BOX (buttons), data->apply_button);

  gtk_box_append (GTK_BOX (box), title_label);
  gtk_box_append (GTK_BOX (box), hint);
  gtk_box_append (GTK_BOX (box), data->entry);
  gtk_box_append (GTK_BOX (box), tools);
  data->status = gtk_label_new ("Checking existing names…");
  gtk_label_set_ellipsize (GTK_LABEL (data->status), PANGO_ELLIPSIZE_END);
  dialogs_enable_overflow_tooltip (data->status);
  gtk_label_set_xalign (GTK_LABEL (data->status), 0);
  gtk_box_append (GTK_BOX (box), data->status);
  gtk_box_append (GTK_BOX (box), scroll);
  gtk_box_append (GTK_BOX (box), buttons);

  adw_dialog_set_child (dialog, box);
  adw_dialog_set_default_widget (dialog, data->apply_button);
  g_signal_connect (dialog, "closed", G_CALLBACK (on_mrename_closed), data);
  adw_dialog_present (dialog, GTK_WIDGET (panel_window (panel)));

  scan_names (data);
  gtk_widget_grab_focus (data->entry);
}
