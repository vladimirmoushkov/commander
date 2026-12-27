#include "folder-sync.h"
#include "connections.h"
#include "file-compare.h"
#include "operations.h"
#include "sync-engine.h"

#include <adwaita.h>

typedef struct
{
  AdwDialog *dialog;
  FilePanel *panels[2];
  GFile *roots[2];
  GtkWidget *paths[2];
  gboolean open_profile;
  GtkWidget *status, *apply, *refresh, *checksum, *mode, *list, *select;
  GCancellable *cancel;
  GPtrArray *entries;
  gboolean updating;
  gboolean apply_requested;
  gboolean testing;
} FolderSync;

static guint running;

guint
folder_sync_active_jobs (void)
{
  return running;
}

static void
stop_scan (FolderSync *d)
{
  if (d->cancel)
    g_cancellable_cancel (d->cancel);
  g_clear_object (&d->cancel);
}

static void
dialog_free (gpointer data)
{
  FolderSync *d = data;
  stop_scan (d);
  g_clear_pointer (&d->entries, g_ptr_array_unref);
  for (int i = 0; i < 2; i++)
    {
      g_object_unref (d->roots[i]);
      g_object_unref (d->panels[i]);
    }
  g_free (d);
}

static void
on_closed (FolderSync *d)
{
  stop_scan (d);
  if (!d->apply_requested || !gtk_widget_get_root (GTK_WIDGET (d->panels[0])))
    return;

  /* Only selected rows go into the queue. One batch handles both
   * directions and all subfolders, including conflict resolution. */
  for (guint i = d->entries->len; i > 0; i--)
    if (((SyncEntry *) g_ptr_array_index (d->entries, i - 1))->from < 0)
      g_ptr_array_remove_index (d->entries, i - 1);
  operations_sync (d->panels[0], d->panels[1], g_steal_pointer (&d->entries));
}

static void
status (FolderSync *d, const char *text)
{
  gtk_label_set_text (GTK_LABEL (d->status), text);
  if (d->testing)
    g_print ("TEST-SYNC: %s\n", text);
}

static void
apply (FolderSync *d)
{
  if (!d->entries || !gtk_widget_get_sensitive (d->apply) || d->apply_requested)
    return;
  for (int i = 0; i < 2; i++)
    if (!g_file_equal (d->roots[i], file_panel_get_location (d->panels[i])) ||
        file_panel_is_results (d->panels[i]))
      {
        status (d, "One of the panels changed. Reopen the comparison.");
        gtk_widget_set_sensitive (d->apply, FALSE);
        return;
      }
  d->apply_requested = TRUE;
  adw_dialog_close (d->dialog);
}

/* "Current" always denotes the pane that had focus when the dialog
 * opened, even when it was the right/bottom pane. */
static int
direction (SyncState state, guint mode)
{
  if (state == SYNC_TYPE_CONFLICT || state == SYNC_UNSUPPORTED)
    return -1;
  if (mode == 0)
    return state == SYNC_ONLY_B ? -1 : 0;
  if (mode == 1)
    return state == SYNC_ONLY_A ? -1 : 1;
  if (state == SYNC_NEWER_A || state == SYNC_ONLY_A)
    return 0;
  if (state == SYNC_NEWER_B || state == SYNC_ONLY_B)
    return 1;
  return -1; /* No reliable winner. Require a deliberate one-way choice. */
}

static void
update_summary (FolderSync *d)
{
  guint copies = 0, replacements = 0, eligible = 0;
  guint mode = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->mode));
  for (guint i = 0; i < d->entries->len; i++)
    {
      SyncEntry *entry = g_ptr_array_index (d->entries, i);
      eligible += direction (entry->state, mode) >= 0;
      if (entry->from >= 0)
        {
          copies++;
          replacements += entry->info[1 - entry->from] != NULL;
        }
    }
  g_autofree char *message = g_strdup_printf (
    "%u difference%s  ·  %u selected  ·  %u replacement%s",
    d->entries->len, d->entries->len == 1 ? "" : "s", copies,
    replacements, replacements == 1 ? "" : "s");
  status (d, d->entries->len ? message : "No differences found");
  gtk_widget_set_sensitive (d->apply, copies > 0);
  d->updating = TRUE;
  gtk_widget_set_sensitive (d->select, eligible > 0);
  gtk_check_button_set_inconsistent (GTK_CHECK_BUTTON (d->select), copies && copies < eligible);
  gtk_check_button_set_active (GTK_CHECK_BUTTON (d->select), copies && copies == eligible);
  d->updating = FALSE;
}

