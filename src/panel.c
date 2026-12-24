#include "panel.h"
#include "operations.h"
#include "window.h"

#include <vte/vte.h>

#include <string.h>
#include <signal.h>
#include <sys/stat.h>

struct _FilePanel
{
  GtkBox parent_instance;

  DirectoryModel *model;
  GtkWidget *view;
  gboolean dblclick_pending;    /* the next activate is a double-click */
  GtkWidget *popover_bin;
  GtkWidget *path_label;         /* address label (the normal display) */
  GtkWidget *path_label_btn;     /* flat button wrapping path_label */
  GtkWidget *path_edit_btn;      /* pencil toggle: crumbs <-> entries */
  gboolean path_editing;         /* TRUE while segment entries are shown */
  GPtrArray *path_entries;       /* borrowed: segment entries while editing */
  char *path_edit_prefix;        /* hidden prefix for the commit rebuild */
  gboolean path_edit_absolute;   /* the edited path was absolute */
  gboolean compact;              /* file_panel_set_compact() state */
  GtkWidget *hist_back;          /* U1 ‹ button, path bar start */
  GtkWidget *hist_forward;       /* U1 › button, path bar start */
  GtkWidget *crumb_box;          /* U4 clickable path-segment buttons */
  GQueue *hist_back_stack;       /* U1 visited dirs, oldest first */
  GQueue *hist_fwd_stack;        /* U1 dirs ahead of the cursor */
  GFile *nav_current;            /* U1 anchor of the two stacks */
  GtkWidget *filter_entry;
  gboolean filter_active;      /* TRUE while the quick filter hides rows */
  GtkWidget *selection_label;
  GtkWidget *status_label;
  GtkWidget *terminal;
  GtkWidget *terminal_area;     /* header + VTE + find bar (docked) */
  GtkWidget *terminal_toggle;
  GtkWidget *term_badge;
  char *term_badge_class;
  GtkWidget *term_path_label;
  GtkWidget *term_search_bar;
  GtkWidget *term_search_entry;
  gboolean term_search_active;
  gboolean term_typing;         /* unfinished command line in the VTE */
  GPid term_pid;
  GtkWidget *scroller;
  GtkWidget *listing;          /* popover bin wrapping the listing */
  GtkWidget *footer;
  gboolean terminal_spawned;
  gboolean scroll_top_pending;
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
  FILE_PANEL_N_SIGNALS
};

static guint file_panel_signals[FILE_PANEL_N_SIGNALS];

static GParamSpec *file_panel_params[FILE_PANEL_N_PROPS];

/* ------------------------------------------------------------------ */
/* Row factories                                                       */
/* ------------------------------------------------------------------ */

static void
name_factory_setup (GtkSignalListItemFactory *factory,
                    GtkListItem *item,
                    gpointer user_data)
{
  (void) factory;
  (void) user_data;
  gtk_list_item_set_activatable (item, TRUE);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *icon = gtk_image_new ();
  GtkWidget *label = gtk_label_new (NULL);

  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (label, TRUE);

  gtk_box_append (GTK_BOX (box), icon);
  gtk_box_append (GTK_BOX (box), label);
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
  GtkWidget *label = gtk_widget_get_next_sibling (icon);
  GFileInfo *info = dir_entry_get_info (entry);

  if (dir_entry_is_parent (entry))
    {
      gtk_image_set_from_icon_name (GTK_IMAGE (icon), "go-up-symbolic");
    }
  else
    {
      GIcon *gicon = g_content_type_get_icon (g_file_info_get_content_type (info));
      if (gicon != NULL)
        gtk_image_set_from_gicon (GTK_IMAGE (icon), gicon);
      else
        gtk_image_set_from_icon_name (GTK_IMAGE (icon), "text-x-generic-symbolic");
    }

  const char *name = g_file_info_get_display_name (info);
  if (name == NULL)
    name = g_file_info_get_name (info);
  gtk_label_set_text (GTK_LABEL (label), name);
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

  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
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

  GDateTime *mtime = g_file_info_get_modification_date_time (info);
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
  buf[0] = (mode & (S_IRUSR << shift)) ? 'r' : '-';
  buf[1] = (mode & (S_IWUSR << shift)) ? 'w' : '-';
  buf[2] = (mode & (S_IXUSR << shift)) ? 'x' : '-';
}

static void
mode_factory_setup (GtkSignalListItemFactory *factory,
                    GtkListItem *item,
                    gpointer user_data)
{
  (void) factory;
  (void) user_data;
  GtkWidget *label = gtk_label_new (NULL);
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
  gtk_label_set_text (GTK_LABEL (label), buf);
}

/* ------------------------------------------------------------------ */
/* Panel actions                                                       */
/* ------------------------------------------------------------------ */

/* Local copy of the human-size helper (operations.c keeps its own
 * static one): "900 B", "1.5 KiB", "3.0 MiB", ... */
static char *
panel_human_bytes (gint64 n)
{
  const char *units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
  double v = (double) n;
  int u = 0;
  while (v >= 1024.0 && u < 4)
    {
      v /= 1024.0;
      u++;
    }
  return g_strdup_printf (u == 0 ? "%.0f %s" : "%.1f %s", v, units[u]);
}

static void
file_panel_update_footer (FilePanel *self)
{
  guint n_selected = file_panel_count_selected (self);
  guint n_total = directory_model_get_n_entries (self->model);
  const char *error = directory_model_get_error_message (self->model);

  /* The synthetic ".." row is not a real item; do not count it. */
  {
    DirEntry *first = directory_model_get_entry_at (self->model, 0);
    if (first != NULL && dir_entry_is_parent (first) && n_total > 0)
      n_total--;
  }

  /* Size payload: the selection when there is one, the whole visible
     listing otherwise. Directories contribute 0 — their size is just
     inode metadata. Uses the info cached in each DirEntry, no I/O. */
  gint64 size_total = 0;
  if (n_selected > 0)
    {
      GtkBitset *bits = gtk_selection_model_get_selection (
        directory_model_get_selection (self->model));
      if (bits != NULL)
        {
          GtkBitsetIter iter;
          guint value;
          if (gtk_bitset_iter_init_first (&iter, bits, &value))
            do
              {
                DirEntry *e = directory_model_get_entry_at (self->model, value);
                if (e == NULL || dir_entry_is_parent (e))
                  continue;
                GFileInfo *info = dir_entry_get_info (e);
                if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
                  size_total += g_file_info_get_size (info);
              }
            while (gtk_bitset_iter_next (&iter, &value));
          /* get_selection() hands out a fresh reference (NOTE: this
             build refcounts GtkBitset itself — gtk_bitset_unref(),
             not g_object_unref()). */
          gtk_bitset_unref (bits);
        }
    }
  else
    {
      for (guint i = 0; i < directory_model_get_n_entries (self->model); i++)
        {
          DirEntry *e = directory_model_get_entry_at (self->model, i);
          if (e == NULL || dir_entry_is_parent (e))
            continue;
          GFileInfo *info = dir_entry_get_info (e);
          if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
            size_total += g_file_info_get_size (info);
        }
    }

  g_autofree char *size_s = panel_human_bytes (size_total);
  g_autofree char *text;
  if (n_selected > 0)
    text = g_strdup_printf ("%u files, %u selected (%s)",
                            n_total, n_selected, size_s);
  else
    text = g_strdup_printf ("%u files (%s)", n_total, size_s);
  gtk_label_set_text (GTK_LABEL (self->selection_label), text);

  gtk_label_set_text (GTK_LABEL (self->status_label),
                      error != NULL ? error : "");
}

static gboolean
file_panel_scroll_top (gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  GtkAdjustment *adj =
      gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scroller));
  if (adj != NULL)
    gtk_adjustment_set_value (adj, gtk_adjustment_get_lower (adj));
  return G_SOURCE_REMOVE;
}

/* Defined in the history/breadcrumbs section further down. */
static void panel_rebuild_breadcrumbs (FilePanel *self);
static void on_hist_back_clicked (GtkButton *button, FilePanel *self);
static void on_hist_forward_clicked (GtkButton *button, FilePanel *self);
static void panel_history_clear (GQueue *queue);

