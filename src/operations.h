#pragma once

#include <gtk/gtk.h>
#include "directory-model.h"

G_BEGIN_DECLS

typedef struct _FilePanel FilePanel;

/* Non-modal transfer queue for the main window. Hidden while idle. */
GtkWidget *operations_queue_new (void);

/* Runs @file as a program or script, with the panel's directory as
 * the working directory. */
void operations_run_file (FilePanel *panel, GFile *file);

/* Copies the selection from @source into @target (F5). */
void operations_copy_selected (FilePanel *source, FilePanel *target);

/* Copy selected siblings to new, unused names in the same folder. */
void operations_duplicate_selected (FilePanel *panel);

/* Moves the selection from @source into @target (F6). */
void operations_move_selected (FilePanel *source, FilePanel *target);

/* Copies (or, when @move, moves) an explicit list of files into
 * @target's directory — for paste and external drag & drop, where the
 * files did not come from a panel selection. @files holds owned GFile
 * references and is consumed (freed) by this call. No source panel is
 * involved; progress and errors are reported on @target. */
void operations_copy_files (FilePanel *target, GList *files, gboolean move);

/* Like operations_copy_files(), with the destination captured when an
 * asynchronous clipboard read was requested. @directory is borrowed. */
void operations_copy_files_to (FilePanel *target, GFile *directory,
                               GList *files, gboolean move);

/* Match the snapshot taken during folder comparison to the attributes
 * that the transfer queue rechecks before writing. */
#define TRANSFER_ATTRIBUTES "standard::type,id::file,unix::mode,etag::value,standard::size," \
  "standard::symlink-target,time::modified,time::modified-usec," \
  "time::modified-nsec,time::changed,time::changed-usec,time::changed-nsec"

/* Queue the selected SyncEntry rows as one cancellable copy operation.
 * Consumes @entries, with @from already set for each selected row. */
void operations_sync (FilePanel *a, FilePanel *b, GPtrArray *entries);

/* As for operations_copy_files_to(), but delete the private staging tree
 * @stage after success, cancellation or failure. Borrows @stage. */
void operations_import_files (FilePanel *target, GFile *directory,
                              GList *files, GFile *stage);

/* Deletes the selected entries of @panel (F8), after confirmation. */
void operations_delete_selected (FilePanel *panel);

/* Renames the first selected entry of @panel (F2). */
void operations_rename_selected (FilePanel *panel);

/* Creates a new directory inside @panel (F7). */
void operations_mkdir (FilePanel *panel);

/* Includes queued jobs, so the window cannot close between transfers. */
guint operations_active_jobs (void);
guint operations_transfer_count (void);

G_END_DECLS
