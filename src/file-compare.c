#include "file-compare.h"
#include "viewer.h"

#include <adwaita.h>
#include <string.h>

/* Bound both the GTK buffers and the quadratic work of aligning lines.
 * The largest alignment table is about 12 MiB. */
#define MAX_BYTES (1024 * 1024)
#define MAX_LINES 2500
#define MAX_LINE_BYTES 8192

typedef struct
{
  char *data;
  gsize size;
  char **lines;
  guint count;
} Input;

typedef struct
{
  GString *text[2];
  GArray *changes; /* start and end rows of each contiguous change */
  char *summary;
} Result;

typedef struct
{
  guint first, end;
} Change;

static void
result_free (gpointer data)
{
  Result *r = data;
  for (int i = 0; i < 2; i++)
    g_string_free (r->text[i], TRUE);
  g_array_unref (r->changes);
  g_free (r->summary);
  g_free (r);
}

static void
input_clear (Input *input)
{
  g_free (input->data);
  g_free (input->lines);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC (Input, input_clear)

static gboolean
read_input (GFile *file, Input *input, GCancellable *cancel, GError **error)
{
  g_autoptr (GFileInfo) info = g_file_query_info (
    file, "standard::type", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, error);
  if (!info)
    return FALSE;
  if (g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE,
                           "Select two regular files to compare.");
      return FALSE;
    }

  g_autoptr (GFileInputStream) stream = g_file_read (file, cancel, error);
  if (!stream)
    return FALSE;
  input->data = g_malloc (MAX_BYTES + 1);
  if (!g_input_stream_read_all (G_INPUT_STREAM (stream), input->data,
                                MAX_BYTES + 1, &input->size, cancel, error))
    return FALSE;
  if (input->size > MAX_BYTES)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Side-by-side comparison supports files up to 1 MiB.");
      return FALSE;
    }
  input->data[input->size] = 0;
  return TRUE;
}

static gboolean
split_input (Input *input)
{
  /* Keep a final empty sentinel to expose missing newlines in the diff.
   * The sentinel itself doesn't count against the line limit. */
  input->lines = g_new (char *, MAX_LINES + 1);
  if (!input->size)
    return TRUE;
  char *line = input->data;
  for (;;)
    {
      if (input->count == MAX_LINES && *line)
        return FALSE;
      input->lines[input->count++] = line;
      char *end = strchr (line, '\n');
      if (!end)
        return strlen (line) <= MAX_LINE_BYTES;
      if (end - line > MAX_LINE_BYTES)
        return FALSE;
      *end = '\0';
      line = end + 1;
    }
}

static void
append_line (GString *text, const Input *input, guint index, gboolean blank)
{
  if (blank)
    g_string_append (text, "       \n");
  else
    {
      g_string_append_printf (text, "%4u   ", index + 1);
      const char *line = input->lines[index];
      /* Expose CRLF vs LF and other Unicode line separators without
       * letting either text view create an extra unmatched row. */
      for (const char *p = line; *p; p = g_utf8_next_char (p))
        {
          gunichar c = g_utf8_get_char (p);
          if (c == '\r' || c == 0x2028 || c == 0x2029)
            g_string_append_unichar (text, 0x21b5);
          else
            g_string_append_unichar (text, c);
        }
      g_string_append_c (text, '\n');
    }
}

/* Longest common subsequence. Align runs of adjacent removals and
 * insertions as replacements, padding the shorter side with empty rows. */
