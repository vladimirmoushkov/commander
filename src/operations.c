#include "operations.h"
#include "transfer-center.h"
#include "transfer-safety.h"
#include "window.h"
#include "sync-engine.h"
#include "operation-history.h"
#include "panel.h"
#include "config.h"
#include "dialogs.h"
#include "file-move-journal.h"
#include "file-actions.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static GtkWindow *
panel_window (FilePanel *panel)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (panel));
  if (GTK_IS_WINDOW (root))
    return GTK_WINDOW (root);
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Batch copy / move                                                   */
/* ------------------------------------------------------------------ */

typedef struct
{
  gint64 total;          /* all bytes to transfer */
  gint64 done;           /* bytes finished (absolute) */
  gint64 file_base;      /* done before the current file */
  char file_name[128];   /* display name of the file being copied */
  guint file_index;      /* 1-based */
  guint n_files;
} XferProgress;

typedef struct
{
  GHashTable *plan;     /* selected GFile -> TransferPlan */
  GHashTable *reserved; /* all destination names, including keep-both */
  GList *pending;
  guint remaining[CONFLICT_N_KINDS];
  ConflictAction apply[CONFLICT_N_KINDS];
  gboolean backup_all[CONFLICT_N_KINDS];
  gboolean verify;
  guint verified;        /* completed top-level staged copies */
  GFile *retry_destination; /* preserve explicit names on a retry */
  GString *details;
  GList *checking;       /* entry being validated during preflight */
  guint skipped;
  FilePanel *source;
  FilePanel *target;
  GFile *target_dir;   /* owned */
  GPtrArray *sync;     /* selected SyncEntry rows, in file order */
  GFile *import_stage; /* private extraction root, if any */
  GList *files;        /* owned GFiles */
  GList *iter;         /* current position in files */
  GFileCopyFlags flags;
  gboolean is_move;
  gboolean duplicate;
  gboolean mixed_sources;  /* results, clipboard or external drag */
  HistoryEntry *history;
  guint total;
  guint done;
  GCancellable *cancellable;
  gboolean test_cancel_fired;  /* COMMANDER_TEST_CANCEL_AT already fired */
  gint test_last_pct;
  /* Sliding-window speed samples (U5a): (monotonic µs, absolute bytes
     done) pairs pushed by the 200 ms UI tick, oldest first. The tick
     is main-thread only, so no locking is needed. */
  gint64 speed_ts[16];
  gint64 speed_bytes[16];
  guint speed_n;
  GMutex progress_lock;
  XferProgress progress;
  GtkWidget *xfer_row;  /* owned, keeps child pointers alive */
  GtkWidget *xfer_bar;
  GtkWidget *xfer_detail;
  GtkWidget *xfer_cancel;
  GtkWidget *pause, *up, *down;
  GCond resume;
  gboolean paused;       /* protected by progress_lock on worker threads */
  gboolean verifying;
  char *title;
  guint xfer_tick;
  GFile *source_dir;
  gboolean failed;
} BatchJob;

/* Commander has a single window. The queue lives on its GTK thread and
   only its head can be in preflight, waiting for a choice or publishing.
   In particular the next job sees all results of earlier jobs. */
static GQueue transfers = G_QUEUE_INIT;
static GtkWidget *queue_view;
static guint n_active_jobs;
static void run_batch_job (BatchJob *job);
static void cleanup_import (GFile *stage);

GtkWidget *
operations_queue_new (void)
{
  queue_view = transfer_center_new ();
  g_object_add_weak_pointer (G_OBJECT (queue_view), (gpointer *) &queue_view);
  return queue_view;
}

guint
operations_transfer_count (void)
{
  return transfers.length;
}

static void
update_queue (void)
{
  BatchJob *head = g_queue_peek_head (&transfers);
  for (GList *link = transfers.head; link; link = link->next)
    {
      BatchJob *job = link->data;
      gboolean active = job == head;
      gtk_widget_set_visible (job->pause, active);
      gtk_widget_set_visible (job->up, !active);
      gtk_widget_set_visible (job->down, !active);
      gtk_widget_set_sensitive (job->up, !active && link->prev != transfers.head);
      gtk_widget_set_sensitive (job->down, !active && link->next);
    }
  transfer_center_update (transfers.length, head && head->paused);
}

/* Jobs without a source panel (clipboard paste, external drag & drop —
   see operations_copy_files) report to their target instead; every
   job->source dereference goes through these two helpers. */
static FilePanel *
job_report_panel (BatchJob *job)
{
  return job->source != NULL ? job->source : job->target;
}

static GtkWindow *
job_dialog_window (BatchJob *job)
{
  return panel_window (job_report_panel (job));
}

guint
operations_active_jobs (void)
{
  return n_active_jobs + file_actions_active_jobs ();
}

/* A user can navigate either pane while the job runs. Do not disturb
   unrelated directories or cancel their pending navigation. */
static void
refresh_transfer_panels (BatchJob *job)
{
  FilePanel *panels[] = { job->target, job->source };
  for (guint i = 0; i < G_N_ELEMENTS (panels); i++)
    {
      if (panels[i] == NULL)
        continue;
      GFile *dir = file_panel_get_location (panels[i]);
      if (dir != NULL && ((job->is_move && file_panel_is_results (panels[i])) ||
                          g_file_equal (dir, job->target_dir) ||
                          ((job->is_move || job->sync) && job->source_dir != NULL &&
                           g_file_equal (dir, job->source_dir))))
        directory_model_reload (file_panel_get_model (panels[i]));
    }
}

static void
batch_job_free (BatchJob *job)
{
  gboolean advance = job == g_queue_peek_head (&transfers);
  g_queue_remove (&transfers, job);
  n_active_jobs--;
  g_clear_handle_id (&job->xfer_tick, g_source_remove);
  g_signal_handlers_disconnect_by_data (job->xfer_cancel, job);
  g_signal_handlers_disconnect_by_data (job->pause, job);
  g_signal_handlers_disconnect_by_data (job->up, job);
  g_signal_handlers_disconnect_by_data (job->down, job);
  transfer_center_remove_row (job->xfer_row);
  g_clear_object (&job->xfer_row);
  update_queue ();
  g_free (job->title);
  g_clear_object (&job->retry_destination);
  g_string_free (job->details, TRUE);
  g_cond_clear (&job->resume);
  history_finish (job_dialog_window (job), job->history,
                  job->sync ? "Synchronize" : job->duplicate ? "Duplicate" :
                  job->is_move ? "Move" : "Copy", job->target_dir,
                  job->failed && g_cancellable_is_cancelled (job->cancellable) ? "Cancelled" :
                  job->failed ? "Failed" : job->skipped ? "Skipped items" : NULL);
  g_clear_object (&job->source);
  g_clear_object (&job->source_dir);
  g_clear_pointer (&job->sync, g_ptr_array_unref);
  cleanup_import (job->import_stage);
  g_clear_object (&job->import_stage);
  g_clear_object (&job->target);
  g_clear_object (&job->target_dir);
  g_clear_object (&job->cancellable);
  g_clear_pointer (&job->plan, g_hash_table_unref);
  g_clear_pointer (&job->reserved, g_hash_table_unref);
  g_mutex_clear (&job->progress_lock);
  g_list_free_full (job->files, g_object_unref);
  g_free (job);

  if (advance && !g_queue_is_empty (&transfers))
    run_batch_job (g_queue_peek_head (&transfers));
}

static void issue_transfer (BatchJob *job);

/* ------------------------------------------------------------------ */
/* Transfer queue rows                                                 */
/* ------------------------------------------------------------------ */

static char *
human_bytes (gint64 n)
{
  const char *units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
  double v = (double) n;
  int u = 0;
  while (v >= 1024.0 && u < 4)
    {
      v /= 1024.0;
      u++;
    }
  return g_strdup_printf (u == 0 ? "%.0f %s" : "%.1f %s", v, units[u]);
}

/* ETA rendering (U5a): "m:ss" below an hour, "h:mm:ss" above. */
static char *
format_duration (gint64 seconds)
{
  if (seconds < 0)
    seconds = 0;
  if (seconds >= 3600)
    return g_strdup_printf ("%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT
                            ":%02" G_GINT64_FORMAT,
                            seconds / 3600, (seconds % 3600) / 60,
                            seconds % 60);
  return g_strdup_printf ("%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT,
                          seconds / 60, seconds % 60);
}

static gboolean xfer_ui_tick (gpointer user_data);

/* ------------------------------------------------------------------ */
/* Headless test automation                                            */
/*                                                                     */
/*   COMMANDER_TEST_CANCEL_AT  percent (0-100): once the fraction      */
/*                             reported by xfer_ui_tick() reaches this */
/*                             percentage, the transfer is cancelled    */
/*                             through the very same path as the        */
/*                             Cancel button (cancel_transfer), exactly */
/*                             once per job. Unset = disabled.          */
/*                                                                     */
/*   Note: this platform's GIO offloads big local copies to the kernel */
/*   and reports progress once per finished file, so the fraction      */
/*   advances in jumps — tests using this hook need multi-file jobs    */
/*   (see the cancel cases in tests/run-tests.sh).                     */
/* ------------------------------------------------------------------ */

/* Never pause inside the publication/rollback sequence. A blocked worker
 * wakes on resume or cancel and revalidates before committing the copy. */
static void
wait_if_paused (BatchJob *job)
{
  g_mutex_lock (&job->progress_lock);
  while (job->paused && !g_cancellable_is_cancelled (job->cancellable))
    g_cond_wait (&job->resume, &job->progress_lock);
  g_mutex_unlock (&job->progress_lock);
}

static void
pause_clicked (GtkButton *button, gpointer data)
{
  BatchJob *job = data;
  g_mutex_lock (&job->progress_lock);
  job->paused = !job->paused;
  if (!job->paused)
    g_cond_signal (&job->resume);
  g_mutex_unlock (&job->progress_lock);
  job->speed_n = 0;
  gtk_button_set_label (button, job->paused ? "Resume" : "Pause");
  gtk_label_set_text (GTK_LABEL (job->xfer_detail), job->paused ? "Paused" : "Resuming…");
  update_queue ();
}

static void
reorder_clicked (GtkButton *button, gpointer data)
{
  BatchJob *job = data;
  gboolean up = GTK_WIDGET (button) == job->up;
  GList *link = g_queue_find (&transfers, job);
  if (!link || link == transfers.head ||
      (up ? link->prev == transfers.head : !link->next))
    return;
  GList *before = up ? link->prev : link->next->next;
  g_queue_unlink (&transfers, link);
  g_queue_insert_before_link (&transfers, before, link);
  BatchJob *previous = link->prev->data;
  gtk_box_reorder_child_after (GTK_BOX (transfer_center_rows ()),
                               job->xfer_row, previous->xfer_row);
  update_queue ();
}

static void record_result (BatchJob *job, TransferResult result, const char *summary,
                           GFile *retry_file);

/* A queued row has no outstanding callback. The running row must stay
   alive until the worker has finished any necessary cleanup. */
static void
cancel_transfer (BatchJob *job)
{
  gtk_widget_set_sensitive (job->xfer_cancel, FALSE);
  if (job != g_queue_peek_head (&transfers))
    {
      g_cancellable_cancel (job->cancellable);
      job->failed = TRUE;
      record_result (job, TRANSFER_CANCELLED, "Cancelled before starting", NULL);
      dialogs_toast (GTK_WIDGET (job_dialog_window (job)), "Queued transfer cancelled");
      batch_job_free (job);
      return;
    }
  gtk_label_set_text (GTK_LABEL (job->xfer_detail), "Cancelling…");
  gtk_widget_set_sensitive (job->pause, FALSE);
  g_cancellable_cancel (job->cancellable);
  g_mutex_lock (&job->progress_lock);
  job->paused = FALSE;
  g_cond_signal (&job->resume);
  g_mutex_unlock (&job->progress_lock);
  update_queue ();
}

static void
on_xfer_cancel_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  cancel_transfer ((BatchJob *) user_data);
}

static GtkWidget *
transfer_label (const char *text)
{
  GtkWidget *label = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_single_line_mode (GTK_LABEL (label), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_MIDDLE);
  dialogs_enable_overflow_tooltip (label);
  return label;
}

