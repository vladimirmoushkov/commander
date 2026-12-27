#include "panel.h"
#include "config.h"
#include "file-tags.h"
#include "places.h"
#include "command-menu.h"
#include "commands.h"
#include "dialogs.h"
#include "operations.h"
#include "window.h"
#include "archives.h"

#include <vte/vte.h>
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>

/* The notebook owns one snapshot per page. Only the active page uses the
 * panel's listing, so window actions and the model chain stay connected. */
typedef struct
{
  GFile *location;
  GPtrArray *results;  /* immutable snapshot, NULL for an ordinary folder */
  GArray *groups;
  GQueue back;
  GQueue forward;
  GtkWidget *title;
  GtkWidget *close;
  char *alias;
  gboolean pinned;
  gboolean locked;
  gboolean restoring;
  GtkWidget *filter_entry;
  gboolean filter_open;
  DirectorySortField sort_field;
  gboolean ascending;
  GHashTable *selected;
  GFile *reveal;       /* unfinished reveal belongs to this tab */
  double scroll;
} FolderTab;

struct _FilePanel
{
  GtkBox parent_instance;

  DirectoryModel *model;
  GtkWidget *view;
  GtkWidget *details;
  GtkWidget *empty;
  GtkWidget *empty_text;
  GtkWidget *empty_actions;
  GtkWidget *clear_filter;
  GtkWidget *crumbs;
  int crumb_count;
  gboolean visible_columns[DIR_SORT_MODE + 1];
  gboolean loading_widths;
  GSimpleActionGroup *column_actions;
  GQueue closed_tabs;
  GtkWidget *name_hint;
  gboolean dblclick_pending;    /* the next activate is a double-click */
  GtkWidget *popover_bin;
  GtkWidget *role_label;
  GtkWidget *path_label;
  GtkWidget *path_label_btn;
  GtkWidget *path_entry;
  GtkWidget *path_menu;
  GtkWidget *up_button;
  gboolean path_editing;
  gboolean compact;
  GtkWidget *hist_back;
  GtkWidget *hist_forward;
  GtkWidget *filter_toggle;
  GtkNotebook *tabs;
  GtkWidget *new_tab_button;
  GtkWidget *reveal_button;
  FolderTab *tab;               /* borrowed from the current page */
  gboolean filter_active;      /* TRUE while the quick filter hides rows */
  GtkWidget *selection_label;
  GtkWidget *status_label;
  GtkWidget *free_label;
  GCancellable *space_query;
  guint scroll_source;
  GtkWidget *terminal;
  GtkWidget *terminal_area;     /* header + VTE + find bar (docked) */
  GtkWidget *terminal_toggle;
  GtkWidget *term_badge;
  char *term_badge_class;
  GtkWidget *term_path_label;
  GtkWidget *term_copy_cd;
  GtkWidget *term_search_bar;
  GtkWidget *term_search_entry;
  gboolean term_search_active;
  gboolean term_at_prompt;     /* a fresh prompt, consumed by any input */
  GPid term_pid;
  GCancellable *term_spawn;
  GtkWidget *scroller;
  GtkWidget *listing;          /* popover bin wrapping the listing */
  GtkWidget *footer;
  gboolean terminal_spawned;
  gboolean scroll_pending;
  GtkColumnViewColumn *sort_columns[DIR_SORT_MODE + 1]; /* U2, by field */
  DirectorySortField sort_field;   /* U2 current sort field/direction */
  gboolean sort_ascending;
  char type_buf[32];               /* U3 accumulated type-ahead run */
  guint type_len;
  gint64 type_last_us;             /* U3 monotonic time of the last char */
  char *debug_state;               /* file_panel_debug_state() buffer */
};

G_DEFINE_FINAL_TYPE (FilePanel, file_panel, GTK_TYPE_BOX)

enum
{
  PROP_MODEL = 1,
  FILE_PANEL_N_PROPS
};

/* Signals towards the hosting window. */
enum
{
  TERMINAL_REQUESTED,   /* the path-bar button was clicked */
  TERMINAL_CLOSED,      /* the shell exited or was killed */
  MAXIMIZE_REQUESTED,   /* the pane header's maximize button */
  TAB_CHANGED,
  FOLDER_CHANGED,
  FILE_PANEL_N_SIGNALS
};

static guint file_panel_signals[FILE_PANEL_N_SIGNALS];

static GParamSpec *file_panel_params[FILE_PANEL_N_PROPS];

/* ------------------------------------------------------------------ */
/* Row factories                                                       */
/* ------------------------------------------------------------------ */

static void setup_cell_drag (GtkWidget *cell, GtkListItem *item, FilePanel *self);

/* Show clipped names inside the listing. This keeps the full name available
 * without opening a native popup over a moving or recycled row. */
static gboolean
show_name_hint (gpointer data)
{
  GtkWidget *label = gtk_event_controller_get_widget (data);
  if (!label || !gtk_widget_get_mapped (label) ||
      !gtk_event_controller_motion_contains_pointer (data))
    return G_SOURCE_REMOVE;
  FilePanel *panel = FILE_PANEL (gtk_widget_get_ancestor (label, FILE_TYPE_PANEL));
  graphene_rect_t bounds;
  if (!panel || !pango_layout_is_ellipsized (gtk_label_get_layout (GTK_LABEL (label))) ||
      !gtk_widget_compute_bounds (label, panel->listing, &bounds))
    return G_SOURCE_REMOVE;

  GtkWidget *hint = panel->name_hint;
  gboolean above = bounds.origin.y + bounds.size.height / 2 > gtk_widget_get_height (panel->listing) / 2;
  gtk_widget_set_valign (hint, above ? GTK_ALIGN_START : GTK_ALIGN_END);
  gtk_label_set_text (GTK_LABEL (hint), gtk_label_get_text (GTK_LABEL (label)));
  gtk_widget_set_visible (hint, TRUE);
  return G_SOURCE_REMOVE;
}

static void
queue_name_hint (GtkEventControllerMotion *motion, double x, double y, gpointer data)
{
  (void) x;
  (void) y;
  (void) data;
  /* Let rows settle after a resize. Passing over a column shouldn't
   * flash a caption for each row along the way. */
  g_timeout_add_full (G_PRIORITY_DEFAULT, 450, show_name_hint, g_object_ref (motion), g_object_unref);
}

static void
hide_name_hint (GtkEventControllerMotion *motion, GtkWidget *hint)
{
  (void) motion;
  gtk_widget_set_visible (hint, FALSE);
}

static void
name_factory_setup (GtkSignalListItemFactory *factory,
                    GtkListItem *item,
                    gpointer user_data)
{
  (void) factory;
  gtk_list_item_set_activatable (item, TRUE);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *icon = gtk_image_new ();
  GtkWidget *label = gtk_label_new (NULL);

  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_hexpand (label, TRUE);
  FilePanel *panel = FILE_PANEL (user_data);
  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter", G_CALLBACK (queue_name_hint), NULL);
  g_signal_connect_object (motion, "leave", G_CALLBACK (hide_name_hint), panel->name_hint, 0);
  gtk_widget_add_controller (label, motion);

  gtk_box_append (GTK_BOX (box), icon);
  GtkWidget *text = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *context = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (context), 0);
  gtk_label_set_ellipsize (GTK_LABEL (context), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_add_css_class (context, "caption");
  file_tags_setup_caption (item, context);
  dialogs_enable_overflow_tooltip (context);
  gtk_box_append (GTK_BOX (text), label);
  gtk_box_append (GTK_BOX (text), context);
  gtk_box_append (GTK_BOX (box), text);
  setup_cell_drag (box, item, user_data);
  gtk_list_item_set_child (item, box);
}

static void
name_factory_bind (GtkSignalListItemFactory *factory,
                   GtkListItem *item,
                   gpointer user_data)
{
  (void) factory;
  (void) user_data;
  DirEntry *entry = DIR_ENTRY (gtk_list_item_get_item (item));
  GtkWidget *box = gtk_list_item_get_child (item);
  GtkWidget *icon = gtk_widget_get_first_child (box);
  GtkWidget *label = gtk_widget_get_first_child (gtk_widget_get_next_sibling (icon));
  GFileInfo *info = dir_entry_get_info (entry);

  if (dir_entry_is_parent (entry))
    {
      gtk_image_set_from_icon_name (GTK_IMAGE (icon), "go-up-symbolic");
    }
  else
    {
      const char *type = g_file_info_get_attribute_string (
        info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
      g_autoptr(GIcon) gicon = type != NULL ? g_content_type_get_icon (type) : NULL;
      if (gicon != NULL)
        gtk_image_set_from_gicon (GTK_IMAGE (icon), gicon);
      else
        gtk_image_set_from_icon_name (GTK_IMAGE (icon), "text-x-generic-symbolic");
    }

  gtk_label_set_text (GTK_LABEL (label), dir_entry_get_display_name (entry));
}

static void
size_factory_setup (GtkSignalListItemFactory *factory,
                    GtkListItem *item,
                    gpointer user_data)
{
  (void) factory;
  (void) user_data;
  GtkWidget *label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (label), 1.0);
  setup_cell_drag (label, item, user_data);
  gtk_list_item_set_child (item, label);
}

static void
size_factory_bind (GtkSignalListItemFactory *factory,
                   GtkListItem *item,
                   gpointer user_data)
{
  (void) factory;
  (void) user_data;
  DirEntry *entry = DIR_ENTRY (gtk_list_item_get_item (item));
  GtkWidget *label = gtk_list_item_get_child (item);
  GFileInfo *info = dir_entry_get_info (entry);

  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY ||
      !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
    {
      gtk_label_set_text (GTK_LABEL (label), "");
      return;
    }

  g_autofree char *size =
    g_format_size_full (g_file_info_get_size (info), G_FORMAT_SIZE_DEFAULT);
  gtk_label_set_text (GTK_LABEL (label), size);
}

static void
modified_factory_setup (GtkSignalListItemFactory *factory,
                        GtkListItem *item,
                        gpointer user_data)
{
  (void) factory;
  (void) user_data;
  GtkWidget *label = gtk_label_new (NULL);
  setup_cell_drag (label, item, user_data);
  gtk_list_item_set_child (item, label);
}

static void
modified_factory_bind (GtkSignalListItemFactory *factory,
                       GtkListItem *item,
                       gpointer user_data)
{
  (void) factory;
  (void) user_data;
  DirEntry *entry = DIR_ENTRY (gtk_list_item_get_item (item));
  GtkWidget *label = gtk_list_item_get_child (item);
  GFileInfo *info = dir_entry_get_info (entry);

  g_autoptr(GDateTime) mtime = g_file_info_get_modification_date_time (info);
  if (mtime == NULL)
    {
      gtk_label_set_text (GTK_LABEL (label), "");
      return;
    }

  g_autofree char *text = g_date_time_format (mtime, "%d.%m.%Y %H:%M");
  gtk_label_set_text (GTK_LABEL (label), text);
}

static void
append_rwx (char *buf, guint32 mode, int shift)
{
  buf[0] = (mode & (S_IRUSR >> shift)) ? 'r' : '-';
  buf[1] = (mode & (S_IWUSR >> shift)) ? 'w' : '-';
  buf[2] = (mode & (S_IXUSR >> shift)) ? 'x' : '-';
}

static void
mode_factory_setup (GtkSignalListItemFactory *factory,
                    GtkListItem *item,
                    gpointer user_data)
{
  (void) factory;
  (void) user_data;
  GtkWidget *label = gtk_label_new (NULL);
  setup_cell_drag (label, item, user_data);
  gtk_list_item_set_child (item, label);
}

static void
mode_factory_bind (GtkSignalListItemFactory *factory,
                   GtkListItem *item,
                   gpointer user_data)
{
  (void) factory;
  (void) user_data;
  DirEntry *entry = DIR_ENTRY (gtk_list_item_get_item (item));
  GtkWidget *label = gtk_list_item_get_child (item);
  GFileInfo *info = dir_entry_get_info (entry);

  guint32 mode =
    g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE);
  if (mode == 0)
    {
      gtk_label_set_text (GTK_LABEL (label), "");
      return;
    }

  char buf[11] = "----------";
  GFileType type = g_file_info_get_file_type (info);
  buf[0] = type == G_FILE_TYPE_DIRECTORY ? 'd'
         : type == G_FILE_TYPE_SYMBOLIC_LINK ? 'l'
         : '-';
  append_rwx (&buf[1], mode, 0);
  append_rwx (&buf[4], mode, 3);
  append_rwx (&buf[7], mode, 6);
  if (mode & S_ISUID)
    buf[3] = (mode & S_IXUSR) ? 's' : 'S';
  if (mode & S_ISGID)
    buf[6] = (mode & S_IXGRP) ? 's' : 'S';
  if (mode & S_ISVTX)
    buf[9] = (mode & S_IXOTH) ? 't' : 'T';
  gtk_label_set_text (GTK_LABEL (label), buf);
}

/* ------------------------------------------------------------------ */
/* Panel actions                                                       */
/* ------------------------------------------------------------------ */

/* Directories are counted but their inode sizes are not file contents.
 * Omit the byte count if there are no files, or a size is unknown. */
static void
file_panel_update_footer (FilePanel *self)
{
  guint total = file_panel_filter_count (self);
  gboolean results = file_panel_is_results (self);
  gboolean empty = !total && file_panel_get_location (self) &&
                   (results || !directory_model_get_error_message (self->model));
  gtk_widget_set_visible (self->empty, empty);
  if (empty)
    {
      gtk_label_set_text (GTK_LABEL (self->empty_text), self->filter_active ? "No matching files" :
                          results ? "No results available" : "This folder is empty");
      file_panel_update_layout (self);
    }
  guint selected = file_panel_count_selected (self);
  gtk_widget_set_sensitive (self->reveal_button, results && selected == 1);
  g_autoptr(GtkBitset) bits = selected
    ? gtk_selection_model_get_selection (file_panel_get_selection (self))
    : gtk_bitset_new_range (0, directory_model_get_n_entries (self->model));
  GtkBitsetIter iter;
  guint pos;
  guint64 size = 0;
  gboolean known = FALSE;
  for (gboolean has = gtk_bitset_iter_init_first (&iter, bits, &pos);
       has; has = gtk_bitset_iter_next (&iter, &pos))
    {
      DirEntry *entry = directory_model_get_entry_at (self->model, pos);
      if (entry == NULL || dir_entry_is_parent (entry))
        continue;
      GFileInfo *info = dir_entry_get_info (entry);
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        continue;
      if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
        {
          known = FALSE;
          break;
        }
      known = TRUE;
      size += g_file_info_get_size (info);
    }

  g_autoptr(GString) summary = g_string_new (NULL);
  if (selected)
    g_string_printf (summary, "%u of %u selected", selected, total);
  else if (self->filter_active && !total)
    g_string_append (summary, "No matches");
  else
    g_string_printf (summary, "%u %s", total, total == 1 ? "item" : "items");
  if (known)
    {
      g_autofree char *bytes = g_format_size (size);
      g_string_append_printf (summary, " · %s", bytes);
    }
  gtk_label_set_text (GTK_LABEL (self->selection_label), summary->str);
  file_panel_show_message (self, directory_model_get_error_message (self->model));
}

typedef struct
{
  GWeakRef panel;
  GCancellable *cancel;
} SpaceQuery;

static void
on_free_space (GObject *source, GAsyncResult *result, gpointer user_data)
{
  SpaceQuery *query = user_data;
  g_autoptr(FilePanel) self = g_weak_ref_get (&query->panel);
  g_autoptr(GFileInfo) info = g_file_query_filesystem_info_finish (
    G_FILE (source), result, NULL);
  if (self && self->space_query == query->cancel)
    {
      g_clear_object (&self->space_query);
      if (info && source == G_OBJECT (file_panel_get_location (self)) &&
          g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
        {
          guint64 free_bytes = g_file_info_get_attribute_uint64 (
            info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
          g_autofree char *bytes = g_format_size (free_bytes);
          g_autofree char *text = g_strdup_printf ("%s free", bytes);
          gtk_label_set_text (GTK_LABEL (self->free_label), text);
          gtk_widget_set_visible (self->free_label,
                                  !gtk_widget_get_visible (self->status_label));
        }
    }
  g_weak_ref_clear (&query->panel);
  g_object_unref (query->cancel);
  g_free (query);
}

static void
query_free_space (FilePanel *self)
{
  GFile *location = file_panel_get_location (self);
  g_cancellable_cancel (self->space_query);
  g_clear_object (&self->space_query);
  gtk_label_set_text (GTK_LABEL (self->free_label), "");
  gtk_widget_set_visible (self->free_label, FALSE);
  if (!location || file_panel_is_results (self) || directory_model_get_error_message (self->model))
    return;
  SpaceQuery *query = g_new0 (SpaceQuery, 1);
  g_weak_ref_init (&query->panel, self);
  self->space_query = g_cancellable_new ();
  query->cancel = g_object_ref (self->space_query);
  g_file_query_filesystem_info_async (location, G_FILE_ATTRIBUTE_FILESYSTEM_FREE,
                                      G_PRIORITY_LOW, query->cancel, on_free_space, query);
}

static gboolean
file_panel_restore_scroll (gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  self->scroll_source = 0;
  GtkAdjustment *adj =
      gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scroller));
  if (adj != NULL)
    gtk_adjustment_set_value (adj, self->tab->scroll);
  return G_SOURCE_REMOVE;
}

/* Defined in the history/breadcrumbs section further down. */
static void panel_update_location (FilePanel *self);
static void create_path_menu (GtkMenuButton *menu, gpointer user_data);
static void on_hist_back_clicked (GtkButton *button, FilePanel *self);
static void on_hist_forward_clicked (GtkButton *button, FilePanel *self);
static void panel_load_tab (FilePanel *self, gboolean switching);

static gboolean
panel_select_file (FilePanel *self, GFile *file)
{
  guint n = directory_model_get_n_entries (self->model);
  for (guint i = 0; i < n; i++)
    {
      DirEntry *entry = directory_model_get_entry_at (self->model, i);
      if (dir_entry_is_parent (entry) || !g_file_equal (dir_entry_get_file (entry), file))
        continue;
      self->scroll_pending = FALSE;
      g_clear_handle_id (&self->scroll_source, g_source_remove);
      gtk_selection_model_select_item (file_panel_get_selection (self), i, TRUE);
      file_panel_scroll_to (self, i, GTK_LIST_SCROLL_FOCUS);
      return TRUE;
    }
  return FALSE;
}

