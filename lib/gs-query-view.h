/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib-object.h>

#include "gs-app-query.h"
#include "gs-result-model.h"
#include "gs-state.h"
#include "gs-store.h"

G_BEGIN_DECLS

/*
 * A view of one stored result set (ARCHITECTURE.md, 9.1 and 9.5): the
 * query a page shows, watched in the store while the view is active. It
 * does what every page did by hand: it watches a new query before it
 * unwatches the old one, so a result watched again keeps a watcher; it
 * follows the commits which replace its result set; and, if it was given
 * a model, it changes the model's keys to the result's by a keyed diff.
 *
 * A view without a model is for a page which shows the keys otherwise,
 * such as split into sections: it reads gs_query_view_get_result() when
 * the view emits #GsQueryView::changed.
 */

#define GS_TYPE_QUERY_VIEW (gs_query_view_get_type ())

G_DECLARE_FINAL_TYPE (GsQueryView, gs_query_view, GS, QUERY_VIEW, GObject)

GsQueryView		*gs_query_view_new		(GsStore		*store,
							 GsResultModel		*model,
							 GsQueryPriority	 priority);
gboolean		 gs_query_view_set_query	(GsQueryView		*self,
							 GsAppQuery		*query,
							 GsPluginListAppsFlags	 flags,
							 GsAppListSortFunc	 presort_func,
							 gpointer		 presort_data);
GsAppQuery		*gs_query_view_get_query	(GsQueryView		*self);
const gchar		*gs_query_view_get_key		(GsQueryView		*self);
void			 gs_query_view_set_active	(GsQueryView		*self,
							 gboolean		 active);
gboolean		 gs_query_view_get_active	(GsQueryView		*self);
void			 gs_query_view_set_priority	(GsQueryView		*self,
							 GsQueryPriority	 priority);
GsQueryPriority		 gs_query_view_get_priority	(GsQueryView		*self);
GsResultModel		*gs_query_view_get_model	(GsQueryView		*self);
const GsResultSet	*gs_query_view_get_result	(GsQueryView		*self);
GsResultStatus		 gs_query_view_get_status	(GsQueryView		*self);

G_END_DECLS
