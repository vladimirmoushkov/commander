#include "dialogs.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Headless test automation                                            */
/*                                                                     */
/* Inactive unless the COMMANDER_TEST_* environment variables are set  */
/* (see tests/run-tests.sh). They let the suite drive dialog-backed    */
/* flows without a human at the screen:                                */
/*                                                                     */
/*   COMMANDER_TEST_CONFIRM  yes|no|yes-all — auto-answer the          */
/*                           dialogs_confirm() /                        */
/*                           dialogs_confirm_choice() family. "yes-all" */
/*                           is the "Apply to all" answer; plain        */
/*                           dialogs_confirm() has no such button, so   */
/*                           it treats it as a plain yes.               */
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
  GtkWidget *ok_button = gtk_button_new_with_label ("OK");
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
}

/* ------------------------------------------------------------------ */
/* Confirmation (AdwAlertDialog + choose)                              */
/* ------------------------------------------------------------------ */

typedef struct
{
  DialogChoiceCallback callback;
  gpointer user_data;
} ChoiceData;

static void
on_choice_chosen (GObject *source, GAsyncResult *result, gpointer user_data)
{
  const char *response =
    adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  ChoiceData *data = (ChoiceData *) user_data;

  DialogAnswer answer = DIALOG_ANSWER_NO;
  if (g_strcmp0 (response, "confirm") == 0)
    answer = DIALOG_ANSWER_YES;
  else if (g_strcmp0 (response, "yes-all") == 0)
    answer = DIALOG_ANSWER_YES_ALL;

  /* choose() took the floating reference; the window owns the dialog,
   * so there is nothing to unref here. */
  data->callback (answer, data->user_data);
  g_free (data);
}

void
dialogs_confirm_choice (GtkWindow *parent,
                        const char *heading,
                        const char *body,
                        gboolean destructive,
                        const char *confirm_label,
                        const char *all_label,
                        DialogChoiceCallback callback,
                        gpointer user_data)
{
  /* Test automation: answer without showing the dialog. */
  const char *confirm = g_getenv ("COMMANDER_TEST_CONFIRM");
  if (confirm != NULL)
    {
      DialogAnswer answer = DIALOG_ANSWER_NO;
      if (g_strcmp0 (confirm, "yes") == 0)
        answer = DIALOG_ANSWER_YES;
      else if (g_strcmp0 (confirm, "yes-all") == 0 ||
               g_strcmp0 (confirm, "yes_all") == 0)
        answer = DIALOG_ANSWER_YES_ALL;
      callback (answer, user_data);
      return;
    }

  ChoiceData *data = g_new0 (ChoiceData, 1);
  data->callback = callback;
  data->user_data = user_data;

  AdwAlertDialog *dialog =
    ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, body));

  if (all_label != NULL)
    adw_alert_dialog_add_responses (dialog,
                                    "yes-all", all_label,
                                    "confirm",
                                    confirm_label != NULL ? confirm_label
                                                          : "Confirm",
                                    "cancel", "_Cancel",
                                    NULL);
  else
    adw_alert_dialog_add_responses (dialog,
                                    "confirm",
                                    confirm_label != NULL ? confirm_label
                                                          : "Confirm",
                                    "cancel", "_Cancel",
                                    NULL);
  adw_alert_dialog_set_default_response (dialog, "cancel");
  adw_alert_dialog_set_close_response (dialog, "cancel");

  if (destructive)
    adw_alert_dialog_set_response_appearance (dialog, "confirm",
                                              ADW_RESPONSE_DESTRUCTIVE);

  /* choose() consumes the floating reference; no extra ref/unref. */
  adw_alert_dialog_choose (dialog, GTK_WIDGET (parent), NULL,
                           on_choice_chosen, data);
}

/* The two-button flavour of dialogs_confirm_choice(): no "apply to
 * all" button exists, so every affirmative answer is a plain yes. */
typedef struct
{
  DialogBoolCallback callback;
  gpointer user_data;
} ConfirmData;

static void
on_confirm_answer (DialogAnswer answer, gpointer user_data)
{
  ConfirmData *data = (ConfirmData *) user_data;
  data->callback (answer != DIALOG_ANSWER_NO, data->user_data);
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
  ConfirmData *data = g_new0 (ConfirmData, 1);
  data->callback = callback;
  data->user_data = user_data;

  dialogs_confirm_choice (parent, heading, body, destructive,
                          confirm_label, NULL, on_confirm_answer, data);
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