static void
row_toggled (GtkCheckButton *check, FolderSync *d)
{
  SyncEntry *entry = g_object_get_data (G_OBJECT (check), "entry");
  guint mode = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->mode));
  entry->from = gtk_check_button_get_active (check) ? direction (entry->state, mode) : -1;
  GtkWidget *label = g_object_get_data (G_OBJECT (check), "action");
  gtk_label_set_text (GTK_LABEL (label), entry->from < 0 ? "Skip" :
                      g_object_get_data (G_OBJECT (label), "action-text"));
  gtk_widget_set_sensitive (label, entry->from >= 0);
  if (!d->updating)
    update_summary (d);
}

static void
select_all (GtkCheckButton *button, FolderSync *d)
{
  if (d->updating || !d->entries)
    return;
  d->updating = TRUE;
  for (GtkWidget *row = gtk_widget_get_first_child (d->list); row;
       row = gtk_widget_get_next_sibling (row))
    {
      GtkCheckButton *check = g_object_get_data (G_OBJECT (row), "check");
      if (check && gtk_widget_get_sensitive (GTK_WIDGET (check)))
        gtk_check_button_set_active (check, gtk_check_button_get_active (button));
    }
  update_summary (d);
}

static void
compare_files (GtkButton *button, FolderSync *d)
{
  SyncEntry *entry = g_object_get_data (G_OBJECT (button), "entry");
  file_compare_show (GTK_WIDGET (d->dialog), entry->files[0], entry->files[1]);
}

static void
append_row (FolderSync *d, SyncEntry *entry, guint mode)
{
  static const char *const labels[] = {
    "Only in current", "Only in other", "Newer in current", "Newer in other",
    "Different · no newer side", "File / folder conflict", "Link or special file"
  };
  entry->from = direction (entry->state, mode);
  gboolean replacing = entry->info[0] && entry->info[1];
  gboolean folder = !replacing && entry->state != SYNC_UNSUPPORTED &&
    g_file_info_get_file_type (entry->info[0] ? entry->info[0] : entry->info[1]) ==
    G_FILE_TYPE_DIRECTORY;
  g_autofree char *path = g_filename_display_name (entry->relative);
  g_autofree char *title = folder ? g_strconcat (path, "/", NULL) : g_strdup (path);
  g_autofree char *description = folder ?
    g_strconcat (labels[entry->state], " · Whole folder", NULL) :
    g_strdup (labels[entry->state]);

  GtkWidget *row = adw_action_row_new ();
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_action_row_set_title_lines (ADW_ACTION_ROW (row), 1);
  adw_action_row_set_subtitle (ADW_ACTION_ROW (row), description);
  gtk_widget_set_tooltip_text (row, title);
  GtkWidget *check = gtk_check_button_new ();
  gtk_widget_set_valign (check, GTK_ALIGN_CENTER);
  gtk_widget_set_sensitive (check, entry->from >= 0);
  gtk_check_button_set_active (GTK_CHECK_BUTTON (check), entry->from >= 0);
  g_object_set_data (G_OBJECT (check), "entry", entry);
  g_object_set_data (G_OBJECT (row), "check", check);
  g_signal_connect (check, "toggled", G_CALLBACK (row_toggled), d);
  adw_action_row_add_prefix (ADW_ACTION_ROW (row), check);
  if (entry->from >= 0)
    adw_action_row_set_activatable_widget (ADW_ACTION_ROW (row), check);
  if (replacing && entry->state != SYNC_TYPE_CONFLICT && entry->state != SYNC_UNSUPPORTED)
    {
      GtkWidget *button = gtk_button_new_from_icon_name ("view-dual-symbolic");
      gtk_widget_set_tooltip_text (button, "Compare files side by side");
      gtk_widget_add_css_class (button, "flat");
      gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
      g_object_set_data (G_OBJECT (button), "entry", entry);
      g_signal_connect (button, "clicked", G_CALLBACK (compare_files), d);
      adw_action_row_add_suffix (ADW_ACTION_ROW (row), button);
    }
  const char *action = entry->from < 0 ? "Skip" :
    entry->from == 0 ? (replacing ? "Replace in other" : "Copy to other") :
                       (replacing ? "Replace in current" : "Copy to current");
  GtkWidget *label = gtk_label_new (action);
  g_object_set_data (G_OBJECT (check), "action", label);
  g_object_set_data (G_OBJECT (label), "action-text", (gpointer) action);
  gtk_widget_add_css_class (label, entry->from < 0 ? "dim-label" :
                                   replacing ? "warning" : "accent");
  adw_action_row_add_suffix (ADW_ACTION_ROW (row), label);
  gtk_list_box_append (GTK_LIST_BOX (d->list), row);
  if (d->testing)
    g_print ("TEST-SYNC-ROW: %s | %s | %s\n", path, description, action);
}

