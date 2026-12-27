#include "appearance.h"
#include "config.h"

#include <adwaita.h>

static GtkCssProvider *density_css;
static GtkCssProvider *scale_css;

static void
apply_scale (guint index)
{
  static const char *styles[] = {
    "filepanel columnview row, filepanel gridview { font-size: 0.9em; -gtk-icon-size: 14px; }",
    "",
    "filepanel columnview row, filepanel gridview { font-size: 1.18em; -gtk-icon-size: 24px; }"
  };
  gtk_css_provider_load_from_string (scale_css, styles[index]);
}

static void
apply_scheme (guint index)
{
  static const AdwColorScheme schemes[] = {
    ADW_COLOR_SCHEME_DEFAULT, ADW_COLOR_SCHEME_FORCE_LIGHT, ADW_COLOR_SCHEME_FORCE_DARK
  };
  adw_style_manager_set_color_scheme (adw_style_manager_get_default (), schemes[index]);
}

static void
apply_density (guint index)
{
  /* Change only vertical cell padding. Keep text scaling, header hit
   * targets, the model and the selection intact. Default uses GTK's CSS. */
  static const char *styles[] = {
    "filepanel columnview > listview > row > cell { padding-top: 3px; padding-bottom: 3px; }",
    "",
    "filepanel columnview > listview > row > cell { padding-top: 13px; padding-bottom: 13px; }"
  };
  gtk_css_provider_load_from_string (density_css, styles[index]);
}

typedef struct
{
  const char *key;
  const char *title;
  const char *values[3];
  const char *labels[4];
  void (*apply) (guint);
  guint selected;  /* also used without an installed schema */
} Choice;

static Choice choices[] = {
  { "color-scheme", "Color scheme",
    { "system", "light", "dark" }, { "System", "Light", "Dark", NULL },
    apply_scheme, 0 },
  { "row-density", "File list density",
    { "compact", "default", "comfortable" }, { "Compact", "Default", "Comfortable", NULL },
    apply_density, 1 },
  { "list-scale", "File text and icons",
    { "small", "normal", "large" }, { "Small", "Normal", "Large", NULL },
    apply_scale, 1 },
};

static void
read_choice (GSettings *settings, const char *key, Choice *choice)
{
  g_autofree char *value = g_settings_get_string (settings, key);
  for (guint i = 0; i < G_N_ELEMENTS (choice->values); i++)
    if (g_str_equal (value, choice->values[i]))
      {
        choice->selected = i;
        choice->apply (i);
        return;
      }
}

void
appearance_init (void)
{
  if (density_css)
    return;
  scale_css = gtk_css_provider_new ();
  gtk_style_context_add_provider_for_display (gdk_display_get_default (),
                                             GTK_STYLE_PROVIDER (scale_css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  density_css = gtk_css_provider_new ();
  gtk_style_context_add_provider_for_display (gdk_display_get_default (),
                                             GTK_STYLE_PROVIDER (density_css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  for (guint i = 0; i < G_N_ELEMENTS (choices); i++)
    {
      Choice *choice = &choices[i];
      GSettings *settings = commander_config_settings_for (choice->key);
      if (settings)
        {
          g_autofree char *signal = g_strconcat ("changed::", choice->key, NULL);
          g_signal_connect (settings, signal, G_CALLBACK (read_choice), choice);
          read_choice (settings, choice->key, choice);
        }
    }
}

static void
select_choice (AdwComboRow *row, GParamSpec *pspec, Choice *choice)
{
  (void) pspec;
  guint index = adw_combo_row_get_selected (row);
  if (index >= G_N_ELEMENTS (choice->values) || index == choice->selected)
    return;
  GSettings *settings = commander_config_settings_for (choice->key);
  if (!settings)
    {
      choice->selected = index;
      choice->apply (index);
    }
  else if (!g_settings_set_string (settings, choice->key, choice->values[index]))
    adw_combo_row_set_selected (row, choice->selected);
}

static void
sync_row (GSettings *settings, const char *key, AdwComboRow *row)
{
  (void) settings;
  for (guint i = 0; i < G_N_ELEMENTS (choices); i++)
    if (g_str_equal (choices[i].key, key))
      adw_combo_row_set_selected (row, choices[i].selected);
}

GtkWidget *
appearance_settings (void)
{
  appearance_init ();
  GtkWidget *group = adw_preferences_group_new ();
  adw_preferences_group_set_title (ADW_PREFERENCES_GROUP (group), "Appearance");
  for (guint i = 0; i < G_N_ELEMENTS (choices); i++)
    {
      Choice *choice = &choices[i];
      GtkWidget *row = adw_combo_row_new ();
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), choice->title);
      g_autoptr(GtkStringList) labels = gtk_string_list_new (choice->labels);
      adw_combo_row_set_model (ADW_COMBO_ROW (row), G_LIST_MODEL (labels));
      adw_combo_row_set_selected (ADW_COMBO_ROW (row), choice->selected);
      g_signal_connect (row, "notify::selected", G_CALLBACK (select_choice), choice);
      GSettings *settings = commander_config_settings_for (choice->key);
      if (settings)
        {
          g_autofree char *signal = g_strconcat ("changed::", choice->key, NULL);
          g_signal_connect_object (settings, signal, G_CALLBACK (sync_row), row, 0);
          g_settings_bind_writable (settings, choice->key, row, "sensitive", FALSE);
        }
      adw_preferences_group_add (ADW_PREFERENCES_GROUP (group), row);
    }
  return group;
}
