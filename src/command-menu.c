#include "command-menu.h"
#include "commands.h"
#include "custom-commands.h"

/* Reuse sections across the wide header, compact menu and context menu.
 * Menu hints describe the current panel bindings, which can differ from
 * the fixed shortcuts used while typing or viewing a file. */
typedef struct
{
  const char *action;
  const char *label;
} Item;

static const Item tabs[] = {
  { "new-tab", "New tab" }, { "close-tab", "Close tab" },
  { "reopen-tab", "Reopen closed tab" }, { "rename-tab", "Rename tab…" },
  { "pin-tab", "Pin or unpin tab" }, { "lock-tab", "Lock or unlock tab" },
  { "move-tab", "Move tab to other panel" }, { NULL, NULL }
};
static const Item navigation[] = {
  { "places", "Places" }, { "workspaces", "Workspaces…" },
  { "trash", "Trash" }, { "restore", "Restore from Trash" },
  { "search-files", "Find files" }, { "toggle-bookmark", "Add or remove bookmark" },
  { "bookmarks", "Bookmarks" }, { "palette", "Command palette" }, { NULL, NULL }
};
static const Item files[] = {
  { "open", "Open" }, { "open-with", "Open with…" },
  { "new-file", "New file…" }, { "mkdir", "New folder" },
  { "properties", "Properties" },
  { "rename", "Rename" }, { "delete", "Move to Trash" }, { NULL, NULL }
};
static const Item history[] = {
  { "undo", "Undo file operation" }, { "history", "Operation history" }, { NULL, NULL }
};
static const Item clipboard[] = {
  { "cut", "Cut" }, { "clipboard-copy", "Copy to clipboard" },
  { "paste", "Paste" }, { "copy-path", "Copy path" },
  { "copy-name", "Copy name" }, { NULL, NULL }
};
static const Item selection[] = {
  { "select-all", "Select all" }, { "unselect-all", "Clear selection" },
  { "invert-selection", "Invert selection" },
  { "select-pattern", "Select by pattern…" }, { "deselect-pattern", "Deselect by pattern…" }, { NULL, NULL }
};
static const Item transfer[] = {
  { "copy", "Copy to other panel" }, { "move", "Move to other panel" },
  { "duplicate", "Duplicate" }, { "symlink", "Create symbolic link…" },
  { "mass-rename", "Mass rename" }, { NULL, NULL }
};
static const Item view[] = {
  { "view", "View" }, { "edit", "Edit" },
  { "git-status", "Git status" },
  { "auto-preview", "Automatic preview" }, { "hex", "Hex viewer" },
  { "filter", "Filter" }, { "show-hidden", "Show hidden files" }, { NULL, NULL }
};
static const Item sorting[] = {
  { "sort-name", "Name" }, { "sort-size", "Size" }, { "sort-mtime", "Modified" },
  { "sort-mode", "Attributes" }, { NULL, NULL }
};
static const Item display[] = {
  { "view-details", "Details" }, { "view-compact", "Compact" },
  { "view-thumbnails", "Thumbnails" }, { NULL, NULL }
};
static const Item layout[] = {
  { "single-panel", "Single panel" }, { "swap-panels", "Swap panels" },
  { "same-folder", "Show same folder in both panels" }, { "link-panels", "Link navigation" },
  { "toolbar", "Toolbar" }, { "customize-toolbar", "Customize toolbar…" }, { NULL, NULL }
};
static const Item tools[] = {
  { "connections", "Remote connections…" }, { "transfers", "Transfer center" },
  { "disk-usage", "Disk usage…" }, { "checksums", "File checksums…" },
  { "file-tags", "File tags and colors…" },
  { "recent-files", "Recently modified files" }, { "duplicates", "Find duplicate files…" },
  { "reveal-result", "Open containing folder" },
  { "sync", "Compare and sync folders…" }, { "compare-files", "Compare files…" },
  { "archive", "Browse archive…" }, { "compress", "Compress to ZIP…" },
  { "folder-size", "Calculate folder size" }, { NULL, NULL }
};
static const Item dock[] = {
  { "toggle-terminal", "Terminal" }, { "close-pane", "Close pane" },
  { "maximize-bottom", "Maximize bottom area" }, { NULL, NULL }
};
static const Item help[] = {
  { "shortcuts", "Keyboard shortcuts" }, { "help", "Help" },
  { "about", "About Commander" }, { NULL, NULL }
};
static const Item settings[] = { { "settings", "Settings" }, { NULL, NULL } };
static const Item quit[] = { { "quit", "Quit (F10)" }, { NULL, NULL } };

static const struct
{
  const char *title;
  const Item *sections[6];
} menus[] = {
  { "File", { files, tabs, navigation, quit } },
  { "Edit", { clipboard, history, selection, transfer } },
  { "View", { display, view, sorting, layout, settings } },
  { "Commands", { tools, dock } },
  { "Help", { help } },
};