static void
on_model_loaded (DirectoryModel *model, FilePanel *self)
{
  GFile *location = directory_model_get_location (model);
  if (location != NULL)
    {
      g_autofree char *path = g_file_get_path (location);
      if (path != NULL)
        {
          gtk_label_set_text (GTK_LABEL (self->path_label), path);
          gtk_widget_set_tooltip_text (self->path_label_btn, path);
        }
    }

  /* Breadcrumbs follow the same timing as the path label above. */
  panel_rebuild_breadcrumbs (self);

  file_panel_update_footer (self);

  /* After (re)navigating, snap the listing back to the top: the
     ColumnView can otherwise end up scrolled when the model is
     (re)populated, hiding the ".." row above the viewport. */
  if (self->scroll_top_pending)
    {
      self->scroll_top_pending = FALSE;
      g_timeout_add (150, file_panel_scroll_top, self);
    }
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

/* Column titles; the active field gets a ▴/▾ arrow suffix (this GTK
 * build has no gtk_column_view_column_set_sort_indicator(), so the
 * arrow lives in the title text). */
static const char *sort_field_titles[DIR_SORT_MODE + 1] = {
  "Name", "Size", "Modified", "Attributes"
};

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

static void
panel_update_sort_titles (FilePanel *self)
{
  for (int i = 0; i <= DIR_SORT_MODE; i++)
    {
      if (self->sort_columns[i] == NULL)
        continue;

      g_autofree char *title =
        i == (int) self->sort_field
          ? g_strdup_printf ("%s %s", sort_field_titles[i],
                             self->sort_ascending ? "▴" : "▾")
          : g_strdup (sort_field_titles[i]);
      gtk_column_view_column_set_title (self->sort_columns[i], title);
    }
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
    gtk_column_view_get_sorter (GTK_COLUMN_VIEW (self->view));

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

  panel_update_sort_titles (self);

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
  /* Item positions change when the order changes; drop the selection
     so operations cannot hit the wrong files. */
  file_panel_unselect_all (self);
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

  guint32 mode =
    g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE);

  if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0)
    {
      operations_run_file (self, file);
      return;
    }

  const char *content_type = g_file_info_get_content_type (info);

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

  if (double_click && !dir_entry_is_parent (entry) &&
      g_file_info_get_file_type (dir_entry_get_info (entry)) !=
        G_FILE_TYPE_DIRECTORY)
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
  (void) keyval;
  (void) keycode;
  (void) state;
  FilePanel *self = (FilePanel *) user_data;

  self->dblclick_pending = FALSE;
  return FALSE;   /* never consume: the key belongs to its widget */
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
/* Address bar edit mode (breadcrumb segments <-> inline entries)      */
/*                                                                     */
/* The path label + pencil button are the entry point; in edit mode    */
/* the breadcrumb strip's segment buttons are swapped IN PLACE for     */
/* small GtkEntries (the "/" separators and a collapsed "…" stay       */
/* put), each pre-filled with its segment — Nautilus-style. Enter in   */
/* any segment commits: the full path is rebuilt from the segments and */
/* navigated through the regular path; Escape — or focus leaving the   */
/* whole strip — reverts to the buttons. The root "/" crumb stays a    */
/* button (it cannot be edited); a collapsed strip keeps editing only  */
/* its visible window, with the hidden prefix remembered for commit.   */
/* ------------------------------------------------------------------ */

/* Everything before the last "/" of @path ("" when there is none). */
static char *
panel_parent_path (const char *path)
{
  const char *slash = strrchr (path, '/');
  if (slash == NULL)
    return g_strdup ("");
  if (slash == path)
    return g_strdup ("/");
  return g_strndup (path, slash - path);
}

/* Rebuilds the full path from the segment entries' current text. The
 * reconstruction context (@path_edit_prefix/@path_edit_absolute) was
 * captured when edit mode opened — the prefix carries the hidden part
 * of a collapsed strip. An empty segment is invalid: NULL comes back
 * (with @bad_entry set to the offender) and callers must NOT navigate. */
static char *
panel_build_edited_path (FilePanel *self, GtkWidget **bad_entry)
{
  g_autoptr(GString) s = g_string_new ("");

  if (self->path_edit_prefix != NULL && self->path_edit_prefix[0] != '\0' &&
      g_strcmp0 (self->path_edit_prefix, "/") != 0)
    g_string_append (s, self->path_edit_prefix);

  for (guint i = 0; i < self->path_entries->len; i++)
    {
      GtkWidget *entry = g_ptr_array_index (self->path_entries, i);
      const char *text = gtk_editable_get_text (GTK_EDITABLE (entry));

      if (text == NULL || *text == '\0')
        {
          if (bad_entry != NULL)
            *bad_entry = entry;
          return NULL;
        }
      g_string_append_c (s, '/');
      g_string_append (s, text);
    }

  if (s->len == 0)
    {
      /* No segments at all: only a plain absolute root can commit. */
      if (!self->path_edit_absolute)
        return NULL;
      g_string_append (s, "/");
    }
  else if (self->path_edit_absolute && s->str[0] != '/')
    g_string_prepend (s, "/");

  return g_string_free (g_steal_pointer (&s), FALSE);
}

/* Back to the buttons, discarding whatever was typed. The plain
 * rebuild replaces the strip (the entries die with it; @path_entries
 * only borrows the widgets). Focus returns to the listing. */
static void
panel_leave_path_edit (FilePanel *self)
{
  if (!self->path_editing)
    return;
  self->path_editing = FALSE;

  panel_rebuild_breadcrumbs (self);
  if (self->path_entries != NULL)
    {
      g_ptr_array_free (self->path_entries, TRUE);
      self->path_entries = NULL;
    }
  g_free (self->path_edit_prefix);
  self->path_edit_prefix = NULL;

  gtk_widget_set_visible (self->path_label_btn, TRUE);
  gtk_widget_set_visible (self->path_edit_btn, TRUE);
  gtk_widget_set_visible (self->crumb_box, !self->compact);
  gtk_widget_grab_focus (self->view);
}

/* Rebuild + navigate, or — empty segment — stay in edit mode and
 * point at the offender. Never navigates to a bogus path. */
static void
panel_commit_path_edit (FilePanel *self)
{
  GtkWidget *bad = NULL;
  g_autofree char *path = panel_build_edited_path (self, &bad);

  if (path == NULL)
    {
      file_panel_show_message (self, "Empty path segment");
      if (bad != NULL)
        gtk_widget_grab_focus (bad);
      return;
    }

  g_autoptr(GFile) file = g_file_new_for_commandline_arg (path);
  file_panel_navigate (self, file);   /* history pushes as usual */
  panel_leave_path_edit (self);
}

/* Enter commits the whole strip (any segment), Escape reverts it. */
static gboolean
on_path_segment_key (GtkEventControllerKey *controller, guint keyval,
                     guint keycode, GdkModifierType state, gpointer user_data)
{
  (void) controller;
  (void) keycode;
  (void) state;
  FilePanel *self = (FilePanel *) user_data;

  if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
    {
      panel_commit_path_edit (self);
      return TRUE;
    }
  if (keyval == GDK_KEY_Escape)
    {
      panel_leave_path_edit (self);
      return TRUE;
    }

  return FALSE;
}

/* Is the current focus somewhere inside the breadcrumb strip? */
static gboolean
path_strip_holds_focus (FilePanel *self)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  GtkWidget *focus =
      root != NULL && GTK_IS_WINDOW (root)
        ? gtk_window_get_focus (GTK_WINDOW (root)) : NULL;

  for (; focus != NULL; focus = gtk_widget_get_parent (focus))
    if (focus == self->crumb_box)
      return TRUE;
  return FALSE;
}

/* Focus left one segment entry: revert only when it left the WHOLE
 * strip — moving between segments must keep editing alive. A stale
 * report of the leaving entry itself (GTK not yet updated) counts as
 * "still editing"; the flag check makes the leave GTK emits while
 * leaving edit mode a no-op. */
static void
on_path_segment_focus_leave (GtkEventControllerFocus *controller,
                             gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  GtkWidget *leaving =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (controller));

  if (!self->path_editing)
    return;

  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  GtkWidget *focus =
      root != NULL && GTK_IS_WINDOW (root)
        ? gtk_window_get_focus (GTK_WINDOW (root)) : NULL;

  if (focus == leaving)
    return;
  if (focus != NULL && path_strip_holds_focus (self))
    return;

  panel_leave_path_edit (self);
}

