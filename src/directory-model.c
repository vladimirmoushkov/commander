#include "directory-model.h"
#include "config.h"

#include <string.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ */
/* DirEntry                                                            */
/* ------------------------------------------------------------------ */

struct _DirEntry
{
  GObject parent_instance;

  GFile *file;
  GFileInfo *info;
  gboolean is_parent;   /* the synthetic ".." row */
};

G_DEFINE_FINAL_TYPE (DirEntry, dir_entry, G_TYPE_OBJECT)

enum
{
  PROP_FILE = 1,
  PROP_INFO,
  PROP_IS_PARENT,
  DIR_ENTRY_N_PROPS
};

static GParamSpec *dir_entry_params[DIR_ENTRY_N_PROPS];

static void
dir_entry_finalize (GObject *object)
{
  DirEntry *self = (DirEntry *) object;

  g_clear_object (&self->file);
  g_clear_object (&self->info);

  G_OBJECT_CLASS (dir_entry_parent_class)->finalize (object);
}

static void
dir_entry_get_property (GObject *object,
                        guint prop_id,
                        GValue *value,
                        GParamSpec *pspec)
{
  DirEntry *self = (DirEntry *) object;

  switch (prop_id)
    {
    case PROP_FILE:
      g_value_set_object (value, self->file);
      break;
    case PROP_INFO:
      g_value_set_object (value, self->info);
      break;
    case PROP_IS_PARENT:
      g_value_set_boolean (value, self->is_parent);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
dir_entry_set_property (GObject      *object,
                        guint         prop_id,
                        const GValue *value,
                        GParamSpec   *pspec)
{
  DirEntry *self = (DirEntry *) object;

  switch (prop_id)
    {
    case PROP_FILE:
      g_set_object (&self->file, g_value_get_object (value));
      break;
    case PROP_INFO:
      g_set_object (&self->info, g_value_get_object (value));
      break;
    case PROP_IS_PARENT:
      self->is_parent = g_value_get_boolean (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
dir_entry_class_init (DirEntryClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = dir_entry_finalize;
  object_class->get_property = dir_entry_get_property;
  object_class->set_property = dir_entry_set_property;

  /* These are set once at construction (dir_entry_new) and never change,
     so they are construct-only. They must be writable, otherwise
     g_object_new() silently drops the values. */
  dir_entry_params[PROP_FILE] =
    g_param_spec_object ("file", NULL, NULL, G_TYPE_FILE,
                         G_PARAM_READABLE | G_PARAM_WRITABLE |
                         G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  dir_entry_params[PROP_INFO] =
    g_param_spec_object ("info", NULL, NULL, G_TYPE_FILE_INFO,
                         G_PARAM_READABLE | G_PARAM_WRITABLE |
                         G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  dir_entry_params[PROP_IS_PARENT] =
    g_param_spec_boolean ("is-parent", NULL, NULL, FALSE,
                          G_PARAM_READABLE | G_PARAM_WRITABLE |
                          G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, DIR_ENTRY_N_PROPS,
                                     dir_entry_params);
}

static void
dir_entry_init (DirEntry *self)
{
  (void) self;
}

DirEntry *
dir_entry_new (GFile *file, GFileInfo *info)
{
  g_return_val_if_fail (G_IS_FILE (file), NULL);
  g_return_val_if_fail (G_IS_FILE_INFO (info), NULL);

  return g_object_new (DIR_TYPE_ENTRY,
                       "file", file,
                       "info", info,
                       NULL);
}

GFile *
dir_entry_get_file (DirEntry *self)
{
  g_return_val_if_fail (DIR_IS_ENTRY (self), NULL);
  return self->file;
}

GFileInfo *
dir_entry_get_info (DirEntry *self)
{
  g_return_val_if_fail (DIR_IS_ENTRY (self), NULL);
  return self->info;
}

gboolean
dir_entry_is_parent (DirEntry *self)
{
  g_return_val_if_fail (DIR_IS_ENTRY (self), FALSE);
  return self->is_parent;
}

DirEntry *
dir_entry_new_parent (GFile *parent)
{
  g_return_val_if_fail (G_IS_FILE (parent), NULL);

  /* The ".." row has no real GFileInfo on disk, so synthesize one that
     renders like a directory: folder icon, blank size/mtime/attributes.
     The is-parent flag keeps it out of every file operation. */
  g_autoptr (GFileInfo) info = g_file_info_new ();
  g_file_info_set_file_type (info, G_FILE_TYPE_DIRECTORY);
  g_file_info_set_content_type (info, "inode/directory");
  g_file_info_set_name (info, "..");
  g_file_info_set_display_name (info, "..");
  g_file_info_set_is_hidden (info, FALSE);
  g_file_info_set_attribute_boolean (info,
                                     G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK,
                                     FALSE);

  return g_object_new (DIR_TYPE_ENTRY,
                       "file", parent,
                       "info", info,
                       "is-parent", TRUE,
                       NULL);
}

/* ------------------------------------------------------------------ */
/* EntrySorter                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
  FIELD_NAME = DIR_SORT_NAME,
  FIELD_SIZE = DIR_SORT_SIZE,
  FIELD_MTIME = DIR_SORT_MTIME,
  FIELD_MODE = DIR_SORT_MODE
} SortField;

#define DIR_TYPE_SORTER (entry_sorter_get_type ())
G_DECLARE_FINAL_TYPE (EntrySorter, entry_sorter, DIR, SORTER, GtkSorter)

struct _EntrySorter
{
  GtkSorter parent_instance;
  SortField field;
  /* TRUE inverts the whole comparison, ".." row and directory-first
   * grouping included — the same semantics the view's wrapper applies
   * when a header click toggles the direction. Only the programmatic
   * sort path (directory_model_set_sort_field) sets it; the header-click
   * path keeps the inner sorter ascending and lets the view's
   * GtkColumnViewSorter apply the direction around it. */
  gboolean descending;
};

G_DEFINE_FINAL_TYPE (EntrySorter, entry_sorter, GTK_TYPE_SORTER)

GtkSorter *
directory_model_new_sorter (DirectorySortField field)
{
  EntrySorter *sorter = g_object_new (DIR_TYPE_SORTER, NULL);
  sorter->field = (SortField) field;
  return GTK_SORTER (sorter);
}

static gboolean
entry_is_directory (DirEntry *entry)
{
  return g_file_info_get_file_type (dir_entry_get_info (entry))
         == G_FILE_TYPE_DIRECTORY;
}

static GtkOrdering
entry_sorter_ordering (EntrySorter *self, DirEntry *a, DirEntry *b)
{
  /* The ".." row always sits at the very top, whatever the sort field. */
  gboolean a_parent = dir_entry_is_parent (a);
  gboolean b_parent = dir_entry_is_parent (b);
  if (a_parent != b_parent)
    return a_parent ? GTK_ORDERING_SMALLER : GTK_ORDERING_LARGER;
  if (a_parent && b_parent)
    return GTK_ORDERING_EQUAL;

  /* Directories always come first, like in the classic panels. */
  gboolean a_dir = entry_is_directory (a);
  gboolean b_dir = entry_is_directory (b);
  if (a_dir != b_dir)
    return a_dir ? GTK_ORDERING_SMALLER : GTK_ORDERING_LARGER;

  switch (self->field)
    {
    case FIELD_NAME:
      {
        g_autofree char *fa =
          g_utf8_casefold (g_file_info_get_name (dir_entry_get_info (a)), -1);
        g_autofree char *fb =
          g_utf8_casefold (g_file_info_get_name (dir_entry_get_info (b)), -1);
        int cmp = g_utf8_collate (fa, fb);
        if (cmp < 0)
          return GTK_ORDERING_SMALLER;
        if (cmp > 0)
          return GTK_ORDERING_LARGER;
        return GTK_ORDERING_EQUAL;
      }
    case FIELD_SIZE:
      {
        guint64 sa = g_file_info_get_size (dir_entry_get_info (a));
        guint64 sb = g_file_info_get_size (dir_entry_get_info (b));
        if (sa < sb)
          return GTK_ORDERING_SMALLER;
        if (sa > sb)
          return GTK_ORDERING_LARGER;
        return GTK_ORDERING_EQUAL;
      }
    case FIELD_MTIME:
      {
        /* time::modified is NOT a string attribute in this GIO build:
           get_attribute_string() criticals on real entries and yields
           NULL, which made every pair compare equal. Compare the
           parsed timestamps instead (g_file_info_get_modification_
           date_time() handles the attribute properly). The synthetic
           ".." row has none -> 0, but the parent-first rule above
           keeps it ahead regardless. */
        g_autoptr(GDateTime) da =
          g_file_info_get_modification_date_time (dir_entry_get_info (a));
        g_autoptr(GDateTime) db =
          g_file_info_get_modification_date_time (dir_entry_get_info (b));
        gint64 ma = da != NULL ? g_date_time_to_unix (da) : 0;
        gint64 mb = db != NULL ? g_date_time_to_unix (db) : 0;
        if (ma < mb)
          return GTK_ORDERING_SMALLER;
        if (ma > mb)
          return GTK_ORDERING_LARGER;
        return GTK_ORDERING_EQUAL;
      }
    case FIELD_MODE:
      {
        guint32 ma = g_file_info_get_attribute_uint32 (dir_entry_get_info (a),
                                                       G_FILE_ATTRIBUTE_UNIX_MODE);
        guint32 mb = g_file_info_get_attribute_uint32 (dir_entry_get_info (b),
                                                       G_FILE_ATTRIBUTE_UNIX_MODE);
        if (ma < mb)
          return GTK_ORDERING_SMALLER;
        if (ma > mb)
          return GTK_ORDERING_LARGER;
        return GTK_ORDERING_EQUAL;
      }
    default:
      return GTK_ORDERING_EQUAL;
    }
}

static GtkOrdering
invert_ordering (GtkOrdering ord)
{
  if (ord == GTK_ORDERING_SMALLER)
    return GTK_ORDERING_LARGER;
  if (ord == GTK_ORDERING_LARGER)
    return GTK_ORDERING_SMALLER;
  return ord;
}

static GtkOrdering
entry_sorter_compare (GtkSorter *sorter, gpointer item1, gpointer item2)
{
  EntrySorter *self = (EntrySorter *) sorter;
  GtkOrdering ord =
    entry_sorter_ordering (self, DIR_ENTRY (item1), DIR_ENTRY (item2));

  return self->descending ? invert_ordering (ord) : ord;
}

static void
entry_sorter_class_init (EntrySorterClass *klass)
{
  GTK_SORTER_CLASS (klass)->compare = entry_sorter_compare;
}

static void
entry_sorter_init (EntrySorter *self)
{
  (void) self;
}

/* ------------------------------------------------------------------ */
/* Name filter                                                         */
/* ------------------------------------------------------------------ */

/* Match function for the panel quick filter: case-insensitive
 * substring on the file name. @user_data is the (owned) needle. */
static gboolean
name_filter_match (gpointer item, gpointer user_data)
{
  DirEntry *entry = DIR_ENTRY (item);
  const char *needle = (const char *) user_data;

  /* The ".." row is navigation, not content: always keep it visible
     so the user can climb out of a filtered listing. */
  if (dir_entry_is_parent (entry))
    return TRUE;

  const char *name = g_file_info_get_name (dir_entry_get_info (entry));
  if (name == NULL)
    return FALSE;

  /* Casefold both sides so "Report" matches "report" and accents
     behave like in a shell glob. */
  g_autofree char *haystack = g_utf8_casefold (name, -1);
  g_autofree char *hayneedle = g_utf8_casefold (needle, -1);
  return strstr (haystack, hayneedle) != NULL;
}

/* ------------------------------------------------------------------ */
/* DirectoryModel                                                      */
/* ------------------------------------------------------------------ */

#define ENUMERATE_ATTRIBUTES \
  G_FILE_ATTRIBUTE_STANDARD_NAME ","             \
  G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","     \
  G_FILE_ATTRIBUTE_STANDARD_TYPE ","             \
  G_FILE_ATTRIBUTE_STANDARD_SIZE ","             \
  G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","        \
  G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","       \
  G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","     \
  G_FILE_ATTRIBUTE_UNIX_MODE ","                 \
  G_FILE_ATTRIBUTE_TIME_MODIFIED

enum
{
  PROP_LOCATION = 1,
  DIR_MODEL_N_PROPS
};

enum
{
  LOADED,
  DIR_MODEL_N_SIGNALS
};

static GParamSpec *dir_model_params[DIR_MODEL_N_PROPS];
static guint dir_model_signals[DIR_MODEL_N_SIGNALS];

/* Context for one asynchronous directory load; carries the generation
 * number so results of cancelled/stale loads are ignored. */
typedef struct
{
  DirectoryModel *model;
  GFile *location;
  guint generation;
} LoadContext;

struct _DirectoryModel
{
  GObject parent_instance;

  GFile *location;
  GListStore *entries;
  GtkFilterListModel *filter_model;  /* entries -> filter -> sorter */
  GtkSortListModel *sort_model;   /* NULL until a view sorter is attached */
  GListModel *display_model;      /* sort_model or entries */
  GtkMultiSelection *selection;
  GCancellable *cancellable;
  gboolean loading;
  guint load_generation;
  gboolean show_hidden;
  gint64 last_mtime;
  char *error_message;
  guint refresh_source;
};

G_DEFINE_FINAL_TYPE (DirectoryModel, directory_model, G_TYPE_OBJECT)

static void directory_model_start_load (DirectoryModel *self);

static void
directory_model_set_error (DirectoryModel *self, const char *message)
{
  g_free (self->error_message);
  self->error_message = g_strdup (message);
}

static void
directory_model_clear (DirectoryModel *self)
{
  gtk_selection_model_unselect_all (GTK_SELECTION_MODEL (self->selection));
  g_list_store_remove_all (self->entries);
  g_clear_pointer (&self->error_message, g_free);
}

static void
on_dir_mtime_ready (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  DirectoryModel *self = (DirectoryModel *) user_data;

  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info =
    g_file_query_info_finish (G_FILE (source_object), result, &error);

  if (info != NULL)
    {
      /* time::modified is a string attribute; convert it to seconds since
         the epoch for change detection. */
      gint64 mtime = -1;
      g_autoptr (GDateTime) mtime_dt =
        g_file_info_get_modification_date_time (info);
      if (mtime_dt != NULL)
        mtime = g_date_time_to_unix (mtime_dt);

      if (self->last_mtime >= 0 && mtime != self->last_mtime)
        directory_model_start_load (self);
      self->last_mtime = mtime;
    }

  g_object_unref (self);
}

static void
on_enumerate_ready (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  LoadContext *ctx = (LoadContext *) user_data;
  DirectoryModel *self = ctx->model;

  /* Declared before the first "goto out" below: the autoptr cleanups
     run at scope exit on EVERY path, so jumping over their
     initializers would unref stack garbage (crash — hit by cancelled
     or superseded loads). NULL-initialized, reassignment is safe. */
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileEnumerator) enumerator = NULL;
  g_autoptr(GPtrArray) entries = NULL;

  if (ctx->generation != self->load_generation)
    goto out;  /* a newer load superseded this one */

  self->loading = FALSE;
  g_clear_object (&self->cancellable);

  enumerator = g_file_enumerate_children_finish (G_FILE (source_object),
                                                 result, &error);

  if (enumerator == NULL)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
          g_warning ("Commander: %s", error->message);
          directory_model_set_error (self, error->message);
          directory_model_clear (self);
          g_signal_emit (self, dir_model_signals[LOADED], 0);
        }
      goto out;
    }

  entries = g_ptr_array_new_with_free_func (g_object_unref);

  GFileInfo *info;
  while ((info = g_file_enumerator_next_file (enumerator, NULL, NULL)) != NULL)
    {
      if (!self->show_hidden && g_file_info_get_is_hidden (info))
        {
          g_object_unref (info);
          continue;
        }

      GFile *child =
        g_file_get_child (ctx->location, g_file_info_get_name (info));
      g_ptr_array_add (entries, dir_entry_new (child, info));
      g_object_unref (info);
    }

  /* Remember which entries were selected so the selection survives
     the reload (positions may shift, names do not). */
  GtkSelectionModel *sel = GTK_SELECTION_MODEL (self->selection);
  GtkBitset *old_selection = gtk_selection_model_get_selection (sel);
  GHashTable *selected_names = NULL;

  if (old_selection != NULL && !gtk_bitset_is_empty (old_selection))
    {
      selected_names = g_hash_table_new_full (g_str_hash, g_str_equal,
                                              g_free, NULL);
      GtkBitsetIter iter;
      guint value;
      if (gtk_bitset_iter_init_first (&iter, old_selection, &value))
        {
          do
            {
              DirEntry *e =
                directory_model_get_entry_at (self, value);
              if (e != NULL && !dir_entry_is_parent (e))
                g_hash_table_add (selected_names,
                                  g_strdup (g_file_info_get_name (dir_entry_get_info (e))));
            }
          while (gtk_bitset_iter_next (&iter, &value));
        }
    }

  g_list_store_remove_all (self->entries);
  for (guint i = 0; i < entries->len; i++)
    g_list_store_append (self->entries, g_ptr_array_index (entries, i));

  /* Prepend the synthetic ".." row unless we are at the filesystem
     root. The sorter keeps it on top regardless of the sort field. */
  {
    GFile *parent = g_file_get_parent (ctx->location);
    if (parent != NULL)
      {
        DirEntry *parent_entry = dir_entry_new_parent (parent);
        g_list_store_insert (self->entries, 0, parent_entry);
        g_object_unref (parent_entry);
        g_object_unref (parent);
      }
  }

  if (selected_names != NULL)
    {
      /* Replace the selection: @selected carries the new state, @mask
         must cover every position. NOTE: this GTK build consumes both
         bitsets (unref-ing them afterwards crashes), despite the GIR
         claiming transfer-none — verified empirically. */
      GtkBitset *new_selection = gtk_bitset_new_empty ();
      GtkBitset *mask = gtk_bitset_new_empty ();
      guint n_display = g_list_model_get_n_items (self->display_model);
      for (guint i = 0; i < n_display; i++)
        {
          gtk_bitset_add (mask, i);
          DirEntry *e =
            DIR_ENTRY (g_list_model_get_item (self->display_model, i));
          if (!dir_entry_is_parent (e) &&
              g_hash_table_contains (selected_names,
                                     g_file_info_get_name (dir_entry_get_info (e))))
            gtk_bitset_add (new_selection, i);
          g_object_unref (e);
        }
      gtk_selection_model_set_selection (sel, new_selection, mask);
      g_hash_table_unref (selected_names);
    }

  /* get_selection() handed out a fresh reference (gtk_bitset_unref,
     not g_object_unref — this build refcounts GtkBitset itself). */
  if (old_selection != NULL)
    gtk_bitset_unref (old_selection);

  g_clear_pointer (&self->error_message, g_free);

  /* Watch the directory itself for changes. */
  g_object_ref (self);
  g_file_query_info_async (ctx->location,
                           G_FILE_ATTRIBUTE_TIME_MODIFIED,
                           G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT_IDLE,
                           NULL,
                           on_dir_mtime_ready,
                           self);

  g_signal_emit (self, dir_model_signals[LOADED], 0);

out:
  g_object_unref (self);
  g_object_unref (ctx->location);
  g_free (ctx);
}

static void
directory_model_start_load (DirectoryModel *self)
{
  g_return_if_fail (DIR_IS_MODEL (self));
  g_return_if_fail (self->location != NULL);

  /* Supersede any in-flight load; its callback will notice the stale
     generation number and do nothing. */
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);

  self->load_generation++;
  self->loading = TRUE;

  LoadContext *ctx = g_new0 (LoadContext, 1);
  ctx->model = self;
  ctx->location = g_object_ref (self->location);
  ctx->generation = self->load_generation;
  g_object_ref (self);

  self->cancellable = g_cancellable_new ();

  g_file_enumerate_children_async (ctx->location,
                                   ENUMERATE_ATTRIBUTES,
                                   G_FILE_QUERY_INFO_NONE,
                                   G_PRIORITY_DEFAULT_IDLE,
                                   self->cancellable,
                                   on_enumerate_ready,
                                   ctx);
}

static gboolean
on_refresh_timer (gpointer user_data)
{
  DirectoryModel *self = (DirectoryModel *) user_data;

  if (self->location != NULL && !self->loading)
    {
      g_object_ref (self);
      g_file_query_info_async (self->location,
                               G_FILE_ATTRIBUTE_TIME_MODIFIED,
                               G_FILE_QUERY_INFO_NONE,
                               G_PRIORITY_DEFAULT_IDLE,
                               NULL,
                               on_dir_mtime_ready,
                               self);
    }

  return G_SOURCE_CONTINUE;
}

static void
directory_model_get_property (GObject *object,
                              guint prop_id,
                              GValue *value,
                              GParamSpec *pspec)
{
  DirectoryModel *self = (DirectoryModel *) object;

  switch (prop_id)
    {
    case PROP_LOCATION:
      g_value_set_object (value, self->location);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
directory_model_set_property (GObject *object,
                              guint prop_id,
                              const GValue *value,
                              GParamSpec *pspec)
{
  DirectoryModel *self = (DirectoryModel *) object;

  switch (prop_id)
    {
    case PROP_LOCATION:
      directory_model_set_location (self, g_value_get_object (value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
directory_model_finalize (GObject *object)
{
  DirectoryModel *self = (DirectoryModel *) object;

  if (self->refresh_source != 0)
    g_source_remove (self->refresh_source);
  g_cancellable_cancel (self->cancellable);

  g_clear_object (&self->location);
  g_clear_object (&self->entries);
  g_clear_object (&self->filter_model);
  g_clear_object (&self->sort_model);
  g_clear_object (&self->selection);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->error_message, g_free);

  G_OBJECT_CLASS (directory_model_parent_class)->finalize (object);
}

static void
directory_model_class_init (DirectoryModelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = directory_model_get_property;
  object_class->set_property = directory_model_set_property;
  object_class->finalize = directory_model_finalize;

  dir_model_params[PROP_LOCATION] =
    g_param_spec_object ("location", NULL, NULL, G_TYPE_FILE,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, DIR_MODEL_N_PROPS,
                                     dir_model_params);

  dir_model_signals[LOADED] =
    g_signal_new ("loaded",
                  G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 0);
}

static void
directory_model_init (DirectoryModel *self)
{
  GtkSorter *sorter;

  self->entries = g_list_store_new (DIR_TYPE_ENTRY);

  /* Filter layer between the raw store and the sorter, built once and
     never re-pointed (same reason as below: the selection's model
     chain must stay stable). An empty filter list passes everything. */
  self->filter_model =
    gtk_filter_list_model_new (G_LIST_MODEL (g_object_ref (self->entries)),
                               NULL);

  /* Build the sort model and point the selection at it *once*, up front.
     Re-pointing the selection's model later (a "swap") desyncs the
     GtkColumnView that renders it: rows get skipped or mis-ordered. */
  sorter = directory_model_new_sorter (DIR_SORT_NAME);
  /* gtk_sort_list_model_new() consumes both references; hand it fresh
     ones so the filter model keeps living. */
  self->sort_model =
    gtk_sort_list_model_new (G_LIST_MODEL (g_object_ref (self->filter_model)),
                             g_object_ref (sorter));
  g_object_unref (sorter);

  /* gtk_multi_selection_new() consumes the model reference. */
  self->selection =
    gtk_multi_selection_new (G_LIST_MODEL (g_object_ref (self->sort_model)));

  self->display_model = G_LIST_MODEL (self->sort_model);
  self->last_mtime = -1;
  self->show_hidden = commander_config_get_show_hidden ();
  self->refresh_source =
    g_timeout_add_seconds (2, on_refresh_timer, self);
}

DirectoryModel *
directory_model_new (void)
{
  return g_object_new (DIR_TYPE_MODEL, NULL);
}

void
directory_model_set_location (DirectoryModel *self, GFile *location)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  if (location == self->location)
    return;

  g_set_object (&self->location, location);
  g_object_notify_by_pspec (G_OBJECT (self), dir_model_params[PROP_LOCATION]);

  directory_model_clear (self);

  if (self->location != NULL)
    directory_model_start_load (self);
  else
    g_signal_emit (self, dir_model_signals[LOADED], 0);
}

GFile *
directory_model_get_location (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), NULL);
  return self->location;
}

GtkSelectionModel *
directory_model_get_selection (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), NULL);
  return GTK_SELECTION_MODEL (self->selection);
}

/* Returns a borrowed pointer; the caller must not unref. */
DirEntry *
directory_model_get_entry_at (DirectoryModel *self, guint position)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), NULL);

  if (position >= g_list_model_get_n_items (self->display_model))
    return NULL;

  {
    /* g_list_model_get_item() hands out a fresh reference, but the
       backing store keeps every entry alive. Drop ours so the returned
       pointer really is borrowed, as documented. */
    DirEntry *entry =
        DIR_ENTRY (g_list_model_get_item (self->display_model, position));
    g_object_unref (entry);
    return entry;
  }
}