static void
make_transfer_row (BatchJob *job)
{
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  job->xfer_row = g_object_ref_sink (row);
  gtk_widget_set_margin_start (row, 12);
  gtk_widget_set_margin_end (row, 12);
  gtk_widget_set_margin_top (row, 6);
  gtk_widget_set_margin_bottom (row, 6);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 3);
  gtk_widget_set_hexpand (box, TRUE);
  g_autofree char *basename = g_file_get_basename (job->files->data);
  g_autofree char *name = job->total == 1 && basename != NULL
    ? g_filename_display_name (basename) : g_strdup_printf ("%u items", job->total);
  g_autofree char *dest = g_file_get_parse_name (job->target_dir);
  g_autofree char *title = job->sync ? g_strdup_printf ("Synchronize %s", name) :
    g_strdup_printf ("%s %s → %s",
    job->duplicate ? "Duplicate" : job->is_move ? "Move" : "Copy", name, dest);
  job->title = g_strdup (title);
  GtkWidget *label = transfer_label (title);
  gtk_widget_add_css_class (label, "heading");

  job->xfer_detail = transfer_label ("Queued");
  gtk_widget_add_css_class (job->xfer_detail, "caption");
  job->xfer_bar = gtk_progress_bar_new ();
  gtk_widget_set_visible (job->xfer_bar, FALSE);
  gtk_box_append (GTK_BOX (box), label);
  gtk_box_append (GTK_BOX (box), job->xfer_detail);
  gtk_box_append (GTK_BOX (box), job->xfer_bar);

  job->xfer_cancel = gtk_button_new_with_label ("Cancel");
  gtk_widget_set_valign (job->xfer_cancel, GTK_ALIGN_CENTER);
  g_autofree char *cancel = g_strconcat ("Cancel ", title, NULL);
  gtk_accessible_update_property (GTK_ACCESSIBLE (job->xfer_cancel),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, cancel, -1);
  g_signal_connect (job->xfer_cancel, "clicked",
                    G_CALLBACK (on_xfer_cancel_clicked), job);
  gtk_box_append (GTK_BOX (row), box);
  job->pause = gtk_button_new_with_label ("Pause");
  job->up = gtk_button_new_from_icon_name ("go-up-symbolic");
  job->down = gtk_button_new_from_icon_name ("go-down-symbolic");
  gtk_widget_set_tooltip_text (job->pause, "Pause or resume at the next safe point");
  gtk_widget_set_tooltip_text (job->up, "Move up in queue");
  gtk_widget_set_tooltip_text (job->down, "Move down in queue");
  gtk_accessible_update_property (GTK_ACCESSIBLE (job->up),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "Move up in queue", -1);
  gtk_accessible_update_property (GTK_ACCESSIBLE (job->down),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "Move down in queue", -1);
  GtkWidget *controls[] = { job->pause, job->up, job->down };
  for (guint i = 0; i < G_N_ELEMENTS (controls); i++)
    {
      gtk_widget_set_valign (controls[i], GTK_ALIGN_CENTER);
      g_signal_connect (controls[i], "clicked",
                        G_CALLBACK (i == 0 ? pause_clicked : reorder_clicked), job);
      gtk_box_append (GTK_BOX (row), controls[i]);
    }
  gtk_box_append (GTK_BOX (row), job->xfer_cancel);
  GtkWidget *queue_rows = transfer_center_rows ();
  if (queue_rows != NULL)
    gtk_box_append (GTK_BOX (queue_rows), row);
}

/* Refresh from the worker counters, on the main thread. */
static gboolean
xfer_ui_tick (gpointer user_data)
{
  BatchJob *job = (BatchJob *) user_data;

  if (job->paused || g_cancellable_is_cancelled (job->cancellable))
    return G_SOURCE_CONTINUE;

  if (job->iter == NULL)
    {
      gtk_progress_bar_pulse (GTK_PROGRESS_BAR (job->xfer_bar));
      return G_SOURCE_CONTINUE;
    }

  g_mutex_lock (&job->progress_lock);
  XferProgress progress = job->progress;
  gboolean verifying = job->verifying;
  g_mutex_unlock (&job->progress_lock);
  const XferProgress *x = &progress;
  double fraction = x->total > 0
                      ? (double) x->done / (double) x->total
                      : (double) job->done / MAX (job->total, 1);
  if (fraction > 1.0)
    fraction = 1.0;

  gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (job->xfer_bar),
                                 fraction);

  /* Sliding-average speed over the last ~3 s of samples. */
  gint64 now = g_get_monotonic_time ();
  if (job->speed_n == G_N_ELEMENTS (job->speed_ts))
    {
      memmove (job->speed_ts, job->speed_ts + 1,
               (G_N_ELEMENTS (job->speed_ts) - 1) * sizeof (gint64));
      memmove (job->speed_bytes, job->speed_bytes + 1,
               (G_N_ELEMENTS (job->speed_bytes) - 1) * sizeof (gint64));
      job->speed_n--;
    }
  job->speed_ts[job->speed_n] = now;
  job->speed_bytes[job->speed_n] = x->done;
  job->speed_n++;

  double rate = 0.0;
  if (job->speed_n >= 2)
    {
      /* Two samples at least 0.5 s apart: below that the quotient is
         jitter, and a zero span would divide by zero. */
      gint64 span = job->speed_ts[job->speed_n - 1] - job->speed_ts[0];
      if (span >= 500000)
        rate = (double) (x->done - job->speed_bytes[0]) /
               ((double) span / G_USEC_PER_SEC);
      if (rate < 0.0)
        rate = 0.0;
    }

  g_autofree char *rate_str = NULL;
  g_autofree char *eta_str = NULL;
  if (rate > 0.0)
    {
      g_autofree char *rate_s = human_bytes ((gint64) rate);
      rate_str = g_strconcat (rate_s, "/s", NULL);
      if (x->total > x->done)
        eta_str = format_duration (
          (gint64) ((double) (x->total - x->done) / rate));
    }

  g_autofree char *suffix = NULL;
  if (rate_str != NULL)
    suffix = eta_str != NULL
               ? g_strdup_printf (" — %s, ~%s left", rate_str, eta_str)
               : g_strdup_printf (" — %s", rate_str);

  g_autofree char *done_s = human_bytes (x->done);
  g_autofree char *total_s = human_bytes (x->total);
  g_autofree char *mid = x->total > 0
    ? g_strdup_printf ("%s of %s  (%.1f%%)", done_s, total_s, fraction * 100.0)
    : g_strdup_printf ("%u of %u completed", job->done, job->total);

  g_autofree char *detail;
  if (x->file_name[0] != '\0')
    {
      g_autofree char *prefix =
        x->n_files > 1
          ? g_strdup_printf ("file %u of %u: ", x->file_index, x->n_files)
          : g_strdup ("");
      detail = g_strconcat (prefix, x->file_name, "  —  ", mid,
                            suffix != NULL ? suffix : "", NULL);
    }
  else
    detail = g_strconcat (mid, suffix != NULL ? suffix : "", NULL);

  gtk_label_set_text (GTK_LABEL (job->xfer_detail), verifying ? "Verifying copied data…" : detail);

  /* Test automation: report progress milestones. The speed/ETA suffix
     rides along so the suite can grep for it on the same line. */
  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    {
      int pct = (int) (fraction * 100.0);
      if (pct < 100 && pct / 10 != job->test_last_pct / 10)
        {
          job->test_last_pct = pct;
          g_print ("TEST-TRANSFER: %d%% (%s/%s)%s\n", pct, done_s, total_s,
                   suffix != NULL ? suffix : "");
          fflush (stdout);
        }
    }

  /* Test automation: cancel through the Cancel-button path once the
     reported fraction reaches COMMANDER_TEST_CANCEL_AT (see the hook
     block above); exactly once per job. */
  const char *cancel_at = g_getenv ("COMMANDER_TEST_CANCEL_AT");
  if (cancel_at != NULL && !job->test_cancel_fired)
    {
      int pct = (int) (fraction * 100.0);
      if (pct >= (int) g_ascii_strtoll (cancel_at, NULL, 10))
        {
          job->test_cancel_fired = TRUE;
          cancel_transfer (job);
        }
    }

  return G_SOURCE_CONTINUE;
}

/* A copy is staged next to the destination and published only after the
   copy succeeds. A cancelled or failed copy can then remove its staging
   files without touching a previously existing destination. */
#define TYPE_ATTRIBUTES "standard::type,id::file"
#define COPY_ATTRIBUTES TYPE_ATTRIBUTES ",unix::mode"
#define SOURCE_ATTRIBUTES TRANSFER_ATTRIBUTES
#define LINK_INFO G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS
#define NATIVE_MOVE G_FILE_COPY_NO_FALLBACK_FOR_MOVE

static gboolean
same_identity (GFileInfo *a, GFileInfo *b)
{
  const char *id = g_file_info_get_attribute_string (a, G_FILE_ATTRIBUTE_ID_FILE);
  return id != NULL && b != NULL &&
         g_strcmp0 (id, g_file_info_get_attribute_string (
                          b, G_FILE_ATTRIBUTE_ID_FILE)) == 0;
}

static GFile *
transfer_destination (GFile *source, GFile *directory, GError **error)
{
  g_autofree char *name = g_file_get_basename (source);
  if (name == NULL || *name == '\0' || strchr (name, '/') != NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME,
                           "The source has no transferable filename");
      return NULL;
    }
  return g_file_get_child (directory, name);
}

typedef struct
{
  GFile *destination;
  GFileInfo *incoming;
  GFileInfo *existing;
  GHashTable *merge_targets; /* existing matching descendants at preflight */
  ConflictKind kind;
  SyncEntry *preview; /* borrowed from job->sync */
  gboolean keep_both;
  gboolean backup;
  GFile *backup_file;
  gboolean reprompt;
  gboolean renamed;
  gboolean published;
  gboolean verified;
  gint64 bytes;
} TransferPlan;

static void
transfer_plan_free (gpointer data)
{
  TransferPlan *item = data;
  g_object_unref (item->destination);
  g_clear_object (&item->backup_file);
  g_object_unref (item->incoming);
  g_clear_object (&item->existing);
  g_clear_pointer (&item->merge_targets, g_hash_table_unref);
  g_free (item);
}

/* Never pick a name intended for a later item in the same selection.
   Publication also runs without OVERWRITE in case a new file arrives. */
static gboolean
choose_unused_name (BatchJob *job, TransferPlan *item,
                    GCancellable *cancellable, GError **error)
{
  g_autoptr(GFile) parent = g_file_get_parent (item->destination);
  g_autofree char *base = g_file_get_basename (item->destination);
  const char *suffix = strrchr (base, '.');
  if (suffix == NULL || suffix == base ||
      g_file_info_get_file_type (item->incoming) == G_FILE_TYPE_DIRECTORY)
    suffix = base + strlen (base);
  g_autofree char *stem = g_strndup (base, suffix - base);
  for (guint i = 2; i < G_MAXUINT; i++)
    {
      if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return FALSE;
      g_autofree char *name = g_strdup_printf ("%s (%u)%s", stem, i, suffix);
      g_autoptr(GFile) candidate = g_file_get_child (parent, name);
      if (g_hash_table_contains (job->reserved, candidate))
        continue;
      g_autoptr(GFileInfo) info = g_file_query_info (
        candidate, TYPE_ATTRIBUTES, LINK_INFO, cancellable, error);
      if (info != NULL)
        continue;
      if (!g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        return FALSE;
      g_clear_error (error);
      g_hash_table_add (job->reserved, g_object_ref (candidate));
      g_set_object (&item->destination, candidate);
      g_clear_object (&item->existing);
      return TRUE;
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                       "Could not find an unused destination name");
  return FALSE;
}

static gboolean
check_transfer_paths (GFile *source, GFile *target_dir, GFile *destination,
                      GFileInfo *source_info, GFileInfo *dest_info,
                      GCancellable *cancellable, GError **error)
{
  if (g_file_equal (source, destination) ||
      same_identity (source_info, dest_info))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "Source and destination are the same file");
      return FALSE;
    }

  if (g_file_info_get_file_type (source_info) != G_FILE_TYPE_DIRECTORY)
    return TRUE;

  /* Resolve aliases in the path the user navigated to, while treating
     the selected source entry itself as a symlink if it is one. */
  g_autoptr(GFile) physical_source = g_object_ref (source);
  g_autoptr(GFile) parent = g_object_ref (target_dir);
  const char *source_path = g_file_peek_path (source);
  const char *target_path = g_file_peek_path (target_dir);
  if (source_path != NULL && target_path != NULL)
    {
      g_autofree char *resolved = realpath (source_path, NULL);
      if (resolved != NULL)
        {
          g_clear_object (&physical_source);
          physical_source = g_file_new_for_path (resolved);
        }
      g_clear_pointer (&resolved, g_free);
      resolved = realpath (target_path, NULL);
      if (resolved != NULL)
        {
          g_clear_object (&parent);
          parent = g_file_new_for_path (resolved);
        }
    }

  while (parent != NULL)
    {
      g_autoptr(GFileInfo) parent_info =
        g_file_query_info (parent, G_FILE_ATTRIBUTE_ID_FILE,
                           G_FILE_QUERY_INFO_NONE, cancellable, NULL);
      if (g_file_equal (physical_source, parent) ||
          same_identity (source_info, parent_info))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE,
                               "Cannot transfer a folder into itself");
          return FALSE;
        }
      GFile *next_parent = g_file_get_parent (parent);
      g_object_unref (parent);
      parent = next_parent;
    }
  return !g_cancellable_set_error_if_cancelled (cancellable, error);
}

