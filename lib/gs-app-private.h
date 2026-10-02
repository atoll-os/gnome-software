/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2016 Richard Hughes <richard@hughsie.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "gs-app.h"
#include "gs-app-record.h"
#include "gs-plugin-types.h"

G_BEGIN_DECLS

guint		 gs_app_state_clock_tick	(void);

void		 gs_app_set_priority		(GsApp		*app,
						 guint		 priority);
guint		 gs_app_get_priority		(GsApp		*app);
void		 gs_app_set_unique_id		(GsApp		*app,
						 const gchar	*unique_id);
GRefString	*gs_app_dup_key			(GsApp		*app);
void		 gs_app_remove_addon		(GsApp		*app,
						 GsApp		*addon);
gint		 gs_app_compare_priority	(GsApp		*app1,
						 GsApp		*app2);
void		 gs_app_set_icons_state		(GsApp		*app,
						 GsAppIconsState icons_state);
void		 gs_app_add_provided_items	(GsApp		*app,
						 AsProvidedKind	 kind,
						 GPtrArray	*items);

/* Learns what an operation does to an app (ARCHITECTURE.md, 7.3); called on
 * the thread running the operation, without the app's lock held. */
typedef void (*GsOperationObserverFunc)	(GsApp		*app,
					 GsAppState	 state,
					 guint		 progress,
					 gboolean	 allow_cancel,
					 gpointer	 user_data);

guint		 gs_app_add_operation_observer	(GsApp			*app,
						 GsOperationObserverFunc func,
						 gpointer		 user_data,
						 GDestroyNotify		 user_data_free);
void		 gs_app_remove_operation_observer
						(GsApp			*app,
						 guint			 id);
GsAppQuirk	 gs_app_get_quirks		(GsApp		*app);
GsAppFacts	*gs_app_snapshot_facts		(GsApp		*app,
						 GsPluginRefineRequireFlags have,
						 const GsGens	*gens,
						 GsProvenance	 provenance,
						 gboolean	 with_meta);

G_END_DECLS