static void
show_plan (FolderSync *d)
{
  if (!d->entries || d->apply_requested)
    return;
  gtk_list_box_remove_all (GTK_LIST_BOX (d->list));
  guint mode = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->mode));
  for (guint i = 0; i < d->entries->len; i++)
    append_row (d, g_ptr_array_index (d->entries, i), mode);
  update_summary (d);
}

typedef struct
{
  GFile *a, *b;
  gboolean checksum;
} ScanOptions;

static void
options_free (gpointer data)
{
  ScanOptions *options = data;
  g_object_unref (options->a);
  g_object_unref (options->b);
  g_free (options);
}

static void
worker (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  (void) source;
  ScanOptions *options = data;
  g_autoptr (GError) error = NULL;
  GPtrArray *entries = sync_compare (options->a, options->b, options->checksum,
                                     cancel, &error);
  if (!entries)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_pointer (task, entries, (GDestroyNotify) g_ptr_array_unref);
}

static void
on_scanned (GObject *dialog, GAsyncResult *result, gpointer data)
{
  (void) dialog;
  FolderSync *d = data;
  running--;
  if (d->cancel != g_task_get_cancellable (G_TASK (result)))
    return;
  g_clear_object (&d->cancel);
  gtk_button_set_label (GTK_BUTTON (d->refresh), "Refresh");
  g_autoptr (GError) error = NULL;
  d->entries = g_task_propagate_pointer (G_TASK (result), &error);
  if (!d->entries)
    {
      status (d, g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED)
              ? "Open the saved server in Remote connections, then load the profile again."
              : error->message);
      return;
    }
  /* Do not disturb either panel until both saved roots have been
   * checked. Keep the existing tabs, including locked folders. */
  if (d->open_profile)
    {
      d->open_profile = FALSE;
      for (int i = 0; i < 2; i++)
        if (!g_file_equal (file_panel_get_location (d->panels[i]), d->roots[i]) ||
            file_panel_is_results (d->panels[i]))
          file_panel_new_tab (d->panels[i], d->roots[i]);
    }
  show_plan (d);
  if (d->testing && g_getenv ("COMMANDER_TEST_SYNC_APPLY"))
    {
      if (g_getenv ("COMMANDER_TEST_SYNC_SKIP_FIRST") && d->entries->len)
        {
          GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (d->list), 0);
          GtkCheckButton *check = g_object_get_data (G_OBJECT (row), "check");
          gtk_check_button_set_active (check, FALSE);
        }
      if (gtk_widget_get_sensitive (d->apply))
        g_signal_emit_by_name (d->apply, "clicked");
    }
}