static gboolean
align_lines (Result *out, Input *a, Input *b, GCancellable *cancel)
{
  guint width = b->count + 1;
  g_autofree guint16 *scores = g_new0 (guint16, (a->count + 1) * width);
  g_autofree guint *hash_a = g_new (guint, a->count);
  g_autofree guint *hash_b = g_new (guint, b->count);
  for (guint i = 0; i < a->count; i++)
    hash_a[i] = g_str_hash (a->lines[i]);
  for (guint i = 0; i < b->count; i++)
    hash_b[i] = g_str_hash (b->lines[i]);
  for (int i = (int) a->count - 1; i >= 0; i--)
    {
      if (g_cancellable_is_cancelled (cancel))
        return FALSE;
      for (int j = (int) b->count - 1; j >= 0; j--)
        {
          guint pos = i * width + j;
          scores[pos] = hash_a[i] == hash_b[j] && !strcmp (a->lines[i], b->lines[j])
                      ? scores[pos + width + 1] + 1
                      : MAX (scores[pos + width], scores[pos + 1]);
        }
    }

  guint i = 0, j = 0, row = 0;
  while (i < a->count || j < b->count)
    {
      if (g_cancellable_is_cancelled (cancel))
        return FALSE;
      if (i < a->count && j < b->count && !strcmp (a->lines[i], b->lines[j]))
        {
          append_line (out->text[0], a, i++, FALSE);
          append_line (out->text[1], b, j++, FALSE);
          row++;
          continue;
        }
      guint start_a = i, start_b = j;
      while (i < a->count || j < b->count)
        {
          if (i < a->count && j < b->count && !strcmp (a->lines[i], b->lines[j]))
            break;
          guint pos = i * width + j;
          if (j == b->count || (i < a->count && scores[pos + width] >= scores[pos + 1]))
            i++;
          else
            j++;
        }
      guint height = MAX (i - start_a, j - start_b);
      Change change = { row, row + height };
      g_array_append_val (out->changes, change);
      for (guint k = 0; k < height; k++)
        {
          append_line (out->text[0], a, start_a + k, start_a + k >= i);
          append_line (out->text[1], b, start_b + k, start_b + k >= j);
        }
      row += height;
    }
  return TRUE;
}

