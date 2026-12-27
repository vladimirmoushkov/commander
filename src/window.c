#include "window.h"

#include "config.h"
#include "panel.h"
#include "places.h"
#include "file-actions.h"
#include "workspaces.h"
#include "toolbar.h"
#include "file-grid.h"
#include "bookmarks.h"
#include "file-search.h"
#include "duplicates.h"
#include "connections.h"
#include "disk-usage.h"
#include "checksums.h"
#include "file-tags.h"
#include "commands.h"
#include "command-menu.h"
#include "custom-commands.h"
#include "appearance.h"
#include "archives.h"
#include "folder-sync.h"
#include "file-compare.h"
#include "operations.h"
#include "transfer-center.h"
#include "operation-history.h"
#include "dialogs.h"
#include "viewer.h"
/* Test-hook trigger for the mass-rename dialog; see test_select(). */
#include "mass-rename.h"
/* F9 settings dialog; see action_settings() and the test hooks. */
#include "settings-dialog.h"

#include <gdk/gdkkeysyms.h>

#include <string.h>

struct _CommanderWindow
{
  AdwApplicationWindow parent_instance;

  FilePanel *panel_a;       /* owned by the paned */
  FilePanel *panel_b;
  FilePanel *active_panel;  /* borrowed: panel that currently has focus */
  GSimpleActionGroup *actions;
  GtkWidget *command_bar;
  AdwOverlaySplitView *split;
  GtkWidget *places;
  GtkWidget *toolbar;
  GtkWidget *link_indicator;
  gboolean single_panel;
  gboolean compact_pair;
  GFile *link_roots[2];
  guint link_serial;
  guint view_mode;
  guint panel_percent;
  GtkWidget *commands[7];
  GtkWidget *undo_button;
  GtkWidget *compare_button;
  GtkWidget *search_button;
  GtkWidget *bookmarks_button;
  GtkTextBuffer *help_buffer; /* borrowed from help_pane */
  gboolean split_initialized;
  ViewerPane *viewer_pane;
  gboolean quit_confirmation_pending;
  GtkWidget *bottom_stack;  /* "terminal" dock, "viewer" or "help" */
  GtkWidget *help_pane;     /* F1 docked help, markdown-rendered */
  GtkWidget *vpaned;        /* vertical split: panels over bottom stack */
  GtkWidget *panels_paned;  /* the two panels side by side (M4 flips its
                             * orientation when the window gets narrow) */
  gboolean panels_stacked;  /* M4: TRUE while the panels are stacked */
  gboolean stack_test_locked; /* test "stack" action holds the M4 state */
  int split_percent[2];     /* indexed by viewer_pane_is_editable */
  gboolean editor_maximized;
  gboolean applying_split;
  guint preview_delay;
  gboolean auto_preview;
  gboolean following;
  FilePanel *preview_panel; /* borrowed from the paned */
  gboolean help_over_viewer;
  GWeakRef help_focus;
  gboolean bottom_sized;    /* paned position set once, at ~2/3 height */
  gboolean bottom_maximized; /* N2: restored from "pane-maximized" */
  GtkWidget *menu_bar;      /* N1: the classic File|Edit|... header menu;
                             * NULL when its model failed to build */
  GtkWidget *hamburger_button; /* the ☰ Main Menu fallback, shown only
                                * while the window is narrow */
  SettingsDialog *settings_dialog; /* owned; NULL when none is open */
  AdwDialog *shortcuts_dialog;     /* borrowed; NULL when none is open */
  char *saved_dir_a;        /* P1: last dirs written to the config, so
                             * unchanged ticks skip the write */
  char *saved_dir_b;
  guint geo_tick;           /* periodic window-geometry save */
  guint layout_tick;        /* narrow-window check + dir persistence */
};

G_DEFINE_FINAL_TYPE (CommanderWindow, commander_window,
                     ADW_TYPE_APPLICATION_WINDOW)

/* ------------------------------------------------------------------ */
/* Actions                                                             */
/* ------------------------------------------------------------------ */

static FilePanel *
get_active_panel (CommanderWindow *self)
{
  return self->active_panel != NULL ? self->active_panel : self->panel_a;
}

static FilePanel *
get_other_panel (CommanderWindow *self)
{
  return get_active_panel (self) == self->panel_a ? self->panel_b
                                                  : self->panel_a;
}

static void toggle_active_terminal (CommanderWindow *self);
static void show_bottom (CommanderWindow *self, const char *which);
static void close_help (CommanderWindow *self);
static void toggle_state (CommanderWindow *self, const char *name, gboolean active);
static void toggle_bottom_maximize (CommanderWindow *self);
static const struct
{
  const char *action;
  const char *label;
} file_commands[] = {
  { "win.rename", "Rename" }, { "win.view", "View" }, { "win.edit", "Edit" },
  { "win.copy", "Copy" }, { "win.move", "Move" }, { "win.mkdir", "New folder" },
  { "win.delete", "Trash" }
};

static void schedule_preview (CommanderWindow *self);

static void
enable_command (CommanderWindow *self, const char *name, gboolean enabled)
{
  GAction *action = g_action_map_lookup_action (G_ACTION_MAP (self->actions), name);
  g_simple_action_set_enabled (G_SIMPLE_ACTION (action), enabled);
}

static void
update_commands (CommanderWindow *self)
{
  FilePanel *active = get_active_panel (self);
  GFile *dest = file_panel_get_location (get_other_panel (self));
  GFile *source = file_panel_get_location (active);
  const char *arrow = self->panels_stacked
    ? (active == self->panel_a ? "↓" : "↑")
    : (active == self->panel_a ? "→" : "←");
  int width = gtk_widget_get_width (GTK_WIDGET (self));
  gboolean short_window = width >= 530 && width < 870 && gtk_widget_get_height (GTK_WIDGET (self)) < 645;
  int columns = width >= 870 || short_window ? 7 : width >= 490 ? 4 : 3;
  gboolean busy = history_busy ();
  gboolean multiple_tabs = file_panel_tab_count (active) > 1;
  const char *tab_actions[] = { "close-tab", "next-tab", "previous-tab" };
  for (guint i = 0; i < G_N_ELEMENTS (tab_actions); i++)
    {
      GAction *action = g_action_map_lookup_action (G_ACTION_MAP (self->actions), tab_actions[i]);
      g_simple_action_set_enabled (G_SIMPLE_ACTION (action), multiple_tabs &&
                                     (i != 0 || !file_panel_tab_pinned (active)));
    }
  g_simple_action_set_enabled (G_SIMPLE_ACTION (g_action_map_lookup_action (
    G_ACTION_MAP (self->actions), "restore")), source && g_file_has_uri_scheme (source, "trash"));
  gboolean results = file_panel_is_results (active);
  gboolean other_results = file_panel_is_results (get_other_panel (self));
  gboolean same = !results && dest && source && g_file_equal (source, dest);
  guint count = file_panel_count_selected (active);
  const char *folder_actions[] = { "new-file", "mkdir", "paste", "duplicate", "compress",
                                  "symlink", "mass-rename", "toggle-bookmark", "lock-tab" };
  for (guint i = 0; i < G_N_ELEMENTS (folder_actions); i++)
    enable_command (self, folder_actions[i], !results);
  enable_command (self, "file-tags", count > 0 && source && g_file_is_native (source) &&
                  commander_config_settings_for ("file-tags"));
  enable_command (self, "checksums", count > 0);
  enable_command (self, "disk-usage", source && !results);
  enable_command (self, "reveal-result", results && count == 1);
  enable_command (self, "sync", !results && !other_results);
  enable_command (self, "link-panels", !results && !other_results);
  enable_command (self, "same-folder", !results);
  enable_command (self, "copy", !other_results);
  enable_command (self, "move", !other_results);
  GtkLayoutManager *layout = gtk_widget_get_layout_manager (self->command_bar);
  for (guint i = 0; i < G_N_ELEMENTS (file_commands); i++)
    {
      GtkWidget *button = self->commands[i];
      GtkGridLayoutChild *child = GTK_GRID_LAYOUT_CHILD (
        gtk_layout_manager_get_layout_child (layout, button));
      gtk_grid_layout_child_set_column (child, i % columns);
      gtk_grid_layout_child_set_row (child, i / columns);
      GtkWidget *box = gtk_button_get_child (GTK_BUTTON (button));
      GtkWidget *hint = gtk_widget_get_first_child (box);
      gtk_widget_set_visible (hint, !short_window && *gtk_label_get_text (GTK_LABEL (hint)));
      if (i == 5)
        gtk_label_set_text (GTK_LABEL (gtk_widget_get_last_child (box)), short_window ? "New dir" : "New folder");
      gboolean transfer = i == 3 || i == 4;
      gboolean enabled = i == 5 ? source != NULL : i == 0 ? count == 1 : count > 0;
      if ((transfer && (!dest || same || other_results)) || (results && i == 5))
        enabled = FALSE;
      gtk_widget_set_sensitive (button, enabled && !busy);
      if (transfer)
        {
          g_autofree char *folder = self->single_panel && dest ? g_file_get_basename (dest) : NULL;
          g_autofree char *title = folder ? g_filename_display_name (folder) : NULL;
          g_autofree char *label = title ? g_strdup_printf ("%s → %s", file_commands[i].label, title)
                                         : g_strdup_printf ("%s %s", file_commands[i].label, arrow);
          GtkWidget *caption = gtk_widget_get_last_child (gtk_button_get_child (GTK_BUTTON (button)));
          gtk_label_set_text (GTK_LABEL (caption), label);
          g_autofree char *path = dest ? g_file_get_parse_name (dest) : NULL;
          g_autofree char *target = g_strdup_printf ("%s to %s", file_commands[i].label,
                                                     path ? path : "other panel");
          g_autofree char *tip = commands_hint (file_commands[i].action + strlen ("win."), target);
          const char *text = other_results ? "Choose a destination folder in the other panel" : same ? "Choose a different destination folder" : tip;
          if (g_strcmp0 (gtk_widget_get_tooltip_text (button), text))
            {
              gtk_widget_set_tooltip_text (button, text);
              gtk_accessible_update_property (GTK_ACCESSIBLE (button),
                                               GTK_ACCESSIBLE_PROPERTY_LABEL, text, -1);
            }
        }
    }
}

static GtkWidget *
build_command_bar (CommanderWindow *self)
{
  GtkWidget *grid = gtk_grid_new ();
  self->command_bar = grid;
  gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 4);
  gtk_grid_set_row_spacing (GTK_GRID (grid), 4);
  gtk_widget_add_css_class (grid, "command-bar");
  for (guint i = 0; i < G_N_ELEMENTS (file_commands); i++)
    {
      GtkWidget *button = gtk_button_new ();
      self->commands[i] = button;
      gtk_actionable_set_action_name (GTK_ACTIONABLE (button), file_commands[i].action);
      gtk_widget_set_focus_on_click (button, FALSE);
      GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 5);
      gtk_widget_set_halign (box, GTK_ALIGN_CENTER);
      GtkWidget *shortcut = gtk_label_new (NULL);
      gtk_label_set_ellipsize (GTK_LABEL (shortcut), PANGO_ELLIPSIZE_END);
      gtk_widget_add_css_class (shortcut, "caption");
      gtk_widget_add_css_class (shortcut, "dim-label");
      gtk_box_append (GTK_BOX (box), shortcut);
      GtkWidget *caption = gtk_label_new (file_commands[i].label);
      gtk_label_set_ellipsize (GTK_LABEL (caption), PANGO_ELLIPSIZE_END);
      gtk_box_append (GTK_BOX (box), caption);
      gtk_button_set_child (GTK_BUTTON (button), box);
      gtk_grid_attach (GTK_GRID (grid), button, i, 0, 1, 1);
    }
  return grid;
}

/* Keep both paths visible when a stacked window is too short for two
 * full listings. Switching panels expands the new source in place. */
static void
arrange_short_pair (CommanderWindow *self)
{
  int height = gtk_widget_get_height (self->panels_paned);
  gboolean compact = self->panels_stacked && height > 0 && height < 435 &&
                     !self->single_panel &&
                     !(self->bottom_maximized && gtk_widget_get_visible (self->bottom_stack));
  if (compact)
    {
      file_panel_set_compact (get_active_panel (self), FALSE);
      file_panel_set_compact (get_other_panel (self), TRUE);
      int position = get_active_panel (self) == self->panel_a ? MAX (0, height - 52) : 52;
      if (gtk_paned_get_position (GTK_PANED (self->panels_paned)) != position)
        gtk_paned_set_position (GTK_PANED (self->panels_paned), position);
    }
  else if (self->compact_pair)
    {
      self->split_initialized = FALSE;
      if (!self->bottom_maximized || !gtk_widget_get_visible (self->bottom_stack))
        {
          file_panel_set_compact (self->panel_a, FALSE);
          file_panel_set_compact (self->panel_b, FALSE);
        }
    }
  self->compact_pair = compact;
}

static void
set_source_panel (CommanderWindow *self, FilePanel *panel)
{
  gboolean changed = self->active_panel != panel;
  self->active_panel = panel;
  if (changed && self->viewer_pane)
    schedule_preview (self);
  if (self->compact_pair && self->bottom_stack)
    arrange_short_pair (self);
  places_set_active (self->places, panel);
  file_panel_set_active (self->panel_a, panel == self->panel_a);
  file_panel_set_active (self->panel_b, panel == self->panel_b);
  update_commands (self);
}

static void
selection_changed (GtkSelectionModel *model, guint pos, guint n, gpointer data)
{
  (void) pos;
  (void) n;
  CommanderWindow *self = data;
  update_commands (self);
  if (model == file_panel_get_selection (get_active_panel (self)))
    schedule_preview (self);
}

static void apply_bottom_maximized (CommanderWindow *self);
static void activate_panel (CommanderWindow *self, FilePanel *panel);
static void on_help_maximize_clicked (GtkButton *button, gpointer user_data);
static void open_shortcuts_dialog (CommanderWindow *self);

static void
on_help_close_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  close_help (COMMANDER_WINDOW (user_data));
}

static void
on_help_maximize_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  toggle_bottom_maximize ((CommanderWindow *) user_data);
}

static void
action_toggle_terminal (GSimpleAction *action, GVariant *parameter,
                        gpointer user_data)
{
  (void) action;
  (void) parameter;
  toggle_active_terminal ((CommanderWindow *) user_data);
}

static void
on_viewer_opened (ViewerPane *pane, CommanderWindow *self)
{
  (void) pane;
  show_bottom (self, "viewer");
}

static gboolean
dock_shows (CommanderWindow *self, const char *name)
{
  return gtk_widget_get_visible (self->bottom_stack) &&
         g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->bottom_stack)), name) == 0;
}

static gboolean
viewer_visible (CommanderWindow *self)
{
  return dock_shows (self, "viewer") && viewer_pane_is_open (self->viewer_pane);
}

static void
cancel_follow (CommanderWindow *self)
{
  g_clear_handle_id (&self->preview_delay, g_source_remove);
  if (self->following)
    viewer_pane_cancel_pending_open (self->viewer_pane);
}

static gboolean
follow_selection (gpointer data)
{
  CommanderWindow *self = data;
  self->preview_delay = 0;
  FilePanel *panel = get_active_panel (self);
  ViewerPane *viewer = self->viewer_pane;
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (self));
  GtkWidget *view = file_panel_get_view (panel);
  if (!self->auto_preview || !gtk_widget_get_mapped (GTK_WIDGET (self)) ||
      adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)) ||
      (focus && focus != view && !gtk_widget_is_ancestor (focus, view)) ||
      dock_shows (self, "help") || dock_shows (self, "terminal") ||
      viewer_pane_is_editable (viewer) || viewer_pane_search_active (viewer))
    return G_SOURCE_REMOVE;

  DirEntry *entry = file_panel_count_selected (panel) == 1
                      ? file_panel_get_first_selected_entry (panel) : NULL;
  if (!entry || dir_entry_is_parent (entry) ||
      g_file_info_get_file_type (dir_entry_get_info (entry)) != G_FILE_TYPE_REGULAR)
    {
      if (self->following && viewer_visible (self))
        viewer_pane_request_close (viewer, GTK_WINDOW (self), FALSE);
      return G_SOURCE_REMOVE;
    }
  GFile *file = dir_entry_get_file (entry);
  GFile *shown = viewer_pane_get_file (viewer);
  if (shown && g_file_equal (shown, file))
    return G_SOURCE_REMOVE;
  if (viewer_pane_follow_selection (viewer, GTK_WINDOW (self), file))
    {
      self->following = TRUE;
      self->preview_panel = panel;
    }
  return G_SOURCE_REMOVE;
}

static void
schedule_preview (CommanderWindow *self)
{
  cancel_follow (self);
  if (self->auto_preview)
    self->preview_delay = g_timeout_add (220, follow_selection, self);
}

static void
preview_preference (GSettings *settings, const char *key, CommanderWindow *self)
{
  self->auto_preview = g_settings_get_boolean (settings, key);
  toggle_state (self, "auto-preview", self->auto_preview);
  if (self->viewer_pane)
    schedule_preview (self);
}

/* Follow the order of the filtered, sorted listing. Only visit regular
 * files, and don't change the folder or filter to find a stale preview. */
static void
step_preview (ViewerPane *pane, int delta, CommanderWindow *self)
{
  FilePanel *panel = self->preview_panel;
  GFile *shown = viewer_pane_get_file (pane);
  if (!panel || !shown || !viewer_visible (self) || viewer_pane_is_editable (pane))
    return;
  DirectoryModel *model = file_panel_get_model (panel);
  int n = directory_model_get_n_entries (model);
  int pos = 0;
  while (pos < n && !g_file_equal (directory_model_get_file_at (model, pos), shown))
    pos++;
  if (pos == n)
    {
      dialogs_toast (GTK_WIDGET (self), "Previewed file is no longer in this listing");
      return;
    }
  for (int i = pos + delta; i >= 0 && i < n; i += delta)
    {
      DirEntry *entry = directory_model_get_entry_at (model, i);
      if (dir_entry_is_parent (entry) ||
          g_file_info_get_file_type (dir_entry_get_info (entry)) != G_FILE_TYPE_REGULAR)
        continue;
      g_autoptr (GFile) file = g_object_ref (dir_entry_get_file (entry));
      if (panel != get_active_panel (self))
        activate_panel (self, panel);
      gtk_selection_model_select_item (file_panel_get_selection (panel), i, TRUE);
      file_panel_scroll_to (panel, i, GTK_LIST_SCROLL_FOCUS);
      commander_window_show_viewer (self, file, FALSE);
      return;
    }
  dialogs_toast (GTK_WIDGET (self), delta < 0 ? "First file" : "Last file");
}

static void
open_selected_entry (CommanderWindow *self, gboolean editable)
{
  FilePanel *panel = get_active_panel (self);
  DirEntry *entry = file_panel_get_first_selected_entry (panel);

  if (entry == NULL)
    {
      file_panel_show_message (panel, "Select a file first");
      return;
    }

  commander_window_show_viewer (self, dir_entry_get_file (entry), editable);
}

static void
action_view (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  open_selected_entry ((CommanderWindow *) user_data, FALSE);
}

static void
action_edit (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  open_selected_entry ((CommanderWindow *) user_data, TRUE);
}

/* Double-click toggles the read-only view of the selected file. */
void
commander_window_toggle_view (CommanderWindow *self, GFile *file)
{
  g_return_if_fail (COMMANDER_IS_WINDOW (self));
  g_return_if_fail (G_IS_FILE (file));

  cancel_follow (self);
  GFile *shown = viewer_pane_get_file (self->viewer_pane);
  if (viewer_visible (self) && shown != NULL &&
      g_file_equal (shown, file))
    {
      viewer_pane_request_close (self->viewer_pane, GTK_WINDOW (self), FALSE);
      return;
    }

  commander_window_show_viewer (self, file, FALSE);
}

