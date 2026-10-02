/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-plugin-job-private.h"
#include "gs-store-runner.h"

/* A reference to the runner which the runner clears when it is freed,
 * so that a load which ends later does not reach it; a GRcBox. */
typedef struct {
	GsStoreRunner	*runner;	/* (unowned) (nullable) */
} RunnerRef;

struct _GsStoreRunner {
	GsPluginLoader	*plugin_loader;	/* (unowned), owns the runner */
	GsStore		*store;		/* (owned) */
	gulong		 committed_id;
	gulong		 network_id;
	gulong		 metered_id;
	GHashTable	*running;	/* (owned) guint64 job id → (owned) RunningJob */
	GQueue		 background;	/* (owned) (element-type QueryRun), waiting to load */
	gboolean	 background_running;	/* a background query loads */
	RunnerRef	*self_ref;	/* (owned), for the callback of a background load */
	GHashTable	*tails;		/* (owned) guint64 job id → ID of the timeout ending its tail */
};

/* How long after an operation job ends its plugin may still report the
 * change the job made, as a reload once its file monitor fires: the
 * reducer takes a change reported in that time as the job's own. */
#define OP_TAIL_MS 2000

typedef struct {
	GsStoreRunner	*runner;	/* (unowned), which removes the timeout when freed */
	guint64		 job_id;
} TailData;

/* A load of a watched query's result (ARCHITECTURE.md, 9.5), with what the
 * store knew of the query when the command was reduced. */
typedef struct {
	gchar			*key;		/* (owned) */
	GsAppQuery		*query;		/* (owned) */
	GsPluginListAppsFlags	 flags;
	GsAppListSortFunc	 presort_func;
	gpointer		 presort_data;
} QueryRun;

typedef struct {
	GsStoreRunner	*runner;	/* (unowned) */
	guint64		 job_id;
	GCancellable	*cancellable;	/* (owned) */
	GsAppList	*apps;		/* (owned) */
	GArray		*observer_ids;	/* (owned) (element-type guint), of each of @apps */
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
	/* only this job's observers: another job of an app has its own */
	for (guint i = 0; i < gs_app_list_length (running->apps); i++)
		gs_app_remove_operation_observer (gs_app_list_index (running->apps, i),
						  g_array_index (running->observer_ids, guint, i));
	g_object_unref (running->cancellable);
	g_object_unref (running->apps);
	g_array_unref (running->observer_ids);
	g_object_unref (running->plugin_job);
	g_free (running);
}

static void
query_run_free (QueryRun *run)
{
	g_free (run->key);
	g_object_unref (run->query);
	g_free (run);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (QueryRun, query_run_free)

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
						       gs_app_snapshot_facts (app, 0, &gens, GS_PROVENANCE_OPERATION, TRUE)));
	}
}

static gboolean
tail_ended_cb (gpointer user_data)
{
	TailData *data = user_data;

	g_hash_table_remove (data->runner->tails, &data->job_id);
	gs_store_post (data->runner->store, gs_msg_new_job_tail_ended (data->job_id));
	return G_SOURCE_REMOVE;
}

static void
start_tail (GsStoreRunner *runner,
	    guint64        job_id)
{
	TailData *data = g_new0 (TailData, 1);
	guint id;

	data->runner = runner;
	data->job_id = job_id;
	id = g_timeout_add_full (G_PRIORITY_DEFAULT, OP_TAIL_MS, tail_ended_cb, data, g_free);
	g_hash_table_replace (runner->tails, g_memdup2 (&job_id, sizeof (job_id)), GUINT_TO_POINTER (id));
}

