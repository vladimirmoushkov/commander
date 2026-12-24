project('commander', 'c',
  version: '1.0.0',
  license: 'GPL-3.0-or-later',
  meson_version: '>= 1.0',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
  ])

gnome = import('gnome')

dep_gtk4 = dependency('gtk4', version: '>= 4.12')
dep_libadwaita = dependency('libadwaita-1', version: '>= 1.5')
dep_vte = dependency('vte-2.91-gtk4', version: '>= 0.60')
# Viewer syntax highlighting (F3). The library ships here; its language
# data may not (see viewer.c, which borrows GSV4's specs when needed).
dep_gtksourceview = dependency('gtksourceview-5', version: '>= 5.0')

subdir('src')
subdir('data')