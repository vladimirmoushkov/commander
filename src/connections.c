#include "connections.h"
#include "config.h"

#define MAX_SAVED 64

static const char *schemes[] = { "sftp", "smb", "davs", "dav", NULL };
static const char *directions[] = { "Current → Other", "Other → Current", "Two-way", NULL };

static const char *
gio_scheme (const char *scheme)
{
  if (!g_strcmp0 (scheme, "https"))
    return "davs";
  if (!g_strcmp0 (scheme, "http"))
    return "dav";
  return scheme;
}

/* Never give a password, query or fragment to GVfs, the settings backend,
 * or a label. Parse userinfo before creating a GFile, since some backends
 * normalize away these fields. Accept pasted HTTPS/HTTP WebDAV addresses. */
char *
connections_parse_address (const char *address, const char *scheme)
{
  if (!address || !*address || strlen (address) > 4096 || strpbrk (address, "\r\n\t\\"))
    return NULL;
  g_autofree char *full = !scheme || strstr (address, "://") ? g_strdup (address)
                         : g_strconcat (scheme, "://", address, NULL);
  g_autoptr(GUri) uri = g_uri_parse (full, G_URI_FLAGS_HAS_PASSWORD |
                                   G_URI_FLAGS_HAS_AUTH_PARAMS | G_URI_FLAGS_ENCODED_PATH, NULL);
  if (!uri || g_uri_get_password (uri) || g_uri_get_auth_params (uri) ||
      g_uri_get_query (uri) || g_uri_get_fragment (uri))
    return NULL;
  const char *host = g_uri_get_host (uri);
  const char *user = g_uri_get_user (uri);
  const char *protocol = gio_scheme (g_uri_get_scheme (uri));
  if (!host || !*host || strpbrk (host, " \t\r\n/@?#\\") || g_uri_get_port (uri) == 0 ||
      (user && (!*user || strpbrk (user, "\r\n\t:;/@\\") != NULL)))
    return NULL;
  if (!g_strv_contains (schemes, protocol))
    return NULL;
  const char *path = g_uri_get_path (uri);
  return g_uri_join_with_user (G_URI_FLAGS_ENCODED_PATH, protocol, user, NULL, NULL,
                               host, g_uri_get_port (uri), *path ? path : "/", NULL, NULL);
}

static gboolean
valid_uri (const char *text, gboolean local)
{
  if (local && g_str_has_prefix (text, "file:///"))
    {
      g_autofree char *path = g_filename_from_uri (text, NULL, NULL);
      return path && g_path_is_absolute (path) && !strpbrk (text, "?#\r\n\t");
    }
  g_autofree char *parsed = connections_parse_address (text, NULL);
  return parsed && g_str_equal (parsed, text);
}

/* Both dialogs store ordered string arrays. A profile stores the two
 * folder URIs and comparison options only. Never persist the plan. */
typedef struct
{
  AdwDialog *dialog, *parent;
  GtkWidget *list, *name, *status, *save, *reset, *body;
  GtkWidget *scheme, *address, *connect;
  char *editing;
  FilePanel *panel;
  GCancellable *cancel;
  gboolean mounting;
  const char *key;
  char *uris[2];
  guint mode;
  gboolean checksum;
  SyncProfileSelected selected;
} Manager;

static void
closed (Manager *m)
{
  if (m->cancel)
    g_cancellable_cancel (m->cancel);
}

static void
manager_free (gpointer data)
{
  Manager *m = data;
  g_clear_object (&m->parent);
  g_clear_object (&m->panel);
  g_clear_object (&m->cancel);
  g_free (m->editing);
  g_free (m->uris[0]);
  g_free (m->uris[1]);
  g_free (m);
}

static void
message (Manager *m, const char *text)
{
  gtk_label_set_text (GTK_LABEL (m->status), text);
  gtk_widget_set_visible (m->status, *text != 0);
}

static gboolean
valid_record (Manager *m, const char *const *row)
{
  if (g_strv_length ((char **) row) != (m->selected ? 5 : 2) ||
      !*row[0] || strlen (row[0]) > 320 || strpbrk (row[0], "\r\n\t") ||
      strstr (row[0], "://") || (strchr (row[0], ':') && strchr (row[0], '@')) ||
      !valid_uri (row[1], m->selected != NULL))
    return FALSE;
  return !m->selected || (valid_uri (row[2], TRUE) &&
         (g_str_equal (row[3], "0") || g_str_equal (row[3], "1") || g_str_equal (row[3], "2")) &&
         (g_str_equal (row[4], "0") || g_str_equal (row[4], "1")));
}

static GVariant *memory[2];

