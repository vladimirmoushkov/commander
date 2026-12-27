#include "dialogs.h"
#include "file-compare.h"
#include "transfer-safety.h"
#include "viewer.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Headless test automation                                            */
/*                                                                     */
/* Inactive unless the COMMANDER_TEST_* environment variables are set  */
/* (see tests/run-tests.sh). They let the suite drive dialog-backed    */
/* flows without a human at the screen:                                */
/*                                                                     */
/*   COMMANDER_TEST_CONFIRM answers confirmations. Transfer conflicts  */
/*   accept yes (replace), no (cancel), skip, keep-both, newer,      */
/*   identical, rename (COMMANDER_TEST_NEW_NAME), and optional      */
/*   -all suffixes. A comma-separated sequence drives several prompts. */
/*   COMMANDER_TEST_ANSWER   text fed to dialogs_prompt_text() (empty  */
/*                           means Cancel; unset = show the dialog)    */
/*   COMMANDER_TEST_LOG      print message dialogs instead of showing  */
/*                           them, as TEST-DIALOG: lines               */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Text prompt (custom AdwDialog so Enter can confirm)                 */
/* ------------------------------------------------------------------ */

typedef struct
{
  AdwDialog *dialog;
  GtkWidget *entry;
  DialogTextCallback callback;
  gpointer user_data;
  char *text;
  gboolean confirmed;
} PromptData;

static void
prompt_confirm (PromptData *data)
{
  if (data->confirmed)
    return;

  data->text = g_strdup (gtk_editable_get_text (GTK_EDITABLE (data->entry)));
  data->confirmed = TRUE;
  adw_dialog_close (data->dialog);
}

static void
on_entry_activate (GtkEntry *entry, gpointer user_data)
{
  (void) entry;
  prompt_confirm ((PromptData *) user_data);
}

static void
on_ok_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  prompt_confirm ((PromptData *) user_data);
}

static void
on_cancel_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  PromptData *data = (PromptData *) user_data;
  adw_dialog_close (data->dialog);
}

static void
on_prompt_closed (AdwDialog *dialog, gpointer user_data)
{
  (void) dialog;
  PromptData *data = (PromptData *) user_data;

  if (data->confirmed)
    data->callback (data->text, data->user_data);
  else
    data->callback (NULL, data->user_data);

  /* The dialog is owned by the window (present() sank the floating
   * reference), so we must not unref it here. */
  g_free (data->text);
  g_free (data);
}

void
dialogs_prompt_text (GtkWindow *parent,
                     const char *heading,
                     const char *initial_text,
                     DialogTextCallback callback,
                     gpointer user_data)
{
  dialogs_prompt_action (parent, heading, initial_text,
                         initial_text && *initial_text ? "Rename" : "Create", callback, user_data);
}