static void
on_model_loaded (DirectoryModel *model, FilePanel *self)
{
  if (self->tab->restoring)
    {
      self->tab->restoring = FALSE;
      if (directory_model_location_missing (model) && g_file_is_native (self->tab->location))
        {
          g_autoptr(GFile) home = g_file_new_for_path (g_get_home_dir ());
          if (!g_file_equal (home, self->tab->location))
            {
              g_autofree char *path = g_file_get_parse_name (self->tab->location);
              g_autofree char *message = g_strdup_printf ("Could not reopen %s. Opened Home.", path);
              dialogs_toast (GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (self))), message);
              g_set_object (&self->tab->location, home);
              self->tab->locked = FALSE;
              self->tab->pinned = FALSE;
              g_clear_pointer (&self->tab->alias, g_free);
              file_panel_set_filter_text (self, NULL);
              panel_load_tab (self, FALSE);
              file_panel_update_layout (self);
              return;
            }
        }
    }
  /* DirectoryModel emits loaded only for its most recent request.
     Match the saved files against the new listing, never by position. */
  g_autoptr(GHashTable) selected = g_steal_pointer (&self->tab->selected);
  g_autoptr(GFile) reveal = g_steal_pointer (&self->tab->reveal);
  gboolean revealed = FALSE;
  if (reveal)
    revealed = panel_select_file (self, reveal);
  else if (selected)
    {
      guint n = directory_model_get_n_entries (model);
      g_autoptr(GtkBitset) bits = gtk_bitset_new_empty ();
      g_autoptr(GtkBitset) mask = gtk_bitset_new_range (0, n);
      for (guint i = 0; i < n; i++)
        {
          DirEntry *entry = directory_model_get_entry_at (model, i);
          if (!dir_entry_is_parent (entry) &&
              g_hash_table_contains (selected, dir_entry_get_file (entry)))
            gtk_bitset_add (bits, i);
        }
      gtk_selection_model_set_selection (file_panel_get_selection (self), bits, mask);
    }
  file_panel_update_footer (self);
  if (reveal && !revealed && !directory_model_get_error_message (model))
    file_panel_show_message (self, "The item is no longer visible in this folder");
  query_free_space (self);

  /* Wait for the column view to lay out the newly loaded rows. */
  if (self->scroll_pending)
    {
      self->scroll_pending = FALSE;
      g_clear_handle_id (&self->scroll_source, g_source_remove);
      self->scroll_source = g_timeout_add (150, file_panel_restore_scroll, self);
    }
}

static void
on_tags_changed (GSettings *settings G_GNUC_UNUSED, const char *key G_GNUC_UNUSED, FilePanel *self)
{
  /* The other panel can also add or remove matches from this filter. */
  if (self->filter_active)
    file_panel_update_footer (self);
}

static void
on_selection_changed (GtkSelectionModel *selection,
                      guint position,
                      guint n_items,
                      FilePanel *self)
{
  (void) selection;
  (void) position;
  (void) n_items;
  file_panel_update_footer (self);
}

/* ------------------------------------------------------------------ */
/* Sort state (U2)                                                      */
/* ------------------------------------------------------------------ */

static const char *sort_field_names[DIR_SORT_MODE + 1] = {
  "name", "size", "mtime", "mode"
};

static DirectorySortField
panel_field_of_column (FilePanel *self, GtkColumnViewColumn *column)
{
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    if (self->sort_columns[i] == column)
      return (DirectorySortField) i;
  return DIR_SORT_NAME;
}

/* Reads the sort state back from the view. GtkColumnView mutates its
 * GtkColumnViewSorter in place on header clicks (verified with a
 * probe build) and fires "changed", which lands here; the primary
 * column + order introspection below then mirrors that into the
 * tracked state and the header arrows. */
static void
panel_sync_sort_state (FilePanel *self)
{
  GtkSorter *view_sorter =
    gtk_column_view_get_sorter (GTK_COLUMN_VIEW (self->details));

  if (view_sorter != NULL &&
      g_type_check_instance_is_a ((GTypeInstance *) view_sorter,
                                  gtk_column_view_sorter_get_type ()))
    {
      GtkColumnViewSorter *cvs = GTK_COLUMN_VIEW_SORTER (view_sorter);
      self->sort_field =
        panel_field_of_column (self,
                               gtk_column_view_sorter_get_primary_sort_column (cvs));
      self->sort_ascending =
        gtk_column_view_sorter_get_primary_sort_order (cvs) == GTK_SORT_ASCENDING;
    }

  /* A programmatic directory_model_set_sort_field() can leave the
     sort model on a bare sorter while the view still carries its own
     ColumnViewSorter. Re-attach the view's sorter through the
     existing sort_model path so the next header click keeps
     re-sorting; the model chain itself is never rebuilt. */
  if (view_sorter != NULL &&
      view_sorter != directory_model_get_sorter (self->model))
    directory_model_attach_sorter (self->model, view_sorter);
}

static void
on_sorter_changed (GtkSorter       *sorter,
                   GtkSorterChange  change,
                   FilePanel       *self)
{
  (void) sorter;
  (void) change;
  if (self->model == NULL)
    return;

  /* GtkMultiSelection tracks the same entry objects across reordering.
   * Keep the selection, including pending tab restores. */
  panel_sync_sort_state (self);
}

static void
activate_entry (FilePanel *self, DirEntry *entry)
{
  if (entry == NULL)
    return;

  GFile *file = dir_entry_get_file (entry);
  GFileInfo *info = dir_entry_get_info (entry);

  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
      file_panel_navigate (self, file);
      return;
    }

  if (g_file_info_get_file_type (info) == G_FILE_TYPE_SHORTCUT ||
      g_file_info_get_file_type (info) == G_FILE_TYPE_MOUNTABLE)
    {
      places_open_network (self, entry);
      return;
    }

  if (archives_support_file (file))
    {
      commander_window_open_archive (self, file);
      return;
    }

  guint32 mode =
    g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE);

  if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0)
    {
      operations_run_file (self, file);
      return;
    }

  const char *content_type = g_file_info_get_attribute_string (
    info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);

  if (content_type == NULL || g_content_type_is_a (content_type, "text/plain"))
    {
      GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
      if (COMMANDER_IS_WINDOW (root))
        commander_window_show_viewer (COMMANDER_WINDOW (root), file, FALSE);
      return;
    }

  /* Non-text file: try the default application for its type. */
  GAppInfo *app = g_app_info_get_default_for_type (content_type, FALSE);
  if (app != NULL)
    {
      GList *files = g_list_append (NULL, g_object_ref (file));
      g_autoptr(GError) error = NULL;
      if (!g_app_info_launch (app, files, NULL, &error))
        g_warning ("Commander: %s", error->message);
      g_list_free_full (files, g_object_unref);
      g_object_unref (app);
      return;
    }

  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (COMMANDER_IS_WINDOW (root))
    commander_window_show_viewer (COMMANDER_WINDOW (root), file, FALSE);
}

/* One listing activation. @double_click is TRUE when the gesture that
 * got here was a double-click (a real one, or the test hook): files
 * then toggle the F3 view through the window's viewer code path
 * instead of the open policy — the viewer closes only when it already
 * shows exactly this file. Directories keep navigating; Enter arrives
 * with @double_click FALSE and keeps the plain activate_entry()
 * policy (run executables, open text in the viewer, …). */
static void
activate_entry_gesture (FilePanel *self, DirEntry *entry,
                        gboolean double_click)
{
  if (entry == NULL)
    return;

  GFileType type = g_file_info_get_file_type (dir_entry_get_info (entry));
  GSettings *settings = double_click ? commander_config_settings_for ("double-click-open") : NULL;
  if (double_click && !(settings && g_settings_get_boolean (settings, "double-click-open")) &&
      !dir_entry_is_parent (entry) && type != G_FILE_TYPE_DIRECTORY &&
      type != G_FILE_TYPE_SHORTCUT && type != G_FILE_TYPE_MOUNTABLE)
    {
      GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
      if (COMMANDER_IS_WINDOW (root))
        {
          commander_window_toggle_view (COMMANDER_WINDOW (root),
                                        dir_entry_get_file (entry));
          return;
        }
    }

  activate_entry (self, entry);
}

/* Double-click bookkeeping for the listing. GtkColumnView::activate
 * fires for BOTH the Return key and a double-click, and the signal
 * carries no source, so a capture-phase multi-press on the view
 * counts the presses: the second press of a pair flags the activation
 * that follows within that same press event (the row's own gesture
 * claims and activates from it). A first press clears the flag — and
 * so does any key press, via a capture-phase key controller here that
 * runs before the row's Return binding — so a stale flag (e.g. a
 * double-click that landed on empty space) can never turn a later
 * Enter into a toggle. */
static void
on_view_multi_press (GtkGestureClick *gesture, gint n_press,
                     double x, double y, FilePanel *self)
{
  (void) gesture;
  (void) x;
  (void) y;

  if (n_press == 1)
    self->dblclick_pending = FALSE;   /* a new single click: no pair */
  else if (n_press == 2)
    self->dblclick_pending = TRUE;    /* the activate that follows */
}

static gboolean
on_view_key (GtkEventControllerKey *controller, guint keyval,
             guint keycode, GdkModifierType state, gpointer user_data)
{
  (void) controller;
  (void) keycode;
  FilePanel *self = (FilePanel *) user_data;

  self->dblclick_pending = FALSE;
  if (keyval == GDK_KEY_Menu || (keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK)))
    {
      GtkPopoverBin *bin = GTK_POPOVER_BIN (self->popover_bin);
      command_menu_update_panel (bin, self);
      gtk_popover_bin_popup (bin);
      return TRUE;
    }
  return FALSE;
}

static void
on_view_activate (GtkColumnView *view, guint position, gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  gboolean was_double = self->dblclick_pending;

  (void) view;
  self->dblclick_pending = FALSE;   /* consume: one flag per pair */
  activate_entry_gesture (self,
                          directory_model_get_entry_at (self->model, position),
                          was_double);
}

/* ------------------------------------------------------------------ */
/* Full address editing. Use GIO parse names so the same entry accepts
 * local paths, including the filesystem root, and remote locations. */

static void
panel_leave_path_edit (FilePanel *self, gboolean focus_view)
{
  if (!self->path_editing)
    return;
  self->path_editing = FALSE;
  gtk_widget_set_visible (self->path_entry, FALSE);
  gtk_widget_set_visible (self->path_label_btn, TRUE);
  file_panel_update_layout (self);
  if (focus_view)
    gtk_widget_grab_focus (self->compact ? self->path_label_btn : self->view);
}

static void
panel_commit_path_edit (FilePanel *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->path_entry));
  if (!*text)
    {
      file_panel_show_message (self, "Enter a folder path or URI");
      return;
    }
  GFile *location = file_panel_get_location (self);
  g_autoptr(GFile) file = NULL;
  if (g_str_equal (text, "~") || g_str_has_prefix (text, "~/"))
    file = g_file_new_build_filename (g_get_home_dir (), text + 1, NULL);
  else if (location && !g_path_is_absolute (text) && !g_uri_peek_scheme (text))
    file = g_file_resolve_relative_path (location, text);
  else
    file = g_file_parse_name (text);
  panel_leave_path_edit (self, TRUE);
  file_panel_navigate (self, file);
}

static gboolean
on_path_key (GtkEventControllerKey *controller, guint keyval,
             guint keycode, GdkModifierType state, FilePanel *self)
{
  (void) controller;
  (void) keycode;
  (void) state;
  if (keyval != GDK_KEY_Escape)
    return FALSE;
  panel_leave_path_edit (self, TRUE);
  return TRUE;
}

static void
on_path_icon (GtkEntry *entry, GtkEntryIconPosition position, FilePanel *self)
{
  (void) entry;
  if (position == GTK_ENTRY_ICON_SECONDARY)
    panel_commit_path_edit (self);
  else
    panel_leave_path_edit (self, TRUE);
}

static void
on_path_focus_leave (GtkEventControllerFocus *controller, FilePanel *self)
{
  (void) controller;
  panel_leave_path_edit (self, FALSE);
}

void
file_panel_edit_path (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  GFile *location = file_panel_get_location (self);
  if (!location)
    return;
  g_autofree char *path = g_file_get_parse_name (location);
  self->path_editing = TRUE;
  gtk_editable_set_text (GTK_EDITABLE (self->path_entry), path);
  gtk_widget_set_visible (self->path_label_btn, FALSE);
  gtk_widget_set_visible (self->path_entry, TRUE);
  file_panel_update_layout (self);
  gtk_widget_grab_focus (self->path_entry);
  gtk_editable_select_region (GTK_EDITABLE (self->path_entry), 0, -1);
}

static void
on_up_clicked (GtkButton *button, FilePanel *self)
{
  (void) button;
  GFile *location = directory_model_get_location (self->model);
  if (location == NULL)
    return;

  g_autoptr(GFile) parent = g_file_get_parent (location);
  if (parent != NULL)
    file_panel_navigate (self, parent);
}

/* ------------------------------------------------------------------ */
/* Type-ahead jump (U3)                                                 */
/* ------------------------------------------------------------------ */

/* A run of chars stays "one prefix" for this long between keypresses. */
#define TYPE_AHEAD_WINDOW_US (800 * 1000)

/* Keyboard symbols need GDK conversion, including Cyrillic and Greek. */
static gboolean
panel_type_ahead_char (guint keyval)
{
  return g_unichar_isprint (gdk_keyval_to_unicode (keyval));
}

/* Appends @keyval to the run (resetting it after a pause) and selects
 * the first visible entry matching it: prefix pass first, substring
 * fallback second — over the sorted, filtered listing, so ".." never
 * matches. Scrolls the hit into view. */
static void
panel_type_ahead_run (FilePanel *self, guint keyval)
{
  gint64 now = g_get_monotonic_time ();
  if (now - self->type_last_us > TYPE_AHEAD_WINDOW_US)
    self->type_len = 0;
  self->type_last_us = now;

  /* The converter returns a byte count and does not append a NUL. */
  char utf8[6];
  gsize add = g_unichar_to_utf8 (gdk_keyval_to_unicode (keyval), utf8);
  if (self->type_len + add >= sizeof self->type_buf)
    self->type_len = 0;   /* run overflowed: start a fresh one */
  memcpy (self->type_buf + self->type_len, utf8, add);
  self->type_len += (guint) add;
  self->type_buf[self->type_len] = '\0';

  g_autofree char *needle = g_utf8_casefold (self->type_buf, -1);

  DirectoryModel *model = self->model;
  guint n = directory_model_get_n_entries (model);

  for (int pass = 0; pass < 2; pass++)
    {
      for (guint i = 0; i < n; i++)
        {
          DirEntry *entry = directory_model_get_entry_at (model, i);
          if (entry == NULL || dir_entry_is_parent (entry))
            continue;

          g_autofree char *hay = g_utf8_casefold (dir_entry_get_display_name (entry), -1);

          gboolean hit = pass == 0
            ? g_str_has_prefix (hay, needle)
            : strstr (hay, needle) != NULL;

          if (!hit)
            continue;

          GtkSelectionModel *selection =
            directory_model_get_selection (model);
          /* unselect_rest=TRUE: the jump replaces the selection. */
          g_clear_handle_id (&self->scroll_source, g_source_remove);
          gtk_selection_model_select_item (selection, i, TRUE);
          file_panel_scroll_to (self, i, GTK_LIST_SCROLL_FOCUS);
          return;
        }
    }
}

static gboolean
on_panel_key_pressed (GtkEventControllerKey *controller,
                      guint keyval,
                      guint keycode,
                      GdkModifierType state,
                      FilePanel *self)
{
  (void) controller;
  (void) keycode;

  /* The address entry handles its own shortcuts. */
  if (self->path_editing)
    return FALSE;

  switch (keyval)
    {
    case GDK_KEY_Insert:
      file_panel_toggle_focused (self);
      return TRUE;

    case GDK_KEY_A:
    case GDK_KEY_a:
      if ((state & GDK_CONTROL_MASK) != 0)
        {
          if ((state & GDK_SHIFT_MASK) != 0)
            file_panel_unselect_all (self);
          else
            file_panel_select_all (self);
          return TRUE;
        }
      break;

    case GDK_KEY_i:
      if ((state & GDK_CONTROL_MASK) != 0 &&
          (state & GDK_SHIFT_MASK) == 0)
        {
          file_panel_invert_selection (self);
          return TRUE;
        }
      break;

    case GDK_KEY_o:
      if ((state & GDK_CONTROL_MASK) != 0 &&
          (state & GDK_SHIFT_MASK) == 0)
        {
          /* Quick filter; handled here too so it works without any
             window-level wiring while the panel has focus. */
          file_panel_focus_filter (self);
          return TRUE;
        }
      break;

    case GDK_KEY_Escape:
      file_panel_unselect_all (self);
      self->type_len = 0;   /* abandon any half-typed prefix */
      return TRUE;

    case GDK_KEY_Up:
      if ((state & GDK_ALT_MASK) != 0)
        {
          on_up_clicked (NULL, self);
          return TRUE;
        }
      break;

    default:
      break;
    }

  /* Type-ahead jump: a plain printable keypress while the listing
     itself has focus — never while typing in the path/filter entries
     (they consume chars first) or in a dialog (not in this subtree). */
  GtkRoot *root = gtk_widget_get_root (self->view);
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  if (focus && (focus == self->view || gtk_widget_is_ancestor (focus, self->view)) &&
      (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK |
                GDK_HYPER_MASK | GDK_META_MASK)) == 0 &&
      panel_type_ahead_char (keyval))
    {
      panel_type_ahead_run (self, keyval);
      return TRUE;
    }

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Embedded terminal                                                    */
/* ------------------------------------------------------------------ */

typedef struct
{
  GWeakRef panel;
  char *cwd;
  char **argv;
} TerminalSpawnData;

static void
on_shell_spawned (VteTerminal *terminal, GPid pid, GError *error,
                  gpointer user_data)
{
  TerminalSpawnData *data = (TerminalSpawnData *) user_data;
  g_autoptr(FilePanel) self = g_weak_ref_get (&data->panel);
  g_weak_ref_clear (&data->panel);

  if (self && terminal)
    {
      gboolean cancelled = g_cancellable_is_cancelled (self->term_spawn);
      g_clear_object (&self->term_spawn);
      if (error)
        {
          self->terminal_spawned = FALSE;
          g_signal_emit (self, file_panel_signals[TERMINAL_CLOSED], 0);
          GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
          if (!cancelled && GTK_IS_WINDOW (root))
            dialogs_show_message (GTK_WINDOW (root), "Cannot start terminal", error->message);
        }
      else if (cancelled)
        kill (pid, SIGHUP);
      else
        self->term_pid = pid;
    }

  /* argv/cwd outlive the whole asynchronous spawn, so free them here. */
  g_free (data->cwd);
  g_free (data->argv[0]);
  g_free (data->argv);
  g_free (data);
}