static void
run_job_cb (GObject      *source_object,
	    GAsyncResult *result,
	    gpointer      user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	RunningJob *running = user_data;
	GsStoreRunner *runner = running->runner;
	g_autoptr(GError) local_error = NULL;

	gs_plugin_loader_job_process_finish (plugin_loader, result, NULL, &local_error);
	if (local_error != NULL && !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug ("operation job %" G_GUINT64_FORMAT " failed: %s", running->job_id, local_error->message);

	/* the job's end, after everything its operations reported: the
	 * reducer drops the operations which never started and looks up
	 * those which started and reported no end. The committed state is
	 * not read here, as what the operations reported may not be reduced
	 * yet. */
	gs_store_post (runner->store, gs_msg_new_job_finished (running->job_id));
	start_tail (runner, running->job_id);
	gs_plugin_loader_emit_operation_finished (plugin_loader, running->plugin_job, local_error);

	g_hash_table_remove (runner->running, &running->job_id);
}

static void
run_job (GsStoreRunner *runner,
	 guint64        job_id)
{
	const GsJobRecord *job = gs_state_lookup_job (gs_store_get_state (runner->store), job_id);
	g_autoptr(GsAppList) apps = gs_app_list_new ();
	g_autoptr(GArray) observer_ids = g_array_new (FALSE, FALSE, sizeof (guint));
	g_autoptr(GsPluginJob) plugin_job = NULL;
	RunningJob *running;

	if (job == NULL)
		return;

	for (guint i = 0; i < job->keys->len; i++) {
		GRefString *key = g_ptr_array_index (job->keys, i);
		g_autoptr(GsApp) app = gs_store_dup_object (runner->store, key);
		ObserverData *data;
		guint n_apps;
		guint id;

		/* nothing returned the app: there is nothing to run on */
		if (app == NULL) {
			gs_store_post (runner->store, gs_msg_new_job_op_failed (job_id, key));
			continue;
		}

		/* the list keeps an app once */
		n_apps = gs_app_list_length (apps);
		gs_app_list_add (apps, app);
		if (gs_app_list_length (apps) == n_apps)
			continue;

		data = g_new0 (ObserverData, 1);
		data->store = g_object_ref (runner->store);
		data->job_id = job_id;
		data->key = g_ref_string_acquire (key);
		id = gs_app_add_operation_observer (app, observer_cb, data, (GDestroyNotify) observer_data_free);
		g_array_append_val (observer_ids, id);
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
	case GS_JOB_KIND_UPGRADE_DOWNLOAD:
		/* one upgrade per job: the intent names one */
		plugin_job = gs_plugin_job_download_upgrade_new (gs_app_list_index (apps, 0),
								 GS_PLUGIN_DOWNLOAD_UPGRADE_FLAGS_INTERACTIVE);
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
	running->observer_ids = g_array_ref (observer_ids);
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
 * the store as every job's do, and then its end (GS_NEED_OP_DONE), which
 * the loader posts. The subject of the page the user looks at is refined
 * interactively, a row or tile on screen in the background. */
static void
refine_for_need (GsStoreRunner   *runner,
		 const GsCommand *command)
{
	g_autoptr(GsApp) app = gs_store_dup_object (runner->store, command->key);
	g_autoptr(GsPluginJob) plugin_job = NULL;
	GsPluginRefineFlags flags = GS_PLUGIN_REFINE_FLAGS_NONE;

	/* nothing to refine: the need ends, so it is not taken for running */
	if (app == NULL) {
		g_debug ("no object for %s to refine", command->key);
		gs_store_post (runner->store,
			       gs_msg_new_need_done (command->key, command->need_serial,
						     GS_NEED_DONE_FAILED, NULL));
		return;
	}
	if (command->priority == GS_NEED_PRIORITY_FOCUS)
		flags |= GS_PLUGIN_REFINE_FLAGS_INTERACTIVE;
	if (command->lookup_state)
		flags |= GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE;
	plugin_job = gs_plugin_job_refine_new_for_app (app, flags, command->flags);
	gs_plugin_job_set_store_need (plugin_job, command->key, command->need_serial);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL, NULL, NULL);
}

static void run_next_background_query (GsStoreRunner *runner);

static void
background_query_done_cb (GObject      *source_object,
			  GAsyncResult *result,
			  gpointer      user_data)
{
	RunnerRef *ref = user_data;
	GsStoreRunner *runner = ref->runner;
	g_autoptr(GError) local_error = NULL;

	/* the loader posts the result, or its failure, to the store */
	gs_plugin_loader_job_process_finish (GS_PLUGIN_LOADER (source_object), result, NULL, &local_error);
	g_rc_box_release (ref);
	if (runner == NULL)
		return;
	runner->background_running = FALSE;
	run_next_background_query (runner);
}

/* Dispatches the list job of @run; the loader posts RESULT_STARTED for its
 * key, and RESULT or RESULT_FAILED when it ends. */
static void
dispatch_query (GsStoreRunner       *runner,
		const QueryRun      *run,
		gboolean             interactive,
		GAsyncReadyCallback  callback,
		gpointer             callback_data)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;

	plugin_job = gs_plugin_job_list_apps_new (run->query,
						  run->flags |
						  (interactive ? GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE : 0));
	/* the job loads the result a view watches, although the query's key
	 * changed since, as released-since across midnight: under a new key
	 * nothing would watch it, and the watched one would not be loaded */
	gs_plugin_job_set_store_query (plugin_job, run->key);
	/* a prefetch keeps the keys and the objects, not a record of every
	 * app of the catalogue (11.1): watched by a view, it is loaded again
	 * with them. The live results are shown from their records whatever
	 * the priority they load at. */
	if (!interactive &&
	    g_strcmp0 (run->key, GS_QUERY_INSTALLED) != 0 &&
	    g_strcmp0 (run->key, GS_QUERY_FOR_UPDATE) != 0)
		gs_plugin_job_set_store_posting (plugin_job, GS_PLUGIN_JOB_STORE_POST_KEYS_ONLY);
	if (run->presort_func != NULL)
		gs_plugin_job_list_apps_set_presort_func (GS_PLUGIN_JOB_LIST_APPS (plugin_job),
							  run->presort_func, run->presort_data);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL,
					    callback, callback_data);
}

