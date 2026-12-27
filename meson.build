project('commander', 'c',
  version: '1.1.0',
  license: 'GPL-3.0-or-later',
  meson_version: '>= 1.0',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
  ])

gnome = import('gnome')
add_project_arguments('-DPROJECT_VERSION="' + meson.project_version() + '"', language: 'c')

dep_gtk4 = dependency('gtk4', version: '>= 4.22')
dep_libadwaita = dependency('libadwaita-1', version: '>= 1.5')
dep_vte = dependency('vte-2.91-gtk4', version: '>= 0.60')
# Viewer syntax highlighting (F3). The library ships here; its language
# data may not (see viewer.c, which borrows GSV4's specs when needed).
dep_gtksourceview = dependency('gtksourceview-5', version: '>= 5.4')

commander_deps = [
  dep_gtk4, dep_libadwaita, dep_vte, dep_gtksourceview,
  dependency('libarchive'),
  dependency('libexif'),
  dependency('libgit2', version: '>= 1.5'),
  dependency('libpcre2-8'),
  dependency('json-glib-1.0', version: '>= 1.10'),
  dependency('poppler-glib'),
  dependency('md4c'),
]

subdir('src')
subdir('data')
subdir('tests')
