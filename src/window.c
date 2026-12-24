#include "window.h"

#include "config.h"
#include "panel.h"
#include "operations.h"
#include "dialogs.h"
#include "viewer.h"
/* Test-hook trigger for the mass-rename dialog; see test_select(). */
#include "mass-rename.h"
/* F9 settings dialog; see action_settings() and the test hooks. */
#include "settings-dialog.h"

#include <gdk/gdkkeysyms.h>

#include <string.h>

#ifndef PROJECT_VERSION
#define PROJECT_VERSION "1.0.0"
#endif

struct _CommanderWindow
{
  AdwApplicationWindow parent_instance;

  GtkApplication *app;      /* owned by the application */
  FilePanel *panel_a;       /* owned by the paned */
  FilePanel *panel_b;
  FilePanel *active_panel;  /* borrowed: panel that currently has focus */
  GSimpleActionGroup *actions;
  ViewerPane *viewer_pane;
  GtkWidget *bottom_stack;  /* "terminal" dock, "viewer" or "help" */
  GtkWidget *help_pane;     /* F1 docked help, markdown-rendered */
  GtkWidget *vpaned;        /* vertical split: panels over bottom stack */
  GtkWidget *panels_paned;  /* the two panels side by side (M4 flips its
                             * orientation when the window gets narrow) */
  gboolean panels_stacked;  /* M4: TRUE while the panels are stacked */
  gboolean stack_test_locked; /* test "stack" action holds the M4 state */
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
/* Menu model                                                          */
/*                                                                     */
/* Backs the header-bar "Main Menu" (☰) button — the N1 narrow-window  */
/* fallback for the classic menu bar (same actions either way). Every  */
/* item reuses a win.* action from win_actions[] — the same actions    */
/* the panels' right-click menus and the F-key accelerators run — so   */
/* the menu can never drift from the keyboard. Labels carry the        */
/* shortcut text so the keys stay discoverable here too (win.filter    */
/* has no app accel; Ctrl+O arrives through on_global_key).            */
/* ------------------------------------------------------------------ */

static const char *menu_ui =
  "<interface>"
  "  <menu id='menu'>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Open</attribute>"
  "        <attribute name='action'>win.open</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>New folder  F7</attribute>"
  "        <attribute name='action'>win.mkdir</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Rename  F2</attribute>"
  "        <attribute name='action'>win.rename</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>View  F3</attribute>"
  "        <attribute name='action'>win.view</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Edit  F4</attribute>"
  "        <attribute name='action'>win.edit</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Copy  F5</attribute>"
  "        <attribute name='action'>win.copy</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Move  F6</attribute>"
  "        <attribute name='action'>win.move</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Delete  F8</attribute>"
  "        <attribute name='action'>win.delete</attribute>"
  "      </item>"
  "    </section>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Terminal  Ctrl+`</attribute>"
  "        <attribute name='action'>win.toggle-terminal</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Filter  Ctrl+O</attribute>"
  "        <attribute name='action'>win.filter</attribute>"
  "      </item>"
  "    </section>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Settings  F9</attribute>"
  "        <attribute name='action'>win.settings</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Help  F1</attribute>"
  "        <attribute name='action'>win.help</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Quit  F10 / Ctrl+Q</attribute>"
  "        <attribute name='action'>win.quit</attribute>"
  "      </item>"
  "    </section>"
  "  </menu>"
  "</interface>";

static GMenu *
build_menu (void)
{
  g_autoptr (GtkBuilder) builder = gtk_builder_new ();
  g_autoptr (GError) error = NULL;

  if (!gtk_builder_add_from_string (builder, menu_ui, -1, &error))
    {
      g_warning ("Commander: bad menu UI: %s", error->message);
      return g_menu_new ();
    }

  GObject *menu = gtk_builder_get_object (builder, "menu");
  return g_object_ref (G_MENU (menu));
}

/* ------------------------------------------------------------------ */
/* Classic menu bar (N1)                                               */
/*                                                                     */
/* File | Edit | View | Commands | Help in the header bar. GtkPopover  */
/*MenuBar was probed and EXISTS in this GTK build, but it maps to an   */
/* empty internal header bar here (no per-section buttons are ever     */
/* generated — probed under Xvfb), so the bar is a plain GtkBox of     */
/* GtkMenuButton + GtkPopoverMenu instead. Same contract as the ☰      */
/* model above: every item reuses a win.* action, labels carry the     */
/* shortcut text; the F-keys stay the primary bindings.                */
/* ------------------------------------------------------------------ */

static const char *menu_bar_ui =
  "<interface>"
  "  <menu id='menu-file'>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Open</attribute>"
  "        <attribute name='action'>win.open</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>New folder  F7</attribute>"
  "        <attribute name='action'>win.mkdir</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Rename  F2</attribute>"
  "        <attribute name='action'>win.rename</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Delete  F8</attribute>"
  "        <attribute name='action'>win.delete</attribute>"
  "      </item>"
  "    </section>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Quit  F10</attribute>"
  "        <attribute name='action'>win.quit</attribute>"
  "      </item>"
  "    </section>"
  "  </menu>"
  "  <menu id='menu-edit'>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Select all</attribute>"
  "        <attribute name='action'>win.select-all</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Unselect</attribute>"
  "        <attribute name='action'>win.unselect-all</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Invert  Ctrl+I</attribute>"
  "        <attribute name='action'>win.invert-selection</attribute>"
  "      </item>"
  "    </section>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Copy  F5</attribute>"
  "        <attribute name='action'>win.copy</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Move  F6</attribute>"
  "        <attribute name='action'>win.move</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Mass rename  Ctrl+M</attribute>"
  "        <attribute name='action'>win.mass-rename</attribute>"
  "      </item>"
  "    </section>"
  "  </menu>"
  "  <menu id='menu-view'>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>View  F3</attribute>"
  "        <attribute name='action'>win.view</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Edit  F4</attribute>"
  "        <attribute name='action'>win.edit</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Filter  Ctrl+O</attribute>"
  "        <attribute name='action'>win.filter</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Show hidden</attribute>"
  "        <attribute name='action'>win.show-hidden</attribute>"
  "      </item>"
  "    </section>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Settings  F9</attribute>"
  "        <attribute name='action'>win.settings</attribute>"
  "      </item>"
  "    </section>"
  "  </menu>"
  "  <menu id='menu-commands'>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Terminal  Ctrl+`</attribute>"
  "        <attribute name='action'>win.toggle-terminal</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Close pane  Ctrl+W</attribute>"
  "        <attribute name='action'>win.close-pane</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Maximize bottom area</attribute>"
  "        <attribute name='action'>win.maximize-bottom</attribute>"
  "      </item>"
  "    </section>"
  "  </menu>"
  "  <menu id='menu-help'>"
  "    <section>"
  "      <item>"
  "        <attribute name='label'>Keyboard shortcuts  Shift+/</attribute>"
  "        <attribute name='action'>win.shortcuts</attribute>"
  "      </item>"
  "      <item>"
  "        <attribute name='label'>Help  F1</attribute>"
  "        <attribute name='action'>win.help</attribute>"
  "      </item>"
  "    </section>"
  "  </menu>"
  "</interface>";

/* The top-level menu bar labels, in order — also printed by the test
   hook (TEST-MENU-BAR) so the suite can prove the bar was built. */
static const char *const menu_bar_labels[] = {
  "File", "Edit", "View", "Commands", "Help",
};
static const char *const menu_bar_ids[] = {
  "menu-file", "menu-edit", "menu-view", "menu-commands", "menu-help",
};

static GtkWidget *
build_menu_bar (void)
{
  g_autoptr (GtkBuilder) builder = gtk_builder_new ();
  g_autoptr (GError) error = NULL;

  if (!gtk_builder_add_from_string (builder, menu_bar_ui, -1, &error))
    {
      g_warning ("Commander: bad menu bar UI: %s", error->message);
      return NULL;
    }

  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (bar, "linked");
  gtk_widget_set_valign (bar, GTK_ALIGN_CENTER);

  for (guint i = 0; i < G_N_ELEMENTS (menu_bar_ids); i++)
    {
      GMenu *model = g_object_ref (
        G_MENU (gtk_builder_get_object (builder, menu_bar_ids[i])));
      if (model == NULL)
        continue;

      GtkWidget *button = gtk_menu_button_new ();
      gtk_menu_button_set_label (GTK_MENU_BUTTON (button),
                                 menu_bar_labels[i]);
      gtk_widget_add_css_class (button, "flat");

      /* set_menu_model(), not an explicit GtkPopoverMenu: the button
         builds and owns its popover internally (the same clean path
         the ☰ button uses — hand-built popovers disposed through the
         button cascaded "has a parent during dispose" criticals in
         this trimmed GTK, probed at shutdown). */
      gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (button),
                                      G_MENU_MODEL (model));
      g_object_unref (model);

      gtk_box_append (GTK_BOX (bar), button);
    }

