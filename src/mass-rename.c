#include "mass-rename.h"

#include "panel.h"
#include "directory-model.h"
#include "dialogs.h"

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
  GtkWidget *entry;
  GtkWidget *list_box;
  GtkWidget *apply_button;
  GList *files;         /* owned GFiles, in listing (sort) order */
  GList *items;         /* MRenameItem *, rebuilt on every mask change */
  gboolean preview_ok;  /* FALSE when a name is empty or would collide */
  gboolean applied;
} MRenameData;

static void
mrrename_item_free (gpointer p)
{
  MRenameItem *item = (MRenameItem *) p;
  g_free (item->old_name);
  g_free (item->new_name);
  g_free (item);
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

/* True when @name is the name of one of the files being renamed
   (those names are about to be freed, so they cannot collide). */
static gboolean
name_in_selection (MRenameData *data, const char *name)
{
  for (GList *l = data->files; l != NULL; l = l->next)
    if (g_strcmp0 (g_file_get_basename (l->data), name) == 0)
      return TRUE;
  return FALSE;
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
  data->preview_ok = TRUE;

  guint index = 0;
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
      item->new_name = expand_mask (mask, index, base, ext);
      data->items = g_list_append (data->items, item);
    }

  /* Validate the whole mapping before anything can be applied. */
  for (GList *l = data->items; l != NULL; l = l->next)
    {
      MRenameItem *item = (MRenameItem *) l->data;

      if (*item->new_name == '\0' || strchr (item->new_name, '/') != NULL)
        {
          data->preview_ok = FALSE;
          continue;
        }

      /* Identity rows (new == old) change nothing and can never
         collide; everything else must be unique and free. */
      if (g_strcmp0 (item->new_name, item->old_name) == 0)
        continue;

      for (GList *o = data->items; o != NULL; o = o->next)
        {
          MRenameItem *other = (MRenameItem *) o->data;
          if (other != item &&
              g_strcmp0 (other->new_name, item->new_name) == 0)
            {
              data->preview_ok = FALSE;
              break;
            }
        }

      if (data->preview_ok && !name_in_selection (data, item->new_name))
        {
          g_autoptr(GFile) parent = g_file_get_parent (item->file);
          g_autoptr(GFile) target =
            g_file_get_child (parent, item->new_name);
          if (g_file_query_exists (target, NULL))
            data->preview_ok = FALSE;
        }
    }

  /* Test mode has no widgets; the UI refresh below is a no-op then. */
  if (data->list_box == NULL)
    return;

  gtk_list_box_remove_all (GTK_LIST_BOX (data->list_box));
  for (GList *l = data->items; l != NULL; l = l->next)
    {
      MRenameItem *item = (MRenameItem *) l->data;

      GtkWidget *row = gtk_list_box_row_new ();
      g_autofree char *text =
        g_strdup_printf ("%s  →  %s", item->old_name, item->new_name);
      GtkWidget *label = gtk_label_new (text);
      gtk_label_set_xalign (GTK_LABEL (label), 0.0);
      gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
      gtk_widget_set_hexpand (label, TRUE);
      if (!data->preview_ok)
        gtk_widget_add_css_class (label, "dim-label");
      gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), label);
      gtk_list_box_append (GTK_LIST_BOX (data->list_box), row);
    }

  gtk_widget_set_sensitive (data->apply_button,
                            data->items != NULL && data->preview_ok);
}

/* Renames the items one by one with g_file_move() (a same-filesystem
   rename). Like the copy/move policy: stop at the first error and
   report — never silently skip. Returns the number of renames done. */
static guint
apply_renames (MRenameData *data)
{
  guint n_done = 0;

  for (GList *l = data->items; l != NULL; l = l->next)
    {
      MRenameItem *item = (MRenameItem *) l->data;

      if (g_strcmp0 (item->old_name, item->new_name) == 0)
        continue;   /* identity: nothing to do */

      g_autoptr(GFile) parent = g_file_get_parent (item->file);
      g_autoptr(GFile) target =
        g_file_get_child (parent, item->new_name);

      g_autoptr(GError) error = NULL;
      if (!g_file_move (item->file, target, G_FILE_COPY_NONE,
                        NULL, NULL, NULL, &error))
        {
          dialogs_show_message (panel_window (data->panel),
                                "Mass rename failed",
                                g_strdup_printf ("“%s” → “%s”: %s",
                                                item->old_name,
                                                item->new_name,
                                                error->message));
          break;
        }

      n_done++;
    }

  return n_done;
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
  directory_model_reload (file_panel_get_model (panel));

  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (root != NULL)
    reload_widgets_at (GTK_WIDGET (root), panel, dir);
}

