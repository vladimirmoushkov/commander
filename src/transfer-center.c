#include "transfer-center.h"
#include <adwaita.h>

#define MAX_RECENT 32

/* Only the queue owns live jobs. This widget may discard a result at any
 * time without interrupting the queue or removing an undo history entry. */
typedef struct
{
  GtkWidget *root, *toggle, *arrow, *summary, *clear, *dismiss;
  GtkWidget *scroll, *rows, *divider, *recent, *empty;
  guint count, delay;
  gboolean paused, attention, expanded, collapsed;
  GWeakRef previous_focus;
} TransferCenter;

static TransferCenter *center;

static void
center_free (gpointer data)
{
  TransferCenter *self = data;
  g_clear_handle_id (&self->delay, g_source_remove);
  g_weak_ref_clear (&self->previous_focus);
  if (center == self)
    center = NULL;
  g_free (self);
}

GtkWidget *
transfer_center_rows (void)
{
  return center ? center->rows : NULL;
}

gboolean
transfer_center_has_focus (void)
{
  GtkRoot *root = center ? gtk_widget_get_root (center->root) : NULL;
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  return focus && gtk_widget_is_ancestor (focus, center->root);
}

void
transfer_center_remove_row (GtkWidget *row)
{
  if (!center || gtk_widget_get_parent (row) != center->rows)
    return;

  /* Do not leave GTK without a focus widget during the panel reload.
   * Transfer controls can disappear while the user is operating them. */
  GtkRoot *root = gtk_widget_get_root (row);
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  if (focus && gtk_widget_is_ancestor (focus, row))
    gtk_widget_grab_focus (center->toggle);
  gtk_box_remove (GTK_BOX (center->rows), row);
}

static void
refresh (TransferCenter *self)
{
  guint n = 0, failed = 0, skipped = 0;
  for (GtkWidget *row = gtk_widget_get_first_child (self->recent); row;
       row = gtk_widget_get_next_sibling (row))
    {
      TransferResult result = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (row), "result"));
      failed += result == TRANSFER_FAILED;
      skipped += result == TRANSFER_SKIPPED;
      n++;
    }
  gboolean running = self->count > 0;
  gboolean visible = self->expanded || self->attention || (running && !self->delay);
  gboolean show_list = self->expanded || (running && !self->collapsed);
  g_autoptr (GString) text = g_string_new ("Transfers");
  if (running)
    {
      g_string_append (text, self->paused ? "   ·   Paused" : "   ·   1 running");
      if (self->count > 1)
        g_string_append_printf (text, "   ·   %u queued", self->count - 1);
    }
  else
    {
      if (n)
        g_string_append_printf (text, "   ·   %u recent", n);
      else
        g_string_append (text, "   ·   No active transfers");
    }
  if (failed)
    g_string_append_printf (text, "   ·   %u failed", failed);
  if (skipped)
    g_string_append_printf (text, "   ·   %u skipped", skipped);
  gtk_label_set_text (GTK_LABEL (self->summary), text->str);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->toggle),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, text->str, -1);
  gtk_image_set_from_icon_name (GTK_IMAGE (self->arrow),
                                show_list ? "pan-down-symbolic" : "pan-end-symbolic");
  gtk_accessible_update_state (GTK_ACCESSIBLE (self->toggle),
                               GTK_ACCESSIBLE_STATE_EXPANDED, show_list, -1);
  gtk_widget_set_tooltip_text (self->toggle, show_list ? "Collapse transfers" : "Show transfers");
  gtk_widget_set_visible (self->empty, !running && !n);
  gtk_widget_set_visible (self->divider, running && n);
  gtk_widget_set_visible (self->clear, show_list && n);
  gtk_widget_set_visible (self->dismiss, !running && !show_list);
  gtk_widget_set_visible (self->scroll, show_list);
  gtk_widget_set_visible (self->root, visible);
}

static gboolean
show_running (gpointer data)
{
  TransferCenter *self = data;
  self->delay = 0;
  refresh (self);
  return G_SOURCE_REMOVE;
}

