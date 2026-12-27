#include "checksums.h"
#include "dialogs.h"

#define MAX_FILES 200
#define ATTRS "standard::type,standard::is-symlink,standard::size,id::file," \
              "etag::value,time::modified,time::modified-usec"
#define NOFOLLOW G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS

void
file_checksums_free (FileChecksums *result)
{
  g_free (result->sha256);
  g_free (result->sha512);
  g_free (result);
}

static gboolean
same_snapshot (GFileInfo *a, GFileInfo *b, guint64 bytes)
{
  return g_file_info_get_file_type (b) == G_FILE_TYPE_REGULAR &&
    !g_file_info_get_is_symlink (b) &&
    (!g_file_info_has_attribute (a, G_FILE_ATTRIBUTE_STANDARD_SIZE) ||
     (bytes == (guint64) g_file_info_get_size (a) && bytes == (guint64) g_file_info_get_size (b))) &&
    !g_strcmp0 (g_file_info_get_etag (a), g_file_info_get_etag (b)) &&
    !g_strcmp0 (g_file_info_get_attribute_string (a, G_FILE_ATTRIBUTE_ID_FILE),
                g_file_info_get_attribute_string (b, G_FILE_ATTRIBUTE_ID_FILE)) &&
    g_file_info_get_attribute_uint64 (a, G_FILE_ATTRIBUTE_TIME_MODIFIED) ==
      g_file_info_get_attribute_uint64 (b, G_FILE_ATTRIBUTE_TIME_MODIFIED) &&
    g_file_info_get_attribute_uint32 (a, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC) ==
      g_file_info_get_attribute_uint32 (b, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
}

FileChecksums *
file_checksums_read (GFile *file, gint *progress, GCancellable *cancel, GError **error)
{
  g_autoptr(GFileInfo) before = g_file_query_info (file, ATTRS, NOFOLLOW, cancel, error);
  if (!before)
    return NULL;
  if (g_file_info_get_file_type (before) != G_FILE_TYPE_REGULAR ||
      g_file_info_get_is_symlink (before))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE,
                           "Choose a regular file. Folders and links are skipped.");
      return NULL;
    }
  g_autoptr(GFileInputStream) stream = g_file_read (file, cancel, error);
  if (!stream)
    return NULL;
  g_autoptr(GChecksum) sha256 = g_checksum_new (G_CHECKSUM_SHA256);
  g_autoptr(GChecksum) sha512 = g_checksum_new (G_CHECKSUM_SHA512);
  guint8 buf[65536];
  goffset size = g_file_info_has_attribute (before, G_FILE_ATTRIBUTE_STANDARD_SIZE)
    ? g_file_info_get_size (before) : -1;
  guint64 bytes = 0;
  gssize n;
  while ((n = g_input_stream_read (G_INPUT_STREAM (stream), buf, sizeof buf, cancel, error)) > 0)
    {
      bytes += n;
      if (size >= 0 && bytes > (guint64) size)
        break;
      g_checksum_update (sha256, buf, n);
      g_checksum_update (sha512, buf, n);
      if (progress && size > 0)
        g_atomic_int_set (progress, (gint) (bytes * 100.0 / size));
    }
  if (n < 0 || !g_input_stream_close (G_INPUT_STREAM (stream), cancel, error))
    return NULL;
  g_autoptr(GFileInfo) after = g_file_query_info (file, ATTRS, NOFOLLOW, cancel, error);
  if (!after)
    return NULL;
  if (!same_snapshot (before, after, bytes))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                           "The file changed while reading. Try again.");
      return NULL;
    }
  FileChecksums *result = g_new (FileChecksums, 1);
  result->sha256 = g_strdup (g_checksum_get_string (sha256));
  result->sha512 = g_strdup (g_checksum_get_string (sha512));
  return result;
}

typedef struct
{
  GFile *file;
  FileChecksums *digests;
  GError *error;
} Item;

typedef struct
{
  GWeakRef dialog;
  GPtrArray *items;
  gint index, percent;
} Job;

typedef struct
{
  GtkWidget *algorithm, *expected, *feedback, *list, *spinner;
  GTask *task;
  guint timer;
  gboolean ready;
} Checksums;

static void
item_free (gpointer data)
{
  Item *item = data;
  g_object_unref (item->file);
  g_clear_pointer (&item->digests, file_checksums_free);
  g_clear_error (&item->error);
  g_free (item);
}

static void
job_free (gpointer data)
{
  Job *job = data;
  g_ptr_array_unref (job->items);
  g_weak_ref_clear (&job->dialog);
  g_free (job);
}

static void
stop_job (Checksums *view)
{
  g_clear_handle_id (&view->timer, g_source_remove);
  g_cancellable_cancel (g_task_get_cancellable (view->task));
}

static void
view_free (gpointer data)
{
  Checksums *view = data;
  stop_job (view);
  g_object_unref (view->task);
  g_free (view);
}