/* The first queued load whose result a view shows meanwhile, taken out of
 * the queue; the reducer asks for such a load again at the view's priority,
 * which takes it out first, so this only keeps a shown result from waiting
 * for the foreground it is part of. */
static QueryRun *
pop_foreground_query (GsStoreRunner *runner,
		      const GsState *state)
{
	for (GList *l = runner->background.head; l != NULL; l = l->next) {
		QueryRun *queued = l->data;
		const GsResultSet *result = gs_state_lookup_result (state, queued->key);

		if (result == NULL || !gs_result_set_is_foreground (result))
			continue;
		g_queue_delete_link (&runner->background, l);
		return queued;
	}
	return NULL;
}

/* Starts the next prefetch, one at a time, once the foreground settled
 * (gs_state_foreground_busy()). The Flatpak and AppStream plugins run a
 * prefetch in their background lane, so it no longer holds up a list on
 * screen which comes after it; but it still takes the CPU and the disk from
 * the first load of what is on screen (refining a category's apps is most
 * of the startup's work), and the plugins without lanes, and PackageKit's
 * daemon, still run their jobs one after the other. The runner looks again
 * after every commit. */
static void
run_next_background_query (GsStoreRunner *runner)
{
	g_autoptr(QueryRun) run = NULL;
	const GsState *state;
	gboolean interactive = FALSE;

	if (runner->background_running || g_queue_is_empty (&runner->background))
		return;
	state = gs_store_get_state (runner->store);
	if (gs_state_foreground_busy (state)) {
		run = pop_foreground_query (runner, state);
		interactive = TRUE;
	} else {
		run = g_queue_pop_head (&runner->background);
	}
	if (run == NULL)
		return;
	runner->background_running = TRUE;
	dispatch_query (runner, run, interactive, background_query_done_cb, g_rc_box_acquire (runner->self_ref));
}

/* Loads the result of a watched query; one at a time and not interactively
 * for GS_QUERY_PRIORITY_BACKGROUND, which is the prefetch (15.2) */
static void
run_query (GsStoreRunner   *runner,
	   const GsCommand *command)
{
	g_autoptr(QueryRun) run = g_new0 (QueryRun, 1);

	run->query = gs_store_dup_query_spec (runner->store, command->key, &run->flags,
					      &run->presort_func, &run->presort_data);
	/* the store keeps a spec until the commit after the last unwatch,
	 * so there always is one; if not, the load asked for ends */
	if (run->query == NULL) {
		g_warning ("no query to run for %s", command->key);
		gs_store_post (runner->store, gs_msg_new_result_started (command->key, FALSE));
		gs_store_post (runner->store, gs_msg_new_result_failed (command->key));
		return;
	}
	run->key = g_strdup (command->key);

	if (command->query_priority == GS_QUERY_PRIORITY_BACKGROUND) {
		g_queue_push_tail (&runner->background, g_steal_pointer (&run));
		run_next_background_query (runner);
		return;
	}

	/* a view watches a query whose prefetch waits: it loads now */
	for (GList *l = runner->background.head; l != NULL; l = l->next) {
		QueryRun *queued = l->data;

		if (g_str_equal (queued->key, run->key)) {
			g_queue_delete_link (&runner->background, l);
			query_run_free (queued);
			break;
		}
	}
	dispatch_query (runner, run, TRUE, NULL, NULL);
}

