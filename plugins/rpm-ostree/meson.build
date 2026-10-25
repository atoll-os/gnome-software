cargs = ['-DG_LOG_DOMAIN="GsPluginRpmOstree"']

rpmostree_generated = gnome.gdbus_codegen(
  'gs-rpmostree-generated',
  'org.projectatomic.rpmostree1.xml',
  interface_prefix : 'org.projectatomic.rpmostree1',
  namespace : 'GsRPMOSTree',
  extra_args : [ '--glib-min-required=' + glib.version() ],
)

rpm_ostree_sources = [
  'gs-plugin-rpm-ostree.c',
  'gs-rpm-ostree-utils.c',
]
rpm_ostree_deps = [ plugin_libs ]
rpm_ostree_rpath = ''
if get_option('rpm_ostree_libs')
  cargs += ['-DHAVE_RPM_OSTREE_LIBS']
  rpm_ostree_deps += [ ostree, rpm, rpm_ostree ]
  rpm_ostree_rpath = join_paths(rpm_ostree.get_variable('libdir'), 'rpm-ostree')
else
  rpm_ostree_sources += [ 'gs-rpm-ostree-host.c' ]

  # run on the host by the plugin in a Flatpak, so only the C library
  executable(
    'gnome-software-host-relay',
    sources : 'gs-host-socket-relay.c',
    install : true,
    install_dir : get_option('libexecdir'),
  )
endif

gs_plugin_rpm_ostree = shared_module(
  'gs_plugin_rpm-ostree',
  rpmostree_generated,
  sources : rpm_ostree_sources,
  install : true,
  install_dir: plugin_dir,
  install_rpath: rpm_ostree_rpath,
  c_args : cargs,
  dependencies : rpm_ostree_deps,
)

subdir('tests')
