cargs = ['-DG_LOG_DOMAIN="GsPluginDummy"']

gs_plugin_dummy = shared_module(
  'gs_plugin_dummy',
  sources : 'gs-plugin-dummy.c',
  install : true,
  install_dir: plugin_dir,
  c_args : cargs,
  dependencies : [plugin_libs],
)

# The fake backend of the flow tests in tests/flows; it disables itself
# unless GS_TEST_DUMMY_CATALOG is set
shared_module(
  'gs_plugin_dummy-catalog',
  sources : 'gs-plugin-dummy-catalog.c',
  install : true,
  install_dir: plugin_dir,
  c_args : ['-DG_LOG_DOMAIN="GsPluginDummyCatalog"'],
  dependencies : [plugin_libs],
)

subdir('tests')