/* Posts the records of a result whose load posted its keys only, from the
 * objects that load noted (ARCHITECTURE.md, 11.1), exactly as a finished
 * list job of its query would have: they were refined with the query's
 * flags, and nothing changed since, so listing them again would read the
 * same. A result which is not current any more, or one of whose objects
 * the store dropped, is loaded again instead. */
static void
promote_query (GsStoreRunner   *runner,
	       const GsCommand *command)
{
	const GsResultSet *current = gs_state_lookup_result (gs_store_get_state (runner->store), command->key);
	g_autoptr(GsRequest) result = NULL;
	g_autoptr(GsAppQuery) query = NULL;
	g_autoptr(GArray) gens = NULL;
	g_autoptr(GPtrArray) apps = NULL;
	g_autoptr(GPtrArray) extras = NULL;
	g_autoptr(GHashTable) shown = NULL;
	GsPluginListAppsFlags flags;
	GsAppListSortFunc presort_func;
	gpointer presort_data;

	if (current == NULL || !current->keys_only) {
		run_query (runner, command);
		return;
	}
	/* posting commits: keep what the state held */
	result = gs_request_ref ((GsRequest *) current);

	query = gs_store_dup_query_spec (runner->store, command->key, &flags,
					 &presort_func, &presort_data);
	gens = gs_store_dup_gens (runner->store);
	if (query == NULL ||
	    gs_gens_array_sum_meta (gens) != result->gens.meta ||
	    gs_gens_array_sum_install (gens) != result->gens.install) {
		run_query (runner, command);
		return;
	}

	apps = g_ptr_array_new_full (result->keys->len, g_object_unref);
	for (guint i = 0; i < result->keys->len; i++) {
		GsApp *app = gs_store_dup_object (runner->store, g_ptr_array_index (result->keys, i));

		if (app == NULL) {
			run_query (runner, command);
			return;
		}
		g_ptr_array_add (apps, app);
	}

	/* the duplicates it may list instead are posted too (9.1) */
	shown = g_hash_table_new (g_direct_hash, g_direct_equal);
	for (guint i = 0; i < result->keys->len; i++)
		g_hash_table_add (shown, g_ptr_array_index (result->keys, i));
	for (guint i = 0; result->alternates != NULL && i < result->candidates->len; i++) {
		GRefString *key = g_ptr_array_index (result->candidates, i);
		GsApp *app;

		if (g_hash_table_contains (shown, key))
			continue;
		app = gs_store_dup_object (runner->store, key);
		if (app == NULL) {
			run_query (runner, command);
			return;
		}
		if (extras == NULL)
			extras = g_ptr_array_new_with_free_func (g_object_unref);
		g_ptr_array_add (extras, app);
	}

	gs_store_post (runner->store, gs_msg_new_result_started (command->key, result->installed));
	gs_plugin_loader_post_list_facts (runner->plugin_loader, apps, extras, result->alternates,
					  command->key,
					  result->installed,
					  result->truncated ? MAX (result->size_peak, 1) : 0,
					  gs_app_query_get_refine_require_flags (query),
					  gens);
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

/**
 * gs_store_runner_parse_offline_queue:
 * @contents: the contents of a queue file
 * @legacy: whether it is the plugin loader's old file, whose lines are
 *   `unique-id<TAB>kind`, rather than one key per line
 *
 * Returns: (transfer full): the unique IDs in @contents, in order
 */
gchar **
gs_store_runner_parse_offline_queue (const gchar *contents,
				     gboolean     legacy)
{
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new ();
	g_auto(GStrv) lines = g_strsplit (contents, "\n", -1);

	for (guint i = 0; lines[i] != NULL; i++) {
		g_autofree gchar *id = NULL;

		if (legacy) {
			const gchar *tab = strchr (lines[i], '\t');

			/* the loader skipped a line without a kind */
			if (tab == NULL)
				continue;
			id = g_strndup (lines[i], tab - lines[i]);
		} else {
			id = g_strdup (lines[i]);
		}
		g_strstrip (id);
		if (*id != '\0')
			g_strv_builder_add (builder, id);
	}
	return g_strv_builder_end (builder);
}

/* Adds the unique IDs of a queue file to @keys; a missing file, or a
 * missing directory, is an empty queue. */
static void
read_offline_queue (const gchar *path,
		    gboolean     legacy,
		    GPtrArray   *keys)
{
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) ids = NULL;
	g_autoptr(GError) local_error = NULL;

	if (!g_file_get_contents (path, &contents, NULL, &local_error)) {
		if (!g_error_matches (local_error, G_FILE_ERROR, G_FILE_ERROR_NOENT) &&
		    !g_error_matches (local_error, G_FILE_ERROR, G_FILE_ERROR_NOTDIR))
			g_warning ("failed to read the offline install queue: %s", local_error->message);
		return;
	}
	ids = gs_store_runner_parse_offline_queue (contents, legacy);
	for (guint i = 0; ids[i] != NULL; i++) {
		GRefString *key = g_ref_string_new_intern (ids[i]);

		if (g_ptr_array_find (keys, key, NULL))
			g_ref_string_release (key);
		else
			g_ptr_array_add (keys, key);
	}
}