void
dialogs_prompt_action (GtkWindow *parent, const char *heading, const char *initial_text,
                       const char *action, DialogTextCallback callback, gpointer user_data)
{
  /* Test automation: answer without showing the dialog. */
  const char *answer = g_getenv ("COMMANDER_TEST_ANSWER");
  if (answer != NULL)
    {
      callback (*answer != '\0' ? answer : NULL, user_data);
      return;
    }

  PromptData *data = g_new0 (PromptData, 1);
  data->callback = callback;
  data->user_data = user_data;

  AdwDialog *dialog = adw_dialog_new ();
  data->dialog = dialog;
  adw_dialog_set_title (dialog, heading);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  gtk_widget_set_margin_top (box, 24);
  gtk_widget_set_margin_bottom (box, 24);
  gtk_widget_set_size_request (box, 380, -1);

  GtkWidget *title_label = gtk_label_new (heading);
  gtk_label_set_xalign (GTK_LABEL (title_label), 0.0);
  gtk_label_set_wrap (GTK_LABEL (title_label), TRUE);
  gtk_widget_add_css_class (title_label, "title-2");

  data->entry = gtk_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (data->entry),
                         initial_text != NULL ? initial_text : "");
  gtk_widget_set_hexpand (data->entry, TRUE);
  g_signal_connect (data->entry, "activate",
                    G_CALLBACK (on_entry_activate), data);

  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign (buttons, GTK_ALIGN_END);
  gtk_widget_set_margin_top (buttons, 6);

  GtkWidget *cancel_button = gtk_button_new_with_label ("Cancel");
  GtkWidget *ok_button = gtk_button_new_with_label (action);
  gtk_widget_add_css_class (ok_button, "suggested-action");
  g_signal_connect (cancel_button, "clicked",
                    G_CALLBACK (on_cancel_clicked), data);
  g_signal_connect (ok_button, "clicked",
                    G_CALLBACK (on_ok_clicked), data);

  gtk_box_append (GTK_BOX (buttons), cancel_button);
  gtk_box_append (GTK_BOX (buttons), ok_button);

  gtk_box_append (GTK_BOX (box), title_label);
  gtk_box_append (GTK_BOX (box), data->entry);
  gtk_box_append (GTK_BOX (box), buttons);

  adw_dialog_set_child (dialog, box);
  adw_dialog_set_default_widget (dialog, ok_button);
  g_signal_connect (dialog, "closed", G_CALLBACK (on_prompt_closed), data);
  adw_dialog_present (dialog, GTK_WIDGET (parent));

  gtk_widget_grab_focus (data->entry);
  if (initial_text && *initial_text)
    {
      const char *dot = strrchr (initial_text, '.');
      int end = dot && dot != initial_text ? g_utf8_pointer_to_offset (initial_text, dot) : -1;
      gtk_editable_select_region (GTK_EDITABLE (data->entry), 0, end);
    }
}

/* ------------------------------------------------------------------ */
/* Confirmation (AdwAlertDialog + choose)                              */
/* ------------------------------------------------------------------ */

typedef struct
{
  DialogBoolCallback callback;
  gpointer user_data;
} ConfirmData;

static void
on_confirm_chosen (GObject *source, GAsyncResult *result, gpointer user_data)
{
  const char *response =
    adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  ConfirmData *data = user_data;
  data->callback (g_strcmp0 (response, "confirm") == 0, data->user_data);
  g_free (data);
}

void
dialogs_confirm (GtkWindow *parent,
                 const char *heading,
                 const char *body,
                 gboolean destructive,
                 const char *confirm_label,
                 DialogBoolCallback callback,
                 gpointer user_data)
{
  const char *confirm = g_getenv ("COMMANDER_TEST_CONFIRM");
  if (confirm != NULL)
    {
      callback (g_str_equal (confirm, "yes") || g_str_equal (confirm, "yes-all") ||
                g_str_equal (confirm, "yes_all"), user_data);
      return;
    }

  ConfirmData *data = g_new (ConfirmData, 1);
  data->callback = callback;
  data->user_data = user_data;
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, body));
  adw_alert_dialog_add_responses (dialog, "confirm", confirm_label ? confirm_label : "Confirm",
                                  "cancel", "_Cancel", NULL);
  adw_alert_dialog_set_default_response (dialog, "cancel");
  adw_alert_dialog_set_close_response (dialog, "cancel");
  if (destructive)
    adw_alert_dialog_set_response_appearance (dialog, "confirm", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_choose (dialog, GTK_WIDGET (parent), NULL, on_confirm_chosen, data);
}

/* Compare regular files in bounded chunks, independently of the transfer.
 * Dismissing the conflict cancels the comparison and never waits on I/O. */
