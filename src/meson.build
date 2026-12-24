commander_sources = files(
  'main.c',
  'config.c',
  'directory-model.c',
  'panel.c',
  'operations.c',
  'mass-rename.c',
  'dialogs.c',
  'settings-dialog.c',
  'viewer.c',
  'window.c',
)

commander = executable('commander',
  commander_sources,
  dependencies: [dep_gtk4, dep_libadwaita, dep_vte, dep_gtksourceview],
  install: true,
)