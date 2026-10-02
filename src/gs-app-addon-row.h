/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2012 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2015 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <adwaita.h>

#include "gnome-software-private.h"
#include "gs-store.h"

#ifdef ENABLE_UI_TRACE
#include <json-glib/json-glib.h>
#endif

G_BEGIN_DECLS

#define GS_TYPE_APP_ADDON_ROW (gs_app_addon_row_get_type ())

G_DECLARE_FINAL_TYPE (GsAppAddonRow, gs_app_addon_row, GS, APP_ADDON_ROW, AdwActionRow)

GtkWidget	*gs_app_addon_row_new			(GsApp		*app);
void		 gs_app_addon_row_refresh		(GsAppAddonRow	*row);
void		 gs_app_addon_row_activate		(GsAppAddonRow	*row);
GsApp		*gs_app_addon_row_get_addon		(GsAppAddonRow	*row);
void		 gs_app_addon_row_set_store		(GsAppAddonRow	*row,
							 GsStore	*store);

#ifdef ENABLE_UI_TRACE
void		 gs_app_addon_row_describe_ui		(GsAppAddonRow	*row,
							 JsonBuilder	*builder);
gboolean	 gs_app_addon_row_click_ui		(GsAppAddonRow	*row);
#endif

G_END_DECLS