void
transfer_center_resize (int window_height)
{
  if (!center || window_height <= 0)
    return;
  /* Leave room for both panel headers and the function-key bar, even
   * while a long report is visible on a short screen. */
  int height = CLAMP (window_height - 380, 72, 176);
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (center->scroll);
  if (gtk_scrolled_window_get_max_content_height (scroll) != height)
    gtk_scrolled_window_set_max_content_height (scroll, height);
}

void
transfer_center_update (guint count, gboolean paused)
{
  if (!center)
    return;

  /* Instant copies shouldn't move the file list under the pointer. */
  if (count != 1 || paused)
    g_clear_handle_id (&center->delay, g_source_remove);
  else if (!center->count && !gtk_widget_get_visible (center->root))
    center->delay = g_timeout_add (200, show_running, center);
  if (!count)
    center->collapsed = FALSE;
  center->count = count;
  center->paused = paused;
  refresh (center);
}

void
transfer_center_show (void)
{
  if (!center)
    return;
  GtkRoot *root = gtk_widget_get_root (center->root);
  if (root && !transfer_center_has_focus ())
    g_weak_ref_set (&center->previous_focus, gtk_root_get_focus (root));
  center->expanded = TRUE;
  center->collapsed = FALSE;
  center->attention = FALSE;
  refresh (center);
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (center->scroll));
  gtk_adjustment_set_value (adjustment, 0);
  gtk_widget_grab_focus (center->toggle);
}

void
transfer_center_hide (void)
{
  if (!center)
    return;
  g_autoptr (GtkWidget) previous = g_weak_ref_get (&center->previous_focus);
  if (transfer_center_has_focus () && previous && gtk_widget_is_visible (previous) &&
      gtk_widget_get_root (previous) == gtk_widget_get_root (center->root))
    gtk_widget_grab_focus (previous);
  g_weak_ref_set (&center->previous_focus, NULL);
  center->expanded = FALSE;
  center->collapsed = center->count > 0;
  center->attention = FALSE;
  refresh (center);
}

void
transfer_center_toggle (void)
{
  if (center && center->expanded)
    transfer_center_hide ();
  else
    transfer_center_show ();
}

static void
toggle_clicked (GtkButton *button G_GNUC_UNUSED, TransferCenter *self)
{
  if (gtk_widget_get_visible (self->scroll))
    transfer_center_hide ();
  else
    transfer_center_show ();
}

static void
dismiss_clicked (GtkButton *button G_GNUC_UNUSED, gpointer data G_GNUC_UNUSED)
{
  transfer_center_hide ();
}

static void
clear_clicked (GtkButton *button G_GNUC_UNUSED, TransferCenter *self)
{
  gtk_widget_grab_focus (self->toggle);
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (self->recent)))
    gtk_box_remove (GTK_BOX (self->recent), child);
  self->attention = FALSE;
  refresh (self);
}

static GtkWidget *
flat_button (const char *icon, const char *description)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);
  gtk_widget_add_css_class (button, "flat");
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_set_tooltip_text (button, description);
  gtk_accessible_update_property (GTK_ACCESSIBLE (button),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
  return button;
}

