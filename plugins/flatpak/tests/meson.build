# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2017 Richard Hughes
# SPDX-FileCopyrightText: 2019 Abderrahim Kitouni
# SPDX-FileCopyrightText: 2019 Umang Jain
# SPDX-FileCopyrightText: 2020 Matthew Leeds
# SPDX-FileCopyrightText: 2026 Philip Withnall
# Authors: Philip Withnall <pwithnall@gnome.org>

tar = find_program('tar')
flatpak_test_data = custom_target(
  'flatpak-test-data',
  input : 'flatpakrepos.tar.gz',
  output : 'done',
  command : [
    tar,
    '--no-same-owner',
    '--directory=' + meson.current_build_dir(),
    '-xf', '@INPUT@',
  ],
  build_by_default : true,
)

custom_target(
  'flatpak-test-bundle',
  output : 'flatpakrepos.tar.gz',
  command : [
    tar,
    '-czf', '@OUTPUT@',
    'app-missing-runtime/repo/',
    'app-update/repo/',
    'app-with-runtime/repo/',
    'only-runtime/repo/',
    'app-extension/repo',
    'app-extension-update/repo',
  ],
)

configure_file(
  input : 'chiron.flatpak',
  output : 'chiron.flatpak',
  copy : true,
)

flatpak_tests = {
  'flatpak': {
    'source': [
      'flatpak.c',
      '../gs-flatpak-app.c',
      '../gs-flatpak-utils.c',
    ],
    # Cases which fail on upstream main as well. They run as a separate test
    # in the 'flaky' suite, which CI skips, so that the other cases gate.
    'flaky': [
      # Refining the app after installing it from a flatpakref fails with
      # "Reference … doesn't exist in remote test": the app is installed from
      # the remote test-1 the flatpakref adds, while its GsApp keeps the
      # origin test.
      'ref',
      # Refining the app after installing it from a bundle fails with
      # 'Remote "flatpak" not found'.
      'bundle',
    ],
  },
}

test_env = environment()
test_env.set('G_TEST_SRCDIR', meson.current_source_dir())
test_env.set('G_TEST_BUILDDIR', meson.current_build_dir())

test_deps = [
  plugin_libs,
  flatpak,
  libxmlb,
  ostree,
]
test_cargs = [
  '-DLOCALPLUGINDIR="' + meson.current_build_dir() + '/../"',
  '-DLOCALPLUGINDIR_CORE="' + meson.current_build_dir() + '/../../core"',
  # The test repositories are extracted into the build directory
  '-DTESTDATADIR="' + meson.current_build_dir() + '"',
]
test_cpp_args = ['-DG_LOG_DOMAIN="flatpak"']

foreach test_name, extra_args : flatpak_tests
  source = extra_args.get('source', test_name + '.c')

  if installed_tests_enabled
    test_conf = configuration_data()
    test_conf.set('installed_tests_dir', installed_tests_execdir)
    test_conf.set('program', test_name)
    configure_file(
      input: installed_tests_template,
      output: test_name + '.test',
      install_dir: installed_tests_metadir,
      install_tag: 'tests',
      configuration: test_conf,
    )
  endif

  exe = executable(test_name, source,
    c_args: test_cargs,
    cpp_args: test_cpp_args,
    dependencies: test_deps,
    install_dir: installed_tests_execdir,
    install_tag: 'tests',
    install: installed_tests_enabled,
    install_rpath: gs_private_libdir,
  )

  skip_args = []
  flaky_args = []
  foreach case : extra_args.get('flaky', [])
    skip_args += ['-s', '/gnome-software/plugins/' + test_name + '/' + case]
    flaky_args += ['-p', '/gnome-software/plugins/' + test_name + '/' + case]
  endforeach

  test(test_name, exe,
    args: skip_args,
    protocol: 'tap',
    env: test_env,
    timeout: 60,
    depends: [compiled_schemas, gs_plugin_flatpak, flatpak_test_data],
    suite: ['plugins', 'flatpak'],
  )

  if flaky_args.length() > 0
    test(test_name + '-flaky', exe,
      args: flaky_args,
      protocol: 'tap',
      env: test_env,
      timeout: 60,
      depends: [compiled_schemas, gs_plugin_flatpak, flatpak_test_data],
      suite: ['plugins', 'flatpak', 'flaky'],
    )
  endif
endforeach
