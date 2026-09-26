/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <errno.h>

#include "gnome-software-private.h"
#include "gs-store-runner.h"

struct _GsStoreRunner {
	GsPluginLoader	*plugin_loader;	/* (unowned), owns the runner */
	GsStore		*store;		/* (owned) */
	gulong		 committed_id;
	gulong		 network_id;
	GHashTable	*running;	/* (owned) guint64 job id → (owned) RunningJob */
};

typedef struct {
	GsStoreRunner	*runner;	/* (unowned) */
	guint64		 job_id;
	GCancellable	*cancellable;	/* (owned) */
	GsAppList	*apps;		/* (owned) */
	GsPluginJob	*plugin_job;	/* (owned) */
} RunningJob;

/* What the observer of one app of a job knows; used only on the thread
 * running the operation. */
typedef struct {
	GsStore		*store;		/* (owned) */
	guint64		 job_id;
	GRefString	*key;		/* (owned) */
	gboolean	 started;
} ObserverData;

static void
running_job_free (RunningJob *running)
{
	for (guint i = 0; i < gs_app_list_length (running->apps); i++)
		gs_app_set_operation_observer (gs_app_list_index (running->apps, i), NULL, NULL, NULL);
	g_object_unref (running->cancellable);
	g_object_unref (running->apps);
	g_object_unref (running->plugin_job);
	g_free (running);
}

static void
observer_data_free (ObserverData *data)
{
	g_object_unref (data->store);
	g_ref_string_release (data->key);
	g_free (data);
}

static GsOpType
op_type_for_state (GsAppState state)
{
	switch (state) {
	case GS_APP_STATE_REMOVING:
		return GS_OP_TYPE_REMOVE;
	case GS_APP_STATE_DOWNLOADING:
		return GS_OP_TYPE_DOWNLOAD;
	case GS_APP_STATE_INSTALLING:
	default:
		return GS_OP_TYPE_INSTALL;
	}
}

static gboolean
state_is_operation (GsAppState state)
{
	return state == GS_APP_STATE_INSTALLING ||
	       state == GS_APP_STATE_REMOVING ||
	       state == GS_APP_STATE_DOWNLOADING;
}

/* On the thread running the operation (ARCHITECTURE.md, 7.3): the first
 * operation state starts the operation, progress is progress, and a final
 * state after it ends it, with a snapshot taken right then. */
static void
observer_cb (GsApp      *app,
	     GsAppState  state,
	     guint       progress,
	     gboolean    allow_cancel,
	     gpointer    user_data)
{
	ObserverData *data = user_data;

	if (state_is_operation (state)) {
		if (!data->started) {
			data->started = TRUE;
			gs_store_post (data->store, gs_msg_new_job_op_started (data->job_id, data->key,
									       op_type_for_state (state)));
		}
		gs_store_post (data->store, gs_msg_new_job_progress (data->job_id, data->key,
								     progress == GS_APP_PROGRESS_UNKNOWN ?
								     GS_OP_PROGRESS_UNKNOWN : progress,
								     allow_cancel));
		return;
	}

	if (data->started) {
		GsGens gens = { 0, 0 };

		/* an unknown state, as after an uninstall, has no install
		 * part: the reducer looks the presence up */
		data->started = FALSE;
		gs_store_post (data->store,
			       gs_msg_new_job_op_done (data->job_id, data->key,
						       gs_app_snapshot_facts (app, 0, &gens, GS_PROVENANCE_OPERATION)));
	}
}

