/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

gboolean	 gs_shell_extension_package_verify	(GBytes		 *package,
							 guint64	  size,
							 const gchar	 *sha256,
							 GError		**error);
gboolean	 gs_shell_extension_package_extract	(GBytes		 *package,
							 const gchar	 *uuid,
							 const gchar	 *shell_major,
							 const gchar	 *target_dir,
							 GError		**error);
gboolean	 gs_shell_extension_package_remove_dir	(const gchar	 *path,
							 GError		**error);

G_END_DECLS
