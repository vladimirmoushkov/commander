#pragma once

#include <gtk/gtk.h>
#include <adwaita.h>

G_BEGIN_DECLS

/* Called with the entered text, or NULL when the user cancelled. */
typedef void (*DialogTextCallback) (const char *text, gpointer user_data);

/* Called with TRUE when the user confirmed, FALSE otherwise. */
typedef void (*DialogBoolCallback) (gboolean confirmed, gpointer user_data);

/* Answer of a confirmation that offers an extra "apply to all" choice
 * (used by batch transfers so one answer can cover the whole batch). */
typedef enum
{
  DIALOG_ANSWER_NO,
  DIALOG_ANSWER_YES,
  DIALOG_ANSWER_YES_ALL,
} DialogAnswer;

/* Called with the user's choice from dialogs_confirm_choice(). */
typedef void (*DialogChoiceCallback) (DialogAnswer answer, gpointer user_data);

/* Asks for a single line of text. Enter in the entry or activating
 * the OK button confirms; Cancel/Escape cancels. */
void dialogs_prompt_text (GtkWindow *parent,
                          const char *heading,
                          const char *initial_text,
                          DialogTextCallback callback,
                          gpointer user_data);

/* Confirmation dialog; destructive actions are styled as such. */
void dialogs_confirm (GtkWindow *parent,
                      const char *heading,
                      const char *body,
                      gboolean destructive,
                      const char *confirm_label,
                      DialogBoolCallback callback,
                      gpointer user_data);

/* Confirmation with an optional third button: when @all_label is
 * non-NULL the dialog offers "Apply to all" alongside confirm and
 * cancel, and the callback receives DIALOG_ANSWER_YES_ALL for it.
 * Pass NULL for @all_label for a plain two-button confirmation. */
void dialogs_confirm_choice (GtkWindow *parent,
                             const char *heading,
                             const char *body,
                             gboolean destructive,
                             const char *confirm_label,
                             const char *all_label,
                             DialogChoiceCallback callback,
                             gpointer user_data);

/* Simple informational/error message. */
void dialogs_show_message (GtkWindow *parent,
                           const char *heading,
                           const char *body);

/* Key under which the main window stashes its AdwToastOverlay (see
 * window.c). dialogs_toast() looks the overlay up under this key. */
#define COMMANDER_TOAST_OVERLAY_KEY "commander-toast-overlay"

/* Shows @text as a transient AdwToast on @window. Silently does
 * nothing when @window carries no AdwToastOverlay under
 * COMMANDER_TOAST_OVERLAY_KEY — toasts are decoration on top of the
 * persistent panel messages, so callers must not depend on them. */
void dialogs_toast (GtkWidget *window, const char *text);

G_END_DECLS