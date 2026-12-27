#pragma once

#include "panel.h"

typedef enum { VIEW_DETAILS, VIEW_COMPACT, VIEW_THUMBNAILS } FileView;
void file_grid_apply (FilePanel *panel, FileView mode);
