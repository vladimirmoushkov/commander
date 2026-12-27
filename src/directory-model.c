#include "directory-model.h"
#include "config.h"
#include "file-tags.h"
#include "git-status.h"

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
  char *display_fallback;
  char *context;
  char *tag;
  const char *git; /* Static status label. */
  guint group;
  gboolean is_parent;   /* the synthetic ".." row */
};

G_DEFINE_FINAL_TYPE (DirEntry, dir_entry, G_TYPE_OBJECT)

enum
{
  PROP_FILE = 1,
  PROP_INFO,
  PROP_IS_PARENT,
  PROP_CAPTION,
  DIR_ENTRY_N_PROPS
};

static GParamSpec *dir_entry_params[DIR_ENTRY_N_PROPS];

static void
dir_entry_finalize (GObject *object)
{
  DirEntry *self = (DirEntry *) object;

  g_clear_object (&self->file);
  g_clear_object (&self->info);
  g_free (self->display_fallback);
  g_free (self->context);
  g_free (self->tag);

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
    case PROP_CAPTION:
      {
        GString *text = g_string_new (NULL);
        if (self->tag)
          g_string_append_printf (text, "● %s", self->tag);
        if (self->git)
          g_string_append_printf (text, "%s%s", text->len ? "  ·  " : "", self->git);
        if (self->context)
          g_string_append_printf (text, "%s%s", text->len ? "  ·  " : "", self->context);
        g_value_take_string (value, g_string_free (text, FALSE));
        break;
      }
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

  dir_entry_params[PROP_CAPTION] =
    g_param_spec_string ("caption", NULL, NULL, "",
                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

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

const char *
dir_entry_get_display_name (DirEntry *self)
{
  const char *name = g_file_info_get_attribute_string (self->info,
                                                        G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME);
  if (name)
    return name;
  if (!self->display_fallback)
    self->display_fallback = g_filename_display_name (g_file_info_get_name (self->info));
  return self->display_fallback;
}

const char *
dir_entry_get_context (DirEntry *self)
{
  return self->context;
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

/* The column view reverses its entire comparison on descending sorts.
 * Group first, outside the reversible part of the ordering. */
static GtkOrdering
group_ordering (gconstpointer left, gconstpointer right, gpointer unused G_GNUC_UNUSED)
{
  DirEntry *a = DIR_ENTRY ((gpointer) left);
  DirEntry *b = DIR_ENTRY ((gpointer) right);
  /* The ".." row always sits at the very top, whatever the sort field. */
  gboolean a_parent = dir_entry_is_parent (a);
  gboolean b_parent = dir_entry_is_parent (b);
  if (a_parent != b_parent)
    return a_parent ? GTK_ORDERING_SMALLER : GTK_ORDERING_LARGER;
  if (a_parent && b_parent)
    return GTK_ORDERING_EQUAL;

  /* Keep a duplicate group together even when sorting by a field
   * other than name. Ordinary directory rows have group zero. */
  if (a->group != b->group)
    return a->group < b->group ? GTK_ORDERING_SMALLER : GTK_ORDERING_LARGER;

  /* Directories always come first, like in the classic panels. */
  gboolean a_dir = entry_is_directory (a);
  gboolean b_dir = entry_is_directory (b);
  if (a_dir != b_dir)
    return a_dir ? GTK_ORDERING_SMALLER : GTK_ORDERING_LARGER;

  return GTK_ORDERING_EQUAL;
}

static GtkOrdering
entry_sorter_ordering (EntrySorter *self, DirEntry *a, DirEntry *b)
{
  switch (self->field)
    {
    case FIELD_NAME:
      {
        g_autofree char *fa =
          g_utf8_casefold (dir_entry_get_display_name (a), -1);
        g_autofree char *fb =
          g_utf8_casefold (dir_entry_get_display_name (b), -1);
        int cmp = g_utf8_collate (fa, fb);
        if (cmp < 0)
          return GTK_ORDERING_SMALLER;
        if (cmp > 0)
          return GTK_ORDERING_LARGER;
        return GTK_ORDERING_EQUAL;
      }
    case FIELD_SIZE:
      {
        guint64 sa = g_file_info_get_attribute_uint64 (dir_entry_get_info (a),
                                                       G_FILE_ATTRIBUTE_STANDARD_SIZE);
        guint64 sb = g_file_info_get_attribute_uint64 (dir_entry_get_info (b),
                                                       G_FILE_ATTRIBUTE_STANDARD_SIZE);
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

  if (!g_ascii_strncasecmp (needle, "tag:", 4))
    {
      if (!entry->tag)
        return FALSE;
      g_autofree char *tag = g_utf8_casefold (entry->tag, -1);
      g_autofree char *query = g_utf8_casefold (needle + 4, -1);
      return strstr (tag, g_strstrip (query)) != NULL;
    }

  const char *name = dir_entry_get_display_name (entry);

  /* Casefold both sides so "Report" matches "report" and accents
     behave like in a shell glob. */
  g_autofree char *haystack = g_utf8_casefold (name, -1);
  g_autofree char *hayneedle = g_utf8_casefold (needle, -1);
  if (strstr (haystack, hayneedle))
    return TRUE;
  if (!entry->context)
    return FALSE;
  g_autofree char *context = g_utf8_casefold (entry->context, -1);
  return strstr (context, hayneedle) != NULL;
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

#define MTIME_ATTRIBUTES (G_FILE_ATTRIBUTE_TIME_MODIFIED "," \
                          G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC)

typedef struct
{
  GFile *location;
  guint generation;
  gint64 mtime;
  GPtrArray *results;
  GArray *groups;
  gboolean show_hidden;
  guint unavailable;
} DirectoryLoad;

typedef struct
{
  DirectoryModel *model;
  guint generation;
} MtimeCheck;

struct _DirectoryModel
{
  GObject parent_instance;

  GFile *location;
  GPtrArray *results;
  GArray *groups;
  GListStore *entries;
  GtkFilterListModel *filter_model;  /* entries -> filter -> sorter */
  GtkSortListModel *sort_model;
  GtkSorter *field_sorter;
  GListModel *display_model;      /* sort_model or entries */
  GtkMultiSelection *selection;
  GCancellable *cancellable;
  gboolean loading;
  gboolean checking_mtime;
  guint load_generation;
  gboolean show_hidden;
  gint64 last_mtime;
  char *error_message;
  gboolean location_missing;
  guint refresh_source;
  GCancellable *git_scan;
  gint64 next_git_scan;
  gboolean git_enabled;
  gboolean git_visible;
  gboolean tag_filter;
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
set_tag (DirEntry *entry, GHashTable *tags)
{
  if (entry->is_parent || !g_file_is_native (entry->file))
    return;
  g_autofree char *uri = g_hash_table_size (tags) ? g_file_get_uri (entry->file) : NULL;
  if (g_set_str (&entry->tag, uri ? g_hash_table_lookup (tags, uri) : NULL))
    g_object_notify_by_pspec (G_OBJECT (entry), dir_entry_params[PROP_CAPTION]);
}

static void
tags_changed (GSettings *settings G_GNUC_UNUSED, const char *key G_GNUC_UNUSED,
              DirectoryModel *self)
{
  g_autoptr(GHashTable) tags = file_tags_read ();
  GListModel *entries = G_LIST_MODEL (self->entries);
  guint count = g_list_model_get_n_items (entries);
  for (guint i = 0; i < count; i++)
    {
      g_autoptr(DirEntry) entry = g_list_model_get_item (entries, i);
      set_tag (entry, tags);
    }
  GtkFilter *filter = gtk_filter_list_model_get_filter (self->filter_model);
  if (filter && self->tag_filter)
    gtk_filter_changed (filter, GTK_FILTER_CHANGE_DIFFERENT);
}

static void
apply_git_status (DirectoryModel *self, GHashTable *items)
{
  gboolean active = items && g_hash_table_size (items) > 0;
  if (!active && !self->git_visible)
    return;
  self->git_visible = active;
  GListModel *entries = G_LIST_MODEL (self->entries);
  guint count = g_list_model_get_n_items (entries);
  for (guint i = 0; i < count; i++)
    {
      g_autoptr(DirEntry) entry = g_list_model_get_item (entries, i);
      const char *status = items && !entry->is_parent ?
        g_hash_table_lookup (items, g_file_info_get_name (entry->info)) : NULL;
      if (entry->git != status)
        {
          entry->git = status;
          g_object_notify_by_pspec (G_OBJECT (entry), dir_entry_params[PROP_CAPTION]);
        }
    }
}

static void
stop_git_scan (DirectoryModel *self)
{
  if (self->git_scan)
    g_cancellable_cancel (self->git_scan);
  g_clear_object (&self->git_scan);
}

static void
scan_worker (GTask *task, gpointer source, gpointer data G_GNUC_UNUSED, GCancellable *cancel)
{
  GHashTable *items = git_status_scan (G_FILE (source), cancel);
  g_task_return_pointer (task, items, items ? (GDestroyNotify) g_hash_table_unref : NULL);
}

static void
scan_finished (GObject *source G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
  g_autofree GWeakRef *weak = data;
  g_autoptr(DirectoryModel) self = g_weak_ref_get (weak);
  g_weak_ref_clear (weak);
  GTask *task = G_TASK (result);
  if (!self || self->git_scan != g_task_get_cancellable (task))
    return;
  g_clear_object (&self->git_scan);
  self->next_git_scan = g_get_monotonic_time () + 12 * G_TIME_SPAN_SECOND;
  g_autoptr(GHashTable) items = g_task_propagate_pointer (task, NULL);
  apply_git_status (self, items);
}

/* Never block enumeration or replace the selection while status changes.
 * Check periodically as edits and staging need not change folder mtime. */
static void
start_git_scan (DirectoryModel *self)
{
  if (!self->git_enabled || self->git_scan || self->loading || self->results ||
      !self->location || !g_file_is_native (self->location))
    return;
  self->git_scan = g_cancellable_new ();
  GWeakRef *weak = g_new (GWeakRef, 1);
  g_weak_ref_init (weak, self);
  g_autoptr(GTask) task = g_task_new (self->location, self->git_scan, scan_finished, weak);
  g_task_set_priority (task, G_PRIORITY_LOW);
  g_task_run_in_thread (task, scan_worker);
}

static void
git_changed (GSettings *settings, const char *key, DirectoryModel *self)
{
  self->git_enabled = g_settings_get_boolean (settings, key);
  if (self->git_enabled)
    start_git_scan (self);
  else
    {
      stop_git_scan (self);
      apply_git_status (self, NULL);
    }
}

static void
directory_model_clear (DirectoryModel *self)
{
  stop_git_scan (self);
  self->location_missing = FALSE;
  gtk_selection_model_unselect_all (GTK_SELECTION_MODEL (self->selection));
  g_list_store_remove_all (self->entries);
  g_clear_pointer (&self->error_message, g_free);
}

static void
directory_load_free (gpointer user_data)
{
  DirectoryLoad *load = user_data;
  g_object_unref (load->location);
  g_clear_pointer (&load->results, g_ptr_array_unref);
  g_clear_pointer (&load->groups, g_array_unref);
  g_free (load);
}

static gint64
get_mtime (GFileInfo *info)
{
  if (info == NULL)
    return -1;

  g_autoptr(GDateTime) timestamp = g_file_info_get_modification_date_time (info);
  if (timestamp == NULL)
    return -1;

  return g_date_time_to_unix (timestamp) * G_TIME_SPAN_SECOND +
         g_date_time_get_microsecond (timestamp);
}

static void
on_dir_mtime_ready (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  g_autofree MtimeCheck *check = user_data;
  g_autoptr(DirectoryModel) self = check->model;
  g_autoptr(GFileInfo) info =
    g_file_query_info_finish (G_FILE (source_object), result, NULL);

  if (check->generation == self->load_generation)
    {
      self->checking_mtime = FALSE;
      if (get_mtime (info) != self->last_mtime)
        directory_model_start_load (self);
    }
}

static void
enumerate_results (GTask *task, gpointer source_object G_GNUC_UNUSED,
                   gpointer task_data, GCancellable *cancellable)
{
  DirectoryLoad *load = task_data;
  g_autoptr(GPtrArray) entries = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < load->results->len; i++)
    {
      if (g_task_return_error_if_cancelled (task))
        return;
      GFile *file = g_ptr_array_index (load->results, i);
      g_autoptr(GFile) parent = g_file_get_parent (file);
      const char *attrs = g_file_is_native (file)
        ? ENUMERATE_ATTRIBUTES ",thumbnail::path,thumbnail::is-valid"
        : ENUMERATE_ATTRIBUTES ",standard::target-uri";
      g_autoptr(GFileInfo) info = g_file_query_info (
        file, attrs, load->groups ? G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS : G_FILE_QUERY_INFO_NONE,
        cancellable, NULL);
      if (!info || !parent || (load->groups && g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR))
        {
          load->unavailable++;
          continue;
        }
      g_autofree char *relative = g_file_get_relative_path (load->location, parent);
      g_autofree char *base = g_file_get_basename (file);
      if (!load->show_hidden &&
          ((g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN) &&
            g_file_info_get_is_hidden (info)) || (base && *base == '.') ||
           (relative && (*relative == '.' || strstr (relative, "/.")))))
        continue;
      if (!g_file_info_get_name (info) && base)
        g_file_info_set_name (info, base);
      g_autofree char *folder = relative ? g_filename_display_name (relative)
                                         : g_file_get_parse_name (parent);
      DirEntry *entry = dir_entry_new (file, info);
      if (load->groups)
        entry->group = g_array_index (load->groups, guint, i);
      entry->context = entry->group ? g_strdup_printf ("Group %u · %s", entry->group, folder)
                                    : g_steal_pointer (&folder);
      g_ptr_array_add (entries, entry);
    }

  g_task_return_pointer (task, g_steal_pointer (&entries), (GDestroyNotify) g_ptr_array_unref);
}

static void
enumerate_directory (GTask *task, gpointer source_object, gpointer task_data,
                     GCancellable *cancellable)
{
  (void) source_object;
  DirectoryLoad *load = task_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) dir_info = g_file_query_info (
    load->location, MTIME_ATTRIBUTES, G_FILE_QUERY_INFO_NONE, cancellable, NULL);
  load->mtime = get_mtime (dir_info);

  const char *attributes = ENUMERATE_ATTRIBUTES ",standard::target-uri";
  GFileQueryInfoFlags flags = G_FILE_QUERY_INFO_NONE;
  if (g_file_has_uri_scheme (load->location, "trash"))
    {
      attributes = ENUMERATE_ATTRIBUTES ",trash::orig-path,id::file";
      flags = G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS;
    }
  else if (g_file_is_native (load->location))
    attributes = ENUMERATE_ATTRIBUTES ",thumbnail::path,thumbnail::is-valid";

  g_autoptr(GFileEnumerator) enumerator = g_file_enumerate_children (
    load->location, attributes, flags,
    cancellable, &error);
  if (enumerator == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  g_autoptr(GPtrArray) infos = g_ptr_array_new_with_free_func (g_object_unref);
  GFileInfo *info;
  while ((info = g_file_enumerator_next_file (enumerator, cancellable, &error)) != NULL)
    g_ptr_array_add (infos, info);

  if (error != NULL)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_pointer (task, g_steal_pointer (&infos),
                           (GDestroyNotify) g_ptr_array_unref);
}

static void
on_enumerate_ready (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  (void) user_data;
  DirectoryModel *self = DIR_MODEL (source_object);
  GTask *task = G_TASK (result);
  DirectoryLoad *load = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) infos = g_task_propagate_pointer (task, &error);

  if (load->generation != self->load_generation)
    return;

  self->loading = FALSE;
  self->last_mtime = load->mtime;
  g_clear_object (&self->cancellable);

  if (infos == NULL)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
          directory_model_clear (self);
          directory_model_set_error (self, error->message);
          self->location_missing = g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
                                   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY);
          g_signal_emit (self, dir_model_signals[LOADED], 0);
        }
      return;
    }

  /* Result hits already carry their own GFile and parent context. */
  g_autoptr(GPtrArray) entries = load->results ? g_steal_pointer (&infos)
    : g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr(GFile) parent = load->results ? NULL : g_file_get_parent (load->location);
  if (parent != NULL)
    g_ptr_array_add (entries, dir_entry_new_parent (parent));

  for (guint i = 0; infos && i < infos->len; i++)
    {
      GFileInfo *info = g_ptr_array_index (infos, i);
      const char *name = g_file_info_get_name (info);
      gboolean hidden = g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN)
        ? g_file_info_get_is_hidden (info) : name[0] == '.';
      if (!self->show_hidden && hidden)
        continue;

      g_autoptr(GFile) child = g_file_get_child (load->location, name);
      g_ptr_array_add (entries, dir_entry_new (child, info));
    }

  /* Results can contain multiple files with the same basename. Match
   * complete paths so selection cannot move to another copy on refresh. */
  GtkSelectionModel *sel = GTK_SELECTION_MODEL (self->selection);
  GtkBitset *old_selection = gtk_selection_model_get_selection (sel);
  GHashTable *selected_files = NULL;

  if (old_selection != NULL && !gtk_bitset_is_empty (old_selection))
    {
      selected_files = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                              g_object_unref, NULL);
      GtkBitsetIter iter;
      guint value;
      if (gtk_bitset_iter_init_first (&iter, old_selection, &value))
        {
          do
            {
              DirEntry *e =
                directory_model_get_entry_at (self, value);
              if (e != NULL && !dir_entry_is_parent (e))
                g_hash_table_add (selected_files, g_object_ref (dir_entry_get_file (e)));
            }
          while (gtk_bitset_iter_next (&iter, &value));
        }
    }

  g_autoptr(GHashTable) tags = file_tags_read ();
  if (g_hash_table_size (tags))
    for (guint i = 0; i < entries->len; i++)
      set_tag (g_ptr_array_index (entries, i), tags);

  self->git_visible = FALSE;
  g_list_store_splice (self->entries, 0,
                       g_list_model_get_n_items (G_LIST_MODEL (self->entries)),
                       entries->pdata, entries->len);

  if (selected_files != NULL)
    {
      /* Replace the selection across all positions in the new listing. */
      g_autoptr(GtkBitset) new_selection = gtk_bitset_new_empty ();
      guint n_display = g_list_model_get_n_items (self->display_model);
      g_autoptr(GtkBitset) mask = gtk_bitset_new_range (0, n_display);
      for (guint i = 0; i < n_display; i++)
        {
          DirEntry *e =
            DIR_ENTRY (g_list_model_get_item (self->display_model, i));
          if (!dir_entry_is_parent (e) &&
              g_hash_table_contains (selected_files, dir_entry_get_file (e)))
            gtk_bitset_add (new_selection, i);
          g_object_unref (e);
        }
      gtk_selection_model_set_selection (sel, new_selection, mask);
      g_hash_table_unref (selected_files);
    }

  /* get_selection() handed out a fresh reference (gtk_bitset_unref,
     not g_object_unref — this build refcounts GtkBitset itself). */
  if (old_selection != NULL)
    gtk_bitset_unref (old_selection);

  g_clear_pointer (&self->error_message, g_free);
  start_git_scan (self);
  if (load->unavailable)
    self->error_message = g_strdup_printf ("%u unavailable", load->unavailable);

  g_signal_emit (self, dir_model_signals[LOADED], 0);
}