static void
panel_enter_path_edit (FilePanel *self)
{
  if (self->path_editing)
    return;

  GFile *location = directory_model_get_location (self->model);
  g_autofree char *path =
      location != NULL ? g_file_get_path (location) : NULL;
  if (path == NULL)
    return;   /* non-file locations have no segments to edit */

  self->path_editing = TRUE;
  self->path_edit_absolute = g_str_has_prefix (path, "/");
  self->path_edit_prefix = NULL;
  self->path_entries = g_ptr_array_new ();

  /* Reconstruction context: in a collapsed strip the hidden prefix is
     the parent of the first visible (non-root) segment crumb — its
     crumb-path already spans everything before it. */
  for (GtkWidget *child = gtk_widget_get_first_child (self->crumb_box);
       child != NULL; child = gtk_widget_get_next_sibling (child))
    {
      const char *target =
          GTK_IS_BUTTON (child)
            ? g_object_get_data (G_OBJECT (child), "crumb-path") : NULL;
      if (target != NULL && g_strcmp0 (target, "/") != 0)
        {
          self->path_edit_prefix = panel_parent_path (target);
          break;
        }
    }

  /* The swap: every non-root segment button becomes an inline entry
     at the same position; separators, "…" and the root stay put. */
  for (GtkWidget *child = gtk_widget_get_first_child (self->crumb_box);
       child != NULL; )
    {
      GtkWidget *next = gtk_widget_get_next_sibling (child);
      const char *target =
          GTK_IS_BUTTON (child)
            ? g_object_get_data (G_OBJECT (child), "crumb-path") : NULL;

      if (target != NULL && g_strcmp0 (target, "/") != 0)
        {
          g_autofree char *text =
            g_strdup (gtk_button_get_label (GTK_BUTTON (child)));
          GtkWidget *entry = gtk_entry_new ();
          gint chars = g_utf8_strlen (text, -1);

          gtk_editable_set_text (GTK_EDITABLE (entry), text);
          gtk_widget_set_tooltip_text (entry, target);
          if (chars > 24)
            chars = 24;   /* long segments must not squeeze the bar */
          gtk_widget_set_size_request (entry, 24 + 9 * chars, -1);
          gtk_widget_set_valign (entry, GTK_ALIGN_CENTER);

          gtk_box_insert_child_after (GTK_BOX (self->crumb_box), entry,
                                      child);
          gtk_box_remove (GTK_BOX (self->crumb_box), child);   /* unrefs */

          GtkEventController *keys = gtk_event_controller_key_new ();
          g_signal_connect (keys, "key-pressed",
                            G_CALLBACK (on_path_segment_key), self);
          gtk_widget_add_controller (entry, keys);

          GtkEventController *focus_c = gtk_event_controller_focus_new ();
          g_signal_connect (focus_c, "leave",
                            G_CALLBACK (on_path_segment_focus_leave), self);
          gtk_widget_add_controller (entry, focus_c);

          g_ptr_array_add (self->path_entries, entry);
        }
      child = next;
    }

  /* Nothing editable (the bare root crumb): bail straight out. */
  if (self->path_entries->len == 0)
    {
      panel_leave_path_edit (self);
      return;
    }

  /* One slot, two displays: the label + pencil step aside for the
     strip (compact mode reveals the strip only while editing). */
  gtk_widget_set_visible (self->path_label_btn, FALSE);
  gtk_widget_set_visible (self->path_edit_btn, FALSE);
  gtk_widget_set_visible (self->crumb_box, TRUE);

  GtkWidget *first = g_ptr_array_index (self->path_entries, 0);
  gtk_editable_select_region (GTK_EDITABLE (first), 0, -1);
  gtk_widget_grab_focus (first);
}

static void
on_path_edit_clicked (GtkButton *button, FilePanel *self)
{
  (void) button;
  panel_enter_path_edit (self);
}

/* Clicking the address label itself is the same gesture as the
 * pencil. */
