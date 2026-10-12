# A stock GNOME Shell's schema, compiled with ours into a directory of its
# own: the test run with this directory as G_TEST_BUILDDIR sees no Shell
# extension repository setting
shell_schema_stock = custom_target(
  'shell-extensions-test-schemas-stock',
  input: ['org.gnome.shell.gschema.xml',
          meson.project_source_root() / 'data' / 'org.gnome.software.gschema.xml'],
  output: ['gschemas.compiled'],
  command: [find_program('glib-compile-schemas'),
            '--strict',
            '--targetdir', meson.current_build_dir(),
            '--schema-file', '@INPUT0@',
            '--schema-file', '@INPUT1@',
            meson.current_source_dir()],
)