static gboolean
set_directory_mode (GFile *file, guint32 mode, GCancellable *cancellable,
                    GError **error)
{
  if (!g_file_set_attribute_uint32 (file, G_FILE_ATTRIBUTE_UNIX_MODE, mode,
                                     LINK_INFO, cancellable, error))
    return FALSE;

  g_autoptr(GFileInfo) info = g_file_query_info (file, G_FILE_ATTRIBUTE_UNIX_MODE,
                                                LINK_INFO, cancellable, error);
  if (info == NULL)
    return FALSE;
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_UNIX_MODE) &&
      (g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777) == mode)
    return TRUE;

  g_autofree char *name = g_file_get_parse_name (file);
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
               "The destination cannot preserve the folder permissions of “%s”", name);
  return FALSE;
}

static gboolean
remove_tree_sync (GFile *file, gboolean private_stage, GError **error)
{
  g_autoptr(GFileInfo) info =
    g_file_query_info (file, COPY_ATTRIBUTES, LINK_INFO, NULL, error);
  if (info == NULL)
    return FALSE;
  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
      /* Only temporary copies may have their permissions altered. */
      if (private_stage && g_file_is_native (file))
        {
          guint32 mode = g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777;
          if ((mode & 0700) != 0700 && !set_directory_mode (file, mode | 0700, NULL, error))
            return FALSE;
        }
      g_autoptr(GFileEnumerator) en =
        g_file_enumerate_children (file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                   LINK_INFO, NULL, error);
      if (en == NULL)
        return FALSE;

      GFile *child;
      while (g_file_enumerator_iterate (en, NULL, &child, NULL, error))
        {
          if (child == NULL)
            break;
          if (!remove_tree_sync (child, private_stage, error))
            return FALSE;
        }
      if (*error != NULL)
        return FALSE;
    }

  return g_file_delete (file, NULL, error);
}

static void
xfer_progress_cb (goffset current, goffset total, gpointer user_data)
{
  (void) total;
  BatchJob *job = user_data;
  g_mutex_lock (&job->progress_lock);
  job->progress.done = job->progress.file_base + current;
  g_mutex_unlock (&job->progress_lock);
  wait_if_paused (job);
}

static void
start_file_progress (GFile *source, BatchJob *job)
{
  g_autofree char *name = g_file_get_basename (source);
  g_autofree char *display_name = g_filename_display_name (name);
  g_mutex_lock (&job->progress_lock);
  job->progress.file_base = job->progress.done;
  g_strlcpy (job->progress.file_name, display_name,
             sizeof job->progress.file_name);
  const char *invalid;
  if (!g_utf8_validate (job->progress.file_name, -1, &invalid))
    job->progress.file_name[invalid - job->progress.file_name] = '\0';
  g_mutex_unlock (&job->progress_lock);

  const char *pause = g_getenv ("COMMANDER_TEST_COPY_PAUSE_MS");
  if (pause != NULL && g_getenv ("COMMANDER_TEST_LOG") != NULL)
    g_usleep (1000 * MIN (g_ascii_strtoull (pause, NULL, 10), 5000));
  wait_if_paused (job);
}

static gboolean
copy_tree_sync (GFile *source, GFile *stage, BatchJob *job,
                GFileInfo *stage_root_info, GHashTable *source_snapshot,
                GCancellable *cancellable,
                GError **error)
{
  g_autoptr(GFileInfo) info = g_file_query_info (
    source, source_snapshot != NULL ? SOURCE_ATTRIBUTES : COPY_ATTRIBUTES,
    LINK_INFO, cancellable, error);
  if (info == NULL)
    return FALSE;

  /* The root was recorded before attempting the native move. Record
     every descendant before copying it, including links themselves. */
  if (source_snapshot != NULL && !g_hash_table_contains (source_snapshot, source))
    g_hash_table_insert (source_snapshot, g_object_ref (source), g_object_ref (info));

  if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
    {
      start_file_progress (source, job);
      return g_file_copy (source, stage,
                          G_FILE_COPY_ALL_METADATA | G_FILE_COPY_NOFOLLOW_SYMLINKS,
                          cancellable, xfer_progress_cb, job, error);
    }

  /* Also catch a staging directory reached through a filesystem alias. */
  if (same_identity (info, stage_root_info))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE,
                           "Cannot transfer a folder into itself");
      return FALSE;
    }

  if (!g_file_make_directory (stage, cancellable, error))
    return FALSE;
  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    source, G_FILE_ATTRIBUTE_STANDARD_NAME, LINK_INFO, cancellable, error);
  if (en == NULL)
    return FALSE;

  GFileInfo *child_info;
  GFile *child;
  while (g_file_enumerator_iterate (en, &child_info, &child, cancellable, error))
    {
      if (child == NULL)
        {
          /* A GVfs backend can expose no POSIX modes at either end. */
          if (!g_file_is_native (source) || !g_file_is_native (stage))
            return TRUE;

          if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_UNIX_MODE))
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                   "The source folder permissions could not be read");
              return FALSE;
            }
          guint32 mode = g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777;
          return set_directory_mode (stage, mode, cancellable, error);
        }
      g_autoptr(GFile) child_stage =
        g_file_get_child (stage, g_file_info_get_name (child_info));
      if (!copy_tree_sync (child, child_stage, job, stage_root_info,
                           source_snapshot, cancellable, error))
        return FALSE;
    }
  return FALSE;
}

static gboolean
same_source_timestamp (GFileInfo *a, GFileInfo *b, const char *seconds,
                       const char *micros, const char *nanos)
{
  return g_file_info_get_attribute_uint64 (a, seconds) ==
         g_file_info_get_attribute_uint64 (b, seconds) &&
         g_file_info_get_attribute_uint32 (a, micros) ==
         g_file_info_get_attribute_uint32 (b, micros) &&
         g_file_info_get_attribute_uint32 (a, nanos) ==
         g_file_info_get_attribute_uint32 (b, nanos);
}

typedef enum
{
  VERIFY_MOVE,
  VERIFY_COPY,
  VERIFY_INCOMING,
  VERIFY_DESTINATION
} VerificationRole;

static gboolean
metadata_unchanged (GFile *file, GFileInfo *original_info, GFileInfo *current_info,
                    VerificationRole role, GError **error)
{
  const char *etag = g_file_info_get_attribute_string (original_info,
                                                      G_FILE_ATTRIBUTE_ETAG_VALUE);
  if ((role == VERIFY_MOVE || role == VERIFY_DESTINATION) && etag == NULL &&
      (!g_file_info_has_attribute (original_info, G_FILE_ATTRIBUTE_TIME_MODIFIED) ||
       !g_file_info_has_attribute (current_info, G_FILE_ATTRIBUTE_TIME_MODIFIED)))
    {
      g_autofree char *name = g_file_get_parse_name (file);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   role == VERIFY_DESTINATION ? "The destination cannot be verified: %s"
                                              : "The source cannot be verified: %s", name);
      return FALSE;
    }

  if (g_file_info_get_file_type (original_info) !=
        g_file_info_get_file_type (current_info) ||
      (g_file_info_has_attribute (original_info, G_FILE_ATTRIBUTE_ID_FILE) &&
       !same_identity (original_info, current_info)) ||
      g_file_info_get_attribute_uint32 (original_info, G_FILE_ATTRIBUTE_UNIX_MODE) !=
        g_file_info_get_attribute_uint32 (current_info, G_FILE_ATTRIBUTE_UNIX_MODE) ||
      g_strcmp0 (etag, g_file_info_get_attribute_string (current_info,
                                                         G_FILE_ATTRIBUTE_ETAG_VALUE)) != 0 ||
      g_file_info_get_attribute_uint64 (original_info, G_FILE_ATTRIBUTE_STANDARD_SIZE) !=
        g_file_info_get_attribute_uint64 (current_info, G_FILE_ATTRIBUTE_STANDARD_SIZE) ||
      g_strcmp0 (g_file_info_get_attribute_byte_string (
                   original_info, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET),
                 g_file_info_get_attribute_byte_string (
                   current_info, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET)) != 0 ||
      !same_source_timestamp (original_info, current_info,
                              G_FILE_ATTRIBUTE_TIME_MODIFIED,
                              G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC,
                              "time::modified-nsec") ||
      !same_source_timestamp (original_info, current_info,
                              G_FILE_ATTRIBUTE_TIME_CHANGED,
                              G_FILE_ATTRIBUTE_TIME_CHANGED_USEC,
                              "time::changed-nsec"))
    {
      g_autofree char *name = g_file_get_parse_name (file);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                   role == VERIFY_DESTINATION ? "The destination changed during the transfer: %s"
                   : role == VERIFY_INCOMING ? "The incoming item changed since comparison: %s"
                   : role == VERIFY_COPY ? "The source changed during the copy: %s"
                   : "The source changed during the move: %s", name);
      return FALSE;
    }

  return TRUE;
}

static gint
compare_child_names (gconstpointer a, gconstpointer b)
{
  return g_strcmp0 (*(char *const *) a, *(char *const *) b);
}

typedef struct
{
  GFile *file;
  GFileInfo *info;
  guint32 mode;
} NewDirectoryMode;

static void
new_directory_mode_free (gpointer data)
{
  NewDirectoryMode *entry = data;
  g_object_unref (entry->file);
  g_object_unref (entry->info);
  g_free (entry);
}

