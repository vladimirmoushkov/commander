# GSettings schema: install the source file and a compiled catalogue,
# so GSettings finds the schema after `meson install` even without
# distro post-install hooks.
schema_source = 'moushkov.vladimir.commander.gschema.xml'

install_data(schema_source,
  install_dir: get_option('datadir') / 'glib-2.0/schemas')

glib_compile_schemas = find_program('glib-compile-schemas', required: true)

custom_target('compile-gschema',
  input: schema_source,
  output: 'gschemas.compiled',
  command: [glib_compile_schemas, '--targetdir', '@OUTDIR@',
            '@CURRENT_SOURCE_DIR@'],
  install: true,
  install_dir: get_option('datadir') / 'glib-2.0/schemas',
  build_by_default: true)

# Desktop entry and application icon.
install_data('moushkov.vladimir.commander.desktop',
  install_dir: get_option('datadir') / 'applications')

install_data('icons/hicolor/scalable/apps/moushkov.vladimir.commander.svg',
  install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