/* ------------------------------------------------------------------ */
/* Bottom dock: the full-width terminal / viewer / help area           */
/* ------------------------------------------------------------------ */

/* --- Docked help pane (Markdown) ------------------------------------ */

/* A tiny Markdown subset to Pango markup: #/##/### headings, "- "
   bullets, **bold**, `code`. Everything else is escaped verbatim. */
static char *
md_line_inline (const char *s)
{
  g_autofree char *escaped = g_markup_escape_text (s, -1);
  GString *out = g_string_new (NULL);
  const char *p = escaped;

  while (*p != '\0')
    {
      if (g_str_has_prefix (p, "**"))
        {
          const char *end = strstr (p + 2, "**");
          if (end != NULL)
            {
              /* **@action** tracks the configured panel shortcut. */
              if (p[2] == '@')
                {
                  g_autofree char *action = g_strndup (p + 3, end - (p + 3));
                  g_autofree char *key = commands_shortcut_label (action);
                  g_autofree char *label = g_markup_escape_text (*key ? key : "Unassigned", -1);
                  g_string_append_printf (out, "<b>%s</b>", label);
                }
              else
                g_string_append_printf (out, "<b>%.*s</b>",
                                        (int) (end - (p + 2)), p + 2);
              p = end + 2;
              continue;
            }
        }
      else if (*p == '`')
        {
          const char *end = strchr (p + 1, '`');
          if (end != NULL)
            {
              g_string_append_printf (
                out, "<span font_family=\"monospace\">%.*s</span>",
                (int) (end - (p + 1)), p + 1);
              p = end + 1;
              continue;
            }
        }
      g_string_append_c (out, *p);
      p++;
    }

  return g_string_free (out, FALSE);
}

static char *
md_to_markup (const char *md)
{
  GString *out = g_string_new (NULL);

  for (const char *line = md; *line != '\0'; )
    {
      const char *nl = strchr (line, '\n');
      g_autofree char *text =
        nl != NULL ? g_strndup (line, nl - line) : g_strdup (line);

      if (g_str_has_prefix (text, "### "))
        {
          g_autofree char *body = md_line_inline (text + 4);
          g_string_append_printf (out,
            "<span size=\"small\" weight=\"bold\">%s</span>\n", body);
        }
      else if (g_str_has_prefix (text, "## "))
        {
          g_autofree char *body = md_line_inline (text + 3);
          g_string_append_printf (out,
            "<span size=\"large\" weight=\"bold\">%s</span>\n", body);
        }
      else if (g_str_has_prefix (text, "# "))
        {
          g_autofree char *body = md_line_inline (text + 2);
          g_string_append_printf (out,
            "<span size=\"x-large\" weight=\"bold\">%s</span>\n", body);
        }
      else if (g_str_has_prefix (text, "- "))
        {
          g_autofree char *body = md_line_inline (text + 2);
          g_string_append_printf (out, "  •  %s\n", body);
        }
      else
        {
          g_autofree char *body = md_line_inline (text);
          g_string_append_printf (out, "%s\n", body);
        }

      if (nl == NULL)
        break;
      line = nl + 1;
    }

  return g_string_free (out, FALSE);
}

static const char *help_markdown =
"# Commander\n"
"\n"
"## Files\n"
"- **Enter** — open (a directory navigates)\n"
"- **Double-click** toggles the inline viewer by default. Settings lets you use Enter’s action instead.\n"
"- **@new-file** creates an empty file. **@properties** shows properties and folder sizes.\n"
"- **@copy-path** copies full paths. Right-click for Open With, Duplicate, links and ZIP compression.\n"
"- **@select-pattern** selects by pattern. **@deselect-pattern** clears matching selections.\n"
"- **@rename** rename — **@view** view — **@edit** edit\n"
"- **@copy** copy — **@move** move — **@mkdir** make directory\n"
"- **Delete** or **@delete** — move to Trash\n"
"- **Commands → Transfer center** shows progress, results and destinations.\n"
"- Transfers run in order. Reorder waiting jobs, cancel or pause at the next safe point.\n"
"- Retry a failed file from the center. Check conflicts again before replacing files.\n"
"- In Settings, enable verification to compare staged copies before publication.\n"
"- When replacing a file, choose a backup to keep the previous version beside it.\n"
"- **View → Automatic preview** follows the selected file. **Hex viewer** inspects raw bytes.\n"
"- In **Find files**, open results in a tab. Use **@filter** to narrow results by name or path.\n"
"- Use **Commands → Find duplicate files** to group matching contents. Check each group before deleting.\n"
"- Search and duplicate tabs retain a list of paths for this session. Refresh rechecks those paths.\n"
"- **Operation history** lists the last 32 operations in this window.\n"
"- **@undo** can undo local copies, same-filesystem moves, renames, new\n"
"  folders and supported Trash operations. Copied items go to Trash.\n"
"  Replacements and folder merges cannot be undone.\n"
"- **@mass-rename** — preview batch numbering, find and replace, and case changes.\n"
"- **Commands → Remote connections** opens SFTP, SMB and WebDAV locations.\n"
"- In Compare and sync folders, save profiles to repeat a comparison before copying.\n"
"- **Commands → Disk usage** shows the largest items in the active folder.\n"
"- **File checksums** calculates digests for the selection and checks expected values.\n"
"- **File tags and colors** labels local paths. Filter with **@filter** and tag:blue or tag: for all tags.\n"
"- **View → Git status** adds repository indicators to local folder listings.\n"
"- **Settings → General** imports and exports preferences. For a separate trusted profile,\n"
"  launch commander --config-file FILE. This profile also stores local paths and commands.\n"
"- drag files onto the other panel to copy (**Shift** while dropping\n"
"  to move) — **@clipboard-copy** / **@paste** copy & paste across panels\n"
"\n"
"- **@cut** then **@paste** — move within Commander\n"
"- **Space** — toggle preview, **Left / Right** — previous / next file\n"
"- Drag the divider to resize previews and the editor independently.\n"
"- **@compare-files** — compare two selected files or one file in each panel.\n"
"  With one selection, compare the same name in the other folder.\n"
"- **@sync** — compare folders and review a sync plan before copying.\n"
"- **@archive** or **Enter** — browse an archive. Use the other panel\n"
"  to select files to add or choose the extraction destination.\n"
"\n"
"## Tabs and navigation\n"
"- **@new-tab** — new tab, **@close-tab** — close tab\n"
"- **@reopen-tab** reopens a closed tab. Middle-click a folder to open it in a new tab.\n"
"- Right-click a tab to pin, lock or rename it. Drag a tab to the other panel to move it.\n"
"- **Places** opens devices, bookmarks, recent folders and Trash. Select trashed items to restore them.\n"
"- **File → Workspaces** saves both panels and their tabs. Settings controls startup restoration.\n"
"- **@previous-tab** / **@next-tab** — previous / next tab in this panel\n"
"- **@toggle-bookmark** — add or remove bookmark, **@bookmarks** — browse bookmarks\n"
"- **@search-files** — search this folder and subfolders\n"
"- **@palette** — find a built-in or custom command.\n"
"\n"
"## Panels\n"
"- **View** changes the file layout, toggles the toolbar or shows a single panel.\n"
"- **Link navigation** follows matching subfolders until you leave the pair or switch tabs.\n"
"- **Tab** switches panels. In short windows the destination shows its path.\n"
"- **Ctrl+Tab** jumps between the two shells\n"
"- **Insert** toggle — **@select-all** all — **@unselect-all** none — **@invert-selection** invert\n"
"- **@location** — edit location, **@show-hidden** — show hidden files\n"
"- **@refresh** — refresh, **@undo** — undo the last supported file operation\n"
"- **@filter** — filter the listing; **Escape** clears it\n"
"- **Alt+Up** — parent directory\n"
"\n"
"## Bottom area\n"
"- **@toggle-terminal** — the active panel's terminal (full width)\n"
"- The terminal follows local folder changes when the shell signals a fresh prompt.\n"
"  Otherwise, choose **Copy cd** and paste with **Ctrl+Shift+V** at an empty\n"
"  shell prompt. Review the command and press **Enter** to run it.\n"
"- **@view** / **@edit** — view/edit in the same slot; the last one opened wins\n"
"- The ⛶ button (or a double-click on a pane header) maximizes the\n"
"  bottom area, leaving only the directory lines on top\n"
"- **Ctrl+W** — closes the viewer (asks first); a terminal ends with\n"
"  `exit`, its **X** button, or Quit\n"
"- **Ctrl+F** — find in the focused viewer or terminal\n"
"- **Ctrl+S** — save changes in the focused editor\n"
"\n"
"## Personalization\n"
"- In Settings → Commands, save a program with its arguments.\n"
"  Try `wc -l {files}` to count lines in the selected local files.\n"
"  Run it from Commands, the palette or a shortcut you assign.\n"
"- Panel shortcuts apply to the file listings. The editor and terminal\n"
"  keep their own shortcuts. **Shift+/** shows this guide.\n"
"\n"
"## Window\n"
"- **@settings** — change appearance, file settings and panel shortcuts.\n"
"- **F10** or **Ctrl+Q** — quit — **@help** — this help\n";

static GtkWidget *
build_help_pane (CommanderWindow *self)
{
  GtkWidget *pane = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_set_margin_start (pane, 6);
  gtk_widget_set_margin_end (pane, 6);
  gtk_widget_set_margin_top (pane, 4);
  gtk_widget_set_margin_bottom (pane, 4);

  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *title = gtk_label_new ("Help");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0);
  gtk_widget_add_css_class (title, "heading");
  gtk_widget_set_hexpand (title, TRUE);

  GtkWidget *max_button = gtk_button_new_from_icon_name (
    "view-fullscreen-symbolic");
  gtk_widget_set_tooltip_text (max_button, "Maximize the bottom area");
  gtk_widget_set_valign (max_button, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (max_button, "flat");

  GtkWidget *close_button = gtk_button_new_from_icon_name (
    "window-close-symbolic");
  gtk_widget_set_tooltip_text (close_button, "Close help");
  gtk_widget_set_valign (close_button, GTK_ALIGN_CENTER);
  g_signal_connect (close_button, "clicked",
                    G_CALLBACK (on_help_close_clicked), self);
  g_signal_connect (max_button, "clicked",
                    G_CALLBACK (on_help_maximize_clicked), self);

  gtk_box_append (GTK_BOX (header), title);
  gtk_box_append (GTK_BOX (header), max_button);
  gtk_box_append (GTK_BOX (header), close_button);
  gtk_box_append (GTK_BOX (pane), header);

  GtkWidget *text = gtk_text_view_new ();
  gtk_text_view_set_editable (GTK_TEXT_VIEW (text), FALSE);
  gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (text), FALSE);
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (text), GTK_WRAP_WORD);
  gtk_text_view_set_left_margin (GTK_TEXT_VIEW (text), 12);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (text), 12);
  gtk_text_view_set_top_margin (GTK_TEXT_VIEW (text), 8);
  gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (text), 8);

  self->help_buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (text));

  GtkWidget *scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                  GTK_POLICY_AUTOMATIC,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (scroller, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), text);
  gtk_box_append (GTK_BOX (pane), scroller);

  gtk_widget_set_visible (pane, FALSE);
  return pane;
}

static void
update_owned_highlight (CommanderWindow *self)
{
  /* Highlight the panel that owns the visible terminal. */
  gboolean visible = dock_shows (self, "terminal");
  const char *own_a = visible && file_panel_terminal_visible (self->panel_a)
                        ? "owned-a" : NULL;
  const char *own_b = visible && file_panel_terminal_visible (self->panel_b)
                        ? "owned-b" : NULL;

  if (own_a != NULL) gtk_widget_add_css_class (GTK_WIDGET (self->panel_a), own_a);
  else gtk_widget_remove_css_class (GTK_WIDGET (self->panel_a), "owned-a");
  if (own_b != NULL) gtk_widget_add_css_class (GTK_WIDGET (self->panel_b), own_b);
  else gtk_widget_remove_css_class (GTK_WIDGET (self->panel_b), "owned-b");
}

/* Only the top child of the stack should receive dock shortcuts. */
static void
show_bottom (CommanderWindow *self, const char *which)
{
  if (!g_str_equal (which, "viewer"))
    cancel_follow (self);
  GtkWidget *child =
    gtk_stack_get_child_by_name (GTK_STACK (self->bottom_stack), which);
  if (child != NULL)
    gtk_widget_set_visible (child, TRUE);
  gtk_stack_set_visible_child_name (GTK_STACK (self->bottom_stack), which);
  gtk_widget_set_visible (self->bottom_stack, TRUE);
  update_owned_highlight (self);

  /* The terminal has independent, temporary sizing. */
  if (g_strcmp0 (which, "terminal") == 0 || (self->following && g_str_equal (which, "viewer")))
    self->bottom_maximized = FALSE;   /* in-memory only: never persisted */
  else
    self->bottom_maximized = viewer_visible (self) && viewer_pane_is_editable (self->viewer_pane)
                             ? self->editor_maximized : commander_config_get_pane_maximized ();

  apply_bottom_maximized (self);
}

/* The viewer and terminal may both be open underneath Help. Restore
 * the one the user was using and leave other live panes alone. */
static void
restore_dock (CommanderWindow *self, gboolean prefer_viewer)
{
  gboolean terminal = file_panel_terminal_visible (self->panel_a) ||
                      file_panel_terminal_visible (self->panel_b);
  if (viewer_pane_is_open (self->viewer_pane) && (prefer_viewer || !terminal))
    show_bottom (self, "viewer");
  else if (terminal)
    show_bottom (self, "terminal");
  else
    {
      gtk_widget_set_visible (self->bottom_stack, FALSE);
      self->bottom_maximized = FALSE;
      update_owned_highlight (self);
      apply_bottom_maximized (self);
    }
}

static void
close_help (CommanderWindow *self)
{
  g_autoptr (GtkWidget) focus = g_weak_ref_get (&self->help_focus);
  g_weak_ref_set (&self->help_focus, NULL);
  restore_dock (self, self->help_over_viewer);
  if (focus && gtk_widget_get_root (focus) == GTK_ROOT (self) && gtk_widget_is_visible (focus))
    gtk_widget_grab_focus (focus);
}

/* Applies the bottom area's layout. Maximized (N2): ONE thin row on
   top — the active panel collapsed to its path line; the other panel
   hides entirely (both directory listings side by side would be
   pointless full-screen). The docked terminal leaves both listings
   visible above the split at ~4/5. Otherwise (bottom closed, or the viewer
   un-maximized): both panels normal, ~2/3 split. Shared by the toggle
   and show_bottom, so a freshly opened pane always lands in its
   content's state. */
static void
apply_bottom_maximized (CommanderWindow *self)
{
  gboolean bottom_open = gtk_widget_get_visible (self->bottom_stack);
  gboolean is_terminal =
    bottom_open &&
    g_strcmp0 (gtk_stack_get_visible_child_name (
                 GTK_STACK (self->bottom_stack)), "terminal") == 0;
  gboolean max = self->bottom_maximized && bottom_open;
  const char *dock_actions[] = { "close-pane", "maximize-bottom" };
  for (guint i = 0; i < G_N_ELEMENTS (dock_actions); i++)
    {
      GAction *action = g_action_map_lookup_action (G_ACTION_MAP (self->actions), dock_actions[i]);
      g_simple_action_set_enabled (G_SIMPLE_ACTION (action), bottom_open);
    }
  gtk_widget_set_visible (self->command_bar, !max && !is_terminal);

  if (max || self->single_panel)
    {
      FilePanel *active = get_active_panel (self);
      FilePanel *other = get_other_panel (self);

      file_panel_set_compact (active, max);
      gtk_widget_set_visible (GTK_WIDGET (active), TRUE);
      file_panel_set_compact (other, FALSE);
      gtk_widget_set_visible (GTK_WIDGET (other), FALSE);
    }
  else
    {
      /* Nothing maximized (or the bottom is closed): both panels
         normal and visible — the hidden one must never stay hidden. */
      file_panel_set_compact (self->panel_a, FALSE);
      file_panel_set_compact (self->panel_b, FALSE);
      gtk_widget_set_visible (GTK_WIDGET (self->panel_a), TRUE);
      gtk_widget_set_visible (GTK_WIDGET (self->panel_b), TRUE);
    }

  int height = gtk_widget_get_height (GTK_WIDGET (self));
  self->applying_split = TRUE;
  if (max)
    gtk_paned_set_position (GTK_PANED (self->vpaned), 52);
  else if (viewer_visible (self) && gtk_widget_get_height (self->vpaned) > 0)
    {
      int percent = self->split_percent[viewer_pane_is_editable (self->viewer_pane)];
      gtk_paned_set_position (GTK_PANED (self->vpaned),
                              (gtk_widget_get_height (self->vpaned) * percent + 50) / 100);
    }
  else if (is_terminal)
    {
      /* Measure the actual split, excluding the title and command bars.
       * Reserve space for the terminal header and a few prompt lines. */
      int available = gtk_widget_get_height (self->vpaned);
      int minimum = file_panel_terminal_search_active (get_active_panel (self)) ? 200 : 150;
      gtk_paned_set_position (GTK_PANED (self->vpaned),
                              MAX (52, available - MAX (minimum, available / 5)));
    }
  else if (height > 200)
    gtk_paned_set_position (GTK_PANED (self->vpaned), height * 2 / 3);
  self->applying_split = FALSE;
  self->bottom_sized = !max;
}

static const char *split_keys[] = { "preview-split", "editor-split" };

/* Importing layout preferences should also update the current window.
 * The drag handler updates the cache before writing the setting. */
static void
dock_preference (GSettings *settings, const char *key, CommanderWindow *self)
{
  if (g_str_equal (key, "editor-maximized"))
    {
      self->editor_maximized = g_settings_get_boolean (settings, key);
      return;
    }
  guint mode = g_str_equal (key, split_keys[1]);
  int percent = g_settings_get_int (settings, key);
  if (self->split_percent[mode] == percent)
    return;
  self->split_percent[mode] = percent;
  if (self->bottom_stack && viewer_visible (self) && !self->bottom_maximized &&
      mode == (guint) viewer_pane_is_editable (self->viewer_pane))
    apply_bottom_maximized (self);
}

static void
split_changed (GtkPaned *paned, GParamSpec *spec, CommanderWindow *self)
{
  (void) spec;
  if (self->applying_split || self->bottom_maximized || !viewer_visible (self) ||
      !gtk_widget_get_mapped (GTK_WIDGET (self->viewer_pane)))
    return;
  int height = gtk_widget_get_height (GTK_WIDGET (paned));
  if (height < 200)
    return;
  int percent = CLAMP ((100 * gtk_paned_get_position (paned) + height / 2) / height, 10, 90);
  guint mode = viewer_pane_is_editable (self->viewer_pane);
  if (self->split_percent[mode] == percent)
    return;
  self->split_percent[mode] = percent;
  GSettings *settings = commander_config_settings_for (split_keys[mode]);
  if (settings)
    g_settings_set_int (settings, split_keys[mode], percent);
}

/* Panel switching that keeps the maximized single-panel view coherent:
   while the bottom area is maximized only the active panel shows, so
   activating the other one swaps which panel is visible/compact. The
   window-level key controller drives this for Tab / Ctrl+Tab even
   though the hidden panel can never take focus on its own. */