static gboolean
merge_staged_directory (GFile *staged_dir, GFile *destination, GFile *backup_dir,
                        FileMoveJournal *journal, GPtrArray *new_modes,
                        gboolean is_new, GHashTable *targets,
                        GCancellable *cancellable, GError **error)
{
  g_autoptr(GFileInfo) destination_info = NULL;
  guint32 mode = 0;
  if (g_file_is_native (staged_dir))
    {
      g_autoptr(GFileInfo) stage_info = g_file_query_info (
        staged_dir, G_FILE_ATTRIBUTE_UNIX_MODE, LINK_INFO, NULL, error);
      if (stage_info == NULL)
        return FALSE;
      mode = g_file_info_get_attribute_uint32 (stage_info, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777;
      /* Merges move children out of a private staging tree. */
      if ((mode & 0700) != 0700 && !set_directory_mode (staged_dir, mode | 0700, NULL, error))
        return FALSE;
      if (is_new)
        {
          destination_info = g_file_query_info (destination, G_FILE_ATTRIBUTE_ID_FILE,
                                                LINK_INFO, NULL, error);
          if (destination_info == NULL)
            return FALSE;
        }
    }

  if (!g_file_make_directory (backup_dir, NULL, error))
    return FALSE;

  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    staged_dir, G_FILE_ATTRIBUTE_STANDARD_NAME, LINK_INFO, NULL, error);
  if (en == NULL)
    return FALSE;

  g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
  GFileInfo *child_info;
  while (g_file_enumerator_iterate (en, &child_info, NULL, NULL, error))
    {
      if (child_info == NULL)
        break;
      g_ptr_array_add (names, g_strdup (g_file_info_get_name (child_info)));
    }
  if (*error != NULL)
    return FALSE;
  g_ptr_array_sort (names, compare_child_names);

  for (guint i = 0; i < names->len; i++)
    {
      if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return FALSE;
      const char *name = g_ptr_array_index (names, i);
      g_autoptr(GFile) staged = g_file_get_child (staged_dir, name);
      g_autoptr(GFile) target = g_file_get_child (destination, name);
      g_autoptr(GFile) backup = g_file_get_child (backup_dir, name);
      g_autoptr(GError) query_error = NULL;
      g_autoptr(GFileInfo) target_info = g_file_query_info (
        target, SOURCE_ATTRIBUTES, LINK_INFO, cancellable, &query_error);

      if (target_info == NULL &&
          !g_error_matches (query_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        {
          g_propagate_error (error, g_steal_pointer (&query_error));
          return FALSE;
        }

      /* A folder timestamp does not reflect edits to the contents of
       * its children. Only replace entries seen before confirmation. */
      GFileInfo *expected = g_hash_table_lookup (targets, target);
      if ((target_info != NULL) != (expected != NULL))
        {
          g_autofree char *path = g_file_get_parse_name (target);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                       "The destination changed during the transfer: %s", path);
          return FALSE;
        }
      if (expected && !metadata_unchanged (target, expected, target_info,
                                           VERIFY_DESTINATION, error))
        return FALSE;

      gboolean source_is_dir =
        g_file_query_file_type (staged, LINK_INFO, NULL) == G_FILE_TYPE_DIRECTORY;
      if (target_info != NULL && source_is_dir !=
          (g_file_info_get_file_type (target_info) == G_FILE_TYPE_DIRECTORY))
        {
          g_autofree char *path = g_file_get_parse_name (target);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                       "A directory and a file conflict at “%s”", path);
          return FALSE;
        }

      if (source_is_dir)
        {
          /* Journal new directories separately so rollback only removes
             empty directories after restoring the files we published. */
          if (target_info == NULL &&
              !file_move_journal_make_directory (journal, target, error))
            return FALSE;
          if (!merge_staged_directory (staged, target, backup, journal, new_modes,
                                       target_info == NULL, targets, cancellable, error))
            return FALSE;
          continue;
        }

      if (target_info != NULL && !file_move_journal_move (journal, target, backup, error))
        return FALSE;
      if (!file_move_journal_move (journal, staged, target, error))
        return FALSE;
    }

  if (destination_info != NULL)
    {
      NewDirectoryMode *entry = g_new (NewDirectoryMode, 1);
      *entry = (NewDirectoryMode) { g_object_ref (destination),
                                    g_steal_pointer (&destination_info), mode };
      g_ptr_array_add (new_modes, entry);
    }
  return TRUE;
}

static gboolean
set_new_directory_mode (NewDirectoryMode *entry, guint32 mode, GError **error)
{
  g_autoptr(GFileInfo) current = g_file_query_info (entry->file, TYPE_ATTRIBUTES,
                                                   LINK_INFO, NULL, error);
  if (current == NULL)
    return FALSE;
  if (g_file_info_get_file_type (current) != G_FILE_TYPE_DIRECTORY ||
      !same_identity (entry->info, current))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                           "The new destination directory changed during the transfer");
      return FALSE;
    }
  return set_directory_mode (entry->file, mode, NULL, error);
}

static gboolean
finish_directory_modes (GPtrArray *entries, GError **error)
{
  for (guint i = 0; i < entries->len; i++)
    {
      NewDirectoryMode *entry = g_ptr_array_index (entries, i);
      if (set_new_directory_mode (entry, entry->mode, error))
        continue;

      /* Reopen only directories created by this merge, from parent to
         child, so the journal can restore files even after chmod. */
      for (guint j = i + 1; j > 0; j--)
        {
          NewDirectoryMode *pending = g_ptr_array_index (entries, j - 1);
          g_autoptr(GError) reset_error = NULL;
          if (!set_new_directory_mode (pending, 0700, &reset_error))
            g_warning ("Could not reopen a merge directory: %s", reset_error->message);
        }
      return FALSE;
    }
  return TRUE;
}

static gboolean
publish_copy (GFile *stage, GFile *payload, GFile *destination,
              GFileCopyFlags flags, GHashTable *targets, GCancellable *cancellable,
              gboolean *keep_stage, GError **error)
{
  gboolean directory = g_file_query_file_type (payload, LINK_INFO, NULL) == G_FILE_TYPE_DIRECTORY;
  /* Existing folders keep their permissions, even when empty. */
  GFileCopyFlags move_flags = directory ? flags & ~G_FILE_COPY_OVERWRITE : flags;
  if (g_file_move (payload, destination, move_flags | NATIVE_MOVE,
                   NULL, NULL, NULL, error))
    return TRUE;

  if (!directory || !targets || !(flags & G_FILE_COPY_OVERWRITE) ||
      !(g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE) ||
        g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_EXISTS)) ||
      g_file_query_file_type (destination, LINK_INFO, NULL) != G_FILE_TYPE_DIRECTORY)
    return FALSE;

  g_clear_error (error);
  g_autoptr(GFile) backup_dir = g_file_get_child (stage, "backups");
  g_autoptr(FileMoveJournal) journal = file_move_journal_new ();
  g_autoptr(GPtrArray) modes = g_ptr_array_new_with_free_func (new_directory_mode_free);
  if (merge_staged_directory (payload, destination, backup_dir, journal, modes, FALSE,
                              targets, cancellable, error) &&
      finish_directory_modes (modes, error))
    return TRUE;

  g_autoptr(GError) rollback_error = NULL;
  if (!file_move_journal_rollback (journal, &rollback_error))
    {
      *keep_stage = TRUE;
      g_autofree char *path = g_file_get_parse_name (stage);
      g_autoptr(GError) original = g_steal_pointer (error);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Rollback incomplete. Recovery files are in “%s”. %s. %s",
                   path, rollback_error->message, original->message);
    }
  return FALSE;
}

static gboolean
file_unchanged (GFile *file, GFileInfo *original_info, VerificationRole role,
                GCancellable *cancellable, GError **error)
{
  g_autoptr(GFileInfo) current_info = g_file_query_info (
    file, SOURCE_ATTRIBUTES, LINK_INFO, cancellable, error);
  return current_info && metadata_unchanged (file, original_info, current_info, role, error);
}

static gboolean
source_tree_unchanged (GHashTable *source_snapshot, GCancellable *cancellable,
                       GError **error)
{
  if (source_snapshot == NULL)
    return TRUE;

  GHashTableIter iter;
  gpointer file, info;
  g_hash_table_iter_init (&iter, source_snapshot);
  while (g_hash_table_iter_next (&iter, &file, &info))
    if (!file_unchanged (file, info, VERIFY_MOVE, cancellable, error))
      return FALSE;
  return TRUE;
}

static gboolean
copy_and_publish (GFile *source, GFile *destination, BatchJob *job,
                  GHashTable *source_snapshot,
                  GCancellable *cancellable, GError **error)
{
  g_autoptr(GFile) parent = g_file_get_parent (destination);
  TransferPlan *item = g_hash_table_lookup (job->plan, source);
  g_autoptr(GFile) stage = NULL;
  g_autoptr(GFile) payload = NULL;
  gboolean staged;
  if (g_file_is_native (source) &&
      g_file_info_get_file_type (item->incoming) == G_FILE_TYPE_REGULAR &&
      (g_file_has_uri_scheme (destination, "dav") || g_file_has_uri_scheme (destination, "davs")))
    {
      g_autofree char *id = g_uuid_string_random ();
      g_autofree char *name = g_strconcat (".commander-copy-", id, NULL);
      payload = g_file_get_child (parent, name);
      /* Reserve a sibling exclusively before copying so cancellation can
       * safely clean up a partial upload. WebDAV collections require extra
       * round trips and GVfs can fail to read their size on deletion. */
      g_autoptr(GFileOutputStream) reservation =
        g_file_create (payload, G_FILE_CREATE_PRIVATE, cancellable, error);
      if (!reservation)
        return FALSE;
      if (!g_output_stream_close (G_OUTPUT_STREAM (reservation), NULL, error))
        {
          /* A failed PUT can mean a name collision. We cannot assume
           * ownership of anything at this path until close succeeds. */
          g_autofree char *path = g_file_get_parse_name (payload);
          g_prefix_error (error, "Could not reserve temporary file “%s”. ", path);
          return FALSE;
        }
      start_file_progress (source, job);
      staged = g_file_copy (source, payload, G_FILE_COPY_ALL_METADATA |
                            G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_OVERWRITE,
                            cancellable, xfer_progress_cb, job, error);
    }
  else
    {
      stage = file_move_make_stage (parent, ".commander-copy-", cancellable, error);
      if (!stage)
        return FALSE;
      payload = g_file_get_child (stage, "item");
      g_autoptr(GFileInfo) stage_info = g_file_query_info (
        stage, G_FILE_ATTRIBUTE_ID_FILE, LINK_INFO, cancellable, NULL);
      staged = copy_tree_sync (source, payload, job, stage_info, source_snapshot,
                               cancellable, error);
    }

  if (staged && job->verify)
    {
      g_mutex_lock (&job->progress_lock);
      job->verifying = TRUE;
      g_mutex_unlock (&job->progress_lock);
      staged = transfer_verify_copy (source, payload, cancellable, error);
      item->verified = staged;
      g_mutex_lock (&job->progress_lock);
      job->verifying = FALSE;
      g_mutex_unlock (&job->progress_lock);
    }
  if (staged)
    wait_if_paused (job);
  gboolean keep_stage = FALSE;
  gboolean copied = staged &&
    source_tree_unchanged (source_snapshot, cancellable, error) &&
    !g_cancellable_set_error_if_cancelled (cancellable, error) &&
    (!item->preview || sync_check_parents (item->preview, cancellable, error)) &&
    (job->is_move || file_unchanged (source, item->incoming,
                                     item->preview ? VERIFY_INCOMING : VERIFY_COPY,
                                     cancellable, error)) &&
    (!item->existing || file_unchanged (destination, item->existing, VERIFY_DESTINATION,
                                       cancellable, error)) &&
    publish_copy (stage, payload, destination, job->flags, item->merge_targets,
                  cancellable, &keep_stage, error);

  item->published = copied || keep_stage;
  if (keep_stage)
    return FALSE;

  g_autoptr(GError) cleanup_error = NULL;
  if (!stage)
    {
      if (!copied && !g_file_delete (payload, NULL, &cleanup_error) &&
          !g_error_matches (cleanup_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        g_warning ("Could not clean up staged upload: %s", cleanup_error->message);
      return copied;
    }
  if (!remove_tree_sync (stage, TRUE, &cleanup_error))
    {
      if (copied)
        g_propagate_error (error, g_steal_pointer (&cleanup_error));
      else
        g_warning ("Could not clean up transfer staging directory: %s",
                   cleanup_error->message);
      return FALSE;
    }
  return copied;
}

static gboolean
transfer_item (GFile *source, BatchJob *job, GCancellable *cancellable,
               GError **error)
{
  TransferPlan *item = g_hash_table_lookup (job->plan, source);
  wait_if_paused (job);
  if (item->preview && !sync_check_parents (item->preview, cancellable, error))
    return FALSE;
  if ((item->existing || item->preview || item->keep_both || item->renamed) &&
      !file_unchanged (source, item->incoming, item->preview ? VERIFY_INCOMING :
                       job->is_move ? VERIFY_MOVE : VERIFY_COPY, cancellable, error))
    return FALSE;
  if (item->keep_both && !choose_unused_name (job, item, cancellable, error))
    return FALSE;
  g_autoptr(GFile) destination = g_object_ref (item->destination);
  g_autoptr(GFile) parent = g_file_get_parent (destination);
  job->flags &= ~G_FILE_COPY_OVERWRITE;
  if (item->existing != NULL)
    {
      if (!file_unchanged (destination, item->existing, VERIFY_DESTINATION, cancellable, error))
        return FALSE;
      job->flags |= G_FILE_COPY_OVERWRITE;
    }
  g_autoptr(GFileInfo) source_info =
    g_file_query_info (source, SOURCE_ATTRIBUTES, LINK_INFO, cancellable, error);
  g_autoptr(GFileInfo) dest_info = g_file_query_info (
    destination, TYPE_ATTRIBUTES, LINK_INFO, cancellable, NULL);
  if (source_info == NULL ||
      !check_transfer_paths (source, parent, destination,
                             source_info, dest_info, cancellable, error))
    return FALSE;

  if (item->backup && item->existing)
    {
      item->backup_file = transfer_backup_file (destination, item->existing, job->reserved,
                                                 cancellable, error);
      if (!item->backup_file)
        return FALSE;
      wait_if_paused (job);
      if (!file_unchanged (destination, item->existing, VERIFY_DESTINATION, cancellable, error) ||
          !file_unchanged (source, item->incoming, VERIFY_INCOMING, cancellable, error))
        return FALSE;
    }

  g_autoptr(GHashTable) source_snapshot = NULL;
  if (job->is_move)
    {
      gboolean directory = g_file_info_get_file_type (source_info) == G_FILE_TYPE_DIRECTORY;
      GFileCopyFlags move_flags = directory ? job->flags & ~G_FILE_COPY_OVERWRITE : job->flags;
      if (g_file_move (source, destination, move_flags | NATIVE_MOVE,
                       cancellable, NULL, NULL, error))
        return TRUE;

      gboolean merge = directory && (job->flags & G_FILE_COPY_OVERWRITE) &&
        (g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE) ||
         g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_EXISTS)) &&
        g_file_query_file_type (destination, LINK_INFO, cancellable) == G_FILE_TYPE_DIRECTORY;
      if (!merge && !g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
        return FALSE;
      g_clear_error (error);
      source_snapshot = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                               g_object_unref, g_object_unref);
      g_hash_table_insert (source_snapshot, g_object_ref (source),
                           g_object_ref (source_info));
    }

  if (!copy_and_publish (source, destination, job, source_snapshot, cancellable, error))
    return FALSE;

  if (!job->is_move)
    return TRUE;

  if (!source_tree_unchanged (source_snapshot, NULL, error))
    {
      g_prefix_error (error, "The copy succeeded but the source could not be verified: ");
      return FALSE;
    }

  if (!g_file_trash (source, NULL, NULL) && !remove_tree_sync (source, FALSE, error))
    {
      g_prefix_error (error, "The copy succeeded but the source could not be removed: ");
      return FALSE;
    }
  return TRUE;
}