static void
append_items (GMenu *menu, const Item *items)
{
  for (const Item *item = items; item->action; item++)
    {
      g_autofree char *action = g_strconcat ("win.", item->action, NULL);
      g_autofree char *label = commands_hint (item->action, item->label);
      g_menu_append (menu, label, action);
    }
}

static void
append_custom (GMenu *menu)
{
  g_auto (GStrv) ids = custom_commands_ids ();
  if (ids && ids[0])
    {
      g_autoptr (GMenu) saved = g_menu_new ();
      for (guint i = 0; ids[i]; i++)
        {
          g_autofree char *name = custom_commands_label (ids[i]);
          g_autoptr (GString) text = g_string_new (name);
          g_string_replace (text, "_", "__", 0);
          g_autofree char *key = g_strconcat ("custom:", ids[i], NULL);
          g_autofree char *label = commands_hint (key, text->str);
          g_autoptr (GMenuItem) item = g_menu_item_new (label, NULL);
          g_menu_item_set_action_and_target (item, "win.custom-command", "s", ids[i]);
          g_menu_append_item (saved, item);
        }
      g_menu_append_submenu (menu, "Custom commands", G_MENU_MODEL (saved));
    }
  g_menu_append (menu, "Manage custom commands…", "win.manage-commands");
}

static void
append_section (GMenu *model, const Item *items)
{
  g_autoptr (GMenu) section = g_menu_new ();
  append_items (section, items);
  if (items == tools)
    append_custom (section);
  const char *group = items == tabs ? "Tabs" : items == selection ? "Selection" :
                      items == sorting ? "Sort by" : items == display ? "Display as" :
                      items == navigation ? "Go to" : NULL;
  if (group)
    g_menu_append_submenu (model, group, G_MENU_MODEL (section));
  else
    g_menu_append_section (model, NULL, G_MENU_MODEL (section));
}

GtkWidget *
command_menu_bar_new (void)
{
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (bar, "linked");
  gtk_widget_set_valign (bar, GTK_ALIGN_CENTER);
  for (guint i = 0; i < G_N_ELEMENTS (menus); i++)
    {
      GtkWidget *button = gtk_menu_button_new ();
      gtk_menu_button_set_label (GTK_MENU_BUTTON (button), menus[i].title);
      gtk_widget_add_css_class (button, "flat");
      gtk_box_append (GTK_BOX (bar), button);
    }
  return bar;
}

void
command_menu_refresh (GtkWidget *bar, GtkMenuButton *compact)
{
  /* The flat list ran off the bottom of small displays and omitted
   * selection commands. Share the same groups with the wide menu. */
  g_autoptr (GMenu) model = g_menu_new ();
  g_autoptr (GMenu) groups = g_menu_new ();
  g_autofree char *palette = commands_hint ("palette", "Command palette…");
  g_menu_append (model, palette, "win.palette");
  GtkWidget *button = gtk_widget_get_first_child (bar);
  for (guint i = 0; i < G_N_ELEMENTS (menus); i++)
    {
      g_autoptr (GMenu) section = g_menu_new ();
      for (guint j = 0; menus[i].sections[j]; j++)
        append_section (section, menus[i].sections[j]);
      gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (button), G_MENU_MODEL (section));
      g_menu_append_submenu (groups, menus[i].title, G_MENU_MODEL (section));
      button = gtk_widget_get_next_sibling (button);
    }
  g_menu_append_section (model, NULL, G_MENU_MODEL (groups));
  append_section (model, settings);
  append_items (model, quit);
  gtk_menu_button_set_menu_model (compact, G_MENU_MODEL (model));
}

static void
append_command (GMenu *menu, const char *name, const char *label, const char *icon)
{
  g_autofree char *action = g_strconcat ("win.", name, NULL);
  g_autofree char *hint = commands_hint (name, label);
  g_autoptr(GMenuItem) item = g_menu_item_new (hint, action);
  if (icon)
    {
      g_autoptr(GIcon) symbol = g_themed_icon_new (icon);
      g_menu_item_set_icon (item, symbol);
      g_menu_item_set_attribute (item, "verb-icon", "s", icon);
    }
  g_menu_append_item (menu, item);
}

static void
append_clipboard_buttons (GMenu *menu)
{
  g_autoptr(GMenu) buttons = g_menu_new ();
  append_command (buttons, "cut", "Cut", "edit-cut-symbolic");
  append_command (buttons, "clipboard-copy", "Copy", "edit-copy-symbolic");
  append_command (buttons, "paste", "Paste", "edit-paste-symbolic");
  g_autoptr(GMenuItem) section = g_menu_item_new_section (NULL, G_MENU_MODEL (buttons));
  g_menu_item_set_attribute (section, "display-hint", "s", "horizontal-buttons");
  g_menu_append_item (menu, section);
  append_command (menu, "copy-path", "Copy path", NULL);
  append_command (menu, "copy-name", "Copy name", NULL);
}