static void
activate_panel (CommanderWindow *self, FilePanel *panel)
{
  gboolean max = self->bottom_maximized && gtk_widget_get_visible (self->bottom_stack);
  if (panel != get_active_panel (self) && (max || self->single_panel))
    {
      FilePanel *current = get_active_panel (self);
      gtk_widget_set_visible (GTK_WIDGET (current), FALSE);
      gtk_widget_set_visible (GTK_WIDGET (panel), TRUE);
      file_panel_set_compact (current, FALSE);
      file_panel_set_compact (panel, max);
    }

  set_source_panel (self, panel);
  file_panel_focus (panel);
}

static gboolean
activate_destination (FilePanel *panel)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (!COMMANDER_IS_WINDOW (root))
    return FALSE;
  CommanderWindow *self = COMMANDER_WINDOW (root);
  if (self->bottom_maximized && gtk_widget_get_visible (self->bottom_stack))
    {
      self->bottom_maximized = FALSE;
      apply_bottom_maximized (self);
    }
  activate_panel (self, panel);
  return TRUE;
}

void
commander_window_open_folder (FilePanel *panel, GFile *folder)
{
  if (activate_destination (panel))
    {
      file_panel_set_filter_text (panel, "");
      file_panel_navigate (panel, folder);
      file_panel_focus (panel);
    }
}

void
commander_window_reveal (FilePanel *panel, GFile *file)
{
  if (activate_destination (panel))
    file_panel_reveal (panel, file);
}

/* Maximize the bottom area: the panels shrink to their directory
   lines only. Toggling restores the ~2/3 split. The choice persists
   ("pane-maximized", N2) — next start opens in the new state. */
static void
toggle_bottom_maximize (CommanderWindow *self)
{
  if (!gtk_widget_get_visible (self->bottom_stack))
    return;
  self->bottom_maximized = !self->bottom_maximized;
  apply_bottom_maximized (self);
  if (dock_shows (self, "terminal"))
    return; /* Terminal sizing is independent of preview preferences. */
  if (viewer_visible (self) && viewer_pane_is_editable (self->viewer_pane))
    {
      self->editor_maximized = self->bottom_maximized;
      GSettings *settings = commander_config_settings_for ("editor-maximized");
      if (settings)
        g_settings_set_boolean (settings, "editor-maximized", self->editor_maximized);
    }
  else
    commander_config_set_pane_maximized (self->bottom_maximized);
}

static void
on_panel_maximize_requested (FilePanel *panel, gpointer user_data)
{
  (void) panel;
  toggle_bottom_maximize ((CommanderWindow *) user_data);
}

static void
present_panel_terminal (CommanderWindow *self, FilePanel *panel)
{
  set_source_panel (self, panel);

  /* Only one terminal shows at a time; the other shell keeps running. */
  FilePanel *other = panel == self->panel_a ? self->panel_b : self->panel_a;
  file_panel_withdraw_terminal (other);

  file_panel_present_terminal (panel);
  show_bottom (self, "terminal");
  gtk_widget_grab_focus (file_panel_get_terminal (panel));
}

void
commander_window_folder_terminal (FilePanel *panel, GFile *folder)
{
  commander_window_open_folder (panel, folder);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (COMMANDER_IS_WINDOW (root))
    present_panel_terminal (COMMANDER_WINDOW (root), panel);
}

static void
toggle_active_terminal (CommanderWindow *self)
{
  FilePanel *panel = get_active_panel (self);

  if (dock_shows (self, "terminal") && file_panel_terminal_visible (panel))
    {
      file_panel_withdraw_terminal (panel);
      restore_dock (self, TRUE);
      if (!self->bottom_maximized)
        gtk_widget_grab_focus (file_panel_get_view (panel));
    }
  else
    present_panel_terminal (self, panel);
}

/* Ctrl+Tab: cycle between the two panels' terminals (spawning the
   other shell on first visit). */
static void
cycle_terminals (CommanderWindow *self)
{
  FilePanel *other = get_other_panel (self);

  if (!file_panel_has_terminal (self->panel_a) &&
      !file_panel_has_terminal (self->panel_b))
    {
      /* No terminal yet: classic panel swap. */
      activate_panel (self, other);
      return;
    }

  present_panel_terminal (self, other);
}

static void
on_panel_terminal_requested (FilePanel *panel, gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  (void) panel;
  toggle_active_terminal (self);
}

static void
on_panel_terminal_closed (FilePanel *panel, gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  /* A background shell may exit after switching to another terminal,
   * the viewer or Help. Never hide the current pane in that case. */
  gboolean was_active = dock_shows (self, "terminal") &&
                        gtk_widget_get_visible (file_panel_get_terminal_area (panel));
  file_panel_withdraw_terminal (panel);
  if (was_active)
    restore_dock (self, TRUE);
}

static gboolean
subtree_has_focus (GtkWidget *widget)
{
  if (gtk_widget_has_focus (widget))
    return TRUE;
  for (GtkWidget *child = gtk_widget_get_first_child (widget);
       child != NULL; child = gtk_widget_get_next_sibling (child))
    if (subtree_has_focus (child))
      return TRUE;
  return FALSE;
}

/* Terminals end with "exit", the X button, or the app. */
static void
on_viewer_closed (ViewerPane *pane, CommanderWindow *self)
{
  (void) pane;
  cancel_follow (self);
  self->following = FALSE;
  if (!dock_shows (self, "help"))
    {
      restore_dock (self, FALSE);
      if (!gtk_widget_get_visible (self->bottom_stack))
        file_panel_focus (get_active_panel (self));
    }
}

static void
close_viewer_or_tab (CommanderWindow *self, gboolean allow_tab)
{
  FilePanel *panel = get_active_panel (self);

  if (dock_shows (self, "help"))
    {
      close_help (self);
      return;
    }
  if (viewer_visible (self))
    {
      if (viewer_pane_search_active (self->viewer_pane))
        viewer_pane_close_search (self->viewer_pane);
      else
        viewer_pane_request_close (self->viewer_pane, GTK_WINDOW (self), TRUE);
      return;
    }

  if (viewer_pane_cancel_pending_open (self->viewer_pane))
    return;
  if (allow_tab && file_panel_tab_count (panel) > 1)
    file_panel_close_tab (panel);
  else
    file_panel_show_message (panel, "Nothing to close");
}

static void
action_close_pane (GSimpleAction *action, GVariant *parameter,
                   gpointer user_data)
{
  (void) action;
  (void) parameter;
  CommanderWindow *self = COMMANDER_WINDOW (user_data);
  if (dock_shows (self, "terminal"))
    {
      FilePanel *owner = file_panel_terminal_visible (self->panel_a) ? self->panel_a : self->panel_b;
      file_panel_withdraw_terminal (owner);
      restore_dock (self, TRUE);
    }
  else
    close_viewer_or_tab (self, FALSE);
}

static void
action_find (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  CommanderWindow *self = (CommanderWindow *) user_data;
  FilePanel *panel = get_active_panel (self);

  if (viewer_pane_is_open (self->viewer_pane) &&
      viewer_pane_has_focus (self->viewer_pane))
    {
      viewer_pane_open_search (self->viewer_pane);
      return;
    }

  FilePanel *terminals[] = { panel, get_other_panel (self) };
  for (guint i = 0; i < G_N_ELEMENTS (terminals); i++)
    {
      FilePanel *owner = terminals[i];
      if (!file_panel_terminal_visible (owner) ||
          !subtree_has_focus (file_panel_get_terminal_area (owner)))
        continue;

      set_source_panel (self, owner);
      file_panel_terminal_search_open (owner);
      /* The dock can be shorter than its header, Find bar and prompt.
       * Enlarge it only if necessary, preserving larger user splits. */
      GtkPaned *split = GTK_PANED (self->vpaned);
      int height = gtk_widget_get_height (self->vpaned);
      if (height > 0 && gtk_paned_get_position (split) > height - 200)
        gtk_paned_set_position (split, MAX (52, height - 200));
      return;
    }

  file_search_show (panel, get_other_panel (self));
}

static void
action_open (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  file_panel_open_selected (get_active_panel (user_data));
}

/* Menu "Filter  Ctrl+O": focus the active panel's quick filter. The
   key itself is caught by on_global_key (the panel's own controller
   takes it first whenever the panel has focus); this entry exists so
   the menu item has a real action behind it. */
static void
action_filter (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  file_panel_focus_filter (get_active_panel (user_data));
}

static void
action_rename (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  operations_rename_selected (get_active_panel (user_data));
}

static void
action_copy (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  CommanderWindow *self = (CommanderWindow *) user_data;
  operations_copy_selected (get_active_panel (self), get_other_panel (self));
}

static void
action_move (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  CommanderWindow *self = (CommanderWindow *) user_data;
  operations_move_selected (get_active_panel (self), get_other_panel (self));
}

static void
action_mkdir (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  operations_mkdir (get_active_panel (user_data));
}

static void
action_delete (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  operations_delete_selected (get_active_panel (user_data));
}

static void
action_select_all (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  file_panel_select_all (get_active_panel (user_data));
}

static void
action_unselect_all (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  file_panel_unselect_all (get_active_panel (user_data));
}

static void
action_invert_selection (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  file_panel_invert_selection (get_active_panel (user_data));
}

/* Menu "Mass rename  Ctrl+M": the same dialog (and apply path) the
   test hook drives — see mass-rename.h. */
static void
action_mass_rename (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  mass_rename_selected (get_active_panel (user_data));
}

/* Menu "Keyboard shortcuts  Shift+/": the compact overlay on_global_key
   opens; registered as an action so the menu can reach it too. */
static void
action_shortcuts (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  open_shortcuts_dialog ((CommanderWindow *) user_data);
}

/* Menu "Maximize bottom area": the same ⛶ toggle the pane headers and
   the test "maximize" action run (N2 persists the choice). */
static void
action_maximize_bottom (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  toggle_bottom_maximize ((CommanderWindow *) user_data);
}

/* Persists @show_hidden and applies it to both panels' listings.
   Shared by the win.show-hidden action and the settings dialog's
   hidden-files switch. */
static void
apply_show_hidden (CommanderWindow *self, gboolean show_hidden)
{
  commander_config_set_show_hidden (show_hidden);

  /* Keep the menu action's checkmark in sync (setting the same value
     it already holds does not re-emit "change-state"). */
  GAction *action = g_action_map_lookup_action (
    G_ACTION_MAP (self->actions), "show-hidden");
  if (G_IS_SIMPLE_ACTION (action))
    g_simple_action_set_state (G_SIMPLE_ACTION (action),
                               g_variant_new_boolean (show_hidden));

  directory_model_set_show_hidden (file_panel_get_model (self->panel_a),
                                   show_hidden);
  directory_model_set_show_hidden (file_panel_get_model (self->panel_b),
                                   show_hidden);
}

static void
action_show_hidden (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  CommanderWindow *self = (CommanderWindow *) user_data;

  if (parameter != NULL)
    apply_show_hidden (self, g_variant_get_boolean (parameter));
  else
    apply_show_hidden (self, !commander_config_get_show_hidden ());
}

static void
refresh_command_hints (CommanderWindow *self)
{
  toolbar_refresh (self->toolbar);
  command_menu_refresh (self->menu_bar, GTK_MENU_BUTTON (self->hamburger_button));
  g_autofree char *find = commands_hint ("search-files", "Find files in this folder and subfolders");
  g_autofree char *bookmarks = commands_hint ("bookmarks", "Bookmarks");
  g_autofree char *sync = commands_hint ("sync", "Compare and sync folders");
  gtk_widget_set_tooltip_text (self->search_button, find);
  gtk_widget_set_tooltip_text (self->bookmarks_button, bookmarks);
  gtk_widget_set_tooltip_text (self->compare_button, sync);

  for (guint i = 0; i < G_N_ELEMENTS (file_commands); i++)
    {
      GtkWidget *button = self->commands[i];
      GtkWidget *shortcut = gtk_widget_get_first_child (gtk_button_get_child (GTK_BUTTON (button)));
      const char *action = file_commands[i].action + strlen ("win.");
      g_autofree char *key = commands_shortcut_label (action);
      gtk_label_set_text (GTK_LABEL (shortcut), key);
      gtk_widget_set_visible (shortcut, *key != 0);
      g_autofree char *tip = commands_hint (action, file_commands[i].label);
      gtk_widget_set_tooltip_text (button, tip);
      gtk_accessible_update_property (GTK_ACCESSIBLE (button),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
    }
  g_autofree char *markup = md_to_markup (help_markdown);
  GtkTextIter start;
  gtk_text_buffer_set_text (self->help_buffer, "", 0);
  gtk_text_buffer_get_start_iter (self->help_buffer, &start);
  gtk_text_buffer_insert_markup (self->help_buffer, &start, markup, -1);
}

/* The dialog emits "closed" before it can be destroyed, so the
   tracking pointer never dangles. Only the tracked instance clears
   it (a second F9 press while one is open is ignored, so there is
   never more than one). */
static void
on_settings_dialog_closed (GObject *object, gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  if (GTK_WIDGET (object) == GTK_WIDGET (self->settings_dialog))
    {
      g_clear_object (&self->settings_dialog);
      if (gtk_widget_get_mapped (GTK_WIDGET (self)))
        {
          apply_show_hidden (self, commander_config_get_show_hidden ());
          refresh_command_hints (self);
          file_panel_update_shortcuts (self->panel_a);
          file_panel_update_shortcuts (self->panel_b);
          schedule_preview (self);
          update_commands (self);
        }
    }
}

static void
git_preference (GSettings *settings, const char *key, CommanderWindow *self)
{
  toggle_state (self, key, g_settings_get_boolean (settings, key));
}

static void
on_settings_show_hidden (SettingsDialog *dialog, gboolean show_hidden,
                         gpointer user_data)
{
  (void) dialog;
  apply_show_hidden ((CommanderWindow *) user_data, show_hidden);
}

static void
action_settings (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) parameter;
  CommanderWindow *self = (CommanderWindow *) user_data;

  /* One at a time: ignore F9 while the dialog is already open. */
  if (self->settings_dialog != NULL)
    return;

  /* F9: the settings dialog. It writes the switches straight to the
     config; the hidden-files one comes back through the signal below,
     so both panels' listings update immediately. */
  SettingsDialog *dialog = settings_dialog_open (GTK_WINDOW (self));
  if (dialog == NULL)
    return;

  self->settings_dialog = dialog;   /* owned; dropped on "closed" */
  if (action && g_str_equal (g_action_get_name (G_ACTION (action)), "manage-commands"))
    adw_preferences_dialog_set_visible_page_name (ADW_PREFERENCES_DIALOG (dialog), "commands");
  g_signal_connect_object (dialog, "closed",
                           G_CALLBACK (on_settings_dialog_closed), self, 0);
  g_signal_connect_object (dialog, "show-hidden-changed",
                           G_CALLBACK (on_settings_show_hidden), self, 0);
}

static void
action_help (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;

  CommanderWindow *self = (CommanderWindow *) user_data;

  /* F1 toggles the docked help pane in the bottom area. */
  if (dock_shows (self, "help"))
    close_help (self);
  else
    {
      self->help_over_viewer = viewer_visible (self);
      g_weak_ref_set (&self->help_focus, gtk_window_get_focus (GTK_WINDOW (self)));
      show_bottom (self, "help");
    }
}

/* --- Shortcut overlay (Shift+/) --------------------------------------
 * A compact modal rendering the SAME markdown source as the F1 docked
 * help pane, through the same converter — one source of truth. F1 keeps
 * the docked pane; this is the quick "what can I press?" glance. */

/* The presentation drops the dialog when it closes ("closed" fires
   first), so the tracked pointer is only ever cleared, never unreffed. */
static void
on_shortcuts_dialog_closed (GObject *object, gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  if (GTK_WIDGET (object) == GTK_WIDGET (self->shortcuts_dialog))
    self->shortcuts_dialog = NULL;
}

static void
open_shortcuts_dialog (CommanderWindow *self)
{
  /* One at a time: Shift+/ while the overlay is open is ignored. */
  if (self->shortcuts_dialog != NULL)
    return;

  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Keyboard shortcuts");
  adw_dialog_set_content_width (dialog, 560);
  adw_dialog_set_content_height (dialog, 540);

  GtkWidget *text = gtk_label_new (NULL);
  g_autofree char *markup = md_to_markup (help_markdown);
  gtk_label_set_markup (GTK_LABEL (text), markup);
  gtk_label_set_xalign (GTK_LABEL (text), 0.0);
  gtk_label_set_wrap (GTK_LABEL (text), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (text), PANGO_WRAP_WORD_CHAR);
  gtk_widget_set_margin_start (text, 18);
  gtk_widget_set_margin_end (text, 18);
  gtk_widget_set_margin_top (text, 12);
  gtk_widget_set_margin_bottom (text, 12);

  GtkWidget *scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroller),
                                  GTK_POLICY_AUTOMATIC,
                                  GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (scroller, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), text);

  GtkWidget *view = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (view), adw_header_bar_new ());
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (view), scroller);
  adw_dialog_set_child (dialog, view);
  gtk_widget_set_focusable (scroller, TRUE);
  adw_dialog_set_focus (dialog, scroller);

  g_signal_connect (dialog, "closed",
                    G_CALLBACK (on_shortcuts_dialog_closed), self);

  /* present() sinks the floating reference (same contract as the About
     dialog above); until "closed" the presentation owns the dialog. */
  self->shortcuts_dialog = dialog;
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self));
}

static void
action_about (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  CommanderWindow *self = (CommanderWindow *) user_data;

  AdwAboutDialog *about = ADW_ABOUT_DIALOG (adw_about_dialog_new ());
  adw_about_dialog_set_application_name (about, "Commander");
  adw_about_dialog_set_application_icon (about, "moushkov.vladimir.commander");
  adw_about_dialog_set_version (about, PROJECT_VERSION);
  adw_about_dialog_set_website (about, "https://github.com/vladimirmoushkov/commander");
  adw_about_dialog_set_comments (
    about,
    "A dual-pane file manager with a classic console-style interface.");
  adw_about_dialog_set_copyright (about, "\xC2\xA9 2026 Vladimir Moushkov");
  adw_about_dialog_set_license_type (about, GTK_LICENSE_GPL_3_0);

  /* present() sinks the floating reference; the window owns the
     dialog from here on. */
  adw_dialog_present (ADW_DIALOG (about), GTK_WIDGET (self));
}

static void
action_quit (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  gtk_window_close (GTK_WINDOW (user_data));
}

static void
action_undo (GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void) action;
  (void) parameter;
  history_undo (GTK_WINDOW (data));
}

static void
action_history (GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void) action;
  (void) parameter;
  history_show (GTK_WINDOW (data));
}

void
commander_window_open_archive (FilePanel *panel, GFile *file)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (!COMMANDER_IS_WINDOW (root))
    return;
  CommanderWindow *self = COMMANDER_WINDOW (root);
  archives_show_file (panel, panel == self->panel_a ? self->panel_b : self->panel_a, file);
}

static void
compare_selection (CommanderWindow *self)
{
  FilePanel *active = get_active_panel (self);
  FilePanel *other = get_other_panel (self);
  g_autolist (GFile) files = file_panel_get_selected_files (active);
  guint count = g_list_length (files);
  if (count == 2)
    {
      file_compare_show (GTK_WIDGET (self), files->data, files->next->data);
      return;
    }
  if (count != 1 || file_panel_count_selected (other) > 1 || !file_panel_get_location (other))
    {
      dialogs_toast (GTK_WIDGET (self), "Select two files together or one in each panel");
      return;
    }

  DirEntry *entry = file_panel_get_first_selected_entry (other);
  g_autofree char *name = g_file_get_basename (files->data);
  g_autoptr (GFile) peer = entry ? g_object_ref (dir_entry_get_file (entry)) :
                                   g_file_get_child (file_panel_get_location (other), name);
  file_compare_show (GTK_WIDGET (self),
                     active == self->panel_a ? files->data : peer,
                     active == self->panel_a ? peer : files->data);
}