static void
transfer_worker (GTask *task, gpointer source_object,
                 gpointer task_data, GCancellable *cancellable)
{
  g_autoptr(GError) error = NULL;
  BatchJob *job = task_data;
  if (transfer_item (G_FILE (source_object), job, cancellable, &error))
    {
      TransferPlan *item = g_hash_table_lookup (job->plan, source_object);
      history_record_transfer (&job->history, G_FILE (source_object), item->destination,
                               job->is_move, item->existing != NULL);
      g_task_return_boolean (task, TRUE);
    }
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void start_batch_job (FilePanel *source, FilePanel *target, GFile *target_dir,
                             GList *files, gboolean is_move, GPtrArray *sync,
                             GFile *import_stage, GFile *retry_destination);

/* Keep only the paths needed to retry one item. Never reuse an earlier
 * overwrite decision or keep a private archive staging tree alive. */
typedef struct
{
  FilePanel *target;
  FilePanel *source;
  GFile *directory;
  GFile *file;
  GFile *destination;
  gboolean move;
} TransferRecord;

static void
record_free (gpointer data)
{
  TransferRecord *record = data;
  g_object_unref (record->target);
  g_clear_object (&record->source);
  g_object_unref (record->directory);
  g_clear_object (&record->file);
  g_clear_object (&record->destination);
  g_free (record);
}

static void
open_destination (GtkButton *button G_GNUC_UNUSED, gpointer data)
{
  TransferRecord *record = data;
  commander_window_open_folder (record->target, record->directory);
}

static void
retry_transfer (GtkButton *button, gpointer data)
{
  TransferRecord *record = data;
  if (history_busy ())
    {
      dialogs_toast (GTK_WIDGET (panel_window (record->target)), "Wait for undo to finish.");
      return;
    }
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  start_batch_job (record->source, record->target, record->directory,
                   g_list_append (NULL, g_object_ref (record->file)), record->move,
                   NULL, NULL, record->destination);
}

static void
record_result (BatchJob *job, TransferResult result, const char *summary, GFile *retry_file)
{
  TransferRecord *record = g_new0 (TransferRecord, 1);
  /* A sync can copy in either direction. Offer the receiving panel
   * for a one-way plan and list each actual path for mixed plans. */
  gboolean to_a = FALSE, to_b = FALSE;
  if (job->sync)
    for (guint i = 0; i < job->sync->len; i++)
      {
        SyncEntry *entry = g_ptr_array_index (job->sync, i);
        to_a |= entry->from == 1;
        to_b |= entry->from == 0;
      }
  gboolean reverse = to_a && !to_b;
  record->target = g_object_ref (reverse ? job->source : job->target);
  record->directory = g_object_ref (reverse ? job->source_dir : job->target_dir);
  if (retry_file && !job->sync && !job->import_stage)
    {
      TransferPlan *item = g_hash_table_lookup (job->plan, retry_file);
      if (!item || !item->published)
        {
          record->file = g_object_ref (retry_file);
          record->move = job->is_move;
          if (job->source || job->duplicate)
            record->source = g_object_ref (job->source ? job->source : job->target);
          record->destination = item && item->renamed ? g_object_ref (item->destination) :
            job->retry_destination ? g_object_ref (job->retry_destination) :
            transfer_destination (retry_file, job->target_dir, NULL);
        }
    }
  if (retry_file && job->sync)
    g_string_append (job->details, "\nCompare the folders again before synchronizing.");
  if (retry_file && job->import_stage)
    g_string_append (job->details, "\nReopen the archive to extract this item again.");
  g_autofree char *detail = g_strconcat (summary, job->details->str, NULL);
  if (g_getenv ("COMMANDER_TEST_LOG"))
    g_print ("TEST-RESULT: %s — %s\n", job->title, detail);
  transfer_center_record (result, job->title, detail, record->directory,
                          G_CALLBACK (open_destination),
                          record->destination ? G_CALLBACK (retry_transfer) : NULL,
                          record, record_free);
}

static void
describe_item (BatchJob *job, const char *label, GFile *file)
{
  g_autofree char *path = g_file_get_parse_name (file);
  g_string_append_printf (job->details, "\n%s  %s", label, path);
}

static void
report_transfer_error (BatchJob *job, GError *error)
{
  job->failed = TRUE;
  gboolean cancelled = g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  GList *failed = job->iter ? job->iter : job->checking;
  if (!cancelled)
    {
      for (GList *l = job->iter ? job->iter : job->files; l; l = l->next)
        describe_item (job, l == failed ? "Failed" : "Not started", l->data);
    }
  g_autofree char *summary = g_strdup_printf ("%u completed · %u skipped\n%s",
                                              job->done, job->skipped, error->message);
  record_result (job, cancelled ? TRANSFER_CANCELLED : TRANSFER_FAILED, summary,
                 !cancelled && failed ? failed->data : NULL);
  if (cancelled)
    {
      g_cancellable_cancel (job->cancellable);
      file_panel_show_message (job_report_panel (job), "Transfer cancelled");
      dialogs_toast (GTK_WIDGET (job_dialog_window (job)), "Transfer cancelled");
    }
  else
    {
      file_panel_show_message (job_report_panel (job), error->message);
      dialogs_show_message (job_dialog_window (job),
                            job->is_move ? "Move failed" : "Copy failed",
                            error->message);
    }

  refresh_transfer_panels (job);
  batch_job_free (job);
}

static void
finish_transfer (BatchJob *job)
{
  g_autofree char *summary = g_strdup_printf ("%s %u item%s",
    job->sync ? "Synchronized" : job->duplicate ? "Duplicated" : job->is_move ? "Moved" : "Copied",
    job->done, job->done == 1 ? "" : "s");
  if (job->verified)
    g_string_append_printf (job->details, "\nVerified %u copied item%s", job->verified,
                            job->verified == 1 ? "" : "s");
  g_autofree char *message = job->skipped
    ? g_strdup_printf ("%s · %u skipped", summary, job->skipped)
    : g_strdup (summary);
  record_result (job, job->skipped ? TRANSFER_SKIPPED : TRANSFER_COMPLETED, message, NULL);
  dialogs_toast (GTK_WIDGET (job_dialog_window (job)), message);
  if (job->done > 0)
    refresh_transfer_panels (job);

  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    {
      g_autofree char *total = human_bytes (job->progress.total);
      g_print ("TEST-TRANSFER: 100%% (%s/%s)\n", total, total);
      fflush (stdout);
    }

  batch_job_free (job);
}

static void
on_transfer_done (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  BatchJob *job = user_data;
  g_autoptr(GError) error = NULL;
  TransferPlan *item = g_hash_table_lookup (job->plan, source_object);
  gboolean success = g_task_propagate_boolean (G_TASK (result), &error);
  if (item->backup_file)
    describe_item (job, "Backup", item->backup_file);
  if (success && item->verified)
    job->verified++;
  if (success && (item->renamed || item->keep_both || job->sync))
    describe_item (job, "Saved", item->destination);
  if (!success)
    {
      report_transfer_error (job, error);
      return;
    }

  job->done++;
  job->iter = job->iter->next;
  if (job->iter != NULL)
    {
      if (g_cancellable_set_error_if_cancelled (job->cancellable, &error))
        report_transfer_error (job, error);
      else
        issue_transfer (job);
      return;
    }

  finish_transfer (job);
}

static void
issue_transfer (BatchJob *job)
{
  if (!job->paused)
    gtk_label_set_text (GTK_LABEL (job->xfer_detail), job->is_move ? "Moving…" : "Copying…");
  g_mutex_lock (&job->progress_lock);
  job->progress.file_index = job->done + 1;
  g_mutex_unlock (&job->progress_lock);

  g_autoptr(GTask) task = g_task_new (job->iter->data, job->cancellable,
                                     on_transfer_done, job);
  /* Publishing an item completes it, even if Cancel follows the rename. */
  g_task_set_check_cancellable (task, FALSE);
  g_task_set_task_data (task, job, NULL);
  g_task_run_in_thread (task, transfer_worker);
}

/* Resolve every conflict before starting the first transfer. Cancelling a
   later prompt therefore leaves the whole selection untouched. */
static void resolve_conflicts (BatchJob *job);

/* Check after resolving skips and backups. Missing filesystem metadata
 * is not a failure (some GVfs backends never report free space). */
typedef struct
{
  GFile *folder; /* held by the folders table */
  guint64 bytes;
} Budget;

static void
space_worker (GTask *task, gpointer unused G_GNUC_UNUSED, gpointer data, GCancellable *cancel)
{
  BatchJob *job = data;
  g_autoptr(GHashTable) budgets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_autoptr(GHashTable) folders = g_hash_table_new_full (
    g_file_hash, (GEqualFunc) g_file_equal, g_object_unref, g_free);
  for (GList *l = job->files; l; l = l->next)
    {
      if (g_task_return_error_if_cancelled (task))
        return;
      TransferPlan *item = g_hash_table_lookup (job->plan, l->data);
      g_autoptr(GFile) folder = g_file_get_parent (item->destination);
      char *id = g_hash_table_lookup (folders, folder);
      if (!id)
        {
          g_autoptr(GFileInfo) info = g_file_query_info (
            folder, G_FILE_ATTRIBUTE_ID_FILESYSTEM, G_FILE_QUERY_INFO_NONE, cancel, NULL);
          const char *fs = info ? g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM) : NULL;
          id = fs ? g_strdup (fs) : g_file_get_uri (folder);
          g_hash_table_insert (folders, g_object_ref (folder), id);
        }
      Budget *budget = g_hash_table_lookup (budgets, id);
      if (!budget)
        {
          budget = g_new0 (Budget, 1);
          budget->folder = folder;
          g_hash_table_insert (budgets, g_strdup (id), budget);
        }
      const char *from = g_file_info_get_attribute_string (item->incoming, G_FILE_ATTRIBUTE_ID_FILESYSTEM);
      gboolean rename = job->is_move && from && g_str_equal (from, id) &&
        (item->kind != CONFLICT_FOLDERS || item->keep_both || !item->existing);
      if (!rename)
        budget->bytes += item->bytes;
      if (item->backup)
        budget->bytes += g_file_info_get_size (item->existing);
    }

  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init (&iter, budgets);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      Budget *budget = value;
      if (!budget->bytes)
        continue;
      g_autoptr(GFileInfo) info = g_file_query_filesystem_info (
        budget->folder, G_FILE_ATTRIBUTE_FILESYSTEM_FREE, cancel, NULL);
      if (!info || !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
        continue;
      guint64 available = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
      if (available < budget->bytes)
        {
          g_autofree char *folder = g_file_get_parse_name (budget->folder);
          g_autofree char *need = g_format_size (budget->bytes);
          g_autofree char *have = g_format_size (available);
          g_task_return_pointer (task, g_strdup_printf (
            "The transfer to “%s” may need %s, but only %s is free. Continue anyway?",
            folder, need, have), g_free);
          return;
        }
    }
  g_task_return_pointer (task, NULL, NULL);
}