static void
compare_worker (GTask *task, gpointer left, gpointer right, GCancellable *cancel)
{
  g_auto (Input) a = {0}, b = {0};
  g_autoptr (GError) error = NULL;
  if (!read_input (left, &a, cancel, &error) || !read_input (right, &b, cancel, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  Result *out = g_new0 (Result, 1);
  out->text[0] = g_string_new (NULL);
  out->text[1] = g_string_new (NULL);
  out->changes = g_array_new (FALSE, FALSE, sizeof (Change));
  gboolean equal = a.size == b.size && !memcmp (a.data, b.data, a.size);
  if (!g_utf8_validate (a.data, a.size, NULL) || !g_utf8_validate (b.data, b.size, NULL))
    {
      gsize offset = 0;
      while (offset < MIN (a.size, b.size) && a.data[offset] == b.data[offset])
        offset++;
      out->summary = equal ? g_strdup ("Binary files are identical") :
        g_strdup_printf ("Binary files differ · First difference at byte %" G_GSIZE_FORMAT,
                         offset + 1);
      g_string_append_printf (out->text[0], "%" G_GSIZE_FORMAT " bytes", a.size);
      g_string_append_printf (out->text[1], "%" G_GSIZE_FORMAT " bytes", b.size);
    }
  else if (!split_input (&a) || !split_input (&b))
    out->summary = g_strdup_printf ("Files %s · Preview limited to %d lines and %d bytes per line",
                                    equal ? "are identical" : "differ", MAX_LINES, MAX_LINE_BYTES);
  else if (!align_lines (out, &a, &b, cancel))
    {
      result_free (out);
      g_task_return_error_if_cancelled (task);
      return;
    }
  else if (equal)
    out->summary = g_strdup ("Files are identical");
  g_task_return_pointer (task, out, result_free);
}

typedef struct
{
  GCancellable *cancel;
  GtkTextView *views[2];
  GtkWidget *status, *previous, *next;
  GArray *changes;
  guint index;
} Comparison;

static void
comparison_free (gpointer data)
{
  Comparison *self = data;
  g_cancellable_cancel (self->cancel);
  g_object_unref (self->cancel);
  g_clear_pointer (&self->changes, g_array_unref);
  g_free (self);
}

static gboolean
scroll_change (gpointer data)
{
  GtkTextView *view = GTK_TEXT_VIEW (data);
  if (gtk_widget_get_mapped (GTK_WIDGET (view)))
    {
      GtkTextBuffer *buffer = gtk_text_view_get_buffer (view);
      gtk_text_view_scroll_to_mark (view, gtk_text_buffer_get_insert (buffer),
                                    0, TRUE, 0, 0.3);
    }
  return G_SOURCE_REMOVE;
}

static void
show_change (Comparison *self)
{
  Change change = g_array_index (self->changes, Change, self->index);
  g_autofree char *status = g_strdup_printf ("Change %u of %u", self->index + 1,
                                             self->changes->len);
  gtk_label_set_text (GTK_LABEL (self->status), status);
  for (int side = 0; side < 2; side++)
    {
      GtkTextBuffer *buffer = gtk_text_view_get_buffer (self->views[side]);
      GtkTextIter iter, end;
      gtk_text_buffer_get_bounds (buffer, &iter, &end);
      gtk_text_buffer_remove_tag_by_name (buffer, "current-change", &iter, &end);
      gtk_text_buffer_get_iter_at_line (buffer, &iter, change.first);
      gtk_text_buffer_get_iter_at_line (buffer, &end, change.end);
      gtk_text_buffer_apply_tag_by_name (buffer, "current-change", &iter, &end);
      gtk_text_buffer_place_cursor (buffer, &iter);
    }
  /* Let the views lay out the buffers before scrolling. The second
   * view follows the first through the linked vertical adjustments. */
  g_idle_add_full (G_PRIORITY_LOW, scroll_change, g_object_ref (self->views[0]), g_object_unref);
}

static void
step_change (GtkButton *button, Comparison *self)
{
  guint n = self->changes->len;
  self->index = (self->index + (GTK_WIDGET (button) == self->next ? 1 : n - 1)) % n;
  show_change (self);
}

static gboolean
display_comparison (GtkWidget *dialog, GdkFrameClock *clock, gpointer data)
{
  (void) clock;
  GTask *task = G_TASK (data);
  if (g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    return G_SOURCE_REMOVE;
  Comparison *self = g_object_get_data (G_OBJECT (dialog), "file-comparison");
  /* A small file can finish before the first allocation. Scrolling
   * to a change in a zero-sized view can leave both panes blank. */
  for (int i = 0; i < 2; i++)
    if (gtk_widget_get_height (GTK_WIDGET (self->views[i])) == 0)
      return G_SOURCE_CONTINUE;
  g_autoptr (GError) error = NULL;
  Result *out = g_task_propagate_pointer (task, &error);
  if (!out)
    gtk_label_set_text (GTK_LABEL (self->status), error->message);
  else
    {
      for (int side = 0; side < 2; side++)
        {
          GtkTextBuffer *buffer = gtk_text_view_get_buffer (self->views[side]);
          gtk_text_buffer_set_text (buffer, out->text[side]->str, out->text[side]->len);
          GdkRGBA color;
          gdk_rgba_parse (&color, side ? "rgba(46,194,126,0.22)" : "rgba(237,94,86,0.22)");
          GtkTextTag *tag = gtk_text_buffer_create_tag (buffer, NULL,
                                                        "paragraph-background-rgba", &color, NULL);
          color.alpha = 0.39;
          gtk_text_buffer_create_tag (buffer, "current-change",
                                      "paragraph-background-rgba", &color, NULL);
          for (guint i = 0; i < out->changes->len; i++)
            {
              Change change = g_array_index (out->changes, Change, i);
              GtkTextIter start, end;
              gtk_text_buffer_get_iter_at_line (buffer, &start, change.first);
              gtk_text_buffer_get_iter_at_line (buffer, &end, change.end);
              gtk_text_buffer_apply_tag (buffer, tag, &start, &end);
            }
        }
      self->changes = g_array_ref (out->changes);
      if (out->summary)
        gtk_label_set_text (GTK_LABEL (self->status), out->summary);
      else
        {
          gtk_widget_set_sensitive (self->previous, self->changes->len > 1);
          gtk_widget_set_sensitive (self->next, self->changes->len > 1);
          show_change (self);
        }
      result_free (out);
    }
  if (g_getenv ("COMMANDER_TEST_LOG"))
    g_print ("TEST-COMPARE: %s\n", gtk_label_get_text (GTK_LABEL (self->status)));
  return G_SOURCE_REMOVE;
}

static void
compared (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source;
  GWeakRef *ref = data;
  g_autoptr (AdwDialog) dialog = g_weak_ref_get (ref);
  g_weak_ref_clear (ref);
  g_free (ref);
  if (!dialog ||
      g_cancellable_is_cancelled (g_task_get_cancellable (G_TASK (result))))
    return;
  gtk_widget_add_tick_callback (GTK_WIDGET (dialog), display_comparison,
                                g_object_ref (result), g_object_unref);
}

static GtkWidget *
build_side (Comparison *self, guint side, GFile *file)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  g_autofree char *path = g_file_get_parse_name (file);
  g_autofree char *basename = g_file_get_basename (file);
  g_autofree char *title = g_filename_display_name (basename);
  GtkWidget *label = gtk_label_new (title);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_tooltip_text (label, path);
  gtk_widget_add_css_class (label, "heading");
  gtk_box_append (GTK_BOX (box), label);
  g_autoptr (GFile) parent = g_file_get_parent (file);
  g_autofree char *location = parent ? g_file_get_parse_name (parent) : NULL;
  GtkWidget *folder = gtk_label_new (location);
  gtk_widget_add_css_class (folder, "dim-label");
  gtk_widget_add_css_class (folder, "caption");
  gtk_label_set_ellipsize (GTK_LABEL (folder), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_tooltip_text (folder, location);
  gtk_box_append (GTK_BOX (box), folder);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_scrolled_window_set_has_frame (GTK_SCROLLED_WINDOW (scroll), TRUE);
  GtkTextView *view = self->views[side] = GTK_TEXT_VIEW (gtk_text_view_new ());
  gtk_text_view_set_editable (view, FALSE);
  gtk_text_view_set_monospace (view, TRUE);
  gtk_text_view_set_left_margin (view, 8);
  gtk_text_view_set_top_margin (view, 8);
  gtk_text_view_set_cursor_visible (view, FALSE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), GTK_WIDGET (view));
  gtk_box_append (GTK_BOX (box), scroll);
  return box;
}

/* Let each image keep its own zoom, pan, rotation and metadata controls.
 * The folder labels disambiguate equal names in different directories. */
static void
compare_images (GtkWidget *parent, GFile *left, GFile *right)
{
  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Compare images");
  adw_dialog_set_content_width (dialog, 1050);
  adw_dialog_set_content_height (dialog, 670);
  gtk_widget_set_size_request (GTK_WIDGET (dialog), 280, 300);
  GtkWidget *toolbar = adw_toolbar_view_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), adw_header_bar_new ());
  GtkWidget *sides = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (sides), TRUE);
  AdwBreakpoint *narrow = adw_breakpoint_new (adw_breakpoint_condition_parse ("max-width: 575px"));
  adw_breakpoint_add_setters (narrow, G_OBJECT (sides), "orientation", GTK_ORIENTATION_VERTICAL, NULL);
  adw_dialog_add_breakpoint (dialog, narrow);
  GFile *files[] = { left, right };
  for (int i = 0; i < 2; i++)
    {
      g_autofree char *base = g_file_get_basename (files[i]);
      g_autofree char *name = g_filename_display_name (base);
      g_autoptr(GFile) folder = g_file_get_parent (files[i]);
      g_autofree char *path = folder ? g_file_get_parse_name (folder) : NULL;
      GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 5);
      GtkWidget *label = gtk_label_new (path);
      gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
      gtk_widget_set_tooltip_text (label, path);
      gtk_widget_add_css_class (label, "caption");
      gtk_widget_add_css_class (label, "dim-label");
      gtk_box_append (GTK_BOX (box), label);
      GtkWidget *preview = viewer_preview_new (files[i], name);
      gtk_widget_set_vexpand (preview, TRUE);
      gtk_box_append (GTK_BOX (box), preview);
      gtk_box_append (GTK_BOX (sides), box);
    }
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), sides);
  adw_dialog_set_child (dialog, toolbar);
  adw_dialog_present (dialog, parent);
}

