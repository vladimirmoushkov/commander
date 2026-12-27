#pragma once

#include "panel.h"

G_BEGIN_DECLS

GtkWidget *command_menu_bar_new (void);
/* Refresh both layouts after editing shortcuts or saved commands. */
void command_menu_refresh (GtkWidget *bar, GtkMenuButton *compact);
void command_menu_update_panel (GtkPopoverBin *bin, FilePanel *panel);

G_END_DECLS
