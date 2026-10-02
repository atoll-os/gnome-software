/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-job-record.h"

/**
 * gs_job_record_new:
 * @id: the job's ID
 * @kind: what it does
 * @status: its status
 * @source: the source it runs on, or 0
 * @keys: (element-type GRefString): the keys the user asked for
 *
 * Creates a job record with every operation pending. The record is
 * unpublished until the reducer puts it into a patch; only then is it
 * immutable.
 *
 * Returns: (transfer full): a new job record
 */
GsJobRecord *
gs_job_record_new (guint64      id,
		   GsJobKind    kind,
		   GsJobStatus  status,
		   guint        source,
		   GPtrArray   *keys)
{
	GsJobRecord *job = g_new0 (GsJobRecord, 1);

	g_atomic_ref_count_init (&job->ref_count);
	job->id = id;
	job->kind = kind;
	job->status = status;
	job->source = source;
	job->keys = g_ptr_array_new_full (keys->len, (GDestroyNotify) g_ref_string_release);
	job->ops = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
	for (guint i = 0; i < keys->len; i++) {
		GRefString *key = g_ptr_array_index (keys, i);
		GsOpState op = { GS_OP_PENDING, gs_op_type_for_job_kind (kind), GS_OP_PROGRESS_UNKNOWN, TRUE };

		g_ptr_array_add (job->keys, g_ref_string_acquire (key));
		gs_job_record_set_op (job, key, &op);
	}
	return job;
}

/**
 * gs_job_record_copy:
 * @job: a job record
 *
 * Returns: (transfer full): an unpublished copy of @job, to change and
 *   publish in its place
 */
GsJobRecord *
gs_job_record_copy (const GsJobRecord *job)
{
	GsJobRecord *copy = gs_job_record_new (job->id, job->kind, job->status, job->source, job->keys);
	GHashTableIter iter;
	gpointer key, op;

	copy->finished = job->finished;
	g_hash_table_iter_init (&iter, job->ops);
	while (g_hash_table_iter_next (&iter, &key, &op))
		gs_job_record_set_op (copy, key, op);
	return copy;
}

GsJobRecord *
gs_job_record_ref (GsJobRecord *job)
{
	g_atomic_ref_count_inc (&job->ref_count);
	return job;
}

void
gs_job_record_unref (GsJobRecord *job)
{
	if (!g_atomic_ref_count_dec (&job->ref_count))
		return;
	g_ptr_array_unref (job->keys);
	g_hash_table_unref (job->ops);
	g_free (job);
}

const GsOpState *
gs_job_record_get_op (const GsJobRecord *job,
		      GRefString        *key)
{
	return g_hash_table_lookup (job->ops, key);
}

/* Only on an unpublished record. The keys of @job->ops are borrowed from
 * @job->keys. */
void
gs_job_record_set_op (GsJobRecord     *job,
		      GRefString      *key,
		      const GsOpState *op)
{
	g_hash_table_replace (job->ops, key, g_memdup2 (op, sizeof (GsOpState)));
}

gboolean
gs_job_record_has_key (const GsJobRecord *job,
		       GRefString        *key)
{
	return g_hash_table_contains (job->ops, key);
}

/**
 * gs_job_record_op_shows:
 * @job: a job
 * @op: (nullable): its operation on an app
 *
 * Whether the app shows @op (ARCHITECTURE.md, 8.4): an operation which is
 * still to come or in progress, or done while the lookup of its app's
 * presence is on its way (R7). An uninstall which is done shows until its
 * job ends too: the plugin still removes what the app leaves behind, such
 * as its related refs, and prunes the repository, so the app is not gone
 * until then, and saying it is would hide the uninstall from the user.
 *
 * Returns: %TRUE if the app shows @op
 */
