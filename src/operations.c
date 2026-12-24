#include "operations.h"
#include "panel.h"
#include "config.h"
#include "dialogs.h"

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

/* Progress shared between the worker thread and the UI (display only:
   the worker writes, the dialog timer reads — small races are fine). */
typedef struct
{
  gint64 total;          /* all bytes to transfer */
  gint64 done;           /* bytes finished (absolute) */
  gint64 file_base;      /* done before the current file */
  gint64 file_total;     /* current file size */
  char file_name[128];   /* copied in; safe for the UI to read */
  guint file_index;      /* 1-based */
  guint n_files;
  gint last_pct;         /* last printed TEST-TRANSFER percentage */
} XferProgress;

typedef struct
{
  FilePanel *source;
  FilePanel *target;
  GFile *target_dir;   /* owned */
  GList *files;        /* owned GFiles */
  GList *iter;         /* current position in files */
  GFileCopyFlags flags;
  gboolean is_move;
  guint total;
  guint done;
  GCancellable *cancellable;
  gboolean dst_existed;      /* destination of the current item existed
                                before this item's transfer started */
  gboolean overwrite_all;    /* "Apply to all" answered: this job never
                                re-prompts about overwrites (U5b) */
  gboolean test_cancel_fired;  /* COMMANDER_TEST_CANCEL_AT already fired */
  /* Sliding-window speed samples (U5a): (monotonic µs, absolute bytes
     done) pairs pushed by the 200 ms UI tick, oldest first. The tick
     is main-thread only, so no locking is needed. */
  gint64 speed_ts[16];
  gint64 speed_bytes[16];
  guint speed_n;
  XferProgress *xfer;
  GtkWidget *xfer_dialog;
  GtkWidget *xfer_bar;
  GtkWidget *xfer_title;
  GtkWidget *xfer_detail;
  guint xfer_tick;
} BatchJob;

/* Number of transfers still running; the test hooks use this to avoid
   quitting mid-transfer. */
static guint n_active_jobs;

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
  return n_active_jobs;
}

static void batch_job_free (BatchJob *job)
{
  n_active_jobs--;
  g_clear_object (&job->target_dir);
  g_clear_object (&job->cancellable);
  if (job->xfer_tick != 0)
    {
      g_source_remove (job->xfer_tick);
      job->xfer_tick = 0;
    }
  if (job->xfer_dialog != NULL)
    {
      adw_dialog_close (ADW_DIALOG (job->xfer_dialog));
      job->xfer_dialog = NULL;
    }
  g_free (job->xfer);
  g_list_free_full (job->files, g_object_unref);
  g_free (job);
}

static void issue_transfer (BatchJob *job);
static void cleanup_partial_destination (BatchJob *job);

/* ------------------------------------------------------------------ */
/* Transfer progress dialog (Midnight Commander style)                 */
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

/* Cancels the in-flight transfer and tears the dialog down; the job is
   freed when the transfer notices the cancellation (freeing it here
   would race with the worker thread). Shared by the Cancel button and
   the COMMANDER_TEST_CANCEL_AT hook, so automation takes exactly the
   same path as the user. */
static void
cancel_transfer (BatchJob *job)
{
  if (job->xfer_tick != 0)
    {
      g_source_remove (job->xfer_tick);
      job->xfer_tick = 0;
    }
  if (job->xfer_dialog != NULL)
    {
      adw_dialog_close (ADW_DIALOG (job->xfer_dialog));
      job->xfer_dialog = NULL;
    }
  if (job->cancellable != NULL)
    g_cancellable_cancel (job->cancellable);
}

static void
on_xfer_cancel_clicked (GtkButton *button, gpointer user_data)
{
  (void) button;
  cancel_transfer ((BatchJob *) user_data);
}

