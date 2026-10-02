/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-derive.h"

static GsAppState
state_for_op_type (GsOpType type)
{
	switch (type) {
	case GS_OP_TYPE_REMOVE:
		return GS_APP_STATE_REMOVING;
	case GS_OP_TYPE_DOWNLOAD:
		return GS_APP_STATE_DOWNLOADING;
	case GS_OP_TYPE_INSTALL:
	default:
		return GS_APP_STATE_INSTALLING;
	}
}

/* Whether the app shows @op of @job (gs_job_record_op_shows()): an
 * operation still to come or in progress; one which waits for the lookup of
 * an uninstalled app's presence, so the app keeps showing the uninstall
 * until the lookup lands (R7); and an uninstall until its job ended. */
static gboolean
op_shows (const GsJobRecord *job,
	  const GsOpState   *op)
{
	return job != NULL && gs_job_record_op_shows (job, op);
}

/**
 * gs_compute_state:
 * @record: (nullable): the app's record
 * @job: (nullable): the active job of the app
 * @op: (nullable): the job's operation on the app
 *
 * Returns: the state the app shows
 */
GsAppState
gs_compute_state (const GsAppRecord *record,
		  const GsJobRecord *job,
		  const GsOpState   *op)
{
	if (op_shows (job, op)) {
		if (job->status == GS_JOB_QUEUED_OFFLINE)
			return GS_APP_STATE_QUEUED_FOR_INSTALL;
		/* an upgrade whose install is prepared is pending until the
		 * reboot, whatever the plugin does meanwhile */
		if (job->kind == GS_JOB_KIND_UPGRADE_TRIGGER)
			return GS_APP_STATE_PENDING_INSTALL;
		return state_for_op_type (op->type);
	}

	if (record == NULL || record->install == NULL)
		return GS_APP_STATE_UNKNOWN;
	return record->install->presence;
}

/**
 * gs_compute_progress:
 * @job: (nullable): the active job of the app
 * @op: (nullable): the job's operation on the app
 *
 * Returns: the progress the app shows, 0–100 or %GS_OP_PROGRESS_UNKNOWN
 */
guint
gs_compute_progress (const GsJobRecord *job,
		     const GsOpState   *op)
{
	if (!op_shows (job, op) || op->status != GS_OP_RUNNING)
		return GS_OP_PROGRESS_UNKNOWN;
	return op->progress;
}

/**
 * gs_compute_actions:
 * @record: (nullable): the app's record
 * @job: (nullable): the active job of the app
 * @op: (nullable): the job's operation on the app
 *
 * Returns: what the app offers
 */
GsAppActions
gs_compute_actions (const GsAppRecord *record,
		    const GsJobRecord *job,
		    const GsOpState   *op)
{
	GsAppActions actions = GS_APP_ACTIONS_CANCEL;

	if (op_shows (job, op)) {
		if (job->status == GS_JOB_QUEUED_OFFLINE ||
		    job->status == GS_JOB_WAITING ||
		    op->status == GS_OP_PENDING)
			actions |= GS_APP_ACTIONS_PENDING;
		/* an operation which is done but waits for the lookup of its
		 * app keeps Cancel as it was: greying it out for that moment
		 * would only flicker, and cancelling a finished job does
		 * nothing */
		if (job->status != GS_JOB_CANCELLING && op->allow_cancel)
			actions |= GS_APP_ACTIONS_CANCEL_SENSITIVE;
		return actions;
	}

	switch (gs_compute_state (record, NULL, NULL)) {
	case GS_APP_STATE_AVAILABLE:
	case GS_APP_STATE_AVAILABLE_LOCAL:
		return GS_APP_ACTIONS_INSTALL;
	case GS_APP_STATE_INSTALLED:
		return GS_APP_ACTIONS_REMOVE;
	case GS_APP_STATE_UPDATABLE:
	case GS_APP_STATE_UPDATABLE_LIVE:
		return GS_APP_ACTIONS_UPDATE | GS_APP_ACTIONS_REMOVE;
	default:
		return GS_APP_ACTIONS_NONE;
	}
}

/**
 * gs_compute_details_view:
 * @kind: the kind of the app shown
 * @state: the state it shows
 * @parental_filter: whether it has %GS_APP_QUIRK_PARENTAL_FILTER
 * @fast: the status of the fields the details page shows it with
 *
 * What the details page shows of an app (ARCHITECTURE.md, 9.5): the spinner
 * until the fields it needs first are settled, then the app, or that it
 * cannot show it. It cannot when the plugins could not say what the app
 * is, and it does not when the app is not installed and not suitable for
 * the user: a parent could have decided that an installed app *is*
 * suitable for their child, despite its age rating, and one which is not
 * looks as if it does not exist, to not tantalise the child. A refine of
 * the fields which failed shows the app as well, from what is known.
 *
 * Returns: the view to show
 */
GsDetailsView
gs_compute_details_view (AsComponentKind kind,
			 GsAppState      state,
			 gboolean        parental_filter,
			 GsNeedStatus    fast)
{
	gboolean installed;

	if (fast == GS_NEED_STATUS_NEVER || fast == GS_NEED_STATUS_LOADING)
		return GS_DETAILS_VIEW_LOADING;
	if (kind == AS_COMPONENT_KIND_UNKNOWN || state == GS_APP_STATE_UNKNOWN)
		return GS_DETAILS_VIEW_FAILED;

	/* as gs_app_is_installed() */
	installed = state == GS_APP_STATE_INSTALLED ||
		    state == GS_APP_STATE_UPDATABLE ||
		    state == GS_APP_STATE_UPDATABLE_LIVE ||
		    state == GS_APP_STATE_REMOVING;
	if (!installed && parental_filter)
		return GS_DETAILS_VIEW_FAILED;
	return GS_DETAILS_VIEW_READY;
}