/* Returns a borrowed pointer; the caller must not unref. */
GFile *
directory_model_get_file_at (DirectoryModel *self, guint position)
{
  DirEntry *entry = directory_model_get_entry_at (self, position);
  return entry != NULL ? dir_entry_get_file (entry) : NULL;
}

guint
directory_model_get_n_entries (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), 0);
  return g_list_model_get_n_items (self->display_model);
}

const char *
directory_model_get_error_message (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), NULL);
  return self->error_message;
}

void
directory_model_refresh (DirectoryModel *self)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  if (self->location == NULL || self->loading)
    return;

  g_object_ref (self);
  g_file_query_info_async (self->location,
                           G_FILE_ATTRIBUTE_TIME_MODIFIED,
                           G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT_IDLE,
                           NULL,
                           on_dir_mtime_ready,
                           self);
}

/* Returns a borrowed pointer; the caller must not unref. */
GtkSorter *
directory_model_get_sorter (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), NULL);
  return gtk_sort_list_model_get_sorter (self->sort_model);
}

void
directory_model_set_sort_field (DirectoryModel *self,
                                DirectorySortField field,
                                gboolean ascending)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  EntrySorter *sorter = g_object_new (DIR_TYPE_SORTER, NULL);
  sorter->field = (SortField) field;
  sorter->descending = !ascending;

  /* The existing sort_model path: swap the sorter object in place, so
     the filter/sort/selection chain (and the ColumnView rendering it)
     stays exactly where it is — see the desync note in init().
     set_sorter() takes its own reference. */
  gtk_sort_list_model_set_sorter (self->sort_model, GTK_SORTER (sorter));
  g_object_unref (sorter);

  /* Positions shift under the selection, exactly like the filter and
     the header-click path do: drop it so operations cannot hit the
     wrong files. */
  gtk_selection_model_unselect_all (GTK_SELECTION_MODEL (self->selection));
}