static GVariant *
records (Manager *m)
{
  GSettings *settings = commander_config_settings_for (m->key);
  if (settings)
    return g_settings_get_value (settings, m->key);
  GVariant **fallback = &memory[m->selected != NULL];
  if (!*fallback)
    *fallback = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE_STRING_ARRAY, NULL, 0));
  return g_variant_ref (*fallback);
}

static void populate (Manager *m);

static void
reset_form (Manager *m)
{
  g_clear_pointer (&m->editing, g_free);
  gtk_editable_set_text (GTK_EDITABLE (m->name), "");
  if (m->address)
    gtk_editable_set_text (GTK_EDITABLE (m->address), "");
  gtk_button_set_label (GTK_BUTTON (m->save), m->selected ? "Save profile" : "Save");
  gtk_widget_set_visible (m->reset, FALSE);
  message (m, "");
}

static void
change_record (Manager *m, const char *old_name, const char *const *replacement)
{
  if (replacement && !valid_record (m, replacement))
    {
      message (m, "Use a short name without an address and folders without passwords or queries.");
      return;
    }
  g_autoptr(GVariant) saved = records (m);
  g_auto(GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("aas"));
  gboolean found = FALSE;
  guint count = 0;
  for (gsize i = 0; i < g_variant_n_children (saved); i++)
    {
      g_autoptr(GVariant) item = g_variant_get_child_value (saved, i);
      g_autofree const char **row = g_variant_get_strv (item, NULL);
      if (!valid_record (m, row))
        continue;
      if (!g_strcmp0 (old_name, row[0]))
        {
          if (!found && replacement)
            g_variant_builder_add (&builder, "^as", replacement);
          found = TRUE;
          continue;
        }
      if (replacement && g_str_equal (row[0], replacement[0]))
        {
          message (m, "That name is already in use. Choose another or edit the saved entry.");
          return;
        }
      g_variant_builder_add_value (&builder, item);
      count++;
    }
  if (!found && replacement)
    {
      if (count >= MAX_SAVED)
        {
          message (m, "Remove an entry before adding another. You can save up to 64.");
          return;
        }
      g_variant_builder_add (&builder, "^as", replacement);
    }
  g_autoptr(GVariant) next = g_variant_ref_sink (g_variant_builder_end (&builder));
  GSettings *settings = commander_config_settings_for (m->key);
  if (settings && !g_settings_set_value (settings, m->key, next))
    {
      message (m, "Could not save changes. Check that settings are writable.");
      return;
    }
  if (!settings)
    {
      GVariant **fallback = &memory[m->selected != NULL];
      g_variant_unref (*fallback);
      *fallback = g_variant_ref (next);
    }
  reset_form (m);
  populate (m);
  if (!settings)
    message (m, "Changes are available for this session only.");
}

static char *
address (Manager *m)
{
  guint index = gtk_drop_down_get_selected (GTK_DROP_DOWN (m->scheme));
  g_autofree char *text = g_strdup (gtk_editable_get_text (GTK_EDITABLE (m->address)));
  char *uri = connections_parse_address (g_strstrip (text), schemes[index]);
  if (!uri)
    message (m, "Enter a server and optional folder. Leave out passwords, queries and fragments.");
  return uri;
}

static void
save (Manager *m)
{
  g_autofree char *name = g_strdup (gtk_editable_get_text (GTK_EDITABLE (m->name)));
  if (!*g_strstrip (name))
    {
      message (m, "Enter a name to save this entry.");
      gtk_widget_grab_focus (m->name);
      return;
    }
  g_autofree char *uri = m->selected ? NULL : address (m);
  if (!m->selected && !uri)
    return;
  const char *row[] = { name, uri ? uri : m->uris[0], m->uris[1],
                        m->mode == 0 ? "0" : m->mode == 1 ? "1" : "2",
                        m->checksum ? "1" : "0", NULL };
  change_record (m, m->editing, row);
}

/* Hold the dialog through each async operation. Cancellation on close
 * prevents late completions from navigating a different tab. */
static void query (Manager *m, GFile *file);

static Manager *
pending (AdwDialog *dialog)
{
  Manager *m = g_object_get_data (G_OBJECT (dialog), "manager");
  return m->cancel && !g_cancellable_is_cancelled (m->cancel) &&
         gtk_widget_get_root (GTK_WIDGET (m->panel)) ? m : NULL;
}

static void
failure (Manager *m, GError *error)
{
  g_clear_object (&m->cancel);
  gtk_widget_set_sensitive (m->body, TRUE);
  gtk_widget_set_sensitive (m->connect, TRUE);
  if (!error)
    message (m, "That address is not a folder.");
  else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
    message (m, "This protocol is unavailable. Check that its GVfs backend is installed.");
  else
    message (m, error->message);
}

