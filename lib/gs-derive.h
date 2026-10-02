/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

#include "gs-app-record.h"
#include "gs-job-record.h"
#include "gs-state.h"

G_BEGIN_DECLS

/*
 * Derived values (ARCHITECTURE.md, 8.4): what an app shows is a pure
 * function of its record and the operation its active job runs on it.
 * Nothing stores a transient state, so nothing can be left in one.
 */

/* What an app offers, as a bitfield. */
typedef enum {
	GS_APP_ACTIONS_NONE		= 0,
	GS_APP_ACTIONS_INSTALL		= 1 << 0,
	GS_APP_ACTIONS_UPDATE		= 1 << 1,
	GS_APP_ACTIONS_REMOVE		= 1 << 2,
	GS_APP_ACTIONS_CANCEL		= 1 << 3,	/* an operation runs or waits */
	GS_APP_ACTIONS_CANCEL_SENSITIVE	= 1 << 4,	/* and it can still be cancelled */
	GS_APP_ACTIONS_PENDING		= 1 << 5,	/* the operation waits for another one or the network */
} GsAppActions;

GsAppState	 gs_compute_state	(const GsAppRecord	*record,
					 const GsJobRecord	*job,
					 const GsOpState	*op);
guint		 gs_compute_progress	(const GsJobRecord	*job,
					 const GsOpState	*op);
GsAppActions	 gs_compute_actions	(const GsAppRecord	*record,
					 const GsJobRecord	*job,
					 const GsOpState	*op);

/* What the details page shows (gs_compute_details_view()) */
typedef enum {
	GS_DETAILS_VIEW_LOADING,	/* the spinner */
	GS_DETAILS_VIEW_READY,		/* the app */
	GS_DETAILS_VIEW_FAILED,		/* that it cannot show the app */
} GsDetailsView;

GsDetailsView	 gs_compute_details_view	(AsComponentKind	 kind,
						 GsAppState		 state,
						 gboolean		 parental_filter,
						 GsNeedStatus		 fast);

G_END_DECLS
