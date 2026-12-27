#pragma once

#include <gtk/gtk.h>
#include <adwaita.h>

G_BEGIN_DECLS

/* Called with the entered text, or NULL when the user cancelled. */
typedef void (*DialogTextCallback) (const char *text, gpointer user_data);

/* Called with TRUE when the user confirmed, FALSE otherwise. */
typedef void (*DialogBoolCallback) (gboolean confirmed, gpointer user_data);

typedef enum
{
  CONFLICT_FILES,
  CONFLICT_FOLDERS,
  CONFLICT_MIXED,
  CONFLICT_N_KINDS
} ConflictKind;

typedef enum
{
  CONFLICT_CANCEL,
  CONFLICT_SKIP,
  CONFLICT_KEEP_BOTH,
  CONFLICT_REPLACE,
  CONFLICT_NEWER,
  CONFLICT_SKIP_IDENTICAL,
  CONFLICT_RENAME
} ConflictAction;

/* @new_name is borrowed for the duration of a CONFLICT_RENAME callback.
 * The worker must still check that the requested destination is unused. */
typedef void (*ConflictCallback) (ConflictAction action, gboolean apply_all,
                                  const char *new_name, gboolean backup,
                                  gpointer user_data);

/* Asks for a single line of text. Enter in the entry or activating
 * the OK button confirms; Cancel/Escape cancels. */
void dialogs_prompt_text (GtkWindow *parent,
                          const char *heading,
                          const char *initial_text,
                          DialogTextCallback callback,
                          gpointer user_data);
void dialogs_prompt_action (GtkWindow *parent, const char *heading,
                            const char *initial_text, const char *action,
                            DialogTextCallback callback, gpointer user_data);

/* Confirmation dialog; destructive actions are styled as such. */
void dialogs_confirm (GtkWindow *parent,
                      const char *heading,
                      const char *body,
                      gboolean destructive,
                      const char *confirm_label,
                      DialogBoolCallback callback,
                      gpointer user_data);

/* All metadata is supplied by the preflight worker. Apply-to-all covers
 * remaining conflicts of the same kind within the current job. */
void dialogs_transfer_conflict (GtkWindow *parent, ConflictKind kind,
                                GFile *source, GFileInfo *incoming,
                                GFile *destination, GFileInfo *existing,
                                guint remaining, GCancellable *cancellable,
                                ConflictCallback callback, gpointer user_data);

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

/* Attach once when constructing a label. The tooltip follows the current
 * text and only appears when the layout truncates it. */
void dialogs_enable_overflow_tooltip (GtkWidget *label);

G_END_DECLS