static void
mounted (GObject *object, GAsyncResult *result, gpointer data)
{
  g_autoptr(AdwDialog) dialog = data;
  g_autoptr(GError) error = NULL;
  gboolean ok = g_file_mount_enclosing_volume_finish (G_FILE (object), result, &error);
  Manager *m = pending (dialog);
  if (!m)
    return;
  if (ok || g_error_matches (error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED))
    query (m, G_FILE (object));
  else
    failure (m, error);
}

static void
queried (GObject *object, GAsyncResult *result, gpointer data)
{
  g_autoptr(AdwDialog) dialog = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info = g_file_query_info_finish (G_FILE (object), result, &error);
  Manager *m = pending (dialog);
  if (!m)
    return;
  if (!m->mounting && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED))
    {
      m->mounting = TRUE;
      GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (m->panel));
      g_autoptr(GMountOperation) op = gtk_mount_operation_new (GTK_WINDOW (root));
      g_file_mount_enclosing_volume (G_FILE (object), G_MOUNT_MOUNT_NONE, op,
                                     m->cancel, mounted, g_object_ref (dialog));
      return;
    }
  if (!info || g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
    {
      failure (m, error);
      return;
    }
  file_panel_navigate (m->panel, G_FILE (object));
  if (g_getenv ("COMMANDER_TEST_KEY") && g_getenv ("COMMANDER_TEST_LOG"))
    g_print ("TEST-CONNECTION: opened\n");
  adw_dialog_close (dialog);
}

static void
query (Manager *m, GFile *file)
{
  g_file_query_info_async (file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, m->cancel, queried, g_object_ref (m->dialog));
}

static void
connect_uri (Manager *m, const char *uri)
{
  if (m->cancel || !uri)
    return;
  g_autoptr(GFile) file = g_file_new_for_uri (uri);
  m->cancel = g_cancellable_new ();
  m->mounting = FALSE;
  gtk_widget_set_sensitive (m->body, FALSE);
  gtk_widget_set_sensitive (m->connect, FALSE);
  message (m, "Connecting… Close this dialog to cancel.");
  query (m, file);
}

static void
connect_now (Manager *m)
{
  g_autofree char *uri = address (m);
  connect_uri (m, uri);
}

static void
load_row (AdwActionRow *row, Manager *m)
{
  char **values = g_object_get_data (G_OBJECT (row), "values");
  if (!m->selected)
    {
      connect_uri (m, values[1]);
      return;
    }
  g_autoptr(GFile) a = g_file_new_for_uri (values[1]);
  g_autoptr(GFile) b = g_file_new_for_uri (values[2]);
  m->selected (m->parent, a, b, values[3][0] - '0', g_str_equal (values[4], "1"));
  adw_dialog_close (m->dialog);
}

static void
fill_address (Manager *m, const char *uri)
{
  for (guint i = 0; schemes[i]; i++)
    if (g_strcmp0 (schemes[i], g_uri_peek_scheme (uri)) == 0)
      {
        gtk_drop_down_set_selected (GTK_DROP_DOWN (m->scheme), i);
        gtk_editable_set_text (GTK_EDITABLE (m->address), strstr (uri, "://") + 3);
        break;
      }
}

static void
edit_row (GtkButton *button, Manager *m)
{
  char **values = g_object_get_data (G_OBJECT (button), "values");
  g_free (m->editing);
  m->editing = g_strdup (values[0]);
  gtk_editable_set_text (GTK_EDITABLE (m->name), values[0]);
  if (m->address)
    fill_address (m, values[1]);
  gtk_button_set_label (GTK_BUTTON (m->save), "Update");
  gtk_widget_set_visible (m->reset, TRUE);
  message (m, m->selected ? "Update will replace this profile with the current folders and options." : "");
  gtk_widget_grab_focus (m->name);
}

static void
remove_row (GtkButton *button, Manager *m)
{
  char **values = g_object_get_data (G_OBJECT (button), "values");
  change_record (m, values[0], NULL);
}

static void
row_button (Manager *m, GtkWidget *row, const char *icon, const char *verb, GCallback callback)
{
  char **values = g_object_get_data (G_OBJECT (row), "values");
  g_autofree char *hint = g_strdup_printf ("%s %s", verb, values[0]);
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_set_tooltip_text (button, hint);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, hint, -1);
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (button, "flat");
  g_object_set_data (G_OBJECT (button), "values", values);
  g_signal_connect (button, "clicked", callback, m);
  adw_action_row_add_suffix (ADW_ACTION_ROW (row), button);
}