typedef struct {
	GsStore		*store;		/* (owned) */
	GPtrArray	*keys;		/* (owned) (element-type GRefString) */
	GPtrArray	*apps;		/* (owned) (nullable) (element-type GsApp), of @keys */
} QueueLoad;

static void
queue_load_free (QueueLoad *load)
{
	g_object_unref (load->store);
	g_ptr_array_unref (load->keys);
	g_clear_pointer (&load->apps, g_ptr_array_unref);
	g_free (load);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (QueueLoad, queue_load_free)

/* One intent per app, as each was asked for alone; the reducer queues it
 * for the network or runs it. */
static gboolean
post_queue_intents_cb (gpointer user_data)
{
	QueueLoad *load = user_data;

	for (guint i = 0; i < load->keys->len; i++) {
		GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

		/* noted with the intent, which keeps the object with its job */
		gs_store_note_object (load->store, g_ptr_array_index (load->keys, i),
				      g_ptr_array_index (load->apps, i));
		g_ptr_array_add (keys, g_ref_string_acquire (g_ptr_array_index (load->keys, i)));
		gs_store_post (load->store, gs_msg_new_intent (GS_INTENT_INSTALL, keys, 0));
	}
	return G_SOURCE_REMOVE;
}

static void
load_offline_queue_refined_cb (GObject      *source_object,
			       GAsyncResult *result,
			       gpointer      user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(QueueLoad) asked = user_data;
	g_autoptr(QueueLoad) found = NULL;
	g_autoptr(GsPluginJobRefine) refine_job = NULL;
	g_autoptr(GError) local_error = NULL;
	GsAppList *list;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, result, (GsPluginJob **) &refine_job, &local_error)) {
		g_warning ("failed to refine the offline install queue: %s", local_error->message);
		return;
	}

	found = g_new0 (QueueLoad, 1);
	found->store = g_object_ref (asked->store);
	found->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	found->apps = g_ptr_array_new_with_free_func (g_object_unref);

	/* the apps asked for which are still to be installed; a wildcard
	 * can resolve to other apps, too */
	list = gs_plugin_job_refine_get_result_list (refine_job);
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);
		g_autoptr(GRefString) key = gs_app_key_for_app (app);

		if (key == NULL || gs_app_get_state (app) != GS_APP_STATE_AVAILABLE ||
		    !g_ptr_array_find (asked->keys, key, NULL) ||
		    g_ptr_array_find (found->keys, key, NULL))
			continue;

		/* a repository is installed outside the store, as the pages
		 * do; only an old queue file can hold one */
		if (gs_app_get_kind (app) == AS_COMPONENT_KIND_REPOSITORY) {
			g_autoptr(GsPluginJob) plugin_job = NULL;

			plugin_job = gs_plugin_job_manage_repository_new (app,
									  GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INTERACTIVE |
									  GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
			gs_plugin_loader_job_process_async (plugin_loader, plugin_job, NULL, NULL, NULL);
			continue;
		}

		g_ptr_array_add (found->apps, g_object_ref (app));
		g_ptr_array_add (found->keys, g_steal_pointer (&key));
	}
	if (found->keys->len == 0)
		return;

	/* the loader posts the refine's facts once this returns: the intents
	 * follow them, so the apps have their records when the jobs start */
	g_idle_add_full (G_PRIORITY_DEFAULT, post_queue_intents_cb,
			 g_steal_pointer (&found), (GDestroyNotify) queue_load_free);
}

