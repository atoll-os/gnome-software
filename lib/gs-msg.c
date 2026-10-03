/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-msg.h"

static GsMsg *
msg_new (GsMsgType     type,
	 GsSourceId    source,
	 const GsGens *gens)
{
	GsMsg *msg = g_new0 (GsMsg, 1);

	g_atomic_ref_count_init (&msg->ref_count);
	msg->type = type;
	msg->source = source;
	if (gens != NULL)
		msg->gens = *gens;
	return msg;
}

/**
 * gs_msg_new_facts:
 * @source: the source the job read from
 * @gens: the generations the job was dispatched with
 * @facts: (transfer full) (element-type GsAppFacts): what it read
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_facts (GsSourceId    source,
		  const GsGens *gens,
		  GPtrArray    *facts)
{
	GsMsg *msg = msg_new (GS_MSG_FACTS, source, gens);

	msg->facts.facts = facts;
	return msg;
}

/**
 * gs_msg_new_result:
 * @source: the source the job read from
 * @gens: the generations the job was dispatched with
 * @query: the query's canonical description
 * @keys: (transfer full) (element-type GRefString): the keys, in order
 * @installed: whether the query lists installed apps
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_result (GsSourceId    source,
		   const GsGens *gens,
		   const gchar  *query,
		   GPtrArray    *keys,
		   gboolean      installed)
{
	GsMsg *msg = msg_new (GS_MSG_RESULT, source, gens);

	msg->result.query = g_ref_string_new_intern (query);
	msg->result.keys = keys;
	msg->result.installed = installed;
	msg->result.size_peak = keys->len;
	return msg;
}

/**
 * gs_msg_new_result_truncated:
 * @source: the source the job read from
 * @gens: the generations the job was dispatched with
 * @query: the query's canonical description
 * @keys: (transfer full) (element-type GRefString): the keys, in order
 * @installed: whether the query lists installed apps
 * @size_peak: how many apps matched before the list was cut to @keys
 *
 * A result of which the job kept only the first apps, such as a search
 * with a maximum number of results.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_result_truncated (GsSourceId    source,
			     const GsGens *gens,
			     const gchar  *query,
			     GPtrArray    *keys,
			     gboolean      installed,
			     guint         size_peak)
{
	GsMsg *msg = gs_msg_new_result (source, gens, query, keys, installed);

	msg->result.truncated = TRUE;
	msg->result.size_peak = MAX (size_peak, keys->len);
	return msg;
}

/**
 * gs_msg_new_result_started:
 * @query: the query's canonical description
 * @installed: whether the query lists installed apps
 *
 * A list job for @query was dispatched; its end posts a %GS_MSG_RESULT or
 * a %GS_MSG_RESULT_FAILED.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_result_started (const gchar *query,
			   gboolean     installed)
{
	GsMsg *msg = msg_new (GS_MSG_RESULT_STARTED, 0, NULL);

	msg->result.query = g_ref_string_new_intern (query);
	msg->result.installed = installed;
	return msg;
}

/**
 * gs_msg_new_result_failed:
 * @query: the query's canonical description
 *
 * A list job for @query failed or was cancelled.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_result_failed (const gchar *query)
{
	GsMsg *msg = msg_new (GS_MSG_RESULT_FAILED, 0, NULL);

	msg->result.query = g_ref_string_new_intern (query);
	return msg;
}

GsMsg *
gs_msg_new_source_changed (GsSourceId      source,
			   GsSourceChanged what)
{
	return gs_msg_new_source_changed_by (source, what, source, 0);
}

/**
 * gs_msg_new_source_changed_by:
 * @source: the source which changed
 * @what: what changed
 * @cause: the source whose change made @source change, as a plugin's reload
 *   makes the plugins it reaches drop what they read
 * @serial: the change request of @cause the report answers
 *   (gs_plugin_get_emitted_change_serial()), or 0 if unknown: a request
 *   made before an operation of @cause ended was the operation's
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_source_changed_by (GsSourceId      source,
			      GsSourceChanged what,
			      GsSourceId      cause,
			      guint           serial)
{
	GsMsg *msg = msg_new (GS_MSG_SOURCE_CHANGED, source, NULL);

	msg->source_changed.what = what;
	msg->source_changed.cause = cause;
	msg->source_changed.serial = serial;
	return msg;
}

/**
 * gs_msg_new_intent:
 * @kind: what the user asked for
 * @keys: (transfer full) (element-type GRefString) (nullable): the apps,
 *   for an operation
 * @job_id: the job, for %GS_INTENT_CANCEL; 0 for an operation, whose job's
 *   id the store chooses when it is posted
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_intent (GsIntentKind  kind,
		   GPtrArray    *keys,
		   guint64       job_id)
{
	GsMsg *msg = msg_new (GS_MSG_INTENT, 0, NULL);

	msg->intent.kind = kind;
	msg->intent.keys = keys;
	msg->intent.job_id = job_id;
	return msg;
}

static GsMsg *
job_msg_new (GsMsgType   type,
	     guint64     job_id,
	     GRefString *key)
{
	GsMsg *msg = msg_new (type, 0, NULL);

	msg->job.job_id = job_id;
	msg->job.key = (key != NULL) ? g_ref_string_acquire (key) : NULL;
	msg->job.progress = GS_OP_PROGRESS_UNKNOWN;
	return msg;
}

GsMsg *
gs_msg_new_job_op_started (guint64     job_id,
			   GRefString *key,
			   GsOpType    op_type)
{
	GsMsg *msg = job_msg_new (GS_MSG_JOB_OP_STARTED, job_id, key);

	msg->job.op_type = op_type;
	return msg;
}

GsMsg *
gs_msg_new_job_progress (guint64     job_id,
			 GRefString *key,
			 guint       progress,
			 gboolean    allow_cancel)
{
	GsMsg *msg = job_msg_new (GS_MSG_JOB_PROGRESS, job_id, key);

	msg->job.progress = progress;
	msg->job.allow_cancel = allow_cancel;
	return msg;
}

/**
 * gs_msg_new_job_op_done:
 * @job_id: the job
 * @key: the app
 * @facts: (transfer full) (nullable): what the app is now; without an
 *   install part if its presence is not known
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_job_op_done (guint64     job_id,
			GRefString *key,
			GsAppFacts *facts)
{
	GsMsg *msg = job_msg_new (GS_MSG_JOB_OP_DONE, job_id, key);

	msg->job.facts = facts;
	return msg;
}

GsMsg *
gs_msg_new_job_op_failed (guint64     job_id,
			  GRefString *key)
{
	return job_msg_new (GS_MSG_JOB_OP_FAILED, job_id, key);
}

/**
 * gs_msg_new_job_finished:
 * @job_id: the loader job which ended
 * @serial: the last change request of any plugin at its end
 *   (gs_plugin_get_change_serial())
 *
 * A plugin may report the change an operation of the job made after the
 * job ended, as from an idle: a report of a request made by then is the
 * operation's, however late it comes.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_job_finished (guint64 job_id,
			 guint   serial)
{
	GsMsg *msg = job_msg_new (GS_MSG_JOB_FINISHED, job_id, NULL);

	msg->job.serial = serial;
	return msg;
}

/**
 * gs_msg_new_job_ended:
 * @job_id: the loader job which ended
 * @serial: the last change request of any plugin at its end
 * @outcome: how it ended
 * @error: (nullable): its error, with %GS_JOB_OUTCOME_FAILED
 * @plugin_job: (nullable): the loader's job which ran it
 *
 * As gs_msg_new_job_finished(), with how the job ended, which the commit
 * tells the views of (GsChangeset.ended).
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_job_ended (guint64       job_id,
		      guint         serial,
		      GsJobOutcome  outcome,
		      const GError *error,
		      GObject      *plugin_job)
{
	GsMsg *msg = gs_msg_new_job_finished (job_id, serial);

	msg->job.outcome = outcome;
	if (error != NULL)
		msg->job.error = g_error_copy (error);
	if (plugin_job != NULL)
		msg->job.plugin_job = g_object_ref (plugin_job);
	return msg;
}

/**
 * gs_msg_new_refresh_started:
 *
 * A check for updates started: the updates it finds are no operation's,
 * however soon after one the plugin reports them.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_refresh_started (void)
{
	return msg_new (GS_MSG_REFRESH_STARTED, 0, NULL);
}

GsMsg *
gs_msg_new_environment (gboolean online,
			gboolean metered)
{
	GsMsg *msg = msg_new (GS_MSG_ENVIRONMENT, 0, NULL);

	msg->environment.online = online;
	msg->environment.metered = metered;
	return msg;
}

/**
 * gs_msg_new_shown:
 * @shown: whether the window is shown
 *
 * The window was shown or hidden. While it is hidden, the state keeps no
 * result set no view watches, so that what was browsed is freed once the
 * window is closed and the app goes on in the background.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_shown (gboolean shown)
{
	GsMsg *msg = msg_new (GS_MSG_SHOWN, 0, NULL);

	msg->shown.shown = shown;
	return msg;
}

/**
 * gs_msg_new_forget:
 * @keys: (transfer full) (element-type GRefString): keys whose records no
 *   handle shows
 *
 * The store found no handle, result set, job or need naming @keys while no
 * window is shown: the reducer drops their records, unless something in
 * the state names them by then (ARCHITECTURE.md, 11.1).
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_forget (GPtrArray *keys)
{
	GsMsg *msg;

	g_return_val_if_fail (keys != NULL, NULL);

	msg = msg_new (GS_MSG_FORGET, 0, NULL);
	msg->forget.keys = keys;
	return msg;
}

static GsMsg *
msg_new_need (GsNeedOp                    op,
	      GRefString                 *key,
	      GsPluginRefineRequireFlags  flags)
{
	GsMsg *msg = msg_new (GS_MSG_NEED, 0, NULL);

	msg->need.op = op;
	msg->need.key = g_ref_string_acquire (key);
	msg->need.flags = flags;
	return msg;
}

/**
 * gs_msg_new_need_watch:
 * @op: %GS_NEED_OP_WATCH or %GS_NEED_OP_UNWATCH
 * @key: the app
 * @flags: the fields watched
 *
 * A view shows @flags of @key from now on, and needs them again whenever
 * they go stale; or it stops doing so. Every watch needs one unwatch with
 * the same arguments.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_need_watch (GsNeedOp                    op,
		       GRefString                 *key,
		       GsPluginRefineRequireFlags  flags)
{
	g_return_val_if_fail (op == GS_NEED_OP_WATCH || op == GS_NEED_OP_UNWATCH, NULL);

	return msg_new_need (op, key, flags);
}

/**
 * gs_msg_new_need_done:
 * @key: the app the refine was asked for
 * @serial: the refine's serial (#GsCommand.need_serial)
 * @ok: whether it read the fields
 *
 * A refine the store asked for a need ended; its facts were posted before.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_need_done (GRefString    *key,
		      guint64        serial,
		      gboolean       ok)
{
	GsMsg *msg = msg_new_need (GS_NEED_OP_DONE, key, 0);

	msg->need.serial = serial;
	msg->need.ok = ok;
	return msg;
}

/**
 * gs_msg_new_watch:
 * @query: the query's key
 * @installed: whether the query lists installed apps
 * @priority: how urgently the view needs the result
 *
 * A view shows the result of @query from now on; the store loads it if it
 * has none, or an out of date one, and loads it again when a source
 * changes, until the view posts a %GS_MSG_UNWATCH with the same priority.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_watch (const gchar     *query,
		  gboolean         installed,
		  GsQueryPriority  priority)
{
	GsMsg *msg = msg_new (GS_MSG_WATCH, 0, NULL);

	msg->watch.query = g_ref_string_new_intern (query);
	msg->watch.installed = installed;
	msg->watch.priority = priority;
	return msg;
}

/**
 * gs_msg_new_unwatch:
 * @query: the query's key
 * @priority: the priority it was watched with
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_unwatch (const gchar     *query,
		    GsQueryPriority  priority)
{
	GsMsg *msg = msg_new (GS_MSG_UNWATCH, 0, NULL);

	msg->watch.query = g_ref_string_new_intern (query);
	msg->watch.priority = priority;
	return msg;
}

/**
 * gs_msg_new_load:
 * @op: what happened to the load
 * @key: the load's key
 * @deps: for %GS_LOAD_OP_WATCH, the generations the load reads
 * @subject: (nullable): for %GS_LOAD_OP_WATCH, an app whose operations
 *   change what the load reads
 * @flag: for %GS_LOAD_OP_INVALIDATE, whether to load it even if no view
 *   watches it; for %GS_LOAD_OP_END, whether it loaded, or was declined
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_load (GsLoadOp         op,
		 const gchar     *key,
		 GsSourceChanged  deps,
		 GRefString      *subject,
		 gboolean         flag)
{
	GsMsg *msg = msg_new (GS_MSG_LOAD, 0, NULL);

	msg->load.key = g_ref_string_new_intern (key);
	msg->load.op = op;
	msg->load.deps = deps;
	msg->load.subject = (subject != NULL) ? g_ref_string_acquire (subject) : NULL;
	msg->load.flag = flag;
	return msg;
}

/**
 * gs_msg_new_icon_ready:
 * @key: the key of an app
 *
 * The icon downloader has the icons of an object of @key on disk, so they
 * can be drawn now (ARCHITECTURE.md, 9.4). The record does not change: the
 * handle of @key notifies #GsAppHandle:icons, for the widgets showing the
 * app to draw them.
 *
 * Returns: (transfer full): a new message
 */