static void
run_job_cb (GObject      *source_object,
	    GAsyncResult *result,
	    gpointer      user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	RunningJob *running = user_data;
	GsStoreRunner *runner = running->runner;
	const GsJobRecord *job;
	g_autoptr(GError) local_error = NULL;

	gs_plugin_loader_job_process_finish (plugin_loader, result, NULL, &local_error);
	if (local_error != NULL && !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug ("operation job %" G_GUINT64_FORMAT " failed: %s", running->job_id, local_error->message);

	/* the operations which did not report their end failed, unless the
	 * job was cancelled; the job's end has them looked up either way */
	job = gs_state_lookup_job (gs_store_get_state (runner->store), running->job_id);
	for (guint i = 0; job != NULL && local_error != NULL && i < job->keys->len; i++) {
		GRefString *key = g_ptr_array_index (job->keys, i);
		const GsOpState *op = gs_job_record_get_op (job, key);

		if (op->status == GS_OP_PENDING)
			gs_store_post (runner->store, gs_msg_new_job_op_failed (running->job_id, key));
	}
	gs_store_post (runner->store, gs_msg_new_job_finished (running->job_id));
	gs_plugin_loader_emit_operation_finished (plugin_loader, running->plugin_job, local_error);

	g_hash_table_remove (runner->running, &running->job_id);
}

static void
run_job (GsStoreRunner *runner,
	 guint64        job_id)
{
	const GsJobRecord *job = gs_state_lookup_job (gs_store_get_state (runner->store), job_id);
	g_autoptr(GsAppList) apps = gs_app_list_new ();
	g_autoptr(GsPluginJob) plugin_job = NULL;
	RunningJob *running;

	if (job == NULL)
		return;

	for (guint i = 0; i < job->keys->len; i++) {
		GRefString *key = g_ptr_array_index (job->keys, i);
		g_autoptr(GsApp) app = gs_store_dup_object (runner->store, key);
		ObserverData *data;

		/* nothing returned the app: there is nothing to run on */
		if (app == NULL) {
			gs_store_post (runner->store, gs_msg_new_job_op_failed (job_id, key));
			continue;
		}

		data = g_new0 (ObserverData, 1);
		data->store = g_object_ref (runner->store);
		data->job_id = job_id;
		data->key = g_ref_string_acquire (key);
		gs_app_set_operation_observer (app, observer_cb, data, (GDestroyNotify) observer_data_free);
		gs_app_list_add (apps, app);
	}

	if (gs_app_list_length (apps) == 0) {
		gs_store_post (runner->store, gs_msg_new_job_finished (job_id));
		return;
	}

	switch (job->kind) {
	case GS_JOB_KIND_INSTALL:
		plugin_job = gs_plugin_job_install_apps_new (apps, GS_PLUGIN_INSTALL_APPS_FLAGS_INTERACTIVE);
		break;
	case GS_JOB_KIND_UNINSTALL:
		plugin_job = gs_plugin_job_uninstall_apps_new (apps, GS_PLUGIN_UNINSTALL_APPS_FLAGS_INTERACTIVE);
		break;
	case GS_JOB_KIND_UPDATE:
	default:
		plugin_job = gs_plugin_job_update_apps_new (apps, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
		break;
	}

	running = g_new0 (RunningJob, 1);
	running->runner = runner;
	running->job_id = job_id;
	running->cancellable = g_cancellable_new ();
	running->apps = g_object_ref (apps);
	running->plugin_job = g_object_ref (plugin_job);
	g_hash_table_insert (runner->running, g_memdup2 (&job_id, sizeof (job_id)), running);

	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job,
					    running->cancellable, run_job_cb, running);
}

static void
cancel_job (GsStoreRunner *runner,
	    guint64        job_id)
{
	RunningJob *running = g_hash_table_lookup (runner->running, &job_id);

	if (running != NULL)
		g_cancellable_cancel (running->cancellable);
}

/* A refine which looks the app's install state up; its facts reach the
 * store as looked up, as every job's do. */
static void
lookup_state (GsStoreRunner *runner,
	      GRefString    *key)
{
	g_autoptr(GsApp) app = gs_store_dup_object (runner->store, key);
	g_autoptr(GsPluginJob) plugin_job = NULL;

	if (app == NULL)
		return;
	plugin_job = gs_plugin_job_refine_new_for_app (app,
						       GS_PLUGIN_REFINE_FLAGS_INTERACTIVE |
						       GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE,
						       GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL, NULL, NULL);
}

/* A refine for what a view needs (ARCHITECTURE.md, 6.6); its facts reach
 * the store as every job's do. */
static void
refine_for_need (GsStoreRunner   *runner,
		 const GsCommand *command)
{
	g_autoptr(GsApp) app = gs_store_dup_object (runner->store, command->key);
	g_autoptr(GsPluginJob) plugin_job = NULL;
	GsPluginRefineFlags flags = GS_PLUGIN_REFINE_FLAGS_INTERACTIVE;

	if (app == NULL)
		return;
	if (command->lookup_state)
		flags |= GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE;
	plugin_job = gs_plugin_job_refine_new_for_app (app, flags, command->flags);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL, NULL, NULL);
}

