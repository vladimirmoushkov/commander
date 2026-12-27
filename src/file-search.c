#include "file-search.h"

#include "config.h"
#include "dialogs.h"
#include "search-engine.h"
#include "window.h"

typedef enum
{
  DATE_CUSTOM, DATE_TODAY, DATE_RECENT, DATE_LAST_WEEK, DATE_LAST_MONTH, N_DATES
} DateRange;

static const char *dates[] = { "Modified", "Today", "Last 7 days", "Last week", "Last month", NULL };
static const char *kinds[] = { "All types", "Files", "Folders", "Links", NULL };

typedef struct
{
  AdwDialog *dialog;
  FilePanel *active, *other;
  GFile *root;
  GtkWidget *entries[SEARCH_N_FIELDS];
  GtkWidget *kind, *mode, *filters;
  GtkWidget *list, *status, *stop;
  GtkWidget *presets, *save_name, *popover;
  GtkWidget *recent, *recent_menu, *clear;
  GtkWidget *match_names, *match_contents, *range;
  GtkWidget *refine, *open_tab, *tools, *results;
  char *status_text, *query, *title;
  GPtrArray *files;
  guint visible;
  GTask *task;
  guint timer, count;
  gboolean testing;
  GFile *reveal;
  FilePanel *target;
} SearchDialog;

static void
cancel_task (SearchDialog *d)
{
  g_clear_handle_id (&d->timer, g_source_remove);
  if (d->task)
    {
      g_cancellable_cancel (g_task_get_cancellable (d->task));
      g_clear_object (&d->task);
    }
}

static void
dialog_free (gpointer data)
{
  SearchDialog *d = data;
  cancel_task (d);
  g_clear_object (&d->reveal);
  g_clear_pointer (&d->files, g_ptr_array_unref);
  g_free (d->status_text);
  g_free (d->query);
  g_free (d->title);
  g_object_unref (d->active);
  g_object_unref (d->other);
  g_object_unref (d->root);
  g_free (d);
}

static void
on_closed (SearchDialog *d)
{
  cancel_task (d);
  if (d->files && gtk_widget_get_root (GTK_WIDGET (d->active)))
    file_panel_open_results (d->active, d->title, d->root, d->files);
  else if (d->reveal && gtk_widget_get_root (GTK_WIDGET (d->target)))
    commander_window_reveal (d->target, d->reveal);
}

static void
reveal (SearchDialog *d, GtkListBoxRow *row, FilePanel *panel)
{
  d->target = panel;
  g_set_object (&d->reveal, g_object_get_data (G_OBJECT (row), "file"));
  cancel_task (d);
  adw_dialog_close (d->dialog);
}

static void
on_row_activated (GtkListBox *list G_GNUC_UNUSED, GtkListBoxRow *row, SearchDialog *d)
{
  reveal (d, row, d->active);
}

static void
on_reveal_other (GtkWidget *button, SearchDialog *d)
{
  GtkWidget *row = gtk_widget_get_ancestor (button, GTK_TYPE_LIST_BOX_ROW);
  reveal (d, GTK_LIST_BOX_ROW (row), d->other);
}

static void
open_tab (SearchDialog *d)
{
  if (!d->visible || d->files || d->task)
    return;
  d->files = g_ptr_array_new_with_free_func (g_object_unref);
  for (GtkWidget *row = gtk_widget_get_first_child (d->list); row;
       row = gtk_widget_get_next_sibling (row))
    if (gtk_widget_get_visible (row))
      g_ptr_array_add (d->files, g_object_ref (g_object_get_data (G_OBJECT (row), "file")));
  adw_dialog_close (d->dialog);
}

static void
update_status (SearchDialog *d)
{
  g_autofree char *status = d->visible < d->count
    ? g_strdup_printf ("%u shown · %s", d->visible, d->status_text) : NULL;
  gtk_widget_set_sensitive (d->open_tab, d->visible > 0 && !d->task);
  gboolean compact = gtk_widget_get_height (GTK_WIDGET (d->dialog)) < 560;
  gboolean filters = gtk_expander_get_expanded (GTK_EXPANDER (d->filters));
  gboolean show = d->count > 0 && !(compact && filters);
  gtk_label_set_text (GTK_LABEL (d->status), d->count && !show
                      ? "Collapse the filters to see your results."
                      : status ? status : d->status_text);
  gtk_widget_set_visible (d->tools, show);
  gtk_widget_set_visible (d->results, show);
}

static void
set_status (SearchDialog *d, const char *text)
{
  g_free (d->status_text);
  d->status_text = g_strdup (text);
  update_status (d);
  if (d->testing)
    g_print ("TEST-SEARCH: %s\n", text);
}

static void
match_row (SearchDialog *d, GtkWidget *row)
{
  const char *path = g_object_get_data (G_OBJECT (row), "path");
  gboolean visible = !d->query || strstr (path, d->query);
  gtk_widget_set_visible (row, visible);
  d->visible += visible;
}

static void
refine_results (SearchDialog *d)
{
  g_free (d->query);
  d->query = g_utf8_casefold (gtk_editable_get_text (GTK_EDITABLE (d->refine)), -1);
  d->visible = 0;
  for (GtkWidget *row = gtk_widget_get_first_child (d->list); row;
       row = gtk_widget_get_next_sibling (row))
    match_row (d, row);
  update_status (d);
}

