/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

gboolean	 gs_background_service_is_supported	(void);
gboolean	 gs_background_service_is_installed	(void);
gboolean	 gs_background_service_redirect_activation (void);

void		 gs_background_service_install_async	(GDBusConnection	*connection,
							 const gchar		*activation_token,
							 GCancellable		*cancellable,
							 GAsyncReadyCallback	 callback,
							 gpointer		 user_data);
gboolean	 gs_background_service_install_finish	(GAsyncResult		*result,
							 GError			**error);
gboolean	 gs_background_service_uninstall	(GDBusConnection	*connection,
							 GError			**error);

void		 gs_background_service_take_over	(GtkWidget		*parent);

G_END_DECLS
