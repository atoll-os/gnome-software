# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 The Atoll authors

test_env = environment()
test_env.set('G_TEST_SRCDIR', meson.current_source_dir())
test_env.set('G_TEST_BUILDDIR', meson.current_build_dir())

exe = executable('atoll-updates', 'atoll-updates.c',
  c_args: [
    '-DLOCALPLUGINDIR="' + meson.current_build_dir() + '/../"',
    '-DLOCALPLUGINDIR_CORE="' + meson.current_build_dir() + '/../../core"',
    '-DTESTDATADIR="' + join_paths(meson.project_source_root(), 'data') + '"',
  ],
  cpp_args: ['-DG_LOG_DOMAIN="atoll-updates"'],
  dependencies: plugin_libs,
  install_dir: installed_tests_execdir,
  install_tag: 'tests',
  install: installed_tests_enabled,
  install_rpath: gs_private_libdir,
)

test('atoll-updates', exe,
  protocol: 'tap',
  env: test_env,
  timeout: 60,
  depends: [compiled_schemas, gs_plugin_atoll_updates],
  suite: ['plugins', 'atoll-updates'],
)