static void
append_hit (SearchDialog *d, GFile *file)
{
  g_autofree char *relative = g_file_get_relative_path (d->root, file);
  g_autofree char *path = relative ? g_filename_display_name (relative)
                                   : g_file_get_parse_name (file);
  GtkWidget *row = gtk_list_box_row_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *label = gtk_label_new (path);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_margin_start (label, 8);
  gtk_widget_set_hexpand (label, TRUE);
  dialogs_enable_overflow_tooltip (label);
  GtkWidget *button = gtk_button_new_with_label ("Other pane");
  gtk_widget_set_tooltip_text (button, "Show in the other pane");
  gtk_widget_add_css_class (button, "flat");
  g_signal_connect (button, "clicked", G_CALLBACK (on_reveal_other), d);
  gtk_box_append (GTK_BOX (box), label);
  gtk_box_append (GTK_BOX (box), button);
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), box);
  g_object_set_data_full (G_OBJECT (row), "file", g_object_ref (file), g_object_unref);
  g_object_set_data_full (G_OBJECT (row), "path", g_utf8_casefold (path, -1), g_free);
  match_row (d, row);
  gtk_list_box_append (GTK_LIST_BOX (d->list), row);
  d->count++;
  if (d->testing)
    g_print ("TEST-SEARCH-HIT: %s\n", path);
}

static void
stop_search (SearchDialog *d)
{
  cancel_task (d);
  gtk_widget_set_sensitive (d->stop, FALSE);
  g_autofree char *status = g_strdup_printf ("Stopped · %u results", d->count);
  set_status (d, status);
}

/* A fresh task owns a separate queue for every run. Only this main-loop
 * source can touch widgets, and each tick performs a bounded amount of work. */
static gboolean
poll_search (gpointer data)
{
  SearchDialog *d = data;
  gboolean finished = g_task_get_completed (d->task);
  for (int i = 0; i < 32; i++)
    {
      g_autoptr (GFile) file = search_engine_next (d->task);
      if (!file)
        break;
      append_hit (d, file);
      if (i == 31)
        finished = FALSE;
    }
  if (!finished)
    {
      g_autofree char *status = g_strdup_printf ("Searching… · %u results", d->count);
      set_status (d, status);
      return G_SOURCE_CONTINUE;
    }
  d->timer = 0;
  g_autoptr (GError) error = NULL;
  int skipped = g_task_propagate_int (d->task, &error);
  g_clear_object (&d->task);
  gtk_widget_set_sensitive (d->stop, FALSE);
  if (error)
    set_status (d, error->message);
  else
    {
      g_autoptr (GString) status = g_string_new (NULL);
      g_string_append_printf (status, "%u %s", d->count, d->count == 1 ? "result" : "results");
      if (d->count == SEARCH_RESULT_LIMIT)
        g_string_append (status, " · Limit reached, narrow your search");
      if (skipped)
        g_string_append_printf (status, " · %d unreadable items skipped", skipped);
      set_status (d, status->str);
    }
  if (d->testing && g_getenv ("COMMANDER_TEST_SEARCH_WITHIN"))
    {
      gtk_editable_set_text (GTK_EDITABLE (d->refine), g_getenv ("COMMANDER_TEST_SEARCH_WITHIN"));
      g_print ("TEST-SEARCH-VISIBLE: %u\n", d->visible);
    }
  if (d->testing && d->visible && g_getenv ("COMMANDER_TEST_SEARCH_TAB"))
    g_signal_emit_by_name (d->open_tab, "clicked");
  else if (d->testing && d->visible && g_getenv ("COMMANDER_TEST_SEARCH_REVEAL"))
    {
      GtkWidget *visible = gtk_widget_get_first_child (d->list);
      while (!gtk_widget_get_visible (visible))
        visible = gtk_widget_get_next_sibling (visible);
      GtkListBoxRow *row = GTK_LIST_BOX_ROW (visible);
      if (g_str_equal (g_getenv ("COMMANDER_TEST_SEARCH_REVEAL"), "other"))
        g_signal_emit_by_name (gtk_widget_get_last_child (gtk_list_box_row_get_child (row)),
                               "clicked");
      else
        g_signal_emit_by_name (d->list, "row-activated", row);
    }
  return G_SOURCE_REMOVE;
}

/* Relative presets use local calendar days. Save the choice so that
 * "Today" still means today when a search is repeated tomorrow. */
static void
update_dates (SearchDialog *d)
{
  DateRange range = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->range));
  gtk_widget_set_sensitive (d->entries[SEARCH_FROM_DATE], range == DATE_CUSTOM);
  gtk_widget_set_sensitive (d->entries[SEARCH_TO_DATE], range == DATE_CUSTOM);
  if (range == DATE_CUSTOM)
    return;

  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  g_autoptr (GDateTime) first = NULL;
  g_autoptr (GDateTime) last = NULL;
  if (range == DATE_LAST_WEEK)
    {
      last = g_date_time_add_days (now, -g_date_time_get_day_of_week (now));
      first = g_date_time_add_days (last, -6);
    }
  else if (range == DATE_LAST_MONTH)
    {
      last = g_date_time_add_days (now, -g_date_time_get_day_of_month (now));
      first = g_date_time_add_days (last, 1 - g_date_time_get_day_of_month (last));
    }
  else
    {
      last = g_date_time_ref (now);
      first = g_date_time_add_days (now, range == DATE_RECENT ? -6 : 0);
    }
  g_autofree char *from = g_date_time_format (first, "%Y-%m-%d");
  g_autofree char *to = g_date_time_format (last, "%Y-%m-%d");
  gtk_editable_set_text (GTK_EDITABLE (d->entries[SEARCH_FROM_DATE]), from);
  gtk_editable_set_text (GTK_EDITABLE (d->entries[SEARCH_TO_DATE]), to);
}