/* The shell ended (e.g. the user typed "exit"): the pane is gone; let
   the window hide it and be ready to spawn a fresh one. */
static void
on_shell_child_exited (VteTerminal *terminal, GPid exit_status,
                       gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  (void) terminal;
  (void) exit_status;

  self->terminal_spawned = FALSE;
  self->term_pid = 0;
  g_signal_emit (self, file_panel_signals[TERMINAL_CLOSED], 0);
}

#if VTE_CHECK_VERSION(0, 78, 0)
/* A builtin such as read shares the shell's process group. Return only
 * submits input, it cannot establish that the shell is ready again.
 * Require a new prompt from shell integration. VTE batches termprops
 * in unspecified order, so an ambiguous batch must leave sync paused. */
static gboolean
on_terminal_props (VteTerminal *terminal, const int *props, int count, FilePanel *self)
{
  (void) terminal;
  for (int i = 0; i < count; i++)
    {
      if (props[i] == VTE_PROPERTY_ID_SHELL_PREEXEC)
        {
          self->term_at_prompt = FALSE;
          break;
        }
      if (props[i] == VTE_PROPERTY_ID_SHELL_PRECMD)
        self->term_at_prompt = TRUE;
    }
  return FALSE;
}
#endif

/* VTE's commit signal covers pastes and input methods as well as keys. */
static void
on_terminal_commit (VteTerminal *terminal, const char *text, guint size, FilePanel *self)
{
  (void) terminal;
  (void) text;
  (void) size;
  self->term_at_prompt = FALSE;
}

/* Never submit control characters. Keep the clipboard version free of
 * a trailing newline so the user can review it before pressing Enter. */
static char *
terminal_cd_command (GFile *location)
{
  if (!location || !g_file_is_native (location))
    return NULL;
  g_autofree char *path = g_file_get_path (location);
  if (!path || !g_utf8_validate (path, -1, NULL))
    return NULL;
  for (const char *p = path; *p; p = g_utf8_next_char (p))
    if (g_unichar_iscntrl (g_utf8_get_char (p)))
      return NULL;
  g_autofree char *escaped = g_shell_quote (path);
  return g_strconcat ("cd -- ", escaped, NULL);
}

static void
on_terminal_copy_cd (GtkButton *button, FilePanel *self)
{
  g_autofree char *command = terminal_cd_command (file_panel_get_location (self));
  if (!command)
    return;
  gdk_clipboard_set_text (gtk_widget_get_clipboard (GTK_WIDGET (button)), command);
  gtk_widget_grab_focus (self->terminal);
  dialogs_toast (GTK_WIDGET (gtk_widget_get_root (GTK_WIDGET (button))),
                 "Copied cd command. Press Ctrl+Shift+V at an empty shell prompt.");
}

/* The header describes the panel even when the shell is busy, remote,
 * or lacks VTE prompt integration. Never queue a command for later. */
static void
panel_sync_terminal_cwd (FilePanel *self)
{
  GFile *location = directory_model_get_location (self->model);
  if (location == NULL || self->term_path_label == NULL)
    return;

  g_autofree char *display = g_file_get_parse_name (location);
  g_autofree char *label = g_strdup_printf ("Panel folder · %s", display);
  gtk_label_set_text (GTK_LABEL (self->term_path_label), label);
  g_autofree char *command = terminal_cd_command (location);
  gtk_widget_set_sensitive (self->term_copy_cd, command != NULL);
  gtk_widget_set_tooltip_text (self->term_copy_cd, command
    ? "Copy cd command for the panel folder. Paste with Ctrl+Shift+V at an empty prompt."
    : "Choose a local folder with a displayable path to copy a cd command.");

  if (!self->term_pid || !self->term_at_prompt || !command || self->filter_active)
    return;

  self->term_at_prompt = FALSE;
  VtePty *pty = vte_terminal_get_pty (VTE_TERMINAL (self->terminal));
  if (!pty || tcgetpgrp (vte_pty_get_fd (pty)) != self->term_pid)
    return;

  g_autofree char *line = g_strconcat (command, "\n", NULL);
  vte_terminal_feed_child (VTE_TERMINAL (self->terminal), line, -1);
}

/* Starts the panel's shell the first time the terminal is revealed, in
   the panel's current directory. */
static void
spawn_panel_shell (FilePanel *self)
{
  if (self->terminal_spawned)
    return;
  self->terminal_spawned = TRUE;
  self->term_at_prompt = FALSE;
  self->term_spawn = g_cancellable_new ();

  TerminalSpawnData *data = g_new0 (TerminalSpawnData, 1);
  g_weak_ref_init (&data->panel, self);

  GFile *location = directory_model_get_location (self->model);
  data->cwd = location != NULL ? g_file_get_path (location) : NULL;

  const char *shell = g_getenv ("SHELL");
  if (shell == NULL || *shell == '\0')
    shell = "/bin/sh";

  data->argv = g_new0 (char *, 2);
  data->argv[0] = g_strdup (shell);

  vte_terminal_spawn_async (VTE_TERMINAL (self->terminal),
                            VTE_PTY_DEFAULT,
                            data->cwd,
                            data->argv,
                            NULL,
                            G_SPAWN_SEARCH_PATH,
                            NULL, NULL, NULL,
                            -1,
                            self->term_spawn,
                            on_shell_spawned,
                            data);
}

static void
on_terminal_button_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  /* The window decides how to show/hide the docked pane. */
  g_signal_emit (user_data, file_panel_signals[TERMINAL_REQUESTED], 0);
}

/* X button on the pane header: end the shell (child-exited then closes
   the pane and notifies the window). */
static void
on_terminal_close_clicked (GtkButton *button, gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  (void) button;

  if (self->term_pid > 0)
    {
      kill (self->term_pid, SIGHUP);
      self->term_pid = 0;
    }
  else if (self->term_spawn)
    g_cancellable_cancel (self->term_spawn);
}

/* Maximize button on the pane header. */
static void
on_terminal_maximize_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  g_signal_emit (user_data, file_panel_signals[MAXIMIZE_REQUESTED], 0);
}

/* ------------------------------------------------------------------ */
/* Terminal find (Ctrl+F)                                              */
/* ------------------------------------------------------------------ */

static void
on_term_search_changed (GtkEditable *entry, gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  const char *text = gtk_editable_get_text (entry);

  if (text == NULL || *text == '\0')
    {
      vte_terminal_search_set_regex (VTE_TERMINAL (self->terminal), NULL, 0);
      return;
    }

  g_autoptr(GError) error = NULL;
  g_autofree char *literal = g_regex_escape_string (text, -1);
  VteRegex *regex = vte_regex_new_for_search (literal, -1,
    VTE_REGEX_FLAGS_DEFAULT | PCRE2_CASELESS | PCRE2_MULTILINE, &error);
  if (regex == NULL)
    {
      g_warning ("Commander: bad search pattern: %s",
                 error != NULL ? error->message : "?");
      return;
    }

  vte_terminal_search_set_wrap_around (VTE_TERMINAL (self->terminal), TRUE);
  /* set_regex() takes its own reference. */
  vte_terminal_search_set_regex (VTE_TERMINAL (self->terminal), regex, 0);
  vte_regex_unref (regex);
}

static gboolean
on_term_search_key (GtkEventControllerKey *controller, guint keyval,
                    guint keycode, GdkModifierType state, gpointer user_data)
{
  (void) controller;
  (void) keycode;
  FilePanel *self = (FilePanel *) user_data;

  if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
    {
      if ((state & GDK_SHIFT_MASK) != 0)
        vte_terminal_search_find_previous (VTE_TERMINAL (self->terminal));
      else
        vte_terminal_search_find_next (VTE_TERMINAL (self->terminal));
      return TRUE;
    }

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Quick filter (Ctrl+O)                                               */
/* ------------------------------------------------------------------ */

static void
on_filter_toggled (GtkToggleButton *button, FilePanel *self)
{
  gboolean active = gtk_toggle_button_get_active (button);
  gtk_widget_set_visible (self->tab->filter_entry, active);
  file_panel_update_layout (self);
  if (active)
    gtk_widget_grab_focus (self->tab->filter_entry);
  else
    {
      gtk_editable_set_text (GTK_EDITABLE (self->tab->filter_entry), "");
      gtk_widget_grab_focus (self->compact ? self->path_label_btn : self->view);
    }
}

static void
on_filter_changed (GtkEditable *entry, FilePanel *self)
{
  if (GTK_WIDGET (entry) != self->tab->filter_entry)
    return;
  const char *text = gtk_editable_get_text (entry);
  self->type_len = 0;
  self->filter_active = text != NULL && *text != '\0';

  directory_model_set_filter (self->model, self->filter_active ? text : NULL);

  /* Reset both pending and current selections on a new filter. */
  file_panel_unselect_all (self);

  file_panel_update_footer (self);
}

/* Escape inside the entry: clear the filter and hand focus back to
 * the listing. Consumed so the window-level Escape handlers do not
 * also fire (deselect-all / close viewer). */
static gboolean
on_filter_key_pressed (GtkEventControllerKey *controller, guint keyval,
                       guint keycode, GdkModifierType state,
                       FilePanel *self)
{
  (void) controller;
  (void) keycode;
  (void) state;

  if (keyval == GDK_KEY_Escape)
    {
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->filter_toggle), FALSE);
      return TRUE;
    }

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Drag & drop and clipboard interchange                               */
/* ------------------------------------------------------------------ */

/* GDK handles text/uri-list conversion, including non-local GFiles.
 * Snapshot the selected files now. The panel can navigate, change its
 * selection or be destroyed before the drop or paste completes. */
static GdkContentProvider *
selection_provider (FilePanel *self)
{
  GList *files = file_panel_get_selected_files (self);
  if (!files)
    return NULL;

  g_autoptr(GSList) items = NULL;
  for (GList *l = files; l; l = l->next)
    items = g_slist_prepend (items, l->data);
  items = g_slist_reverse (items);
  g_auto(GValue) value = G_VALUE_INIT;
  g_value_init (&value, GDK_TYPE_FILE_LIST);
  g_value_take_boxed (&value, gdk_file_list_new_from_list (items));
  g_list_free_full (files, g_object_unref);
  return gdk_content_provider_new_for_value (&value);
}

/* Returns a new list of owned GFiles for the transfer queue. */
static GList *
transfer_files (const GValue *value)
{
  /* Some clipboard producers only offer plain text containing file URIs.
     Do not treat arbitrary text or web links as transfer requests. */
  if (value && G_VALUE_HOLDS_STRING (value) && g_value_get_string (value))
    {
      g_auto(GStrv) uris = g_uri_list_extract_uris (g_value_get_string (value));
      GList *files = NULL;
      for (guint i = 0; uris[i]; i++)
        if (!g_ascii_strncasecmp (uris[i], "file://", 7) &&
            g_uri_is_valid (uris[i], G_URI_FLAGS_NONE, NULL))
          files = g_list_prepend (files, g_file_new_for_uri (uris[i]));
      return g_list_reverse (files);
    }
  if (!value || !G_VALUE_HOLDS (value, GDK_TYPE_FILE_LIST))
    return NULL;
  g_autoptr(GSList) items = gdk_file_list_get_files (g_value_get_boxed (value));
  GList *files = NULL;
  for (GSList *l = items; l; l = l->next)
    files = g_list_prepend (files, g_object_ref (l->data));
  return g_list_reverse (files);
}

static GdkContentProvider *
on_drag_prepare (GtkDragSource *source, double x, double y, FilePanel *self)
{
  (void) x;
  (void) y;
  GtkWidget *cell = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source));
  GtkListItem *row = g_object_get_data (G_OBJECT (cell), "file-row");
  DirEntry *entry = gtk_list_item_get_item (row);
  if (!entry || dir_entry_is_parent (entry))
    return NULL;
  GtkSelectionModel *selection = file_panel_get_selection (self);
  guint pos = gtk_list_item_get_position (row);
  if (!gtk_selection_model_is_selected (selection, pos))
    gtk_selection_model_select_item (selection, pos, TRUE);
  return selection_provider (self);
}

static void
on_drag_begin (GtkDragSource *source, GdkDrag *drag, FilePanel *panel)
{
  (void) source;
  g_object_set_data_full (G_OBJECT (drag), "commander-source", g_object_ref (panel),
                          g_object_unref);
}

static void
setup_cell_drag (GtkWidget *cell, GtkListItem *item, FilePanel *self)
{
  g_object_set_data (G_OBJECT (cell), "file-row", item);
  GtkDragSource *source = gtk_drag_source_new ();
  gtk_drag_source_set_actions (source, GDK_ACTION_COPY | GDK_ACTION_MOVE);
  g_signal_connect_object (source, "prepare", G_CALLBACK (on_drag_prepare), self, 0);
  g_signal_connect_object (source, "drag-begin", G_CALLBACK (on_drag_begin), self, 0);
  gtk_widget_add_controller (cell, GTK_EVENT_CONTROLLER (source));
}

/* Completing an external MOVE drop tells the sender it can delete its
 * files. The queue only promises to start the operation, so negotiate
 * COPY for external drops. Only Commander can coordinate both ends of a
 * queued move, including conflict handling and cancellation. */
static GdkDragAction
preferred_drop_action (GtkDropTarget *target, double x, double y, FilePanel *self)
{
  (void) x;
  (void) y;
  GdkDrop *drop = gtk_drop_target_get_current_drop (target);
  if (!drop || file_panel_is_results (self))
    return 0;
  GdkDrag *drag = gdk_drop_get_drag (drop);
  FilePanel *from = drag ? g_object_get_data (G_OBJECT (drag), "commander-source") : NULL;
  if (from == self)
    return 0;
  GdkDevice *device = gdk_drop_get_device (drop);
  /* X11 can narrow the offered actions to MOVE when Shift is held,
     even when the pointer device reports no keyboard modifiers. */
  GdkDragAction actions = gdk_drop_get_actions (drop);
  if (actions == GDK_ACTION_MOVE ||
      (device && (gdk_device_get_modifier_state (device) & GDK_SHIFT_MASK)))
    return from ? actions & GDK_ACTION_MOVE : 0;
  return actions & GDK_ACTION_COPY;
}

static gboolean
on_view_drop (GtkDropTarget *target, const GValue *value,
              double x, double y, FilePanel *self)
{
  GdkDragAction action = preferred_drop_action (target, x, y, self);
  if (!action)
    return FALSE;

  GList *files = transfer_files (value);
  if (!files)
    return FALSE;
  operations_copy_files (self, files, action == GDK_ACTION_MOVE);
  return TRUE;
}

static void
file_panel_setup_dnd (FilePanel *self)
{
  GtkDropTarget *target = gtk_drop_target_new (GDK_TYPE_FILE_LIST,
                                               GDK_ACTION_COPY | GDK_ACTION_MOVE);
  g_signal_connect (target, "enter", G_CALLBACK (preferred_drop_action), self);
  g_signal_connect (target, "motion", G_CALLBACK (preferred_drop_action), self);
  g_signal_connect (target, "drop", G_CALLBACK (on_view_drop), self);
  gtk_widget_add_controller (self->view, GTK_EVENT_CONTROLLER (target));
}

static void
clipboard_selection (FilePanel *self, gboolean cut)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  g_autoptr(GdkContentProvider) provider = selection_provider (self);
  if (!provider)
    {
      file_panel_show_message (self, "Nothing selected");
      return;
    }
  /* The move intent belongs to this provider only. External clipboard
   * consumers still receive a regular file list. */
  if (cut)
    g_object_set_data (G_OBJECT (provider), "commander-cut", GINT_TO_POINTER (1));
  gboolean copied = gdk_clipboard_set_content (
    gtk_widget_get_clipboard (GTK_WIDGET (self)), provider);
  file_panel_show_message (self, !copied ? "Cannot copy selection" :
                           cut ? "Cut selection · Paste in Commander to move" :
                                 "Selection copied");
}

void
file_panel_copy_selection (FilePanel *self)
{
  clipboard_selection (self, FALSE);
}

void
file_panel_cut_selection (FilePanel *self)
{
  clipboard_selection (self, TRUE);
}

typedef struct
{
  GWeakRef panel;
  GFile *directory;
  GdkContentProvider *cut;
} PasteRequest;

static void
on_clipboard_read (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PasteRequest *request = user_data;
  g_autoptr(FilePanel) self = g_weak_ref_get (&request->panel);
  g_autoptr(GFile) directory = request->directory;
  g_autoptr(GdkContentProvider) cut = request->cut;
  g_weak_ref_clear (&request->panel);
  g_free (request);
  const GValue *value = gdk_clipboard_read_value_finish (GDK_CLIPBOARD (source),
                                                        result, NULL);
  if (!self || !gtk_widget_get_root (GTK_WIDGET (self)))
    return;

  if (cut && gdk_clipboard_get_content (GDK_CLIPBOARD (source)) != cut)
    return;
  GList *files = transfer_files (value);
  if (files)
    {
      if (cut)
        gdk_clipboard_set_content (GDK_CLIPBOARD (source), NULL);
      operations_copy_files_to (self, directory, files, cut != NULL);
    }
  else
    file_panel_show_message (self, "Clipboard has no files");
}

void
file_panel_paste_from_clipboard (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  if (file_panel_is_results (self))
    {
      file_panel_show_message (self, "Open a folder to paste files");
      return;
    }
  GFile *location = file_panel_get_location (self);
  if (!location)
    return;
  PasteRequest *request = g_new (PasteRequest, 1);
  g_weak_ref_init (&request->panel, self);
  request->directory = g_object_ref (location);
  GdkClipboard *clipboard = gtk_widget_get_clipboard (GTK_WIDGET (self));
  GdkContentProvider *provider = gdk_clipboard_get_content (clipboard);
  request->cut = provider && g_object_get_data (G_OBJECT (provider), "commander-cut")
               ? g_object_ref (provider) : NULL;
  GdkContentFormats *formats = gdk_clipboard_get_formats (clipboard);
  gboolean native = gdk_content_formats_contain_gtype (formats, GDK_TYPE_FILE_LIST) ||
                    gdk_content_formats_contain_mime_type (formats, "text/uri-list");
  gdk_clipboard_read_value_async (clipboard, native ? GDK_TYPE_FILE_LIST : G_TYPE_STRING,
                                  G_PRIORITY_DEFAULT, NULL, on_clipboard_read, request);
}