static void
directory_model_start_load (DirectoryModel *self)
{
  g_return_if_fail (DIR_IS_MODEL (self));
  g_return_if_fail (self->location != NULL);

  stop_git_scan (self);
  /* Supersede any in-flight load; its callback will notice the stale
     generation number and do nothing. */
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  self->load_generation++;
  self->loading = TRUE;
  self->checking_mtime = FALSE;
  self->cancellable = g_cancellable_new ();

  DirectoryLoad *load = g_new0 (DirectoryLoad, 1);
  load->location = g_object_ref (self->location);
  load->generation = self->load_generation;
  load->mtime = -1;
  load->show_hidden = self->show_hidden;
  load->results = self->results ? g_ptr_array_ref (self->results) : NULL;
  load->groups = self->groups ? g_array_ref (self->groups) : NULL;
  g_autoptr(GTask) task = g_task_new (self, self->cancellable,
                                      on_enumerate_ready, NULL);
  g_task_set_task_data (task, load, directory_load_free);
  g_task_run_in_thread (task, self->results ? enumerate_results : enumerate_directory);
}

static gboolean
on_refresh_timer (gpointer user_data)
{
  DirectoryModel *self = DIR_MODEL (user_data);
  directory_model_refresh (self);
  if (self->git_enabled && g_get_monotonic_time () >= self->next_git_scan)
    start_git_scan (self);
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

  stop_git_scan (self);
  if (self->refresh_source != 0)
    g_source_remove (self->refresh_source);
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);

  g_clear_object (&self->location);
  g_clear_pointer (&self->results, g_ptr_array_unref);
  g_clear_pointer (&self->groups, g_array_unref);
  g_clear_object (&self->entries);
  g_clear_object (&self->filter_model);
  g_clear_object (&self->sort_model);
  g_clear_object (&self->field_sorter);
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
  self->sort_model =
    gtk_sort_list_model_new (G_LIST_MODEL (g_object_ref (self->filter_model)), NULL);
  sorter = directory_model_new_sorter (DIR_SORT_NAME);
  directory_model_attach_sorter (self, sorter);
  g_object_unref (sorter);

  /* gtk_multi_selection_new() consumes the model reference. */
  self->selection =
    gtk_multi_selection_new (G_LIST_MODEL (g_object_ref (self->sort_model)));

  self->display_model = G_LIST_MODEL (self->sort_model);
  self->last_mtime = -1;
  self->show_hidden = commander_config_get_show_hidden ();
  GSettings *settings = commander_config_settings_for ("file-tags");
  if (settings)
    g_signal_connect_object (settings, "changed::file-tags", G_CALLBACK (tags_changed), self, 0);
  settings = commander_config_settings_for ("git-status");
  if (settings)
    {
      self->git_enabled = g_settings_get_boolean (settings, "git-status");
      g_signal_connect_object (settings, "changed::git-status", G_CALLBACK (git_changed), self, 0);
    }
  self->refresh_source =
    g_timeout_add_seconds (2, on_refresh_timer, self);
}