static void
range_changed (SearchDialog *d)
{
  if (gtk_drop_down_get_selected (GTK_DROP_DOWN (d->range)) == DATE_CUSTOM)
    {
      gtk_editable_set_text (GTK_EDITABLE (d->entries[SEARCH_FROM_DATE]), "");
      gtk_editable_set_text (GTK_EDITABLE (d->entries[SEARCH_TO_DATE]), "");
    }
  update_dates (d);
}

static SearchFlags
get_flags (SearchDialog *d)
{
  return (gtk_check_button_get_active (GTK_CHECK_BUTTON (d->match_names)) ? SEARCH_MATCH_NAME_CASE : 0) |
         (gtk_check_button_get_active (GTK_CHECK_BUTTON (d->match_contents)) ? 0 : SEARCH_FOLD_CONTENTS);
}

static void remember_search (SearchDialog *d);

static void
start_search (SearchDialog *d)
{
  cancel_task (d);
  gtk_list_box_remove_all (GTK_LIST_BOX (d->list));
  d->count = d->visible = 0;
  gtk_editable_set_text (GTK_EDITABLE (d->refine), "");
  update_dates (d);
  const char *fields[SEARCH_N_FIELDS];
  for (int i = 0; i < SEARCH_N_FIELDS; i++)
    fields[i] = gtk_editable_get_text (GTK_EDITABLE (d->entries[i]));
  g_autoptr (GError) error = NULL;
  SearchKind kind = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->kind));
  SearchMode mode = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->mode));
  d->task = search_engine_start_full (d->root, commander_config_get_show_hidden (), fields,
                                      mode, kind, get_flags (d), &error);
  gtk_widget_set_sensitive (d->stop, d->task != NULL);
  if (!d->task)
    {
      gtk_expander_set_expanded (GTK_EXPANDER (d->filters), TRUE);
      set_status (d, error->message);
      return;
    }
  DateRange range = gtk_drop_down_get_selected (GTK_DROP_DOWN (d->range));
  g_free (d->title);
  g_autofree char *name = g_utf8_substring (fields[SEARCH_NAME], 0,
                                          MIN (64, g_utf8_strlen (fields[SEARCH_NAME], -1)));
  d->title = *name ? g_strdup_printf ("Search · %s", name) :
             range != DATE_CUSTOM ? g_strdup_printf ("Modified · %s", dates[range]) :
             g_strdup ("Search results");
  remember_search (d);
  /* Keep the active criteria visible even when the controls fold away. */
  g_autoptr (GString) summary = g_string_new ("More filters");
  if (kind != SEARCH_ANY)
    g_string_append_printf (summary, " · %s", kinds[kind]);
  if (range != DATE_CUSTOM)
    g_string_append_printf (summary, " · %s", dates[range]);
  else if (*fields[SEARCH_FROM_DATE] || *fields[SEARCH_TO_DATE])
    g_string_append (summary, " · Dates");
  if (*fields[SEARCH_MIN_SIZE] || *fields[SEARCH_MAX_SIZE])
    g_string_append (summary, " · Size");
  if (*fields[SEARCH_CONTENTS])
    g_string_append (summary, " · Text");
  if (*fields[SEARCH_EXCLUDE_FOLDERS] || *fields[SEARCH_EXCLUDE_FILES])
    g_string_append (summary, " · Exclusions");
  if (get_flags (d) & SEARCH_MATCH_NAME_CASE)
    g_string_append (summary, " · Exact case");
  gtk_expander_set_label (GTK_EXPANDER (d->filters), summary->str);
  GtkWidget *label = gtk_expander_get_label_widget (GTK_EXPANDER (d->filters));
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  GtkWidget *focus = adw_dialog_get_focus (d->dialog);
  if (focus && gtk_widget_is_ancestor (focus, d->filters))
    gtk_widget_grab_focus (d->entries[SEARCH_NAME]);
  gtk_expander_set_expanded (GTK_EXPANDER (d->filters), FALSE);
  set_status (d, "Searching…");
  d->timer = g_timeout_add (40, poll_search, d);
}

/* Each explicitly saved preset stores its label, mode, kind and fields
 * in SearchField order. The root is always the current pane's folder. */
#define PRESET_KEY "saved-searches"
static GVariant *fallback_presets;

static GVariant *
get_presets (void)
{
  GSettings *settings = commander_config_settings_for (PRESET_KEY);
  if (settings)
    return g_settings_get_value (settings, PRESET_KEY);
  if (!fallback_presets)
    fallback_presets = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE_STRING_ARRAY, NULL, 0));
  return g_variant_ref (fallback_presets);
}