/* ------------------------------------------------------------------ */
/* GObject boilerplate                                                 */
/* ------------------------------------------------------------------ */

static GtkListItem *row_item (GtkWidget *widget);

/* A row can be recycled while scrolling. Resolve it at the time of the
 * gesture, even on the padding around the item or a secondary column. */
static GtkListItem *
pick_row (FilePanel *self, double x, double y, gboolean *header)
{
  GtkWidget *widget = gtk_widget_pick (self->listing, x, y, GTK_PICK_DEFAULT);
  for (; widget && widget != self->listing; widget = gtk_widget_get_parent (widget))
    {
      GtkListItem *item = g_object_get_data (G_OBJECT (widget), "file-row");
      if (item)
        return item;
      const char *name = gtk_widget_get_css_name (widget);
      if (g_str_equal (name, "header"))
        {
          *header = TRUE;
          return NULL;
        }
      if (g_str_equal (name, "row") || g_str_equal (name, "child"))
        return row_item (widget);
    }
  return NULL;
}

static void
prepare_context (FilePanel *self, double x, double y, gboolean middle)
{
  gboolean header = FALSE;
  GtkListItem *row = pick_row (self, x, y, &header);
  GtkPopoverBin *bin = GTK_POPOVER_BIN (self->popover_bin);
  gtk_popover_bin_set_handle_input (bin, !header);
  if (header)
    return;
  DirEntry *entry = row ? gtk_list_item_get_item (row) : NULL;
  if (middle)
    {
      if (entry && g_file_info_get_file_type (dir_entry_get_info (entry)) == G_FILE_TYPE_DIRECTORY)
        file_panel_new_tab (self, dir_entry_get_file (entry));
      return;
    }
  gtk_widget_grab_focus (self->view);
  GtkSelectionModel *selection = file_panel_get_selection (self);
  if (!entry || dir_entry_is_parent (entry))
    file_panel_unselect_all (self);
  else if (!gtk_selection_model_is_selected (selection, gtk_list_item_get_position (row)))
    gtk_selection_model_select_item (selection, gtk_list_item_get_position (row), TRUE);
  command_menu_update_panel (bin, self);
}

static void
on_listing_press (GtkGestureClick *gesture, gint count G_GNUC_UNUSED,
                  double x, double y, FilePanel *self)
{
  guint button = gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (button == GDK_BUTTON_SECONDARY || button == GDK_BUTTON_MIDDLE)
    prepare_context (self, x, y, button == GDK_BUTTON_MIDDLE);
}

static void
on_listing_long_press (GtkGestureLongPress *gesture G_GNUC_UNUSED,
                       double x, double y, FilePanel *self)
{
  prepare_context (self, x, y, FALSE);
}

static void
clear_empty_filter (FilePanel *self)
{
  file_panel_set_filter_text (self, NULL);
  file_panel_focus (self);
}

static void
add_empty_state (FilePanel *self)
{
  self->empty = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_halign (self->empty, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->empty, GTK_ALIGN_CENTER);
  self->empty_text = gtk_label_new ("");
  gtk_widget_add_css_class (self->empty_text, "dim-label");
  gtk_box_append (GTK_BOX (self->empty), self->empty_text);

  self->empty_actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  const char *labels[] = { "New file", "New folder", "Paste" };
  const char *actions[] = { "win.new-file", "win.mkdir", "win.paste" };
  for (guint i = 0; i < G_N_ELEMENTS (actions); i++)
    {
      GtkWidget *button = gtk_button_new_with_label (labels[i]);
      gtk_actionable_set_action_name (GTK_ACTIONABLE (button), actions[i]);
      gtk_box_append (GTK_BOX (self->empty_actions), button);
    }
  gtk_box_append (GTK_BOX (self->empty), self->empty_actions);
  self->clear_filter = gtk_button_new_with_label ("Clear filter");
  g_signal_connect_swapped (self->clear_filter, "clicked", G_CALLBACK (clear_empty_filter), self);
  gtk_box_append (GTK_BOX (self->empty), self->clear_filter);
  gtk_overlay_add_overlay (GTK_OVERLAY (self->listing), self->empty);
}

static const int default_widths[] = { -1, 90, 158, 120 };

static void
load_column_widths (GSettings *settings, const char *key, FilePanel *self)
{
  g_autoptr(GVariant) widths = g_settings_get_value (settings, key);
  if (g_variant_n_children (widths) != G_N_ELEMENTS (default_widths))
    return;
  self->loading_widths = TRUE;
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    {
      gint32 width;
      g_variant_get_child (widths, i, "i", &width);
      if (width < 30 || width > 4096)
        width = default_widths[i];
      gtk_column_view_column_set_fixed_width (self->sort_columns[i], width);
    }
  self->loading_widths = FALSE;
}

static void
save_column_widths (GtkColumnViewColumn *column G_GNUC_UNUSED, GParamSpec *pspec G_GNUC_UNUSED,
                    FilePanel *self)
{
  GSettings *settings = commander_config_settings_for ("column-widths");
  if (self->loading_widths || !settings)
    return;
  GVariantBuilder widths;
  g_variant_builder_init (&widths, G_VARIANT_TYPE ("ai"));
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    g_variant_builder_add (&widths, "i", gtk_column_view_column_get_fixed_width (self->sort_columns[i]));
  g_settings_set_value (settings, "column-widths", g_variant_builder_end (&widths));
}

static void
show_columns (GSettings *settings, const char *key, FilePanel *self)
{
  g_autoptr(GVariant) enabled = settings ? g_settings_get_value (settings, key) : NULL;
  for (int i = DIR_SORT_SIZE; i <= DIR_SORT_MODE; i++)
    {
      if (enabled && g_variant_n_children (enabled) > (guint) i)
        g_variant_get_child (enabled, i, "b", &self->visible_columns[i]);
      GAction *action = g_action_map_lookup_action (G_ACTION_MAP (self->column_actions), sort_field_names[i]);
      g_simple_action_set_state (G_SIMPLE_ACTION (action), g_variant_new_boolean (self->visible_columns[i]));
    }
  file_panel_update_layout (self);
}

static void
on_column_action (GSimpleAction *action, GVariant *parameter G_GNUC_UNUSED, FilePanel *self)
{
  const char *name = g_action_get_name (G_ACTION (action));
  gboolean reset = g_str_equal (name, "reset");
  if (reset)
    {
      self->loading_widths = TRUE;
      for (int i = 0; i <= DIR_SORT_MODE; i++)
        gtk_column_view_column_set_fixed_width (self->sort_columns[i], default_widths[i]);
      self->loading_widths = FALSE;
      save_column_widths (NULL, NULL, self);
    }
  GVariantBuilder enabled;
  g_variant_builder_init (&enabled, G_VARIANT_TYPE ("ab"));
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    {
      if (reset)
        self->visible_columns[i] = TRUE;
      else if (g_str_equal (sort_field_names[i], name))
        self->visible_columns[i] = !self->visible_columns[i];
      g_variant_builder_add (&enabled, "b", self->visible_columns[i]);
    }
  GSettings *settings = commander_config_settings_for ("visible-columns");
  g_autoptr(GVariant) values = g_variant_ref_sink (g_variant_builder_end (&enabled));
  if (settings)
    g_settings_set_value (settings, "visible-columns", values);
  show_columns (NULL, NULL, self);
}

static void
setup_columns (FilePanel *self)
{
  g_autoptr(GMenu) menu = g_menu_new ();
  self->column_actions = g_simple_action_group_new ();
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    {
      self->visible_columns[i] = TRUE;
      GtkColumnViewColumn *column = self->sort_columns[i];
      gtk_column_view_column_set_resizable (column, TRUE);
      g_signal_connect_object (column, "notify::fixed-width", G_CALLBACK (save_column_widths), self, 0);
      if (i == DIR_SORT_NAME)
        continue;
      g_autoptr(GSimpleAction) action = g_simple_action_new_stateful (
        sort_field_names[i], NULL, g_variant_new_boolean (TRUE));
      g_signal_connect_object (action, "activate", G_CALLBACK (on_column_action), self, 0);
      g_action_map_add_action (G_ACTION_MAP (self->column_actions), G_ACTION (action));
      g_autofree char *full = g_strconcat ("columns.", sort_field_names[i], NULL);
      g_menu_append (menu, gtk_column_view_column_get_title (column), full);
    }
  g_autoptr(GSimpleAction) reset = g_simple_action_new ("reset", NULL);
  g_signal_connect_object (reset, "activate", G_CALLBACK (on_column_action), self, 0);
  g_action_map_add_action (G_ACTION_MAP (self->column_actions), G_ACTION (reset));
  g_menu_append (menu, "Reset columns", "columns.reset");
  gtk_widget_insert_action_group (self->details, "columns", G_ACTION_GROUP (self->column_actions));
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    gtk_column_view_column_set_header_menu (self->sort_columns[i], G_MENU_MODEL (menu));
  GSettings *settings = commander_config_settings_for ("column-widths");
  if (settings)
    {
      load_column_widths (settings, "column-widths", self);
      g_signal_connect_object (settings, "changed::column-widths", G_CALLBACK (load_column_widths), self, 0);
    }
  settings = commander_config_settings_for ("visible-columns");
  if (settings)
    {
      show_columns (settings, "visible-columns", self);
      g_signal_connect_object (settings, "changed::visible-columns", G_CALLBACK (show_columns), self, 0);
    }
}

static void
connect_view (FilePanel *self, GtkWidget *view)
{
  gtk_widget_set_focusable (view, TRUE);
  g_signal_connect (view, "activate", G_CALLBACK (on_view_activate), self);

  /* Double-click bookkeeping for "activate" — capture phase so the
     press count is known before the row's own gesture claims the
     second press and activates (see on_view_multi_press). This build's
     trimmed GTK has GtkGestureClick but no GtkGestureMultiPress; the
     click gesture's "pressed" carries the same n_press count. */
  GtkGestureClick *presses =
    GTK_GESTURE_CLICK (gtk_gesture_click_new ());
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (presses),
                                 GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase (
    GTK_EVENT_CONTROLLER (presses), GTK_PHASE_CAPTURE);
  g_signal_connect (presses, "pressed", G_CALLBACK (on_view_multi_press),
                    self);
  gtk_widget_add_controller (view, GTK_EVENT_CONTROLLER (presses));

  /* Any key clears a stale double-click flag before the row's Return
     binding can activate (capture phase: ancestors first). */
  GtkEventController *view_keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (view_keys,
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (view_keys, "key-pressed", G_CALLBACK (on_view_key),
                    self);
  gtk_widget_add_controller (view, view_keys);
}

void
file_panel_setup_grid_cell (FilePanel *self, GtkListItem *item, GtkWidget *cell)
{
  setup_cell_drag (cell, item, self);
}

void
file_panel_scroll_to (FilePanel *self, guint index, GtkListScrollFlags flags)
{
  if (GTK_IS_GRID_VIEW (self->view))
    gtk_grid_view_scroll_to (GTK_GRID_VIEW (self->view), index, flags, NULL);
  else
    gtk_column_view_scroll_to (GTK_COLUMN_VIEW (self->details), index, NULL, flags, NULL);
}

void
file_panel_set_view (FilePanel *self, GtkWidget *view)
{
  g_return_if_fail (!view || GTK_IS_GRID_VIEW (view));
  GtkWidget *next = view ? view : self->details;
  if (self->view == next)
    return;
  GtkRoot *root = gtk_widget_get_root (self->view);
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  gboolean refocus = focus && (focus == self->view || gtk_widget_is_ancestor (focus, self->view));
  gtk_widget_set_visible (self->name_hint, FALSE);
  self->dblclick_pending = FALSE;
  self->view = next;
  if (view)
    {
      connect_view (self, view);
      file_panel_setup_dnd (self);
    }
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->scroller), next);
  if (refocus)
    gtk_widget_grab_focus (next);
}

static GtkWidget *
file_panel_build_view (FilePanel *self)
{
  GtkSelectionModel *selection = directory_model_get_selection (self->model);

  /* gtk_column_view_new() consumes the selection reference; pass a fresh
     one so the model keeps owning its selection. */
  GtkWidget *view = gtk_column_view_new (g_object_ref (selection));

  /* Assigned before the sort wiring below: the initial
     gtk_column_view_sort_by_column() fires "changed" synchronously and
     the handler reads self->view. */
  self->view = self->details = view;

  gtk_column_view_set_show_column_separators (GTK_COLUMN_VIEW (view), TRUE);
  gtk_column_view_set_enable_rubberband (GTK_COLUMN_VIEW (view), TRUE);
  connect_view (self, view);

  /* Name column. */
  GtkListItemFactory *name_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (name_factory, "setup",
                    G_CALLBACK (name_factory_setup), self);
  g_signal_connect (name_factory, "bind",
                    G_CALLBACK (name_factory_bind), NULL);
  GtkColumnViewColumn *name_column =
    gtk_column_view_column_new ("Name", name_factory);
  self->sort_columns[DIR_SORT_NAME] = name_column;
  gtk_column_view_column_set_expand (name_column, TRUE);
  {
    g_autoptr(GtkSorter) sorter =
      directory_model_new_sorter (DIR_SORT_NAME);
    gtk_column_view_column_set_sorter (name_column, sorter);
  }
  gtk_column_view_append_column (GTK_COLUMN_VIEW (view), name_column);
  /* column_new() took ownership of the factory; do not unref it here. */

  /* Size column. */
  GtkListItemFactory *size_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (size_factory, "setup",
                    G_CALLBACK (size_factory_setup), self);
  g_signal_connect (size_factory, "bind",
                    G_CALLBACK (size_factory_bind), NULL);
  GtkColumnViewColumn *size_column =
    gtk_column_view_column_new ("Size", size_factory);
  self->sort_columns[DIR_SORT_SIZE] = size_column;
  gtk_column_view_column_set_fixed_width (size_column, 90);
  {
    g_autoptr(GtkSorter) sorter =
      directory_model_new_sorter (DIR_SORT_SIZE);
    gtk_column_view_column_set_sorter (size_column, sorter);
  }
  gtk_column_view_append_column (GTK_COLUMN_VIEW (view), size_column);

  /* Modified column. */
  GtkListItemFactory *modified_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (modified_factory, "setup",
                    G_CALLBACK (modified_factory_setup), self);
  g_signal_connect (modified_factory, "bind",
                    G_CALLBACK (modified_factory_bind), NULL);
  GtkColumnViewColumn *modified_column =
    gtk_column_view_column_new ("Modified", modified_factory);
  self->sort_columns[DIR_SORT_MTIME] = modified_column;
  gtk_column_view_column_set_fixed_width (modified_column, 158);
  {
    g_autoptr(GtkSorter) sorter =
      directory_model_new_sorter (DIR_SORT_MTIME);
    gtk_column_view_column_set_sorter (modified_column, sorter);
  }
  gtk_column_view_append_column (GTK_COLUMN_VIEW (view), modified_column);

  /* Attributes column. */
  GtkListItemFactory *mode_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (mode_factory, "setup",
                    G_CALLBACK (mode_factory_setup), self);
  g_signal_connect (mode_factory, "bind",
                    G_CALLBACK (mode_factory_bind), NULL);
  GtkColumnViewColumn *mode_column =
    gtk_column_view_column_new ("Attributes", mode_factory);
  self->sort_columns[DIR_SORT_MODE] = mode_column;
  gtk_column_view_column_set_fixed_width (mode_column, 120);
  {
    g_autoptr(GtkSorter) sorter =
      directory_model_new_sorter (DIR_SORT_MODE);
    gtk_column_view_column_set_sorter (mode_column, sorter);
  }
  gtk_column_view_append_column (GTK_COLUMN_VIEW (view), mode_column);

  /* The view owns the columns. Keep only borrowed pointers for sorting
     and responsive visibility changes. */
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    g_object_unref (self->sort_columns[i]);

  /* Clicking headers sorts: drive a GtkSortListModel underneath the
     selection with the view's own sorter. */
  GtkSorter *view_sorter = gtk_column_view_get_sorter (GTK_COLUMN_VIEW (view));
  directory_model_attach_sorter (self->model, view_sorter);
  g_signal_connect_object (view_sorter, "changed",
                           G_CALLBACK (on_sorter_changed), self, 0);
  gtk_column_view_sort_by_column (GTK_COLUMN_VIEW (view),
                                  name_column, GTK_SORT_ASCENDING);

  return view;
}

/* Folder tabs. The per-tab quick filter is the notebook page content. */
static void
folder_tab_free (gpointer data)
{
  FolderTab *tab = data;
  g_free (tab->alias);
  g_clear_pointer (&tab->results, g_ptr_array_unref);
  g_clear_pointer (&tab->groups, g_array_unref);
  g_clear_object (&tab->location);
  g_queue_clear_full (&tab->back, g_object_unref);
  g_queue_clear_full (&tab->forward, g_object_unref);
  g_clear_pointer (&tab->selected, g_hash_table_unref);
  g_clear_object (&tab->reveal);
  g_free (tab);
}

static void
on_switch_tab (GtkNotebook *tabs, GtkWidget *page, guint index, FilePanel *self)
{
  (void) tabs;
  (void) index;
  FolderTab *prev = self->tab;
  FolderTab *next = g_object_get_data (G_OBJECT (page), "folder-tab");
  if (prev == next)
    return;

  panel_leave_path_edit (self, FALSE);
  prev->sort_field = self->sort_field;
  prev->ascending = self->sort_ascending;
  /* GtkNotebook measures all pages. Hide the outgoing filter so it
     doesn't reserve a blank row on tabs that have no filter. */
  prev->filter_open = gtk_widget_get_visible (prev->filter_entry);
  gtk_widget_set_visible (prev->filter_entry, FALSE);

  /* A second switch may arrive before the first load or layout. In
     that case keep the pending restore instead of saving empty rows. */
  if (!self->scroll_pending && !self->scroll_source)
    prev->scroll = gtk_adjustment_get_value (
      gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scroller)));
  if (!prev->selected)
    {
      GList *files = file_panel_get_selected_files (self);
      if (files)
        {
          prev->selected = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                                  g_object_unref, NULL);
          for (GList *p = files; p; p = p->next)
            g_hash_table_add (prev->selected, p->data);
          g_list_free (files);
        }
    }

  self->tab = next;
  file_panel_set_active (self, gtk_widget_has_css_class (GTK_WIDGET (self), "active-panel"));
  self->dblclick_pending = FALSE;
  panel_load_tab (self, TRUE);
  file_panel_update_layout (self);
  g_signal_emit (self, file_panel_signals[TAB_CHANGED], 0);
  gtk_widget_grab_focus (self->compact ? self->path_label_btn : self->view);
}