GsMsg *
gs_msg_new_icon_ready (GRefString *key)
{
	GsMsg *msg;

	g_return_val_if_fail (key != NULL, NULL);

	msg = msg_new (GS_MSG_ICON_READY, 0, NULL);
	msg->icon.key = g_ref_string_acquire (key);
	return msg;
}

GsMsg *
gs_msg_ref (GsMsg *msg)
{
	g_atomic_ref_count_inc (&msg->ref_count);
	return msg;
}

void
gs_msg_unref (GsMsg *msg)
{
	if (!g_atomic_ref_count_dec (&msg->ref_count))
		return;

	switch (msg->type) {
	case GS_MSG_FACTS:
		g_clear_pointer (&msg->facts.facts, g_ptr_array_unref);
		break;
	case GS_MSG_RESULT:
	case GS_MSG_RESULT_STARTED:
	case GS_MSG_RESULT_FAILED:
		g_clear_pointer (&msg->result.query, g_ref_string_release);
		g_clear_pointer (&msg->result.keys, g_ptr_array_unref);
		g_clear_pointer (&msg->result.alternates, g_hash_table_unref);
		g_clear_pointer (&msg->result.candidates, g_ptr_array_unref);
		break;
	case GS_MSG_INTENT:
		g_clear_pointer (&msg->intent.keys, g_ptr_array_unref);
		break;
	case GS_MSG_JOB_OP_STARTED:
	case GS_MSG_JOB_PROGRESS:
	case GS_MSG_JOB_OP_DONE:
	case GS_MSG_JOB_OP_FAILED:
	case GS_MSG_JOB_FINISHED:
		g_clear_pointer (&msg->job.key, g_ref_string_release);
		g_clear_pointer (&msg->job.facts, gs_app_facts_free);
		g_clear_error (&msg->job.error);
		g_clear_object (&msg->job.plugin_job);
		break;
	case GS_MSG_NEED:
		g_clear_pointer (&msg->need.key, g_ref_string_release);
		break;
	case GS_MSG_WATCH:
	case GS_MSG_UNWATCH:
		g_clear_pointer (&msg->watch.query, g_ref_string_release);
		break;
	case GS_MSG_LOAD:
		g_clear_pointer (&msg->load.key, g_ref_string_release);
		g_clear_pointer (&msg->load.subject, g_ref_string_release);
		break;
	case GS_MSG_ICON_READY:
		g_clear_pointer (&msg->icon.key, g_ref_string_release);
		break;
	case GS_MSG_FORGET:
		g_clear_pointer (&msg->forget.keys, g_ptr_array_unref);
		break;
	case GS_MSG_SOURCE_CHANGED:
	case GS_MSG_REFRESH_STARTED:
	case GS_MSG_ENVIRONMENT:
	case GS_MSG_SHOWN:
	default:
		break;
	}
	g_free (msg);
}