/* Builds and shows the progress dialog (once per job). */
static void
ensure_xfer_dialog (BatchJob *job)
{
  if (job->xfer_dialog != NULL)
    return;

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  gtk_widget_set_margin_top (box, 18);
  gtk_widget_set_margin_bottom (box, 18);
  gtk_widget_set_size_request (box, 460, -1);

  job->xfer_title = gtk_label_new ("Transferring...");
  gtk_label_set_xalign (GTK_LABEL (job->xfer_title), 0.0);
  gtk_label_set_wrap (GTK_LABEL (job->xfer_title), TRUE);
  gtk_widget_add_css_class (job->xfer_title, "title-2");

  job->xfer_detail = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (job->xfer_detail), 0.0);
  gtk_widget_add_css_class (job->xfer_detail, "dim-label");

  job->xfer_bar = gtk_progress_bar_new ();
  gtk_progress_bar_set_show_text (GTK_PROGRESS_BAR (job->xfer_bar), TRUE);

  GtkWidget *cancel = gtk_button_new_with_label ("Cancel");
  gtk_widget_set_halign (cancel, GTK_ALIGN_END);
  g_signal_connect (cancel, "clicked",
                    G_CALLBACK (on_xfer_cancel_clicked), job);

  gtk_box_append (GTK_BOX (box), job->xfer_title);
  gtk_box_append (GTK_BOX (box), job->xfer_detail);
  gtk_box_append (GTK_BOX (box), job->xfer_bar);
  gtk_box_append (GTK_BOX (box), cancel);

  job->xfer_dialog = GTK_WIDGET (adw_dialog_new ());
  adw_dialog_set_title (ADW_DIALOG (job->xfer_dialog),
                        job->is_move ? "Moving..." : "Copying...");
  adw_dialog_set_child (ADW_DIALOG (job->xfer_dialog), box);
  adw_dialog_present (ADW_DIALOG (job->xfer_dialog),
                      GTK_WIDGET (job_dialog_window (job)));

  job->xfer_tick = g_timeout_add (200, xfer_ui_tick, job);
}

/* Refreshes the dialog from the shared counters (main thread). */
static gboolean
xfer_ui_tick (gpointer user_data)
{
  BatchJob *job = (BatchJob *) user_data;

  if (job->xfer_dialog == NULL || job->xfer == NULL)
    return G_SOURCE_REMOVE;

  XferProgress *x = job->xfer;
  double fraction = x->total > 0
                      ? (double) x->done / (double) x->total : 0.0;
  if (fraction > 1.0)
    fraction = 1.0;

  gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (job->xfer_bar),
                                 fraction);

  /* Sliding-average speed over the last ~3 s of samples (U5a). x->done
     is written by the worker thread; reading it here races slightly,
     exactly like the fraction above, which is fine for a display
     estimate. */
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
  g_autofree char *mid =
    g_strdup_printf ("%s of %s  (%.1f%%)", done_s, total_s,
                     fraction * 100.0);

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

  gtk_label_set_text (GTK_LABEL (job->xfer_title),
                      job->is_move ? "Moving..." : "Copying...");
  gtk_label_set_text (GTK_LABEL (job->xfer_detail), detail);

  /* Test automation: report progress milestones. The speed/ETA suffix
     rides along so the suite can grep for it on the same line. */
  if (g_getenv ("COMMANDER_TEST_LOG") != NULL)
    {
      int pct = (int) (fraction * 100.0);
      if (pct / 10 != x->last_pct / 10)
        {
          x->last_pct = pct;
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
          return G_SOURCE_REMOVE;
        }
    }

  return G_SOURCE_CONTINUE;
}

/* Byte-progress callback, invoked on the worker thread. */
static void
xfer_progress_cb (gint64 current_size, gint64 total_size, gpointer p)
{
  XferProgress *x = (XferProgress *) p;
  (void) total_size;
  x->file_total = total_size;
  x->done = x->file_base + current_size;
}

/* ------------------------------------------------------------------ */
/* Recursive directory copy                                            */
/* ------------------------------------------------------------------ */

/* This system's GIO refuses to copy directories itself ("Can't
 * recursively copy directory"), so directory trees are walked by hand
 * and each file is copied individually. Runs on a worker thread. */
