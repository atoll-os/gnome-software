/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>
#include <glib-object.h>

G_BEGIN_DECLS

#define GS_TYPE_PLUGIN_SHELL_EXTENSIONS (gs_plugin_shell_extensions_get_type ())

G_DECLARE_FINAL_TYPE (GsPluginShellExtensions, gs_plugin_shell_extensions, GS, PLUGIN_SHELL_EXTENSIONS, GsPlugin)

G_END_DECLS