static void
populate (Manager *m)
{
  gtk_list_box_remove_all (GTK_LIST_BOX (m->list));
  g_autoptr(GVariant) saved = records (m);
  guint count = 0;
  for (gsize i = 0; i < g_variant_n_children (saved) && count < MAX_SAVED; i++)
    {
      g_autoptr(GVariant) item = g_variant_get_child_value (saved, i);
      g_auto(GStrv) values = g_variant_dup_strv (item, NULL);
      if (!valid_record (m, (const char *const *) values))
        continue;
      GtkWidget *row = adw_action_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), values[0]);
      adw_action_row_set_title_lines (ADW_ACTION_ROW (row), 1);
      g_autofree char *summary = m->selected ?
        g_strdup_printf ("%s%s\n%s\n%s", directions[values[3][0] - '0'],
                         values[4][0] == '1' ? " · SHA-256" : "", values[1], values[2])
        : g_strdup (values[1]);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), summary);
      adw_action_row_set_subtitle_lines (ADW_ACTION_ROW (row), m->selected ? 3 : 1);
      gtk_widget_set_tooltip_text (row, summary);
      g_object_set_data_full (G_OBJECT (row), "values", g_steal_pointer (&values),
                              (GDestroyNotify) g_strfreev);
      row_button (m, row, "document-edit-symbolic", "Edit", G_CALLBACK (edit_row));
      row_button (m, row, "user-trash-symbolic", "Remove", G_CALLBACK (remove_row));
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
      g_signal_connect (row, "activated", G_CALLBACK (load_row), m);
      gtk_list_box_append (GTK_LIST_BOX (m->list), row);
      count++;
    }
  gtk_widget_set_visible (m->list, count > 0);
}

static GtkWidget *
label (const char *text)
{
  GtkWidget *widget = gtk_label_new (text);
  gtk_label_set_wrap (GTK_LABEL (widget), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (widget), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_xalign (GTK_LABEL (widget), 0);
  return widget;
}

static GtkWidget *
entry (const char *hint, const char *name)
{
  GtkWidget *widget = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (widget), hint);
  gtk_widget_set_hexpand (widget, TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (widget), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
  return widget;
}

static void
protocol_changed (Manager *m)
{
  const char *examples[] = { "user@host:22/folder", "server/share", "host/collection", "host/collection" };
  guint protocol = gtk_drop_down_get_selected (GTK_DROP_DOWN (m->scheme));
  gtk_entry_set_placeholder_text (GTK_ENTRY (m->address), examples[protocol]);
  const char *text = gtk_editable_get_text (GTK_EDITABLE (m->address));
  if (strstr (text, "://"))
    {
      g_autofree char *bare = g_strdup (strstr (text, "://") + 3);
      gtk_editable_set_text (GTK_EDITABLE (m->address), bare);
    }
}

/* Pasting an address overrides the protocol selector. Keep the text
 * intact while it is being typed. A manual selection replaces the scheme. */
static void
address_changed (Manager *m)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (m->address));
  if (!strstr (text, "://"))
    return;
  g_autofree char *copy = g_strdup (text);
  const char *scheme = gio_scheme (g_uri_peek_scheme (g_strstrip (copy)));
  for (guint i = 0; schemes[i]; i++)
    if (!g_strcmp0 (scheme, schemes[i]))
      {
        g_signal_handlers_block_by_func (m->scheme, protocol_changed, m);
        gtk_drop_down_set_selected (GTK_DROP_DOWN (m->scheme), i);
        g_signal_handlers_unblock_by_func (m->scheme, protocol_changed, m);
        break;
      }
}