static void
panel_command (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  CommanderWindow *self = COMMANDER_WINDOW (user_data);
  FilePanel *panel = get_active_panel (self);
  const char *name = g_action_get_name (G_ACTION (action));
  if (g_str_equal (name, "custom-command"))
    custom_commands_run (GTK_WINDOW (self), panel, get_other_panel (self),
                         g_variant_get_string (parameter, NULL));
  else if (g_str_equal (name, "sync"))
    folder_sync_show (panel, get_other_panel (self));
  else if (g_str_equal (name, "archive"))
    archives_show (panel, get_other_panel (self));
  else if (g_str_equal (name, "compare-files"))
    compare_selection (self);
  else if (g_str_equal (name, "new-tab"))
    file_panel_new_tab (panel, NULL);
  else if (g_str_equal (name, "close-tab"))
    file_panel_close_tab (panel);
  else if (g_str_equal (name, "next-tab"))
    file_panel_cycle_tab (panel, 1);
  else if (g_str_equal (name, "previous-tab"))
    file_panel_cycle_tab (panel, -1);
  else if (g_str_equal (name, "toggle-bookmark"))
    bookmarks_toggle (panel);
  else if (g_str_equal (name, "bookmarks"))
    bookmarks_show (panel, get_other_panel (self));
  else if (g_str_equal (name, "connections"))
    connections_show(panel);
  else if (g_str_equal (name, "disk-usage"))
    disk_usage_show(panel);
  else if (g_str_equal (name, "checksums"))
    checksums_show(panel);
  else if (g_str_equal (name, "file-tags"))
    file_tags_show(panel);
  else if (g_str_equal (name, "git-status"))
    {
      GSettings *settings = commander_config_settings_for (name);
      if (settings)
        g_settings_set_boolean (settings, name, !g_settings_get_boolean (settings, name));
    }
  else if (g_str_equal (name, "duplicates"))
    duplicates_show (panel);
  else if (g_str_equal (name, "recent-files"))
    file_search_recent (panel, get_other_panel (self));
  else if (g_str_equal (name, "reveal-result"))
    file_panel_reveal_result (panel);
  else if (g_str_equal (name, "hex"))
    {
      DirEntry *entry = file_panel_get_first_selected_entry (panel);
      if (!entry || file_panel_count_selected (panel) != 1)
        file_panel_show_message (panel, "Select one file to inspect");
      else
        {
          cancel_follow (self);
          self->following = FALSE;
          self->preview_panel = panel;
          viewer_pane_show_hex (self->viewer_pane, GTK_WINDOW (self), dir_entry_get_file (entry));
        }
    }
  else if (g_str_equal (name, "auto-preview"))
    {
      GSettings *settings = commander_config_settings_for ("auto-preview");
      if (settings)
        g_settings_set_boolean (settings, name, !self->auto_preview);
      else
        {
          self->auto_preview = !self->auto_preview;
          toggle_state (self, name, self->auto_preview);
          schedule_preview (self);
        }
    }
  else if (g_str_equal (name, "search-files"))
    file_search_show (panel, get_other_panel (self));
  else if (g_str_equal (name, "palette"))
    commands_show (GTK_WINDOW (self), G_ACTION_GROUP (self->actions));
  else if (g_str_equal (name, "cut"))
    file_panel_cut_selection (panel);
  else if (g_str_equal (name, "clipboard-copy"))
    file_panel_copy_selection (panel);
  else if (g_str_equal (name, "paste"))
    file_panel_paste_from_clipboard (panel);
  else if (g_str_equal (name, "refresh"))
    directory_model_reload (file_panel_get_model (panel));
  else if (g_str_equal (name, "location"))
    file_panel_edit_path (panel);
  if (g_str_has_suffix (name, "-tab"))
    update_commands (self);
}

static void
file_command (GSimpleAction *action, GVariant *parameter G_GNUC_UNUSED, gpointer data)
{
  CommanderWindow *self = data;
  file_actions_activate (get_active_panel (self), get_other_panel (self),
                         g_action_get_name (G_ACTION (action)));
}

static void navigation_command (GSimpleAction *action, GVariant *parameter, gpointer data);

static const GActionEntry win_actions[] = {
  { .name = "new-file", .activate = file_command },
  { .name = "properties", .activate = file_command },
  { .name = "folder-size", .activate = file_command },
  { .name = "open-with", .activate = file_command },
  { .name = "duplicate", .activate = file_command },
  { .name = "copy-path", .activate = file_command },
  { .name = "copy-name", .activate = file_command },
  { .name = "symlink", .activate = file_command },
  { .name = "compress", .activate = file_command },
  { .name = "select-pattern", .activate = file_command },
  { .name = "deselect-pattern", .activate = file_command },
  { .name = "open-in-tab", .activate = file_command },
  { .name = "open-in-other", .activate = file_command },
  { .name = "folder-bookmark", .activate = file_command },
  { .name = "folder-terminal", .activate = file_command },
  { .name = "places", .activate = navigation_command, .state = "false" },
  { .name = "trash", .activate = navigation_command },
  { .name = "restore", .activate = navigation_command },
  { .name = "reopen-tab", .activate = navigation_command },
  { .name = "pin-tab", .activate = navigation_command },
  { .name = "lock-tab", .activate = navigation_command },
  { .name = "rename-tab", .activate = navigation_command },
  { .name = "move-tab", .activate = navigation_command },
  { .name = "swap-panels", .activate = navigation_command },
  { .name = "same-folder", .activate = navigation_command },
  { .name = "link-panels", .activate = navigation_command, .state = "false" },
  { .name = "single-panel", .activate = navigation_command, .state = "false" },
  { .name = "transfers", .activate = navigation_command },
  { .name = "workspaces", .activate = navigation_command },
  { .name = "toolbar", .activate = navigation_command, .state = "false" },
  { .name = "customize-toolbar", .activate = navigation_command },
  { .name = "view-details", .activate = navigation_command },
  { .name = "view-compact", .activate = navigation_command },
  { .name = "view-thumbnails", .activate = navigation_command },
  { .name = "sort-name", .activate = navigation_command },
  { .name = "sort-size", .activate = navigation_command },
  { .name = "sort-mtime", .activate = navigation_command },
  { .name = "sort-mode", .activate = navigation_command },
  { .name = "custom-command", .parameter_type = "s", .activate = panel_command },
  { .name = "manage-commands", .activate = action_settings },
  { .name = "sync", .activate = panel_command },
  { .name = "archive", .activate = panel_command },
  { .name = "compare-files", .activate = panel_command },
  { .name = "new-tab", .activate = panel_command },
  { .name = "close-tab", .activate = panel_command },
  { .name = "next-tab", .activate = panel_command },
  { .name = "previous-tab", .activate = panel_command },
  { .name = "toggle-bookmark", .activate = panel_command },
  { .name = "bookmarks", .activate = panel_command },
  { .name = "connections", .activate = panel_command },
  { .name = "disk-usage", .activate = panel_command },
  { .name = "checksums", .activate = panel_command },
  { .name = "file-tags", .activate = panel_command },
  { .name = "git-status", .activate = panel_command, .state = "false" },
  { .name = "duplicates", .activate = panel_command },
  { .name = "recent-files", .activate = panel_command },
  { .name = "reveal-result", .activate = panel_command },
  { .name = "hex", .activate = panel_command },
  { .name = "auto-preview", .activate = panel_command, .state = "false" },
  { .name = "search-files", .activate = panel_command },
  { .name = "palette", .activate = panel_command },
  { .name = "cut", .activate = panel_command },
  { .name = "clipboard-copy", .activate = panel_command },
  { .name = "paste", .activate = panel_command },
  { .name = "refresh", .activate = panel_command },
  { .name = "location", .activate = panel_command },
  { .name = "undo", .activate = action_undo },
  { .name = "history", .activate = action_history },
  { .name = "help", .activate = action_help },
  { .name = "open", .activate = action_open },
  { .name = "rename", .activate = action_rename },
  { .name = "view", .activate = action_view },
  { .name = "edit", .activate = action_edit },
  { .name = "toggle-terminal", .activate = action_toggle_terminal },
  { .name = "close-pane", .activate = action_close_pane },
  { .name = "find", .activate = action_find },
  { .name = "filter", .activate = action_filter },
  { .name = "copy", .activate = action_copy },
  { .name = "move", .activate = action_move },
  { .name = "mkdir", .activate = action_mkdir },
  { .name = "delete", .activate = action_delete },
  { .name = "select-all", .activate = action_select_all },
  { .name = "unselect-all", .activate = action_unselect_all },
  { .name = "invert-selection", .activate = action_invert_selection },
  { .name = "mass-rename", .activate = action_mass_rename },
  { .name = "maximize-bottom", .activate = action_maximize_bottom },
  { .name = "shortcuts", .activate = action_shortcuts },
  { .name = "settings", .activate = action_settings },
  { .name = "about", .activate = action_about },
  { .name = "quit", .activate = action_quit },
};

static void
setup_actions (CommanderWindow *self)
{
  self->actions = g_simple_action_group_new ();

  g_action_map_add_action_entries (G_ACTION_MAP (self->actions),
                                   win_actions, G_N_ELEMENTS (win_actions),
                                   self);

  g_simple_action_set_enabled (G_SIMPLE_ACTION (g_action_map_lookup_action (
    G_ACTION_MAP (self->actions), "undo")), FALSE);

  /* The hidden-files toggle is stateful, so it is added by hand. */
  g_autoptr(GSimpleAction) show_hidden = g_simple_action_new_stateful (
    "show-hidden", NULL,
    g_variant_new_boolean (commander_config_get_show_hidden ()));
  g_signal_connect (show_hidden, "change-state",
                    G_CALLBACK (action_show_hidden), self);
  g_action_map_add_action (G_ACTION_MAP (self->actions),
                           G_ACTION (show_hidden));

  GSettings *settings = commander_config_settings_for ("auto-preview");
  if (settings)
    {
      preview_preference (settings, "auto-preview", self);
      g_signal_connect_object (settings, "changed::auto-preview", G_CALLBACK (preview_preference), self, 0);
    }
  settings = commander_config_settings_for ("git-status");
  enable_command (self, "git-status", settings != NULL);
  if (settings)
    {
      git_preference (settings, "git-status", self);
      g_signal_connect_object (settings, "changed::git-status", G_CALLBACK (git_preference), self, 0);
    }
  gtk_widget_insert_action_group (GTK_WIDGET (self), "win",
                                  G_ACTION_GROUP (self->actions));
}

/* ------------------------------------------------------------------ */
/* Global key handling                                                  */
/* ------------------------------------------------------------------ */

/* Capture-phase handler on the window: the classic bindings (F-keys,
 * Tab, Ctrl+`) must keep working no matter which widget has focus —
 * in particular while the embedded terminal (which eats function keys
 * on its own) or the inline viewer is active. */
static gboolean
on_global_key (GtkEventControllerKey *controller, guint keyval,
               guint keycode, GdkModifierType state, gpointer user_data)
{
  (void) controller;
  (void) keycode;

  CommanderWindow *self = (CommanderWindow *) user_data;

  gboolean ctrl = (state & GDK_CONTROL_MASK) != 0;
  gboolean shift = (state & GDK_SHIFT_MASK) != 0;

  /* The modal owns Tab and scrolling. Keep panel shortcuts out of it. */
  if (self->shortcuts_dialog != NULL)
    {
      if (keyval != GDK_KEY_Escape)
        return FALSE;
      adw_dialog_force_close (ADW_DIALOG (self->shortcuts_dialog));
      return TRUE;
    }

  if (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)))
    return FALSE;

  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (self));
  if (focus && gtk_widget_get_ancestor (focus, GTK_TYPE_POPOVER))
    return FALSE;

  if (transfer_center_has_focus ())
    {
      if (keyval != GDK_KEY_Escape)
        return FALSE;
      transfer_center_hide ();
      file_panel_focus (get_active_panel (self));
      return TRUE;
    }

  if (subtree_has_focus (self->places))
    {
      if (keyval != GDK_KEY_Escape)
        return FALSE;
      adw_overlay_split_view_set_show_sidebar (self->split, FALSE);
      file_panel_focus (get_active_panel (self));
      return TRUE;
    }

  /* Shift+/ ("?") opens the compact shortcut overlay; F1 keeps the
     docked help pane. Never steal a "?" the user is typing (path/filter
     entries, the viewer editor) or one meant for the terminal. */
  if (shift && !ctrl && keyval == GDK_KEY_question)
    {
      gboolean typing = (focus != NULL && GTK_IS_EDITABLE (focus)) ||
                        viewer_pane_has_focus (self->viewer_pane);

      if (!typing)
        {
          typing =
            (file_panel_terminal_visible (self->panel_a) &&
             subtree_has_focus (file_panel_get_terminal (self->panel_a))) ||
            (file_panel_terminal_visible (self->panel_b) &&
             subtree_has_focus (file_panel_get_terminal (self->panel_b)));
        }

      if (!typing)
        {
          open_shortcuts_dialog (self);
          return TRUE;
        }
    }

  /* While the address slot is in edit mode (its entry has focus), the
     keys below that collide with text editing must reach the entry
     instead: the branch guards consult this flag. */
  gboolean typing_path =
      file_panel_path_editing (self->panel_a) ||
      file_panel_path_editing (self->panel_b);

  gboolean in_terminal = dock_shows (self, "terminal") &&
    (subtree_has_focus (file_panel_get_terminal_area (self->panel_a)) ||
     subtree_has_focus (file_panel_get_terminal_area (self->panel_b)));
  gboolean typing = typing_path || GTK_IS_EDITABLE (focus) || in_terminal ||
                    viewer_pane_has_focus (self->viewer_pane);
  gboolean plain = !(state & (GDK_ALT_MASK | GDK_SUPER_MASK | GDK_META_MASK));
  /* Dispatch overrides before any fixed defaults or widget bindings.
   * A removed default must also stop here, even if its key is now free. */
  if (!typing && commands_dispatch (G_ACTION_GROUP (self->actions), keyval, state))
    return TRUE;
  if (ctrl && !shift && plain && keyval == GDK_KEY_q)
    {
      action_quit (NULL, NULL, self);
      return TRUE;
    }
  if (!typing && plain && !ctrl && shift && keyval == GDK_KEY_F3)
    {
      compare_selection (self);
      return TRUE;
    }
  if (plain && !ctrl && !shift && (keyval == GDK_KEY_Left || keyval == GDK_KEY_Right) &&
      viewer_visible (self) && !viewer_pane_is_editable (self->viewer_pane) &&
      !viewer_pane_search_active (self->viewer_pane) &&
      (viewer_pane_has_focus (self->viewer_pane) || self->bottom_maximized ||
       (get_active_panel (self) == self->preview_panel &&
        subtree_has_focus (file_panel_get_view (self->preview_panel)))) &&
      !GTK_IS_EDITABLE (focus))
    {
      step_preview (self->viewer_pane, keyval == GDK_KEY_Left ? -1 : 1, self);
      return TRUE;
    }
  gboolean tab_key = keyval == GDK_KEY_t || keyval == GDK_KEY_Page_Up ||
                     keyval == GDK_KEY_Page_Down;
  gboolean in_filter = !typing_path && GTK_IS_EDITABLE (focus) &&
                       gtk_widget_is_ancestor (focus, GTK_WIDGET (get_active_panel (self)));
  if (ctrl && plain && (!typing || (in_filter && tab_key && !shift)))
    {
      const char *command = commands_lookup (keyval, shift);
      if (command)
        {
          g_action_group_activate_action (G_ACTION_GROUP (self->actions), command, NULL);
          return TRUE;
        }
    }

  if (!typing && plain && !shift)
    {
      FilePanel *panel = get_active_panel (self);
      if (!ctrl && keyval == GDK_KEY_space &&
          subtree_has_focus (file_panel_get_view (panel)))
        {
          DirEntry *entry = file_panel_get_first_selected_entry (panel);
          if (entry && !dir_entry_is_parent (entry) &&
              g_file_info_get_file_type (dir_entry_get_info (entry)) != G_FILE_TYPE_DIRECTORY)
            {
              commander_window_toggle_view (self, dir_entry_get_file (entry));
              return TRUE;
            }
        }
      if (ctrl && keyval == GDK_KEY_h)
        { apply_show_hidden (self, !commander_config_get_show_hidden ()); return TRUE; }
      if (ctrl && keyval == GDK_KEY_z)
        { history_undo (GTK_WINDOW (self)); return TRUE; }
      if (ctrl && keyval == GDK_KEY_m)
        { mass_rename_selected (panel); return TRUE; }
      if (!ctrl && keyval == GDK_KEY_Delete)
        { operations_delete_selected (panel); return TRUE; }
    }

  /* Ctrl+` toggles the active panel's docked terminal. */
  if (plain && ctrl && !shift && keyval == GDK_KEY_grave)
    {
      toggle_active_terminal (self);
      return TRUE;
    }

  /* A viewer or a pending preview takes precedence over a folder tab.
   * Leave Ctrl+W to text inputs and shells when the viewer is closed. */
  if (keyval == GDK_KEY_w && !shift && ((ctrl && plain) ||
      ((state & GDK_SUPER_MASK) != 0 && !ctrl)))
    {
      if (ctrl && typing && !(viewer_visible (self) && viewer_pane_has_focus (self->viewer_pane)))
        return FALSE;
      close_viewer_or_tab (self, ctrl && !typing);
      return TRUE;
    }

  /* Ctrl+F opens find in the focused terminal/viewer (never while the
     address is being edited — that would pull focus out of the entry). */
  if (!typing_path && ctrl && plain && !shift && keyval == GDK_KEY_f)
    {
      action_find (NULL, NULL, self);
      return TRUE;
    }

  if (!typing && ctrl && plain && !shift && keyval == GDK_KEY_o)
    {
      file_panel_focus_filter (get_active_panel (self));
      return TRUE;
    }

  /* Ctrl+Tab: cycle the docked terminals; plain panel swap when no
     terminal exists yet. (Not while editing the address.) */
  if (plain && !typing_path && ctrl && keyval == GDK_KEY_Tab)
    {
      cycle_terminals (self);
      return TRUE;
    }

  /* Leaving the address with Tab cancels the draft and switches panes.
     Other text fields keep their normal focus traversal. */
  if (plain && (!typing || typing_path) && !ctrl && !shift && keyval == GDK_KEY_Tab)
    {
      /* activate_panel(), not a bare focus: while maximized the other
         panel is hidden and must become the visible one (N2). */
      activate_panel (self, get_other_panel (self));
      return TRUE;
    }

  /* Escape: first close an open find bar, then the viewer pane. While
     the address is edited, Escape belongs to the entry (it cancels the
     edit there). */
  if (!typing_path && keyval == GDK_KEY_Escape)
    {
      if (dock_shows (self, "help") && !GTK_IS_EDITABLE (focus))
        {
          close_help (self);
          return TRUE;
        }
      if (viewer_visible (self) && viewer_pane_search_active (self->viewer_pane))
        {
          viewer_pane_close_search (self->viewer_pane);
          return TRUE;
        }
      if (in_terminal)
        {
          FilePanel *owner = file_panel_terminal_visible (self->panel_a) ? self->panel_a : self->panel_b;
          if (!file_panel_terminal_search_active (owner))
            return FALSE;
          file_panel_terminal_search_close (owner);
          return TRUE;
        }
      FilePanel *panel = get_active_panel (self);

      /* Active quick filter: clear it. (The filter entry consumes
         Escape itself when it has focus; this is the fallback.) */
      if (file_panel_filter_active (panel))
        {
          file_panel_set_filter_text (panel, "");
          return TRUE;
        }

      if (self->preview_delay)
        {
          cancel_follow (self);
          if (!viewer_visible (self))
            return TRUE;
        }
      if (viewer_visible (self))
        {
          viewer_pane_request_close (self->viewer_pane, GTK_WINDOW (self), FALSE);
          return TRUE;
        }
      if (viewer_pane_cancel_pending_open (self->viewer_pane))
        return TRUE;
    }

  /* Alt+Left / Alt+Right: the active panel's back/forward history (U1).
     Must sit ABOVE the composed-shortcut bail-out below — Alt would
     otherwise swallow it. The can_go_* guards keep a dead end a no-op
     (and let the key fall through to the bail-out). Skipped while the
     address is edited: navigating under the open entry would be rude. */
  if (!typing && (state & gtk_accelerator_get_default_mod_mask ()) == GDK_ALT_MASK)
    {
      FilePanel *panel = get_active_panel (self);
      if (keyval == GDK_KEY_Left && file_panel_can_go_back (panel))
        {
          file_panel_history_back (panel);
          return TRUE;
        }
      if (keyval == GDK_KEY_Right && file_panel_can_go_forward (panel))
        {
          file_panel_history_forward (panel);
          return TRUE;
        }
    }

  /* Never hijack composed shortcuts. */
  if ((state & (GDK_ALT_MASK | GDK_SUPER_MASK | GDK_HYPER_MASK |
                GDK_META_MASK)) != 0)
    return FALSE;

  const char *action = NULL;
  switch (ctrl || shift ? 0 : keyval)
    {
    case GDK_KEY_F1:  action = "help";   break;
    case GDK_KEY_F2:  action = "rename"; break;
    case GDK_KEY_F3:  action = "view";   break;
    case GDK_KEY_F4:  action = "edit";   break;
    case GDK_KEY_F5:  action = "copy";   break;
    case GDK_KEY_F6:  action = "move";   break;
    case GDK_KEY_F7:  action = "mkdir";  break;
    case GDK_KEY_F8:  action = "delete"; break;
    case GDK_KEY_F9:  action = "settings"; break;
    case GDK_KEY_F10: action = "quit";   break;
    default: break;
    }

  if (action != NULL)
    {
      g_action_group_activate_action (G_ACTION_GROUP (self->actions),
                                      action, NULL);
      return TRUE;
    }

  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Active-panel tracking                                                */