static void
mass_rename_apply (MRenameData *data)
{
  if (!data->preview_ok)
    return;

  g_autoptr(GFile) dir = directory_model_get_location (
    file_panel_get_model (data->panel));

  guint n = apply_renames (data);

  if (dir != NULL)
    reload_panels_at (data->panel, dir);

  g_autofree char *message =
    g_strdup_printf (n == 1 ? "Renamed 1 item" : "Renamed %u items", n);
  file_panel_show_message (data->panel, message);
}

/* ------------------------------------------------------------------ */
/* Dialog wiring                                                       */
/* ------------------------------------------------------------------ */

static void
on_mask_changed (GtkEditable *editable, gpointer user_data)
{
  MRenameData *data = (MRenameData *) user_data;
  rebuild_preview (data, gtk_editable_get_text (editable));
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
  if (data->applied)
    mass_rename_apply (data);

  g_list_free_full (data->items, mrrename_item_free);
  g_list_free_full (data->files, g_object_unref);
  g_free (data);
}

void
mass_rename_selected (FilePanel *panel)
{
  g_return_if_fail (FILE_IS_PANEL (panel));

  GList *files = file_panel_get_selected_files (panel);
  if (files == NULL)
    {
      file_panel_show_message (panel, "Nothing selected");
      return;
    }

  MRenameData *data = g_new0 (MRenameData, 1);
  data->panel = panel;
  data->files = files;

  /* Test automation: apply the mask straight from the environment
     instead of showing the dialog (see the hook block at the top). */
  const char *test_mask = g_getenv ("COMMANDER_TEST_MRENAME");
  if (test_mask != NULL)
    {
      rebuild_preview (data, test_mask);

      if (!data->preview_ok)
        {
          /* Mirror the UI: a collision blocks the whole batch. */
          g_print ("TEST-MRENAME: collision — nothing renamed\n");
          fflush (stdout);
        }
      else
        {
          guint n = apply_renames (data);
          g_print ("TEST-MRENAME: renamed %u of %u\n",
                   n, g_list_length (data->files));
          fflush (stdout);

          g_autoptr(GFile) dir = directory_model_get_location (
            file_panel_get_model (panel));
          if (dir != NULL)
            reload_panels_at (panel, dir);
        }

      g_list_free_full (data->items, mrrename_item_free);
      g_list_free_full (data->files, g_object_unref);
      g_free (data);
      return;
    }

  /* ---- The real dialog (same pattern as dialogs_prompt_text) ---- */

  AdwDialog *dialog = adw_dialog_new ();
  data->dialog = dialog;
  adw_dialog_set_title (dialog, "Mass rename");

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  gtk_widget_set_margin_top (box, 18);
  gtk_widget_set_margin_bottom (box, 18);
  gtk_widget_set_size_request (box, 480, -1);

  GtkWidget *title_label = gtk_label_new ("Mass rename");
  gtk_label_set_xalign (GTK_LABEL (title_label), 0.0);
  gtk_widget_add_css_class (title_label, "title-2");

  /* Document the mask format right where it is typed. */
  GtkWidget *hint =
    gtk_label_new ("Mask: {n} = index, {name} = name without extension, "
                   "{ext} = extension with dot — e.g. img_{n}{ext}");
  gtk_label_set_xalign (GTK_LABEL (hint), 0.0);
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_widget_add_css_class (hint, "dim-label");

  data->entry = gtk_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (data->entry), "{name}_{n}{ext}");
  g_signal_connect (data->entry, "changed",
                    G_CALLBACK (on_mask_changed), data);

  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_widget_set_size_request (scroll, -1, 220);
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
  gtk_box_append (GTK_BOX (box), scroll);
  gtk_box_append (GTK_BOX (box), buttons);

  adw_dialog_set_child (dialog, box);
  adw_dialog_set_default_widget (dialog, data->apply_button);
  g_signal_connect (dialog, "closed", G_CALLBACK (on_mrename_closed), data);
  adw_dialog_present (dialog, GTK_WIDGET (panel_window (panel)));

  /* Initial preview for the prefilled mask (also sets Apply's state). */
  rebuild_preview (data,
                  gtk_editable_get_text (GTK_EDITABLE (data->entry)));
  gtk_widget_grab_focus (data->entry);
}