  return bar;
}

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
static void bottom_fallback (CommanderWindow *self);
static void toggle_bottom_maximize (CommanderWindow *self);
static void apply_bottom_maximized (CommanderWindow *self);
static void activate_panel (CommanderWindow *self, FilePanel *panel);
static void on_help_maximize_clicked (GtkButton *button, gpointer user_data);
static void open_shortcuts_dialog (CommanderWindow *self);

static void
on_help_close_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  bottom_fallback ((CommanderWindow *) user_data);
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

/* The F3/F4 code path itself: one file into the viewer pane, viewer
 * to the front. Shared by the selection-based actions and the
 * double-click toggle (which knows the file up front). */
static void
show_viewer_file (CommanderWindow *self, GFile *file, gboolean editable)
{
  viewer_pane_show (self->viewer_pane, GTK_WINDOW (self), file, editable);

  /* Last action wins: the viewer takes the bottom area. */
  show_bottom (self, "viewer");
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

  show_viewer_file (self, dir_entry_get_file (entry), editable);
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

/* Double-click on a file: the F3 view path as a toggle. Closes only
 * when the viewer is open on exactly this file (same GFile identity);
 * closed or showing anything else, it (re)opens it read-only — the
 * same viewer_pane_show() + show_bottom() F3 runs, so highlighting,
 * image preview and the maximized layout all match. The close is the
 * plain hide + bottom fallback Escape uses: a toggle must not nag,
 * and unsaved-edit protection stays on Ctrl+W / the X button. */
void
commander_window_toggle_view (CommanderWindow *self, GFile *file)
{
  g_return_if_fail (COMMANDER_IS_WINDOW (self));
  g_return_if_fail (G_IS_FILE (file));

  GFile *shown = viewer_pane_get_file (self->viewer_pane);
  if (viewer_pane_is_open (self->viewer_pane) && shown != NULL &&
      g_file_equal (shown, file))
    {
      viewer_pane_hide (self->viewer_pane);
      bottom_fallback (self);
      return;
    }

  show_viewer_file (self, file, FALSE);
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
"- **double-click** a file — toggle the inline viewer (F3): opens it,\n"
"  double-clicking the file the viewer already shows closes it\n"
"- **F2** rename — **F3** view — **F4** edit\n"
"- **F5** copy — **F6** move — **F7** make directory — **F8** delete\n"
"- **Ctrl+M** — mass rename with live preview ({n}, {name}, {ext})\n"
"- drag files onto the other panel to copy (**Shift** while dropping\n"
"  to move) — **Ctrl+C** / **Ctrl+V** copy & paste across panels\n"
"\n"
"## Panels\n"
"- **Tab** / **Ctrl+Tab** — swap panels; with a terminal open,\n"
"  **Ctrl+Tab** jumps between the two shells\n"
"- **Insert** toggle — **Ctrl+A** all — **Ctrl+Shift+A** none — **Ctrl+I** invert\n"
"- **Ctrl+O** — filter the listing; **Escape** clears it\n"
"- **Alt+Up** — parent directory\n"
"\n"
"## Bottom area\n"
"- **Ctrl+`** — the active panel's terminal (full width)\n"
"- **F3/F4** — view/edit in the same slot; the last one opened wins\n"
"- The ⛶ button (or a double-click on a pane header) maximizes the\n"
"  bottom area, leaving only the directory lines on top\n"
"- **Ctrl+W** — closes the viewer (asks first); a terminal ends with\n"
"  `exit`, its **X** button, or Quit\n"
"- **Ctrl+F** — find inside the terminal or the viewer\n"
"\n"
"## Window\n"
"- **F9** — settings (overwrite/delete confirmations, hidden files)\n"
"- **F10** or **Ctrl+Q** — quit — **F1** — this help\n";

static GtkWidget *
build_help_pane (CommanderWindow *self)
{
  GtkWidget *pane = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_set_margin_start (pane, 6);
  gtk_widget_set_margin_end (pane, 6);
  gtk_widget_set_margin_top (pane, 4);
  gtk_widget_set_margin_bottom (pane, 4);

  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *title = gtk_label_new ("Help (F1)");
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
  gtk_widget_set_tooltip_text (close_button, "Close help (F1)");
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

  g_autofree char *markup = md_to_markup (help_markdown);
  gtk_text_buffer_set_text (
    gtk_text_view_get_buffer (GTK_TEXT_VIEW (text)), markup, -1);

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
  const char *own_a = file_panel_terminal_visible (self->panel_a)
                        ? "owned-a" : NULL;
  const char *own_b = file_panel_terminal_visible (self->panel_b)
                        ? "owned-b" : NULL;

  if (own_a != NULL) gtk_widget_add_css_class (GTK_WIDGET (self->panel_a), own_a);
  else gtk_widget_remove_css_class (GTK_WIDGET (self->panel_a), "owned-a");
  if (own_b != NULL) gtk_widget_add_css_class (GTK_WIDGET (self->panel_b), own_b);
  else gtk_widget_remove_css_class (GTK_WIDGET (self->panel_b), "owned-b");
}

/* Shows the bottom stack; @term selects the terminal dock. */
static void
show_bottom (CommanderWindow *self, const char *which)
{
  GtkWidget *child =
    gtk_stack_get_child_by_name (GTK_STACK (self->bottom_stack), which);
  if (child != NULL)
    gtk_widget_set_visible (child, TRUE);
  gtk_stack_set_visible_child_name (GTK_STACK (self->bottom_stack), which);
  gtk_widget_set_visible (self->bottom_stack, TRUE);

  /* N2: the persisted pane-maximized choice (viewer/help open in the
     state the config remembers — maximized by default) governs the
     viewer and help panes only. The terminal always opens at 4/5 with
     both panels compacted above it — the config must not drag it into
     the maximized view; the ⛶ toggle can still maximize it from
     there, and that toggle persists as before. Idempotent. */
  if (g_strcmp0 (which, "terminal") == 0)
    self->bottom_maximized = FALSE;   /* in-memory only: never persisted */
  else
    self->bottom_maximized = commander_config_get_pane_maximized ();

  apply_bottom_maximized (self);
}

/* After the viewer went away: fall back to a still-visible terminal,
   or hide the bottom area altogether. */
static void
bottom_fallback (CommanderWindow *self)
{
  if (file_panel_terminal_visible (self->panel_a) ||
      file_panel_terminal_visible (self->panel_b))
    show_bottom (self, "terminal");
  else
    {
      gtk_widget_set_visible (self->bottom_stack, FALSE);
      /* With the bottom gone the maximized single-panel view ends:
         both panels back (apply sees the closed stack and restores). */
      apply_bottom_maximized (self);
    }
}

/* Applies the bottom area's layout. Maximized (N2): ONE thin row on
   top — the active panel collapsed to its path line; the other panel
   hides entirely (both directory listings side by side would be
   pointless full-screen). Terminal open (not maximized): BOTH panels
   stay visible, each compacted to its path-bar line, with the shell
   below at ~4/5 of the window. Otherwise (bottom closed, or the viewer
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

  if (max)
    {
      FilePanel *active = get_active_panel (self);
      FilePanel *other = get_other_panel (self);

      file_panel_set_compact (active, TRUE);
      gtk_widget_set_visible (GTK_WIDGET (active), TRUE);
      file_panel_set_compact (other, FALSE);
      gtk_widget_set_visible (GTK_WIDGET (other), FALSE);
    }
  else if (is_terminal)
    {
      /* 4/5 terminal: both path rows flank the shell, neither panel
         hides. */
      file_panel_set_compact (self->panel_a, TRUE);
      file_panel_set_compact (self->panel_b, TRUE);
      gtk_widget_set_visible (GTK_WIDGET (self->panel_a), TRUE);
      gtk_widget_set_visible (GTK_WIDGET (self->panel_b), TRUE);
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
  if (max)
    gtk_paned_set_position (GTK_PANED (self->vpaned), 52);
  else if (height > 200)
    gtk_paned_set_position (GTK_PANED (self->vpaned),
                            is_terminal ? height * 4 / 5 : height * 2 / 3);

  self->bottom_sized = !max;
}

/* Panel switching that keeps the maximized single-panel view coherent:
   while the bottom area is maximized only the active panel shows, so
   activating the other one swaps which panel is visible/compact. The
   window-level key controller drives this for Tab / Ctrl+Tab even
   though the hidden panel can never take focus on its own. */
static void
activate_panel (CommanderWindow *self, FilePanel *panel)
{
  if (panel != get_active_panel (self) &&
      self->bottom_maximized &&
      gtk_widget_get_visible (self->bottom_stack))
    {
      FilePanel *current = get_active_panel (self);
      gtk_widget_set_visible (GTK_WIDGET (current), FALSE);
      gtk_widget_set_visible (GTK_WIDGET (panel), TRUE);
      file_panel_set_compact (current, FALSE);
      file_panel_set_compact (panel, TRUE);
    }

  file_panel_focus (panel);
}

/* Maximize the bottom area: the panels shrink to their directory
   lines only. Toggling restores the ~2/3 split. The choice persists
   ("pane-maximized", N2) — next start opens in the new state. */
static void
toggle_bottom_maximize (CommanderWindow *self)
{
  self->bottom_maximized = !self->bottom_maximized;
  apply_bottom_maximized (self);
  commander_config_set_pane_maximized (self->bottom_maximized);
}

static void
on_panel_maximize_requested (FilePanel *panel, gpointer user_data)
{
  (void) panel;
  toggle_bottom_maximize ((CommanderWindow *) user_data);
}

static void
on_window_maximize_clicked (GtkButton *button, gpointer user_data)
{
  GtkWindow *win = GTK_WINDOW (user_data);
  (void) button;

  if (gtk_window_is_maximized (win))
    gtk_window_unmaximize (win);
  else
    gtk_window_maximize (win);
}

static void
present_panel_terminal (CommanderWindow *self, FilePanel *panel)
{
  self->active_panel = panel;

  /* Only one terminal shows at a time; the other shell keeps running. */
  FilePanel *other = panel == self->panel_a ? self->panel_b : self->panel_a;
  file_panel_withdraw_terminal (other);

  file_panel_present_terminal (panel);
  show_bottom (self, "terminal");
  update_owned_highlight (self);
}

static void
toggle_active_terminal (CommanderWindow *self)
{
  FilePanel *panel = get_active_panel (self);

  if (file_panel_terminal_visible (panel))
    {
      /* Hiding keeps the shell alive; the bottom area falls back to
         the viewer (if open) or disappears. */
      file_panel_withdraw_terminal (panel);
      update_owned_highlight (self);
      if (viewer_pane_is_open (self->viewer_pane))
        show_bottom (self, "viewer");
      else
        {
          gtk_widget_set_visible (self->bottom_stack, FALSE);
          apply_bottom_maximized (self);   /* restore both panels (N2) */
        }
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
  (void) panel;

  /* The shell exited (or was killed): the pane hides itself via the
     signal path; just restore whatever the bottom area should show. */
  file_panel_withdraw_terminal (panel);
  update_owned_highlight (self);
  if (viewer_pane_is_open (self->viewer_pane))
    show_bottom (self, "viewer");
  else
    {
      gtk_widget_set_visible (self->bottom_stack, FALSE);
      apply_bottom_maximized (self);   /* restore both panels (N2) */
    }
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

/* Ctrl+W / Super+W close the viewer only; terminals end with "exit",
   the X button, or the app. */
static void
on_viewer_closed (gpointer unused, gpointer user_data)
{
  (void) unused;
  bottom_fallback ((CommanderWindow *) user_data);
}

static void
close_terminal_or_viewer (CommanderWindow *self)
{
  FilePanel *panel = get_active_panel (self);

  if (viewer_pane_is_open (self->viewer_pane))
    {
      viewer_pane_request_close (self->viewer_pane, GTK_WINDOW (self),
                                 on_viewer_closed, self);
      return;
    }

  file_panel_show_message (panel, "Nothing to close");
}

static void
action_close_pane (GSimpleAction *action, GVariant *parameter,
                   gpointer user_data)
{
  (void) action;
  (void) parameter;
  close_terminal_or_viewer ((CommanderWindow *) user_data);
}

static void
action_find (GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  (void) action;
  (void) parameter;
  CommanderWindow *self = (CommanderWindow *) user_data;
  FilePanel *panel = get_active_panel (self);

  if (viewer_pane_is_open (self->viewer_pane) &&
      (subtree_has_focus (GTK_WIDGET (self->viewer_pane)) ||
       !file_panel_terminal_visible (panel) ||
       !subtree_has_focus (file_panel_get_terminal (panel))))
    {
      viewer_pane_open_search (self->viewer_pane);
      return;
    }

  if (file_panel_terminal_visible (panel) &&
      subtree_has_focus (file_panel_get_terminal (panel)))
    {
      file_panel_terminal_search_open (panel);
      return;
    }

  /* Nothing focused: fall back to the viewer when it is open. */
  if (viewer_pane_is_open (self->viewer_pane))
    viewer_pane_open_search (self->viewer_pane);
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

/* The dialog emits "closed" before it can be destroyed, so the
   tracking pointer never dangles. Only the tracked instance clears
   it (a second F9 press while one is open is ignored, so there is
   never more than one). */
static void
on_settings_dialog_closed (GObject *object, gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
  if (GTK_WIDGET (object) == GTK_WIDGET (self->settings_dialog))
    g_clear_object (&self->settings_dialog);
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
  (void) action;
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
  if (gtk_widget_get_visible (self->bottom_stack) &&
      g_strcmp0 (gtk_stack_get_visible_child_name (
                   GTK_STACK (self->bottom_stack)), "help") == 0)
    bottom_fallback (self);
  else
    show_bottom (self, "help");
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

static gboolean
on_shortcuts_dialog_key (GtkEventControllerKey *controller, guint keyval,
                         guint keycode, GdkModifierType state,
                         gpointer user_data)
{
  (void) controller;
  (void) keycode;
  (void) state;

  CommanderWindow *self = (CommanderWindow *) user_data;

  /* Escape closes. This build's AdwDialog offers no documented built-in
     Escape handling, so close explicitly; the capture phase + TRUE make
     sure no second handler can fire on the same event. */
  if (keyval == GDK_KEY_Escape && self->shortcuts_dialog != NULL)
    {
      adw_dialog_force_close (ADW_DIALOG (self->shortcuts_dialog));
      return TRUE;
    }

  return FALSE;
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

  GtkWidget *text = gtk_label_new (NULL);
  gtk_label_set_markup (GTK_LABEL (text), md_to_markup (help_markdown));
  gtk_label_set_xalign (GTK_LABEL (text), 0.0);
  gtk_label_set_wrap (GTK_LABEL (text), TRUE);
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

  adw_dialog_set_child (dialog, scroller);

  /* Escape must work wherever the focus sits inside the dialog. */
  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect (keys, "key-pressed",
                    G_CALLBACK (on_shortcuts_dialog_key), self);
  gtk_widget_add_controller (GTK_WIDGET (dialog), keys);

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

static const GActionEntry win_actions[] = {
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

  /* The hidden-files toggle is stateful, so it is added by hand. */
  GSimpleAction *show_hidden = g_simple_action_new_stateful (
    "show-hidden", G_VARIANT_TYPE_BOOLEAN,
    g_variant_new_boolean (commander_config_get_show_hidden ()));
  g_signal_connect (show_hidden, "change-state",
                    G_CALLBACK (action_show_hidden), self);
  g_action_map_add_action (G_ACTION_MAP (self->actions),
                           G_ACTION (show_hidden));

  gtk_widget_insert_action_group (GTK_WIDGET (self), "win",
                                  G_ACTION_GROUP (self->actions));
}

static void
setup_accels (CommanderWindow *self)
{
  static const char *const f1[] = { "F1", NULL };
  static const char *const f2[] = { "F2", NULL };
  static const char *const f3[] = { "F3", NULL };
  static const char *const f4[] = { "F4", NULL };
  static const char *const f5[] = { "F5", NULL };
  static const char *const f6[] = { "F6", NULL };
  static const char *const f7[] = { "F7", NULL };
  static const char *const f8[] = { "F8", NULL };
  static const char *const quit[] = { "<Ctrl>q", "F10", NULL };
  static const char *const term[] = { "<Ctrl>grave", NULL };
  static const char *const close_pane[] = { "<Ctrl>w", "<Super>w", NULL };
  static const char *const find[] = { "<Ctrl>f", NULL };
  static const char *const settings[] = { "F9", NULL };

  gtk_application_set_accels_for_action (self->app, "win.help", f1);
  gtk_application_set_accels_for_action (self->app, "win.rename", f2);
  gtk_application_set_accels_for_action (self->app, "win.view", f3);
  gtk_application_set_accels_for_action (self->app, "win.edit", f4);
  gtk_application_set_accels_for_action (self->app, "win.copy", f5);
  gtk_application_set_accels_for_action (self->app, "win.move", f6);
  gtk_application_set_accels_for_action (self->app, "win.mkdir", f7);
  gtk_application_set_accels_for_action (self->app, "win.delete", f8);
  gtk_application_set_accels_for_action (self->app, "win.settings",
                                         settings);
  gtk_application_set_accels_for_action (self->app, "win.quit", quit);
  gtk_application_set_accels_for_action (self->app, "win.toggle-terminal",
                                         term);
  gtk_application_set_accels_for_action (self->app, "win.close-pane",
                                         close_pane);
  gtk_application_set_accels_for_action (self->app, "win.find", find);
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

  /* The shortcut overlay swallows keys while it is open (Escape closes
     it; everything else would only act on the window behind it). */
  if (self->shortcuts_dialog != NULL)
    {
      if (keyval == GDK_KEY_Escape)
        adw_dialog_force_close (ADW_DIALOG (self->shortcuts_dialog));
      return TRUE;
    }

  /* Shift+/ ("?") opens the compact shortcut overlay; F1 keeps the
     docked help pane. Never steal a "?" the user is typing (path/filter
     entries, the viewer editor) or one meant for the terminal. */
  if (shift && !ctrl && keyval == GDK_KEY_question)
    {
      GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (self));
      gboolean typing = focus != NULL && GTK_IS_EDITABLE (focus);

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

  /* Ctrl+` toggles the active panel's docked terminal. */
  if (ctrl && !shift && keyval == GDK_KEY_grave)
    {
      toggle_active_terminal (self);
      return TRUE;
    }

  /* Ctrl+W / Super+W close the viewer/editor. */
  if (keyval == GDK_KEY_w &&
      ((ctrl && !shift) ||
       ((state & GDK_SUPER_MASK) != 0 && !ctrl && !shift)))
    {
      close_terminal_or_viewer (self);
      return TRUE;
    }

  /* Ctrl+F opens find in the focused terminal/viewer (never while the
     address is being edited — that would pull focus out of the entry). */
  if (!typing_path && ctrl && !shift && keyval == GDK_KEY_f)
    {
      action_find (NULL, NULL, self);
      return TRUE;
    }

  /* Ctrl+C / Ctrl+V: clipboard interchange (text/uri-list) with the
     active panel. Ctrl+O: focus the panel's quick filter — fallback
     only; the panel's own key controller takes it whenever the panel
     (or anything inside it) has focus. All three stand aside while the
     address is edited: Ctrl+C/V there copy/paste text, Ctrl+O would
     steal focus from the entry. */
  if (!typing_path && ctrl && !shift)
    {
      if (keyval == GDK_KEY_c)
        {
          file_panel_copy_selection (get_active_panel (self));
          return TRUE;
        }
      if (keyval == GDK_KEY_v)
        {
          file_panel_paste_from_clipboard (get_active_panel (self));
          return TRUE;
        }
      if (keyval == GDK_KEY_o)
        {
          file_panel_focus_filter (get_active_panel (self));
          return TRUE;
        }
    }

  /* Ctrl+Tab: cycle the docked terminals; plain panel swap when no
     terminal exists yet. (Not while editing the address.) */
  if (!typing_path && ctrl && keyval == GDK_KEY_Tab)
    {
      cycle_terminals (self);
      return TRUE;
    }

  /* Plain Tab swaps panels too — unless the user is typing in the
     viewer pane, a find bar or the address entry, where it belongs to
     the widget (Tab there walks focus out, which reverts the edit). */
  if (!typing_path && !ctrl && !shift && keyval == GDK_KEY_Tab &&
      !viewer_pane_has_focus (self->viewer_pane) &&
      !viewer_pane_search_active (self->viewer_pane) &&
      !file_panel_terminal_search_active (get_active_panel (self)))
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
      if (viewer_pane_search_active (self->viewer_pane))
        {
          viewer_pane_close_search (self->viewer_pane);
          return TRUE;
        }

      FilePanel *panel = get_active_panel (self);
      if (file_panel_terminal_search_active (panel))
        {
          file_panel_terminal_search_close (panel);
          return TRUE;
        }

      /* Active quick filter: clear it. (The filter entry consumes
         Escape itself when it has focus; this is the fallback.) */
      if (file_panel_filter_active (panel))
        {
          file_panel_set_filter_text (panel, "");
          return TRUE;
        }

      if (viewer_pane_is_open (self->viewer_pane))
        {
          viewer_pane_hide (self->viewer_pane);
          bottom_fallback (self);
          return TRUE;
        }
    }

  /* Alt+Left / Alt+Right: the active panel's back/forward history (U1).
     Must sit ABOVE the composed-shortcut bail-out below — Alt would
     otherwise swallow it. The can_go_* guards keep a dead end a no-op
     (and let the key fall through to the bail-out). Skipped while the
     address is edited: navigating under the open entry would be rude. */
  if (!typing_path && (state & GDK_ALT_MASK) != 0 && !ctrl && !shift)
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

  self->active_panel =
    view == file_panel_get_view (self->panel_a) ? self->panel_a
                                                : self->panel_b;
}

static void
setup_panel_interactions (CommanderWindow *self)
{
  GtkWidget *view_a = file_panel_get_view (self->panel_a);
  GtkWidget *view_b = file_panel_get_view (self->panel_b);

  /* Track which panel is active. */
  GtkEventController *focus_a = gtk_event_controller_focus_new ();
  g_signal_connect (focus_a, "enter",
                    G_CALLBACK (on_view_focus_enter), self);
  gtk_widget_add_controller (view_a, focus_a);

  GtkEventController *focus_b = gtk_event_controller_focus_new ();
  g_signal_connect (focus_b, "enter",
                    G_CALLBACK (on_view_focus_enter), self);
  gtk_widget_add_controller (view_b, focus_b);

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

  /* Give both panels a fair share on the new axis. GtkPaned clamps the
     stale position by itself (probed), this just avoids an off-centre
     split when the current size is already known. */
  int share = stacked ? gtk_widget_get_height (self->panels_paned)
                      : gtk_widget_get_width (self->panels_paned);
  if (share > 100)
    gtk_paned_set_position (GTK_PANED (self->panels_paned), share / 2);
}

static void
update_panels_layout (CommanderWindow *self)
{
  int width = gtk_widget_get_width (GTK_WIDGET (self));
  if (width < 10)
    return;   /* not allocated yet */

  /* N1: wide windows show the classic menu bar; narrow ones fall back
     to the single ☰ Main Menu button (the same win.* actions). Runs
     before the stack-test lock: the menu swap is real layout, not
     test state. */
  gboolean narrow = width < STACK_BELOW;
  if (self->menu_bar != NULL &&
      gtk_widget_get_visible (self->menu_bar) == narrow)
    gtk_widget_set_visible (self->menu_bar, !narrow);
  if (self->hamburger_button != NULL &&
      gtk_widget_get_visible (self->hamburger_button) != narrow)
    gtk_widget_set_visible (self->hamburger_button, narrow);

  /* The "stack" test action holds the state until toggled again;
     without this the width check would immediately undo it (the
     headless window is always wide). Test-only by construction. */
  if (self->stack_test_locked)
    return;

  /* Hysteresis: stack below STACK_BELOW, side-by-side again only
     above UNSTACK_ABOVE — no thrash while resizing around the mark. */
  gboolean want_stacked =
    self->panels_stacked ? width < UNSTACK_ABOVE : width < STACK_BELOW;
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

  gint width = gtk_widget_get_width (GTK_WIDGET (self));
  gint height = gtk_widget_get_height (GTK_WIDGET (self));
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

  /* No saved size: start at about half of the desktop area — half the
     monitor's width at its full height. */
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
                                   geo.width / 2, geo.height);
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

  /* First tick after mapping: give the bottom area ~half the window
     and install the accent CSS (the display exists by now). */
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

      static gboolean css_done = FALSE;
      if (!css_done)
        {
          css_done = TRUE;
          GtkCssProvider *css = gtk_css_provider_new ();
          gtk_css_provider_load_from_string (css,
            ".term-accent-a { color: #62a0ea; font-weight: bold; }"
            ".term-accent-b { color: #f66151; font-weight: bold; }"
            "filepanel.owned-a { border: 2px solid #62a0ea;"
            "  border-radius: 10px; }"
            "filepanel.owned-b { border: 2px solid #f66151;"
            "  border-radius: 10px; }"
            ".terminal-header { padding: 4px 6px; }"
            ".terminal-dock { border-top: 1px solid alpha (@borders, 0.6); }");
          gtk_style_context_add_provider_for_display (
            gtk_widget_get_display (GTK_WIDGET (self)),
            GTK_STYLE_PROVIDER (css),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
          g_object_unref (css);
        }
    }

  window_state_save (self);
  return self->geo_tick != 0 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* Persists the last directories on the way out. This MUST hang on
   "close-request", not on "destroy": by the time "destroy" runs the
   window's dispose has already freed the child widgets — the panels —
   and save_last_dirs() would read them through a dangling pointer
   (ASan caught exactly that). close-request fires while everything is
   still alive, for both the Quit action and a window-manager close. */
static gboolean
on_window_close_request (GtkWindow *window, gpointer user_data)
{
  (void) window;
  save_last_dirs ((CommanderWindow *) user_data);
  return FALSE;   /* let the close proceed */
}

static void
on_window_closing (GtkWindow *window, gpointer user_data)
{
  (void) window;
  CommanderWindow *self = COMMANDER_WINDOW (user_data);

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
/*                        question (shift-/, the shortcut overlay),    */
/*                        alt-left, alt-right (panel history); plus    */
/*                        the direct actions maximize, stack and       */
/*                        dblclick — "stack" runs the real M4 toggle,  */
/*                        because a WM-less Xvfb maps the window at    */
/*                        the content width (~1010 px) and it can      */
/*                        never be narrow for real; "dblclick" runs    */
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
/*                        (label -> pencil -> entry) after startup and */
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
  { "ctrl-w", GDK_KEY_w, GDK_CONTROL_MASK },
  { "super-w", GDK_KEY_w, GDK_SUPER_MASK },
  { "ctrl-grave", GDK_KEY_grave, GDK_CONTROL_MASK },
  { "ctrl-f", GDK_KEY_f, GDK_CONTROL_MASK },
  { "ctrl-o", GDK_KEY_o, GDK_CONTROL_MASK },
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
};

static void
test_dump (const char *label, const char *path)
{
  g_print ("%s:", label);
  g_autoptr(GFile) dir = g_file_new_for_path (path);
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
  if (operations_active_jobs () > 0)
    return G_SOURCE_CONTINUE;   /* re-check shortly */
  return test_finish (user_data);
}

/* Sends one key of the sequence per tick; prints state and quits when
 * the sequence is done. */
static gboolean
test_key_step (gpointer user_data)
{
  CommanderWindow *self = (CommanderWindow *) user_data;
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
      g_queue_pop_head (queue);

      if (g_strcmp0 (entry->name, "maximize") == 0)
        toggle_bottom_maximize (self);
      else if (g_strcmp0 (entry->name, "stack") == 0)
        /* Direct action, like "maximize": the real M4 toggle (see
           set_panels_stacked) — the suite cannot narrow the window,
           and the lock keeps the width check from undoing it. */
        {
          self->stack_test_locked = TRUE;
          set_panels_stacked (self, !self->panels_stacked);
        }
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

  /* Basename of the active panel's first selected entry (U3); the
     GFile keeps the string alive for the duration of the print. */
  const char *sel_name = "-";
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

  /* The paned split as a percent of window height: the 4/5 terminal
     open reports bottompct=80, the maximized squeeze a small number,
     the un-maximized viewer ~66. */
  int win_h = gtk_widget_get_height (GTK_WIDGET (self));
  int bottompct =
    win_h > 0 ? gtk_paned_get_position (GTK_PANED (self->vpaned)) * 100 /
                 win_h
              : -1;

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
           sel_name, bottompct);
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

  if (pick != NULL)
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
              g_strcmp0 (g_file_peek_path (f), pick) == 0)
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
  if (type != NULL)
    for (const char *p = type; *p != '\0'; p++)
      file_panel_simulate_type (get_active_panel (self),
                                (guint) (guchar) *p);

  if (g_getenv ("COMMANDER_TEST_DEBUG") != NULL)
    {
      DirectoryModel *dm = file_panel_get_model (self->panel_a);
      g_print ("TEST-DEBUG: selected=%u n_entries=%u pick=",
               file_panel_count_selected (self->panel_a),
               directory_model_get_n_entries (dm));
      if (pick != NULL)
        {
          for (guint i = 0; i < directory_model_get_n_entries (dm); i++)
            {
              GFile *f = directory_model_get_file_at (dm, i);
              if (f != NULL && g_strcmp0 (g_file_peek_path (f), pick) == 0)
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
        g_file_new_for_path (src ? src : TEST_SANDBOX_SRC);
      g_autoptr(GFile) dst_file =
        g_file_new_for_path (dst ? dst : TEST_SANDBOX_DST);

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

  DirectoryModel *model_a = directory_model_new ();
  DirectoryModel *model_b = directory_model_new ();

  self->panel_a = file_panel_new (model_a);
  self->panel_b = file_panel_new (model_b);
  g_object_unref (model_a);
  g_object_unref (model_b);

  GtkWidget *root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);

  /* Toast overlay (wiring for dialogs_toast(), which the dialogs agent
     is adding to dialogs.h): every toast shows through the
     AdwToastOverlay wrapping the window content. It is registered under
     the "commander-toast-overlay" object-data key — on both the window
     and the overlay, so either lookup side finds it. This build's
     adw_toast_overlay_new() hands out a floating reference (probed), so
     sink it before the content property takes its own reference. */
  GtkWidget *toast_overlay = adw_toast_overlay_new ();
  g_object_ref_sink (toast_overlay);
  adw_toast_overlay_set_child ((AdwToastOverlay *) toast_overlay, root);
  adw_application_window_set_content (ADW_APPLICATION_WINDOW (self),
                                      toast_overlay);
  g_object_set_data (G_OBJECT (self), "commander-toast-overlay",
                     toast_overlay);
  g_object_set_data (G_OBJECT (toast_overlay), "commander-toast-overlay",
                     toast_overlay);
  g_object_unref (toast_overlay);   /* the window owns it via content */

  /* N2: the bottom panes open in the persisted state — maximized by
     default; the ⛶ toggle writes the new choice back. */
  self->bottom_maximized = commander_config_get_pane_maximized ();

  /* Header bar with the classic menu bar (N1) and the main menu. */
  GMenu *menu = build_menu ();

  AdwHeaderBar *header = ADW_HEADER_BAR (adw_header_bar_new ());
  gtk_window_set_title (GTK_WINDOW (self), "Commander");

  /* File | Edit | View | Commands | Help, leftmost; collapses to the
     ☰ button below STACK_BELOW (the layout tick drives the swap). */
  self->menu_bar = build_menu_bar ();
  if (self->menu_bar != NULL)
    adw_header_bar_pack_start (header, self->menu_bar);

  /* ☰ fallback for the narrow layout — hidden while wide. */
  GtkWidget *menu_button = gtk_menu_button_new ();
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (menu_button),
                                 "open-menu-symbolic");
  gtk_widget_set_tooltip_text (menu_button, "Main Menu");
  gtk_menu_button_set_primary (GTK_MENU_BUTTON (menu_button), TRUE);
  gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (menu_button),
                                  G_MENU_MODEL (menu));
  gtk_widget_set_visible (menu_button, FALSE);
  self->hamburger_button = menu_button;
  adw_header_bar_pack_end (header, menu_button);

  /* Window maximize toggle (desktops often hide the native one). */
  GtkWidget *win_max = gtk_button_new_from_icon_name (
    "view-fullscreen-symbolic");
  gtk_widget_set_tooltip_text (win_max, "Maximize the window");
  gtk_widget_add_css_class (win_max, "flat");
  g_signal_connect (win_max, "clicked",
                    G_CALLBACK (on_window_maximize_clicked), self);
  adw_header_bar_pack_start (header, win_max);

  gtk_box_append (GTK_BOX (root), GTK_WIDGET (header));

  /* The two panels, above a full-width bottom area. Kept on the window:
     the M4 layout tick flips its orientation when narrow. */
  GtkWidget *paned = gtk_paned_new (GTK_ORIENTATION_HORIZONTAL);
  self->panels_paned = paned;
  gtk_paned_set_start_child (GTK_PANED (paned), GTK_WIDGET (self->panel_a));
  gtk_paned_set_end_child (GTK_PANED (paned), GTK_WIDGET (self->panel_b));
  gtk_paned_set_resize_start_child (GTK_PANED (paned), TRUE);
  gtk_paned_set_resize_end_child (GTK_PANED (paned), TRUE);
  gtk_paned_set_position (GTK_PANED (paned), 550);

  g_object_unref (menu);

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

  /* Vertical split: panels on top, bottom area underneath. Sizing to
     ~half the window happens once, on the first geometry tick. */
  self->vpaned = gtk_paned_new (GTK_ORIENTATION_VERTICAL);
  gtk_paned_set_start_child (GTK_PANED (self->vpaned), paned);
  gtk_paned_set_end_child (GTK_PANED (self->vpaned), self->bottom_stack);
  gtk_paned_set_resize_start_child (GTK_PANED (self->vpaned), TRUE);
  gtk_paned_set_shrink_start_child (GTK_PANED (self->vpaned), FALSE);
  gtk_widget_set_vexpand (self->vpaned, TRUE);
  gtk_box_append (GTK_BOX (root), self->vpaned);

  /* Keyboard behaviour shared by both panels. */
  setup_panel_interactions (self);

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

  setup_accels (self);


  /* Restore the last window geometry, or open at half the desktop.
     Keep it up to date while the window lives. */
  window_state_restore (self);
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
  /* Geometry comes from window_state_restore() in build_ui(). */
  (void) self;
}

void
commander_window_show_viewer (CommanderWindow *self, GFile *file,
                              gboolean editable)
{
  g_return_if_fail (COMMANDER_IS_WINDOW (self));
  g_return_if_fail (G_IS_FILE (file));

  viewer_pane_show (self->viewer_pane, GTK_WINDOW (self), file, editable);
}

GtkWidget *
commander_window_new (GtkApplication *app)
{
  g_return_val_if_fail (GTK_IS_APPLICATION (app), NULL);

  CommanderWindow *window =
    g_object_new (COMMANDER_TYPE_WINDOW, "application", app, NULL);

  /* g_object_new() applies only construct properties before constructed()
   * runs; "application" is an ordinary property, so it is set afterwards.
   * Build the UI here, once the application reference is available, so the
   * F-key accelerators can be registered against a valid GtkApplication. */
  window->app = GTK_APPLICATION (app);
  build_ui (window);

  return GTK_WIDGET (window);
}
