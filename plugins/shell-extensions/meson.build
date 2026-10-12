cargs = ['-DG_LOG_DOMAIN="GsPluginShellExtensions"']

gnutls = dependency('gnutls', version : '>= 3.6.0')

gs_plugin_shell_extensions = shared_module(
  'gs_plugin_shell_extensions',
  sources : [
    'gs-plugin-shell-extensions.c',
    'gs-shell-extension-index.c',
    'gs-shell-extension-package.c',
  ],
  install : true,
  install_dir: plugin_dir,
  c_args : cargs,
  dependencies : [plugin_libs, gnutls],
  link_with : [
    libgnomesoftware,
  ],
)

subdir('tests')