static gboolean
copy_tree_sync (GFile *src, GFile *dst, GFileCopyFlags flags,
                GCancellable *cancellable, XferProgress *x,
                GError **error)
{
  g_autoptr(GFileInfo) info =
    g_file_query_info (src, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                       G_FILE_QUERY_INFO_NONE, cancellable, error);
  if (info == NULL)
    return FALSE;

  if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
    {
      if (x != NULL)
        {
          x->file_base = x->done;
          g_strlcpy (x->file_name, g_file_get_basename (src),
                     sizeof x->file_name);
        }
      return g_file_copy (src, dst, flags, cancellable,
                          x != NULL ? xfer_progress_cb : NULL, x, error);
    }

  if (g_file_query_exists (dst, cancellable))
    {
      g_autoptr(GFileInfo) dst_info =
        g_file_query_info (dst, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                           G_FILE_QUERY_INFO_NONE, cancellable, error);
      if (dst_info == NULL)
        return FALSE;
      if (g_file_info_get_file_type (dst_info) != G_FILE_TYPE_DIRECTORY)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Destination “%s” exists and is not a directory",
                       g_file_peek_path (dst));
          return FALSE;
        }
    }
  else if (!g_file_make_directory (dst, cancellable, error))
    {
      /* Lost a race with a parallel creation: fine if it is a dir. */
      if (!g_file_query_exists (dst, NULL))
        return FALSE;
    }

  g_autoptr(GFileEnumerator) en =
    g_file_enumerate_children (src, G_FILE_ATTRIBUTE_STANDARD_NAME,
                               G_FILE_QUERY_INFO_NONE, cancellable, error);
  if (en == NULL)
    return FALSE;

  GFileInfo *child_info;
  while ((child_info =
            g_file_enumerator_next_file (en, cancellable, error)) != NULL)
    {
      g_autoptr(GFile) child_src =
        g_file_get_child (src, g_file_info_get_name (child_info));
      g_autoptr(GFile) child_dst =
        g_file_get_child (dst, g_file_info_get_name (child_info));
      g_object_unref (child_info);

      if (!copy_tree_sync (child_src, child_dst, flags, cancellable, x,
                           error))
        return FALSE;
    }

  return TRUE;
}

typedef struct
{
  GFile *src;
  GFile *dst;
  GFileCopyFlags flags;
  XferProgress *x;
} TreeCopyData;