/* The original presets stored three identifiers and six fields. New
 * records append both exclusions, flags and a relative date selection. */
enum
{
  OLD_SIZE = 3 + SEARCH_EXCLUDE_FOLDERS,
  FLAGS_INDEX = 3 + SEARCH_N_FIELDS,
  DATE_INDEX,
  RECORD_SIZE
};

static gboolean
valid_record (const char **values, gsize n)
{
  return (n == OLD_SIZE || n == RECORD_SIZE) &&
         strlen (values[1]) == 1 && strchr ("012", values[1][0]) &&
         strlen (values[2]) == 1 && strchr ("0123", values[2][0]) &&
         (n == OLD_SIZE || (strlen (values[FLAGS_INDEX]) == 1 && strchr ("0123", values[FLAGS_INDEX][0]) &&
                            strlen (values[DATE_INDEX]) == 1 && strchr ("01234", values[DATE_INDEX][0])));
}

static GVariant *
criteria (SearchDialog *d, const char *name)
{
  char mode[] = { '0' + gtk_drop_down_get_selected (GTK_DROP_DOWN (d->mode)), 0 };
  char kind[] = { '0' + gtk_drop_down_get_selected (GTK_DROP_DOWN (d->kind)), 0 };
  char flags[] = { '0' + get_flags (d), 0 };
  char date[] = { '0' + gtk_drop_down_get_selected (GTK_DROP_DOWN (d->range)), 0 };
  const char *values[RECORD_SIZE] = { name, mode, kind };
  for (int i = 0; i < SEARCH_N_FIELDS; i++)
    values[i + 3] = gtk_editable_get_text (GTK_EDITABLE (d->entries[i]));
  if (date[0] != '0')
    values[3 + SEARCH_FROM_DATE] = values[3 + SEARCH_TO_DATE] = "";
  values[FLAGS_INDEX] = flags;
  values[DATE_INDEX] = date;
  return g_variant_new_strv (values, RECORD_SIZE);
}

static void
load_preset (GtkButton *button, SearchDialog *d)
{
  GVariant *preset = g_object_get_data (G_OBJECT (button), "preset");
  gsize n;
  g_autofree const char **values = g_variant_get_strv (preset, &n);
  gboolean recent = !*values[0];
  SearchFlags flags = n == OLD_SIZE ? 0 : values[FLAGS_INDEX][0] - '0';
  DateRange range = n == OLD_SIZE ? DATE_CUSTOM : values[DATE_INDEX][0] - '0';
  gtk_check_button_set_active (GTK_CHECK_BUTTON (d->match_names), !!(flags & SEARCH_MATCH_NAME_CASE));
  gtk_check_button_set_active (GTK_CHECK_BUTTON (d->match_contents), !(flags & SEARCH_FOLD_CONTENTS));
  gtk_drop_down_set_selected (GTK_DROP_DOWN (d->range), range);
  gtk_drop_down_set_selected (GTK_DROP_DOWN (d->mode), values[1][0] - '0');
  gtk_drop_down_set_selected (GTK_DROP_DOWN (d->kind), values[2][0] - '0');
  gtk_editable_set_text (GTK_EDITABLE (d->save_name), values[0]);
  for (int i = 0; i < SEARCH_N_FIELDS; i++)
    gtk_editable_set_text (GTK_EDITABLE (d->entries[i]), i + 3 < (int) n ? values[i + 3] : "");
  gtk_expander_set_expanded (GTK_EXPANDER (d->filters), TRUE);
  gtk_popover_popdown (GTK_POPOVER (recent ? d->recent_menu : d->popover));
  start_search (d);
}

static void refresh_presets (SearchDialog *d);

static void
change_preset (SearchDialog *d, const char *name, gboolean save)
{
  if (!*name)
    return;
  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("aas"));
  g_autoptr (GVariant) presets = get_presets ();
  for (gsize i = 0; i < g_variant_n_children (presets); i++)
    {
      g_autoptr (GVariant) preset = g_variant_get_child_value (presets, i);
      g_autofree const char **values = g_variant_get_strv (preset, NULL);
      if (values[0] && !g_str_equal (name, values[0]))
        g_variant_builder_add_value (&builder, preset);
    }
  if (save)
    g_variant_builder_add_value (&builder, criteria (d, name));
  g_autoptr (GVariant) updated = g_variant_ref_sink (g_variant_builder_end (&builder));
  GSettings *settings = commander_config_settings_for (PRESET_KEY);
  if (settings)
    {
      if (!g_settings_set_value (settings, PRESET_KEY, updated))
        {
          set_status (d, "Could not update saved searches.");
          return;
        }
    }
  else
    {
      g_clear_pointer (&fallback_presets, g_variant_unref);
      fallback_presets = g_variant_ref (updated);
    }
  refresh_presets (d);
  gtk_editable_set_text (GTK_EDITABLE (d->save_name), "");
}

static void
save_preset (SearchDialog *d)
{
  change_preset (d, gtk_editable_get_text (GTK_EDITABLE (d->save_name)), TRUE);
}

static void
delete_preset (GtkButton *button, SearchDialog *d)
{
  change_preset (d, g_object_get_data (G_OBJECT (button), "name"), FALSE);
}