static void
scan (FolderSync *d)
{
  stop_scan (d);
  gtk_list_box_remove_all (GTK_LIST_BOX (d->list));
  g_clear_pointer (&d->entries, g_ptr_array_unref);
  gtk_widget_set_sensitive (d->apply, FALSE);
  gtk_widget_set_sensitive (d->select, FALSE);
  status (d, "Comparing folders…");
  gtk_button_set_label (GTK_BUTTON (d->refresh), "Stop");
  d->cancel = g_cancellable_new ();
  running++;
  /* Loading a new profile may replace the roots before the previous
   * worker finishes. Snapshot both folders and the checksum setting. */
  ScanOptions *options = g_new (ScanOptions, 1);
  options->a = g_object_ref (d->roots[0]);
  options->b = g_object_ref (d->roots[1]);
  options->checksum = gtk_check_button_get_active (GTK_CHECK_BUTTON (d->checksum));
  g_autoptr (GTask) task = g_task_new (d->dialog, d->cancel, on_scanned, d);
  g_task_set_task_data (task, options, options_free);
  g_task_run_in_thread (task, worker);
}

static void
refresh (FolderSync *d)
{
  if (!d->cancel)
    {
      scan (d);
      return;
    }
  stop_scan (d);
  status (d, "Comparison stopped");
  gtk_button_set_label (GTK_BUTTON (d->refresh), "Refresh");
}

static void
update_paths (FolderSync *d)
{
  for (int i = 0; i < 2; i++)
    {
      g_autofree char *path = g_file_get_parse_name (d->roots[i]);
      g_autofree char *text = g_strdup_printf ("%s   %s", i ? "Other" : "Current", path);
      gtk_label_set_text (GTK_LABEL (d->paths[i]), text);
      gtk_widget_set_tooltip_text (d->paths[i], text);
    }
}

static void
load_profile (AdwDialog *parent, GFile *a, GFile *b, guint mode, gboolean checksum)
{
  FolderSync *d = g_object_get_data (G_OBJECT (parent), "folder-sync");
  g_set_object (&d->roots[0], a);
  g_set_object (&d->roots[1], b);
  update_paths (d);
  d->open_profile = TRUE;
  g_signal_handlers_block_by_func (d->mode, show_plan, d);
  g_signal_handlers_block_by_func (d->checksum, scan, d);
  gtk_drop_down_set_selected (GTK_DROP_DOWN (d->mode), mode);
  gtk_check_button_set_active (GTK_CHECK_BUTTON (d->checksum), checksum);
  g_signal_handlers_unblock_by_func (d->mode, show_plan, d);
  g_signal_handlers_unblock_by_func (d->checksum, scan, d);
  scan (d);
}

static void
show_profiles (FolderSync *d)
{
  connections_show_profiles (d->dialog, d->roots[0], d->roots[1],
    gtk_drop_down_get_selected (GTK_DROP_DOWN (d->mode)),
    gtk_check_button_get_active (GTK_CHECK_BUTTON (d->checksum)), load_profile);
}