static void
copy_tree_worker (GTask *task, gpointer source_object,
                  gpointer task_data, GCancellable *cancellable)
{
  (void) source_object;
  TreeCopyData *data = (TreeCopyData *) task_data;
  g_autoptr(GError) error = NULL;

  if (copy_tree_sync (data->src, data->dst, data->flags, cancellable,
                      data->x, &error))
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
tree_copy_data_free (gpointer p)
{
  TreeCopyData *data = (TreeCopyData *) p;
  g_clear_object (&data->src);
  g_clear_object (&data->dst);
  g_free (data);
}

/* Async recursive copy; @callback gets a GTask (boolean result). */
static void
copy_tree_async (GFile *src, GFile *dst, GFileCopyFlags flags,
                 GCancellable *cancellable, XferProgress *x,
                 GAsyncReadyCallback callback, gpointer user_data)
{
  GTask *task = g_task_new (src, cancellable, callback, user_data);

  TreeCopyData *data = g_new0 (TreeCopyData, 1);
  data->src = g_object_ref (src);
  data->dst = g_object_ref (dst);
  data->flags = flags;
  data->x = x;
  g_task_set_task_data (task, data, tree_copy_data_free);

  g_task_run_in_thread (task, copy_tree_worker);
  g_object_unref (task);
}

static gboolean
is_directory (GFile *file)
{
  g_autoptr(GFileInfo) info =
    g_file_query_info (file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                       G_FILE_QUERY_INFO_NONE, NULL, NULL);
  return info != NULL &&
         g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY;
}

/* True when the user hit Cancel in the progress dialog. */
static gboolean
transfer_was_cancelled (GError *error)
{
  return error != NULL && error->domain == G_IO_ERROR &&
         error->code == G_IO_ERROR_CANCELLED;
}

/* One item finished (or was resolved by a fallback): advance the job. */
static void
advance_job (BatchJob *job)
{
  job->done++;
  job->iter = job->iter->next;

  if (job->iter != NULL)
    issue_transfer (job);
  else
    {
      /* Finished: refresh the panels and report. Source-less jobs
         (paste/drop) only have the target. */
      FilePanel *report = job_report_panel (job);
      g_autofree char *message =
        g_strdup_printf ("Done: %u item%s", job->done,
                         job->done == 1 ? "" : "s");
      file_panel_show_message (report, message);
      dialogs_toast (GTK_WIDGET (job_dialog_window (job)), message);
      if (job->target != report)
        {
          file_panel_show_message (job->target, message);
          directory_model_reload (file_panel_get_model (job->target));
        }

      directory_model_reload (file_panel_get_model (report));

      /* Test automation: fast (e.g. sparse) transfers finish before
         the 200 ms UI tick ever runs, so report the final milestone
         explicitly. */
      if (g_getenv ("COMMANDER_TEST_LOG") != NULL && job->xfer != NULL)
        {
          g_autofree char *total_s = human_bytes (job->xfer->total);
          g_print ("TEST-TRANSFER: 100%% (%s/%s)\n", total_s, total_s);
          fflush (stdout);
        }

      batch_job_free (job);
    }
}

static void on_move_via_copy_done (GObject *source_object,
                                   GAsyncResult *result,
                                   gpointer user_data);

static void
on_transfer_done (GObject *source_object, GAsyncResult *result,
                  gpointer user_data)
{
  BatchJob *job = (BatchJob *) user_data;
  g_autoptr(GError) error = NULL;
  gboolean ok;

  if (job->is_move)
    ok = g_file_move_finish (G_FILE (source_object), result, &error);
  else
    ok = g_file_copy_finish (G_FILE (source_object), result, &error);

  if (!ok)
    {
      /* A cross-filesystem directory move falls back to a recursive
         copy plus delete (this platform's GIO cannot copy directories
         on its own). */
      GFile *src = (GFile *) job->iter->data;
      if (job->is_move && is_directory (src) &&
          !transfer_was_cancelled (error))
        {
          g_autoptr(GFile) dst = g_file_get_child (
            job->target_dir, g_file_get_basename (src));
          ensure_xfer_dialog (job);
          copy_tree_async (src, dst, job->flags | G_FILE_COPY_OVERWRITE,
                           job->cancellable, job->xfer,
                           on_move_via_copy_done, job);
          return;
        }

      if (transfer_was_cancelled (error))
        {
          file_panel_show_message (job_report_panel (job),
                                   "Transfer cancelled");
          /* Cancellations stay on the persistent panel message too —
             the toast is only decoration (M3). */
          dialogs_toast (GTK_WIDGET (job_dialog_window (job)),
                         "Transfer cancelled");
          cleanup_partial_destination (job);
          batch_job_free (job);
          return;
        }

      dialogs_show_message (job_dialog_window (job),
                            job->is_move ? "Move failed" : "Copy failed",
                            error->message);
      cleanup_partial_destination (job);
      batch_job_free (job);
      return;
    }

  advance_job (job);
}

/* The trash only works within one volume, so a cross-filesystem move
 * source often cannot be trashed. Fall back to a hard recursive
 * delete: the data already exists at the destination, so removing the
 * source completes the move (Total Commander semantics). */
static gboolean
remove_tree_sync (GFile *file, GCancellable *cancellable, GError **error)
{
  if (!is_directory (file))
    return g_file_delete (file, cancellable, error);

  g_autoptr(GFileEnumerator) en =
    g_file_enumerate_children (file, "standard::name",
                               G_FILE_QUERY_INFO_NONE, cancellable, error);
  if (en == NULL)
    return FALSE;

  GFileInfo *info;
  while ((info =
            g_file_enumerator_next_file (en, cancellable, error)) != NULL)
    {
      g_autoptr(GFile) child =
        g_file_get_child (file, g_file_info_get_name (info));
      g_object_unref (info);
      if (!remove_tree_sync (child, cancellable, error))
        return FALSE;
    }

  return g_file_delete (file, cancellable, error);
}

static void
remove_tree_worker (GTask *task, gpointer source_object,
                    gpointer task_data, GCancellable *cancellable)
{
  (void) source_object;
  GFile *src = (GFile *) task_data;
  g_autoptr(GError) error = NULL;

  if (remove_tree_sync (src, cancellable, &error))
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

/* Deletes the partially written destination of the current item after
   a cancellation or a failed transfer — but only when the job itself
   created it (job->dst_existed, checked per item in issue_transfer),
   so a pre-existing file that was merely being overwritten survives. */
static void
cleanup_partial_destination (BatchJob *job)
{
  if (job->dst_existed || job->iter == NULL)
    return;

  GFile *src = (GFile *) job->iter->data;
  g_autofree char *name = g_file_get_basename (src);
  g_autoptr(GFile) dst = g_file_get_child (job->target_dir, name);

  if (!g_file_query_exists (dst, NULL))
    return;

  if (is_directory (dst))
    {
      /* Partially copied directory tree: it can be large, so remove it
         off the main thread. Fire and forget — the job (and everything
         it references) may be gone by the time this finishes. */
      GTask *task = g_task_new (dst, NULL, NULL, NULL);
      g_task_set_task_data (task, g_object_ref (dst), g_object_unref);
      g_task_run_in_thread (task, remove_tree_worker);
      g_object_unref (task);
    }
  else
    {
      /* Unlinking a file is O(1) even for a huge one, so do it inline
         (the test suite inspects the filesystem right after the app
         exits and must not race with a deferred removal). */
      g_autoptr(GError) error = NULL;
      g_file_delete (dst, NULL, &error);
    }
}

static void
on_fallback_delete_done (GObject *source_object, GAsyncResult *result,
                         gpointer user_data)
{
  (void) source_object;
  BatchJob *job = (BatchJob *) user_data;
  g_autoptr(GError) error = NULL;

  if (!g_task_propagate_boolean (G_TASK (result), &error))
    dialogs_show_message (job_dialog_window (job), "Move failed",
                          g_strdup_printf (
                            "The copy succeeded but the source could not "
                            "be removed: %s", error->message));

  advance_job (job);
}

/* Fallback path: the recursive copy succeeded, now remove the source
 * (via the trash, like F8 — g_file_delete() refuses non-empty dirs). */
static void
on_move_delete_done (GObject *source_object, GAsyncResult *result,
                     gpointer user_data)
{
  BatchJob *job = (BatchJob *) user_data;
  GFile *src = G_FILE (source_object);
  g_autoptr(GError) error = NULL;

  if (!g_file_trash_finish (src, result, &error))
    {
      /* Trash may be impossible (different volume than the trash
         location); hard-delete the tree instead. */
      if (is_directory (src))
        {
          GTask *task =
            g_task_new (src, NULL, on_fallback_delete_done, job);
          g_object_ref (src);
          g_task_set_task_data (task, g_object_ref (src), g_object_unref);
          g_task_run_in_thread (task, remove_tree_worker);
          g_object_unref (task);
          return;
        }
      dialogs_show_message (job_dialog_window (job), "Move failed",
                            g_strdup_printf (
                              "The copy succeeded but the source could "
                              "not be removed: %s", error->message));
    }

  advance_job (job);
}

static void
on_move_via_copy_done (GObject *source_object, GAsyncResult *result,
                       gpointer user_data)
{
  (void) source_object;
  BatchJob *job = (BatchJob *) user_data;
  g_autoptr(GError) error = NULL;

  GTask *task = G_TASK (result);
  if (!g_task_propagate_boolean (task, &error))
    {
      if (transfer_was_cancelled (error))
        {
          file_panel_show_message (job_report_panel (job),
                                   "Transfer cancelled");
          /* Cancellations stay on the persistent panel message too —
             the toast is only decoration (M3). */
          dialogs_toast (GTK_WIDGET (job_dialog_window (job)),
                         "Transfer cancelled");
          cleanup_partial_destination (job);
          batch_job_free (job);
          return;
        }
      dialogs_show_message (job_dialog_window (job), "Move failed",
                            error->message);
      cleanup_partial_destination (job);
      batch_job_free (job);
      return;
    }

  GFile *src = (GFile *) job->iter->data;
  g_file_trash_async (src, G_PRIORITY_DEFAULT, NULL,
                      on_move_delete_done, job);
}

/* Completion of the (recursive) copy path. */
static void
on_tree_copy_done (GObject *source_object, GAsyncResult *result,
                   gpointer user_data)
{
  (void) source_object;
  BatchJob *job = (BatchJob *) user_data;
  g_autoptr(GError) error = NULL;

  if (!g_task_propagate_boolean (G_TASK (result), &error))
    {
      if (transfer_was_cancelled (error))
        {
          file_panel_show_message (job_report_panel (job),
                                   "Transfer cancelled");
          /* Cancellations stay on the persistent panel message too —
             the toast is only decoration (M3). */
          dialogs_toast (GTK_WIDGET (job_dialog_window (job)),
                         "Transfer cancelled");
          cleanup_partial_destination (job);
          batch_job_free (job);
          return;
        }
      dialogs_show_message (job_dialog_window (job), "Copy failed",
                            error->message);
      cleanup_partial_destination (job);
      batch_job_free (job);
      return;
    }

  advance_job (job);
}

/* Issues the async transfer for the file at job->iter. */
static void
issue_transfer (BatchJob *job)
{
  GFile *src = (GFile *) job->iter->data;
  g_autofree char *name = g_file_get_basename (src);
  g_autoptr(GFile) dst = g_file_get_child (job->target_dir, name);

  /* Remember whether the destination already exists: when the transfer
     is cancelled or fails, the partial file is only cleaned up if this
     job created it (see cleanup_partial_destination) — a file that was
     merely being overwritten must survive. */
  job->dst_existed = g_file_query_exists (dst, NULL);

  /* "Apply to all" (U5b): the batch-level decision covers every item
     of this job, so the per-item overwrite path must never re-prompt
     while the flag is set — it just carries the grant into the copy
     flags. (Plain "yes" already set OVERWRITE batch-wide.) */
  if (job->dst_existed && job->overwrite_all)
    job->flags |= G_FILE_COPY_OVERWRITE;

  g_autofree char *message =
    g_strdup_printf ("Transferring %u of %u...", job->done + 1, job->total);
  file_panel_show_message (job->target, message);
  /* Transient status: toast when the window has an overlay, panel
     message otherwise (and in both cases, for the persistent record). */
  dialogs_toast (GTK_WIDGET (job_dialog_window (job)), message);

  if (job->xfer != NULL)
    {
      job->xfer->file_index = job->done + 1;
      job->xfer->file_base = job->xfer->done;
    }

  if (job->is_move)
    {
      /* Same-filesystem moves are renames — instant, no progress. */
      g_file_move_async (src, dst, job->flags, G_PRIORITY_DEFAULT,
                         job->cancellable, NULL, NULL, on_transfer_done,
                         job);
    }
  else
    {
      /* Recursive for directories, plain copy for files — this
         platform's GIO only does the latter by itself. */
      ensure_xfer_dialog (job);
      copy_tree_async (src, dst, job->flags, job->cancellable, job->xfer,
                       (GAsyncReadyCallback) on_tree_copy_done, job);
    }
}

static guint
count_existing_targets (BatchJob *job)
{
  guint n = 0;

  for (GList *l = job->files; l != NULL; l = l->next)
    {
      g_autofree char *name = g_file_get_basename (l->data);
      g_autoptr(GFile) dst = g_file_get_child (job->target_dir, name);
      if (g_file_query_exists (dst, NULL))
        n++;
    }

  return n;
}

static void
start_transfer (BatchJob *job)
{
  job->iter = job->files;
  issue_transfer (job);
}

/* Callback carrying the job through the overwrite confirmation. */
typedef struct
{
  BatchJob *job;
} OverwriteCheckData;

static void
on_overwrite_choice (DialogAnswer answer, gpointer user_data)
{
  OverwriteCheckData *data = (OverwriteCheckData *) user_data;
  BatchJob *job = data->job;

  if (answer == DIALOG_ANSWER_NO)
    {
      file_panel_show_message (job_report_panel (job), "Transfer cancelled");
      dialogs_toast (GTK_WIDGET (job_dialog_window (job)),
                     "Transfer cancelled");
      batch_job_free (job);
      g_free (data);
      return;
    }

  /* The user said yes — actually overwrite. (Without this flag the
     transfer fails with "already exists", most visibly for folders.)
     "Apply to all" additionally records the decision for the whole
     batch, so no later item ever re-prompts (U5b). */
  job->flags |= G_FILE_COPY_OVERWRITE;
  if (answer == DIALOG_ANSWER_YES_ALL)
    job->overwrite_all = TRUE;

  start_transfer (job);
  g_free (data);
}

/* Recursively sums the sizes of a file or directory tree. */
static gint64
sum_tree_bytes (GFile *file)
{
  g_autoptr(GFileInfo) info =
    g_file_query_info (file, "standard::type,standard::size",
                       G_FILE_QUERY_INFO_NONE, NULL, NULL);
  if (info == NULL)
    return 0;

  if (g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
    return g_file_info_get_size (info);

  gint64 sum = 0;
  g_autoptr(GFileEnumerator) en =
    g_file_enumerate_children (file, "standard::name",
                               G_FILE_QUERY_INFO_NONE, NULL, NULL);
  GFileInfo *child;
  while (en != NULL &&
         (child = g_file_enumerator_next_file (en, NULL, NULL)) != NULL)
    {
      g_autoptr(GFile) sub =
        g_file_get_child (file, g_file_info_get_name (child));
      g_object_unref (child);
      sum += sum_tree_bytes (sub);
    }
  return sum;
}

/* Shared job setup for the F5/F6 panel-to-panel transfers and for
   caller-supplied file lists (clipboard paste, external drag & drop —
   operations_copy_files). @source may be NULL, in which case the job
   reports to @target only. Takes ownership of @files. */
static void
start_batch_job (FilePanel *source, FilePanel *target,
                 GList *files, gboolean is_move)
{
  GFile *target_dir = directory_model_get_location (
    file_panel_get_model (target));
  if (target_dir == NULL)
    {
      g_list_free_full (files, g_object_unref);
      file_panel_show_message (source != NULL ? source : target,
                               "Destination has no directory");
      return;
    }

  BatchJob *job = g_new0 (BatchJob, 1);
  n_active_jobs++;
  job->source = source;
  job->target = target;
  job->target_dir = g_object_ref (target_dir);
  job->files = files;
  job->is_move = is_move;
  job->total = g_list_length (files);
  job->flags = G_FILE_COPY_ALL_METADATA;
  job->cancellable = g_cancellable_new ();

  /* Byte totals for the progress dialog. Same-filesystem moves are
     renames and get no dialog; cross-FS fallback copies do. */
  job->xfer = g_new0 (XferProgress, 1);
  job->xfer->n_files = job->total;
  for (GList *l = files; l != NULL; l = l->next)
    job->xfer->total += sum_tree_bytes (l->data);

  guint existing = count_existing_targets (job);

  if (existing > 0 && commander_config_get_confirm_overwrite ())
    {
      g_autofree char *body =
        g_strdup_printf ("%u of the %u selected item%s already exist%s "
                         "in the destination.",
                         existing, job->total,
                         job->total == 1 ? "" : "s",
                         existing == 1 ? "s" : "");

      OverwriteCheckData *data = g_new0 (OverwriteCheckData, 1);
      data->job = job;

      /* "Apply to all" covers the rest of this batch (U5b): one
         answer, no per-item re-prompts. */
      dialogs_confirm_choice (job_dialog_window (job),
                              is_move ? "Replace existing files?"
                                      : "Overwrite existing files?",
                              body, FALSE, "Overwrite", "Apply to all",
                              on_overwrite_choice, data);
      return;
    }

  if (existing > 0)
    job->flags |= G_FILE_COPY_OVERWRITE;

  start_transfer (job);
}

static void
operations_transfer_selected (FilePanel *source, FilePanel *target,
                              gboolean is_move)
{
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

  start_batch_job (source, target, files, is_move);
}

void
operations_copy_files (FilePanel *target, GList *files, gboolean move)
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
  start_batch_job (NULL, target, files, move);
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

typedef struct
{
  FilePanel *panel;
  GList *files;   /* owned GFiles */
  GList *iter;
} DeleteJob;

static void
on_delete_done (GObject *source_object, GAsyncResult *result,
                gpointer user_data)
{
  DeleteJob *job = (DeleteJob *) user_data;
  g_autoptr(GError) error = NULL;

  if (!g_file_trash_finish (G_FILE (source_object), result, &error))
    {
      g_autofree char *name =
        g_file_get_basename (G_FILE (source_object));
      g_autofree char *message =
        g_strdup_printf ("Cannot delete “%s”: %s", name, error->message);
      dialogs_show_message (panel_window (job->panel), "Delete failed",
                            message);
    }

  job->iter = job->iter->next;

  if (job->iter != NULL)
    {
      g_file_trash_async ((GFile *) job->iter->data, G_PRIORITY_DEFAULT,
                          NULL, on_delete_done, job);
      return;
    }

  directory_model_reload (file_panel_get_model (job->panel));
  g_list_free_full (job->files, g_object_unref);
  g_free (job);
}

static void
start_delete (FilePanel *panel, GList *files)
{
  DeleteJob *job = g_new0 (DeleteJob, 1);
  job->panel = panel;
  job->files = files;
  job->iter = files;

  g_file_trash_async ((GFile *) files->data, G_PRIORITY_DEFAULT,
                      NULL, on_delete_done, job);
}

typedef struct
{
  FilePanel *panel;
  GList *files;
} DeleteConfirmData;

static void
on_delete_confirmed (gboolean confirmed, gpointer user_data)
{
  DeleteConfirmData *data = (DeleteConfirmData *) user_data;

  if (confirmed)
    start_delete (data->panel, data->files);
  else
    {
      g_list_free_full (data->files, g_object_unref);
      file_panel_show_message (data->panel, "Delete cancelled");
    }

  g_free (data);
}

void
operations_delete_selected (FilePanel *panel)
{
  GList *files = file_panel_get_selected_files (panel);

  if (files == NULL)
    {
      file_panel_show_message (panel, "Nothing selected");
      return;
    }

  if (!commander_config_get_confirm_delete ())
    {
      start_delete (panel, files);
      return;
    }

  guint n = g_list_length (files);
  g_autofree char *body =
    g_strdup_printf ("The %u selected item%s will be moved to the trash.",
                     n, n == 1 ? "" : "s");

  DeleteConfirmData *data = g_new0 (DeleteConfirmData, 1);
  data->panel = panel;
  data->files = files;

  dialogs_confirm (panel_window (panel), "Delete items?", body, TRUE,
                   "Delete", on_delete_confirmed, data);
}

/* ------------------------------------------------------------------ */
/* Rename                                                              */
/* ------------------------------------------------------------------ */

typedef struct
{
  FilePanel *panel;
  GFile *file;   /* owned */
} RenameData;

static void
on_rename_done (GObject *source_object, GAsyncResult *result,
                gpointer user_data)
{
  RenameData *data = (RenameData *) user_data;
  g_autoptr(GError) error = NULL;

  if (!g_file_move_finish (G_FILE (source_object), result, &error))
    dialogs_show_message (panel_window (data->panel), "Rename failed",
                          error->message);
  else
    directory_model_reload (file_panel_get_model (data->panel));

  g_object_unref (data->file);
  g_free (data);
}

static void
on_rename_prompt (const char *text, gpointer user_data)
{
  RenameData *data = (RenameData *) user_data;

  if (text == NULL || *text == '\0')
    {
      g_object_unref (data->file);
      g_free (data);
      return;
    }

  g_autoptr(GFile) parent = g_file_get_parent (data->file);
  g_autoptr(GFile) target = g_file_get_child (parent, text);

  if (g_file_query_exists (target, NULL))
    {
      g_autofree char *message =
        g_strdup_printf ("A file named “%s” already exists.", text);
      dialogs_show_message (panel_window (data->panel), "Rename failed",
                            message);
      g_object_unref (data->file);
      g_free (data);
      return;
    }

  g_file_move_async (data->file, target, G_FILE_COPY_NONE,
                     G_PRIORITY_DEFAULT, NULL, NULL, NULL,
                     on_rename_done, data);
}

void
operations_rename_selected (FilePanel *panel)
{
  guint n_selected = file_panel_count_selected (panel);

  if (n_selected != 1)
    {
      file_panel_show_message (panel,
                               n_selected == 0
                                 ? "Nothing selected"
                                 : "Select exactly one item to rename");
      return;
    }

  DirectoryModel *model = file_panel_get_model (panel);
  GtkSelectionModel *selection = file_panel_get_selection (panel);
  GtkBitset *bits = gtk_selection_model_get_selection (selection);
  guint position = G_MAXUINT;

  GtkBitsetIter iter;
  guint value;
  if (bits != NULL && gtk_bitset_iter_init_first (&iter, bits, &value))
    {
      do
        {
          /* Skip the synthetic ".." row; it cannot be renamed. */
          DirEntry *e = directory_model_get_entry_at (model, value);
          if (e != NULL && !dir_entry_is_parent (e))
            {
              position = value;
              break;
            }
        }
      while (gtk_bitset_iter_next (&iter, &value));
    }

  /* This build refcounts GtkBitset via gtk_bitset_unref (the result of
     gtk_selection_model_get_selection() is owned by the caller). */
  if (bits != NULL)
    gtk_bitset_unref (bits);

  GFile *file = position != G_MAXUINT
                  ? directory_model_get_file_at (model, position)
                  : NULL;
  if (file == NULL)
    {
      file_panel_show_message (panel, "Nothing selected");
      return;
    }

  g_autofree char *old_name = g_file_get_basename (file);

  RenameData *data = g_new0 (RenameData, 1);
  data->panel = panel;
  data->file = g_object_ref (file);

  dialogs_prompt_text (panel_window (panel), "Rename item", old_name,
                       on_rename_prompt, data);
}

/* ------------------------------------------------------------------ */
/* Make directory                                                      */
/* ------------------------------------------------------------------ */

typedef struct
{
  FilePanel *panel;
} MkdirData;

static void
on_mkdir_prompt (const char *text, gpointer user_data)
{
  MkdirData *data = (MkdirData *) user_data;

  if (text == NULL || *text == '\0')
    {
      g_free (data);
      return;
    }

  GFile *location = directory_model_get_location (
    file_panel_get_model (data->panel));
  g_autoptr(GFile) dir = g_file_get_child (location, text);

  g_autoptr(GError) error = NULL;
  if (!g_file_make_directory_with_parents (dir, NULL, &error))
    dialogs_show_message (panel_window (data->panel),
                          "Cannot create directory", error->message);
  else
    directory_model_reload (file_panel_get_model (data->panel));

  g_free (data);
}

void
operations_mkdir (FilePanel *panel)
{
  MkdirData *data = g_new0 (MkdirData, 1);
  data->panel = panel;

  dialogs_prompt_text (panel_window (panel), "New directory", "",
                       on_mkdir_prompt, data);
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