static void
on_path_label_clicked (GtkButton *button, FilePanel *self)
{
  (void) button;
  panel_enter_path_edit (self);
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

/* Printable keys only: C0 controls sit below 0x20 and GDK parks the
 * function/navigation keys in the 0xF000 block. Shift is NOT checked
 * here — the keyval already carries the shifted character, and
 * rejecting it would kill upper-case matching. */
static gboolean
panel_type_ahead_char (guint keyval)
{
  if (keyval < 0x20 || keyval > 0x10FFFF || keyval >= 0xF000)
    return FALSE;
  return g_unichar_isprint ((gunichar) keyval);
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

  /* 5 is the UTF-8 max for one character; g_unichar_to_utf8()
     NUL-terminates. */
  char utf8[6];
  g_unichar_to_utf8 ((gunichar) keyval, utf8);
  gsize add = strlen (utf8);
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

          g_autofree char *hay = g_utf8_casefold (
            g_file_info_get_name (dir_entry_get_info (entry)), -1);

          gboolean hit = pass == 0
            ? g_str_has_prefix (hay, needle)
            : strstr (hay, needle) != NULL;

          if (!hit)
            continue;

          GtkSelectionModel *selection =
            directory_model_get_selection (model);
          /* unselect_rest=TRUE: the jump replaces the selection. */
          gtk_selection_model_select_item (selection, i, TRUE);
          /* NOTE: in this GTK build GtkColumnView is NOT a GtkListView
             subclass, so the list-view scroll entry point refuses the
             cast — use the column-view one. */
          gtk_column_view_scroll_to (GTK_COLUMN_VIEW (self->view), i,
                                     NULL, GTK_LIST_SCROLL_NONE, NULL);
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

  /* The address is being edited: every key belongs to the entry from
     here on (its own Escape/cancel handler reverts; Ctrl+O and the
     type-ahead must not steal text keys). */
  if (self->path_editing)
    return FALSE;

  switch (keyval)
    {
    case GDK_KEY_Insert:
      file_panel_toggle_focused (self);
      return TRUE;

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
  if (gtk_widget_has_focus (self->view) &&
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
  FilePanel *panel;
  char *cwd;
  char **argv;
} TerminalSpawnData;

static void
on_shell_spawned (VteTerminal *terminal, GPid pid, GError *error,
                  gpointer user_data)
{
  (void) terminal;
  (void) pid;

  TerminalSpawnData *data = (TerminalSpawnData *) user_data;

  if (error != NULL)
    {
      g_warning ("Commander: cannot start terminal: %s", error->message);
      /* No shell is running; allow another spawn attempt next time. */
      ((FilePanel *) data->panel)->terminal_spawned = FALSE;
    }
  else
    /* Kept for the X button: terminating this pid ends the shell and
       fires child-exited, which closes the pane normally. */
    ((FilePanel *) data->panel)->term_pid = pid;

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

/* Tracks whether a command line is being typed: while true, directory
   navigation does NOT inject a "cd" into the terminal, so an in
   progress command is never corrupted. Return clears the flag. */
static gboolean
on_terminal_key_pressed (GtkEventControllerKey *controller, guint keyval,
                         guint keycode, GdkModifierType state,
                         gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  (void) controller;
  (void) keycode;
  (void) state;

  if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)
    self->term_typing = FALSE;
  else if (keyval >= 0x20 && keyval != GDK_KEY_Delete)
    self->term_typing = TRUE;

  return FALSE;
}

/* Keeps the pane header's path label in sync and, when a shell is
   running and idle at the prompt, moves it to the panel's directory. */
static void
panel_sync_terminal_cwd (FilePanel *self)
{
  GFile *location = directory_model_get_location (self->model);
  if (location == NULL || self->term_path_label == NULL)
    return;

  g_autofree char *path = g_file_get_path (location);
  gtk_label_set_text (GTK_LABEL (self->term_path_label),
                      path != NULL ? path : "");

  if (!self->terminal_spawned || self->term_typing || path == NULL)
    return;

  /* While a quick filter is active the panel must not auto-navigate:
     the filtered listing is transient, so chasing it with "cd"
     commands in the shell would be spurious. */
  if (self->filter_active)
    return;

  /* g_shell_quote() escapes safely for POSIX shells. */
  g_autofree char *escaped = g_shell_quote (path);
  g_autofree char *cmd =
    g_strdup_printf ("cd -- %s\n", escaped ? escaped : "''");
  vte_terminal_feed_child (VTE_TERMINAL (self->terminal), cmd, -1);
}

/* Starts the panel's shell the first time the terminal is revealed, in
   the panel's current directory. */
static void
spawn_panel_shell (FilePanel *self)
{
  if (self->terminal_spawned)
    return;
  self->terminal_spawned = TRUE;

  TerminalSpawnData *data = g_new0 (TerminalSpawnData, 1);
  data->panel = self;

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
                            NULL,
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
      kill (self->term_pid, SIGTERM);
      self->term_pid = 0;
    }
  else if (self->terminal_spawned)
    {
      self->terminal_spawned = FALSE;
      g_signal_emit (self, file_panel_signals[TERMINAL_CLOSED], 0);
    }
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
  VteRegex *regex =
    vte_regex_new_for_match (text, -1, G_REGEX_CASELESS, &error);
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
on_filter_changed (GtkEditable *entry, FilePanel *self)
{
  const char *text = gtk_editable_get_text (entry);
  self->filter_active = text != NULL && *text != '\0';

  directory_model_set_filter (self->model, self->filter_active ? text : NULL);

  /* Filtering — and clearing again — shifts positions under the
     selection (the sort model sits on top of the filter model),
     exactly like re-sorting does: drop the selection so operations
     cannot hit the wrong files. */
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
      gtk_editable_set_text (GTK_EDITABLE (self->filter_entry), "");
      gtk_widget_grab_focus (self->view);
      return TRUE;
    }

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Drag & drop between panels (and clipboard interchange)              */
/*                                                                     */
/* This GTK build dropped the classic GtkClipboard and the legacy     */
/* gtk_drag_source_set(); what remains (verified with nm -D on        */
/* libgtk-4.so) is: GtkDragSource/GtkDropTarget as event controllers, */
/* GdkContentProvider and the serializer/deserializer registry, plus  */
/* the GdkClipboard API. We exchange "text/uri-list" payloads.        */
/* ------------------------------------------------------------------ */

/* Panel currently owning the drag, weakly tracked: the drop side uses
 * it to pick the source panel (and to reject same-panel drops). */
static FilePanel *drag_source_panel;

static void
drag_source_weak_notify (gpointer user_data, GObject *dead)
{
  (void) dead;
  if (*(FilePanel **) user_data != NULL)
    *(FilePanel **) user_data = NULL;
}

static void
set_drag_source_panel (FilePanel *panel)
{
  if (drag_source_panel == panel)
    return;
  if (drag_source_panel != NULL)
    g_object_weak_unref (G_OBJECT (drag_source_panel),
                         drag_source_weak_notify, &drag_source_panel);
  drag_source_panel = panel;
  g_object_weak_ref (G_OBJECT (panel), drag_source_weak_notify,
                     &drag_source_panel);
}

/* GList of GFiles -> "text/uri-list" payload (one URI per line). */
static char *
build_uri_list (GList *files)
{
  GString *s = g_string_new (NULL);
  for (GList *l = files; l != NULL; l = l->next)
    {
      g_autofree char *uri = g_file_get_uri (l->data);
      if (uri != NULL)
        g_string_append_printf (s, "%s\n", uri);
    }
  return g_string_free (s, FALSE);
}

/* Inverse of build_uri_list(); returns a new list of GFiles with
 * owned references (free with g_list_free_full (..., g_object_unref)).
 * Non-file URIs and blank lines are skipped. */
static GList *
parse_uri_list (const char *text)
{
  GList *files = NULL;
  gchar **lines = g_strsplit (text, "\n", -1);

  for (guint i = 0; lines != NULL && lines[i] != NULL; i++)
    {
      const char *line = lines[i];
      if (line[0] == '\0' || line[0] == '#')
        continue;

      g_autoptr(GUri) uri = g_uri_parse (line, G_URI_FLAGS_NONE, NULL);
      if (uri == NULL)
        continue;
      const char *scheme = g_uri_get_scheme (uri);
      if (scheme == NULL || g_ascii_strcasecmp (scheme, "file") != 0)
        continue;

      g_autoptr(GFile) file = g_file_new_for_uri (line);
      if (file != NULL)
        files = g_list_prepend (files, g_object_ref (file));
    }

  g_strfreev (lines);
  return g_list_reverse (files);
}

/* GdkContent serializer: a G_TYPE_STRING value out as text/uri-list. */
static void
uri_list_serialize (GdkContentSerializer *serializer)
{
  const GValue *value = gdk_content_serializer_get_value (serializer);
  const char *str = g_value_get_string (value);
  GOutputStream *out = gdk_content_serializer_get_output_stream (serializer);

  if (str == NULL)
    str = "";   /* nothing to export beats erroring out mid-drag */

  /* NOT autoptr: an ASan probe showed return_error() borrows the
     error and copies it later (at serialize-finish time), so freeing
     it here would be a use-after-free. On this rare failure path the
     error deliberately leaks a few bytes. */
  GError *error = NULL;
  if (!g_output_stream_write_all (out, str, strlen (str), NULL, NULL, &error))
    {
      if (error == NULL)
        g_set_error (&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                     "uri-list serialization failed");
      g_warning ("Commander: %s", error->message);
      gdk_content_serializer_return_error (serializer, error);
      return;
    }
  /* Trailing newline is conventional; best effort only. */
  g_output_stream_write_all (out, "\n", 1, NULL, NULL, NULL);
  gdk_content_serializer_return_success (serializer);
}

/* GdkContent deserializer: text/uri-list back into a G_TYPE_STRING. */
static void
uri_list_deserialize (GdkContentDeserializer *deserializer)
{
  GInputStream *in = gdk_content_deserializer_get_input_stream (deserializer);
  GValue *value = gdk_content_deserializer_get_value (deserializer);
  GByteArray *buf = g_byte_array_new ();

  /* Same borrowed-error rule as the serializer above: hand @error to
     return_error() untouched on failure. */
  GError *error = NULL;
  char chunk[4096];
  gssize n;
  while ((n = g_input_stream_read (in, chunk, sizeof chunk, NULL,
                                   &error)) > 0)
    g_byte_array_append (buf, (const guint8 *) chunk, (guint) n);

  if (n < 0)
    {
      if (error == NULL)
        g_set_error (&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                     "uri-list deserialization failed");
      g_warning ("Commander: %s", error->message);
      gdk_content_deserializer_return_error (deserializer, error);
      g_byte_array_unref (buf);
      return;
    }

  g_byte_array_append (buf, (const guint8 *) "\0", 1);
  char *str = (char *) g_byte_array_free (buf, FALSE);  /* NUL-terminated */
  g_value_set_string (value, str);
  g_free (str);
  gdk_content_deserializer_return_success (deserializer);
}

/* Register the text/uri-list <-> G_TYPE_STRING bridge once per
 * process (the registry is global; re-registering warns). */
static void
dnd_content_types_ensure (void)
{
  static gboolean done;
  if (done)
    return;
  done = TRUE;

  gdk_content_register_serializer (G_TYPE_STRING, "text/uri-list",
                                   uri_list_serialize, NULL, NULL);
  gdk_content_register_deserializer ("text/uri-list", G_TYPE_STRING,
                                     uri_list_deserialize, NULL, NULL);
}

/* GtkDragSource::prepare — build the drag payload from the current
 * selection. Returning NULL (nothing selected) cancels the drag. */
static GdkContentProvider *
on_drag_prepare (GtkDragSource *source, double x, double y, FilePanel *self)
{
  (void) source;
  (void) x;
  (void) y;

  set_drag_source_panel (self);

  GList *files = file_panel_get_selected_files (self);
  if (files == NULL)
    return NULL;

  g_autofree char *uris = build_uri_list (files);
  g_list_free_full (files, g_object_unref);

  GValue value = G_VALUE_INIT;
  g_value_init (&value, G_TYPE_STRING);
  g_value_set_string (&value, uris);
  /* With the serializer above registered, this exports both
     text/plain and text/uri-list. */
  GdkContentProvider *provider = gdk_content_provider_new_for_value (&value);
  g_value_unset (&value);
  return provider;
}

/* GtkDropTarget::drop — copy (or Shift: move) the dropped files into
 * this panel's directory. */
static gboolean
on_view_drop (GtkDropTarget *target, const GValue *value,
              double x, double y, FilePanel *self)
{
  (void) x;
  (void) y;

  if (!G_VALUE_HOLDS (value, G_TYPE_STRING))
    return FALSE;

  GList *files = parse_uri_list (g_value_get_string (value));
  if (files == NULL)
    return FALSE;

  /* Dropping a panel onto itself is a no-op; reject so the cursor
     does not promise anything. */
  if (drag_source_panel == self)
    {
      g_list_free_full (files, g_object_unref);
      return FALSE;
    }

  /* Shift held at drop time => move instead of copy. */
  gboolean move = FALSE;
  GdkDrop *drop = gtk_drop_target_get_current_drop (target);
  GdkDevice *device = drop != NULL ? gdk_drop_get_device (drop) : NULL;
  if (device != NULL)
    move = (gdk_device_get_modifier_state (device) & GDK_SHIFT_MASK) != 0;

  if (drag_source_panel != NULL)
    {
      /* Internal drag: reuse the existing panel-to-panel plumbing,
         which re-reads the source selection. */
      if (move)
        operations_move_selected (drag_source_panel, self);
      else
        operations_copy_selected (drag_source_panel, self);
      g_list_free_full (files, g_object_unref);
    }
  else
    {
      /* External source (e.g. another file manager): the transfer job
         takes ownership of @files and frees them. */
      operations_copy_files (self, files, move);
    }

  return TRUE;
}

/* Attach both DnD controllers to the panel's listing view. */
static void
file_panel_setup_dnd (FilePanel *self)
{
  dnd_content_types_ensure ();

  GtkDragSource *drag_source = gtk_drag_source_new ();
  gtk_drag_source_set_actions (drag_source,
                               GDK_ACTION_COPY | GDK_ACTION_MOVE);
  g_signal_connect (drag_source, "prepare",
                    G_CALLBACK (on_drag_prepare), self);
  gtk_widget_add_controller (self->view, GTK_EVENT_CONTROLLER (drag_source));

  GtkDropTarget *drop_target =
    gtk_drop_target_new (G_TYPE_INVALID, GDK_ACTION_COPY | GDK_ACTION_MOVE);
  gtk_drop_target_set_gtypes (drop_target,
                              (GType[]) { G_TYPE_STRING }, 1);
  g_signal_connect (drop_target, "drop",
                    G_CALLBACK (on_view_drop), self);
  gtk_widget_add_controller (self->view, GTK_EVENT_CONTROLLER (drop_target));
}

/* ------------------------------------------------------------------ */
/* Clipboard (Ctrl+C / Ctrl+V)                                         */
/* ------------------------------------------------------------------ */

void
file_panel_copy_selection (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  GList *files = file_panel_get_selected_files (self);
  if (files == NULL)
    {
      file_panel_show_message (self, "Nothing selected");
      return;
    }

  g_autofree char *uris = build_uri_list (files);
  g_list_free_full (files, g_object_unref);

  GdkDisplay *display = gtk_widget_get_display (GTK_WIDGET (self));
  GdkClipboard *clipboard = gdk_display_get_clipboard (display);

  GValue value = G_VALUE_INIT;
  g_value_init (&value, G_TYPE_STRING);
  g_value_set_string (&value, uris);
  /* Exports text/plain plus text/uri-list (registered serializer). */
  GdkContentProvider *provider = gdk_content_provider_new_for_value (&value);
  g_value_unset (&value);

  gdk_clipboard_set_content (clipboard, provider);
  g_object_unref (provider);

  file_panel_show_message (self, "Selection copied");
}

static void
on_clipboard_read (GObject *source_object, GAsyncResult *result,
                   gpointer user_data)
{
  FilePanel *self = (FilePanel *) user_data;
  g_autoptr(GError) error = NULL;

  const GValue *value =
    gdk_clipboard_read_value_finish (GDK_CLIPBOARD (source_object),
                                     result, &error);
  g_object_unref (self);

  if (error != NULL || value == NULL || !G_VALUE_HOLDS (value, G_TYPE_STRING))
    {
      file_panel_show_message (self, "Clipboard is empty");
      return;
    }

  /* The uri-list deserializer (registered above) turns text/uri-list
     into the same G_TYPE_STRING as plain text, so one read covers
     both — including lists copied from other file managers. The job
     takes ownership of @files. */
  GList *files = parse_uri_list (g_value_get_string (value));
  if (files == NULL)
    {
      file_panel_show_message (self, "Clipboard has no files");
      return;
    }

  operations_copy_files (self, files, FALSE);
}

void
file_panel_paste_from_clipboard (FilePanel *self)
{
  g_return_if_fail (self != NULL && FILE_IS_PANEL (self));

  GdkDisplay *display = gtk_widget_get_display (GTK_WIDGET (self));
  GdkClipboard *clipboard = gdk_display_get_clipboard (display);

  g_object_ref (self);
  gdk_clipboard_read_value_async (clipboard, G_TYPE_STRING,
                                  G_PRIORITY_DEFAULT, NULL,
                                  on_clipboard_read, self);
}

/* ------------------------------------------------------------------ */
/* GObject boilerplate                                                 */
/* ------------------------------------------------------------------ */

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
  self->view = view;

  gtk_column_view_set_show_column_separators (GTK_COLUMN_VIEW (view), TRUE);
  gtk_column_view_set_enable_rubberband (GTK_COLUMN_VIEW (view), TRUE);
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

  /* Name column. */
  GtkListItemFactory *name_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (name_factory, "setup",
                    G_CALLBACK (name_factory_setup), NULL);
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
                    G_CALLBACK (size_factory_setup), NULL);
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
                    G_CALLBACK (modified_factory_setup), NULL);
  g_signal_connect (modified_factory, "bind",
                    G_CALLBACK (modified_factory_bind), NULL);
  GtkColumnViewColumn *modified_column =
    gtk_column_view_column_new ("Modified", modified_factory);
  self->sort_columns[DIR_SORT_MTIME] = modified_column;
  gtk_column_view_column_set_fixed_width (modified_column, 130);
  {
    g_autoptr(GtkSorter) sorter =
      directory_model_new_sorter (DIR_SORT_MTIME);
    gtk_column_view_column_set_sorter (modified_column, sorter);
  }
  gtk_column_view_append_column (GTK_COLUMN_VIEW (view), modified_column);

  /* Attributes column. */
  GtkListItemFactory *mode_factory = gtk_signal_list_item_factory_new ();
  g_signal_connect (mode_factory, "setup",
                    G_CALLBACK (mode_factory_setup), NULL);
  g_signal_connect (mode_factory, "bind",
                    G_CALLBACK (mode_factory_bind), NULL);
  GtkColumnViewColumn *mode_column =
    gtk_column_view_column_new ("Attributes", mode_factory);
  self->sort_columns[DIR_SORT_MODE] = mode_column;
  gtk_column_view_column_set_fixed_width (mode_column, 110);
  {
    g_autoptr(GtkSorter) sorter =
      directory_model_new_sorter (DIR_SORT_MODE);
    gtk_column_view_column_set_sorter (mode_column, sorter);
  }
  gtk_column_view_append_column (GTK_COLUMN_VIEW (view), mode_column);

  /* Clicking headers sorts: drive a GtkSortListModel underneath the
     selection with the view's own sorter. */
  GtkSorter *view_sorter = gtk_column_view_get_sorter (GTK_COLUMN_VIEW (view));
  directory_model_attach_sorter (self->model, view_sorter);
  g_signal_connect (view_sorter, "changed",
                    G_CALLBACK (on_sorter_changed), self);
  gtk_column_view_sort_by_column (GTK_COLUMN_VIEW (view),
                                  name_column, GTK_SORT_ASCENDING);

  return view;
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

  /* Path bar: history ‹ ›, up button, breadcrumbs, editable location. */
  GtkWidget *path_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);

  /* U1: back/forward. Icons verified present in the Adwaita symbolic
     theme (go-previous/go-next-symbolic); flat to match the bar. */
  self->hist_back = gtk_button_new_from_icon_name ("go-previous-symbolic");
  gtk_widget_set_tooltip_text (self->hist_back, "Back (Alt+Left)");
  gtk_widget_set_valign (self->hist_back, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (self->hist_back, "flat");
  gtk_widget_set_sensitive (self->hist_back, FALSE);
  g_signal_connect (self->hist_back, "clicked",
                    G_CALLBACK (on_hist_back_clicked), self);

  self->hist_forward = gtk_button_new_from_icon_name ("go-next-symbolic");
  gtk_widget_set_tooltip_text (self->hist_forward, "Forward (Alt+Right)");
  gtk_widget_set_valign (self->hist_forward, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (self->hist_forward, "flat");
  gtk_widget_set_sensitive (self->hist_forward, FALSE);
  g_signal_connect (self->hist_forward, "clicked",
                    G_CALLBACK (on_hist_forward_clicked), self);

  /* U4: clickable segments of the current path, filled by
     panel_rebuild_breadcrumbs() on every load. */
  self->crumb_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
  gtk_widget_set_valign (self->crumb_box, GTK_ALIGN_CENTER);

  GtkWidget *up_button = gtk_button_new_from_icon_name ("go-up-symbolic");
  gtk_widget_set_tooltip_text (up_button, "Up one level (Alt+Up)");
  g_signal_connect (up_button, "clicked", G_CALLBACK (on_up_clicked), self);

  /* The address slot: a label by default (clicking it — or the pencil
     button — turns the breadcrumb segments into inline entries, see
     panel_enter_path_edit()). Compact mode keeps the whole path bar
     visible; editing reveals the (otherwise hidden) strip there too. */
  self->path_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->path_label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (self->path_label),
                           PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (self->path_label, TRUE);
  gtk_widget_add_css_class (self->path_label, "path-label");

  self->path_label_btn = gtk_button_new ();
  gtk_button_set_child (GTK_BUTTON (self->path_label_btn), self->path_label);
  gtk_widget_add_css_class (self->path_label_btn, "flat");
  gtk_widget_set_hexpand (self->path_label_btn, TRUE);
  gtk_widget_set_tooltip_text (self->path_label_btn,
                               "Click (or the pencil) to edit the path");
  g_signal_connect (self->path_label_btn, "clicked",
                    G_CALLBACK (on_path_label_clicked), self);

  /* Icon verified present in the Adwaita symbolic theme
     (document-edit-symbolic.svg). */
  self->path_edit_btn = gtk_button_new_from_icon_name (
      "document-edit-symbolic");
  gtk_widget_set_tooltip_text (self->path_edit_btn,
                               "Edit the path (Enter navigates, "
                               "Escape cancels)");
  gtk_widget_set_valign (self->path_edit_btn, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (self->path_edit_btn, "flat");
  g_signal_connect (self->path_edit_btn, "clicked",
                    G_CALLBACK (on_path_edit_clicked), self);

  /* Quick filter (Ctrl+O): case-insensitive substring on the file
     name; Escape clears it. Lives in the path bar so it stays
     reachable even in compact mode. NOTE: in this GTK build
     GtkSearchEntry is NOT a GtkEntry subclass (the GTK_ENTRY() cast
     fails at runtime), so use the search-entry-specific setter. */
  self->filter_entry = gtk_search_entry_new ();
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (self->filter_entry),
                                         "Filter… / Ctrl+O");
  gtk_widget_set_tooltip_text (self->filter_entry,
                               "Filter entries by name (Escape clears)");
  gtk_widget_set_size_request (self->filter_entry, 160, -1);
  gtk_widget_set_valign (self->filter_entry, GTK_ALIGN_CENTER);
  g_signal_connect (self->filter_entry, "changed",
                    G_CALLBACK (on_filter_changed), self);
  {
    GtkEventController *filter_keys = gtk_event_controller_key_new ();
    g_signal_connect (filter_keys, "key-pressed",
                      G_CALLBACK (on_filter_key_pressed), self);
    gtk_widget_add_controller (self->filter_entry, filter_keys);
  }

  gtk_box_append (GTK_BOX (path_box), self->hist_back);
  gtk_box_append (GTK_BOX (path_box), self->hist_forward);
  gtk_box_append (GTK_BOX (path_box), up_button);
  gtk_box_append (GTK_BOX (path_box), self->crumb_box);
  gtk_box_append (GTK_BOX (path_box), self->path_label_btn);
  gtk_box_append (GTK_BOX (path_box), self->path_edit_btn);
  gtk_box_append (GTK_BOX (path_box), self->filter_entry);

  /* Terminal toggle at the right end of the path bar. The pane itself
     lives in the window's full-width dock below the panels. */
  GtkWidget *term_toggle = gtk_button_new ();
  gtk_button_set_icon_name (GTK_BUTTON (term_toggle),
                            "utilities-terminal-symbolic");
  gtk_widget_set_tooltip_text (term_toggle, "Toggle terminal (Ctrl+`)");
  gtk_widget_set_valign (term_toggle, GTK_ALIGN_CENTER);
  g_signal_connect (term_toggle, "clicked",
                    G_CALLBACK (on_terminal_button_clicked), self);
  self->terminal_toggle = term_toggle;
  gtk_box_append (GTK_BOX (path_box), term_toggle);

  gtk_box_append (GTK_BOX (self), path_box);

  /* Listing. */
  self->view = file_panel_build_view (self);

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
  {
    GMenu *menu = g_menu_new ();
    g_menu_append (menu, "Open", "win.open");
    g_menu_append (menu, "View (F3)", "win.view");
    g_menu_append (menu, "Edit (F4)", "win.edit");
    g_menu_append (menu, "Copy... (F5)", "win.copy");
    g_menu_append (menu, "Move... (F6)", "win.move");
    g_menu_append (menu, "Rename... (F2)", "win.rename");
    g_menu_append (menu, "Delete (F8)", "win.delete");
    gtk_popover_bin_set_menu_model (GTK_POPOVER_BIN (self->popover_bin),
                                    G_MENU_MODEL (menu));
    g_object_unref (menu);
  }
  gtk_popover_bin_set_child (GTK_POPOVER_BIN (self->popover_bin), scroller);
  gtk_box_append (GTK_BOX (self), self->popover_bin);
  self->listing = self->popover_bin;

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
                           PANGO_ELLIPSIZE_START);
  gtk_widget_add_css_class (self->term_path_label, "dim-label");
  gtk_widget_set_hexpand (self->term_path_label, TRUE);

  GtkWidget *term_max = gtk_button_new_from_icon_name (
    "view-fullscreen-symbolic");
  gtk_widget_set_tooltip_text (term_max, "Maximize the bottom area");
  gtk_widget_set_valign (term_max, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (term_max, "flat");
  g_signal_connect (term_max, "clicked",
                    G_CALLBACK (on_terminal_maximize_clicked), self);

  GtkWidget *term_close = gtk_button_new_from_icon_name (
    "window-close-symbolic");
  gtk_widget_set_tooltip_text (term_close, "Close terminal");
  gtk_widget_set_valign (term_close, GTK_ALIGN_CENTER);
  g_signal_connect (term_close, "clicked",
                    G_CALLBACK (on_terminal_close_clicked), self);

  gtk_box_append (GTK_BOX (term_header), self->term_badge);
  gtk_box_append (GTK_BOX (term_header), self->term_path_label);
  gtk_box_append (GTK_BOX (term_header), term_max);
  gtk_box_append (GTK_BOX (term_header), term_close);
  gtk_box_append (GTK_BOX (self->terminal_area), term_header);

  self->terminal = vte_terminal_new ();
  vte_terminal_set_scrollback_lines (VTE_TERMINAL (self->terminal), 10000);
  g_signal_connect (self->terminal, "child-exited",
                    G_CALLBACK (on_shell_child_exited), self);
  gtk_widget_set_hexpand (self->terminal, TRUE);
  gtk_widget_set_vexpand (self->terminal, TRUE);
  gtk_widget_set_margin_start (self->terminal, 4);
  gtk_widget_set_margin_end (self->terminal, 4);
  gtk_widget_set_margin_bottom (self->terminal, 4);

  GtkEventController *term_keys = gtk_event_controller_key_new ();
  g_signal_connect (term_keys, "key-pressed",
                    G_CALLBACK (on_terminal_key_pressed), self);
  gtk_widget_add_controller (self->terminal, term_keys);

  gtk_box_append (GTK_BOX (self->terminal_area), self->terminal);

  /* Find bar for the terminal (Ctrl+F), shown under it while active. */
  self->term_search_bar = gtk_search_bar_new ();
  {
    self->term_search_entry = gtk_search_entry_new ();
    gtk_widget_set_hexpand (self->term_search_entry, TRUE);
    g_signal_connect (self->term_search_entry, "changed",
                      G_CALLBACK (on_term_search_changed), self);
    GtkEventController *keys = gtk_event_controller_key_new ();
    g_signal_connect (keys, "key-pressed",
                      G_CALLBACK (on_term_search_key), self);
    gtk_widget_add_controller (self->term_search_entry, keys);
    gtk_search_bar_set_child (GTK_SEARCH_BAR (self->term_search_bar),
                              self->term_search_entry);
  }
  gtk_widget_set_visible (self->term_search_bar, FALSE);
  gtk_box_append (GTK_BOX (self->terminal_area), self->term_search_bar);

  gtk_widget_set_visible (self->terminal_area, FALSE);

  /* Footer: selection info + status/errors. */
  GtkWidget *footer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  self->selection_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->selection_label), 0.0);
  gtk_widget_set_hexpand (self->selection_label, TRUE);
  self->status_label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->status_label), 1.0);
  gtk_widget_add_css_class (self->status_label, "dim-label");
  gtk_label_set_ellipsize (GTK_LABEL (self->status_label),
                           PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (self->status_label, TRUE);
  gtk_box_append (GTK_BOX (footer), self->selection_label);
  gtk_box_append (GTK_BOX (footer), self->status_label);
  gtk_box_append (GTK_BOX (self), footer);
  self->footer = footer;

  /* Panel-level keys. */
  GtkEventController *key_controller = gtk_event_controller_key_new ();
  g_signal_connect (key_controller, "key-pressed",
                    G_CALLBACK (on_panel_key_pressed), self);
  gtk_widget_add_controller (GTK_WIDGET (self), key_controller);

  /* Model signals. */
  g_signal_connect_object (self->model, "loaded",
                           G_CALLBACK (on_model_loaded), self, 0);
  g_signal_connect_object (directory_model_get_selection (self->model),
                           "selection-changed",
                           G_CALLBACK (on_selection_changed), self, 0);

  /* Drag & drop (text/uri-list) with the other panel. */
  file_panel_setup_dnd (self);

  file_panel_update_footer (self);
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

  g_clear_object (&self->model);
  g_free (self->term_badge_class);

  /* Edit-mode context: the segment entries themselves live in the
     strip (destroyed with it); only the bookkeeping is ours. */
  g_free (self->path_edit_prefix);
  self->path_edit_prefix = NULL;
  if (self->path_entries != NULL)
    {
      g_ptr_array_free (self->path_entries, TRUE);
      self->path_entries = NULL;
    }

  panel_history_clear (self->hist_back_stack);
  panel_history_clear (self->hist_fwd_stack);
  g_clear_pointer (&self->hist_back_stack, g_queue_free);
  g_clear_pointer (&self->hist_fwd_stack, g_queue_free);
  g_clear_object (&self->nav_current);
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

  gtk_widget_class_set_css_name (widget_class, "filepanel");
}

