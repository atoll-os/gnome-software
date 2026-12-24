# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 The Atoll authors

gs_plugin_atoll_updates = shared_module(
  'gs_plugin_atoll-updates',
  sources : 'gs-plugin-atoll-updates.c',
  install : true,
  install_dir: plugin_dir,
  c_args : ['-DG_LOG_DOMAIN="GsPluginAtollUpdates"'],
  dependencies : plugin_libs,
)

if get_option('tests')
  subdir('tests')
endif