static void
panel_remove_tab (FilePanel *self, int index)
{
  int n = gtk_notebook_get_n_pages (self->tabs);
  if (n <= 1 || index < 0)
    return;
  /* Switch while the outgoing page (and its snapshot) is still alive. */
  GtkWidget *page = gtk_notebook_get_nth_page (self->tabs, index);
  FolderTab *tab = g_object_get_data (G_OBJECT (page), "folder-tab");
  if (tab->pinned)
    {
      file_panel_show_message (self, "Unpin the tab before closing it");
      return;
    }
  g_queue_push_head (&self->closed_tabs, g_object_ref (page));
  if (self->closed_tabs.length > 10)
    g_object_unref (g_queue_pop_tail (&self->closed_tabs));
  if (index == gtk_notebook_get_current_page (self->tabs))
    gtk_notebook_set_current_page (self->tabs, index + 1 < n ? index + 1 : index - 1);
  gtk_notebook_remove_page (self->tabs, index);
  file_panel_update_layout (self);
  gtk_widget_grab_focus (self->compact ? self->path_label_btn : self->view);
}

static void
on_close_tab (GtkButton *button, GtkWidget *page)
{
  (void) button;
  FilePanel *self = FILE_PANEL (gtk_widget_get_ancestor (page, FILE_TYPE_PANEL));
  panel_remove_tab (self, gtk_notebook_page_num (self->tabs, page));
}

static void
update_tab_title (FolderTab *tab)
{
  g_autofree char *path = tab->location ? g_file_get_parse_name (tab->location) : g_strdup ("");
  g_autofree char *name = tab->location ? g_file_get_basename (tab->location) : NULL;
  g_autofree char *label = name && *name ? g_filename_display_name (name) : g_strdup (path);
  g_autofree char *title = g_strconcat (tab->pinned ? "● " : "", tab->locked ? "🔒 " : "",
                                         tab->alias ? tab->alias : tab->results ? "Results" : label, NULL);
  gtk_label_set_text (GTK_LABEL (tab->title), title);
  gtk_label_set_width_chars (GTK_LABEL (tab->title), tab->results ? 16 :
                             tab->locked || tab->pinned ? 12 : 8);
  g_autofree char *tip = g_strconcat (tab->results ? title : "",
                                      tab->results ? " · Snapshot for this session\n" : "",
                                      tab->pinned ? "Pinned · " : "",
                                      tab->locked ? "Locked · " : "", path, NULL);
  gtk_widget_set_tooltip_text (tab->title, tip);
  gtk_widget_set_visible (tab->close, !tab->pinned);
}

static GdkContentProvider *
on_tab_drag (GtkDragSource *source G_GNUC_UNUSED, double x G_GNUC_UNUSED,
             double y G_GNUC_UNUSED, GtkWidget *page)
{
  GtkWidget *tabs = gtk_widget_get_ancestor (page, GTK_TYPE_NOTEBOOK);
  if (!tabs || gtk_notebook_get_n_pages (GTK_NOTEBOOK (tabs)) < 2)
    return NULL;
  return gdk_content_provider_new_typed (GTK_TYPE_NOTEBOOK_PAGE,
                                        gtk_notebook_get_page (GTK_NOTEBOOK (tabs), page));
}

static gboolean
on_tab_drop (GtkDropTarget *drop G_GNUC_UNUSED, const GValue *value,
             double x G_GNUC_UNUSED, double y G_GNUC_UNUSED, FilePanel *target)
{
  GtkWidget *page = gtk_notebook_page_get_child (g_value_get_object (value));
  if (!page || !g_object_get_data (G_OBJECT (page), "folder-tab"))
    return FALSE;
  FilePanel *source = FILE_PANEL (gtk_widget_get_ancestor (page, FILE_TYPE_PANEL));
  if (!source || source == target || file_panel_tab_count (source) < 2)
    return FALSE;
  int index = gtk_notebook_page_num (source->tabs, page);
  if (index < 0)
    return FALSE;
  gtk_notebook_set_current_page (source->tabs, index);
  file_panel_move_tab (source, target);
  return TRUE;
}

static void
on_tab_pressed (GtkGestureClick *gesture, gint count G_GNUC_UNUSED,
                double x G_GNUC_UNUSED, double y G_GNUC_UNUSED, GtkWidget *page)
{
  FilePanel *self = FILE_PANEL (gtk_widget_get_ancestor (page, FILE_TYPE_PANEL));
  int index = gtk_notebook_page_num (self->tabs, page);
  guint button = gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (button == GDK_BUTTON_MIDDLE)
    {
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
      panel_remove_tab (self, index);
    }
  else if (button == GDK_BUTTON_SECONDARY)
    {
      gtk_notebook_set_current_page (self->tabs, index);
      gtk_widget_grab_focus (self->view);
      g_autoptr(GMenu) menu = g_menu_new ();
      g_menu_append (menu, self->tab->pinned ? "Unpin tab" : "Pin tab", "win.pin-tab");
      if (!file_panel_is_results (self))
        g_menu_append (menu, self->tab->locked ? "Unlock folder" : "Lock folder", "win.lock-tab");
      g_menu_append (menu, "Rename tab…", "win.rename-tab");
      if (file_panel_tab_count (self) > 1)
        {
          g_menu_append (menu, "Move to other panel", "win.move-tab");
          if (!self->tab->pinned)
            g_menu_append (menu, "Close tab", "win.close-tab");
        }
      if (!g_queue_is_empty (&self->closed_tabs))
        g_menu_append (menu, "Reopen closed tab", "win.reopen-tab");
      GtkWidget *bin = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
      gtk_popover_bin_set_menu_model (GTK_POPOVER_BIN (bin), G_MENU_MODEL (menu));
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
      gtk_popover_bin_popup (GTK_POPOVER_BIN (bin));
    }
}

static void
attach_tab_header (FilePanel *self, GtkWidget *page, GtkWidget *header)
{
  GtkWidget *bin = gtk_popover_bin_new ();
  gtk_popover_bin_set_child (GTK_POPOVER_BIN (bin), header);
  gtk_popover_bin_set_handle_input (GTK_POPOVER_BIN (bin), FALSE);
  GtkGesture *press = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (press), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (press), GTK_PHASE_CAPTURE);
  g_signal_connect_object (press, "pressed", G_CALLBACK (on_tab_pressed), page, 0);
  gtk_widget_add_controller (bin, GTK_EVENT_CONTROLLER (press));
  GtkDragSource *drag = gtk_drag_source_new ();
  gtk_drag_source_set_actions (drag, GDK_ACTION_MOVE);
  g_signal_connect_object (drag, "prepare", G_CALLBACK (on_tab_drag), page, 0);
  gtk_widget_add_controller (bin, GTK_EVENT_CONTROLLER (drag));
  gtk_notebook_append_page (self->tabs, page, bin);
}

static FolderTab *
panel_append_tab (FilePanel *self, GFile *location)
{
  FolderTab *tab = g_new0 (FolderTab, 1);
  tab->location = location ? g_object_ref (location) : NULL;
  tab->sort_field = DIR_SORT_NAME;
  tab->ascending = TRUE;
  GtkWidget *page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  g_object_set_data_full (G_OBJECT (page), "folder-tab", tab, folder_tab_free);
  tab->filter_entry = gtk_search_entry_new ();
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (tab->filter_entry),
                                         "Filter by name or tag:blue…");
  gtk_widget_set_tooltip_text (tab->filter_entry, "Filter by name or type tag: to see tagged files. Escape clears the filter.");
  gtk_widget_set_visible (tab->filter_entry, FALSE);
  g_signal_connect (tab->filter_entry, "changed", G_CALLBACK (on_filter_changed), self);
  GtkEventController *filter_keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (filter_keys, GTK_PHASE_CAPTURE);
  g_signal_connect (filter_keys, "key-pressed", G_CALLBACK (on_filter_key_pressed), self);
  gtk_widget_add_controller (tab->filter_entry, filter_keys);

  gtk_box_append (GTK_BOX (page), tab->filter_entry);

  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  tab->title = gtk_label_new ("");
  gtk_label_set_ellipsize (GTK_LABEL (tab->title), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_width_chars (GTK_LABEL (tab->title), 12);
  gtk_label_set_max_width_chars (GTK_LABEL (tab->title), 20);
  gtk_box_append (GTK_BOX (header), tab->title);
  GtkWidget *close = gtk_button_new_from_icon_name ("window-close-symbolic");
  tab->close = close;
  gtk_widget_add_css_class (close, "flat");
  gtk_widget_add_css_class (close, "circular");
  gtk_widget_set_tooltip_text (close, "Close tab");
  g_signal_connect_object (close, "clicked", G_CALLBACK (on_close_tab), page, 0);
  gtk_box_append (GTK_BOX (header), close);
  attach_tab_header (self, page, header);
  return tab;
}

void
file_panel_open_grouped_results (FilePanel *self, const char *title, GFile *root,
                                 GPtrArray *files, GArray *groups)
{
  g_return_if_fail (FILE_IS_PANEL (self) && G_IS_FILE (root) && files);
  g_return_if_fail (!groups || (g_array_get_element_size (groups) == sizeof (guint) &&
                                groups->len == files->len));
  FolderTab *tab = panel_append_tab (self, root);
  tab->alias = g_strdup (title && *title ? title : "Search results");
  tab->results = g_ptr_array_new_with_free_func (g_object_unref);
  if (groups)
    tab->groups = g_array_new (FALSE, FALSE, sizeof (guint));

  /* Do not let a caller's later filtering/reuse of the array affect
   * active workers. A path is selectable only once, even across groups. */
  g_autoptr(GHashTable) seen = g_hash_table_new (g_file_hash, (GEqualFunc) g_file_equal);
  for (guint i = 0; i < files->len; i++)
    {
      GFile *file = g_ptr_array_index (files, i);
      if (!g_hash_table_add (seen, file))
        continue;
      g_ptr_array_add (tab->results, g_object_ref (file));
      if (groups)
        g_array_append_val (tab->groups, g_array_index (groups, guint, i));
    }

  gtk_notebook_set_current_page (self->tabs, -1);
}

void
file_panel_open_results (FilePanel *self, const char *title, GFile *root, GPtrArray *files)
{
  file_panel_open_grouped_results (self, title, root, files, NULL);
}

gboolean
file_panel_is_results (FilePanel *self)
{
  return self->tab && self->tab->results;
}

void
file_panel_reveal_result (FilePanel *self)
{
  if (!file_panel_is_results (self) || file_panel_count_selected (self) != 1)
    return;
  DirEntry *entry = file_panel_get_first_selected_entry (self);
  if (entry)
    file_panel_reveal (self, dir_entry_get_file (entry));
}

void
file_panel_new_tab (FilePanel *self, GFile *location)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  g_return_if_fail (!location || G_IS_FILE (location));
  if (!location)
    location = file_panel_get_location (self);
  if (!location)
    return;
  panel_append_tab (self, location);
  gtk_notebook_set_current_page (self->tabs, -1);
}

static void
on_new_tab (GtkButton *button, FilePanel *self)
{
  (void) button;
  file_panel_new_tab (self, NULL);
}

void
file_panel_close_tab (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  panel_remove_tab (self, gtk_notebook_get_current_page (self->tabs));
}

void
file_panel_cycle_tab (FilePanel *self, int delta)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  int n = gtk_notebook_get_n_pages (self->tabs);
  int index = gtk_notebook_get_current_page (self->tabs);
  gtk_notebook_set_current_page (self->tabs, ((index + delta % n) + n) % n);
}

guint
file_panel_tab_count (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);
  return gtk_notebook_get_n_pages (self->tabs);
}

guint
file_panel_tab_index (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);
  return gtk_notebook_get_current_page (self->tabs);
}

gboolean
file_panel_tab_pinned (FilePanel *self)
{
  return self->tab->pinned;
}

gboolean
file_panel_tab_locked (FilePanel *self)
{
  return self->tab->locked || file_panel_is_results (self);
}

void
file_panel_toggle_pin (FilePanel *self)
{
  self->tab->pinned = !self->tab->pinned;
  update_tab_title (self->tab);
  file_panel_update_layout (self);
}

void
file_panel_toggle_lock (FilePanel *self)
{
  if (file_panel_is_results (self))
    {
      file_panel_show_message (self, "Results always open folders in new tabs");
      return;
    }
  self->tab->locked = !self->tab->locked;
  update_tab_title (self->tab);
  file_panel_update_layout (self);
  if (self->tab->locked)
    file_panel_show_message (self, "Locked · navigation opens a new tab");
  else
    file_panel_show_message (self, NULL);
}

static void
on_rename_tab (const char *name, gpointer data)
{
  g_autoptr(GtkWidget) page = data;
  FilePanel *self = FILE_PANEL (gtk_widget_get_ancestor (page, FILE_TYPE_PANEL));
  if (!self || !name)
    return;
  FolderTab *tab = g_object_get_data (G_OBJECT (page), "folder-tab");
  g_free (tab->alias);
  tab->alias = g_strdup (name);
  if (!*g_strstrip (tab->alias))
    g_clear_pointer (&tab->alias, g_free);
  update_tab_title (tab);
  file_panel_update_layout (self);
}

void
file_panel_rename_tab (FilePanel *self)
{
  GtkWidget *page = gtk_notebook_get_nth_page (self->tabs, file_panel_tab_index (self));
  dialogs_prompt_action (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                       "Rename tab · leave blank for folder name",
                       self->tab->alias ? self->tab->alias : "", "Rename", on_rename_tab, g_object_ref (page));
}

/* Recreate the page to bind filter and gesture handlers to its new panel.
 * Navigation history and pending selection are moved, never shared. */
static void
adopt_tab (FilePanel *self, FolderTab *old)
{
  FolderTab *tab = panel_append_tab (self, old->location);
  tab->results = g_steal_pointer (&old->results);
  tab->groups = g_steal_pointer (&old->groups);
  tab->alias = g_steal_pointer (&old->alias);
  tab->locked = old->locked;
  tab->pinned = old->pinned;
  tab->restoring = old->restoring;
  tab->sort_field = old->sort_field;
  tab->ascending = old->ascending;
  tab->selected = g_steal_pointer (&old->selected);
  tab->reveal = g_steal_pointer (&old->reveal);
  tab->scroll = old->scroll;
  tab->back = old->back;
  tab->forward = old->forward;
  g_queue_init (&old->back);
  g_queue_init (&old->forward);
  tab->filter_open = old->filter_open;
  gtk_editable_set_text (GTK_EDITABLE (tab->filter_entry),
                         gtk_editable_get_text (GTK_EDITABLE (old->filter_entry)));
  gtk_notebook_set_current_page (self->tabs, -1);
}

void
file_panel_reopen_tab (FilePanel *self)
{
  g_autoptr(GtkWidget) page = g_queue_pop_head (&self->closed_tabs);
  if (page)
    adopt_tab (self, g_object_get_data (G_OBJECT (page), "folder-tab"));
  else
    file_panel_show_message (self, "No closed tabs to reopen");
}

void
file_panel_move_tab (FilePanel *self, FilePanel *target)
{
  if (self == target || file_panel_tab_count (self) < 2)
    {
      file_panel_show_message (self, "Keep at least one tab in each panel");
      return;
    }
  int index = gtk_notebook_get_current_page (self->tabs);
  FolderTab *old = self->tab;
  gtk_notebook_set_current_page (self->tabs, index > 0 ? index - 1 : 1);
  adopt_tab (target, old);
  gtk_notebook_remove_page (self->tabs, index);
  file_panel_update_layout (self);
  file_panel_focus (target);
}

static char *
snapshot_uri (GFile *file)
{
  if (!file)
    return NULL;
  g_autofree char *raw = g_file_get_uri (file);
  if (g_file_is_native (file))
    return g_steal_pointer (&raw);
  g_autoptr(GUri) uri = g_uri_parse (raw, G_URI_FLAGS_ENCODED | G_URI_FLAGS_HAS_PASSWORD, NULL);
  return uri ? g_uri_to_string_partial (uri, G_URI_HIDE_PASSWORD |
                                             G_URI_HIDE_QUERY | G_URI_HIDE_FRAGMENT) : NULL;
}

GVariant *
file_panel_snapshot (FilePanel *self)
{
  GVariantBuilder tabs;
  g_variant_builder_init (&tabs, G_VARIANT_TYPE ("a(ssubbbsb)"));
  guint saved = 0, index = 0;
  for (guint i = 0; i < file_panel_tab_count (self); i++)
    {
      GtkWidget *page = gtk_notebook_get_nth_page (self->tabs, i);
      FolderTab *tab = g_object_get_data (G_OBJECT (page), "folder-tab");
      /* Results contain transient paths, potentially on several mounts.
       * Only save real folders, falling back to the search root if needed. */
      if (tab->results)
        continue;
      g_autofree char *uri = snapshot_uri (tab->location);
      if (!uri)
        {
          g_variant_builder_clear (&tabs);
          return NULL;
        }
      gboolean active = self->tab == tab;
      if (active || (file_panel_is_results (self) && i < file_panel_tab_index (self)))
        index = saved;
      saved++;
      g_variant_builder_add (&tabs, "(ssubbbsb)", uri, tab->alias ? tab->alias : "",
                             active ? self->sort_field : tab->sort_field,
                             active ? self->sort_ascending : tab->ascending,
                             tab->pinned, tab->locked,
                             gtk_editable_get_text (GTK_EDITABLE (tab->filter_entry)),
                             active ? gtk_widget_get_visible (tab->filter_entry) : tab->filter_open);
    }
  if (!saved)
    {
      g_autofree char *uri = snapshot_uri (self->tab->location);
      if (!uri)
        {
          g_variant_builder_clear (&tabs);
          return NULL;
        }
      g_variant_builder_add (&tabs, "(ssubbbsb)", uri, "", DIR_SORT_NAME,
                             TRUE, FALSE, FALSE, "", FALSE);
    }
  return g_variant_ref_sink (g_variant_new (FILE_PANEL_STATE_TYPE, index, &tabs));
}