static void
file_panel_init (FilePanel *self)
{
  self->hist_back_stack = g_queue_new ();
  self->hist_fwd_stack = g_queue_new ();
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
panel_history_clear (GQueue *queue)
{
  gpointer item;
  while ((item = g_queue_pop_head (queue)) != NULL)
    g_object_unref (item);
}

static void
panel_update_history_ui (FilePanel *self)
{
  gtk_widget_set_sensitive (self->hist_back,
                            g_queue_get_length (self->hist_back_stack) > 0);
  gtk_widget_set_sensitive (self->hist_forward,
                            g_queue_get_length (self->hist_fwd_stack) > 0);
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
  if (panel_same_location (location, self->nav_current))
    return;   /* consecutive repeat: nothing to record, nothing to do */

  if (record)
    {
      if (self->nav_current != NULL)
        {
          g_queue_push_tail (self->hist_back_stack,
                             g_object_ref (self->nav_current));
          while (g_queue_get_length (self->hist_back_stack) >
                 PANEL_HISTORY_CAP)
            g_object_unref (g_queue_pop_head (self->hist_back_stack));
        }
      panel_history_clear (self->hist_fwd_stack);
    }

  g_set_object (&self->nav_current, location);

  self->scroll_top_pending = TRUE;
  directory_model_set_location (self->model, location);
  panel_update_history_ui (self);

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

/* One flat button per path segment of the current directory; clicking
 * navigates through the normal path, so history pushes as usual. Long
 * paths collapse to "/ … <last four>" so the bar stays readable. */
static void
on_crumb_clicked (GtkButton *button, FilePanel *self)
{
  const char *path = g_object_get_data (G_OBJECT (button), "crumb-path");
  if (path == NULL)
    return;

  /* The root crumb stays clickable-looking in edit mode, but
     navigating mid-edit would strand the segment entries. */
  if (self->path_editing)
    return;

  g_autoptr(GFile) file = g_file_new_for_path (path);
  file_panel_navigate (self, file);
}

static void
panel_add_crumb (FilePanel *self, const char *label, const char *target)
{
  GtkWidget *button = gtk_button_new_with_label (label);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (button, target);
  /* The path travels with the button; freed with it. */
  g_object_set_data_full (G_OBJECT (button), "crumb-path",
                          g_strdup (target), g_free);
  g_signal_connect (button, "clicked", G_CALLBACK (on_crumb_clicked), self);
  gtk_box_append (GTK_BOX (self->crumb_box), button);
}

static void
panel_add_crumb_separator (FilePanel *self)
{
  GtkWidget *sep = gtk_label_new ("/");
  gtk_widget_add_css_class (sep, "dim-label");
  gtk_widget_set_valign (sep, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (self->crumb_box), sep);
}

static void
panel_rebuild_breadcrumbs (FilePanel *self)
{
  /* While the address is edited the strip holds segment entries — an
     async model load (terminal cd-follow, up/history keys) must not
     destroy them; panel_leave_path_edit() rebuilds explicitly. */
  if (self->path_editing)
    return;

  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (self->crumb_box)) != NULL)
    gtk_box_remove (GTK_BOX (self->crumb_box), child);  /* unrefs */

  GFile *location = directory_model_get_location (self->model);
  if (location == NULL)
    return;

  g_autofree char *path = g_file_get_path (location);
  if (path == NULL)
    return;   /* non-file URIs have no breadcrumb segments */

  gboolean absolute = g_str_has_prefix (path, "/");
  gchar **segs = g_strsplit (path, "/", -1);
  if (segs == NULL)
    return;

  /* Real (non-empty) segments only. */
  guint n_real = 0;
  for (guint i = 0; segs[i] != NULL; i++)
    if (segs[i][0] != '\0')
      n_real++;

  if (n_real == 0)
    {
      /* The filesystem root: a single "/" crumb. */
      panel_add_crumb (self, "/", "/");
      g_strfreev (segs);
      return;
    }

  /* Collapse long paths: "…" then the last four (plus the root crumb
     for absolute paths). */
  guint skip = n_real > 5 ? n_real - 4 : 0;

  if (skip > 0)
    {
      if (absolute)
        panel_add_crumb (self, "/", "/");
      GtkWidget *dots = gtk_label_new ("…");
      gtk_widget_add_css_class (dots, "dim-label");
      gtk_widget_set_valign (dots, GTK_ALIGN_CENTER);
      gtk_box_append (GTK_BOX (self->crumb_box), dots);
    }

  /* Accumulated target of the segment being rendered. */
  g_autoptr(GString) target = g_string_new (absolute ? "/" : "");
  guint shown = 0;

  for (guint i = 0; segs[i] != NULL; i++)
    {
      if (segs[i][0] == '\0')
        continue;   /* leading "" of an absolute path, trailing "" */
      if (shown < skip)
        {
          shown++;
          /* Still extend the target so the shown window lines up. */
          if (target->len > 1 || (target->len == 1 && target->str[0] != '/'))
            g_string_append_c (target, '/');
          g_string_append (target, segs[i]);
          continue;
        }

      if (target->len > (absolute ? 1 : 0))
        g_string_append_c (target, '/');
      g_string_append (target, segs[i]);

      panel_add_crumb (self, segs[i], target->str);
      shown++;

      /* Separator only between crumbs, never after the last one. */
      gboolean more = FALSE;
      for (guint j = i + 1; segs[j] != NULL; j++)
        if (segs[j][0] != '\0')
          {
            more = TRUE;
            break;
          }
      if (more)
        panel_add_crumb_separator (self);
    }

  g_strfreev (segs);
}

