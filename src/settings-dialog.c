#include "settings-dialog.h"
#include "config.h"

struct _SettingsDialog
{
  AdwDialog parent_instance;

  GtkWidget *hidden_switch;   /* the "Show hidden files" row's switch */
};

G_DEFINE_FINAL_TYPE (SettingsDialog, settings_dialog, ADW_TYPE_DIALOG)

/* Signals towards the hosting window. */
enum
{
  SHOW_HIDDEN_CHANGED,   /* the hidden-files switch was flipped */
  SETTINGS_DIALOG_N_SIGNALS
};

static guint settings_dialog_signals[SETTINGS_DIALOG_N_SIGNALS];

/* ------------------------------------------------------------------ */
/* Switch rows                                                         */
/* ------------------------------------------------------------------ */

static void
on_overwrite_toggled (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  (void) pspec;
  (void) user_data;
  commander_config_set_confirm_overwrite (
    gtk_switch_get_active (GTK_SWITCH (object)));
}

static void
on_delete_toggled (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  (void) pspec;
  (void) user_data;
  commander_config_set_confirm_delete (
    gtk_switch_get_active (GTK_SWITCH (object)));
}

static void
on_hidden_toggled (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  (void) pspec;

  gboolean active = gtk_switch_get_active (GTK_SWITCH (object));
  commander_config_set_show_hidden (active);

  /* The window re-applies this to both panels' directory models. */
  g_signal_emit (user_data, settings_dialog_signals[SHOW_HIDDEN_CHANGED],
                 0, active);
}

/* One labelled row: expanding label on the left, switch on the right.
   Returns the switch (for rows the test hooks need to reach). */
static GtkWidget *
add_setting_row (GtkWidget *box, const char *label_text, gboolean active,
                 GCallback on_toggled, gpointer user_data)
{
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_margin_top (row, 6);
  gtk_widget_set_margin_bottom (row, 6);

  GtkWidget *label = gtk_label_new (label_text);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_widget_set_hexpand (label, TRUE);

  GtkWidget *sw = gtk_switch_new ();
  gtk_switch_set_active (GTK_SWITCH (sw), active);
  gtk_widget_set_valign (sw, GTK_ALIGN_CENTER);
  g_signal_connect (sw, "notify::active", on_toggled, user_data);

  gtk_box_append (GTK_BOX (row), label);
  gtk_box_append (GTK_BOX (row), sw);
  gtk_box_append (GTK_BOX (box), row);
  return sw;
}

/* ------------------------------------------------------------------ */
/* GObject boilerplate                                                 */
/* ------------------------------------------------------------------ */

static void
settings_dialog_constructed (GObject *object)
{
  SettingsDialog *self = (SettingsDialog *) object;

  G_OBJECT_CLASS (settings_dialog_parent_class)->constructed (object);

  adw_dialog_set_title (ADW_DIALOG (self), "Settings");

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  gtk_widget_set_margin_top (box, 18);
  gtk_widget_set_margin_bottom (box, 18);
  gtk_widget_set_size_request (box, 380, -1);

  GtkWidget *heading = gtk_label_new ("Settings");
  gtk_label_set_xalign (GTK_LABEL (heading), 0.0);
  gtk_widget_add_css_class (heading, "title-2");
  gtk_box_append (GTK_BOX (box), heading);

  add_setting_row (box, "Ask before overwrite",
                   commander_config_get_confirm_overwrite (),
                   G_CALLBACK (on_overwrite_toggled), self);
  add_setting_row (box, "Ask before delete",
                   commander_config_get_confirm_delete (),
                   G_CALLBACK (on_delete_toggled), self);
  self->hidden_switch =
    add_setting_row (box, "Show hidden files",
                     commander_config_get_show_hidden (),
                     G_CALLBACK (on_hidden_toggled), self);

  adw_dialog_set_child (ADW_DIALOG (self), box);
}

static void
settings_dialog_class_init (SettingsDialogClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->constructed = settings_dialog_constructed;

  settings_dialog_signals[SHOW_HIDDEN_CHANGED] =
    g_signal_new ("show-hidden-changed", G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
                  G_TYPE_BOOLEAN);
}

static void
settings_dialog_init (SettingsDialog *self)
{
  (void) self;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

SettingsDialog *
settings_dialog_open (GtkWindow *parent)
{
  g_return_val_if_fail (GTK_IS_WINDOW (parent), NULL);

  /* A fresh dialog per open: the switches read the config when the
     rows are built, so the dialog always shows the persisted state. */
  SettingsDialog *dialog = g_object_new (COMMANDER_TYPE_SETTINGS_DIALOG,
                                         NULL);
  adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (parent));
  return dialog;
}

void
settings_dialog_set_show_hidden (SettingsDialog *self, gboolean value)
{
  g_return_if_fail (COMMANDER_IS_SETTINGS_DIALOG (self));

  /* Setting "active" fires notify::active — the exact path a click
     takes (config write + show-hidden-changed signal). */
  gtk_switch_set_active (GTK_SWITCH (self->hidden_switch), value);
}