static void
compare_worker (GTask *task, gpointer source_object, gpointer task_data,
                GCancellable *cancellable)
{
  g_autoptr(GError) error = NULL;
  gboolean same;
  if (transfer_files_equal (source_object, task_data, &same, cancellable, &error))
    g_task_return_boolean (task, same);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
on_compared (GObject *source, GAsyncResult *result, gpointer user_data)
{
  (void) source;
  g_autoptr(GtkButton) button = user_data;
  g_autoptr(GError) error = NULL;
  gboolean same = g_task_propagate_boolean (G_TASK (result), &error);
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  const char *status = error ? "Could not compare files" :
                       same ? "Identical contents" : "Different contents";
  gtk_button_set_label (button, status);
  if (error != NULL)
    gtk_widget_set_tooltip_text (GTK_WIDGET (button), error->message);
  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    g_print ("TEST-COMPARE: %s\n", status);
  AdwDialog *test_dialog = g_object_get_data (G_OBJECT (button), "test-alert");
  if (test_dialog != NULL)
    adw_dialog_force_close (test_dialog);
}

typedef struct
{
  GFile *source, *destination;
  GCancellable *compare;
  AdwAlertDialog *dialog;
  GtkWidget *compare_button, *preview_button;
  GtkWidget *name, *name_error, *policies;
  char *name_collision;
  GtkCheckButton *apply, *newer, *identical, *backup;
  ConflictCallback callback;
  gpointer user_data;
} ConflictData;

static void
on_compare_clicked (GtkButton *button, gpointer user_data)
{
  ConflictData *data = user_data;
  gtk_button_set_label (button, "Comparing…");
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  g_autoptr(GTask) task = g_task_new (data->source, data->compare, on_compared,
                                     g_object_ref (button));
  g_task_set_task_data (task, g_object_ref (data->destination), g_object_unref);
  g_task_run_in_thread (task, compare_worker);
}

static void
on_show_changes (GtkButton *button, gpointer user_data)
{
  (void) user_data;
  file_compare_show (GTK_WIDGET (button),
                     g_object_get_data (G_OBJECT (button), "incoming"),
                     g_object_get_data (G_OBJECT (button), "existing"));
}

/* The two read-only panes have their own cancellables. Closing the preview
 * leaves the conflict open and the normal bottom viewer untouched. */
static void
on_preview_clicked (GtkButton *button, ConflictData *data)
{
  AdwDialog *preview = adw_dialog_new ();
  adw_dialog_set_title (preview, "Preview both files");
  adw_dialog_set_content_width (preview, 940);
  adw_dialog_set_content_height (preview, 600);
  gtk_widget_set_size_request (GTK_WIDGET (preview), 280, 300);
  GtkWidget *toolbar = adw_toolbar_view_new ();
  GtkWidget *header = adw_header_bar_new ();
  GtkWidget *changes = gtk_button_new_with_mnemonic ("Show _Changes");
  gtk_widget_set_tooltip_text (changes, "Compare text side by side (up to 1 MiB per file)");
  g_object_set_data_full (G_OBJECT (changes), "incoming", g_object_ref (data->source), g_object_unref);
  g_object_set_data_full (G_OBJECT (changes), "existing", g_object_ref (data->destination), g_object_unref);
  g_signal_connect (changes, "clicked", G_CALLBACK (on_show_changes), NULL);
  adw_header_bar_pack_start (ADW_HEADER_BAR (header), changes);
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
  GtkWidget *panes = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (panes), TRUE);
  AdwBreakpoint *narrow = adw_breakpoint_new (
    adw_breakpoint_condition_parse ("max-width: 660px"));
  adw_breakpoint_add_setters (narrow, G_OBJECT (panes), "orientation",
                              GTK_ORIENTATION_VERTICAL, NULL);
  adw_dialog_add_breakpoint (preview, narrow);
  gtk_box_append (GTK_BOX (panes), viewer_preview_new (data->source, "Incoming"));
  gtk_box_append (GTK_BOX (panes), viewer_preview_new (data->destination, "Existing"));
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), panes);
  adw_dialog_set_child (preview, toolbar);
  adw_dialog_present (preview, GTK_WIDGET (button));
}

static gboolean
checked (GtkCheckButton *option)
{
  return option && gtk_check_button_get_active (option);
}

static void
on_policy_changed (GtkCheckButton *option, ConflictData *data)
{
  (void) option;
  gboolean custom = *gtk_editable_get_text (GTK_EDITABLE (data->name)) != '\0';
  gboolean skip_same = !custom && checked (data->identical);
  if (data->newer)
    gtk_widget_set_sensitive (GTK_WIDGET (data->newer), !skip_same);
  gtk_widget_set_sensitive (GTK_WIDGET (data->backup), !skip_same);
  adw_alert_dialog_set_response_enabled (data->dialog, "replace", !custom && !skip_same);
  adw_alert_dialog_set_response_label (data->dialog, "replace",
                                        !custom && !skip_same && checked (data->newer)
                                        ? "If _Newer" : "_Replace");
  adw_alert_dialog_set_response_label (data->dialog, "skip",
                                        skip_same ? "_Skip Same" : "_Skip");
}