void
file_panel_navigate (FilePanel *self, GFile *location)
{
  g_return_if_fail (FILE_IS_PANEL (self));
  g_return_if_fail (G_IS_FILE (location));

  panel_go_to (self, location, TRUE);
}

/* Steps through the history stacks; the stacks move here (not in
 * panel_go_to()), so the step itself is not recorded again. */
static void
panel_history_step (FilePanel *self, gboolean backward)
{
  GQueue *from = backward ? self->hist_back_stack : self->hist_fwd_stack;
  GQueue *to = backward ? self->hist_fwd_stack : self->hist_back_stack;

  if (g_queue_get_length (from) == 0)
    return;

  /* Back pops the most recent entry (tail); forward pops the branch
     head — push_head/push_tail keep both stacks in travel order. */
  GFile *target = backward ? g_queue_pop_tail (from) : g_queue_pop_head (from);

  if (self->nav_current != NULL)
    g_queue_push_head (to, g_object_ref (self->nav_current));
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
  return g_queue_get_length (self->hist_back_stack) > 0;
}

gboolean
file_panel_can_go_forward (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), FALSE);
  return g_queue_get_length (self->hist_fwd_stack) > 0;
}

guint
file_panel_history_back_depth (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);
  return g_queue_get_length (self->hist_back_stack);
}