gboolean
file_panel_state_valid (GVariant *state)
{
  if (!state || !g_variant_is_of_type (state, G_VARIANT_TYPE (FILE_PANEL_STATE_TYPE)))
    return FALSE;
  g_autoptr(GVariant) tabs = g_variant_get_child_value (state, 1);
  guint index;
  g_variant_get_child (state, 0, "u", &index);
  if (index >= g_variant_n_children (tabs))
    return FALSE;
  GVariantIter iter;
  const char *uri;
  guint sort;
  g_variant_iter_init (&iter, tabs);
  while (g_variant_iter_next (&iter, "(&s&subbb&sb)", &uri, NULL, &sort, NULL, NULL, NULL, NULL, NULL))
    if (sort > DIR_SORT_MODE || !g_uri_is_valid (uri, G_URI_FLAGS_ENCODED, NULL))
      return FALSE;
  return TRUE;
}

gboolean
file_panel_restore (FilePanel *self, GVariant *state)
{
  if (!file_panel_state_valid (state))
    return FALSE;
  guint old_count = file_panel_tab_count (self);
  guint active;
  g_variant_get_child (state, 0, "u", &active);
  g_autoptr(GVariant) tabs = g_variant_get_child_value (state, 1);
  GVariantIter iter;
  g_variant_iter_init (&iter, tabs);
  const char *uri, *alias, *filter;
  guint sort;
  gboolean asc, pinned, locked, open;
  while (g_variant_iter_next (&iter, "(&s&subbb&sb)", &uri, &alias, &sort, &asc,
                              &pinned, &locked, &filter, &open))
    {
      g_autoptr(GFile) location = g_file_new_for_uri (uri);
      FolderTab *tab = panel_append_tab (self, location);
      tab->alias = *alias ? g_strdup (alias) : NULL;
      tab->pinned = pinned;
      tab->locked = locked;
      tab->restoring = TRUE;
      tab->sort_field = sort;
      tab->ascending = asc;
      tab->filter_open = open || *filter;
      gtk_editable_set_text (GTK_EDITABLE (tab->filter_entry), filter);
      update_tab_title (tab);
    }
  /* Load only the requested tab. The remaining folders stay lazy. */
  gtk_notebook_set_current_page (self->tabs, old_count + active);
  for (guint i = 0; i < old_count; i++)
    gtk_notebook_remove_page (self->tabs, 0);
  file_panel_update_layout (self);
  return TRUE;
}

/* VTE draws the terminal independently of GTK's theme. Give ANSI colors
 * such as yellow and blue enough contrast on both backgrounds. */
static void
update_terminal_colors (AdwStyleManager *style, GParamSpec *pspec, VteTerminal *terminal)
{
  (void) pspec;
  static const char *light[] = {
    "#171717", "#b21f30", "#176d36", "#815200", "#18509e", "#79369a", "#00676c", "#dadada",
    "#606060", "#cf2838", "#167f42", "#965f00", "#1a64c4", "#9141ac", "#007c80", "#ffffff"
  };
  static const char *dark[] = {
    "#171717", "#ff7770", "#57e389", "#f5c211", "#70b0ff", "#dc8add", "#5bc8af", "#deddda",
    "#9a9996", "#ffada8", "#8ff0a4", "#f9f06b", "#99c1f1", "#f0b2f3", "#93ddc2", "#ffffff"
  };
  gboolean is_dark = adw_style_manager_get_dark (style);
  gboolean contrast = adw_style_manager_get_high_contrast (style);
  GdkRGBA fg, bg, palette[16];
  gdk_rgba_parse (&fg, is_dark ? "#ffffff" : contrast ? "#000000" : "#222226");
  gdk_rgba_parse (&bg, is_dark ? (contrast ? "#000000" : "#1e1e1e") : "#ffffff");
  for (guint i = 0; i < G_N_ELEMENTS (palette); i++)
    gdk_rgba_parse (&palette[i], is_dark ? dark[i] : light[i]);
  vte_terminal_set_colors (terminal, &fg, &bg, palette, G_N_ELEMENTS (palette));
}

static void
file_panel_constructed (GObject *object)
{
  FilePanel *self = (FilePanel *) object;

  G_OBJECT_CLASS (file_panel_parent_class)->constructed (object);

  gtk_widget_set_margin_start (GTK_WIDGET (self), 6);
  gtk_widget_set_margin_end (GTK_WIDGET (self), 6);
  gtk_widget_set_margin_top (GTK_WIDGET (self), 6);
  /* GtkBox defaults to horizontal; the panel stacks the path bar, the
     listing and the footer vertically. */
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self),
                                  GTK_ORIENTATION_VERTICAL);
  gtk_box_set_spacing (GTK_BOX (self), 6);

  /* Keep the header to a single line. The address, ancestor menu and
     filter each expand on demand instead of competing for the width. */
  GtkWidget *path_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
  gtk_widget_add_css_class (path_box, "panel-header");
  self->role_label = gtk_label_new ("Destination");
  gtk_widget_add_css_class (self->role_label, "caption-heading");
  /* Do not move the controls under the pointer when focus switches. */
  gtk_label_set_width_chars (GTK_LABEL (self->role_label), 11);
  gtk_widget_set_margin_start (self->role_label, 6);
  gtk_widget_set_margin_end (self->role_label, 4);
  gtk_box_append (GTK_BOX (path_box), self->role_label);

  self->hist_back = gtk_button_new_from_icon_name ("go-previous-symbolic");
  gtk_widget_set_tooltip_text (self->hist_back, "Back (Alt+Left)");
  gtk_widget_set_sensitive (self->hist_back, FALSE);
  g_signal_connect (self->hist_back, "clicked",
                    G_CALLBACK (on_hist_back_clicked), self);
  self->hist_forward = gtk_button_new_from_icon_name ("go-next-symbolic");
  gtk_widget_set_tooltip_text (self->hist_forward, "Forward (Alt+Right)");
  gtk_widget_set_sensitive (self->hist_forward, FALSE);
  g_signal_connect (self->hist_forward, "clicked",
                    G_CALLBACK (on_hist_forward_clicked), self);
  self->up_button = gtk_button_new_from_icon_name ("go-up-symbolic");
  gtk_widget_set_tooltip_text (self->up_button, "Up one level (Alt+Up)");
  g_signal_connect (self->up_button, "clicked", G_CALLBACK (on_up_clicked), self);
  self->reveal_button = gtk_button_new_from_icon_name ("folder-open-symbolic");
  gtk_widget_set_tooltip_text (self->reveal_button, "Show in containing folder");
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->reveal_button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "Show in containing folder", -1);
  g_signal_connect_swapped (self->reveal_button, "clicked", G_CALLBACK (file_panel_reveal_result), self);

  self->crumbs = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (self->crumbs, "path-crumbs");
  self->path_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->path_label), 0);
  gtk_label_set_ellipsize (GTK_LABEL (self->path_label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_add_css_class (self->path_label, "heading");
  self->path_label_btn = gtk_button_new ();
  gtk_button_set_child (GTK_BUTTON (self->path_label_btn), self->path_label);
  gtk_widget_set_hexpand (self->path_label_btn, TRUE);
  g_signal_connect_swapped (self->path_label_btn, "clicked",
                            G_CALLBACK (file_panel_edit_path), self);
  self->path_menu = gtk_menu_button_new ();
  gtk_menu_button_set_create_popup_func (GTK_MENU_BUTTON (self->path_menu),
                                         create_path_menu, self, NULL);
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (self->path_menu), "pan-down-symbolic");
  gtk_widget_set_tooltip_text (self->path_menu, "Go to a parent folder or Home");

  self->path_entry = gtk_entry_new ();
  gtk_widget_set_hexpand (self->path_entry, TRUE);
  gtk_editable_set_width_chars (GTK_EDITABLE (self->path_entry), 6);
  gtk_widget_set_tooltip_text (self->path_entry, "Enter to open, Escape to cancel");
  GtkEntry *address = GTK_ENTRY (self->path_entry);
  gtk_entry_set_icon_from_icon_name (address, GTK_ENTRY_ICON_PRIMARY, "window-close-symbolic");
  gtk_entry_set_icon_tooltip_text (address, GTK_ENTRY_ICON_PRIMARY, "Cancel editing (Esc)");
  gtk_entry_set_icon_from_icon_name (address, GTK_ENTRY_ICON_SECONDARY, "go-next-symbolic");
  gtk_entry_set_icon_tooltip_text (address, GTK_ENTRY_ICON_SECONDARY, "Open folder (Enter)");
  g_signal_connect (address, "icon-release", G_CALLBACK (on_path_icon), self);
  g_signal_connect_swapped (address, "activate", G_CALLBACK (panel_commit_path_edit), self);
  gtk_widget_set_visible (self->path_entry, FALSE);
  GtkEventController *keys = gtk_event_controller_key_new ();
  g_signal_connect (keys, "key-pressed", G_CALLBACK (on_path_key), self);
  gtk_widget_add_controller (self->path_entry, keys);
  GtkEventController *focus = gtk_event_controller_focus_new ();
  g_signal_connect (focus, "leave", G_CALLBACK (on_path_focus_leave), self);
  gtk_widget_add_controller (self->path_entry, focus);

  self->filter_toggle = gtk_toggle_button_new ();
  gtk_button_set_icon_name (GTK_BUTTON (self->filter_toggle), "system-search-symbolic");
  g_signal_connect (self->filter_toggle, "toggled", G_CALLBACK (on_filter_toggled), self);
  self->new_tab_button = gtk_button_new_from_icon_name ("tab-new-symbolic");
  g_signal_connect (self->new_tab_button, "clicked", G_CALLBACK (on_new_tab), self);

  self->terminal_toggle = gtk_button_new_from_icon_name ("utilities-terminal-symbolic");
  g_signal_connect (self->terminal_toggle, "clicked",
                    G_CALLBACK (on_terminal_button_clicked), self);

  GtkWidget *controls[] = {
    self->hist_back, self->hist_forward, self->up_button, self->crumbs, self->path_label_btn,
    self->path_entry, self->path_menu, self->reveal_button, self->filter_toggle,
    self->new_tab_button, self->terminal_toggle
  };
  for (guint i = 0; i < G_N_ELEMENTS (controls); i++)
    {
      if (controls[i] != self->path_entry)
        gtk_widget_add_css_class (controls[i], "flat");
      gtk_box_append (GTK_BOX (path_box), controls[i]);
    }
  gtk_box_append (GTK_BOX (self), path_box);
  self->tabs = GTK_NOTEBOOK (gtk_notebook_new ());
  gtk_notebook_set_scrollable (self->tabs, TRUE);
  GtkDropTarget *tab_drop = gtk_drop_target_new (GTK_TYPE_NOTEBOOK_PAGE, GDK_ACTION_MOVE);
  g_signal_connect (tab_drop, "drop", G_CALLBACK (on_tab_drop), self);
  gtk_widget_add_controller (GTK_WIDGET (self), GTK_EVENT_CONTROLLER (tab_drop));
  gtk_notebook_set_show_border (self->tabs, FALSE);
  gtk_box_append (GTK_BOX (self), GTK_WIDGET (self->tabs));
  self->tab = panel_append_tab (self, file_panel_get_location (self));
  g_signal_connect_after (self->tabs, "switch-page", G_CALLBACK (on_switch_tab), self);

  /* Listing. */
  self->name_hint = gtk_label_new ("");
  gtk_widget_set_visible (self->name_hint, FALSE);
  gtk_widget_set_can_target (self->name_hint, FALSE);
  gtk_widget_set_halign (self->name_hint, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (self->name_hint, "osd");
  gtk_widget_add_css_class (self->name_hint, "name-hint");
  gtk_label_set_wrap (GTK_LABEL (self->name_hint), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (self->name_hint), PANGO_WRAP_WORD_CHAR);
  self->view = file_panel_build_view (self);
  g_object_ref_sink (self->details);

  GtkWidget *scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                  GTK_POLICY_AUTOMATIC,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (scroller, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), self->view);
  self->scroller = scroller;

  /* Wrap the listing in a popover bin: right-click (or long-press) pops
   * up the context menu built from the win.* actions. */
  self->popover_bin = gtk_popover_bin_new ();
  gtk_popover_bin_set_handle_input (GTK_POPOVER_BIN (self->popover_bin),
                                    TRUE);
  gtk_popover_bin_set_child (GTK_POPOVER_BIN (self->popover_bin), scroller);
  self->listing = gtk_overlay_new ();
  gtk_overlay_set_child (GTK_OVERLAY (self->listing), self->popover_bin);
  add_empty_state (self);
  gtk_overlay_add_overlay (GTK_OVERLAY (self->listing), self->name_hint);
  GtkGesture *press = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (press), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (press), GTK_PHASE_CAPTURE);
  g_signal_connect (press, "pressed", G_CALLBACK (on_listing_press), self);
  gtk_widget_add_controller (self->listing, GTK_EVENT_CONTROLLER (press));
  GtkGesture *hold = gtk_gesture_long_press_new ();
  gtk_gesture_single_set_touch_only (GTK_GESTURE_SINGLE (hold), TRUE);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (hold), GTK_PHASE_CAPTURE);
  g_signal_connect (hold, "pressed", G_CALLBACK (on_listing_long_press), self);
  gtk_widget_add_controller (self->listing, GTK_EVENT_CONTROLLER (hold));
  gtk_box_append (GTK_BOX (self), self->listing);

  /* Terminal pane: header (badge + path + close button), the VTE and
     the find bar, stacked vertically. Built detached; the window docks
     it full-width below the panels (see file_panel_get_terminal_area). */
  self->terminal_area = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_add_css_class (self->terminal_area, "terminal-area");

  GtkWidget *term_header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (term_header, "terminal-header");

  self->term_badge = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->term_badge), 0.5);
  gtk_widget_add_css_class (self->term_badge, "term-badge");

  self->term_path_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->term_path_label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (self->term_path_label),
                           PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (self->term_path_label);
  gtk_widget_add_css_class (self->term_path_label, "dim-label");
  gtk_widget_set_hexpand (self->term_path_label, TRUE);
  self->term_copy_cd = gtk_button_new_with_label ("Copy cd");
  gtk_widget_set_sensitive (self->term_copy_cd, FALSE);
  g_signal_connect_object (self->term_copy_cd, "clicked",
                           G_CALLBACK (on_terminal_copy_cd), self, 0);

  GtkWidget *term_max = gtk_button_new_from_icon_name (
    "view-fullscreen-symbolic");
  gtk_widget_set_tooltip_text (term_max, "Maximize the bottom area");
  gtk_widget_set_valign (term_max, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (term_max, "flat");
  g_signal_connect_object (term_max, "clicked",
                           G_CALLBACK (on_terminal_maximize_clicked), self, 0);

  GtkWidget *term_close = gtk_button_new_from_icon_name (
    "window-close-symbolic");
  gtk_widget_set_tooltip_text (term_close, "Close terminal");
  gtk_widget_set_valign (term_close, GTK_ALIGN_CENTER);
  g_signal_connect_object (term_close, "clicked",
                           G_CALLBACK (on_terminal_close_clicked), self, 0);

  gtk_box_append (GTK_BOX (term_header), self->term_badge);
  gtk_box_append (GTK_BOX (term_header), self->term_path_label);
  gtk_box_append (GTK_BOX (term_header), self->term_copy_cd);
  gtk_box_append (GTK_BOX (term_header), term_max);
  gtk_box_append (GTK_BOX (term_header), term_close);
  gtk_box_append (GTK_BOX (self->terminal_area), term_header);

  self->terminal = vte_terminal_new ();
  AdwStyleManager *style = adw_style_manager_get_default ();
  update_terminal_colors (style, NULL, VTE_TERMINAL (self->terminal));
  g_signal_connect_object (style, "notify::dark", G_CALLBACK (update_terminal_colors),
                           self->terminal, 0);
  g_signal_connect_object (style, "notify::high-contrast", G_CALLBACK (update_terminal_colors),
                           self->terminal, 0);
  vte_terminal_set_scrollback_lines (VTE_TERMINAL (self->terminal), 10000);
  g_signal_connect_object (self->terminal, "child-exited",
                           G_CALLBACK (on_shell_child_exited), self, 0);
  gtk_widget_set_hexpand (self->terminal, TRUE);
  gtk_widget_set_vexpand (self->terminal, TRUE);
  gtk_widget_set_margin_start (self->terminal, 4);
  gtk_widget_set_margin_end (self->terminal, 4);
  gtk_widget_set_margin_bottom (self->terminal, 4);

#if VTE_CHECK_VERSION(0, 78, 0)
  g_signal_connect_object (self->terminal, "termprops-changed",
                           G_CALLBACK (on_terminal_props), self, 0);
#endif
  g_signal_connect_object (self->terminal, "commit",
                           G_CALLBACK (on_terminal_commit), self, 0);

  GtkEventController *shortcuts = gtk_shortcut_controller_new ();
  gtk_event_controller_set_propagation_phase (shortcuts, GTK_PHASE_CAPTURE);
  gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (shortcuts),
    gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_v, GDK_CONTROL_MASK | GDK_SHIFT_MASK),
                      gtk_signal_action_new ("paste-clipboard")));
  gtk_widget_add_controller (self->terminal, shortcuts);

  gtk_box_append (GTK_BOX (self->terminal_area), self->terminal);

  /* Find bar for the terminal (Ctrl+F), shown under it while active. */
  self->term_search_bar = gtk_search_bar_new ();
  {
    self->term_search_entry = gtk_search_entry_new ();
    gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (self->term_search_entry),
                                           "Find text · Enter next · Shift+Enter previous");
    gtk_widget_set_hexpand (self->term_search_entry, TRUE);
    g_signal_connect_object (self->term_search_entry, "changed",
                             G_CALLBACK (on_term_search_changed), self, 0);
    GtkEventController *keys = gtk_event_controller_key_new ();
    gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
    g_signal_connect_object (keys, "key-pressed",
                             G_CALLBACK (on_term_search_key), self, 0);
    gtk_widget_add_controller (self->term_search_entry, keys);
    gtk_search_bar_set_child (GTK_SEARCH_BAR (self->term_search_bar),
                              self->term_search_entry);
  }
  gtk_widget_set_visible (self->term_search_bar, FALSE);
  gtk_box_append (GTK_BOX (self->terminal_area), self->term_search_bar);

  gtk_widget_set_visible (self->terminal_area, FALSE);

  /* Filesystem space yields to errors and transient operation messages. */
  self->footer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (self->footer, "caption");
  gtk_widget_set_margin_start (self->footer, 6);
  gtk_widget_set_margin_end (self->footer, 6);
  gtk_widget_set_margin_bottom (self->footer, 6);
  self->selection_label = gtk_label_new ("");
  self->status_label = gtk_label_new ("");
  self->free_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->selection_label), 0);
  gtk_widget_set_hexpand (self->selection_label, TRUE);
  gtk_widget_add_css_class (self->free_label, "dim-label");
  GtkWidget *labels[] = { self->selection_label, self->status_label, self->free_label };
  for (guint i = 0; i < G_N_ELEMENTS (labels); i++)
    {
      gtk_label_set_ellipsize (GTK_LABEL (labels[i]), PANGO_ELLIPSIZE_END);
      dialogs_enable_overflow_tooltip (labels[i]);
      gtk_box_append (GTK_BOX (self->footer), labels[i]);
    }
  gtk_box_append (GTK_BOX (self), self->footer);

  /* Panel-level keys. */
  GtkEventController *key_controller = gtk_event_controller_key_new ();
  g_signal_connect (key_controller, "key-pressed",
                    G_CALLBACK (on_panel_key_pressed), self);
  gtk_widget_add_controller (GTK_WIDGET (self), key_controller);

  /* Model signals. */
  g_signal_connect_object (self->model, "loaded",
                           G_CALLBACK (on_model_loaded), self, 0);
  GSettings *tags = commander_config_settings_for ("file-tags");
  if (tags)
    g_signal_connect_object (tags, "changed::file-tags",
                             G_CALLBACK (on_tags_changed), self, G_CONNECT_AFTER);
  g_signal_connect_object (directory_model_get_selection (self->model),
                           "selection-changed",
                           G_CALLBACK (on_selection_changed), self, 0);

  /* Drag & drop (text/uri-list) with the other panel. */
  file_panel_setup_dnd (self);
  setup_columns (self);

  file_panel_update_footer (self);
  file_panel_update_shortcuts (self);
  file_panel_update_layout (self);
  file_panel_set_active (self, FALSE);
}

