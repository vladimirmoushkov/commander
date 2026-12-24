#pragma once

#include "panel.h"

G_BEGIN_DECLS

/* Opens the mass-rename (multirename) dialog for the current selection
 * of @panel (Ctrl+M): a rename mask with a live "old → new" preview.
 * Mask placeholders: {n} = 1-based index of the selection in the
 * current sort order, {name} = base name without extension, {ext} =
 * extension including the dot; everything else is literal. */
void mass_rename_selected (FilePanel *panel);

G_END_DECLS