static void
on_name_changed (GtkEditable *entry, ConflictData *data)
{
  const char *name = gtk_editable_get_text (entry);
  gboolean custom = *name != '\0';
  g_autofree char *existing = g_file_get_basename (data->destination);
  gboolean taken = g_strcmp0 (name, existing) == 0 || g_strcmp0 (name, data->name_collision) == 0;
  gboolean valid = !strchr (name, '/') && !g_str_equal (name, ".") &&
                   !g_str_equal (name, "..") && !taken;
  gtk_label_set_text (GTK_LABEL (data->name_error), taken
                      ? "That name is already in use. Choose another name."
                      : "Enter one filename without slashes, other than . or ..");
  gtk_widget_set_visible (data->name_error, !valid);
  gtk_accessible_update_state (GTK_ACCESSIBLE (entry), GTK_ACCESSIBLE_STATE_INVALID,
                               valid ? GTK_ACCESSIBLE_INVALID_FALSE : GTK_ACCESSIBLE_INVALID_TRUE, -1);
  adw_alert_dialog_set_response_label (data->dialog, "keep-both",
                                        custom ? "_Rename" : "_Keep Both");
  adw_alert_dialog_set_response_enabled (data->dialog, "keep-both", valid);
  if (data->policies)
    {
      gtk_widget_set_sensitive (data->policies, !custom);
      on_policy_changed (NULL, data);
    }
  else if (adw_alert_dialog_has_response (data->dialog, "replace"))
    adw_alert_dialog_set_response_enabled (data->dialog, "replace", !custom);
  if (data->apply)
    gtk_widget_set_sensitive (GTK_WIDGET (data->apply), !custom);
  adw_alert_dialog_set_default_response (data->dialog, custom ? "keep-both" : "cancel");
}

static void
on_conflict_chosen (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ConflictData *data = user_data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  const char *name = gtk_editable_get_text (GTK_EDITABLE (data->name));
  ConflictAction action = CONFLICT_CANCEL;
  if (g_strcmp0 (response, "replace") == 0)
    action = checked (data->newer) ? CONFLICT_NEWER : CONFLICT_REPLACE;
  else if (g_strcmp0 (response, "skip") == 0)
    action = !*name && checked (data->identical) ? CONFLICT_SKIP_IDENTICAL : CONFLICT_SKIP;
  else if (g_strcmp0 (response, "keep-both") == 0)
    action = *name ? CONFLICT_RENAME : CONFLICT_KEEP_BOTH;

  g_cancellable_cancel (data->compare);
  g_object_unref (data->compare);
  if (data->compare_button)
    {
      g_signal_handlers_disconnect_by_data (data->compare_button, data);
      g_signal_handlers_disconnect_by_data (data->preview_button, data);
      if (data->newer)
        g_signal_handlers_disconnect_by_data (data->newer, data);
      if (data->identical)
        g_signal_handlers_disconnect_by_data (data->identical, data);
    }
  g_signal_handlers_disconnect_by_data (data->name, data);
  gboolean backup = checked (data->backup) &&
                    (action == CONFLICT_REPLACE || action == CONFLICT_NEWER);
  data->callback (action, !*name && checked (data->apply),
                  action == CONFLICT_RENAME ? name : NULL, backup, data->user_data);
  g_free (data->name_collision);
  g_free (data);
}

static gboolean
show_full_label (GtkWidget *widget, int x, int y, gboolean keyboard,
                 GtkTooltip *tooltip, gpointer user_data)
{
  (void) x; (void) y; (void) keyboard; (void) user_data;
  GtkLabel *label = GTK_LABEL (widget);
  if (!pango_layout_is_ellipsized (gtk_label_get_layout (label)))
    return FALSE;
  gtk_tooltip_set_text (tooltip, gtk_label_get_text (label));
  return TRUE;
}