static void
file_panel_set_property (GObject *object,
                         guint prop_id,
                         const GValue *value,
                         GParamSpec *pspec)
{
  FilePanel *self = (FilePanel *) object;

  switch (prop_id)
    {
    case PROP_MODEL:
      g_set_object (&self->model, g_value_get_object (value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
file_panel_get_property (GObject *object,
                         guint prop_id,
                         GValue *value,
                         GParamSpec *pspec)
{
  FilePanel *self = (FilePanel *) object;

  switch (prop_id)
    {
    case PROP_MODEL:
      g_value_set_object (value, self->model);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
file_panel_dispose (GObject *object)
{
  FilePanel *self = (FilePanel *) object;

  g_queue_clear_full (&self->closed_tabs, g_object_unref);
  g_clear_object (&self->column_actions);
  /* When a grid is active we own the last reference to the details
   * view. Its sorter emits "changed" while GTK tears down the columns. */
  g_clear_object (&self->model);
  g_clear_object (&self->details);
  g_clear_pointer (&self->term_badge_class, g_free);

  self->path_editing = FALSE;
  g_clear_handle_id (&self->scroll_source, g_source_remove);
  g_cancellable_cancel (self->space_query);
  g_clear_object (&self->space_query);
  g_cancellable_cancel (self->term_spawn);
  g_clear_object (&self->term_spawn);

  if (self->tabs)
    {
      g_signal_handlers_disconnect_by_func (self->tabs, on_switch_tab, self);
      self->tabs = NULL;
    }
  g_clear_pointer (&self->debug_state, g_free);

  G_OBJECT_CLASS (file_panel_parent_class)->dispose (object);
}

static void
file_panel_class_init (FilePanelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->constructed = file_panel_constructed;
  object_class->dispose = file_panel_dispose;
  object_class->get_property = file_panel_get_property;
  object_class->set_property = file_panel_set_property;

  file_panel_params[PROP_MODEL] =
    g_param_spec_object ("model", NULL, NULL, DIR_TYPE_MODEL,
                         G_PARAM_CONSTRUCT_ONLY |
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, FILE_PANEL_N_PROPS,
                                     file_panel_params);

  file_panel_signals[TERMINAL_REQUESTED] =
    g_signal_new ("terminal-requested", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  file_panel_signals[TERMINAL_CLOSED] =
    g_signal_new ("terminal-closed", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  file_panel_signals[MAXIMIZE_REQUESTED] =
    g_signal_new ("maximize-requested", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

  file_panel_signals[TAB_CHANGED] =
    g_signal_new ("tab-changed", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  file_panel_signals[FOLDER_CHANGED] =
    g_signal_new ("folder-changed", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  gtk_widget_class_set_css_name (widget_class, "filepanel");
}

static void
file_panel_init (FilePanel *self)
{
  GdkDisplay *display = gtk_widget_get_display (GTK_WIDGET (self));
  if (!g_object_get_data (G_OBJECT (display), "commander-panel-style"))
    {
      g_autoptr(GtkCssProvider) css = gtk_css_provider_new ();
      gtk_css_provider_load_from_string (css,
        "filepanel .path-crumbs button { padding-left: 5px; padding-right: 5px; min-width: 16px; }"
        "filepanel .panel-header { border-top: 3px solid transparent;"
        "  border-radius: 8px; padding: 1px 2px 3px; }"
        "filepanel.active-panel .panel-header { border-top-color: var(--accent-color, currentColor);"
        "  background-color: color-mix(in srgb, var(--accent-color, currentColor) 20%, transparent); }"
        "filepanel:not(.active-panel) gridview child:selected,"
        "filepanel:not(.active-panel) columnview row:selected {"
        "  background-color: color-mix(in srgb, currentColor 9%, transparent);"
        "  color: inherit; }");
      gtk_style_context_add_provider_for_display (
        display, GTK_STYLE_PROVIDER (css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
      g_object_set_data (G_OBJECT (display), "commander-panel-style", GINT_TO_POINTER (1));
    }
  /* Matches the initial Name-ascending sort applied in build_view(). */
  self->sort_field = DIR_SORT_NAME;
  self->sort_ascending = TRUE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

FilePanel *
file_panel_new (DirectoryModel *model)
{
  g_return_val_if_fail (DIR_IS_MODEL (model), NULL);

  return g_object_new (FILE_TYPE_PANEL, "model", model, NULL);
}

DirectoryModel *
file_panel_get_model (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return self->model;
}

GtkWidget *
file_panel_get_view (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return self->view;
}

/* ------------------------------------------------------------------ */
/* Back/forward history (U1) + breadcrumb bar (U4)                     */
/* ------------------------------------------------------------------ */

#define PANEL_HISTORY_CAP 50   /* per stack; older entries fall off */

/* Same directory by path (falling back to the URI for non-file
 * locations)? Used to dedupe consecutive repeats of a navigation. */
static gboolean
panel_same_location (GFile *a, GFile *b)
{
  if (a == b)
    return TRUE;
  if (a == NULL || b == NULL)
    return FALSE;

  g_autofree char *pa = g_file_get_path (a);
  g_autofree char *pb = g_file_get_path (b);
  if (pa != NULL && pb != NULL)
    return g_strcmp0 (pa, pb) == 0;

  g_autofree char *ua = g_file_get_uri (a);
  g_autofree char *ub = g_file_get_uri (b);
  return g_strcmp0 (ua, ub) == 0;
}

static void
panel_update_history_ui (FilePanel *self)
{
  gtk_widget_set_sensitive (self->hist_back,
                            g_queue_get_length (&self->tab->back) > 0);
  gtk_widget_set_sensitive (self->hist_forward,
                            g_queue_get_length (&self->tab->forward) > 0);
}

/* The single place the panel changes directory. @record pushes the
 * outgoing dir onto the back stack and drops the forward branch —
 * every real navigation (Enter, double-click, breadcrumbs, Alt+Up,
 * path entry, cd-follow) goes through file_panel_navigate() with
 * TRUE; history steps pass FALSE because they move the stacks
 * themselves. @location stays owned by the caller. */
static void
panel_go_to (FilePanel *self, GFile *location, gboolean record)
{
  panel_leave_path_edit (self, FALSE);
  if (file_panel_is_results (self))
    {
      file_panel_new_tab (self, location);
      return;
    }
  if (panel_same_location (location, self->tab->location))
    return;   /* consecutive repeat: nothing to record, nothing to do */

  if (self->tab->locked)
    {
      file_panel_new_tab (self, location);
      return;
    }
  if (record)
    {
      if (self->tab->location != NULL)
        {
          g_queue_push_tail (&self->tab->back,
                             g_object_ref (self->tab->location));
          while (g_queue_get_length (&self->tab->back) >
                 PANEL_HISTORY_CAP)
            g_object_unref (g_queue_pop_head (&self->tab->back));
        }
      g_queue_clear_full (&self->tab->forward, g_object_unref);
    }

  g_set_object (&self->tab->location, location);

  g_clear_pointer (&self->tab->selected, g_hash_table_unref);
  self->tab->scroll = 0;
  self->tab->restoring = FALSE;
  panel_load_tab (self, FALSE);
  g_signal_emit (self, file_panel_signals[FOLDER_CHANGED], 0);
}

static void
panel_load_tab (FilePanel *self, gboolean switching)
{
  FolderTab *tab = self->tab;
  self->type_len = 0;
  gtk_widget_set_visible (self->name_hint, FALSE);
  g_autoptr(GFile) reveal = g_steal_pointer (&tab->reveal);
  g_clear_handle_id (&self->scroll_source, g_source_remove);
  self->scroll_pending = TRUE;
  /* Always start a fresh load, even if both tabs hold the same GFile.
     Clear the old rows before applying the new filter and sort so we
     don't sort a potentially large directory on our way out. */
  g_autoptr(GFile) duplicate = tab->location == file_panel_get_location (self)
                            && tab->location ? g_file_dup (tab->location) : NULL;
  if (tab->results)
    {
      gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (tab->filter_entry),
                                             "Filter by name, folder or tag:…");
      directory_model_set_results (self->model, tab->location, tab->results, tab->groups);
    }
  else
    directory_model_set_location (self->model, duplicate ? duplicate : tab->location);
  if (switching)
    {
      /* Filter changes normally discard pending selection. */
      GHashTable *saved = g_steal_pointer (&tab->selected);
      gtk_widget_set_visible (tab->filter_entry, tab->filter_open);
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->filter_toggle), tab->filter_open);
      on_filter_changed (GTK_EDITABLE (tab->filter_entry), self);
      file_panel_set_sort (self, tab->sort_field, tab->ascending);
      tab->selected = saved;
      tab->reveal = g_steal_pointer (&reveal);
    }
  panel_update_history_ui (self);
  panel_update_location (self);
  if (tab->location)
    gtk_label_set_text (GTK_LABEL (self->selection_label), "Loading…");
  gtk_label_set_text (GTK_LABEL (self->free_label), "");
  file_panel_show_message (self, NULL);
  gtk_widget_set_visible (self->empty, FALSE);

  /* Follow the listing with the panel's terminal, when idle. */
  panel_sync_terminal_cwd (self);
}

static void
on_hist_back_clicked (GtkButton *button, FilePanel *self)
{
  (void) button;
  file_panel_history_back (self);
}

static void
on_hist_forward_clicked (GtkButton *button, FilePanel *self)
{
  (void) button;
  file_panel_history_forward (self);
}

/* The menu keeps every ancestor clickable even when the path is
 * ellipsized. Hold GFiles directly so navigation preserves URI semantics. */
static void
on_crumb_clicked (GtkButton *button, FilePanel *self)
{
  g_autoptr(GFile) folder = g_object_ref (g_object_get_data (G_OBJECT (button), "folder"));
  gtk_menu_button_popdown (GTK_MENU_BUTTON (self->path_menu));
  file_panel_navigate (self, folder);
}

static void
panel_add_crumb (FilePanel *self, GtkBox *box, GFile *folder, const char *title)
{
  g_autofree char *path = g_file_get_parse_name (folder);
  GtkWidget *button = gtk_button_new ();
  GtkWidget *label = gtk_label_new (title ? title : path);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 36);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_button_set_child (GTK_BUTTON (button), label);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_tooltip_text (button, path);
  g_object_set_data_full (G_OBJECT (button), "folder", g_object_ref (folder), g_object_unref);
  g_signal_connect (button, "clicked", G_CALLBACK (on_crumb_clicked), self);
  gtk_box_append (box, button);
}

static void
create_path_menu (GtkMenuButton *menu, gpointer user_data)
{
  FilePanel *self = FILE_PANEL (user_data);
  GtkWidget *popover = gtk_popover_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  g_autoptr(GFile) home = g_file_new_for_path (g_get_home_dir ());
  panel_add_crumb (self, GTK_BOX (box), home, "Home");
  GFile *location = file_panel_get_location (self);
  g_autoptr(GFile) parent = location ? g_file_get_parent (location) : NULL;
  while (parent)
    {
      if (!g_file_equal (home, parent))
        panel_add_crumb (self, GTK_BOX (box), parent, NULL);
      GFile *next = g_file_get_parent (parent);
      g_object_unref (parent);
      parent = next;
    }
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_min_content_width (GTK_SCROLLED_WINDOW (scroll), 210);
  gtk_scrolled_window_set_propagate_natural_width (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), 320);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), box);
  gtk_popover_set_child (GTK_POPOVER (popover), scroll);
  gtk_menu_button_set_popover (menu, popover);
}

void
file_panel_update_shortcuts (FilePanel *self)
{
  g_autofree char *filter = commands_hint ("filter", "Filter by name or tag");
  g_autofree char *tab = commands_hint ("new-tab", "New folder tab");
  g_autofree char *terminal = commands_hint ("toggle-terminal", "Toggle terminal");
  gtk_widget_set_tooltip_text (self->filter_toggle, filter);
  gtk_widget_set_tooltip_text (self->new_tab_button, tab);
  gtk_widget_set_tooltip_text (self->terminal_toggle, terminal);
  command_menu_update_panel (GTK_POPOVER_BIN (self->popover_bin), self);
  panel_update_location (self);
}

static void
panel_update_location (FilePanel *self)
{
  GFile *location = file_panel_get_location (self);
  g_autoptr(GFile) parent = location ? g_file_get_parent (location) : NULL;
  gtk_widget_set_sensitive (self->up_button, parent != NULL);
  g_autofree char *path = location ? g_file_get_parse_name (location) : g_strdup ("");
  g_autofree char *name = location ? g_file_get_basename (location) : NULL;
  g_autofree char *title = name ? g_filename_display_name (name) : NULL;
  update_tab_title (self->tab);
  g_autofree char *hint = commands_hint ("location", "Edit location");
  g_autofree char *tooltip = g_strdup_printf ("%s%s\n%s", file_panel_is_results (self)
                                               ? "Results from " : "", path, hint);
  gtk_widget_set_tooltip_text (self->path_label_btn, tooltip);
  /* Preserve the final folder in local paths, and also the scheme in
     remote addresses. The tooltip and Ctrl+L retain the full location. */
  gboolean local = location && g_file_is_native (location);
  gtk_label_set_ellipsize (GTK_LABEL (self->path_label),
                           local && !file_panel_is_results (self) ? PANGO_ELLIPSIZE_START :
                                                                  PANGO_ELLIPSIZE_MIDDLE);
  const char *home = g_get_home_dir ();
  g_autofree char *short_path = NULL;
  if (local && g_str_has_prefix (path, home))
    {
      const char *relative = path + strlen (home);
      if (!*relative || *relative == '/')
        short_path = g_strconcat ("~", relative, NULL);
    }
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (self->crumbs)))
    gtk_box_remove (GTK_BOX (self->crumbs), child);
  /* A short trail keeps the current folder readable. The menu exposes
   * the complete parent chain, including ancestors above Home. */
  self->crumb_count = 0;
  if (local && !file_panel_is_results (self) && g_strcmp0 (path, home))
    {
      g_autoptr(GFile) home_dir = g_file_new_for_path (home);
      while (parent && self->crumb_count < 3)
        {
          gboolean at_home = g_file_equal (home_dir, parent);
          g_autofree char *base = g_file_get_basename (parent);
          g_autofree char *label = at_home ? g_strdup ("~") : g_filename_display_name (base);
          GtkWidget *segment = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
          panel_add_crumb (self, GTK_BOX (segment), parent, label);
          GtkWidget *button = gtk_widget_get_first_child (segment);
          gtk_label_set_max_width_chars (GTK_LABEL (gtk_button_get_child (GTK_BUTTON (button))), 9);
          gtk_box_append (GTK_BOX (segment), gtk_label_new ("›"));
          gtk_box_prepend (GTK_BOX (self->crumbs), segment);
          self->crumb_count++;
          if (at_home)
            break;
          GFile *next = g_file_get_parent (parent);
          g_object_unref (parent);
          parent = next;
        }
    }
  const char *display = short_path ? short_path : path;
  g_object_set_data_full (G_OBJECT (self->path_label), "full", file_panel_is_results (self)
                          ? g_strconcat ("Results · ", display, NULL) : g_strdup (display), g_free);
  g_object_set_data_full (G_OBJECT (self->path_label), "leaf", g_steal_pointer (&title), g_free);
  file_panel_update_layout (self);
  gtk_menu_button_set_popover (GTK_MENU_BUTTON (self->path_menu), NULL);
}

void
file_panel_navigate (FilePanel *self, GFile *location)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  g_return_if_fail (G_IS_FILE (location));

  panel_go_to (self, location, TRUE);
}

void
file_panel_reveal (FilePanel *self, GFile *file)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  g_return_if_fail (G_IS_FILE (file));

  g_autoptr(GFile) target = g_object_ref (file);
  g_autoptr(GFile) parent = g_file_get_parent (target);
  if (!parent)
    return;

  /* Another result in this folder may still be waiting for a reload. */
  g_clear_object (&self->tab->reveal);
  panel_leave_path_edit (self, FALSE);
  if (file_panel_is_results (self) ||
      (self->tab->locked && !panel_same_location (parent, file_panel_get_location (self))))
    {
      file_panel_new_tab (self, parent);
      self->tab->reveal = g_steal_pointer (&target);
      return;
    }
  file_panel_set_filter_text (self, NULL);
  file_panel_unselect_all (self);
  if (panel_same_location (parent, file_panel_get_location (self)))
    {
      if (panel_select_file (self, target))
        return;
      /* Search or an operation may have found a newly created file. */
      directory_model_reload (self->model);
    }
  else
    file_panel_navigate (self, parent);
  self->tab->reveal = g_steal_pointer (&target);
}

/* Steps through the history stacks; the stacks move here (not in
 * panel_go_to()), so the step itself is not recorded again. */
static void
panel_history_step (FilePanel *self, gboolean backward)
{
  GQueue *from = backward ? &self->tab->back : &self->tab->forward;
  GQueue *to = backward ? &self->tab->forward : &self->tab->back;

  if (g_queue_get_length (from) == 0)
    return;

  if (self->tab->locked)
    {
      file_panel_new_tab (self, backward ? g_queue_peek_tail (from) : g_queue_peek_head (from));
      return;
    }

  /* Back pops the most recent entry (tail); forward pops the branch
     head. The returning directory belongs at the other stack's cursor. */
  GFile *target = backward ? g_queue_pop_tail (from) : g_queue_pop_head (from);

  if (self->tab->location != NULL)
    {
      if (backward)
        g_queue_push_head (to, g_object_ref (self->tab->location));
      else
        g_queue_push_tail (to, g_object_ref (self->tab->location));
    }
  while (g_queue_get_length (to) > PANEL_HISTORY_CAP)
    g_object_unref (g_queue_pop_head (to));

  panel_go_to (self, target, FALSE);
  g_object_unref (target);
}

void
file_panel_history_back (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  panel_history_step (self, TRUE);
}

void
file_panel_history_forward (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  panel_history_step (self, FALSE);
}

gboolean
file_panel_can_go_back (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return g_queue_get_length (&self->tab->back) > 0;
}

gboolean
file_panel_can_go_forward (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return g_queue_get_length (&self->tab->forward) > 0;
}

guint
file_panel_history_back_depth (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);
  return g_queue_get_length (&self->tab->back);
}

guint
file_panel_history_forward_depth (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);
  return g_queue_get_length (&self->tab->forward);
}

GFile *
file_panel_get_location (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return directory_model_get_location (self->model);
}

void
file_panel_focus (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gtk_widget_grab_focus (self->view);
  directory_model_refresh (self->model);
}

/* Return the contiguous range of actual files and folders. */
static guint
panel_items (FilePanel *self, guint *start)
{
  guint n = directory_model_get_n_entries (self->model);
  DirEntry *first = directory_model_get_entry_at (self->model, 0);
  gboolean parent_first = first && dir_entry_is_parent (first);
  if (start)
    *start = parent_first ? 1 : 0;
  return n - parent_first;
}

void
file_panel_select_all (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  guint start;
  guint count = panel_items (self, &start);
  if (count)
    gtk_selection_model_select_range (file_panel_get_selection (self), start, count, TRUE);
  else
    file_panel_unselect_all (self);
}

void
file_panel_unselect_all (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  g_clear_object (&self->tab->reveal);
  g_clear_pointer (&self->tab->selected, g_hash_table_unref);
  gtk_selection_model_unselect_all (directory_model_get_selection (self->model));
}

void
file_panel_invert_selection (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  GtkSelectionModel *selection = file_panel_get_selection (self);
  guint start;
  guint count = panel_items (self, &start);
  g_autoptr(GtkBitset) current = gtk_selection_model_get_selection (selection);
  g_autoptr(GtkBitset) inverted = gtk_bitset_new_range (start, count);
  g_autoptr(GtkBitset) mask = gtk_bitset_new_range (0, directory_model_get_n_entries (self->model));
  gtk_bitset_subtract (inverted, current);
  gtk_selection_model_set_selection (selection, inverted, mask);
}

/* The focused row contains the bound cells. Their GtkListItem follows
 * GTK's recycling and the active sort order, unlike a saved row index. */
static GtkListItem *
row_item (GtkWidget *widget)
{
  GtkListItem *item = g_object_get_data (G_OBJECT (widget), "file-row");
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child && !item;
       child = gtk_widget_get_next_sibling (child))
    item = row_item (child);
  return item;
}