gboolean
gs_job_record_op_shows (const GsJobRecord *job,
			const GsOpState   *op)
{
	if (op == NULL)
		return FALSE;
	if (op->status == GS_OP_FAILED)
		return FALSE;
	if (op->status != GS_OP_DONE)
		return TRUE;
	return job->kind == GS_JOB_KIND_UNINSTALL && !job->finished;
}

/**
 * gs_job_record_op_is_done:
 * @op: an operation
 *
 * Returns: whether @op is done, whether or not its app's presence is known
 */
gboolean
gs_job_record_op_is_done (const GsOpState *op)
{
	return op->status == GS_OP_DONE || op->status == GS_OP_DONE_AWAITING_FACTS;
}

/* Whether nothing of @job is still to come: it finished, and no operation
 * waits for the lookup of its app's presence. */
gboolean
gs_job_record_is_settled (const GsJobRecord *job)
{
	GHashTableIter iter;
	gpointer op;

	if (!job->finished)
		return FALSE;
	g_hash_table_iter_init (&iter, job->ops);
	while (g_hash_table_iter_next (&iter, NULL, &op)) {
		if (((GsOpState *) op)->status == GS_OP_DONE_AWAITING_FACTS)
			return FALSE;
	}
	return TRUE;
}

GsOpType
gs_op_type_for_job_kind (GsJobKind kind)
{
	switch (kind) {
	case GS_JOB_KIND_UNINSTALL:
		return GS_OP_TYPE_REMOVE;
	case GS_JOB_KIND_UPGRADE_DOWNLOAD:
	case GS_JOB_KIND_UPDATE_DOWNLOAD:
		return GS_OP_TYPE_DOWNLOAD;
	case GS_JOB_KIND_INSTALL:
	case GS_JOB_KIND_UPDATE:
	case GS_JOB_KIND_UPGRADE_TRIGGER:
	default:
		return GS_OP_TYPE_INSTALL;
	}
}

/**
 * gs_job_kind_changes_installation:
 * @kind: a kind of job
 *
 * Whether a job of @kind changes what the installation holds, so that its
 * end changes the live results (ARCHITECTURE.md, 9.1). A download only
 * prepares a later change, and a distro upgrade is no app of the
 * installation: neither installs, removes nor updates an app.
 *
 * Returns: %TRUE if a job of @kind installs, removes or updates apps
 */
gboolean
gs_job_kind_changes_installation (GsJobKind kind)
{
	switch (kind) {
	case GS_JOB_KIND_INSTALL:
	case GS_JOB_KIND_UNINSTALL:
	case GS_JOB_KIND_UPDATE:
		return TRUE;
	case GS_JOB_KIND_UPGRADE_DOWNLOAD:
	case GS_JOB_KIND_UPDATE_DOWNLOAD:
	case GS_JOB_KIND_UPGRADE_TRIGGER:
	case GS_JOB_KIND_LAST:
	default:
		return FALSE;
	}
}

/**
 * gs_job_end_new:
 * @job: the job which ended
 * @outcome: how it ended
 * @error: (nullable): its error, with %GS_JOB_OUTCOME_FAILED
 * @plugin_job: (nullable): the loader's job which ran it
 *
 * Returns: (transfer full): the end of @job, for a changeset
 */
GsJobEnd *
gs_job_end_new (const GsJobRecord *job,
		GsJobOutcome       outcome,
		const GError      *error,
		GObject           *plugin_job)
{
	GsJobEnd *end = g_new0 (GsJobEnd, 1);

	end->id = job->id;
	end->kind = job->kind;
	end->keys = g_ptr_array_ref (job->keys);
	end->outcome = outcome;
	if (error != NULL)
		end->error = g_error_copy (error);
	if (plugin_job != NULL)
		end->plugin_job = g_object_ref (plugin_job);
	return end;
}

void
gs_job_end_free (GsJobEnd *end)
{
	g_ptr_array_unref (end->keys);
	g_clear_error (&end->error);
	g_clear_object (&end->plugin_job);
	g_free (end);
}