void
dialogs_enable_overflow_tooltip (GtkWidget *label)
{
  g_return_if_fail (GTK_IS_LABEL (label));
  gtk_widget_set_has_tooltip (label, TRUE);
  g_signal_connect (label, "query-tooltip", G_CALLBACK (show_full_label), NULL);
}

static void
append_file_details (GtkBox *box, const char *title, GFile *file, GFileInfo *info)
{
  g_autofree char *path = g_file_get_parse_name (file);
  g_autoptr(GDateTime) time = g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED)
                            ? g_file_info_get_modification_date_time (info) : NULL;
  g_autofree char *date = time ? g_date_time_format (time, "%Y-%m-%d %X") : g_strdup ("unknown");
  g_autofree char *size = NULL;
  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    size = g_strdup ("Folder");
  else if (g_file_info_get_file_type (info) == G_FILE_TYPE_SYMBOLIC_LINK)
    size = g_strdup ("Symbolic link");
  else if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
    size = g_format_size_full (g_file_info_get_size (info), G_FORMAT_SIZE_LONG_FORMAT);
  else
    size = g_strdup ("Size unknown");

  g_autofree char *details = g_strdup_printf ("%s · %s · Modified %s", title, size, date);
  GtkWidget *label = gtk_label_new (details);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_widget_add_css_class (label, "heading");
  gtk_box_append (box, label);
  GtkWidget *location = gtk_label_new (path);
  gtk_label_set_xalign (GTK_LABEL (location), 0);
  gtk_label_set_ellipsize (GTK_LABEL (location), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_max_width_chars (GTK_LABEL (location), 48);
  dialogs_enable_overflow_tooltip (location);
  gtk_widget_add_css_class (location, "dim-label");
  gtk_box_append (box, location);
}

/* Exercise the real alert, checkbox and callback even in automated tests. */
static gboolean
close_test_alert (gpointer dialog)
{
  adw_dialog_force_close (ADW_DIALOG (dialog));
  return G_SOURCE_REMOVE;
}

void
dialogs_transfer_conflict (GtkWindow *parent, ConflictKind kind,
                           GFile *source, GFileInfo *incoming,
                           GFile *destination, GFileInfo *existing,
                           guint remaining, GCancellable *cancellable,
                           ConflictCallback callback, gpointer user_data)
{
  g_autofree char *base = g_file_get_basename (source);
  g_autofree char *name = g_filename_display_name (base);
  g_autofree char *heading = g_strdup_printf ("“%s” already exists", name);
  const char *body = kind == CONFLICT_FOLDERS
    ? "Merging replaces files with matching names in the destination folder and its subfolders. This cannot be undone."
    : kind == CONFLICT_MIXED
    ? "A file and a folder have the same name. Keep both to give the incoming item a new name."
    : "Replacing the destination file cannot be undone.";
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, body));
#if ADW_CHECK_VERSION(1, 6, 0)
  adw_alert_dialog_set_prefer_wide_layout (dialog, TRUE);