DirectoryModel *
directory_model_new (void)
{
  return g_object_new (DIR_TYPE_MODEL, NULL);
}

static void
set_listing (DirectoryModel *self, GFile *location, GPtrArray *results, GArray *groups)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  if (!results && !self->results && location == self->location)
    return;

  g_clear_pointer (&self->results, g_ptr_array_unref);
  g_clear_pointer (&self->groups, g_array_unref);
  self->results = results ? g_ptr_array_ref (results) : NULL;
  self->groups = groups ? g_array_ref (groups) : NULL;
  g_set_object (&self->location, location);
  g_object_notify_by_pspec (G_OBJECT (self), dir_model_params[PROP_LOCATION]);

  directory_model_clear (self);

  if (self->location != NULL)
    directory_model_start_load (self);
  else
    {
      if (self->cancellable != NULL)
        g_cancellable_cancel (self->cancellable);
      g_clear_object (&self->cancellable);
      self->load_generation++;
      self->loading = FALSE;
      self->checking_mtime = FALSE;
      self->last_mtime = -1;
      g_signal_emit (self, dir_model_signals[LOADED], 0);
    }
}

void
directory_model_set_location (DirectoryModel *self, GFile *location)
{
  set_listing (self, location, NULL, NULL);
}

void
directory_model_set_results (DirectoryModel *self, GFile *root, GPtrArray *files, GArray *groups)
{
  g_return_if_fail (G_IS_FILE (root) && files && (!groups || groups->len == files->len));
  set_listing (self, root, files, groups);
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

gboolean
directory_model_location_missing (DirectoryModel *self)
{
  return self->error_message && self->location_missing;
}

void
directory_model_refresh (DirectoryModel *self)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  /* The search root's mtime says nothing about other folders. Recheck
   * the snapshot on activation, explicit reload and file mutations. */
  if (self->results || self->location == NULL || self->loading || self->checking_mtime)
    return;

  self->checking_mtime = TRUE;
  MtimeCheck *check = g_new (MtimeCheck, 1);
  *check = (MtimeCheck) { g_object_ref (self), self->load_generation };
  g_file_query_info_async (self->location,
                           MTIME_ATTRIBUTES,
                           G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT_IDLE,
                           NULL,
                           on_dir_mtime_ready,
                           check);
}