static void
refresh_presets (SearchDialog *d)
{
  gtk_list_box_remove_all (GTK_LIST_BOX (d->presets));
  g_autoptr (GVariant) presets = get_presets ();
  for (gsize i = 0; i < g_variant_n_children (presets); i++)
    {
      g_autoptr (GVariant) preset = g_variant_get_child_value (presets, i);
      gsize n;
      g_autofree const char **values = g_variant_get_strv (preset, &n);
      if (!valid_record (values, n) || !*values[0])
        continue;
      GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
      GtkWidget *load = gtk_button_new_with_label (values[0]);
      gtk_widget_set_hexpand (load, TRUE);
      gtk_widget_add_css_class (load, "flat");
      g_object_set_data_full (G_OBJECT (load), "preset", g_variant_ref (preset),
                              (GDestroyNotify) g_variant_unref);
      g_signal_connect (load, "clicked", G_CALLBACK (load_preset), d);
      GtkWidget *remove = gtk_button_new_from_icon_name ("user-trash-symbolic");
      gtk_widget_set_tooltip_text (remove, "Remove saved search");
      g_object_set_data_full (G_OBJECT (remove), "name", g_strdup (values[0]), g_free);
      g_signal_connect (remove, "clicked", G_CALLBACK (delete_preset), d);
      gtk_box_append (GTK_BOX (row), load);
      gtk_box_append (GTK_BOX (row), remove);
      gtk_list_box_append (GTK_LIST_BOX (d->presets), row);
    }
}

static GtkWidget *
preset_button (SearchDialog *d)
{
  GtkWidget *menu = gtk_menu_button_new ();
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (menu), "starred-symbolic");
  gtk_widget_set_tooltip_text (menu, "Saved searches");
  d->popover = gtk_popover_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *save_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  d->save_name = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (d->save_name), "Search name");
  gtk_entry_set_max_length (GTK_ENTRY (d->save_name), 48);
  gtk_widget_set_hexpand (d->save_name, TRUE);
  GtkWidget *save = gtk_button_new_with_label ("Save");
  gtk_widget_set_tooltip_text (save, "Save or replace these criteria by name");
  g_signal_connect_swapped (save, "clicked", G_CALLBACK (save_preset), d);
  g_signal_connect_swapped (d->save_name, "activate", G_CALLBACK (save_preset), d);
  gtk_box_append (GTK_BOX (save_row), d->save_name);
  gtk_box_append (GTK_BOX (save_row), save);
  gtk_box_append (GTK_BOX (box), save_row);
  d->presets = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (d->presets), GTK_SELECTION_NONE);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), 240);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), d->presets);
  gtk_box_append (GTK_BOX (box), scroll);
  gtk_popover_set_child (GTK_POPOVER (d->popover), box);
  gtk_menu_button_set_popover (GTK_MENU_BUTTON (menu), d->popover);
  refresh_presets (d);
  return menu;
}

/* History is local to this process unless the user opts into saving
 * criteria. No root path or result list belongs in a history record. */
#define HISTORY_LIMIT 12
static GVariant *session_history;

static GSettings *
history_settings (void)
{
  GSettings *settings = commander_config_settings_for ("search-history");
  if (settings && commander_config_settings_for ("remember-searches"))
    {
      if (g_settings_get_boolean (settings, "remember-searches"))
        return settings;
      g_autoptr (GVariant) saved = g_settings_get_user_value (settings, "search-history");
      if (saved)
        g_settings_reset (settings, "search-history");
    }
  return NULL;
}

static GVariant *
history_get (void)
{
  GSettings *settings = history_settings ();
  if (settings)
    return g_settings_get_value (settings, "search-history");
  if (session_history)
    return g_variant_ref (session_history);
  return g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE_STRING_ARRAY, NULL, 0));
}

static void
remember_search (SearchDialog *d)
{
  for (int i = 0; i < SEARCH_N_FIELDS; i++)
    if (strstr (gtk_editable_get_text (GTK_EDITABLE (d->entries[i])), "://"))
      return;
  g_autoptr (GVariant) search = g_variant_ref_sink (criteria (d, ""));
  g_autoptr (GVariant) previous = history_get ();
  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("aas"));
  g_variant_builder_add_value (&builder, search);
  guint count = 1;
  for (gsize i = 0; i < g_variant_n_children (previous) && count < HISTORY_LIMIT; i++)
    {
      g_autoptr (GVariant) item = g_variant_get_child_value (previous, i);
      if (!g_variant_equal (item, search))
        {
          g_variant_builder_add_value (&builder, item);
          count++;
        }
    }
  g_autoptr (GVariant) updated = g_variant_ref_sink (g_variant_builder_end (&builder));
  g_clear_pointer (&session_history, g_variant_unref);
  GSettings *settings = history_settings ();
  if (settings)
    g_settings_set_value (settings, "search-history", updated);
  else
    session_history = g_variant_ref (updated);
  if (d->testing)
    g_print ("TEST-SEARCH-HISTORY: %u\n", count);
}

static void
clear_history (SearchDialog *d)
{
  GSettings *settings = history_settings ();
  if (settings)
    g_settings_reset (settings, "search-history");
  g_clear_pointer (&session_history, g_variant_unref);
  gtk_popover_popdown (GTK_POPOVER (d->recent_menu));
  gtk_list_box_remove_all (GTK_LIST_BOX (d->recent));
}