GtkWidget *
transfer_center_new (void)
{
  TransferCenter *self = g_new0 (TransferCenter, 1);
  center = self;
  g_weak_ref_init (&self->previous_focus, NULL);
  self->root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  g_object_set_data_full (G_OBJECT (self->root), "transfer-center", self, center_free);
  gtk_box_append (GTK_BOX (self->root), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_set_margin_start (header, 4);
  gtk_widget_set_margin_end (header, 4);
  self->toggle = gtk_button_new ();
  gtk_widget_set_focus_on_click (self->toggle, FALSE);
  gtk_widget_add_css_class (self->toggle, "flat");
  gtk_widget_set_hexpand (self->toggle, TRUE);
  GtkWidget *heading = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->arrow = gtk_image_new ();
  self->summary = gtk_label_new (NULL);
  gtk_label_set_ellipsize (GTK_LABEL (self->summary), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign (GTK_LABEL (self->summary), 0);
  gtk_box_append (GTK_BOX (heading), self->arrow);
  gtk_box_append (GTK_BOX (heading), self->summary);
  gtk_button_set_child (GTK_BUTTON (self->toggle), heading);
  g_signal_connect (self->toggle, "clicked", G_CALLBACK (toggle_clicked), self);
  self->clear = flat_button ("edit-clear-all-symbolic", "Clear recent transfers");
  g_signal_connect (self->clear, "clicked", G_CALLBACK (clear_clicked), self);
  self->dismiss = flat_button ("window-close-symbolic", "Dismiss transfer summary");
  g_signal_connect (self->dismiss, "clicked", G_CALLBACK (dismiss_clicked), NULL);
  gtk_box_append (GTK_BOX (header), self->toggle);
  gtk_box_append (GTK_BOX (header), self->clear);
  gtk_box_append (GTK_BOX (header), self->dismiss);
  gtk_box_append (GTK_BOX (self->root), header);

  self->scroll = gtk_scrolled_window_new ();
  GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW (self->scroll);
  gtk_scrolled_window_set_policy (scroll, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_max_content_height (scroll, 176);
  gtk_scrolled_window_set_propagate_natural_height (scroll, TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (scroll),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "Transfers", -1);
  GtkWidget *list = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  self->rows = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  self->divider = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  self->recent = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  self->empty = gtk_label_new ("Copy or move files to see transfers here.");
  gtk_widget_add_css_class (self->empty, "dim-label");
  gtk_label_set_wrap (GTK_LABEL (self->empty), TRUE);
  gtk_widget_set_margin_bottom (self->empty, 12);
  gtk_box_append (GTK_BOX (list), self->rows);
  gtk_box_append (GTK_BOX (list), self->divider);
  gtk_box_append (GTK_BOX (list), self->recent);
  gtk_box_append (GTK_BOX (list), self->empty);
  gtk_scrolled_window_set_child (scroll, list);
  gtk_box_append (GTK_BOX (self->root), self->scroll);
  refresh (self);
  return self->root;
}

static void
show_details (GtkButton *button, gpointer text)
{
  AdwDialog *dialog = adw_dialog_new ();
  adw_dialog_set_title (dialog, "Transfer details");
  adw_dialog_set_content_width (dialog, 560);
  adw_dialog_set_content_height (dialog, 400);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (box), adw_header_bar_new ());
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (scroll, TRUE);
  GtkTextView *view = GTK_TEXT_VIEW (gtk_text_view_new ());
  gtk_text_view_set_editable (view, FALSE);
  gtk_text_view_set_wrap_mode (view, GTK_WRAP_WORD_CHAR);
  gtk_text_view_set_left_margin (view, 16);
  gtk_text_view_set_right_margin (view, 16);
  gtk_text_view_set_bottom_margin (view, 16);
  gtk_text_buffer_set_text (gtk_text_view_get_buffer (view), text, -1);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), GTK_WIDGET (view));
  gtk_box_append (GTK_BOX (box), scroll);
  adw_dialog_set_child (dialog, box);
  adw_dialog_present (dialog, GTK_WIDGET (button));
}

/* A failed batch may list thousands of paths. Keep the queue navigable
 * and only lay out the full report on demand in a selectable text view. */
static gboolean
long_report (const char *detail)
{
  guint lines = 1;
  for (guint i = 0; detail[i]; i++)
    if (i >= 320 || (detail[i] == '\n' && ++lines > 4))
      return TRUE;
  return FALSE;
}

