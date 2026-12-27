#pragma once

#include <gio/gio.h>

typedef struct _FileMoveJournal FileMoveJournal;

/* A unique staging directory on the same backend as @parent. */
GFile *file_move_make_stage (GFile *parent, const char *prefix,
                            GCancellable *cancellable, GError **error);

FileMoveJournal *file_move_journal_new (void);
void file_move_journal_free (FileMoveJournal *journal);

/* Record a successful native rename. Both directions refuse overwrites. */
gboolean file_move_journal_move (FileMoveJournal *journal,
                                 GFile *from, GFile *to, GError **error);
gboolean file_move_journal_make_directory (FileMoveJournal *journal,
                                           GFile *directory, GError **error);

/* Attempt all inverse moves in reverse order. A failure leaves recovery
 * files in place. The caller must retain its staging directory. */
gboolean file_move_journal_rollback (FileMoveJournal *journal, GError **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (FileMoveJournal, file_move_journal_free)
