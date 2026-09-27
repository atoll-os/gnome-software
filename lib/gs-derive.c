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