/* Returns a borrowed pointer; the caller must not unref. */
GtkSorter *
directory_model_get_sorter (DirectoryModel *self)
{
  g_return_val_if_fail (DIR_IS_MODEL (self), NULL);
  return self->field_sorter;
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

  directory_model_attach_sorter (self, GTK_SORTER (sorter));
  g_object_unref (sorter);
}

void
directory_model_attach_sorter (DirectoryModel *self, GtkSorter *sorter)
{
  g_return_if_fail (DIR_IS_MODEL (self));
  g_return_if_fail (GTK_IS_SORTER (sorter));

  if (!g_set_object (&self->field_sorter, sorter))
    return;
  g_autoptr(GtkMultiSorter) grouped = gtk_multi_sorter_new ();
  gtk_multi_sorter_append (grouped, GTK_SORTER (gtk_custom_sorter_new (group_ordering, NULL, NULL)));
  gtk_multi_sorter_append (grouped, g_object_ref (sorter));
  gtk_sort_list_model_set_sorter (self->sort_model, GTK_SORTER (grouped));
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

  /* Keep the same-folder snapshot until reload restores each still-visible
   * selection by full path, just as on manual refresh. */
  if (self->location != NULL)
    directory_model_start_load (self);
}

void
directory_model_set_filter (DirectoryModel *self, const char *text)
{
  g_return_if_fail (DIR_IS_MODEL (self));

  /* NULL/empty clears the filter. Verified empirically (ASan probe):
     set_filter() keeps its own reference, so drop ours — otherwise
     one GtkCustomFilter leaks per keystroke. */
  GtkFilter *filter = NULL;
  self->tag_filter = text && !g_ascii_strncasecmp (text, "tag:", 4);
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
