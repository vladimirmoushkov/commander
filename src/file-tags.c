#include "file-tags.h"
#include "config.h"

#include <adwaita.h>
#include <string.h>

static const struct
{
  const char *name;
  const char *color;
} colors[] = {
  { "Red", "#e01b24" }, { "Orange", "#ff7800" }, { "Yellow", "#e5a50a" },
  { "Green", "#2ec27e" }, { "Blue", "#3584e4" }, { "Purple", "#9141ac" }
};

static int
tag_color (const char *tag)
{
  for (guint i = 0; tag && i < G_N_ELEMENTS (colors); i++)
    {
      gsize len = strlen (colors[i].name);
      if (g_str_has_prefix (tag, colors[i].name) &&
          (!tag[len] || tag[len] == ':' || tag[len] == ' '))
        return i;
    }
  return -1;
}

static void
style_caption (GtkLabel *label, GParamSpec *pspec G_GNUC_UNUSED, gpointer data G_GNUC_UNUSED)
{
  const char *text = gtk_label_get_text (label);
  gtk_widget_set_visible (GTK_WIDGET (label), text && *text);
  int i = g_str_has_prefix (text, "● ") ? tag_color (text + strlen ("● ")) : -1;
  if (i < 0)
    {
      gtk_label_set_attributes (label, NULL);
      return;
    }
  PangoColor color;
  pango_color_parse (&color, colors[i].color);
  g_autoptr(PangoAttrList) attrs = pango_attr_list_new ();
  PangoAttribute *dot = pango_attr_foreground_new (color.red, color.green, color.blue);
  dot->end_index = strlen ("●");
  pango_attr_list_insert (attrs, dot);
  gtk_label_set_attributes (label, attrs);
}

void
file_tags_setup_caption (GtkListItem *item, GtkWidget *label)
{
  /* Follow GtkListItem:item through recycling and asynchronous status changes. */
  gtk_widget_set_visible (label, FALSE);
  g_signal_connect (label, "notify::label", G_CALLBACK (style_caption), NULL);
  GtkExpression *row = gtk_property_expression_new (GTK_TYPE_LIST_ITEM, NULL, "item");
  GtkExpression *caption = gtk_property_expression_new (DIR_TYPE_ENTRY, row, "caption");
  gtk_expression_bind (caption, label, "label", item);
}

GHashTable *
file_tags_read (void)
{
  GHashTable *tags = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  GSettings *settings = commander_config_settings_for ("file-tags");
  if (!settings)
    return tags;
  g_autoptr(GVariant) saved = g_settings_get_value (settings, "file-tags");
  GVariantIter iter;
  const char *uri, *tag;
  g_variant_iter_init (&iter, saved);
  while (g_variant_iter_next (&iter, "{&s&s}", &uri, &tag))
    if (g_str_has_prefix (uri, "file:///") && tag_color (tag) >= 0 &&
        g_utf8_strlen (tag, -1) <= 64 && !strpbrk (tag, "\n\r"))
      g_hash_table_replace (tags, g_strdup (uri), g_strdup (tag));
  return tags;
}

typedef struct
{
  GList *files;
  GtkWidget *choices[G_N_ELEMENTS (colors)];
  GtkWidget *entry;
  GtkWidget *error;
} TagEditor;

static void
editor_free (gpointer data)
{
  TagEditor *editor = data;
  g_list_free_full (editor->files, g_object_unref);
  g_free (editor);
}

static void
save_tag (GtkButton *button, AdwDialog *dialog)
{
  TagEditor *editor = g_object_get_data (G_OBJECT (dialog), "editor");
  g_autoptr(GHashTable) tags = file_tags_read ();
  g_autofree char *tag = NULL;
  if (!g_object_get_data (G_OBJECT (button), "clear"))
    {
      g_autofree char *label = g_strdup (gtk_editable_get_text (GTK_EDITABLE (editor->entry)));
      g_strstrip (label);
      for (guint i = 0; i < G_N_ELEMENTS (colors); i++)
        if (gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (editor->choices[i])))
          tag = g_strconcat (colors[i].name, *label ? ": " : "", label, NULL);
      if (!tag)
        return;
    }

  for (GList *l = editor->files; l; l = l->next)
    {
      g_autofree char *uri = g_file_get_uri (l->data);
      if (tag)
        g_hash_table_replace (tags, g_steal_pointer (&uri), g_strdup (tag));
      else
        g_hash_table_remove (tags, uri);
    }

  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{ss}"));
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init (&iter, tags);
  while (g_hash_table_iter_next (&iter, &key, &value))
    g_variant_builder_add (&builder, "{ss}", (char *) key, (char *) value);
  g_autoptr(GVariant) saved = g_variant_ref_sink (g_variant_builder_end (&builder));
  GSettings *settings = commander_config_settings_for ("file-tags");
  if (g_variant_get_size (saved) > 1024 * 1024)
    gtk_label_set_text (GTK_LABEL (editor->error), "Too many saved tags. Clear some tags first.");
  else if (!settings || !g_settings_set_value (settings, "file-tags", saved))
    gtk_label_set_text (GTK_LABEL (editor->error), "Could not save tags in Commander settings.");
  else
    {
      adw_dialog_close (dialog);
      return;
    }
  gtk_widget_set_visible (editor->error, TRUE);
}

