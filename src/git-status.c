#include "git-status.h"

#include <git2.h>
#include <stdlib.h>
#include <string.h>

typedef struct
{
  GHashTable *items;
  const char *prefix;
  GCancellable *cancel;
} Scan;

/* Aggregate changed descendants on their containing folder. Never use
 * display names here. The bytes in a Git path need not be UTF-8. */
static int
collect (const char *path, unsigned int flags, void *data)
{
  Scan *scan = data;
  if (g_cancellable_is_cancelled (scan->cancel))
    return -1;
  if (!g_str_has_prefix (path, scan->prefix))
    return 0;
  path += strlen (scan->prefix);
  if (!*path)
    return 0;
  const char *slash = strchr (path, '/');
  char *key = slash ? g_strndup (path, slash - path) : g_strdup (path);
  flags |= GPOINTER_TO_UINT (g_hash_table_lookup (scan->items, key));
  g_hash_table_replace (scan->items, key, GUINT_TO_POINTER (flags));
  return 0;
}

static const char *
describe (unsigned int flags)
{
  gboolean staged = flags & (GIT_STATUS_INDEX_NEW | GIT_STATUS_INDEX_MODIFIED |
                              GIT_STATUS_INDEX_DELETED | GIT_STATUS_INDEX_RENAMED |
                              GIT_STATUS_INDEX_TYPECHANGE);
  gboolean changed = flags & (GIT_STATUS_WT_MODIFIED | GIT_STATUS_WT_TYPECHANGE |
                               GIT_STATUS_WT_RENAMED | GIT_STATUS_WT_DELETED);
  if (flags & GIT_STATUS_CONFLICTED)
    return "Git conflict";
  if (flags & GIT_STATUS_WT_UNREADABLE)
    return "Git unreadable";
  if (staged && (changed || (flags & GIT_STATUS_WT_NEW)))
    return "Git staged + unstaged";
  if (staged)
    return "Git staged";
  if (changed)
    return "Git modified";
  if (flags & GIT_STATUS_WT_NEW)
    return "Git untracked";
  return "Git ignored";
}

GHashTable *
git_status_scan (GFile *folder, GCancellable *cancel)
{
  const char *path = g_file_peek_path (folder);
  if (!path || g_cancellable_is_cancelled (cancel))
    return NULL;

  /* Read the repository in process. No hooks, external filters, or
   * shell commands, and no GIT_STATUS_OPT_UPDATE_INDEX. */
  static gsize initialized;
  if (g_once_init_enter (&initialized))
    g_once_init_leave (&initialized, git_libgit2_init () > 0 ? 1 : 2);
  if (initialized != 1)
    return NULL;
  git_repository *repo = NULL;
  if (git_repository_open_ext (&repo, path, 0, NULL) < 0)
    return NULL;

  GHashTable *items = NULL;
  const char *root = git_repository_workdir (repo);
  g_autofree char *resolved = realpath (path, NULL);
  g_autofree char *base = resolved ? g_strconcat (resolved, "/", NULL) : NULL;
  if (root && base && g_str_has_prefix (base, root))
    {
      char *prefix = base + strlen (root);
      Scan scan = { g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL),
                    prefix, cancel };
      git_status_options options;
      git_status_options_init (&options, GIT_STATUS_OPTIONS_VERSION);
      options.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED | GIT_STATUS_OPT_INCLUDE_IGNORED |
                      GIT_STATUS_OPT_EXCLUDE_SUBMODULES | GIT_STATUS_OPT_INCLUDE_UNREADABLE |
                      GIT_STATUS_OPT_DISABLE_PATHSPEC_MATCH;
      if (*prefix)
        {
          options.pathspec.strings = &prefix;
          options.pathspec.count = 1;
          /* A collapsed untracked directory reports only its own name.
           * Descend within this pathspec to see the children. Avoid
           * walking ignored trees unless the user browsed into one. */
          options.flags |= GIT_STATUS_OPT_RECURSE_UNTRACKED_DIRS;
          int ignored = 0;
          if (!git_ignore_path_is_ignored (&ignored, repo, prefix) && ignored)
            options.flags |= GIT_STATUS_OPT_RECURSE_IGNORED_DIRS;
        }
      if (!g_cancellable_is_cancelled (cancel) &&
          git_status_foreach_ext (repo, &options, collect, &scan) == 0)
        {
          items = scan.items;
          GHashTableIter iter;
          gpointer value;
          g_hash_table_iter_init (&iter, items);
          while (g_hash_table_iter_next (&iter, NULL, &value))
            g_hash_table_iter_replace (&iter, (gpointer) describe (GPOINTER_TO_UINT (value)));
        }
      else
        g_hash_table_unref (scan.items);
    }
  git_repository_free (repo);
  return items;
}