static void
worker (GTask *task, gpointer unused G_GNUC_UNUSED, gpointer data, GCancellable *cancel)
{
  Job *job = data;
  for (guint i = 0; i < job->items->len; i++)
    {
      if (g_task_return_error_if_cancelled (task))
        return;
      g_atomic_int_set (&job->percent, 0);
      g_atomic_int_set (&job->index, i);
      Item *item = g_ptr_array_index (job->items, i);
      item->digests = file_checksums_read (item->file, &job->percent, cancel, &item->error);
    }
  g_task_return_boolean (task, TRUE);
}

static gboolean
progress_note (gpointer data)
{
  Checksums *view = data;
  Job *job = g_task_get_task_data (view->task);
  g_autofree char *message = g_strdup_printf ("Reading file %d of %u · %d%%",
    g_atomic_int_get (&job->index) + 1, job->items->len, g_atomic_int_get (&job->percent));
  gtk_label_set_text (GTK_LABEL (view->feedback), message);
  return G_SOURCE_CONTINUE;
}

static void
copy_digest (GtkButton *button, GtkLabel *digest)
{
  GtkWidget *widget = GTK_WIDGET (button);
  gdk_clipboard_set_text (gtk_widget_get_clipboard (widget), gtk_label_get_text (digest));
  dialogs_toast (GTK_WIDGET (gtk_widget_get_root (widget)), "Checksum copied");
}

static void
append_item (Checksums *view, Item *item)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_top (box, 8);
  gtk_widget_set_margin_bottom (box, 8);
  gtk_widget_set_margin_start (box, 10);
  gtk_widget_set_margin_end (box, 10);
  GtkWidget *column = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_set_hexpand (column, TRUE);
  gtk_box_append (GTK_BOX (box), column);
  g_autofree char *path = g_file_get_parse_name (item->file);
  GtkWidget *label = gtk_label_new (path);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_single_line_mode (GTK_LABEL (label), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_add_css_class (label, "heading");
  dialogs_enable_overflow_tooltip (label);
  gtk_box_append (GTK_BOX (column), label);
  GtkWidget *text = gtk_label_new (item->error ? item->error->message : NULL);
  gtk_label_set_xalign (GTK_LABEL (text), 0);
  gtk_label_set_wrap (GTK_LABEL (text), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (text), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_selectable (GTK_LABEL (text), TRUE);
  gtk_widget_add_css_class (text, item->error ? "error" : "monospace");
  gtk_widget_add_css_class (text, "caption");
  gtk_box_append (GTK_BOX (column), text);
  if (item->digests)
    {
      /* Do not show Pango's automatic hyphens inside a wrapped digest. */
      g_autoptr(PangoAttrList) attrs = pango_attr_list_new ();
      pango_attr_list_insert (attrs, pango_attr_insert_hyphens_new (FALSE));
      gtk_label_set_attributes (GTK_LABEL (text), attrs);
      GtkWidget *match = gtk_image_new_from_icon_name ("object-select-symbolic");
      gtk_widget_set_tooltip_text (match, "Checksum matches");
      gtk_accessible_update_property (GTK_ACCESSIBLE (match), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      "Checksum matches", -1);
      gtk_widget_add_css_class (match, "success");
      gtk_widget_set_visible (match, FALSE);
      gtk_box_append (GTK_BOX (box), match);
      g_object_set_data (G_OBJECT (text), "match", match);
      GtkWidget *copy = gtk_button_new_from_icon_name ("edit-copy-symbolic");
      gtk_widget_set_tooltip_text (copy, "Copy checksum");
      gtk_accessible_update_property (GTK_ACCESSIBLE (copy), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      "Copy checksum", -1);
      gtk_widget_set_valign (copy, GTK_ALIGN_CENTER);
      g_signal_connect (copy, "clicked", G_CALLBACK (copy_digest), text);
      gtk_box_append (GTK_BOX (box), copy);
    }
  GtkWidget *row = gtk_list_box_row_new ();
  g_object_set_data (G_OBJECT (row), "digest", text);
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), box);
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
  gtk_list_box_append (GTK_LIST_BOX (view->list), row);
}

/* Never report a match for a partial digest, even when the clipboard
 * contains a checksum followed by a filename. */