/**
 * gs_store_runner_load_offline_queue:
 * @runner: a #GsStoreRunner
 *
 * Asks again for the installs which waited for the network when the last
 * run ended (ARCHITECTURE.md, 8.5): the keys the runner persisted, and the
 * plugin loader's old install queue, which is removed once read. Call it
 * once the plugins are set up.
 */
void
gs_store_runner_load_offline_queue (GsStoreRunner *runner)
{
	g_autofree gchar *path = offline_queue_path ();
	g_autofree gchar *legacy_path = g_build_filename (g_get_user_data_dir (), "gnome-software",
							  "install-queue", NULL);
	g_autoptr(QueueLoad) load = g_new0 (QueueLoad, 1);
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GsPluginJob) plugin_job = NULL;

	load->store = g_object_ref (runner->store);
	load->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	read_offline_queue (path, FALSE, load->keys);
	read_offline_queue (legacy_path, TRUE, load->keys);
	if (g_unlink (legacy_path) != 0 && errno != ENOENT && errno != ENOTDIR)
		g_warning ("failed to remove the old install queue: %s", g_strerror (errno));

	if (load->keys->len == 0)
		return;

	for (guint i = 0; i < load->keys->len; i++) {
		g_autoptr(GsApp) app = gs_app_new (NULL);

		gs_app_set_from_unique_id (app, g_ptr_array_index (load->keys, i), AS_COMPONENT_KIND_UNKNOWN);
		gs_app_add_quirk (app, GS_APP_QUIRK_IS_WILDCARD);
		gs_app_list_add (list, app);
	}

	/* ID and origin to get complete unique IDs */
	plugin_job = gs_plugin_job_refine_new (list,
					       GS_PLUGIN_REFINE_FLAGS_DISABLE_FILTERING,
					       GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID |
					       GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL,
					    load_offline_queue_refined_cb, g_steal_pointer (&load));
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
		case GS_COMMAND_RUN_QUERY:
			run_query (runner, command);
			break;
		case GS_COMMAND_PROMOTE_QUERY:
			promote_query (runner, command);
			break;
		default:
			break;
		}
	}

	/* the foreground may have settled: the held prefetch goes on */
	run_next_background_query (runner);
}

static void
network_available_notify_cb (GObject    *object,
			     GParamSpec *pspec,
			     gpointer    user_data)
{
	GsStoreRunner *runner = user_data;

	gs_store_post (runner->store,
		       gs_msg_new_environment (gs_plugin_loader_get_network_available (runner->plugin_loader),
					       gs_plugin_loader_get_network_metered (runner->plugin_loader)));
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
	runner->self_ref = g_rc_box_new0 (RunnerRef);
	runner->self_ref->runner = runner;
	runner->running = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
						 (GDestroyNotify) running_job_free);
	runner->tails = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, NULL);
	runner->committed_id = g_signal_connect (store, "committed", G_CALLBACK (committed_cb), runner);
	runner->network_id = g_signal_connect (plugin_loader, "notify::network-available",
					       G_CALLBACK (network_available_notify_cb), runner);
	runner->metered_id = g_signal_connect (plugin_loader, "notify::network-metered",
					       G_CALLBACK (network_available_notify_cb), runner);
	return runner;
}

void
gs_store_runner_free (GsStoreRunner *runner)
{
	GHashTableIter iter;
	gpointer id;

	g_clear_signal_handler (&runner->committed_id, runner->store);
	g_clear_signal_handler (&runner->network_id, runner->plugin_loader);
	g_clear_signal_handler (&runner->metered_id, runner->plugin_loader);
	g_hash_table_unref (runner->running);
	g_hash_table_iter_init (&iter, runner->tails);
	while (g_hash_table_iter_next (&iter, NULL, &id))
		g_source_remove (GPOINTER_TO_UINT (id));
	g_hash_table_unref (runner->tails);
	g_queue_clear_full (&runner->background, (GDestroyNotify) query_run_free);
	runner->self_ref->runner = NULL;
	g_rc_box_release (runner->self_ref);
	g_object_unref (runner->store);
	g_free (runner);
}