static void
start_items (gboolean accepted, gpointer data)
{
  BatchJob *job = data;
  if (!accepted || g_cancellable_is_cancelled (job->cancellable))
    {
      g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                    "Transfer cancelled");
      report_transfer_error (job, error);
      return;
    }
  job->iter = job->files;
  issue_transfer (job);
}

static void
space_checked (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
  BatchJob *job = data;
  g_autoptr(GError) error = NULL;
  g_autofree char *warning = g_task_propagate_pointer (G_TASK (result), &error);
  if (error)
    report_transfer_error (job, error);
  else if (warning)
    {
      if (g_getenv ("COMMANDER_TEST_LOG"))
        g_print ("TEST-SPACE: %s\n", warning);
      dialogs_confirm (job_dialog_window (job), "Not enough free space", warning,
                       TRUE, "Continue", start_items, job);
    }
  else
    start_items (TRUE, job);
}

static gboolean
regular_pair (TransferPlan *item)
{
  return g_file_info_get_file_type (item->incoming) == G_FILE_TYPE_REGULAR &&
         g_file_info_get_file_type (item->existing) == G_FILE_TYPE_REGULAR;
}

static void
skip_item (BatchJob *job, const char *reason)
{
  GList *link = job->pending;
  TransferPlan *item = g_hash_table_lookup (job->plan, link->data);
  describe_item (job, reason, link->data);
  job->pending = link->next;
  job->skipped++;
  job->total--;
  g_mutex_lock (&job->progress_lock);
  job->progress.n_files = job->total;
  job->progress.total -= item->bytes;
  g_mutex_unlock (&job->progress_lock);
  g_object_unref (link->data);
  job->files = g_list_delete_link (job->files, link);
}

/* Comparison and validation of a custom name may require network access.
 * Neither is allowed to change a file during preflight. */
static void
decision_worker (GTask *task, gpointer unused G_GNUC_UNUSED, gpointer data, GCancellable *cancel)
{
  BatchJob *job = data;
  GFile *source = job->pending->data;
  TransferPlan *item = g_hash_table_lookup (job->plan, source);
  const char *name = g_object_get_data (G_OBJECT (task), "new-name");
  g_autoptr(GError) error = NULL;
  if (name)
    {
      g_autoptr(GFile) parent = g_file_get_parent (item->destination);
      g_autoptr(GFile) child = g_file_get_child_for_display_name (parent, name, &error);
      if (child)
        {
          g_autoptr(GFileInfo) info = g_file_query_info (child, TYPE_ATTRIBUTES, LINK_INFO, cancel, &error);
          if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
            g_clear_error (&error);
          if (!error && (info || g_hash_table_contains (job->reserved, child)))
            g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                                 "That name is already in use. Choose another name.");
          if (!error)
            {
              g_hash_table_add (job->reserved, g_object_ref (child));
              g_set_object (&item->destination, child);
              g_clear_object (&item->existing);
              item->renamed = TRUE;
              g_task_return_boolean (task, TRUE);
              return;
            }
        }
    }
  else
    {
      gboolean equal;
      if (transfer_files_equal (source, item->destination, &equal, cancel, &error) &&
          file_unchanged (source, item->incoming, VERIFY_INCOMING, cancel, &error) &&
          file_unchanged (item->destination, item->existing, VERIFY_DESTINATION, cancel, &error))
        {
          g_task_return_boolean (task, equal);
          return;
        }
    }
  g_task_return_error (task, g_steal_pointer (&error));
}

static void
decision_done (GObject *object G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
  BatchJob *job = data;
  g_autoptr(GError) error = NULL;
  gboolean matched = g_task_propagate_boolean (G_TASK (result), &error);
  TransferPlan *item = g_hash_table_lookup (job->plan, job->pending->data);
  if (error)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_EXISTS))
        {
          const char *name = g_object_get_data (G_OBJECT (result), "new-name");
          g_object_set_data_full (G_OBJECT (item->incoming), "commander-name-conflict",
                                  g_strdup (name), g_free);
          item->reprompt = TRUE;
          resolve_conflicts (job);
          return;
        }
      job->checking = job->pending;
      report_transfer_error (job, error);
      return;
    }
  if (item->renamed)
    job->pending = job->pending->next;
  else if (matched)
    skip_item (job, "Skipped identical file");
  else
    {
      item->reprompt = TRUE;
      g_object_set_data (G_OBJECT (item->incoming), "commander-different", GINT_TO_POINTER (1));
    }
  resolve_conflicts (job);
}

/* TRUE advances the synchronous loop. FALSE leaves the next step to
 * the worker callback or finishes a cancelled job. */
static gboolean
apply_decision (BatchJob *job, ConflictAction action, const char *name, gboolean backup)
{
  TransferPlan *item = g_hash_table_lookup (job->plan, job->pending->data);
  if (action == CONFLICT_CANCEL || g_cancellable_is_cancelled (job->cancellable))
    {
      start_items (FALSE, job);
      return FALSE;
    }
  if (action == CONFLICT_RENAME || action == CONFLICT_SKIP_IDENTICAL)
    {
      if (action == CONFLICT_RENAME &&
          (!name || !*name || strchr (name, '/') || g_str_equal (name, ".") || g_str_equal (name, "..")))
        {
          start_items (FALSE, job);
          return FALSE;
        }
      gtk_label_set_text (GTK_LABEL (job->xfer_detail), name ? "Checking name…" : "Comparing files…");
      g_autoptr(GTask) task = g_task_new (NULL, job->cancellable, decision_done, job);
      if (name)
        g_object_set_data_full (G_OBJECT (task), "new-name", g_strdup (name), g_free);
      g_task_set_task_data (task, job, NULL);
      g_task_run_in_thread (task, decision_worker);
      return FALSE;
    }
  if (action == CONFLICT_SKIP)
    skip_item (job, "Skipped");
  else if (action == CONFLICT_NEWER &&
           transfer_compare_modified (item->incoming, item->existing) <= 0)
    skip_item (job, "Skipped · incoming file is not newer");
  else
    {
      item->keep_both = action == CONFLICT_KEEP_BOTH;
      item->backup = backup && !item->keep_both && regular_pair (item);
      job->pending = job->pending->next;
    }
  return TRUE;
}

static void
on_conflict_decision (ConflictAction action, gboolean apply_all, const char *name,
                      gboolean backup, gpointer data)
{
  BatchJob *job = data;
  TransferPlan *item = g_hash_table_lookup (job->plan, job->pending->data);
  if (apply_all && action != CONFLICT_RENAME)
    {
      job->apply[item->kind] = action;
      job->backup_all[item->kind] = backup;
    }
  if (apply_decision (job, action, name, backup))
    resolve_conflicts (job);
}

static void
resolve_conflicts (BatchJob *job)
{
  while (job->pending != NULL)
    {
      GFile *source = job->pending->data;
      TransferPlan *item = g_hash_table_lookup (job->plan, source);
      if (item->existing == NULL)
        {
          job->pending = job->pending->next;
          continue;
        }
      if (!item->reprompt)
        job->remaining[item->kind]--;
      ConflictAction action = job->apply[item->kind];
      if (!action || item->reprompt ||
          ((action == CONFLICT_NEWER || action == CONFLICT_SKIP_IDENTICAL || job->backup_all[item->kind]) &&
           !regular_pair (item)) ||
          (action == CONFLICT_NEWER &&
           (!g_file_info_has_attribute (item->incoming, G_FILE_ATTRIBUTE_TIME_MODIFIED) ||
            !g_file_info_has_attribute (item->existing, G_FILE_ATTRIBUTE_TIME_MODIFIED))))
        {
          dialogs_transfer_conflict (job_dialog_window (job), item->kind,
                                     source, item->incoming, item->destination,
                                     item->existing, job->remaining[item->kind], job->cancellable,
                                     on_conflict_decision, job);
          return;
        }
      if (!apply_decision (job, action, NULL, job->backup_all[item->kind]))
        return;
    }

  if (!job->files)
    {
      finish_transfer (job);
      return;
    }
  gtk_label_set_text (GTK_LABEL (job->xfer_detail), "Checking available space…");
  g_autoptr(GTask) task = g_task_new (NULL, job->cancellable, space_checked, job);
  g_task_set_task_data (task, job, NULL);
  g_task_run_in_thread (task, space_worker);
}

/* Remote directory listings can return the whole snapshot in one request.
 * Keep only names present in the incoming folder. A failed or partial
 * listing falls back to individual queries for the remaining names. */
static gboolean
snapshot_remote_targets (GFile *directory, GHashTable *incoming, GHashTable *targets,
                         GCancellable *cancellable)
{
  if (g_hash_table_size (incoming) < 2)
    return FALSE;
  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    directory, SOURCE_ATTRIBUTES ",standard::name", LINK_INFO, cancellable, NULL);
  if (!en)
    return FALSE;

  GFileInfo *info;
  while (g_file_enumerator_iterate (en, &info, NULL, cancellable, NULL))
    {
      if (!info)
        return TRUE;
      const char *name = g_file_info_get_name (info);
      if (!g_hash_table_contains (incoming, name))
        continue;
      if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_TYPE) ||
          (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_ETAG_VALUE) &&
           !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED)))
        return FALSE;
      g_hash_table_insert (targets, g_file_get_child (directory, name), g_object_ref (info));
    }
  return FALSE;
}

/* Return the corresponding directory for recursion, never a link. The
 * publication path still rechecks every target before replacing it. */
static GFile *
snapshot_target (GFile *directory, const char *name, GHashTable *targets,
                 gboolean complete, GCancellable *cancellable)
{
  if (!directory)
    return NULL;
  g_autoptr(GFile) target = g_file_get_child (directory, name);
  GFileInfo *existing = g_hash_table_lookup (targets, target);
  if (!existing && !complete)
    {
      existing = g_file_query_info (target, SOURCE_ATTRIBUTES, LINK_INFO, cancellable, NULL);
      if (existing)
        g_hash_table_insert (targets, g_object_ref (target), existing);
    }
  if (!existing || g_file_info_get_file_type (existing) != G_FILE_TYPE_DIRECTORY)
    return NULL;
  return g_steal_pointer (&target);
}

static gint64
scan_transfer_tree (GFile *file, GFileInfo *info, GFile *merge_dir,
                    GHashTable *targets, GCancellable *cancellable)
{
  if (g_file_info_get_file_type (info) == G_FILE_TYPE_SYMBOLIC_LINK)
    return 0;
  if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
    return g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_STANDARD_SIZE);

  g_autoptr(GFileEnumerator) en = g_file_enumerate_children (
    file, "standard::name,standard::type,standard::size",
    LINK_INFO, cancellable, NULL);
  if (en == NULL)
    return 0;

  gint64 sum = 0;
  g_autoptr(GHashTable) incoming = NULL;
  if (merge_dir && !g_file_is_native (merge_dir))
    incoming = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_object_unref);
  GFileInfo *child_info;
  GFile *child;
  while (g_file_enumerator_iterate (en, &child_info, &child, cancellable, NULL) &&
         child != NULL)
    {
      const char *name = g_file_info_get_name (child_info);
      if (incoming)
        {
          /* The key belongs to the stored info. */
          g_hash_table_replace (incoming, (gpointer) name, g_object_ref (child_info));
          continue;
        }
      g_autoptr(GFile) target = snapshot_target (merge_dir, name, targets, FALSE, cancellable);
      sum += scan_transfer_tree (child, child_info, target, targets, cancellable);
    }
  if (!incoming || g_cancellable_is_cancelled (cancellable))
    return sum;

  g_clear_object (&en);
  gboolean complete = snapshot_remote_targets (merge_dir, incoming, targets, cancellable);
  GHashTableIter iter;
  gpointer name, value;
  g_hash_table_iter_init (&iter, incoming);
  while (g_hash_table_iter_next (&iter, &name, &value) && !g_cancellable_is_cancelled (cancellable))
    {
      g_autoptr(GFile) source = g_file_get_child (file, name);
      g_autoptr(GFile) target = snapshot_target (merge_dir, name, targets, complete, cancellable);
      sum += scan_transfer_tree (source, value, target, targets, cancellable);
    }
  return sum;
}