/* ------------------------------------------------------------------ */

static void
on_view_focus_enter (GtkEventControllerFocus *controller, gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  GtkWidget *view =
    gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (controller));

  set_source_panel (self, FILE_PANEL (view));
}

static void
panel_pressed (GtkGestureClick *click, int count, double x, double y, gpointer data)
{
  (void) count;
  CommanderWindow *self = data;
  GtkWidget *panel = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (click));
  /* Empty listing space doesn't take focus. Without an explicit handoff
   * the old address can still receive keys after the source pane changes. */
  if (file_panel_path_editing (self->panel_a) || file_panel_path_editing (self->panel_b))
    {
      GtkWidget *hit = gtk_widget_pick (panel, x, y, GTK_PICK_DEFAULT);
      if (!hit || !gtk_widget_get_ancestor (hit, GTK_TYPE_ENTRY))
        gtk_widget_grab_focus (file_panel_get_view (FILE_PANEL (panel)));
    }
  set_source_panel (self, FILE_PANEL (panel));
}

static void
setup_panel_interactions (CommanderWindow *self)
{
  FilePanel *panels[] = { self->panel_a, self->panel_b };
  for (guint i = 0; i < G_N_ELEMENTS (panels); i++)
    {
      GtkEventController *focus = gtk_event_controller_focus_new ();
      g_signal_connect (focus, "enter", G_CALLBACK (on_view_focus_enter), self);
      gtk_widget_add_controller (GTK_WIDGET (panels[i]), focus);
      GtkGesture *press = gtk_gesture_click_new ();
      gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (press), 0);
      gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (press),
                                                  GTK_PHASE_CAPTURE);
      g_signal_connect (press, "pressed", G_CALLBACK (panel_pressed), self);
      gtk_widget_add_controller (GTK_WIDGET (panels[i]), GTK_EVENT_CONTROLLER (press));
      g_signal_connect_object (file_panel_get_selection (panels[i]), "selection-changed",
                               G_CALLBACK (selection_changed), self, 0);
    }
  set_source_panel (self, self->panel_a);

  /* Window-wide keys: F1–F10, Tab / Ctrl+Tab panel swap, Ctrl+`
     terminal toggle, Escape closes the viewer. Capture phase so no
     widget (VTE in particular) can swallow them first. */
  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect (keys, "key-pressed",
                    G_CALLBACK (on_global_key), self);
  gtk_widget_add_controller (GTK_WIDGET (self), keys);
}

/* ------------------------------------------------------------------ */
/* Adaptive panel layout (M4)                                          */
/*                                                                     */
/* Two side-by-side panels squeeze below ~700 px. GtkPaned has no      */
/* orientation setter in this GTK's headers, but the "orientation"     */
/* property is read/write (probed: flipping it relayouts the children  */
/* and GtkPaned re-clamps the position on the new axis), so the fix    */
/* is a property flip — no reparenting. GtkWidget exposes no width     */
/* property and GTK4 has no size-allocate signal, so the width is      */
/* polled from the layout tick instead of reacting to a signal.        */
/* ------------------------------------------------------------------ */

#define MENU_BELOW 880    /* collapse the header before it limits window resizing */
#define STACK_BELOW 700   /* stack the panels under this window width */
#define UNSTACK_ABOVE 740 /* ... and side-by-side again above this one
                           * (hysteresis: no thrash while resizing
                           * around the threshold) */

/* The single place the panels flip between side-by-side and stacked.
   Shared by the width check below and the headless "stack" test hook
   (the hook flips deterministically whatever width the WM-less Xvfb
   maps, and its lock holds the state against the width check). */
static void
set_panels_stacked (CommanderWindow *self, gboolean stacked)
{
  if (self->panels_stacked == stacked)
    return;   /* never fight the user's handle position twice */

  self->panels_stacked = stacked;
  g_object_set (self->panels_paned, "orientation",
                stacked ? GTK_ORIENTATION_VERTICAL
                        : GTK_ORIENTATION_HORIZONTAL, NULL);

  /* Wait for GTK to allocate the new axis before applying the saved ratio. */
  self->split_initialized = FALSE;
}

static void
update_panels_layout (CommanderWindow *self)
{
  int width = gtk_widget_get_width (GTK_WIDGET (self));
  if (width < 10)
    return;   /* not allocated yet */

  adw_overlay_split_view_set_collapsed (self->split, width < 960);
  int available = gtk_widget_get_width (self->panels_paned);
  int axis = self->panels_stacked ? gtk_widget_get_height (self->panels_paned) : available;
  arrange_short_pair (self);
  if (!self->split_initialized && axis > 100 && !self->single_panel && !self->compact_pair)
    {
      gtk_paned_set_position (GTK_PANED (self->panels_paned), axis * self->panel_percent / 100);
      self->split_initialized = TRUE;
    }
  else if (!self->compact_pair && axis > 100 && gtk_widget_get_mapped (GTK_WIDGET (self->panel_a)) &&
           gtk_widget_get_mapped (GTK_WIDGET (self->panel_b)))
    {
      int pos = gtk_paned_get_position (GTK_PANED (self->panels_paned));
      self->panel_percent = CLAMP ((100 * pos + axis / 2) / axis, 10, 90);
    }
  file_panel_update_layout (self->panel_a);
  file_panel_update_layout (self->panel_b);
  const char *label = history_undo_label (GTK_WINDOW (self));
  g_simple_action_set_enabled (G_SIMPLE_ACTION (g_action_map_lookup_action (
    G_ACTION_MAP (self->actions), "undo")), label != NULL);
  g_autofree char *undo = label ? g_strdup_printf ("Undo %s", label) : NULL;
  g_autofree char *tip = undo ? commands_hint ("undo", undo) :
                              g_strdup ("No file operation available to undo");
  if (g_strcmp0 (tip, gtk_widget_get_tooltip_text (self->undo_button)))
    gtk_widget_set_tooltip_text (self->undo_button, tip);
  update_commands (self);

  /* N1: wide windows show the classic menu bar; narrow ones fall back
     to the single ☰ Main Menu button (the same win.* actions). Runs
     before the stack-test lock: the menu swap is real layout, not
     test state. */
  gboolean narrow = width < MENU_BELOW || !self->menu_bar;
  gtk_widget_set_visible (self->undo_button, width >= 455);
  gtk_widget_set_visible (self->bookmarks_button, width >= 410);
  gtk_widget_set_visible (self->compare_button, width >= 1050);
  if (self->menu_bar != NULL &&
      gtk_widget_get_visible (self->menu_bar) == narrow)
    gtk_widget_set_visible (self->menu_bar, !narrow);
  if (self->hamburger_button != NULL &&
      gtk_widget_get_visible (self->hamburger_button) != narrow)
    gtk_widget_set_visible (self->hamburger_button, narrow);

  /* The test toggle forces the layout independently of the display. */
  if (self->stack_test_locked || available < 10)
    return;

  /* Hysteresis: stack below STACK_BELOW, side-by-side again only
     above UNSTACK_ABOVE — no thrash while resizing around the mark. */
  gboolean want_stacked =
    self->panels_stacked ? available < UNSTACK_ABOVE : available < STACK_BELOW;
  /* A short screen with an open dock has room for two narrow columns
   * above it, but cannot fit three usable vertical panes. */
  if (available >= 595 && gtk_widget_get_height (GTK_WIDGET (self)) < 645 &&
      gtk_widget_get_visible (self->bottom_stack))
    want_stacked = FALSE;
  if (want_stacked != self->panels_stacked)
    set_panels_stacked (self, want_stacked);
}

/* ------------------------------------------------------------------ */
/* Last-directory persistence (P1)                                     */
/*                                                                     */
/* Each panel's current directory goes to the config's "last-dir-a/b"  */
/* keys whenever it changes (the tick compares before writing, so a    */
/* steady state costs two string compares), and comes back at startup  */
/* while the directory still exists. The size/geometry memory below is */
/* untouched.                                                          */
/* ------------------------------------------------------------------ */

/* Borrowed GFile from the model; NULL before the first navigate. */
static char *
panel_current_dir (FilePanel *panel)
{
  GFile *location = file_panel_get_location (panel);
  return location != NULL ? g_strdup (g_file_peek_path (location)) : NULL;
}

static void
save_last_dirs (CommanderWindow *self)
{
  g_autofree char *dir_a = panel_current_dir (self->panel_a);
  g_autofree char *dir_b = panel_current_dir (self->panel_b);

  if (dir_a != NULL && g_strcmp0 (dir_a, self->saved_dir_a) != 0)
    {
      commander_config_set_last_dir_a (dir_a);
      g_free (self->saved_dir_a);
      self->saved_dir_a = g_strdup (dir_a);
    }

  if (dir_b != NULL && g_strcmp0 (dir_b, self->saved_dir_b) != 0)
    {
      commander_config_set_last_dir_b (dir_b);
      g_free (self->saved_dir_b);
      self->saved_dir_b = g_strdup (dir_b);
    }
}

/* @saved when it still names an existing directory, else @home. The
   returned GFile is either @home itself (borrowed) or a new reference. */
static GFile *
restore_or_home (const char *saved, GFile *home)
{
  if (saved == NULL || *saved == '\0')
    return home;

  g_autoptr (GFile) file = g_file_new_for_path (saved);
  g_autoptr (GFileInfo) info = g_file_query_info (
    file, "standard::type", G_FILE_QUERY_INFO_NONE, NULL, NULL);

  if (info != NULL &&
      g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    return g_object_ref (file);

  return home;
}

static gboolean
on_layout_tick (gpointer user_data)
{
  CommanderWindow *self = COMMANDER_WINDOW (user_data);
  transfer_center_resize (gtk_widget_get_height (GTK_WIDGET (self)));

  update_panels_layout (self);
  save_last_dirs (self);

  return self->layout_tick != 0 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Window geometry persistence                                         */
/* ------------------------------------------------------------------ */

/* The GSettings schema is optional (it is not always installed), so the
 * window geometry lives in a plain key file under the user config dir. */
static char *
window_state_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "commander",
                           "window-state", NULL);
}

/* NOTE: GTK4 has no window position/move API (the compositor places
 * windows), and this GTK build lacks gtk_window_get_size() too — so
 * only the SIZE is remembered, via the window widget's allocation. */

static void
window_state_save (CommanderWindow *self)
{
  /* Never bake a maximized/fullscreen size in as the "normal" one. */
  if (gtk_window_is_maximized (GTK_WINDOW (self)) ||
      gtk_window_is_fullscreen (GTK_WINDOW (self)))
    return;

  /* Window defaults include the client-side frame. Saving the content
   * allocation instead shrinks the normal size on every restart. */
  int width, height;
  gtk_window_get_default_size (GTK_WINDOW (self), &width, &height);
  if (width < 100 || height < 100)
    return;

  GKeyFile *kf = g_key_file_new ();
  g_key_file_set_integer (kf, "window", "width", width);
  g_key_file_set_integer (kf, "window", "height", height);

  g_autofree char *path = window_state_path ();
  g_autofree char *dir = g_path_get_dirname (path);
  g_mkdir_with_parents (dir, 0755);

  g_autofree char *data = g_key_file_to_data (kf, NULL, NULL);
  g_file_set_contents (path, data, (gssize) strlen (data), NULL);

  g_key_file_unref (kf);
}

static void
window_state_restore (CommanderWindow *self)
{
  g_autofree char *path = window_state_path ();
  g_autoptr(GKeyFile) kf = g_key_file_new ();
  GError *error = NULL;

  if (g_key_file_load_from_file (kf, path, G_KEY_FILE_NONE, &error))
    {
      gint width = g_key_file_get_integer (kf, "window", "width", NULL);
      gint height = g_key_file_get_integer (kf, "window", "height", NULL);

      if (width >= 100 && height >= 100)
        {
          gtk_window_set_default_size (GTK_WINDOW (self), width, height);
          return;
        }
    }

  /* Leave room for both listings on a typical desktop. */
  GdkDisplay *display = gtk_widget_get_display (GTK_WIDGET (self));
  GdkMonitor *monitor = NULL;
  if (display != NULL)
    {
      GListModel *monitors = gdk_display_get_monitors (display);
      if (g_list_model_get_n_items (monitors) > 0)
        monitor = g_list_model_get_item (monitors, 0);
    }

  if (monitor != NULL)
    {
      GdkRectangle geo;
      gdk_monitor_get_geometry (monitor, &geo);
      gtk_window_set_default_size (GTK_WINDOW (self),
                                   MIN (1200, geo.width * 9 / 10), MIN (820, geo.height * 9 / 10));
      g_object_unref (monitor);
    }
  else
    {
      gtk_window_set_default_size (GTK_WINDOW (self), 1100, 700);
    }
}

static gboolean
on_geometry_tick (gpointer user_data)
{
  CommanderWindow *self = COMMANDER_WINDOW (user_data);

  /* Size the initial split once the window has been mapped. */
  if (!self->bottom_sized)
    {
      int height = gtk_widget_get_height (GTK_WIDGET (self));
      if (height > 200)
        {
          /* N2: a bottom area already open (fast test runs open the
             viewer long before this first tick) keeps its maximized
             squeeze instead of being stretched back to ~2/3. */
          gtk_paned_set_position (GTK_PANED (self->vpaned),
            self->bottom_maximized &&
              gtk_widget_get_visible (self->bottom_stack)
              ? 52 : height * 2 / 3);
          self->bottom_sized = TRUE;
        }


    }

  window_state_save (self);
  return self->geo_tick != 0 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void
toggle_state (CommanderWindow *self, const char *name, gboolean active)
{
  GAction *action = g_action_map_lookup_action (G_ACTION_MAP (self->actions), name);
  g_simple_action_set_state (G_SIMPLE_ACTION (action), g_variant_new_boolean (active));
}

static void
places_visibility (AdwOverlaySplitView *split, GParamSpec *pspec G_GNUC_UNUSED,
                   CommanderWindow *self)
{
  toggle_state (self, "places", adw_overlay_split_view_get_show_sidebar (split));
}

static void
set_linked (CommanderWindow *self, gboolean enable)
{
  self->link_serial++;
  g_clear_object (&self->link_roots[0]);
  g_clear_object (&self->link_roots[1]);
  if (enable && file_panel_get_location (self->panel_a) && file_panel_get_location (self->panel_b))
    {
      self->link_roots[0] = g_object_ref (file_panel_get_location (self->panel_a));
      self->link_roots[1] = g_object_ref (file_panel_get_location (self->panel_b));
    }
  gboolean linked = self->link_roots[0] != NULL;
  toggle_state (self, "link-panels", linked);
  gtk_widget_set_visible (self->link_indicator, linked);
}

static void
tab_changed (FilePanel *panel G_GNUC_UNUSED, CommanderWindow *self)
{
  if (self->link_roots[0])
    set_linked (self, FALSE);
  update_commands (self);
  schedule_preview (self);
}

typedef struct
{
  GWeakRef window;
  guint serial;
  gboolean target_b;
} PeerLookup;

static void folder_changed (FilePanel *panel, CommanderWindow *self);

static void
on_peer_ready (GObject *object, GAsyncResult *result, gpointer data)
{
  PeerLookup *lookup = data;
  g_autoptr (CommanderWindow) self = g_weak_ref_get (&lookup->window);
  g_weak_ref_clear (&lookup->window);
  g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (object), result, NULL);
  if (self && self->link_serial == lookup->serial && gtk_widget_get_mapped (GTK_WIDGET (self)))
    {
      FilePanel *other = lookup->target_b ? self->panel_b : self->panel_a;
      if (info && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY &&
          !file_panel_tab_locked (other))
        {
          g_signal_handlers_block_by_func (other, folder_changed, self);
          file_panel_navigate (other, G_FILE (object));
          g_signal_handlers_unblock_by_func (other, folder_changed, self);
        }
      else
        {
          set_linked (self, FALSE);
          dialogs_toast (GTK_WIDGET (self), "Navigation unlinked. The other folder is unavailable or locked.");
        }
    }
  g_free (lookup);
}

static void
folder_changed (FilePanel *panel, CommanderWindow *self)
{
  if (adw_overlay_split_view_get_collapsed (self->split))
    adw_overlay_split_view_set_show_sidebar (self->split, FALSE);
  if (!self->link_roots[0])
    return;
  int i = panel == self->panel_b;
  GFile *folder = file_panel_get_location (panel);
  g_autofree char *path = g_file_get_relative_path (self->link_roots[i], folder);
  if (!path && !g_file_equal (self->link_roots[i], folder))
    {
      set_linked (self, FALSE);
      dialogs_toast (GTK_WIDGET (self), "Navigation unlinked outside the paired folders.");
      return;
    }
  g_autoptr (GFile) peer = path ? g_file_resolve_relative_path (self->link_roots[1-i], path)
                                : g_object_ref (self->link_roots[1-i]);
  PeerLookup *lookup = g_new0 (PeerLookup, 1);
  lookup->serial = ++self->link_serial;
  lookup->target_b = !i;
  g_weak_ref_init (&lookup->window, self);
  g_file_query_info_async (peer, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, NULL, on_peer_ready, lookup);
}

static void
set_view (CommanderWindow *self, FileView mode)
{
  if (self->view_mode == mode)
    return;
  self->view_mode = mode;
  file_grid_apply (self->panel_a, mode);
  file_grid_apply (self->panel_b, mode);
}

