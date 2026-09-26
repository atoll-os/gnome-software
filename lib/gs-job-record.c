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
	case GS_JOB_KIND_INSTALL:
	case GS_JOB_KIND_UPDATE:
	default:
		return GS_OP_TYPE_INSTALL;
	}
}