static gboolean
has_selected_ancestor (GFile *source, GHashTable *selected)
{
  g_autoptr(GFile) ancestor = g_file_get_parent (source);
  while (ancestor)
    {
      if (g_hash_table_contains (selected, ancestor))
        return TRUE;
      GFile *parent = g_file_get_parent (ancestor);
      g_object_unref (ancestor);
      ancestor = parent;
    }
  return FALSE;
}

/* Validate all selected paths before changing any files, and do the
   potentially slow metadata and size scan off the GTK thread. */
static void
preflight_worker (GTask *task, gpointer source_object, gpointer task_data,
                   GCancellable *cancellable)
{
  (void) source_object;
  BatchJob *job = task_data;
  gint64 total_bytes = 0;
  job->plan = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                     g_object_unref, transfer_plan_free);
  job->reserved = g_hash_table_new_full (
    g_file_hash, (GEqualFunc) g_file_equal, g_object_unref, NULL);
  /* Results can include a folder and its descendants. Moving either
   * one first would invalidate the other half of the plan. */
  g_autoptr(GHashTable) selected = NULL;
  if (job->mixed_sources)
    {
      selected = g_hash_table_new (g_file_hash, (GEqualFunc) g_file_equal);
      for (GList *l = job->files; l; l = l->next)
        if (!g_hash_table_add (selected, l->data))
          {
            g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                     "The same source was selected more than once");
            return;
          }
    }
  guint index = 0;
  for (GList *l = job->files; l != NULL; l = l->next, index++)
    {
      job->checking = l;
      wait_if_paused (job);
      GFile *source = l->data;
      g_autoptr(GError) error = NULL;
      SyncEntry *preview = job->sync ? g_ptr_array_index (job->sync, index) : NULL;
      g_autoptr(GFile) destination = preview
        ? g_object_ref (preview->files[1 - preview->from])
        : job->retry_destination ? g_object_ref (job->retry_destination)
        : transfer_destination (source, job->target_dir, &error);
      if (destination == NULL)
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      if (job->mixed_sources && job->is_move && has_selected_ancestor (source, selected))
        {
          g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                   "Select either a folder or its contents to move.");
          return;
        }
      gboolean collision = !g_hash_table_add (job->reserved, g_object_ref (destination));
      if (collision && !job->mixed_sources)
        {
          g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_EXISTS,
                                   "Selected files have the same destination name");
          return;
        }
      g_autoptr(GFile) parent = g_file_get_parent (destination);
      if (preview && !sync_check_parents (preview, cancellable, &error))
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      g_autoptr(GFileInfo) source_info = g_file_query_info (
        source, SOURCE_ATTRIBUTES ",id::filesystem", LINK_INFO, cancellable, &error);
      /* Preserve all incoming files if two subfolders contain the same
       * name. Never overwrite another selected source in a flat copy. */
      gboolean keep = job->duplicate || collision ||
        (selected && g_hash_table_contains (selected, destination) && !g_file_equal (source, destination));
      g_autoptr(GFileInfo) dest_info = source_info && !keep ? g_file_query_info (
        destination, SOURCE_ATTRIBUTES, LINK_INFO, cancellable, &error) : NULL;
      if (source_info && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        g_clear_error (&error);

      /* A sync preview can sit open while files change. Verify the entire
       * plan before any writes, even when overwrite prompts are disabled. */
      if (!error && preview)
        {
          GFileInfo *expected = preview->info[1 - preview->from];
          if ((dest_info != NULL) != (expected != NULL))
            g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_BUSY,
                                 "A destination changed. Compare the folders again.");
          else if (file_unchanged (source, preview->info[preview->from],
                                   VERIFY_INCOMING, cancellable, &error) && expected)
            file_unchanged (destination, expected, VERIFY_DESTINATION, cancellable, &error);
        }
      if (error != NULL ||
          (!job->duplicate && !check_transfer_paths (source, parent, destination,
                                 source_info, dest_info, cancellable, &error)))
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }

      TransferPlan *item = g_new0 (TransferPlan, 1);
      /* Duplicates always use the keep-both allocator. The final path
       * and source are rechecked in transfer_item before any writes. */
      item->keep_both = keep;
      item->preview = preview;
      if (dest_info != NULL)
        {
          gboolean src_dir = g_file_info_get_file_type (source_info) == G_FILE_TYPE_DIRECTORY;
          gboolean dst_dir = g_file_info_get_file_type (dest_info) == G_FILE_TYPE_DIRECTORY;
          item->kind = src_dir != dst_dir ? CONFLICT_MIXED :
                       src_dir ? CONFLICT_FOLDERS : CONFLICT_FILES;
          job->remaining[item->kind]++;
          if (item->kind == CONFLICT_FOLDERS)
            item->merge_targets = g_hash_table_new_full (
              g_file_hash, (GEqualFunc) g_file_equal, g_object_unref, g_object_unref);
        }
      item->bytes = scan_transfer_tree (source, source_info,
                                        item->merge_targets ? destination : NULL,
                                        item->merge_targets, cancellable);
      total_bytes += item->bytes;
      item->incoming = g_steal_pointer (&source_info);
      item->existing = g_steal_pointer (&dest_info);
      item->destination = g_steal_pointer (&destination);
      g_hash_table_insert (job->plan, g_object_ref (source), item);
    }

  g_mutex_lock (&job->progress_lock);
  job->progress.total = total_bytes;
  g_mutex_unlock (&job->progress_lock);
  g_task_return_boolean (task, TRUE);
}

static void
on_preflight_done (GObject *source_object, GAsyncResult *result,
                   gpointer user_data)
{
  (void) source_object;
  BatchJob *job = user_data;
  g_autoptr(GError) error = NULL;
  if (!g_task_propagate_boolean (G_TASK (result), &error))
    {
      report_transfer_error (job, error);
      return;
    }

  job->checking = NULL;
  if (!job->retry_destination && !commander_config_get_confirm_overwrite ())
    {
      job->apply[CONFLICT_FILES] = CONFLICT_REPLACE;
      job->apply[CONFLICT_FOLDERS] = CONFLICT_REPLACE;
    }
  job->pending = job->files;
  resolve_conflicts (job);
}

static void
run_batch_job (BatchJob *job)
{
  gtk_label_set_text (GTK_LABEL (job->xfer_detail), "Preparing…");
  gtk_widget_set_visible (job->xfer_bar, TRUE);
  job->xfer_tick = g_timeout_add (200, xfer_ui_tick, job);
  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    g_print ("TEST-QUEUE: started %s\n", job->is_move ? "move" : "copy");

  g_autoptr(GTask) task = g_task_new (NULL, job->cancellable,
                                     on_preflight_done, job);
  g_task_set_task_data (task, job, NULL);
  g_task_run_in_thread (task, preflight_worker);
}

/* Shared job setup for panel transfers, clipboard paste and drag and drop.
   Takes ownership of @files. */
static void
start_batch_job (FilePanel *source, FilePanel *target, GFile *target_dir,
                 GList *files, gboolean is_move, GPtrArray *sync, GFile *import_stage,
                 GFile *retry_destination)
{
  g_autoptr (GPtrArray) entries = sync;
  if (history_busy ())
    {
      cleanup_import (import_stage);
      g_list_free_full (files, g_object_unref);
      dialogs_toast (GTK_WIDGET (panel_window (target)), "Wait for undo to finish.");
      return;
    }
  if (!target_dir || !files)
    {
      cleanup_import (import_stage);
      g_list_free_full (files, g_object_unref);
      file_panel_show_message (source != NULL ? source : target,
                               "Destination has no directory");
      return;
    }

  BatchJob *job = g_new0 (BatchJob, 1);
  n_active_jobs++;
  job->retry_destination = retry_destination ? g_object_ref (retry_destination) : NULL;
  job->duplicate = source == target && !is_move && !sync;
  job->mixed_sources = !sync && !import_stage && !job->duplicate &&
                       (!source || file_panel_is_results (source));
  job->source = source != NULL && !job->duplicate ? g_object_ref (source) : NULL;
  job->sync = g_steal_pointer (&entries);
  job->import_stage = import_stage ? g_object_ref (import_stage) : NULL;
  job->source_dir = job->sync ? g_object_ref (file_panel_get_location (source))
                              : g_file_get_parent (files->data);
  job->target = g_object_ref (target);
  job->target_dir = g_object_ref (target_dir);
  job->files = files;
  job->is_move = is_move;
  job->total = g_list_length (files);
  job->flags = G_FILE_COPY_ALL_METADATA | G_FILE_COPY_NOFOLLOW_SYMLINKS;
  job->cancellable = g_cancellable_new ();
  g_mutex_init (&job->progress_lock);
  g_cond_init (&job->resume);
  job->details = g_string_new (NULL);
  GSettings *settings = commander_config_settings_for ("verify-copies");
  job->verify = settings && g_settings_get_boolean (settings, "verify-copies");
  job->progress.n_files = job->total;
  make_transfer_row (job);
  g_queue_push_tail (&transfers, job);
  update_queue ();
  if (g_queue_peek_head (&transfers) == job)
    {
      run_batch_job (job);
      return;
    }

  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    {
      g_print ("TEST-QUEUE: queued %s visible=%d\n", is_move ? "move" : "copy",
               queue_view != NULL && gtk_widget_get_visible (queue_view) &&
               gtk_widget_get_parent (job->xfer_row) == transfer_center_rows ());
      if (g_getenv ("COMMANDER_TEST_CANCEL_QUEUED") != NULL)
        g_signal_emit_by_name (job->xfer_cancel, "clicked");
    }
}

static void
operations_transfer_selected (FilePanel *source, FilePanel *target,
                              gboolean is_move)
{
  if (file_panel_is_results (target))
    {
      file_panel_show_message (source, "Choose a destination folder in the other panel");
      return;
    }
  if (source == target)
    {
      file_panel_show_message (source,
                               "Source and destination are the same panel");
      return;
    }

  GList *files = file_panel_get_selected_files (source);
  if (files == NULL)
    {
      file_panel_show_message (source, "Nothing selected");
      return;
    }

  start_batch_job (source, target, file_panel_get_location (target),
                   files, is_move, NULL, NULL, NULL);
}

void
operations_duplicate_selected (FilePanel *panel)
{
  GList *files = file_panel_get_selected_files (panel);
  if (files)
    start_batch_job (panel, panel, file_panel_get_location (panel), files, FALSE, NULL, NULL, NULL);
  else
    file_panel_show_message (panel, "Nothing selected");
}

void
operations_copy_files (FilePanel *target, GList *files, gboolean move)
{
  g_return_if_fail (FILE_IS_PANEL (target));
  operations_copy_files_to (target, file_panel_get_location (target), files, move);
}

void
operations_copy_files_to (FilePanel *target, GFile *directory,
                         GList *files, gboolean move)
{
  g_return_if_fail (FILE_IS_PANEL (target));

  if (files == NULL)
    {
      file_panel_show_message (target, "Nothing to transfer");
      return;
    }

  /* No source panel: the list came from the clipboard or an external
     drag source. The job takes it over (and frees it) and reports to
     @target; everything else matches the F5/F6 machinery. */
  start_batch_job (NULL, target, directory, files, move, NULL, NULL, NULL);
}

void
operations_sync (FilePanel *a, FilePanel *b, GPtrArray *entries)
{
  GList *files = NULL;
  for (guint i = 0; i < entries->len; i++)
    {
      SyncEntry *entry = g_ptr_array_index (entries, i);
      files = g_list_prepend (files, g_object_ref (entry->files[entry->from]));
    }
  start_batch_job (a, b, file_panel_get_location (b), g_list_reverse (files),
                   FALSE, entries, NULL, NULL);
}

static void
cleanup_import_worker (GTask *task, gpointer source, gpointer data,
                       GCancellable *cancel)
{
  (void) data;
  (void) cancel;
  g_autoptr(GError) error = NULL;
  if (!remove_tree_sync (G_FILE (source), TRUE, &error))
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE);
}