void
file_compare_show (GtkWidget *parent, GFile *left, GFile *right)
{
  if (viewer_file_is_image (left) && viewer_file_is_image (right))
    {
      compare_images (parent, left, right);
      return;
    }
  Comparison *self = g_new0 (Comparison, 1);
  self->cancel = g_cancellable_new ();
  AdwDialog *dialog = adw_dialog_new ();
  g_object_set_data_full (G_OBJECT (dialog), "file-comparison", self, comparison_free);
  g_signal_connect_swapped (dialog, "closed", G_CALLBACK (g_cancellable_cancel), self->cancel);
  adw_dialog_set_title (dialog, "Compare files");
  gtk_widget_set_size_request (GTK_WIDGET (dialog), 280, 340);
  adw_dialog_set_content_width (dialog, 940);
  adw_dialog_set_content_height (dialog, 600);
  GtkWidget *toolbar = adw_toolbar_view_new ();
  GtkWidget *bar = adw_header_bar_new ();
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), bar);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start (box, 12);
  gtk_widget_set_margin_end (box, 12);
  gtk_widget_set_margin_bottom (box, 12);
  GtkWidget *controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  self->status = gtk_label_new ("Comparing…");
  gtk_label_set_wrap (GTK_LABEL (self->status), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (self->status), PANGO_WRAP_WORD_CHAR);
  gtk_widget_set_hexpand (self->status, TRUE);
  gtk_label_set_xalign (GTK_LABEL (self->status), 0);
  gtk_box_append (GTK_BOX (controls), self->status);
  self->previous = gtk_button_new_from_icon_name ("go-up-symbolic");
  self->next = gtk_button_new_from_icon_name ("go-down-symbolic");
  gtk_widget_set_tooltip_text (self->previous, "Previous change");
  gtk_widget_set_tooltip_text (self->next, "Next change");
  GtkWidget *buttons[] = { self->previous, self->next };
  for (guint i = 0; i < G_N_ELEMENTS (buttons); i++)
    {
      gtk_widget_set_sensitive (buttons[i], FALSE);
      g_signal_connect (buttons[i], "clicked", G_CALLBACK (step_change), self);
      gtk_box_append (GTK_BOX (controls), buttons[i]);
    }
  gtk_box_append (GTK_BOX (box), controls);
  GtkWidget *sides = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (sides), TRUE);
  /* When line numbers alone take much of a column, give each file
   * the full width and keep the two vertical scroll positions linked. */
  AdwBreakpoint *narrow = adw_breakpoint_new (
    adw_breakpoint_condition_parse ("max-width: 660px"));
  adw_breakpoint_add_setters (narrow, G_OBJECT (sides), "orientation", GTK_ORIENTATION_VERTICAL, NULL);
  adw_dialog_add_breakpoint (dialog, narrow);
  gtk_box_append (GTK_BOX (sides), build_side (self, 0, left));
  gtk_box_append (GTK_BOX (sides), build_side (self, 1, right));
  g_object_bind_property (gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (self->views[0])),
                          "value",
                          gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (self->views[1])),
                          "value", G_BINDING_BIDIRECTIONAL);
  gtk_box_append (GTK_BOX (box), sides);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), box);
  adw_dialog_set_child (dialog, toolbar);
  adw_dialog_present (dialog, parent);

  GWeakRef *ref = g_new (GWeakRef, 1);
  g_weak_ref_init (ref, dialog);
  g_autoptr (GTask) task = g_task_new (left, self->cancel, compared, ref);
  g_task_set_task_data (task, g_object_ref (right), g_object_unref);
  g_task_run_in_thread (task, compare_worker);
}