void
folder_sync_show (FilePanel *active, FilePanel *other)
{
  if (!file_panel_get_location (active) || !file_panel_get_location (other))
    return;
  FolderSync *d = g_new0 (FolderSync, 1);
  d->panels[0] = g_object_ref (active);
  d->panels[1] = g_object_ref (other);
  for (int i = 0; i < 2; i++)
    d->roots[i] = g_object_ref (file_panel_get_location (d->panels[i]));
  d->dialog = adw_dialog_new ();
  d->testing = g_getenv ("COMMANDER_TEST_KEY") && g_getenv ("COMMANDER_TEST_LOG");
  g_object_set_data_full (G_OBJECT (d->dialog), "folder-sync", d, dialog_free);
  g_signal_connect_swapped (d->dialog, "closed", G_CALLBACK (on_closed), d);
  adw_dialog_set_title (d->dialog, "Compare and synchronize folders");
  adw_dialog_set_content_width (d->dialog, 720);
  adw_dialog_set_content_height (d->dialog, 580);
  AdwToolbarView *view = ADW_TOOLBAR_VIEW (adw_toolbar_view_new ());
  adw_dialog_set_child (d->dialog, GTK_WIDGET (view));
  GtkWidget *header = adw_header_bar_new ();
  GtkWidget *profiles = gtk_button_new_with_mnemonic ("_Profiles");
  gtk_widget_set_tooltip_text (profiles, "Save or load sync profiles");
  g_signal_connect_swapped (profiles, "clicked", G_CALLBACK (show_profiles), d);
  adw_header_bar_pack_start (ADW_HEADER_BAR (header), profiles);
  adw_toolbar_view_add_top_bar (view, header);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_bottom (box, 16);
  adw_toolbar_view_set_content (view, box);
  for (int i = 0; i < 2; i++)
    {
      d->paths[i] = gtk_label_new (NULL);
      gtk_label_set_xalign (GTK_LABEL (d->paths[i]), 0);
      gtk_label_set_ellipsize (GTK_LABEL (d->paths[i]), PANGO_ELLIPSIZE_MIDDLE);
      gtk_box_append (GTK_BOX (box), d->paths[i]);
    }
  update_paths (d);

  GtkWidget *controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  const char *modes[] = { "Current → Other", "Other → Current", "Two-way", NULL };
  d->mode = gtk_drop_down_new_from_strings (modes);
  gtk_accessible_update_property (GTK_ACCESSIBLE (d->mode),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "Sync direction", -1);
  d->checksum = gtk_check_button_new_with_label ("SHA-256");
  gtk_widget_set_tooltip_text (d->checksum, "Compare contents instead of size and modification time");
  d->refresh = gtk_button_new_with_label ("Refresh");
  gtk_box_append (GTK_BOX (controls), d->mode);
  gtk_box_append (GTK_BOX (controls), d->checksum);
  gtk_box_append (GTK_BOX (controls), d->refresh);
  gtk_box_append (GTK_BOX (box), controls);
  GtkWidget *note = gtk_label_new ("Includes hidden items. Two-way copies newer and missing items. "
                                   "No deletions. Replacements cannot be undone.");
  gtk_label_set_wrap (GTK_LABEL (note), TRUE);
  gtk_label_set_xalign (GTK_LABEL (note), 0);
  gtk_widget_add_css_class (note, "dim-label");
  gtk_box_append (GTK_BOX (box), note);

  d->list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (d->list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (d->list, "boxed-list");
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), d->list);
  gtk_box_append (GTK_BOX (box), scroll);

  d->select = gtk_check_button_new_with_label ("Select all");
  d->status = gtk_label_new (NULL);
  gtk_label_set_wrap (GTK_LABEL (d->status), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (d->status), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_xalign (GTK_LABEL (d->status), 0);
  gtk_box_append (GTK_BOX (box), d->status);
  GtkWidget *footer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_hexpand (d->select, TRUE);
  gtk_box_append (GTK_BOX (footer), d->select);
  d->apply = gtk_button_new_with_label ("Apply selected");
  gtk_widget_add_css_class (d->apply, "suggested-action");
  gtk_box_append (GTK_BOX (footer), d->apply);
  gtk_box_append (GTK_BOX (box), footer);

  if (d->testing)
    {
      const char *mode = g_getenv ("COMMANDER_TEST_SYNC_MODE");
      gtk_drop_down_set_selected (GTK_DROP_DOWN (d->mode),
                                  !g_strcmp0 (mode, "both") ? 2 : !g_strcmp0 (mode, "reverse"));
      gtk_check_button_set_active (GTK_CHECK_BUTTON (d->checksum),
                                   g_getenv ("COMMANDER_TEST_SYNC_CHECKSUM") != NULL);
    }
  g_signal_connect_swapped (d->mode, "notify::selected", G_CALLBACK (show_plan), d);
  g_signal_connect_swapped (d->checksum, "toggled", G_CALLBACK (scan), d);
  g_signal_connect_swapped (d->refresh, "clicked", G_CALLBACK (refresh), d);
  g_signal_connect_swapped (d->apply, "clicked", G_CALLBACK (apply), d);
  g_signal_connect (d->select, "toggled", G_CALLBACK (select_all), d);
  adw_dialog_present (d->dialog, GTK_WIDGET (active));
  scan (d);
  if (d->testing && g_getenv ("COMMANDER_TEST_SYNC_CANCEL"))
    refresh (d);
}