/* Build from the selection at popup time, including the row the user
 * just clicked. The parent shortcut is never a mutation target. */
void
command_menu_update_panel (GtkPopoverBin *bin, FilePanel *panel)
{
  g_autoptr(GMenu) menu = g_menu_new ();
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  gboolean compact = root && gtk_widget_get_height (GTK_WIDGET (root)) < 680;
  GFile *folder = file_panel_get_location (panel);
  gboolean trash = folder && g_file_has_uri_scheme (folder, "trash");
  gboolean local = folder && g_file_is_native (folder);
  guint count = file_panel_count_selected (panel);
  DirEntry *entry = file_panel_get_first_selected_entry (panel);
  gboolean directory = entry && g_file_info_get_file_type (dir_entry_get_info (entry))
                                == G_FILE_TYPE_DIRECTORY;

  if (trash)
    {
      if (count)
        append_command (menu, "restore", "Restore", "edit-undo-symbolic");
      append_command (menu, "refresh", "Refresh", "view-refresh-symbolic");
    }
  else if (!count)
    {
      append_command (menu, "new-file", "New file…", "document-new-symbolic");
      append_command (menu, "mkdir", "New folder…", "folder-new-symbolic");
      append_command (menu, "paste", "Paste", "edit-paste-symbolic");
      append_command (menu, "refresh", "Refresh", "view-refresh-symbolic");
      append_section (menu, display);
      append_section (menu, sorting);
      append_command (menu, "show-hidden", "Show hidden files", NULL);
    }
  else
    {
      /* Compact windows have little room above or below the pointer.
       * Keep the top level short and the same commands reachable. */
      g_autoptr(GMenu) actions = compact ? g_menu_new () : g_object_ref (menu);
      if (count == 1)
        {
          append_command (menu, "open", "Open", "document-open-symbolic");
          if (file_panel_is_results (panel))
            append_command (menu, "reveal-result", "Open containing folder", "folder-open-symbolic");
          if (directory)
            {
              append_command (actions, "open-in-tab", "Open in new tab", "tab-new-symbolic");
              append_command (actions, "open-in-other", "Open in other panel", "view-dual-symbolic");
              if (local)
                append_command (actions, "folder-terminal", "Open in terminal", "utilities-terminal-symbolic");
              append_command (actions, "folder-bookmark", "Add bookmark", "bookmark-new-symbolic");
              append_command (actions, "folder-size", "Calculate size", NULL);
            }
          else
            {
              append_command (actions, "open-with", "Open with…", NULL);
              append_command (actions, "view", "Preview", NULL);
              append_command (actions, "hex", "Hex viewer", NULL);
              append_command (actions, "edit", "Edit", "document-edit-symbolic");
            }
        }
      if (!directory && count <= 2)
        append_command (actions, "compare-files", "Compare files…", NULL);
      if (compact)
        {
          if (g_menu_model_get_n_items (G_MENU_MODEL (actions)))
            g_menu_append_submenu (menu, directory ? "Folder actions" : "File actions", G_MENU_MODEL (actions));
          g_autoptr(GMenu) clip = g_menu_new ();
          append_items (clip, clipboard);
          g_menu_append_submenu (menu, "Clipboard", G_MENU_MODEL (clip));
        }
      else
        append_clipboard_buttons (menu);
      g_autoptr(GMenu) more = g_menu_new ();
      if (local)
        append_command (more, "file-tags", "File tags and colors…", NULL);
      if (!directory || count > 1)
        append_command (more, "checksums", "File checksums…", NULL);
      append_command (more, "copy", "Copy to other panel", NULL);
      append_command (more, "move", "Move to other panel", NULL);
      if (local)
        {
          if (count == 1)
            {
              append_command (more, "symlink", "Create symbolic link…", NULL);
              if (!directory)
                append_command (more, "archive", "Browse archive…", NULL);
            }
          append_command (more, "compress", "Compress to ZIP…", NULL);
        }
      g_menu_append_submenu (menu, "More actions", G_MENU_MODEL (more));
      append_command (compact ? more : menu, "duplicate", "Duplicate", NULL);
      append_command (menu, count == 1 ? "rename" : "mass-rename",
                      count == 1 ? "Rename…" : "Mass rename…", NULL);
      append_command (menu, "delete", "Move to Trash", "user-trash-symbolic");
    }
  append_command (menu, "properties", "Properties", "dialog-information-symbolic");
  gtk_popover_bin_set_menu_model (bin, G_MENU_MODEL (menu));
}