void
directory_model_attach_sorter (DirectoryModel *self, GtkSorter *sorter)
{
  g_return_if_fail (DIR_IS_MODEL (self));
  g_return_if_fail (GTK_IS_SORTER (sorter));

  /* The sort model and the selection were wired together in init(); just
     swap in the view's sorter. The selection keeps pointing at the same
     sort model, so the ColumnView's model is never re-pointed under it. */
  gtk_sort_list_model_set_sorter (self->sort_model, sorter);
}

void
directory_model_reload (DirectoryModel *self)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  if (self->location == NULL)
    return;

  directory_model_start_load (self);
}

void
directory_model_set_show_hidden (DirectoryModel *self, gboolean show_hidden)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  if (self->show_hidden == show_hidden)
    return;

  self->show_hidden = show_hidden;

  if (self->location != NULL)
    {
      directory_model_clear (self);
      directory_model_start_load (self);
    }
}

void
directory_model_set_filter (DirectoryModel *self, const char *text)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  /* NULL/empty clears the filter. Verified empirically (ASan probe):
     set_filter() keeps its own reference, so drop ours — otherwise
     one GtkCustomFilter leaks per keystroke. */
  GtkFilter *filter = NULL;
  if (text != NULL && *text != '\0')
    filter = GTK_FILTER (gtk_custom_filter_new (name_filter_match,
                                                g_strdup (text), g_free));

  gtk_filter_list_model_set_filter (self->filter_model, filter);
  g_clear_object (&filter);
}

gboolean
directory_model_filter_active (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), FALSE);
  return gtk_filter_list_model_get_filter (self->filter_model) != NULL;
}