void
file_tags_show (FilePanel *panel)
{
  g_autoptr(GHashTable) tags = file_tags_read ();
  GList *files = file_panel_get_selected_files (panel);
  if (!files)
    {
      file_panel_show_message (panel, "Select files or folders to tag");
      return;
    }

  guint count = 0;
  gboolean has_tags = FALSE;
  const char *common = NULL;
  for (GList *l = files; l; l = l->next)
    {
      if (!g_file_is_native (l->data))
        {
          file_panel_show_message (panel, "Tags are available for local files and folders");
          g_list_free_full (files, g_object_unref);
          return;
        }
      g_autofree char *uri = g_file_get_uri (l->data);
      const char *tag = g_hash_table_lookup (tags, uri);
      if (count == 0)
        common = tag;
      else if (g_strcmp0 (common, tag))
        common = NULL;
      has_tags |= tag != NULL;
      count++;
    }

  TagEditor *editor = g_new0 (TagEditor, 1);
  editor->files = files;
  AdwDialog *dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (dialog), "editor", editor, editor_free);
  g_autofree char *title = g_strdup_printf ("Tag %u item%s", count, count == 1 ? "" : "s");
  adw_dialog_set_title (dialog, title);
  adw_dialog_set_content_width (dialog, 415);
  GtkWidget *view = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (view), adw_header_bar_new ());
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_bottom (box, 16);
  GtkWidget *grid = gtk_grid_new ();
  gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 6);
  gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
  gtk_box_append (GTK_BOX (box), grid);
  int selected = tag_color (common);
  for (guint i = 0; i < G_N_ELEMENTS (colors); i++)
    {
      GtkWidget *choice = editor->choices[i] = gtk_toggle_button_new ();
      GtkWidget *label = gtk_label_new (NULL);
      g_autofree char *markup = g_strdup_printf ("<span foreground='%s'>●</span> %s",
                                                 colors[i].color, colors[i].name);
      gtk_label_set_markup (GTK_LABEL (label), markup);
      gtk_button_set_child (GTK_BUTTON (choice), label);
      gtk_accessible_update_property (GTK_ACCESSIBLE (choice), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      colors[i].name, -1);
      if (i)
        gtk_toggle_button_set_group (GTK_TOGGLE_BUTTON (choice), GTK_TOGGLE_BUTTON (editor->choices[0]));
      gtk_grid_attach (GTK_GRID (grid), choice, i % 3, i / 3, 1, 1);
    }
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (editor->choices[selected < 0 ? 0 : selected]), TRUE);

  editor->entry = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (editor->entry), "Optional label");
  gtk_entry_set_max_length (GTK_ENTRY (editor->entry), 48);
  gtk_entry_set_activates_default (GTK_ENTRY (editor->entry), TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (editor->entry), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  "Optional tag label", -1);
  const char *suffix = common ? strstr (common, ": ") : NULL;
  if (suffix)
    gtk_editable_set_text (GTK_EDITABLE (editor->entry), suffix + 2);
  gtk_box_append (GTK_BOX (box), editor->entry);
  GtkWidget *hint = gtk_label_new ("Tags stay with local paths. Filter with Ctrl+O and tag: followed by a color or label.");
  gtk_label_set_wrap (GTK_LABEL (hint), TRUE);
  gtk_label_set_xalign (GTK_LABEL (hint), 0);
  gtk_widget_add_css_class (hint, "dim-label");
  gtk_box_append (GTK_BOX (box), hint);
  editor->error = gtk_label_new (NULL);
  gtk_widget_add_css_class (editor->error, "error");
  gtk_widget_set_visible (editor->error, FALSE);
  gtk_label_set_wrap (GTK_LABEL (editor->error), TRUE);
  gtk_box_append (GTK_BOX (box), editor->error);
  GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (actions), TRUE);
  GtkWidget *clear = gtk_button_new_with_mnemonic ("_Clear tag");
  gtk_widget_set_sensitive (clear, has_tags);
  g_object_set_data (G_OBJECT (clear), "clear", GINT_TO_POINTER (1));
  g_signal_connect (clear, "clicked", G_CALLBACK (save_tag), dialog);
  gtk_box_append (GTK_BOX (actions), clear);
  GtkWidget *apply = gtk_button_new_with_mnemonic ("_Apply tag");
  gtk_widget_add_css_class (apply, "suggested-action");
  g_signal_connect (apply, "clicked", G_CALLBACK (save_tag), dialog);
  gtk_box_append (GTK_BOX (actions), apply);
  gtk_box_append (GTK_BOX (box), actions);
  adw_dialog_set_default_widget (dialog, apply);
  adw_dialog_set_focus (dialog, editor->entry);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (view), box);
  adw_dialog_set_child (dialog, view);
  adw_dialog_present (dialog, GTK_WIDGET (panel));
}