void
file_panel_toggle_focused (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  GtkRoot *root = gtk_widget_get_root (self->view);
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  if (!focus || !gtk_widget_is_ancestor (focus, self->view) || GTK_IS_LIST_VIEW (focus))
    return;
  GtkListItem *row = row_item (focus);
  DirEntry *entry = row ? gtk_list_item_get_item (row) : NULL;
  if (!entry || dir_entry_is_parent (entry))
    return;
  GtkSelectionModel *selection = file_panel_get_selection (self);
  guint position = gtk_list_item_get_position (row);
  if (gtk_selection_model_is_selected (selection, position))
    gtk_selection_model_unselect_item (selection, position);
  else
    gtk_selection_model_select_item (selection, position, FALSE);
}

GtkSelectionModel *
file_panel_get_selection (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return directory_model_get_selection (self->model);
}

guint
file_panel_count_selected (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);

  guint start;
  guint count = panel_items (self, &start);
  if (!count)
    return 0;
  g_autoptr(GtkBitset) selection =
    gtk_selection_model_get_selection (file_panel_get_selection (self));
  return gtk_bitset_get_size_in_range (selection, start, start + count - 1);
}

GList *
file_panel_get_selected_files (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);

  DirectoryModel *model = self->model;
  GtkBitset *bits =
    gtk_selection_model_get_selection (directory_model_get_selection (model));
  GList *files = NULL;

  if (bits == NULL || gtk_bitset_is_empty (bits))
    {
      if (bits != NULL)
        gtk_bitset_unref (bits);
      return NULL;
    }

  GtkBitsetIter iter;
  guint value;
  if (gtk_bitset_iter_init_first (&iter, bits, &value))
    {
      do
        {
          DirEntry *e = directory_model_get_entry_at (model, value);
          /* Skip the synthetic ".." row: it is not a real file. */
          if (e != NULL && dir_entry_is_parent (e))
            continue;
          GFile *file = directory_model_get_file_at (model, value);
          if (file != NULL)
            files = g_list_prepend (files, g_object_ref (file));
        }
      while (gtk_bitset_iter_next (&iter, &value));
    }

  gtk_bitset_unref (bits);
  return g_list_reverse (files);
}

static DirEntry *
first_selected_entry (FilePanel *self, gboolean skip_parent)
{
  GtkBitset *bits =
    gtk_selection_model_get_selection (directory_model_get_selection (self->model));

  if (bits == NULL || gtk_bitset_is_empty (bits))
    {
      if (bits != NULL)
        gtk_bitset_unref (bits);
      return NULL;
    }

  DirEntry *found = NULL;
  GtkBitsetIter iter;
  guint value;
  if (gtk_bitset_iter_init_first (&iter, bits, &value))
    {
      do
        {
          DirEntry *e = directory_model_get_entry_at (self->model, value);
          if (e == NULL)
            continue;
          if (skip_parent && dir_entry_is_parent (e))
            continue;
          found = e;
          break;
        }
      while (gtk_bitset_iter_next (&iter, &value));
    }

  gtk_bitset_unref (bits);
  return found;
}

DirEntry *
file_panel_get_first_selected_entry (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return first_selected_entry (self, TRUE);
}

void
file_panel_open_selected (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  /* "Open" keeps the Enter behaviour (a double-click now toggles the
     view instead), so unlike view/edit it also accepts the ".." row
     (which navigates up). */
  DirEntry *entry = first_selected_entry (self, FALSE);
  if (entry == NULL)
    {
      file_panel_show_message (self, "Nothing selected");
      return;
    }

  activate_entry (self, entry);
}

void
file_panel_simulate_double_click (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  /* Test hook (COMMANDER_TEST_KEY "dblclick"): a real multi-press
     gesture cannot be synthesised headlessly, so this runs the
     double-click branch of the listing's activate handler — the exact
     code a genuine double-click reaches (press flag + on_view_activate
     path) — on the first selected entry. */
  DirEntry *entry = first_selected_entry (self, FALSE);
  if (entry == NULL)
    return;

  activate_entry_gesture (self, entry, TRUE);
}

GtkWidget *
file_panel_get_terminal_area (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return self->terminal_area;
}

void
file_panel_present_terminal (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  spawn_panel_shell (self);
  gtk_widget_set_visible (self->terminal_area, TRUE);
  gtk_widget_grab_focus (self->terminal);
}

void
file_panel_withdraw_terminal (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  if (self->term_search_active)
    file_panel_terminal_search_close (self);
  gtk_widget_set_visible (self->terminal_area, FALSE);
}

void
file_panel_kill_terminal (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  on_terminal_close_clicked (NULL, self);
}

gboolean
file_panel_has_terminal (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return self->terminal_spawned;
}

gboolean
file_panel_terminal_visible (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return self->terminal_spawned &&
         gtk_widget_get_visible (self->terminal_area);
}

GtkWidget *
file_panel_get_terminal (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), NULL);
  return self->terminal;
}

void
file_panel_set_terminal_identity (FilePanel *self, const char *label,
                                  const char *css_class)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gtk_label_set_text (GTK_LABEL (self->term_badge), label);
  if (self->term_badge_class != NULL)
    gtk_widget_remove_css_class (self->term_badge, self->term_badge_class);
  g_free (self->term_badge_class);
  self->term_badge_class = g_strdup (css_class);
  if (css_class != NULL)
    gtk_widget_add_css_class (self->term_badge, css_class);
}

/* Compact mode (bottom area maximized): only the directory line
   (path bar) stays visible. */
void
file_panel_set_compact (FilePanel *self, gboolean compact)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  self->compact = compact;

  gtk_widget_set_visible (self->listing, !compact);
  gtk_widget_set_visible (self->footer, !compact);

  file_panel_update_layout (self);
}

void
file_panel_set_active (FilePanel *self, gboolean active)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  gboolean no_target = !active && file_panel_is_results (self);
  gtk_label_set_text (GTK_LABEL (self->role_label),
                      active ? "Source" : no_target ? "No target" : "Destination");
  gtk_widget_set_tooltip_text (self->role_label, no_target ?
                               "Select a folder tab to receive files" : NULL);
  if (active)
    gtk_widget_add_css_class (GTK_WIDGET (self), "active-panel");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (self), "active-panel");
}

/* Called by the window's layout tick. The two sides of the divider can
 * have very different widths, independent of the window orientation. */
void
file_panel_update_layout (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  int width = gtk_widget_get_width (GTK_WIDGET (self));
  /* A paned child may be allocated more than its visible area. Base
   * the header on the space up to the divider to avoid clipped buttons. */
  GtkWidget *parent = gtk_widget_get_parent (GTK_WIDGET (self));
  if (GTK_IS_PANED (parent) && gtk_paned_get_start_child (GTK_PANED (parent)) &&
      gtk_paned_get_end_child (GTK_PANED (parent)) &&
      gtk_orientable_get_orientation (GTK_ORIENTABLE (parent)) == GTK_ORIENTATION_HORIZONTAL &&
      gtk_widget_get_visible (gtk_paned_get_start_child (GTK_PANED (parent))) &&
      gtk_widget_get_visible (gtk_paned_get_end_child (GTK_PANED (parent))))
    {
      int pos = gtk_paned_get_position (GTK_PANED (parent));
      int available = gtk_paned_get_start_child (GTK_PANED (parent)) == GTK_WIDGET (self)
                      ? pos : gtk_widget_get_width (parent) - pos;
      width = MIN (width, available);
    }
  gboolean browsing = !self->path_editing;
  gboolean results = file_panel_is_results (self);
  gboolean history = browsing && !results && !self->compact && width >= 480;
  int shown = browsing && !self->compact ? MIN (self->crumb_count,
                  width >= 800 ? 3 : width >= 620 ? 2 : width >= 475 ? 1 : 0) : 0;
  gtk_widget_set_visible (self->crumbs, shown > 0);
  int remaining = self->crumb_count;
  for (GtkWidget *segment = gtk_widget_get_first_child (self->crumbs); segment;
       segment = gtk_widget_get_next_sibling (segment))
    gtk_widget_set_visible (segment, remaining-- <= shown);
  gtk_label_set_text (GTK_LABEL (self->path_label),
                      g_object_get_data (G_OBJECT (self->path_label), shown ? "leaf" : "full"));
  if (self->empty)
    {
      int height = gtk_widget_get_height (self->listing);
      GFile *dir = file_panel_get_location (self);
      gtk_widget_set_visible (self->empty_actions, !results && width >= 315 && height >= 200 &&
                              !self->filter_active && dir && !g_file_has_uri_scheme (dir, "trash"));
      gtk_widget_set_visible (self->clear_filter, height >= 200 && self->filter_active);
      gtk_widget_set_visible (self->empty_text, height >= 155);
    }
  gboolean multiple = results || file_panel_tab_count (self) > 1 || self->tab->locked ||
                      self->tab->pinned || self->tab->alias;
  gtk_notebook_set_show_tabs (self->tabs, multiple);
  gtk_widget_set_visible (GTK_WIDGET (self->tabs), !self->compact &&
                          (multiple || gtk_widget_get_visible (self->tab->filter_entry)));
  gtk_widget_set_visible (self->new_tab_button, browsing && !self->compact && width >= 390);
  gtk_widget_set_visible (self->hist_back, history);
  gtk_widget_set_visible (self->hist_forward, history);
  gtk_widget_set_visible (self->up_button, browsing && !results && width >= 380);
  gtk_widget_set_visible (self->reveal_button, browsing && results && width >= 280);
  gtk_widget_set_visible (self->terminal_toggle, browsing && width >= 345);
  gtk_widget_set_visible (self->filter_toggle, browsing && !self->compact && width >= 260);
  gtk_widget_set_visible (self->path_menu, browsing);
  gtk_column_view_column_set_visible (self->sort_columns[DIR_SORT_SIZE], self->visible_columns[DIR_SORT_SIZE] && width >= 285);
  gtk_column_view_column_set_visible (self->sort_columns[DIR_SORT_MTIME], self->visible_columns[DIR_SORT_MTIME] && width >= 500);
  gtk_column_view_column_set_visible (self->sort_columns[DIR_SORT_MODE], self->visible_columns[DIR_SORT_MODE] && width >= 665);
}

void
file_panel_terminal_search_open (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  self->term_search_active = TRUE;
  gtk_widget_set_visible (self->term_search_bar, TRUE);
  gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (self->term_search_bar),
                                  TRUE);
  gtk_widget_grab_focus (self->term_search_entry);
  gtk_editable_select_region (GTK_EDITABLE (self->term_search_entry), 0, -1);
  const char *query = g_getenv ("COMMANDER_TEST_TERM_QUERY");
  if (query && g_getenv ("COMMANDER_TEST_KEY"))
    {
      gtk_editable_set_text (GTK_EDITABLE (self->term_search_entry), query);
      g_print ("TEST-TERM-SEARCH: query=%d\n",
               vte_terminal_search_get_regex (VTE_TERMINAL (self->terminal)) != NULL);
    }
}

void
file_panel_terminal_search_close (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  self->term_search_active = FALSE;
  gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (self->term_search_bar),
                                  FALSE);
  gtk_widget_set_visible (self->term_search_bar, FALSE);
  vte_terminal_search_set_regex (VTE_TERMINAL (self->terminal), NULL, 0);
  gtk_widget_grab_focus (self->terminal);
}

gboolean
file_panel_terminal_search_active (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return self->term_search_active;
}

void
file_panel_show_message (FilePanel *self, const char *message)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gboolean visible = message && *message;
  gtk_label_set_text (GTK_LABEL (self->status_label), visible ? message : "");
  gtk_widget_set_visible (self->status_label, visible);
  gtk_widget_set_visible (self->free_label, !visible &&
                          *gtk_label_get_text (GTK_LABEL (self->free_label)));
}

void
file_panel_focus_filter (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  if (self->compact)
    return;
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->filter_toggle), TRUE);
  gtk_widget_grab_focus (self->tab->filter_entry);
  gtk_editable_select_region (GTK_EDITABLE (self->tab->filter_entry), 0, -1);
}

void
file_panel_set_filter_text (FilePanel *self, const char *text)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->filter_toggle), text && *text);
  gtk_editable_set_text (GTK_EDITABLE (self->tab->filter_entry),
                         text != NULL ? text : "");
}

guint
file_panel_filter_count (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);

  return panel_items (self, NULL);
}

gboolean
file_panel_filter_active (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return directory_model_filter_active (self->model);
}

/* ------------------------------------------------------------------ */
/* Sort API (U2) / type-ahead test hook (U3) / debug state             */
/* ------------------------------------------------------------------ */

void
file_panel_set_sort (FilePanel *self, DirectorySortField field,
                     gboolean ascending)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  g_return_if_fail (field >= DIR_SORT_NAME && field <= DIR_SORT_MODE);
  g_return_if_fail (self->sort_columns[field] != NULL);

  /* Drives the listing exactly like a header click: the view mutates
     its sorter, fires "changed", and the re-sort flows through the
     existing sort model — state and arrows follow automatically. */
  gtk_column_view_sort_by_column (GTK_COLUMN_VIEW (self->details),
                                  self->sort_columns[field],
                                  ascending ? GTK_SORT_ASCENDING
                                            : GTK_SORT_DESCENDING);
}

DirectorySortField
file_panel_get_sort_field (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), DIR_SORT_NAME);
  return self->sort_field;
}

gboolean
file_panel_sort_ascending (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), TRUE);
  return self->sort_ascending;
}

void
file_panel_simulate_type (FilePanel *self, guint keyval)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  /* Same code path as a real keypress, minus the focus/modifier gate
     the controller applies (headless runs never focus the listing). */
  if (panel_type_ahead_char (keyval))
    panel_type_ahead_run (self, keyval);
}

gboolean
file_panel_path_editing (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return self->path_editing;
}

void
file_panel_test_edit_path (FilePanel *self, const char *text,
                           gboolean confirm)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  file_panel_edit_path (self);
  gtk_editable_set_text (GTK_EDITABLE (self->path_entry), text ? text : "");
  if (confirm)
    g_signal_emit_by_name (self->path_entry, "activate");
  else
    panel_leave_path_edit (self, TRUE);
}

const char *
file_panel_debug_state (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), "");

  /* Per-panel buffer so two panels can be dumped in a row without
     clobbering each other; freed on the next call / at dispose. */
  g_free (self->debug_state);
  self->debug_state = g_strdup_printf (
    "hist=%u/%u sort=%s/%s",
    g_queue_get_length (&self->tab->back),
    g_queue_get_length (&self->tab->forward),
    sort_field_names[self->sort_field],
    self->sort_ascending ? "asc" : "desc");
  return self->debug_state;
}