static void
import_cleaned (GObject *stage, GAsyncResult *result, gpointer data)
{
  (void) data;
  n_active_jobs--;
  g_autoptr(GError) error = NULL;
  if (!g_task_propagate_boolean (G_TASK (result), &error))
    {
      g_autofree char *path = g_file_get_parse_name (G_FILE (stage));
      g_warning ("Could not remove temporary files at %s: %s", path, error->message);
    }
}

static void
cleanup_import (GFile *stage)
{
  if (!stage)
    return;
  n_active_jobs++;
  g_autoptr(GTask) task = g_task_new (stage, NULL, import_cleaned, NULL);
  g_task_run_in_thread (task, cleanup_import_worker);
}

void
operations_import_files (FilePanel *target, GFile *directory, GList *files, GFile *stage)
{
  g_return_if_fail (FILE_IS_PANEL (target));
  g_return_if_fail (G_IS_FILE (stage));
  start_batch_job (NULL, target, directory, files, FALSE, NULL, stage, NULL);
}

void
operations_copy_selected (FilePanel *source, FilePanel *target)
{
  operations_transfer_selected (source, target, FALSE);
}

void
operations_move_selected (FilePanel *source, FilePanel *target)
{
  operations_transfer_selected (source, target, TRUE);
}

/* ------------------------------------------------------------------ */
/* Delete                                                              */
/* ------------------------------------------------------------------ */

/* A prompt captures its targets before showing, so a later panel refresh
 * cannot redirect the operation. File I/O and undo bookkeeping share a worker. */
typedef enum { TRASH_ITEMS, RENAME_ITEM, NEW_FOLDER } FileAction;
typedef struct
{
  FileAction action;
  FilePanel *panel;
  GFile *directory;
  GList *files;
  GFile *target;
  HistoryEntry *history;
} FileJob;

static void
file_job_free (gpointer ptr)
{
  FileJob *job = ptr;
  g_clear_object (&job->panel);
  g_clear_object (&job->directory);
  g_clear_object (&job->target);
  g_list_free_full (job->files, g_object_unref);
  g_free (job);
}

/* Record just the directories we created, from the leaf up. Undo can
 * then remove each empty directory without touching existing parents. */
static void
create_folders (FileJob *job, GCancellable *cancellable, GError **error)
{
  g_autolist(GFile) paths = NULL;
  for (GFile *file = g_object_ref (job->target); file; file = g_file_get_parent (file))
    {
      if (g_file_equal (file, job->directory))
        {
          g_object_unref (file);
          break;
        }
      paths = g_list_prepend (paths, file);
    }

  g_autoptr(GList) created = NULL;
  for (GList *l = paths; l; l = l->next)
    {
      GFile *file = l->data;
      if (g_file_make_directory (file, cancellable, error))
        created = g_list_prepend (created, file);
      else if (l->next && g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_EXISTS) &&
               g_file_query_file_type (file, LINK_INFO, cancellable) == G_FILE_TYPE_DIRECTORY)
        g_clear_error (error);
      else
        break;
    }
  for (GList *l = created; l; l = l->next)
    history_record_folder (&job->history, l->data);
}

static void
file_job_worker (GTask *task, gpointer source, gpointer task_data,
                 GCancellable *cancellable)
{
  (void) source;
  FileJob *job = task_data;
  g_autoptr(GError) error = NULL;
  switch (job->action)
    {
    case NEW_FOLDER:
      create_folders (job, cancellable, &error);
      break;
    case RENAME_ITEM:
      if (g_file_move (job->files->data, job->target, G_FILE_COPY_NOFOLLOW_SYMLINKS,
                       cancellable, NULL, NULL, &error))
        history_record_rename (&job->history, job->files->data, job->target);
      else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_EXISTS) ||
               g_error_matches (error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE))
        g_prefix_error (&error, "A file or folder with that name already exists. ");
      break;
    case TRASH_ITEMS:
      for (GList *l = job->files; l; l = l->next)
        {
          GFile *file = l->data;
          g_autoptr(GFileInfo) info = g_file_is_native (file)
            ? g_file_query_info (file, G_FILE_ATTRIBUTE_ID_FILE,
                                 LINK_INFO, cancellable, NULL) : NULL;
          g_autoptr(GError) item_error = NULL;
          if (g_file_trash (file, cancellable, &item_error))
            history_record_trash (&job->history, file, info
              ? g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILE) : NULL);
          else if (!error)
            {
              g_autofree char *path = g_file_get_parse_name (file);
              error = g_steal_pointer (&item_error);
              g_prefix_error (&error, "Cannot move “%s” to Trash. ", path);
            }
        }
      break;
    }
  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE);
}

static void
file_job_done (GObject *object, GAsyncResult *result, gpointer user_data)
{
  (void) user_data;
  static const char *titles[] = { "Trash", "Rename", "New folder" };
  static const char *errors[] = { "Delete failed", "Rename failed", "Cannot create directory" };
  FilePanel *panel = FILE_PANEL (object);
  GtkWindow *window = panel_window (panel);
  FileJob *job = g_task_get_task_data (G_TASK (result));
  g_autoptr(GError) error = NULL;
  gboolean ok = g_task_propagate_boolean (G_TASK (result), &error);
  n_active_jobs--;
  history_finish (window, job->history, titles[job->action], job->directory,
                  ok ? NULL : "Failed");
  if (!ok)
    dialogs_show_message (window, errors[job->action], error->message);
  GFile *location = file_panel_get_location (panel);
  if (location && (file_panel_is_results (panel) || g_file_equal (job->directory, location)))
    directory_model_reload (file_panel_get_model (panel));
}

static FileJob *
new_file_job (FilePanel *panel, FileAction action, GList *files)
{
  FileJob *job = g_new0 (FileJob, 1);
  job->action = action;
  job->panel = g_object_ref (panel);
  job->files = files;
  job->directory = action == RENAME_ITEM ? g_file_get_parent (files->data)
                                         : g_object_ref (file_panel_get_location (panel));
  return job;
}

static void
start_file_job (FileJob *job)
{
  if (history_busy () || !panel_window (job->panel))
    {
      file_job_free (job);
      return;
    }
  n_active_jobs++;
  g_autoptr(GTask) task = g_task_new (job->panel, NULL, file_job_done, NULL);
  g_task_set_task_data (task, job, file_job_free);
  g_task_run_in_thread (task, file_job_worker);
}

static void
on_delete_confirmed (gboolean confirmed, gpointer user_data)
{
  FileJob *job = user_data;
  if (confirmed)
    start_file_job (job);
  else
    {
      file_panel_show_message (job->panel, "Delete cancelled");
      file_job_free (job);
    }
}

void
operations_delete_selected (FilePanel *panel)
{
  if (history_busy ())
    {
      dialogs_toast (GTK_WIDGET (panel_window (panel)), "Wait for undo to finish.");
      return;
    }
  GList *files = file_panel_get_selected_files (panel);
  if (!files)
    {
      file_panel_show_message (panel, "Nothing selected");
      return;
    }
  /* A search can select both a folder and its descendants. Sending
   * them to Trash separately either fails on the missing children or
   * splits the tree into pieces that Undo cannot restore together. */
  if (file_panel_is_results (panel) && files->next)
    {
      g_autoptr(GHashTable) selected = g_hash_table_new_full (
        g_file_hash, (GEqualFunc) g_file_equal, g_object_unref, NULL);
      for (GList *l = files; l; l = l->next)
        g_hash_table_add (selected, g_object_ref (l->data));
      for (GList *l = files, *next; l; l = next)
        {
          next = l->next;
          if (has_selected_ancestor (l->data, selected))
            {
              g_object_unref (l->data);
              files = g_list_delete_link (files, l);
            }
        }
    }
  FileJob *job = new_file_job (panel, TRASH_ITEMS, files);
  if (!commander_config_get_confirm_delete ())
    {
      on_delete_confirmed (TRUE, job);
      return;
    }
  guint n = g_list_length (files);
  g_autofree char *body = g_strdup_printf (
    "Move %u selected item%s to the Trash?", n, n == 1 ? "" : "s");
  dialogs_confirm (panel_window (panel), "Move to Trash?", body, TRUE,
                   "Move to Trash", on_delete_confirmed, job);
}

static void
on_name_entered (const char *text, gpointer user_data)
{
  FileJob *job = user_data;
  if (!text || !*text)
    {
      file_job_free (job);
      return;
    }

  g_auto(GStrv) components = g_strsplit (text, "/", -1);
  if (g_path_is_absolute (text) || g_strv_contains ((const char *const *) components, "..") ||
      g_strv_contains ((const char *const *) components, ".") ||
      (job->action == RENAME_ITEM && components[1]))
    {
      dialogs_show_message (panel_window (job->panel),
                            "Invalid name", job->action == NEW_FOLDER
                            ? "Use a relative folder name such as Projects/Notes, without . or .. components."
                            : "Enter a new name in this folder.");
      file_job_free (job);
      return;
    }
  job->target = g_file_get_child (job->directory, text);
  if (!job->target || !g_file_has_prefix (job->target, job->directory))
    {
      dialogs_show_message (panel_window (job->panel), "Invalid name",
                            "Enter a new name in this folder.");
      file_job_free (job);
      return;
    }
  if (job->action == RENAME_ITEM && g_file_equal (job->files->data, job->target))
    file_job_free (job);
  else
    start_file_job (job);
}

void
operations_rename_selected (FilePanel *panel)
{
  if (history_busy ())
    {
      dialogs_toast (GTK_WIDGET (panel_window (panel)), "Wait for undo to finish.");
      return;
    }
  GList *files = file_panel_get_selected_files (panel);
  if (!files || files->next)
    {
      file_panel_show_message (panel, files ? "Select exactly one item to rename"
                                            : "Nothing selected");
      g_list_free_full (files, g_object_unref);
      return;
    }
  g_autofree char *name = g_file_get_basename (files->data);
  dialogs_prompt_text (panel_window (panel), "Rename item", name, on_name_entered,
                       new_file_job (panel, RENAME_ITEM, files));
}

void
operations_mkdir (FilePanel *panel)
{
  if (history_busy ())
    {
      dialogs_toast (GTK_WIDGET (panel_window (panel)), "Wait for undo to finish.");
      return;
    }
  if (file_panel_get_location (panel))
    dialogs_prompt_text (panel_window (panel), "New directory", "", on_name_entered,
                         new_file_job (panel, NEW_FOLDER, NULL));
}

/* ------------------------------------------------------------------ */
/* Run file                                                            */
/* ------------------------------------------------------------------ */

static void
on_run_done (GObject *source_object, GAsyncResult *result,
             gpointer user_data)
{
  FilePanel *panel = (FilePanel *) user_data;
  GSubprocess *subprocess = G_SUBPROCESS (source_object);
  g_autoptr(GError) error = NULL;

  if (!g_subprocess_wait_check_finish (subprocess, result, &error))
    {
      g_autofree char *message =
        g_strdup_printf ("“%s” exited: %s",
                         g_subprocess_get_identifier (subprocess),
                         error->message);
      file_panel_show_message (panel, message);
    }
  else
    file_panel_show_message (panel, "Command finished");
}

void
operations_run_file (FilePanel *panel, GFile *file)
{
  g_return_if_fail (G_IS_FILE (file));

  g_autofree char *path = g_file_get_path (file);
  if (path == NULL)
    {
      file_panel_show_message (panel, "Cannot run a remote file");
      return;
    }

  GFile *location = directory_model_get_location (
    file_panel_get_model (panel));
  g_autofree char *cwd = location != NULL ? g_file_get_path (location) : NULL;

  GSubprocessLauncher *launcher = g_subprocess_launcher_new (
    G_SUBPROCESS_FLAGS_STDIN_INHERIT |
    G_SUBPROCESS_FLAGS_STDOUT_PIPE |
    G_SUBPROCESS_FLAGS_STDERR_MERGE);

  if (cwd != NULL)
    g_subprocess_launcher_set_cwd (launcher, cwd);

  g_autoptr(GError) error = NULL;
  const gchar *argv[] = { path, NULL };
  GSubprocess *subprocess =
    g_subprocess_launcher_spawnv (launcher, argv, &error);

  /* spawnv() does not consume the launcher. */
  g_object_unref (launcher);

  if (subprocess == NULL)
    {
      dialogs_show_message (panel_window (panel), "Cannot run file",
                            error->message);
      return;
    }

  file_panel_show_message (panel, "Running...");
  g_subprocess_wait_check_async (subprocess, NULL, on_run_done, panel);
  g_object_unref (subprocess);
}