static void
verify (Checksums *view)
{
  if (!view->ready)
    return;
  gboolean sha512 = gtk_drop_down_get_selected (GTK_DROP_DOWN (view->algorithm)) == 1;
  g_autofree char *input = g_strdup (gtk_editable_get_text (GTK_EDITABLE (view->expected)));
  g_strstrip (input);
  guint length = sha512 ? 128 : 64;
  gboolean valid = strlen (input) == length && strspn (input, "0123456789abcdefABCDEF") == length;
  guint matches = 0, success = 0;
  Job *job = g_task_get_task_data (view->task);
  for (guint i = 0; i < job->items->len; i++)
    {
      Item *item = g_ptr_array_index (job->items, i);
      if (!item->digests)
        continue;
      success++;
      const char *digest = sha512 ? item->digests->sha512 : item->digests->sha256;
      GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (view->list), i);
      GtkLabel *label = g_object_get_data (G_OBJECT (row), "digest");
      if (g_strcmp0 (gtk_label_get_text (label), digest))
        gtk_label_set_text (label, digest);
      gtk_widget_remove_css_class (GTK_WIDGET (label), "success");
      gboolean equal = valid && !g_ascii_strcasecmp (input, digest);
      gtk_widget_set_visible (g_object_get_data (G_OBJECT (label), "match"), equal);
      if (equal)
        {
          matches++;
          gtk_widget_add_css_class (GTK_WIDGET (label), "success");
        }
    }
  g_autoptr(GString) message = g_string_new (NULL);
  if (!success)
    g_string_append (message, "No checksums available");
  else if (!*input)
    g_string_append_printf (message, "%u checksum%s ready", success, success == 1 ? "" : "s");
  else if (!valid)
    g_string_append_printf (message, "Enter %u hexadecimal characters", length);
  else if (!matches)
    g_string_append (message, "No checksum matches");
  else if (success == 1)
    g_string_append (message, "Checksum matches");
  else
    g_string_append_printf (message, "%u of %u checksums match", matches, success);
  if (success != job->items->len)
    g_string_append_printf (message, " · %u skipped", job->items->len - success);
  gtk_label_set_text (GTK_LABEL (view->feedback), message->str);
}

static void
job_done (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer unused G_GNUC_UNUSED)
{
  GTask *task = G_TASK (result);
  Job *job = g_task_get_task_data (task);
  g_autoptr(AdwDialog) dialog = g_weak_ref_get (&job->dialog);
  if (!dialog || !g_task_propagate_boolean (task, NULL))
    return;
  Checksums *view = g_object_get_data (G_OBJECT (dialog), "checksums");
  g_clear_handle_id (&view->timer, g_source_remove);
  gtk_widget_set_visible (view->spinner, FALSE);
  for (guint i = 0; i < job->items->len; i++)
    append_item (view, g_ptr_array_index (job->items, i));
  view->ready = TRUE;
  verify (view);
}

void
checksums_show (FilePanel *panel)
{
  guint count = file_panel_count_selected (panel);
  if (count == 0 || count > MAX_FILES)
    {
      dialogs_show_message (GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (panel))), "File checksums",
                            "Select between 1 and 200 regular files.");
      return;
    }
  GList *files = file_panel_get_selected_files (panel);
  Job *job = g_new0 (Job, 1);
  job->items = g_ptr_array_new_with_free_func (item_free);
  for (GList *p = files; p; p = p->next)
    {
      Item *item = g_new0 (Item, 1);
      item->file = p->data;
      g_ptr_array_add (job->items, item);
    }
  g_list_free (files);
  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "File checksums");
  adw_dialog_set_content_width (dialog, 650);
  adw_dialog_set_content_height (dialog, 440);
  g_weak_ref_init (&job->dialog, dialog);
  Checksums *view = g_new0 (Checksums, 1);
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  view->task = g_task_new (NULL, cancel, job_done, NULL);
  g_task_set_task_data (view->task, job, job_free);
  g_object_set_data_full (G_OBJECT (dialog), "checksums", view, view_free);
  g_signal_connect_swapped (dialog, "closed", G_CALLBACK (stop_job), view);

  GtkWidget *toolbar = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), adw_header_bar_new ());
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start (box, 14);
  gtk_widget_set_margin_end (box, 14);
  gtk_widget_set_margin_bottom (box, 14);
  GtkWidget *controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  const char *algorithms[] = { "SHA-256", "SHA-512", NULL };
  view->algorithm = gtk_drop_down_new_from_strings (algorithms);
  gtk_widget_set_tooltip_text (view->algorithm, "Checksum algorithm");
  gtk_box_append (GTK_BOX (controls), view->algorithm);
  g_signal_connect_swapped (view->algorithm, "notify::selected", G_CALLBACK (verify), view);
  view->expected = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (view->expected), "Paste expected checksum");
  gtk_accessible_update_property (GTK_ACCESSIBLE (view->expected), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  "Expected checksum", -1);
  gtk_widget_set_hexpand (view->expected, TRUE);
  gtk_box_append (GTK_BOX (controls), view->expected);
  g_signal_connect_swapped (view->expected, "changed", G_CALLBACK (verify), view);
  gtk_box_append (GTK_BOX (box), controls);
  view->spinner = gtk_spinner_new ();
  gtk_spinner_start (GTK_SPINNER (view->spinner));
  gtk_box_append (GTK_BOX (box), view->spinner);
  view->feedback = gtk_label_new ("Calculating checksums…");
  gtk_label_set_wrap (GTK_LABEL (view->feedback), TRUE);
  gtk_widget_add_css_class (view->feedback, "heading");
  gtk_box_append (GTK_BOX (box), view->feedback);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  view->list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (view->list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (view->list, "boxed-list");
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), view->list);
  gtk_box_append (GTK_BOX (box), scroll);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), box);
  adw_dialog_set_child (dialog, toolbar);
  adw_dialog_present (dialog, GTK_WIDGET (panel));
  gtk_widget_grab_focus (view->expected);
  view->timer = g_timeout_add (200, progress_note, view);
  g_task_run_in_thread (view->task, worker);
}