static void
list_history (SearchDialog *d)
{
  gtk_list_box_remove_all (GTK_LIST_BOX (d->recent));
  g_autoptr (GVariant) history = history_get ();
  gboolean empty = TRUE;
  for (gsize i = 0; i < MIN (HISTORY_LIMIT, g_variant_n_children (history)); i++)
    {
      g_autoptr (GVariant) item = g_variant_get_child_value (history, i);
      gsize n;
      g_autofree const char **v = g_variant_get_strv (item, &n);
      if (n != RECORD_SIZE || !valid_record (v, n) || *v[0])
        continue;
      g_autoptr (GString) text = g_string_new (kinds[v[2][0] - '0']);
      const char *names[] = { "Name", "Text", "Min KiB", "Max KiB", "From", "To",
                              "Except folders", "Except files" };
      for (int j = 0; j < SEARCH_N_FIELDS; j++)
        if (*v[3 + j])
          g_string_append_printf (text, " · %s %s", names[j], v[3 + j]);
      if (v[DATE_INDEX][0] != '0')
        g_string_append_printf (text, " · %s", dates[v[DATE_INDEX][0] - '0']);
      GtkWidget *load = gtk_button_new ();
      GtkWidget *label = gtk_label_new (text->str);
      gtk_label_set_xalign (GTK_LABEL (label), 0);
      gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
      dialogs_enable_overflow_tooltip (label);
      gtk_button_set_child (GTK_BUTTON (load), label);
      gtk_widget_add_css_class (load, "flat");
      g_object_set_data_full (G_OBJECT (load), "preset", g_variant_ref (item),
                              (GDestroyNotify) g_variant_unref);
      g_signal_connect (load, "clicked", G_CALLBACK (load_preset), d);
      gtk_list_box_append (GTK_LIST_BOX (d->recent), load);
      empty = FALSE;
    }
  if (empty)
    gtk_list_box_append (GTK_LIST_BOX (d->recent), gtk_label_new ("No recent searches"));
  gtk_widget_set_sensitive (d->clear, !empty);
}

static GtkWidget *
history_button (SearchDialog *d)
{
  GtkWidget *menu = gtk_menu_button_new ();
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (menu), "document-open-recent-symbolic");
  gtk_widget_set_tooltip_text (menu, "Recent searches");
  d->recent_menu = gtk_popover_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *title = gtk_label_new (history_settings () ? "Recent searches" : "Recent searches this session");
  gtk_widget_add_css_class (title, "heading");
  gtk_box_append (GTK_BOX (box), title);
  d->recent = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (d->recent), GTK_SELECTION_NONE);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_min_content_width (GTK_SCROLLED_WINDOW (scroll), 256);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), 220);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), d->recent);
  gtk_box_append (GTK_BOX (box), scroll);
  d->clear = gtk_button_new_with_label ("Clear search history");
  g_signal_connect_swapped (d->clear, "clicked", G_CALLBACK (clear_history), d);
  gtk_box_append (GTK_BOX (box), d->clear);
  gtk_popover_set_child (GTK_POPOVER (d->recent_menu), box);
  g_signal_connect_swapped (d->recent_menu, "show", G_CALLBACK (list_history), d);
  gtk_menu_button_set_popover (GTK_MENU_BUTTON (menu), d->recent_menu);
  return menu;
}

static GtkWidget *
new_field (SearchDialog *d, SearchField field, const char *placeholder)
{
  GtkWidget *entry = d->entries[field] = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (entry), placeholder);
  gtk_entry_set_max_length (GTK_ENTRY (entry), 1024);
  gtk_editable_set_width_chars (GTK_EDITABLE (entry), 8);
  gtk_widget_set_hexpand (entry, TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (entry), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  placeholder, -1);
  g_signal_connect_swapped (entry, "activate", G_CALLBACK (start_search), d);
  return entry;
}