static GVariant *
snapshot_layout (CommanderWindow *self)
{
  g_autoptr (GVariant) a = file_panel_snapshot (self->panel_a);
  g_autoptr (GVariant) b = file_panel_snapshot (self->panel_b);
  if (!a || !b)
    return NULL;

  GVariantDict dict;
  g_variant_dict_init (&dict, NULL);
  g_variant_dict_insert_value (&dict, "left", a);
  g_variant_dict_insert_value (&dict, "right", b);
  g_variant_dict_insert (&dict, "active-right", "b", get_active_panel (self) == self->panel_b);
  g_variant_dict_insert (&dict, "single", "b", self->single_panel);
  g_variant_dict_insert (&dict, "view", "u", self->view_mode);
  g_variant_dict_insert (&dict, "percent", "u", self->panel_percent);
  g_variant_dict_insert (&dict, "places", "b", adw_overlay_split_view_get_show_sidebar (self->split));
  g_variant_dict_insert (&dict, "toolbar", "b", gtk_widget_get_visible (self->toolbar));
  return g_variant_ref_sink (g_variant_dict_end (&dict));
}

/* Persists the last directories on the way out. This MUST hang on
   "close-request", not on "destroy": by the time "destroy" runs the
   window's dispose has already freed the child widgets — the panels —
   and save_last_dirs() would read them through a dangling pointer
   (ASan caught exactly that). close-request fires while everything is
   still alive, for both the Quit action and a window-manager close. */
static void
save_session (CommanderWindow *self)
{
  save_last_dirs (self);
  window_state_save (self);
  g_autoptr (GVariant) state = snapshot_layout (self);
  workspaces_save_session (state);
}

static void
restore_layout (GtkWindow *window, GVariant *state)
{
  CommanderWindow *self = COMMANDER_WINDOW (window);
  if (!g_variant_is_of_type (state, G_VARIANT_TYPE_VARDICT))
    {
      dialogs_toast (GTK_WIDGET (self), "Invalid workspace");
      return;
    }
  g_autoptr (GVariant) a = g_variant_lookup_value (state, "left", NULL);
  g_autoptr (GVariant) b = g_variant_lookup_value (state, "right", NULL);
  if (!file_panel_state_valid (a) || !file_panel_state_valid (b))
    {
      dialogs_toast (GTK_WIDGET (self), "Could not restore the saved tabs");
      return;
    }
  guint mode = VIEW_DETAILS, percent = 50;
  gboolean right = FALSE, single = FALSE, places = FALSE, toolbar = FALSE;
  g_variant_lookup (state, "active-right", "b", &right);
  g_variant_lookup (state, "single", "b", &single);
  g_variant_lookup (state, "places", "b", &places);
  g_variant_lookup (state, "toolbar", "b", &toolbar);
  g_variant_lookup (state, "view", "u", &mode);
  g_variant_lookup (state, "percent", "u", &percent);
  set_linked (self, FALSE);
  file_panel_restore (self->panel_a, a);
  file_panel_restore (self->panel_b, b);
  set_view (self, mode <= VIEW_THUMBNAILS ? mode : VIEW_DETAILS);
  self->panel_percent = CLAMP (percent, 10, 90);
  self->split_initialized = FALSE;
  self->single_panel = single;
  toggle_state (self, "single-panel", single);
  toggle_state (self, "toolbar", toolbar);
  gtk_widget_set_visible (self->toolbar, toolbar);
  adw_overlay_split_view_set_show_sidebar (self->split, places);
  FilePanel *active = right ? self->panel_b : self->panel_a;
  set_source_panel (self, active);
  apply_bottom_maximized (self);
  file_panel_focus (active);
}

static void
navigation_command (GSimpleAction *action, GVariant *parameter G_GNUC_UNUSED, gpointer data)
{
  CommanderWindow *self = data;
  const char *name = g_action_get_name (G_ACTION (action));
  FilePanel *panel = get_active_panel (self);
  FilePanel *other = get_other_panel (self);
  if (g_str_equal (name, "places"))
    adw_overlay_split_view_set_show_sidebar (self->split, !adw_overlay_split_view_get_show_sidebar (self->split));
  else if (g_str_equal (name, "trash"))
    {
      g_autoptr (GFile) trash = g_file_new_for_uri ("trash:///");
      commander_window_open_folder (panel, trash);
    }
  else if (g_str_equal (name, "restore"))
    places_restore (panel);
  else if (g_str_equal (name, "reopen-tab"))
    file_panel_reopen_tab (panel);
  else if (g_str_equal (name, "pin-tab"))
    file_panel_toggle_pin (panel);
  else if (g_str_equal (name, "lock-tab"))
    file_panel_toggle_lock (panel);
  else if (g_str_equal (name, "rename-tab"))
    file_panel_rename_tab (panel);
  else if (g_str_equal (name, "move-tab"))
    file_panel_move_tab (panel, other);
  else if (g_str_equal (name, "same-folder"))
    {
      set_linked (self, FALSE);
      commander_window_open_folder (other, file_panel_get_location (panel));
      activate_panel (self, panel);
    }
  else if (g_str_equal (name, "swap-panels"))
    {
      /* Move the actual panels so selections, history, pending loads and
       * terminal ownership stay with their tabs. */
      GtkPaned *paned = GTK_PANED (self->panels_paned);
      g_autoptr (FilePanel) left = g_object_ref (self->panel_a);
      g_autoptr (FilePanel) right = g_object_ref (self->panel_b);
      set_linked (self, FALSE);
      gtk_paned_set_start_child (paned, NULL);
      gtk_paned_set_end_child (paned, NULL);
      self->panel_a = right;
      self->panel_b = left;
      gtk_paned_set_start_child (paned, GTK_WIDGET (right));
      gtk_paned_set_end_child (paned, GTK_WIDGET (left));
      gtk_widget_remove_css_class (GTK_WIDGET (left), "owned-a");
      gtk_widget_remove_css_class (GTK_WIDGET (right), "owned-b");
      file_panel_set_terminal_identity (right, "A", "term-accent-a");
      file_panel_set_terminal_identity (left, "B", "term-accent-b");
      update_owned_highlight (self);
      activate_panel (self, panel);
    }
  else if (g_str_equal (name, "single-panel"))
    {
      self->single_panel = !self->single_panel;
      toggle_state (self, name, self->single_panel);
      apply_bottom_maximized (self);
      file_panel_focus (panel);
    }
  else if (g_str_equal (name, "link-panels"))
    {
      set_linked (self, !self->link_roots[0]);
      if (self->link_roots[0])
        dialogs_toast (GTK_WIDGET (self), "Navigation linked within these folders");
    }
  else if (g_str_equal (name, "transfers"))
    transfer_center_toggle ();
  else if (g_str_equal (name, "workspaces"))
    {
      g_autoptr (GVariant) current = snapshot_layout (self);
      workspaces_show (GTK_WINDOW (self), current, restore_layout);
    }
  else if (g_str_equal (name, "toolbar") || g_str_equal (name, "customize-toolbar"))
    {
      gboolean customize = g_str_equal (name, "customize-toolbar");
      gboolean show = customize || !gtk_widget_get_visible (self->toolbar);
      gtk_widget_set_visible (self->toolbar, show);
      toggle_state (self, "toolbar", show);
      if (customize)
        toolbar_customize (self->toolbar);
    }
  else if (g_str_has_prefix (name, "view-"))
    set_view (self, g_str_equal (name, "view-details") ? VIEW_DETAILS :
                    g_str_equal (name, "view-compact") ? VIEW_COMPACT : VIEW_THUMBNAILS);
  else if (g_str_has_prefix (name, "sort-"))
    {
      DirectorySortField field = g_str_equal (name, "sort-name") ? DIR_SORT_NAME :
                                 g_str_equal (name, "sort-size") ? DIR_SORT_SIZE :
                                 g_str_equal (name, "sort-mode") ? DIR_SORT_MODE : DIR_SORT_MTIME;
      file_panel_set_sort (panel, field, field != file_panel_get_sort_field (panel) ||
                                        !file_panel_sort_ascending (panel));
    }
  update_commands (self);
}

static void
on_quit_confirmed (gboolean confirmed, gpointer user_data)
{
  g_autoptr(CommanderWindow) self = user_data;
  self->quit_confirmation_pending = FALSE;
  if (confirmed && !history_busy () && !places_busy () && !operations_active_jobs () && !archives_active_jobs () &&
      !mass_rename_is_running () && gtk_window_get_application (GTK_WINDOW (self)) != NULL)
    {
      save_session (self);
      gtk_window_destroy (GTK_WINDOW (self));
    }
}

static gboolean
on_window_close_request (GtkWindow *window, gpointer user_data)
{
  CommanderWindow *self = user_data;

  if (operations_transfer_count ())
    {
      transfer_center_show ();
      dialogs_toast (GTK_WIDGET (window),
                     "Transfers are still in progress. Finish or cancel them before quitting.");
      return TRUE;
    }

  if (places_busy () || operations_active_jobs () || archives_active_jobs () || mass_rename_is_running () || history_busy ())
    {
      dialogs_toast (GTK_WIDGET (window),
                     "Finish the file operation before quitting.");
      return TRUE;
    }

  if (self->quit_confirmation_pending)
    return TRUE;

  if (viewer_pane_has_unsaved_changes (self->viewer_pane))
    {
      self->quit_confirmation_pending = TRUE;
      dialogs_confirm (window, "Discard unsaved changes?",
                       "The file has unsaved changes. Quit anyway?",
                       TRUE, "Discard Changes", on_quit_confirmed,
                       g_object_ref (self));
      return TRUE;
    }

  save_session (self);
  return FALSE;
}

static void
on_window_closing (GtkWindow *window, gpointer user_data)
{
  (void) window;
  CommanderWindow *self = COMMANDER_WINDOW (user_data);

  g_clear_handle_id (&self->preview_delay, g_source_remove);
  if (self->geo_tick != 0)
    {
      g_source_remove (self->geo_tick);
      self->geo_tick = 0;
    }
  if (self->layout_tick != 0)
    {
      g_source_remove (self->layout_tick);
      self->layout_tick = 0;
    }
  window_state_save (self);
  /* NO panel access here: the children are already freed (see
     on_window_close_request). The 250 ms layout tick covers any
     navigation too recent to have been saved by a close-request. */
}

/* ------------------------------------------------------------------ */
/* Headless test automation                                            */
/*                                                                     */
/* Inactive unless COMMANDER_TEST_KEY is set. Then the first window    */
/* navigates to a prepared sandbox, selects entries, feeds a sequence  */
/* of keys through the real global key controller (on_global_key),     */
/* prints internal state, and exits — so tests/run-tests.sh can drive  */
/* the app without touching the user's session. Environment:           */
/*                                                                     */
/*   COMMANDER_TEST_KEY   space-separated keys: F1..F10, tab,          */
/*                        ctrl-tab, escape, enter, ctrl-w, super-w,    */
/*                        ctrl-grave, ctrl-f, ctrl-o, ctrl-c, ctrl-v,  */
/*                        ctrl-l, ctrl-h, ctrl-r, ctrl-z, delete,      */
/*                        history, bar-copy,                           */
/*                        question (shift-/, the shortcut overlay),    */
/*                        alt-left, alt-right (panel history); plus    */
/*                        the direct actions maximize, stack and       */
/*                        dblclick — "stack" runs the real M4 toggle,  */
/*                        independent of window width. "dblclick" runs */
/*                        the listing's real double-click handler on   */
/*                        the selected entry (a multi-press gesture    */
/*                        cannot be synthesised headlessly) — files    */
/*                        toggle the F3 view, directories navigate.    */
/*                        "enter" drives the open handler the row's    */
/*                        Return binding reaches (the global key       */
/*                        controller ignores bare Return)              */
/*   COMMANDER_TEST_PICK  absolute path of one entry to select         */
/*                        (default: select everything)                 */
/*   COMMANDER_TEST_SRC   sandbox source   (default /tmp/...src)       */
/*   COMMANDER_TEST_DST   sandbox target   (default /tmp/...dst)       */
/*   COMMANDER_TEST_NAV   space-separated paths panel A walks through   */
/*                        (relative to its start dir, pushing history; */
/*                        U1). Applied before the key sequence, which  */
/*                        waits for the post-NAV listing to load.      */
/*   COMMANDER_TEST_TYPE  characters fed one by one through the        */
/*                        active panel's type-ahead (U3); the run      */
/*                        replaces the selection with the match.       */
/*   COMMANDER_TEST_SORT  "field:asc|desc" (name|size|mtime|mode) set  */
/*                        on the active panel (U2).                    */
/*   COMMANDER_TEST_KEEP_DIRS  skip test_start's sandbox navigation, so */
/*                        the panels stay where the P1 restore put     */
/*                        them — lets the suite observe the restored   */
/*                        directories through patha=.                  */
/*   COMMANDER_TEST_MRENAME  mask fed to the mass-rename dialog, which */
/*                        then applies it without showing itself       */
/*                        (see mass-rename.c)                          */
/*   COMMANDER_TEST_FILTER   substring fed to the active panel's quick */
/*                        filter entry (see panel.c) after startup     */
/*   COMMANDER_TEST_EDIT_PATH  types @path into the active panel's      */
/*                        address entry through the real edit flow     */
/*                        (Ctrl+L entry) after startup and             */
/*                        presses Enter — the panel navigates there.   */
/*                        With COMMANDER_TEST_EDIT_CANCEL=1 it presses */
/*                        Escape instead: the edit reverts, the path   */
/*                        stays unchanged.                             */
/*   COMMANDER_TEST_SETTINGS_HIDDEN  0/1 flips the (open) settings     */
/*                        dialog's hidden-files switch after the key   */
/*                        sequence, through its real signal path       */
/*                                                                     */
/* Dialog answers are controlled separately; see dialogs.c.            */
/* TEST-STATE also reports entries=a/b (visible counts per panel),     */
/* filter=N/active|inactive (active panel), settings=open|closed,      */
/* shortcuts=open|closed (the Shift+/ overlay), stacked=yes|no         */
/* (the M4 narrow-window panel layout), hist=aBack-aFwd/bBack/bFwd     */
/* (panel history depths, U1), patha= (panel A's current directory,    */
/* for P1/U1), sort=a-field:dir,b-field:dir (U2) and selected=         */
/* (basename of the active panel's first selected entry, "-"; U3).     */
/* hidden= names the panel the maximized bottom view hides ("b"/"a",   */
/* or "-" when both panels show — N2 single-panel mode).               */
/* A separate TEST-MENU-BAR line lists the classic menu bar's          */
/* top-level labels (N1), walked from the real widget tree.            */
/* ------------------------------------------------------------------ */

#define TEST_SANDBOX_SRC "/tmp/commander-test/src"
#define TEST_SANDBOX_DST "/tmp/commander-test/dst"

static const struct
{
  const char *name;
  guint keyval;
  GdkModifierType state;
} test_key_table[] = {
  { "shift-f4", GDK_KEY_F4, GDK_SHIFT_MASK },
  { "alt-enter", GDK_KEY_Return, GDK_ALT_MASK },
  { "ctrl-shift-t", GDK_KEY_T, GDK_CONTROL_MASK | GDK_SHIFT_MASK },
  { "ctrl-shift-c", GDK_KEY_C, GDK_CONTROL_MASK | GDK_SHIFT_MASK },
  { "kp-add", GDK_KEY_KP_Add, 0 },
  { "kp-subtract", GDK_KEY_KP_Subtract, 0 },
  { "action-new-file", 0, 0 },
  { "action-properties", 0, 0 },
  { "action-folder-size", 0, 0 },
  { "action-open-with", 0, 0 },
  { "action-duplicate", 0, 0 },
  { "action-copy-path", 0, 0 },
  { "action-copy-name", 0, 0 },
  { "action-symlink", 0, 0 },
  { "action-compress", 0, 0 },
  { "action-select-pattern", 0, 0 },
  { "action-deselect-pattern", 0, 0 },
  { "action-open-in-tab", 0, 0 },
  { "action-open-in-other", 0, 0 },
  { "action-folder-bookmark", 0, 0 },
  { "action-folder-terminal", 0, 0 },
  { "action-places", 0, 0 },
  { "action-trash", 0, 0 },
  { "action-restore", 0, 0 },
  { "action-reopen-tab", 0, 0 },
  { "action-pin-tab", 0, 0 },
  { "action-lock-tab", 0, 0 },
  { "action-rename-tab", 0, 0 },
  { "action-move-tab", 0, 0 },
  { "action-swap-panels", 0, 0 },
  { "action-same-folder", 0, 0 },
  { "action-link-panels", 0, 0 },
  { "action-single-panel", 0, 0 },
  { "action-connections", 0, 0 },
  { "action-disk-usage", 0, 0 },
  { "action-checksums", 0, 0 },
  { "action-file-tags", 0, 0 },
  { "action-git-status", 0, 0 },
  { "action-duplicates", 0, 0 },
  { "action-recent-files", 0, 0 },
  { "action-auto-preview", 0, 0 },
  { "action-hex", 0, 0 },
  { "action-reveal-result", 0, 0 },
  { "action-transfers", 0, 0 },
  { "action-workspaces", 0, 0 },
  { "action-toolbar", 0, 0 },
  { "action-customize-toolbar", 0, 0 },
  { "action-view-details", 0, 0 },
  { "action-view-compact", 0, 0 },
  { "action-view-thumbnails", 0, 0 },
  { "action-sort-name", 0, 0 },
  { "action-sort-size", 0, 0 },
  { "action-sort-mtime", 0, 0 },
  { "action-sort-mode", 0, 0 },
  { "F1", GDK_KEY_F1, 0 },
  { "F2", GDK_KEY_F2, 0 },
  { "F3", GDK_KEY_F3, 0 },
  { "F4", GDK_KEY_F4, 0 },
  { "F5", GDK_KEY_F5, 0 },
  { "F6", GDK_KEY_F6, 0 },
  { "F7", GDK_KEY_F7, 0 },
  { "F8", GDK_KEY_F8, 0 },
  { "F9", GDK_KEY_F9, 0 },
  { "F10", GDK_KEY_F10, 0 },
  { "tab", GDK_KEY_Tab, 0 },
  { "ctrl-tab", GDK_KEY_Tab, GDK_CONTROL_MASK },
  { "escape", GDK_KEY_Escape, 0 },
  { "enter", GDK_KEY_Return, 0 },
  { "ctrl-t", GDK_KEY_t, GDK_CONTROL_MASK },
  { "ctrl-pgup", GDK_KEY_Page_Up, GDK_CONTROL_MASK },
  { "ctrl-pgdn", GDK_KEY_Page_Down, GDK_CONTROL_MASK },
  { "ctrl-b", GDK_KEY_b, GDK_CONTROL_MASK },
  { "ctrl-d", GDK_KEY_d, GDK_CONTROL_MASK },
  { "ctrl-p", GDK_KEY_p, GDK_CONTROL_MASK },
  { "ctrl-x", GDK_KEY_x, GDK_CONTROL_MASK },
  { "ctrl-shift-j", GDK_KEY_J, GDK_CONTROL_MASK | GDK_SHIFT_MASK },
  { "sync", GDK_KEY_e, GDK_CONTROL_MASK },
  { "archive", GDK_KEY_g, GDK_CONTROL_MASK },
  { "compare", GDK_KEY_F3, GDK_SHIFT_MASK },
  { "left", GDK_KEY_Left, 0 },
  { "right", GDK_KEY_Right, 0 },
  { "split-40", 0, 0 },
  { "split-60", 0, 0 },
  { "space", GDK_KEY_space, 0 },
  { "ctrl-w", GDK_KEY_w, GDK_CONTROL_MASK },
  { "super-w", GDK_KEY_w, GDK_SUPER_MASK },
  { "ctrl-grave", GDK_KEY_grave, GDK_CONTROL_MASK },
  { "ctrl-f", GDK_KEY_f, GDK_CONTROL_MASK },
  { "ctrl-o", GDK_KEY_o, GDK_CONTROL_MASK },
  { "ctrl-z", GDK_KEY_z, GDK_CONTROL_MASK },
  { "ctrl-l", GDK_KEY_l, GDK_CONTROL_MASK },
  { "ctrl-r", GDK_KEY_r, GDK_CONTROL_MASK },
  { "ctrl-h", GDK_KEY_h, GDK_CONTROL_MASK },
  { "delete", GDK_KEY_Delete, 0 },
  { "history", 0, 0 },
  { "bar-copy", 0, 0 },
  { "ctrl-c", GDK_KEY_c, GDK_CONTROL_MASK },
  { "ctrl-v", GDK_KEY_v, GDK_CONTROL_MASK },
  { "question", GDK_KEY_question, GDK_SHIFT_MASK },
  { "alt-left", GDK_KEY_Left, GDK_ALT_MASK },
  { "alt-right", GDK_KEY_Right, GDK_ALT_MASK },
  /* Not keys: direct actions, for testing. */
  { "maximize", 0, 0 },
  { "stack", 0, 0 },
  /* Double-click on the selected entry: the listing's real
   * double-click handler (file_panel_simulate_double_click) — a
   * genuine multi-press gesture cannot be synthesised headlessly. */
  { "dblclick", 0, 0 },
  { "insert", 0, 0 },
};