#endif
  adw_alert_dialog_add_responses (dialog, "cancel", "_Cancel", "skip", "_Skip",
                                  "keep-both", "_Keep Both", NULL);
  if (kind != CONFLICT_MIXED)
    {
      adw_alert_dialog_add_response (dialog, "replace",
                                     kind == CONFLICT_FOLDERS ? "_Merge" : "_Replace");
      adw_alert_dialog_set_response_appearance (dialog, "replace", ADW_RESPONSE_DESTRUCTIVE);
    }
  adw_alert_dialog_set_close_response (dialog, "cancel");
  adw_alert_dialog_set_default_response (dialog, "cancel");

  ConflictData *data = g_new0 (ConflictData, 1);
  data->callback = callback;
  data->user_data = user_data;
  data->dialog = dialog;
  data->source = source;
  data->destination = destination;
  data->compare = g_cancellable_new ();
  GtkBox *box = GTK_BOX (gtk_box_new (GTK_ORIENTATION_VERTICAL, 6));
  append_file_details (box, "Incoming", source, incoming);
  gtk_box_append (box, gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
  append_file_details (box, "Existing", destination, existing);

  if (g_file_info_get_file_type (incoming) == G_FILE_TYPE_REGULAR &&
      g_file_info_get_file_type (existing) == G_FILE_TYPE_REGULAR)
    {
      GtkWidget *tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
      gboolean different = g_object_get_data (G_OBJECT (incoming), "commander-different") != NULL;
      data->compare_button = gtk_button_new_with_mnemonic (
        different ? "Different contents" : "Compare Con_tents");
      gtk_widget_set_sensitive (data->compare_button, !different);
      data->preview_button = gtk_button_new_with_mnemonic ("_Preview Both");
      gtk_widget_set_hexpand (data->compare_button, TRUE);
      gtk_widget_set_hexpand (data->preview_button, TRUE);
      g_signal_connect (data->compare_button, "clicked", G_CALLBACK (on_compare_clicked), data);
      g_signal_connect (data->preview_button, "clicked", G_CALLBACK (on_preview_clicked), data);
      gtk_box_append (GTK_BOX (tools), data->compare_button);
      gtk_box_append (GTK_BOX (tools), data->preview_button);
      gtk_box_append (box, tools);

      data->policies = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
      if (g_file_info_has_attribute (incoming, G_FILE_ATTRIBUTE_TIME_MODIFIED) &&
          g_file_info_has_attribute (existing, G_FILE_ATTRIBUTE_TIME_MODIFIED))
        {
          data->newer = GTK_CHECK_BUTTON (gtk_check_button_new_with_label (
            "Replace only if the incoming file is newer"));
          g_signal_connect (data->newer, "toggled", G_CALLBACK (on_policy_changed), data);
          gtk_box_append (GTK_BOX (data->policies), GTK_WIDGET (data->newer));
        }
      if (!different)
        {
          data->identical = GTK_CHECK_BUTTON (gtk_check_button_new_with_label (
            "Skip identical files and ask about differences"));
          g_signal_connect (data->identical, "toggled", G_CALLBACK (on_policy_changed), data);
          gtk_box_append (GTK_BOX (data->policies), GTK_WIDGET (data->identical));
        }
      data->backup = GTK_CHECK_BUTTON (gtk_check_button_new_with_label (
        "Keep a backup when replacing"));
      gtk_box_append (GTK_BOX (data->policies), GTK_WIDGET (data->backup));
      if (parent && gtk_widget_get_height (GTK_WIDGET (parent)) < 580)
        {
          GtkWidget *rules = gtk_expander_new_with_mnemonic ("Conflict rules and _backup");
          gtk_expander_set_child (GTK_EXPANDER (rules), data->policies);
          gtk_box_append (box, rules);
        }
      else
        gtk_box_append (box, data->policies);
    }

  data->name = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (data->name), "Keep both under a new name (optional)");
  gtk_entry_set_activates_default (GTK_ENTRY (data->name), TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (data->name), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  "New destination name for the incoming item", -1);
  gtk_box_append (box, data->name);
  data->name_error = gtk_label_new (NULL);
  gtk_label_set_wrap (GTK_LABEL (data->name_error), TRUE);
  gtk_widget_add_css_class (data->name_error, "error");
  gtk_widget_set_visible (data->name_error, FALSE);
  gtk_box_append (box, data->name_error);
  g_signal_connect (data->name, "changed", G_CALLBACK (on_name_changed), data);
  if (remaining > 0)
    {
      const char *label = kind == CONFLICT_FOLDERS ? "Apply to remaining folder conflicts"
                        : kind == CONFLICT_FILES ? "Apply to remaining file conflicts"
                        : "Apply to remaining type mismatches";
      GtkWidget *apply = gtk_check_button_new_with_label (label);
      gtk_box_append (box, apply);
      data->apply = GTK_CHECK_BUTTON (apply);
    }
  adw_alert_dialog_set_extra_child (dialog, GTK_WIDGET (box));
  data->name_collision = g_object_steal_data (G_OBJECT (incoming), "commander-name-conflict");
  if (data->name_collision)
    gtk_editable_set_text (GTK_EDITABLE (data->name), data->name_collision);
  adw_alert_dialog_choose (dialog, GTK_WIDGET (parent), cancellable, on_conflict_chosen, data);
  if (data->name_collision)
    {
      gtk_widget_grab_focus (data->name);
      gtk_editable_select_region (GTK_EDITABLE (data->name), 0, -1);
    }

  const char *answers = g_getenv ("COMMANDER_TEST_CONFIRM");
  if (answers != NULL)
    {
      static guint index = 0;
      g_auto(GStrv) sequence = g_strsplit (answers, ",", -1);
      const char *answer = g_strv_length (sequence) > index ? sequence[index] : "cancel";
      if (strchr (answers, ',') != NULL)
        index++;
      if (data->apply && (g_str_has_suffix (answer, "-all") || g_str_has_suffix (answer, "_all")))
        gtk_check_button_set_active (data->apply, TRUE);
      g_autofree char *action = g_strndup (answer, strcspn (answer, "-_"));
      const char *response = g_str_equal (action, "yes") ? "replace" :
                             g_str_equal (action, "keep") ? "keep-both" : action;
      if (data->backup && g_strcmp0 (g_getenv ("COMMANDER_TEST_BACKUP"), "1") == 0)
        gtk_check_button_set_active (data->backup, TRUE);
      if (data->newer && g_str_equal (action, "newer"))
        {
          gtk_check_button_set_active (data->newer, TRUE);
          response = "replace";
        }
      else if (data->identical && g_str_equal (action, "identical"))
        {
          gtk_check_button_set_active (data->identical, TRUE);
          response = "skip";
        }
      else if (g_str_equal (action, "rename"))
        {
          const char *custom = g_getenv ("COMMANDER_TEST_NEW_NAME");
          if (custom && *custom)
            {
              gtk_editable_set_text (GTK_EDITABLE (data->name), custom);
              if (adw_alert_dialog_get_response_enabled (dialog, "keep-both"))
                response = "keep-both";
            }
        }
      if (adw_alert_dialog_has_response (dialog, response))
        adw_alert_dialog_set_close_response (dialog, response);
      if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
        g_print ("TEST-CONFLICT: %s %s\n", name, answer);
      if (data->compare_button && g_getenv ("COMMANDER_TEST_COMPARE") != NULL)
        {
          g_object_set_data (G_OBJECT (data->compare_button), "test-alert", dialog);
          g_signal_emit_by_name (data->compare_button, "clicked");
        }
      else
        g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, close_test_alert,
                         g_object_ref (dialog), g_object_unref);
    }
}