static GtkWidget *
filter_controls (SearchDialog *d)
{
  GtkWidget *grid = gtk_grid_new ();
  gtk_grid_set_column_spacing (GTK_GRID (grid), 6);
  gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
  gtk_widget_set_margin_top (grid, 6);
  d->kind = gtk_drop_down_new_from_strings (kinds);
  gtk_widget_set_tooltip_text (d->kind, "Type of result");
  gtk_grid_attach (GTK_GRID (grid), d->kind, 0, 0, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_CONTENTS, "Contains text"), 1, 0, 2, 1);
  gtk_grid_attach (GTK_GRID (grid), gtk_label_new ("Match case"), 0, 1, 1, 1);
  d->match_names = gtk_check_button_new_with_label ("Names");
  gtk_widget_set_tooltip_text (d->match_names, "Match case in names and exclusion patterns");
  d->match_contents = gtk_check_button_new_with_label ("Contents");
  gtk_widget_set_tooltip_text (d->match_contents, "Match case in the text inside files");
  gtk_check_button_set_active (GTK_CHECK_BUTTON (d->match_contents), TRUE);
  gtk_grid_attach (GTK_GRID (grid), d->match_names, 1, 1, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), d->match_contents, 2, 1, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), gtk_label_new ("Size (KiB)"), 0, 2, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_MIN_SIZE, "Minimum"), 1, 2, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_MAX_SIZE, "Maximum"), 2, 2, 1, 1);
  d->range = gtk_drop_down_new_from_strings (dates);
  gtk_widget_set_tooltip_text (d->range, "Date modified");
  gtk_grid_attach (GTK_GRID (grid), d->range, 0, 3, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_FROM_DATE, "From YYYY-MM-DD"), 1, 3, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_TO_DATE, "To YYYY-MM-DD"), 2, 3, 1, 1);
  g_signal_connect_swapped (d->range, "notify::selected", G_CALLBACK (range_changed), d);
  gtk_grid_attach (GTK_GRID (grid), gtk_label_new ("Skip folders"), 0, 4, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_EXCLUDE_FOLDERS, "build, cache*, node_modules"),
                   1, 4, 2, 1);
  gtk_grid_attach (GTK_GRID (grid), gtk_label_new ("Skip files"), 0, 5, 1, 1);
  gtk_grid_attach (GTK_GRID (grid), new_field (d, SEARCH_EXCLUDE_FILES, "*.tmp, *.bak"),
                   1, 5, 2, 1);
  gtk_widget_set_tooltip_text (d->entries[SEARCH_EXCLUDE_FOLDERS],
                               "Skip matching folders and their contents. Separate name patterns with commas.");
  gtk_widget_set_tooltip_text (d->entries[SEARCH_EXCLUDE_FILES],
                               "Skip matching file names. Separate patterns with commas.");
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), 256);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), grid);
  d->filters = gtk_expander_new ("More filters");
  gtk_expander_set_child (GTK_EXPANDER (d->filters), scroll);
  return d->filters;
}

/* Fill and activate the actual controls under the headless key driver. */
static void
test_search (SearchDialog *d)
{
  d->testing = TRUE;
  const char *vars[] = { "COMMANDER_TEST_SEARCH", "COMMANDER_TEST_SEARCH_CONTENTS",
                         "COMMANDER_TEST_SEARCH_MIN", "COMMANDER_TEST_SEARCH_MAX",
                         "COMMANDER_TEST_SEARCH_FROM", "COMMANDER_TEST_SEARCH_TO",
                         "COMMANDER_TEST_SEARCH_SKIP_DIRS", "COMMANDER_TEST_SEARCH_SKIP_FILES" };
  if (g_getenv ("COMMANDER_TEST_SEARCH_MATCH_NAMES"))
    gtk_check_button_set_active (GTK_CHECK_BUTTON (d->match_names), TRUE);
  if (g_getenv ("COMMANDER_TEST_SEARCH_FOLD_CONTENTS"))
    gtk_check_button_set_active (GTK_CHECK_BUTTON (d->match_contents), FALSE);
  if (g_getenv ("COMMANDER_TEST_SEARCH_RANGE"))
    gtk_drop_down_set_selected (GTK_DROP_DOWN (d->range), atoi (g_getenv ("COMMANDER_TEST_SEARCH_RANGE")));
  if (g_getenv ("COMMANDER_TEST_SEARCH_HISTORY"))
    {
      list_history (d);
      if (g_str_equal (g_getenv ("COMMANDER_TEST_SEARCH_HISTORY"), "clear"))
        g_signal_emit_by_name (d->clear, "clicked");
      else
        {
          GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (d->recent), 0);
          GtkWidget *load = gtk_list_box_row_get_child (row);
          if (GTK_IS_BUTTON (load))
            g_signal_emit_by_name (load, "clicked");
        }
      return;
    }
  for (int i = 0; i < SEARCH_N_FIELDS; i++)
    if (g_getenv (vars[i]))
      gtk_editable_set_text (GTK_EDITABLE (d->entries[i]), g_getenv (vars[i]));
  const char *mode = g_getenv ("COMMANDER_TEST_SEARCH_MODE");
  const char *kind = g_getenv ("COMMANDER_TEST_SEARCH_KIND");
  if (mode)
    gtk_drop_down_set_selected (GTK_DROP_DOWN (d->mode), atoi (mode));
  if (kind)
    gtk_drop_down_set_selected (GTK_DROP_DOWN (d->kind), atoi (kind));
  if (g_getenv ("COMMANDER_TEST_SEARCH_CANCEL"))
    {
      start_search (d);
      g_signal_emit_by_name (d->stop, "clicked");
    }
  if (g_getenv ("COMMANDER_TEST_SEARCH_SAVE"))
    {
      gtk_editable_set_text (GTK_EDITABLE (d->save_name), "Fixture");
      g_signal_emit_by_name (d->save_name, "activate");
      gtk_editable_set_text (GTK_EDITABLE (d->entries[SEARCH_NAME]), "no longer the same");
      GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (d->presets), 0);
      g_signal_emit_by_name (gtk_widget_get_first_child (gtk_list_box_row_get_child (row)),
                             "clicked");
    }
  else
    g_signal_emit_by_name (d->entries[SEARCH_NAME], "activate");
}