static void
test_dump (const char *label, const char *path)
{
  g_print ("%s:", label);
  g_autoptr(GFile) dir = g_file_new_for_commandline_arg (path);
  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    dir, "standard::name", G_FILE_QUERY_INFO_NONE, NULL, NULL);
  GFileInfo *info;
  while (en != NULL &&
         (info = g_file_enumerator_next_file (en, NULL, NULL)) != NULL)
    {
      g_print (" %s", g_file_info_get_name (info));
      g_object_unref (info);
    }
  g_print ("\n");
  fflush (stdout);
}

static gboolean test_finish (gpointer user_data);
static gboolean test_select (gpointer user_data);

static gboolean test_finish (gpointer user_data);

/* Prints the final test dump and quits, but only once no transfer is
 * in flight (otherwise a slow copy would be cut off mid-way). */
static gboolean
test_finish_idle (gpointer user_data)
{
  if (folder_sync_active_jobs () || places_busy () || operations_active_jobs () || archives_active_jobs () || mass_rename_is_running () || history_busy ())
    return G_SOURCE_CONTINUE;   /* re-check shortly */
  return test_finish (user_data);
}

/* Sends one key of the sequence per tick; prints state and quits when
 * the sequence is done. */
static gboolean
test_key_step (gpointer user_data)
{
  g_autoptr(CommanderWindow) self = g_object_ref (user_data);
  GQueue *queue = (GQueue *) g_object_get_data (
    G_OBJECT (self), "test-key-queue");
  gint remaining = GPOINTER_TO_INT (g_object_get_data (
    G_OBJECT (self), "test-key-remaining"));

  if (remaining > 0)
    {
      /* Peek the next key, feed it through the real controller. */
      const struct
      {
        const char *name;
        guint keyval;
        GdkModifierType state;
      } *entry = g_queue_peek_head (queue);
      if (entry->keyval == GDK_KEY_z &&
          (places_busy () || operations_active_jobs () || archives_active_jobs () || folder_sync_active_jobs () ||
           mass_rename_is_running () || history_busy ()))
        return G_SOURCE_CONTINUE;
      g_queue_pop_head (queue);

      if (g_str_has_prefix (entry->name, "action-"))
        g_action_group_activate_action (G_ACTION_GROUP (self->actions), entry->name + 7, NULL);
      else if (g_str_has_prefix (entry->name, "split-"))
        gtk_paned_set_position (GTK_PANED (self->vpaned),
                                gtk_widget_get_height (self->vpaned) *
                                (g_str_equal (entry->name, "split-40") ? 40 : 60) / 100);
      else if (g_strcmp0 (entry->name, "history") == 0)
        history_show (GTK_WINDOW (self));
      else if (g_strcmp0 (entry->name, "bar-copy") == 0)
        gtk_widget_activate (self->commands[3]);
      else if (g_strcmp0 (entry->name, "maximize") == 0)
        toggle_bottom_maximize (self);
      else if (g_strcmp0 (entry->name, "stack") == 0)
        /* Direct action, like "maximize": the real M4 toggle (see
           set_panels_stacked) — the suite cannot narrow the window,
           and the lock keeps the width check from undoing it. */
        {
          self->stack_test_locked = TRUE;
          set_panels_stacked (self, !self->panels_stacked);
        }
      else if (g_str_equal (entry->name, "insert"))
        file_panel_toggle_focused (get_active_panel (self));
      else if (g_strcmp0 (entry->name, "dblclick") == 0)
        /* Direct action: the real double-click handler on the
           selected entry (the gesture itself is not synthesizable). */
        file_panel_simulate_double_click (get_active_panel (self));
      else if (g_strcmp0 (entry->name, "enter") == 0)
        /* The row's Return binding activates the focused item through
           the listing's activate signal; the global key controller
           deliberately ignores bare Return, so the hook drives the
           same handler directly (file_panel_open_selected ->
           activate_entry — the unchanged Enter policy). */
        file_panel_open_selected (get_active_panel (self));
      else
        on_global_key (NULL, entry->keyval, 0, entry->state, self);
      if (gtk_window_get_application (GTK_WINDOW (self)) == NULL)
        return G_SOURCE_REMOVE;

      g_object_set_data (G_OBJECT (self), "test-key-remaining",
                         GINT_TO_POINTER (remaining - 1));
      if (remaining - 1 > 0)
        return G_SOURCE_CONTINUE;   /* next key shortly */

      /* COMMANDER_TEST_SETTINGS_HIDDEN flips the open settings
         dialog's hidden-files switch through its real signal path
         (needs an F9 key earlier in the sequence). */
      const char *sh = g_getenv ("COMMANDER_TEST_SETTINGS_HIDDEN");
      if (sh != NULL && self->settings_dialog != NULL)
        settings_dialog_set_show_hidden (self->settings_dialog,
                                         *sh != '0');

      /* Long transfers may need more time before the final dump. */
      gint64 wait_ms = g_ascii_strtoll (
        g_getenv ("COMMANDER_TEST_WAIT") != NULL
          ? g_getenv ("COMMANDER_TEST_WAIT") : "3", NULL, 10);
      g_timeout_add (wait_ms * 1000, test_finish_idle, self);
      return G_SOURCE_REMOVE;
    }

  return G_SOURCE_REMOVE;
}

/* Short names for the TEST-STATE sort field (mirrors panel.c's). */
static const char *
sort_field_short_name (DirectorySortField field)
{
  static const char *const names[DIR_SORT_MODE + 1] = {
    "name", "size", "mtime", "mode"
  };
  return field >= DIR_SORT_NAME && field <= DIR_SORT_MODE ? names[field]
                                                           : "?";
}

static gboolean
test_finish (gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  const char *src = g_getenv ("COMMANDER_TEST_SRC");
  const char *dst = g_getenv ("COMMANDER_TEST_DST");

  GFile *loc_a = file_panel_get_location (self->panel_a);
  const char *path_a = loc_a != NULL ? g_file_peek_path (loc_a) : "-";

  /* Basename of the active panel's first selected entry (U3). */
  g_autofree char *sel_name = NULL;
  DirEntry *sel = file_panel_get_first_selected_entry (get_active_panel (self));
  if (sel != NULL)
    {
      GFile *sel_file = dir_entry_get_file (sel);
      if (sel_file != NULL)
        sel_name = g_file_get_basename (sel_file);
    }

  /* The file the viewer shows (basename; "-" when closed) — the
     double-click toggle cases assert on it. */
  g_autofree char *view_name_owned = NULL;
  const char *view_name = "-";
  GFile *view_file = viewer_pane_get_file (self->viewer_pane);
  if (view_file != NULL)
    {
      view_name_owned = g_file_get_basename (view_file);
      view_name = view_name_owned;
    }

  /* N2: which panel the maximized single-panel view hides ("-" while
     both panels show — bottom closed or un-maximized). */
  const char *hidden_panel = "-";
  if (self->bottom_maximized && gtk_widget_get_visible (self->bottom_stack))
    hidden_panel = get_active_panel (self) == self->panel_a ? "b" : "a";

  /* The paned split as a percent of window height. */
  int win_h = gtk_widget_get_height (GTK_WIDGET (self));
  int bottompct =
    win_h > 0 ? gtk_paned_get_position (GTK_PANED (self->vpaned)) * 100 /
                 win_h
              : -1;

  int pane_height = gtk_widget_get_height (self->vpaned);
  g_print ("TEST-SPLIT: preview=%d editor=%d current=%d\n",
           self->split_percent[0], self->split_percent[1],
           pane_height ? (100 * gtk_paned_get_position (GTK_PANED (self->vpaned)) +
                         pane_height / 2) / pane_height : 0);
  g_print ("TEST-DOCK: lists=%d/%d terminal-search=%d height=%d\n",
           gtk_widget_get_mapped (file_panel_get_view (self->panel_a)),
           gtk_widget_get_mapped (file_panel_get_view (self->panel_b)),
           file_panel_terminal_search_active (get_active_panel (self)),
           gtk_widget_get_height (self->bottom_stack));
  g_print ("TEST-MENU: %s\n", gtk_widget_get_visible (self->hamburger_button)
                              ? "compact" : "wide");
  g_print ("TEST-TABS: a=%u/%u b=%u/%u\n",
           file_panel_tab_index (self->panel_a) + 1, file_panel_tab_count (self->panel_a),
           file_panel_tab_index (self->panel_b) + 1, file_panel_tab_count (self->panel_b));
  g_print ("TEST-STATE: viewer=%s viewfile=%s search=%s terminal=%s "
           "active=%s "
           "bottom=%s help=%s maximized=%s hidden=%s entries=%u/%u "
           "filter=%u/%s "
           "settings=%s shortcuts=%s stacked=%s "
           "hist=%u-%u/%u-%u patha=%s sort=a-%s:%s,b-%s:%s selected=%s "
           "bottompct=%d\n",
           viewer_pane_is_open (self->viewer_pane) ? "open" : "closed",
           view_name,
           viewer_pane_search_active (self->viewer_pane) ? "on" : "off",
           file_panel_terminal_visible (self->panel_a) ? "a"
             : file_panel_terminal_visible (self->panel_b) ? "b" : "none",
           get_active_panel (self) == self->panel_a ? "a" : "b",
           gtk_widget_get_visible (self->bottom_stack)
             ? gtk_stack_get_visible_child_name (
                 GTK_STACK (self->bottom_stack)) : "hidden",
           gtk_widget_get_visible (self->bottom_stack) &&
             g_strcmp0 (gtk_stack_get_visible_child_name (
                          GTK_STACK (self->bottom_stack)), "help") == 0
             ? "open" : "closed",
           self->bottom_maximized ? "yes" : "no",
           hidden_panel,
           file_panel_filter_count (self->panel_a),
           file_panel_filter_count (self->panel_b),
           file_panel_filter_count (get_active_panel (self)),
           file_panel_filter_active (get_active_panel (self))
             ? "active" : "inactive",
           self->settings_dialog != NULL ? "open" : "closed",
           self->shortcuts_dialog != NULL ? "open" : "closed",
           self->panels_stacked ? "yes" : "no",
           file_panel_history_back_depth (self->panel_a),
           file_panel_history_forward_depth (self->panel_a),
           file_panel_history_back_depth (self->panel_b),
           file_panel_history_forward_depth (self->panel_b),
           path_a,
           sort_field_short_name (file_panel_get_sort_field (self->panel_a)),
           file_panel_sort_ascending (self->panel_a) ? "asc" : "desc",
           sort_field_short_name (file_panel_get_sort_field (self->panel_b)),
           file_panel_sort_ascending (self->panel_b) ? "asc" : "desc",
           sel_name ? sel_name : "-", bottompct);
  g_print ("TEST-UI: source=%s/%s direction=%s editing=%d undo=%d dialog=%d count=%u pinned=%d locked=%d\n",
           gtk_widget_has_css_class (GTK_WIDGET (self->panel_a), "active-panel") ? "yes" : "no",
           gtk_widget_has_css_class (GTK_WIDGET (self->panel_b), "active-panel") ? "yes" : "no",
           gtk_label_get_text (GTK_LABEL (gtk_widget_get_last_child (
             gtk_button_get_child (GTK_BUTTON (self->commands[3]))))),
           file_panel_path_editing (get_active_panel (self)),
           history_undo_label (GTK_WINDOW (self)) != NULL,
           adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)) != NULL,
           file_panel_count_selected (get_active_panel (self)),
           file_panel_tab_pinned (get_active_panel (self)), file_panel_tab_locked (get_active_panel (self)));
  g_autofree char *right_path = panel_current_dir (self->panel_b);
  g_print ("TEST-GEOMETRY: window=%dx%d listing=%dx%d position=%d\n",
           gtk_widget_get_width (GTK_WIDGET (self)), gtk_widget_get_height (GTK_WIDGET (self)),
           gtk_widget_get_width (self->panels_paned), gtk_widget_get_height (self->panels_paned),
           gtk_paned_get_position (GTK_PANED (self->panels_paned)));
  g_print ("TEST-LAYOUT: places=%d toolbar=%d single=%d linked=%d view=%u pathb=%s\n",
           adw_overlay_split_view_get_show_sidebar (self->split), gtk_widget_get_visible (self->toolbar),
           self->single_panel, self->link_roots[0] != NULL, self->view_mode, right_path ? right_path : "-");
  /* N1: the menu bar's real top-level labels, walked from the widget
     tree — nothing is printed after the colon when the bar is missing
     or empty, so the suite can tell a broken bar from a built one. */
  g_print ("TEST-MENU-BAR:");
  if (self->menu_bar != NULL)
    for (GtkWidget *item = gtk_widget_get_first_child (self->menu_bar);
         item != NULL; item = gtk_widget_get_next_sibling (item))
      if (GTK_IS_MENU_BUTTON (item))
        {
          const char *label =
            gtk_menu_button_get_label (GTK_MENU_BUTTON (item));
          g_print (" %s", label != NULL ? label : "?");
        }
  g_print ("\n");

  test_dump ("TEST-SRC", src ? src : TEST_SANDBOX_SRC);
  test_dump ("TEST-DST", dst ? dst : TEST_SANDBOX_DST);
  fflush (stdout);

  g_application_quit (g_application_get_default ());
  return G_SOURCE_REMOVE;
}

/* Waits (polling) until the listing has loaded, then selects and
 * parses the key sequence. */
static gboolean
test_select (gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  const char *keys = g_getenv ("COMMANDER_TEST_KEY");
  const char *pick = g_getenv ("COMMANDER_TEST_PICK");

  /* The listing loads asynchronously; wait until it holds at least
     ".." plus one entry (or give up after ~4 s). */
  static guint polls = 0;
  DirectoryModel *m0 = file_panel_get_model (self->panel_a);
  if (directory_model_get_n_entries (m0) < 2 && polls++ < 40)
    return G_SOURCE_CONTINUE;   /* re-poll in 100 ms */

  /* COMMANDER_TEST_FILTER: narrow the active panel's listing through
     the real filter entry before anything is selected. */
  const char *filter = g_getenv ("COMMANDER_TEST_FILTER");
  if (filter != NULL)
    file_panel_set_filter_text (get_active_panel (self), filter);

  /* COMMANDER_TEST_NAV: walk panel A through space-separated paths
     relative to its start dir; every step is a real navigate(), so the
     history stacks fill up like a user clicking through (U1). Runs
     exactly once across the polling callbacks (statics: one window per
     test process, same precedent as @polls above). */
  static gboolean nav_applied = FALSE;
  static gboolean nav_settled = FALSE;
  static guint settle_polls = 0;
  static char *nav_target = NULL;

  const char *nav = g_getenv ("COMMANDER_TEST_NAV");
  if (nav != NULL && !nav_applied)
    {
      nav_applied = TRUE;
      g_autofree char *nav_copy = g_strdup (nav);
      GFile *cur = g_object_ref (file_panel_get_location (self->panel_a));
      if (cur == NULL)
        cur = g_file_new_for_path (g_get_home_dir ());
      for (char *tok = strtok (nav_copy, " "); tok != NULL;
           tok = strtok (NULL, " "))
        {
          GFile *next = g_file_get_child (cur, tok);
          g_object_unref (cur);
          cur = next;
          file_panel_navigate (self->panel_a, cur);
        }
      g_free (nav_target);
      nav_target = g_strdup (g_file_peek_path (cur));
      g_object_unref (cur);
    }

  /* The navigation reloads the listing ASYNCHRONOUSLY (and clears it
     right away): everything below — especially TYPE — must wait for
     the new listing or it runs against an empty model. Settle = the
     model's location matches the final NAV target and entries have
     arrived (a genuinely empty dir still loads its ".." row). */
  if (nav_applied && !nav_settled)
    {
      DirectoryModel *m = file_panel_get_model (self->panel_a);
      GFile *loc = file_panel_get_location (self->panel_a);
      if (loc != NULL && nav_target != NULL &&
          g_strcmp0 (g_file_peek_path (loc), nav_target) == 0 &&
          directory_model_get_n_entries (m) >= 1)
        nav_settled = TRUE;
      else if (settle_polls++ < 40)
        return G_SOURCE_CONTINUE;   /* re-poll in 100 ms */
      else
        nav_settled = TRUE;         /* give up after ~4 s; proceed */
    }

  /* COMMANDER_TEST_EDIT_PATH: drive the real address-edit flow on the
     active panel — the entry opens pre-filled, @path replaces the text,
     then Enter (navigates through the regular path) or, with
     COMMANDER_TEST_EDIT_CANCEL set, Escape (reverts, path unchanged).
     Runs after NAV settles so "navigate then edit" combinations see
     the post-NAV listing. */
  const char *edit_path = g_getenv ("COMMANDER_TEST_EDIT_PATH");
  if (edit_path != NULL)
    file_panel_test_edit_path (get_active_panel (self), edit_path,
                               g_getenv ("COMMANDER_TEST_EDIT_CANCEL") == NULL);

  /* COMMANDER_TEST_SORT: "field:asc|desc" through the panel's real
     sort API — the same path a column-header click takes (U2). */
  const char *sort = g_getenv ("COMMANDER_TEST_SORT");
  if (sort != NULL)
    {
      g_autofree char *sort_copy = g_strdup (sort);
      DirectorySortField field = DIR_SORT_NAME;
      gboolean ascending = TRUE;
      char *colon = strchr (sort_copy, ':');
      if (colon != NULL)
        {
          *colon = '\0';
          ascending = g_strcmp0 (colon + 1, "asc") == 0;
          if (g_strcmp0 (sort_copy, "size") == 0)
            field = DIR_SORT_SIZE;
          else if (g_strcmp0 (sort_copy, "mtime") == 0)
            field = DIR_SORT_MTIME;
          else if (g_strcmp0 (sort_copy, "mode") == 0)
            field = DIR_SORT_MODE;
        }
      file_panel_set_sort (get_active_panel (self), field, ascending);
    }

  g_autoptr(GFile) picked_file = pick != NULL ? g_file_new_for_commandline_arg (pick) : NULL;
  if (picked_file != NULL)
    {
      /* Rename/view/edit/delete need exactly one entry: select the
       * non-.. entry whose path matches @pick. */
      DirectoryModel *model = file_panel_get_model (self->panel_a);
      file_panel_unselect_all (self->panel_a);
      for (guint i = 0; i < directory_model_get_n_entries (model); i++)
        {
          GFile *f = directory_model_get_file_at (model, i);
          DirEntry *e = directory_model_get_entry_at (model, i);
          if (e != NULL && !dir_entry_is_parent (e) && f != NULL &&
              g_file_equal (f, picked_file))
            gtk_selection_model_select_item (
              file_panel_get_selection (self->panel_a), i, FALSE);
        }
    }
  else
    file_panel_select_all (self->panel_a);

  /* COMMANDER_TEST_TYPE: feed each character through the panel's real
     type-ahead path (U3); the accumulated run replaces the selection
     with the first prefix (then substring) match. */
  const char *type = g_getenv ("COMMANDER_TEST_TYPE");
  if (type && g_utf8_validate (type, -1, NULL))
    for (const char *p = type; *p != '\0'; p = g_utf8_next_char (p))
      file_panel_simulate_type (get_active_panel (self),
                                gdk_unicode_to_keyval (g_utf8_get_char (p)));

  if (g_getenv ("COMMANDER_TEST_DEBUG") != NULL)
    {
      DirectoryModel *dm = file_panel_get_model (self->panel_a);
      g_print ("TEST-DEBUG: selected=%u n_entries=%u pick=",
               file_panel_count_selected (self->panel_a),
               directory_model_get_n_entries (dm));
      if (picked_file != NULL)
        {
          for (guint i = 0; i < directory_model_get_n_entries (dm); i++)
            {
              GFile *f = directory_model_get_file_at (dm, i);
              if (f != NULL && g_file_equal (f, picked_file))
                g_print ("matched-at=%u", i);
            }
        }
      g_print ("\n");
      fflush (stdout);
    }

  /* Test automation: COMMANDER_TEST_MRENAME opens the mass-rename
     dialog for the active panel; in test mode the dialog applies the
     mask from the environment by itself (see mass-rename.c). */
  if (g_getenv ("COMMANDER_TEST_MRENAME") != NULL)
    mass_rename_selected (get_active_panel (self));

  /* Parse the key sequence into a queue of table indices. */
  GQueue *queue = g_queue_new ();
  gint n = 0;
  g_autofree char *copy = g_strdup (keys != NULL ? keys : "");
  for (char *tok = strtok (copy, " "); tok != NULL; tok = strtok (NULL, " "))
    {
      for (guint i = 0; i < G_N_ELEMENTS (test_key_table); i++)
        {
          if (g_strcmp0 (tok, test_key_table[i].name) == 0)
            {
              const typeof (test_key_table[i]) *entry = &test_key_table[i];
              g_queue_push_tail (queue,
                                 g_memdup2 (entry, sizeof *entry));
              n++;
              break;
            }
        }
    }
  g_object_set_data (G_OBJECT (self), "test-key-queue", queue);
  g_object_set_data (G_OBJECT (self), "test-key-remaining",
                     GINT_TO_POINTER (n));

  if (n == 0)
    {
      /* Pure-hook cases (no keys at all): still settle, dump state
         and quit, so tests/run-tests.sh can inspect them. */
      gint64 wait_ms = g_ascii_strtoll (
        g_getenv ("COMMANDER_TEST_WAIT") != NULL
          ? g_getenv ("COMMANDER_TEST_WAIT") : "3", NULL, 10);
      g_timeout_add (wait_ms * 1000, test_finish_idle, self);
      return G_SOURCE_REMOVE;
    }

  g_timeout_add (400, test_key_step, self);
  return G_SOURCE_REMOVE;
}