guint
file_panel_history_forward_depth (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);
  return g_queue_get_length (self->hist_fwd_stack);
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

void
file_panel_select_all (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gtk_selection_model_select_all (directory_model_get_selection (self->model));
}

void
file_panel_unselect_all (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gtk_selection_model_unselect_all (directory_model_get_selection (self->model));
}

void
file_panel_invert_selection (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  GtkSelectionModel *selection_model =
    directory_model_get_selection (self->model);
  GtkBitset *current = gtk_selection_model_get_selection (selection_model);
  GtkBitset *inverted = gtk_bitset_new_empty ();
  GtkBitset *mask = gtk_bitset_new_empty ();
  guint n_items = directory_model_get_n_entries (self->model);

  for (guint i = 0; i < n_items; i++)
    {
      gtk_bitset_add (mask, i);

      /* The synthetic ".." row is never part of any selection. */
      DirEntry *e = directory_model_get_entry_at (self->model, i);
      if (e != NULL && dir_entry_is_parent (e))
        continue;

      if (current == NULL || !gtk_bitset_contains (current, i))
        gtk_bitset_add (inverted, i);
    }

  if (current != NULL)
    gtk_bitset_unref (current);

  /* Both bitsets are consumed by the call (see directory-model.c). */
  gtk_selection_model_set_selection (selection_model, inverted, mask);
}