static void
show_search (FilePanel *active, FilePanel *other, gboolean recent)
{
  GFile *root = file_panel_get_location (active);
  if (!root)
    return;
  SearchDialog *d = g_new0 (SearchDialog, 1);
  d->root = g_object_ref (root);
  d->active = g_object_ref (active);
  d->other = g_object_ref (other);
  d->dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (d->dialog), "search", d, dialog_free);
  g_signal_connect_swapped (d->dialog, "closed", G_CALLBACK (on_closed), d);
  adw_dialog_set_title (d->dialog, "Find files");
  adw_dialog_set_content_width (d->dialog, 680);
  adw_dialog_set_content_height (d->dialog, 610);
  GtkWidget *view = adw_toolbar_view_new ();
  GtkWidget *bar = adw_header_bar_new ();
  adw_header_bar_pack_start (ADW_HEADER_BAR (bar), preset_button (d));
  adw_header_bar_pack_start (ADW_HEADER_BAR (bar), history_button (d));
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (view), bar);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_bottom (box, 16);
  g_autofree char *path = g_file_get_parse_name (root);
  g_autofree char *scope = g_strdup_printf ("In %s and its subfolders", path);
  GtkWidget *folder = gtk_label_new (scope);
  gtk_label_set_ellipsize (GTK_LABEL (folder), PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (folder);
  gtk_widget_add_css_class (folder, "dim-label");
  gtk_box_append (GTK_BOX (box), folder);
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  const char *modes[] = { "Contains", "Glob", "Regex", NULL };
  d->mode = gtk_drop_down_new_from_strings (modes);
  gtk_widget_set_tooltip_text (d->mode, "Name matching mode");
  gtk_box_append (GTK_BOX (row), d->mode);
  gtk_box_append (GTK_BOX (row), new_field (d, SEARCH_NAME, "File or folder name"));
  GtkWidget *find = gtk_button_new_with_label ("Find");
  gtk_widget_add_css_class (find, "suggested-action");
  gtk_widget_set_tooltip_text (find, "Start a new search");
  g_signal_connect_swapped (find, "clicked", G_CALLBACK (start_search), d);
  gtk_box_append (GTK_BOX (row), find);
  d->stop = gtk_button_new_from_icon_name ("media-playback-stop-symbolic");
  gtk_widget_set_sensitive (d->stop, FALSE);
  gtk_widget_set_tooltip_text (d->stop, "Stop search and keep results");
  g_signal_connect_swapped (d->stop, "clicked", G_CALLBACK (stop_search), d);
  gtk_box_append (GTK_BOX (row), d->stop);
  gtk_box_append (GTK_BOX (box), row);
  gtk_box_append (GTK_BOX (box), filter_controls (d));
  d->tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  d->refine = gtk_search_entry_new ();
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (d->refine), "Search within results");
  gtk_widget_set_hexpand (d->refine, TRUE);
  gtk_editable_set_width_chars (GTK_EDITABLE (d->refine), 6);
  gtk_accessible_update_property (GTK_ACCESSIBLE (d->refine), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  "Filter results by path", -1);
  g_signal_connect_swapped (d->refine, "changed", G_CALLBACK (refine_results), d);
  d->open_tab = gtk_button_new_with_label ("Open results in tab");
  gtk_widget_set_tooltip_text (d->open_tab, "Open the visible results together in a new tab");
  g_signal_connect_swapped (d->open_tab, "clicked", G_CALLBACK (open_tab), d);
  gtk_box_append (GTK_BOX (d->tools), d->refine);
  gtk_box_append (GTK_BOX (d->tools), d->open_tab);
  gtk_box_append (GTK_BOX (box), d->tools);
  d->status = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (d->status), 0);
  gtk_label_set_wrap (GTK_LABEL (d->status), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (d->status), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_lines (GTK_LABEL (d->status), 2);
  gtk_label_set_ellipsize (GTK_LABEL (d->status), PANGO_ELLIPSIZE_END);
  gtk_box_append (GTK_BOX (box), d->status);
  d->list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (d->list), GTK_SELECTION_NONE);
  gtk_list_box_set_show_separators (GTK_LIST_BOX (d->list), TRUE);
  g_signal_connect (d->list, "row-activated", G_CALLBACK (on_row_activated), d);
  d->results = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (d->results, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (d->results), d->list);
  gtk_box_append (GTK_BOX (box), d->results);
  gtk_expander_set_expanded (GTK_EXPANDER (d->filters), TRUE);
  g_signal_connect_swapped (d->filters, "notify::expanded", G_CALLBACK (update_status), d);
  set_status (d, "Find files by name or use filters to search by date, size or content.");
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (view), box);
  adw_dialog_set_child (d->dialog, view);
  adw_dialog_set_focus (d->dialog, d->entries[SEARCH_NAME]);
  adw_dialog_present (d->dialog, GTK_WIDGET (active));
  if (recent)
    {
      d->testing = g_getenv ("COMMANDER_TEST_KEY") != NULL;
      gtk_drop_down_set_selected (GTK_DROP_DOWN (d->kind), SEARCH_FILE);
      gtk_drop_down_set_selected (GTK_DROP_DOWN (d->range), DATE_RECENT);
      start_search (d);
    }
  else if (g_getenv ("COMMANDER_TEST_KEY") && g_getenv ("COMMANDER_TEST_SEARCH"))
    test_search (d);
}

void
file_search_show (FilePanel *active, FilePanel *other)
{
  show_search (active, other, FALSE);
}

void
file_search_recent (FilePanel *active, FilePanel *other)
{
  show_search (active, other, TRUE);
}