/* ------------------------------------------------------------------ */
/* Simple message                                                      */
/* ------------------------------------------------------------------ */

void
dialogs_show_message (GtkWindow *parent,
                      const char *heading,
                      const char *body)
{
  /* Test automation: log instead of showing. */
  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    {
      g_print ("TEST-DIALOG: %s — %s\n", heading, body);
      fflush (stdout);
      return;
    }

  AdwAlertDialog *dialog =
    ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, body));

  adw_alert_dialog_add_responses (dialog, "close", "_Close", NULL);
  adw_alert_dialog_set_default_response (dialog, "close");
  adw_alert_dialog_set_close_response (dialog, "close");

  /* present() consumes the floating reference; the window owns the
   * dialog, so no extra ref/unref is needed. */
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (parent));
}

/* ------------------------------------------------------------------ */
/* Toasts                                                              */
/* ------------------------------------------------------------------ */

void
dialogs_toast (GtkWidget *window, const char *text)
{
  if (window == NULL || text == NULL)
    return;

  /* The window stashes its AdwToastOverlay under the documented
     COMMANDER_TOAST_OVERLAY_KEY; until (unless) it does — headless
     tests, an un-wired window — there is nowhere to show the toast,
     which is fine: toasts only ever decorate the persistent panel
     messages, never replace them. */
  GObject *overlay = g_object_get_data (G_OBJECT (window),
                                        COMMANDER_TOAST_OVERLAY_KEY);
  if (!ADW_IS_TOAST_OVERLAY (overlay))
    return;

  AdwToast *toast = adw_toast_new (text);
  adw_toast_set_timeout (toast, 4);
  /* add_toast() consumes the reference from adw_toast_new() (the GIR
     annotates the parameter transfer-ownership="full"), so there is
     nothing to unref here. */
  adw_toast_overlay_add_toast (ADW_TOAST_OVERLAY (overlay), toast);
}