static void
build_manager (Manager *m, GtkWidget *parent)
{
  m->key = m->selected ? "sync-profiles" : "remote-connections";
  m->dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (m->dialog), "manager", m, manager_free);
  g_signal_connect_swapped (m->dialog, "closed", G_CALLBACK (closed), m);
  adw_dialog_set_title (m->dialog, m->selected ? "Sync profiles" : "Remote connections");
  adw_dialog_set_content_width (m->dialog, 530);
  adw_dialog_set_content_height (m->dialog, 430);
  AdwToolbarView *view = ADW_TOOLBAR_VIEW (adw_toolbar_view_new ());
  adw_dialog_set_child (m->dialog, GTK_WIDGET (view));
  GtkWidget *header = adw_header_bar_new ();
  adw_toolbar_view_add_top_bar (view, header);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  adw_toolbar_view_set_content (view, scroll);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (box, 16);
  gtk_widget_set_margin_end (box, 16);
  gtk_widget_set_margin_bottom (box, 16);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), box);
  m->body = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  m->status = label ("");
  gtk_widget_set_visible (m->status, FALSE);
  gtk_widget_add_css_class (m->status, "accent");
  gtk_box_append (GTK_BOX (box), m->status);
  gtk_box_append (GTK_BOX (box), m->body);

  GtkWidget *hint = label (m->selected ?
    "Save both folders, direction and checksum preference. Choose a profile to compare again. "
    "Different folders open in new tabs. Nothing is copied until you apply the plan." :
    "Enter a server or paste a full address. Sign in when prompted. Commander saves no passwords.");
  gtk_widget_add_css_class (hint, "dim-label");
  gtk_box_append (GTK_BOX (m->body), hint);
  if (!m->selected)
    {
      const char *protocols[] = { "SFTP", "SMB", "WebDAV (TLS)", "WebDAV", NULL };
      m->scheme = gtk_drop_down_new_from_strings (protocols);
      gtk_accessible_update_property (GTK_ACCESSIBLE (m->scheme), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      "Protocol", -1);
      m->address = entry ("user@host:22/folder", "Server address");
      gtk_entry_set_activates_default (GTK_ENTRY (m->address), TRUE);
      GtkWidget *server = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
      gtk_box_append (GTK_BOX (server), m->scheme);
      gtk_box_append (GTK_BOX (server), m->address);
      gtk_box_append (GTK_BOX (m->body), server);
      g_signal_connect_swapped (m->scheme, "notify::selected", G_CALLBACK (protocol_changed), m);
      g_signal_connect_swapped (m->address, "changed", G_CALLBACK (address_changed), m);
      m->connect = gtk_button_new_with_mnemonic ("_Connect");
      gtk_widget_add_css_class (m->connect, "suggested-action");
      adw_header_bar_pack_end (ADW_HEADER_BAR (header), m->connect);
      adw_dialog_set_default_widget (m->dialog, m->connect);
      g_signal_connect_swapped (m->connect, "clicked", G_CALLBACK (connect_now), m);
      GFile *current = file_panel_get_location (m->panel);
      if (current && !g_file_is_native (current))
        {
          g_autofree char *uri = g_file_get_uri (current);
          if (valid_uri (uri, FALSE))
            fill_address (m, uri);
        }
    }

  GtkWidget *save_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  m->name = entry (m->selected ? "Profile name" : "Name to save (optional)", "Name");
  gtk_entry_set_max_length (GTK_ENTRY (m->name), 80);
  g_signal_connect_swapped (m->name, "activate", G_CALLBACK (save), m);
  gtk_box_append (GTK_BOX (save_box), m->name);
  m->reset = gtk_button_new_with_label ("Cancel");
  gtk_widget_set_visible (m->reset, FALSE);
  g_signal_connect_swapped (m->reset, "clicked", G_CALLBACK (reset_form), m);
  gtk_box_append (GTK_BOX (save_box), m->reset);
  m->save = gtk_button_new_with_label (m->selected ? "Save profile" : "Save");
  g_signal_connect_swapped (m->save, "clicked", G_CALLBACK (save), m);
  gtk_box_append (GTK_BOX (save_box), m->save);
  gtk_box_append (GTK_BOX (m->body), save_box);

  m->list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (m->list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (m->list, "boxed-list");
  gtk_box_append (GTK_BOX (m->body), m->list);
  populate (m);
  adw_dialog_set_focus (m->dialog, m->selected ? m->name : m->address);
  adw_dialog_present (m->dialog, parent);
}

void
connections_show (FilePanel *panel)
{
  Manager *m = g_new0 (Manager, 1);
  m->panel = g_object_ref (panel);
  build_manager (m, GTK_WIDGET (panel));
  const char *test = g_getenv ("COMMANDER_TEST_CONNECTION");
  if (test && g_getenv ("COMMANDER_TEST_LOG") && g_getenv ("COMMANDER_TEST_KEY"))
    {
      gtk_editable_set_text (GTK_EDITABLE (m->address), test);
      connect_now (m);
    }
}

void
connections_show_profiles (AdwDialog *parent, GFile *a, GFile *b, guint mode,
                           gboolean checksum, SyncProfileSelected selected)
{
  Manager *m = g_new0 (Manager, 1);
  m->parent = g_object_ref (parent);
  m->uris[0] = g_file_get_uri (a);
  m->uris[1] = g_file_get_uri (b);
  m->mode = mode;
  m->checksum = checksum;
  m->selected = selected;
  build_manager (m, GTK_WIDGET (parent));
}