static gchar *
offline_queue_path (void)
{
	return g_build_filename (g_get_user_cache_dir (), "gnome-software", "install-queue-keys", NULL);
}

static void
append_offline_keys_cb (gpointer key,
			gpointer value,
			gpointer user_data)
{
	const GsJobRecord *job = value;
	GString *contents = user_data;

	if (job->status != GS_JOB_QUEUED_OFFLINE)
		return;
	for (guint i = 0; i < job->keys->len; i++)
		g_string_append_printf (contents, "%s\n", (const gchar *) g_ptr_array_index (job->keys, i));
}

/* The keys of the jobs waiting for the network, one per line, so they are
 * queued again at the next start (ARCHITECTURE.md, 8.5). */
static void
persist_offline_queue (GsStoreRunner *runner)
{
	const GsState *state = gs_store_get_state (runner->store);
	g_autoptr(GString) contents = g_string_new (NULL);
	g_autofree gchar *path = offline_queue_path ();
	g_autofree gchar *dir = g_path_get_dirname (path);
	g_autoptr(GError) local_error = NULL;

	gs_state_foreach_job (state, append_offline_keys_cb, contents);

	if (g_mkdir_with_parents (dir, 0755) != 0 ||
	    !g_file_set_contents (path, contents->str, contents->len, &local_error))
		g_warning ("failed to write the offline install queue: %s",
			   local_error != NULL ? local_error->message : g_strerror (errno));
}

static void
committed_cb (GsStore  *store,
	      GsCommit *commit,
	      gpointer  user_data)
{
	GsStoreRunner *runner = user_data;

	for (guint i = 0; i < commit->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commit->commands, i);

		switch (command->type) {
		case GS_COMMAND_RUN_JOB:
			run_job (runner, command->job_id);
			break;
		case GS_COMMAND_CANCEL_JOB:
			cancel_job (runner, command->job_id);
			break;
		case GS_COMMAND_LOOKUP_STATE:
			lookup_state (runner, command->key);
			break;
		case GS_COMMAND_PERSIST_OFFLINE_QUEUE:
			persist_offline_queue (runner);
			break;
		case GS_COMMAND_REFINE:
			refine_for_need (runner, command);
			break;
		default:
			break;
		}
	}
}

static void
network_available_notify_cb (GObject    *object,
			     GParamSpec *pspec,
			     gpointer    user_data)
{
	GsStoreRunner *runner = user_data;

	gs_store_post (runner->store,
		       gs_msg_new_environment (gs_plugin_loader_get_network_available (runner->plugin_loader)));
}

/**
 * gs_store_runner_new:
 * @plugin_loader: the plugin loader, which owns the runner
 * @store: the store whose commands to run
 *
 * Returns: (transfer full): a new runner
 */
GsStoreRunner *
gs_store_runner_new (GsPluginLoader *plugin_loader,
		     GsStore        *store)
{
	GsStoreRunner *runner = g_new0 (GsStoreRunner, 1);

	runner->plugin_loader = plugin_loader;
	runner->store = g_object_ref (store);
	runner->running = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
						 (GDestroyNotify) running_job_free);
	runner->committed_id = g_signal_connect (store, "committed", G_CALLBACK (committed_cb), runner);
	runner->network_id = g_signal_connect (plugin_loader, "notify::network-available",
					       G_CALLBACK (network_available_notify_cb), runner);
	return runner;
}

void
gs_store_runner_free (GsStoreRunner *runner)
{
	g_clear_signal_handler (&runner->committed_id, runner->store);
	g_clear_signal_handler (&runner->network_id, runner->plugin_loader);
	g_hash_table_unref (runner->running);
	g_object_unref (runner->store);
	g_free (runner);
}
