#pragma once

#include <gtk/gtk.h>
#include "directory-model.h"

G_BEGIN_DECLS

typedef struct _FilePanel FilePanel;

/* Runs @file as a program or script, with the panel's directory as
 * the working directory. */
void operations_run_file (FilePanel *panel, GFile *file);

/* Copies the selection from @source into @target (F5). */
void operations_copy_selected (FilePanel *source, FilePanel *target);

/* Moves the selection from @source into @target (F6). */
void operations_move_selected (FilePanel *source, FilePanel *target);

/* Copies (or, when @move, moves) an explicit list of files into
 * @target's directory — for paste and external drag & drop, where the
 * files did not come from a panel selection. @files holds owned GFile
 * references and is consumed (freed) by this call. No source panel is
 * involved; progress and errors are reported on @target. */
void operations_copy_files (FilePanel *target, GList *files, gboolean move);

/* Deletes the selected entries of @panel (F8), after confirmation. */
void operations_delete_selected (FilePanel *panel);

/* Renames the first selected entry of @panel (F2). */
void operations_rename_selected (FilePanel *panel);

/* Creates a new directory inside @panel (F7). */
void operations_mkdir (FilePanel *panel);

/* Number of copy/move jobs still in flight (test hooks). */
guint operations_active_jobs (void);

G_END_DECLS