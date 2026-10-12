gdbus_codegen = find_program('gdbus-codegen')
shell_extensions_iface_h = custom_target(
  'gs-shell-extensions-iface.h',
  input: ['org.gnome.Shell.Extensions.xml'],
  output: ['gs-shell-extensions-iface.h'],
  command: [gdbus_codegen,
            '--interface-info-header',
            '--output', '@OUTPUT@',
            '@INPUT@'],
)
shell_extensions_iface_c = custom_target(
  'gs-shell-extensions-iface.c',
  input: ['org.gnome.Shell.Extensions.xml'],
  output: ['gs-shell-extensions-iface.c'],
  command: [gdbus_codegen,
            '--interface-info-body',
            '--output', '@OUTPUT@',
            '@INPUT@'],
)

# GNOME Shell's schema stands in with the keys the plugin reads; gs_test_init()
# looks for compiled schemas in the test's build directory first
shell_schema = custom_target(
  'shell-extensions-test-schemas',
  input: ['org.gnome.shell.gschema.xml'],
  output: ['gschemas.compiled'],
  command: [find_program('glib-compile-schemas'),
            '--strict',
            '--targetdir', meson.current_build_dir(),
            meson.current_source_dir()],
)

subdir('stock')

test_env = environment()
test_env.set('G_TEST_SRCDIR', meson.current_source_dir())
test_env.set('G_TEST_BUILDDIR', meson.current_build_dir())

test_env_stock = environment()
test_env_stock.set('G_TEST_SRCDIR', meson.current_source_dir())
test_env_stock.set('G_TEST_BUILDDIR', meson.current_build_dir() / 'stock')

exe = executable('shell-extensions',
  sources : [
    'shell-extensions.c',
    '../gs-shell-extension-index.c',
    '../gs-shell-extension-package.c',
    shell_extensions_iface_c,
    shell_extensions_iface_h,
  ],
  include_directories : include_directories('..'),
  c_args : [
    '-DLOCALPLUGINDIR="' + meson.current_build_dir() + '/../"',
    '-DG_LOG_DOMAIN="shell-extensions"',
  ],
  dependencies : [plugin_libs, libglib_testing, gnutls],
)

test('shell-extensions', exe,
  protocol: 'tap',
  env: test_env,
  timeout: 60,
  depends: [compiled_schemas, shell_schema, gs_plugin_shell_extensions],
  suite: ['plugins', 'shell-extensions'],
)

# the same test against a stock GNOME Shell
test('shell-extensions-stock', exe,
  protocol: 'tap',
  env: test_env_stock,
  timeout: 60,
  depends: [shell_schema_stock, gs_plugin_shell_extensions],
  suite: ['plugins', 'shell-extensions'],
)