void
file_panel_toggle_focused (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  GtkSelectionModel *selection_model =
    directory_model_get_selection (self->model);
  GtkBitset *current = gtk_selection_model_get_selection (selection_model);

  if (current == NULL || gtk_bitset_is_empty (current))
    {
      if (current != NULL)
        gtk_bitset_unref (current);
      return;
    }

  GtkBitsetIter iter;
  guint value;
  if (gtk_bitset_iter_init_first (&iter, current, &value))
    {
      if (gtk_bitset_contains (current, value))
        gtk_selection_model_unselect_item (selection_model, value);
      else
        gtk_selection_model_select_item (selection_model, value, FALSE);
    }

  if (current != NULL)
    gtk_bitset_unref (current);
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

  GtkBitset *selection =
    gtk_selection_model_get_selection (directory_model_get_selection (self->model));
  if (selection == NULL || gtk_bitset_is_empty (selection))
    {
      if (selection != NULL)
        gtk_bitset_unref (selection);
      return 0;
    }

  guint count = 0;
  GtkBitsetIter iter;
  guint value;
  if (gtk_bitset_iter_init_first (&iter, selection, &value))
    {
      do
        {
          /* The ".." row is never a valid operation target. */
          DirEntry *e = directory_model_get_entry_at (self->model, value);
          if (e == NULL || !dir_entry_is_parent (e))
            count++;
        }
      while (gtk_bitset_iter_next (&iter, &value));
    }

  gtk_bitset_unref (selection);
  return count;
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
  panel_sync_terminal_cwd (self);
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
  self->term_badge_class = g_strdup (css_class);
  if (css_class != NULL)
    gtk_widget_add_css_class (self->term_badge, css_class);

  panel_sync_terminal_cwd (self);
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

  /* History buttons and breadcrumbs stay out of the maximized layout;
     the address slot (label / pencil) carries navigation there. The
     strip returns for the duration of an edit (see
     panel_enter/leave_path_edit), so editing works the same. */
  gtk_widget_set_visible (self->hist_back, !compact);
  gtk_widget_set_visible (self->hist_forward, !compact);
  gtk_widget_set_visible (self->crumb_box, !compact || self->path_editing);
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

  gtk_label_set_text (GTK_LABEL (self->status_label),
                      message != NULL ? message : "");
}

void
file_panel_focus_filter (FilePanel *self)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  gtk_widget_set_visible (self->filter_entry, TRUE);
  gtk_widget_grab_focus (self->filter_entry);
  gtk_editable_select_region (GTK_EDITABLE (self->filter_entry), 0, -1);
}

void
file_panel_set_filter_text (FilePanel *self, const char *text)
{
  g_return_if_fail (FILE_IS_PANEL (self));

  /* Fires "changed" -> the regular filter path. */
  gtk_editable_set_text (GTK_EDITABLE (self->filter_entry),
                         text != NULL ? text : "");
}

guint
file_panel_filter_count (FilePanel *self)
{
  g_return_val_if_fail (FILE_IS_PANEL (self), 0);

  guint n = directory_model_get_n_entries (self->model);

  /* Exclude the synthetic ".." row, like the footer does. */
  DirEntry *first = directory_model_get_entry_at (self->model, 0);
  if (first != NULL && dir_entry_is_parent (first) && n > 0)
    n--;

  return n;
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
  gtk_column_view_sort_by_column (GTK_COLUMN_VIEW (self->view),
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

  /* The real edit flow (what the pencil opens), with @text split into
     path components and distributed across the segment entries — the
     same flow a user typing each segment in turn takes — then commit
     (Enter) or cancel (Escape). Component counts must roughly match:
     extra components land "/-joined" in the last segment; missing ones
     leave its entry empty, and commit then refuses exactly like a user
     leaving a segment blank. */
  panel_enter_path_edit (self);
  if (!self->path_editing)
    return;   /* nothing editable (e.g. the bare root crumb) */

  g_auto(GStrv) segs = g_strsplit (text != NULL ? text : "", "/", -1);
  g_autoptr(GPtrArray) comps = g_ptr_array_new ();
  g_ptr_array_set_free_func (comps, g_free);
  for (guint i = 0; segs[i] != NULL; i++)
    if (segs[i][0] != '\0')
      g_ptr_array_add (comps, g_strdup (segs[i]));

  guint n = comps->len;
  guint m = self->path_entries->len;

  for (guint i = 0; i < m; i++)
    {
      GtkWidget *entry = g_ptr_array_index (self->path_entries, i);
      g_autofree char *value = NULL;

      if (n >= m)
        {
          if (i < m - 1)
            value = g_strdup (g_ptr_array_index (comps, i));
          else
            {
              /* Last segment swallows any surplus, "/"-joined. */
              g_autoptr(GString) rest = g_string_new (NULL);
              for (guint j = m - 1; j < n; j++)
                {
                  if (rest->len > 0)
                    g_string_append_c (rest, '/');
                  g_string_append (rest, g_ptr_array_index (comps, j));
                }
              value = g_string_free (g_steal_pointer (&rest), FALSE);
            }
        }
      else
        value = i < n ? g_strdup (g_ptr_array_index (comps, i))
                      : g_strdup ("");

      gtk_editable_set_text (GTK_EDITABLE (entry), value);
    }

  if (confirm)
    panel_commit_path_edit (self);
  else
    panel_leave_path_edit (self);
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
    g_queue_get_length (self->hist_back_stack),
    g_queue_get_length (self->hist_fwd_stack),
    sort_field_names[self->sort_field],
    self->sort_ascending ? "asc" : "desc");
  return self->debug_state;
}