static gboolean
test_start (gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  const char *src = g_getenv ("COMMANDER_TEST_SRC");
  const char *dst = g_getenv ("COMMANDER_TEST_DST");

  /* COMMANDER_TEST_KEEP_DIRS: leave the panels wherever the P1 restore
     put them, so the suite can observe restored directories. */
  if (g_getenv ("COMMANDER_TEST_KEEP_DIRS") == NULL)
    {
      g_autoptr(GFile) src_file =
        g_file_new_for_commandline_arg (src ? src : TEST_SANDBOX_SRC);
      g_autoptr(GFile) dst_file =
        g_file_new_for_commandline_arg (dst ? dst : TEST_SANDBOX_DST);

      file_panel_navigate (self->panel_a, src_file);
      file_panel_navigate (self->panel_b, dst_file);
    }

  /* The listings load asynchronously; test_select polls for them. */
  g_timeout_add (100, test_select, self);
  return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Construction                                                        */
/* ------------------------------------------------------------------ */

static void
build_ui (CommanderWindow *self)
{
  setup_actions (self);
  static gboolean css_done = FALSE;
  if (!css_done)
    {
      css_done = TRUE;
      GtkCssProvider *css = gtk_css_provider_new ();
      gtk_css_provider_load_from_string (css,
        ".term-accent-a { color: color-mix(in srgb, #62a0ea 50%, currentColor); font-weight: bold; }"
        ".term-accent-b { color: color-mix(in srgb, #f66151 50%, currentColor); font-weight: bold; }"
        "filepanel.owned-a { border: 2px solid #62a0ea;"
        "  border-radius: 10px; }"
        "filepanel.owned-b { border: 2px solid #f66151;"
        "  border-radius: 10px; }"
        ".terminal-header { padding: 4px 6px; }"
        ".name-hint { padding: 5px 10px; margin: 4px; border-radius: 6px; }"
        ".terminal-dock, .command-bar { border-top: 1px solid "
        "color-mix(in srgb, currentColor 15%, transparent); }"
        ".command-bar { padding: 6px; }"
        ".command-bar button { padding: 4px 6px; }");
      gtk_style_context_add_provider_for_display (
        gtk_widget_get_display (GTK_WIDGET (self)),
        GTK_STYLE_PROVIDER (css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
      g_object_unref (css);
    }

  DirectoryModel *model_a = directory_model_new ();
  DirectoryModel *model_b = directory_model_new ();

  self->panel_a = file_panel_new (model_a);
  self->panel_b = file_panel_new (model_b);
  g_object_unref (model_a);
  g_object_unref (model_b);

  GtkWidget *root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);

  /* Keep transient messages inside the file area, clear of the command bar. */
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (self), root);
  GtkWidget *toast_overlay = adw_toast_overlay_new ();
  gtk_widget_set_vexpand (toast_overlay, TRUE);
  g_object_set_data (G_OBJECT (self), COMMANDER_TOAST_OVERLAY_KEY, toast_overlay);
  g_object_set_data (G_OBJECT (toast_overlay), COMMANDER_TOAST_OVERLAY_KEY, toast_overlay);

  /* N2: the bottom panes open in the persisted state — maximized by
     default; the ⛶ toggle writes the new choice back. */
  self->bottom_maximized = commander_config_get_pane_maximized ();

  /* Header bar with the classic menu bar (N1) and the main menu. */

  AdwHeaderBar *header = ADW_HEADER_BAR (adw_header_bar_new ());
  gtk_window_set_title (GTK_WINDOW (self), "Commander");

  /* File | Edit | View | Commands | Help, leftmost; collapses to the
     ☰ button below MENU_BELOW (the layout tick drives the swap). */
  self->menu_bar = command_menu_bar_new ();
  if (self->menu_bar != NULL)
    adw_header_bar_pack_start (header, self->menu_bar);

  /* ☰ fallback for the narrow layout — hidden while wide. */
  GtkWidget *menu_button = gtk_menu_button_new ();
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (menu_button),
                                 "open-menu-symbolic");
  gtk_widget_set_tooltip_text (menu_button, "Main Menu");
  gtk_menu_button_set_primary (GTK_MENU_BUTTON (menu_button), TRUE);
  gtk_widget_set_visible (menu_button, FALSE);
  self->hamburger_button = menu_button;
  adw_header_bar_pack_end (header, menu_button);

  GtkWidget *search = gtk_button_new_from_icon_name ("system-search-symbolic");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (search), "win.search-files");
  self->search_button = search;
  adw_header_bar_pack_end (header, search);
  GtkWidget *bookmarks = gtk_button_new_from_icon_name ("user-bookmarks-symbolic");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (bookmarks), "win.bookmarks");
  self->bookmarks_button = bookmarks;
  adw_header_bar_pack_end (header, bookmarks);

  GtkWidget *history = gtk_button_new_from_icon_name ("document-open-recent-symbolic");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (history), "win.history");
  gtk_widget_set_tooltip_text (history, "Operation history");
  adw_header_bar_pack_end (header, history);
  self->undo_button = gtk_button_new_from_icon_name ("edit-undo-symbolic");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (self->undo_button), "win.undo");
  gtk_widget_set_tooltip_text (self->undo_button, "Undo file operation");
  adw_header_bar_pack_end (header, self->undo_button);

  self->compare_button = gtk_button_new_with_label ("Compare folders");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (self->compare_button), "win.sync");
  gtk_widget_set_visible (self->compare_button, FALSE);
  adw_header_bar_pack_end (header, self->compare_button);

  GtkWidget *places_button = gtk_toggle_button_new ();
  gtk_button_set_icon_name (GTK_BUTTON (places_button), "sidebar-show-symbolic");
  gtk_widget_set_tooltip_text (places_button, "Places");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (places_button), "win.places");
  adw_header_bar_pack_start (header, places_button);
  self->link_indicator = gtk_toggle_button_new ();
  gtk_button_set_icon_name (GTK_BUTTON (self->link_indicator), "insert-link-symbolic");
  gtk_actionable_set_action_name (GTK_ACTIONABLE (self->link_indicator), "win.link-panels");
  gtk_widget_set_tooltip_text (self->link_indicator, "Unlink folder navigation");
  gtk_widget_set_visible (self->link_indicator, FALSE);
  adw_header_bar_pack_start (header, self->link_indicator);
  gtk_box_append (GTK_BOX (root), GTK_WIDGET (header));
  self->toolbar = toolbar_new ();
  gtk_box_append (GTK_BOX (root), self->toolbar);

  /* The two panels, above a full-width bottom area. Kept on the window:
     the M4 layout tick flips its orientation when narrow. */
  GtkWidget *paned = gtk_paned_new (GTK_ORIENTATION_HORIZONTAL);
  self->panels_paned = paned;
  gtk_paned_set_start_child (GTK_PANED (paned), GTK_WIDGET (self->panel_a));
  gtk_paned_set_end_child (GTK_PANED (paned), GTK_WIDGET (self->panel_b));
  gtk_paned_set_resize_start_child (GTK_PANED (paned), TRUE);
  gtk_paned_set_resize_end_child (GTK_PANED (paned), TRUE);
  gtk_paned_set_position (GTK_PANED (paned), 550);


  /* Inline viewer/editor pane (hidden until F3/F4). */
  self->viewer_pane = VIEWER_PANE (viewer_pane_new ());

  /* Bottom area: the docked terminals and the viewer share one
     full-width slot; the last thing opened wins. */
  self->bottom_stack = gtk_stack_new ();
  gtk_stack_set_transition_type (GTK_STACK (self->bottom_stack),
                                 GTK_STACK_TRANSITION_TYPE_NONE);

  GtkWidget *dock = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (dock, "terminal-dock");
  gtk_box_append (GTK_BOX (dock),
                  file_panel_get_terminal_area (self->panel_a));
  gtk_box_append (GTK_BOX (dock),
                  file_panel_get_terminal_area (self->panel_b));

  gtk_stack_add_named (GTK_STACK (self->bottom_stack), dock, "terminal");
  gtk_stack_add_named (GTK_STACK (self->bottom_stack),
                       GTK_WIDGET (self->viewer_pane), "viewer");

  self->help_pane = build_help_pane (self);
  gtk_stack_add_named (GTK_STACK (self->bottom_stack),
                       self->help_pane, "help");
  gtk_widget_set_visible (self->bottom_stack, FALSE);

  /* Ownership accents: A = blue (left panel), B = orange (right). */
  file_panel_set_terminal_identity (self->panel_a, "A", "term-accent-a");
  file_panel_set_terminal_identity (self->panel_b, "B", "term-accent-b");
  g_signal_connect (self->panel_a, "terminal-requested",
                    G_CALLBACK (on_panel_terminal_requested), self);
  g_signal_connect (self->panel_b, "terminal-requested",
                    G_CALLBACK (on_panel_terminal_requested), self);
  g_signal_connect (self->panel_a, "terminal-closed",
                    G_CALLBACK (on_panel_terminal_closed), self);
  g_signal_connect (self->panel_b, "terminal-closed",
                    G_CALLBACK (on_panel_terminal_closed), self);
  g_signal_connect (self->panel_a, "maximize-requested",
                    G_CALLBACK (on_panel_maximize_requested), self);
  g_signal_connect (self->panel_b, "maximize-requested",
                    G_CALLBACK (on_panel_maximize_requested), self);
  g_signal_connect (self->viewer_pane, "maximize-requested",
                    G_CALLBACK (on_panel_maximize_requested), self);
  g_signal_connect_object (self->viewer_pane, "step-file",
                           G_CALLBACK (step_preview), self, 0);
  g_signal_connect_object (self->viewer_pane, "opened",
                           G_CALLBACK (on_viewer_opened), self, 0);
  g_signal_connect_object (self->viewer_pane, "closed",
                           G_CALLBACK (on_viewer_closed), self, 0);

  /* Vertical split: panels on top, bottom area underneath. Sizing to
     ~half the window happens once, on the first geometry tick. */
  self->vpaned = gtk_paned_new (GTK_ORIENTATION_VERTICAL);
  gtk_paned_set_start_child (GTK_PANED (self->vpaned), paned);
  gtk_paned_set_end_child (GTK_PANED (self->vpaned), self->bottom_stack);
  gtk_paned_set_resize_start_child (GTK_PANED (self->vpaned), TRUE);
  gtk_paned_set_shrink_start_child (GTK_PANED (self->vpaned), FALSE);
  gtk_widget_set_vexpand (self->vpaned, TRUE);
  g_signal_connect_object (self->vpaned, "notify::position",
                           G_CALLBACK (split_changed), self, 0);
  self->panel_percent = 50;
  self->places = places_new (self->panel_a, self->panel_b);
  self->split = ADW_OVERLAY_SPLIT_VIEW (adw_overlay_split_view_new ());
  adw_overlay_split_view_set_pin_sidebar (self->split, TRUE);
  adw_overlay_split_view_set_show_sidebar (self->split, FALSE);
  adw_overlay_split_view_set_min_sidebar_width (self->split, 200);
  adw_overlay_split_view_set_max_sidebar_width (self->split, 245);
  adw_overlay_split_view_set_sidebar (self->split, self->places);
  adw_overlay_split_view_set_content (self->split, self->vpaned);
  g_signal_connect_object (self->split, "notify::show-sidebar", G_CALLBACK (places_visibility), self, 0);
  adw_toast_overlay_set_child (ADW_TOAST_OVERLAY (toast_overlay), GTK_WIDGET (self->split));
  gtk_box_append (GTK_BOX (root), toast_overlay);
  gtk_box_append (GTK_BOX (root), operations_queue_new ());
  gtk_box_append (GTK_BOX (root), build_command_bar (self));
  apply_bottom_maximized (self);
  refresh_command_hints (self);

  /* Keyboard behaviour shared by both panels. */
  setup_panel_interactions (self);
  g_signal_connect_object (self->panel_a, "folder-changed", G_CALLBACK (folder_changed), self, 0);
  g_signal_connect_object (self->panel_b, "folder-changed", G_CALLBACK (folder_changed), self, 0);
  g_signal_connect_object (self->panel_a, "tab-changed", G_CALLBACK (tab_changed), self, 0);
  g_signal_connect_object (self->panel_b, "tab-changed", G_CALLBACK (tab_changed), self, 0);

  /* Start where the user left off (P1) while the directory still
     exists; the home directory otherwise. Left panel active. */
  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
  g_autofree char *dir_a = commander_config_get_last_dir_a ();
  g_autofree char *dir_b = commander_config_get_last_dir_b ();
  GFile *start_a = restore_or_home (dir_a, home);
  GFile *start_b = restore_or_home (dir_b, home);

  file_panel_navigate (self->panel_a, start_a);
  file_panel_navigate (self->panel_b, start_b);
  file_panel_focus (self->panel_a);

  if (start_a != home)
    g_object_unref (start_a);
  if (start_b != home)
    g_object_unref (start_b);


  g_autoptr (GVariant) session = workspaces_last_session ();
  if (session && g_variant_n_children (session))
    restore_layout (GTK_WINDOW (self), session);

  /* Restore the last window geometry or choose a size for this monitor.
     Keep it up to date while the window lives. */
  window_state_restore (self);
  int initial_width;
  gtk_window_get_default_size (GTK_WINDOW (self), &initial_width, NULL);
  if (initial_width < MENU_BELOW || !self->menu_bar)
    {
      if (self->menu_bar)
        gtk_widget_set_visible (self->menu_bar, FALSE);
      gtk_widget_set_visible (self->hamburger_button, TRUE);
    }
  g_signal_connect (self, "close-request",
                    G_CALLBACK (on_window_close_request), self);
  g_signal_connect (self, "destroy",
                    G_CALLBACK (on_window_closing), self);
  self->geo_tick = g_timeout_add_seconds (2, on_geometry_tick, self);
  /* Narrow-window check + directory persistence (see on_layout_tick). */
  self->layout_tick = g_timeout_add (250, on_layout_tick, self);

  /* Headless test automation; inactive without COMMANDER_TEST_KEY
     (or, on its own, without COMMANDER_TEST_MRENAME). */
  if (g_getenv ("COMMANDER_TEST_KEY") != NULL ||
      g_getenv ("COMMANDER_TEST_MRENAME") != NULL)
    g_timeout_add (300, test_start, self);
}

static void
commander_window_finalize (GObject *object)
{
  CommanderWindow *self = (CommanderWindow *) object;

  g_weak_ref_clear (&self->help_focus);
  g_clear_object (&self->link_roots[0]);
  g_clear_object (&self->link_roots[1]);
  g_clear_object (&self->actions);
  g_clear_object (&self->settings_dialog);
  g_free (self->saved_dir_a);
  g_free (self->saved_dir_b);

  G_OBJECT_CLASS (commander_window_parent_class)->finalize (object);
}

static void
commander_window_class_init (CommanderWindowClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = commander_window_finalize;
}

static void
commander_window_init (CommanderWindow *self)
{
  g_weak_ref_init (&self->help_focus, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (split_keys); i++)
    {
      GSettings *settings = commander_config_settings_for (split_keys[i]);
      self->split_percent[i] = settings ? g_settings_get_int (settings, split_keys[i])
                                        : (i ? 55 : 65);
      if (settings)
        {
          g_autofree char *signal = g_strconcat ("changed::", split_keys[i], NULL);
          g_signal_connect_object (settings, signal, G_CALLBACK (dock_preference), self, 0);
        }
    }
  GSettings *settings = commander_config_settings_for ("editor-maximized");
  self->editor_maximized = settings && g_settings_get_boolean (settings, "editor-maximized");
  if (settings)
    g_signal_connect_object (settings, "changed::editor-maximized", G_CALLBACK (dock_preference), self, 0);
}

void
commander_window_show_viewer (CommanderWindow *self, GFile *file,
                              gboolean editable)
{
  g_return_if_fail (COMMANDER_IS_WINDOW (self));
  g_return_if_fail (G_IS_FILE (file));

  cancel_follow (self);
  self->following = FALSE;
  self->preview_panel = get_active_panel (self);
  viewer_pane_show (self->viewer_pane, GTK_WINDOW (self), file, editable);
}

GtkWidget *
commander_window_new (GtkApplication *app)
{
  g_return_val_if_fail (GTK_IS_APPLICATION (app), NULL);

  appearance_init ();
  CommanderWindow *window =
    g_object_new (COMMANDER_TYPE_WINDOW, "application", app, NULL);

  build_ui (window);

  return GTK_WIDGET (window);
}