void
transfer_center_record (TransferResult result, const char *title,
                        const char *detail, GFile *destination,
                        GCallback open_cb, GCallback retry_cb,
                        gpointer data, GDestroyNotify destroy)
{
  if (!center)
    {
      if (destroy)
        destroy (data);
      return;
    }
  static const char *icons[] = {
    [TRANSFER_COMPLETED] = "object-select-symbolic",
    [TRANSFER_SKIPPED] = "dialog-warning-symbolic",
    [TRANSFER_FAILED] = "dialog-error-symbolic",
    [TRANSFER_CANCELLED] = "process-stop-symbolic"
  };
  static const char *states[] = { "Completed", "Skipped", "Failed", "Cancelled" };
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  g_object_set_data_full (G_OBJECT (row), "data", data, destroy);
  g_object_set_data (G_OBJECT (row), "result", GINT_TO_POINTER (result));
  gtk_widget_set_margin_start (row, 12);
  gtk_widget_set_margin_end (row, 12);
  gtk_widget_set_margin_top (row, 6);
  gtk_widget_set_margin_bottom (row, 6);
  GtkWidget *icon = gtk_image_new_from_icon_name (icons[result]);
  gtk_widget_set_tooltip_text (icon, states[result]);
  gtk_accessible_update_property (GTK_ACCESSIBLE (icon),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, states[result], -1);
  gtk_widget_set_valign (icon, GTK_ALIGN_START);
  if (result == TRANSFER_FAILED || result == TRANSFER_SKIPPED)
    {
      center->attention = !center->expanded;
      gtk_widget_add_css_class (icon, result == TRANSFER_FAILED ? "error" : "warning");
    }
  gtk_box_append (GTK_BOX (row), icon);
  GtkWidget *labels = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_hexpand (labels, TRUE);
  GtkWidget *heading = gtk_label_new (title);
  gtk_label_set_ellipsize (GTK_LABEL (heading), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_xalign (GTK_LABEL (heading), 0);
  gtk_widget_set_tooltip_text (heading, title);
  gtk_widget_add_css_class (heading, "heading");
  gtk_box_append (GTK_BOX (labels), heading);
  gtk_box_append (GTK_BOX (row), labels);
  g_autofree char *preview = NULL;
  if (detail && long_report (detail))
    {
      GtkWidget *more = flat_button ("view-list-symbolic", "Show transfer details");
      gtk_widget_set_valign (more, GTK_ALIGN_START);
      char *report = g_strconcat (title, "\n\n", detail, NULL);
      g_object_set_data_full (G_OBJECT (more), "report", report, g_free);
      g_signal_connect (more, "clicked", G_CALLBACK (show_details), report);
      gtk_box_append (GTK_BOX (row), more);
      const char *end = strchr (detail, '\n');
      if (!end || end - detail > 320)
        end = g_utf8_find_prev_char (detail, detail + 320);
      preview = g_strndup (detail, end - detail);
    }
  GtkWidget *details = gtk_label_new (preview ? preview : detail);
  gtk_label_set_xalign (GTK_LABEL (details), 0);
  gtk_label_set_wrap (GTK_LABEL (details), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (details), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_selectable (GTK_LABEL (details), TRUE);
  gtk_widget_add_css_class (details, "caption");
  gtk_box_append (GTK_BOX (labels), details);
  if (retry_cb)
    {
      GtkWidget *retry = gtk_button_new_with_label ("Retry");
      gtk_widget_set_valign (retry, GTK_ALIGN_START);
      g_autofree char *description = g_strconcat ("Retry ", title, NULL);
      gtk_accessible_update_property (GTK_ACCESSIBLE (retry),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
      g_signal_connect (retry, "clicked", retry_cb, data);
      gtk_box_append (GTK_BOX (row), retry);
    }
  if (open_cb)
    {
      g_autofree char *path = destination ? g_file_get_parse_name (destination) : NULL;
      g_autofree char *description = g_strconcat ("Open destination", path ? "\n" : "", path, NULL);
      GtkWidget *open = flat_button ("folder-open-symbolic", description);
      gtk_widget_set_valign (open, GTK_ALIGN_START);
      g_signal_connect (open, "clicked", open_cb, data);
      gtk_box_append (GTK_BOX (row), open);
    }
  gtk_box_prepend (GTK_BOX (center->recent), row);
  GtkWidget *child = row;
  for (guint i = 0; child && i < MAX_RECENT; i++)
    child = gtk_widget_get_next_sibling (child);
  if (child)
    gtk_box_remove (GTK_BOX (center->recent), child);
  refresh (center);
}
