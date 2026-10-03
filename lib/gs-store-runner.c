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
	RunnerRef	*self_ref;	/* (owned), for the callbacks of a background load and a lookup */
	GHashTable	*lookups;	/* (owned) GRefString key → whether to look up again */
	GHashTable	*settling;	/* (owned) (element-type GRefString), lookups which
					 * wait for a burst of changes to settle */
	guint		 settle_id;	/* the timeout which ends the wait, or 0 */
	gint64		 settle_since;	/* monotonic time the wait began */
};

/* A burst of changes settled once no change came for this long; PackageKit
 * reports the updates changed 100 ms after its transaction ends, after the
 * repository list. A burst which goes on is cut after the longest wait. */
#define LOOKUP_SETTLE_MS	250
#define LOOKUP_SETTLE_MAX_MS	1000

/* A load of a watched query's result (ARCHITECTURE.md, 9.5), with what the
 * store knew of the query when the command was reduced. */
typedef struct {
	gchar			*key;		/* (owned) */
	GsAppQuery		*query;		/* (owned) */
	GsPluginListAppsFlags	 flags;
	GsAppListSortFunc	 presort_func;
	gpointer		 presort_data;
} QueryRun;

/* An operation observer the runner added to an app */
typedef struct {
	GsApp		*app;		/* (owned) */
	guint		 id;
} Observation;

typedef struct {
	GsStoreRunner	*runner;	/* (unowned) */
	guint64		 job_id;
	GCancellable	*cancellable;	/* (owned) */
	GArray		*observations;	/* (owned) (element-type Observation), of the
					 * job's apps and the related apps of its proxies */
	GPtrArray	*proxy_groups;	/* (owned) (element-type ProxyGroup) */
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

typedef enum {
	MEMBER_IDLE,
	MEMBER_RUNNING,
	MEMBER_ENDED,	/* while the operation of another member runs */
} MemberStatus;

typedef struct {
	MemberStatus	 status;
	guint		 progress;
	GsAppState	 end_state;	/* the state it ended in, with MEMBER_ENDED */
} MemberOp;

/* What the observers of a proxy app and of its related apps know together.
 * A plugin runs the operation on the related apps rather than on the proxy,
 * as gs_utils_filter_apps_for_plugin() hands it them, so the proxy's key
 * shows the operations on all of them as one: it starts with the first,
 * shows their progress over all of them and is done once each of them
 * ended, or at the end of the job for those which never ran. A plugin may
 * run them one after the other, as the dummy plugin does, so the end of
 * one with none running is not the end of all. Several plugins may run
 * them, each on its own thread. The first member is the proxy, which a
 * plugin may run itself. */
typedef struct {
	gatomicrefcount	 ref_count;
	GMutex		 mutex;
	GsStore		*store;		/* (owned) */
	guint64		 job_id;
	GRefString	*key;		/* (owned), the proxy's */
	GsApp		*proxy;		/* (owned) */
	GArray		*members;	/* (owned) (element-type MemberOp), under @mutex */
	guint		 n_running;	/* of @members, under @mutex */
	gboolean	 started;	/* the operation started, under @mutex */
	gboolean	 progress_known;	/* a member reported a progress, under @mutex */
	/* the last progress posted for the operation, under @mutex: a plugin
	 * sets the same percentage on every related app, so most reports
	 * leave the average as it was */
	gboolean	 progress_posted;
	guint		 posted_progress;
	gboolean	 posted_allow_cancel;
} ProxyGroup;

/* What the observer of one member of a #ProxyGroup knows */
typedef struct {
	ProxyGroup	*group;		/* (owned) */
	guint		 index;		/* in group->members */
} ProxyMember;

static void
observation_clear (Observation *observation)
{
	/* only this job's observers: another job of an app has its own */
	gs_app_remove_operation_observer (observation->app, observation->id);
	g_object_unref (observation->app);
}

static void
running_job_free (RunningJob *running)
{
	g_object_unref (running->cancellable);
	g_array_unref (running->observations);
	g_ptr_array_unref (running->proxy_groups);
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

static ProxyGroup *
proxy_group_new (GsStore    *store,
		 guint64     job_id,
		 GRefString *key,
		 GsApp      *proxy,
		 guint       n_members)
{
	ProxyGroup *group = g_new0 (ProxyGroup, 1);

	g_atomic_ref_count_init (&group->ref_count);
	g_mutex_init (&group->mutex);
	group->store = g_object_ref (store);
	group->job_id = job_id;
	group->key = g_ref_string_acquire (key);
	group->proxy = g_object_ref (proxy);
	group->members = g_array_sized_new (FALSE, TRUE, sizeof (MemberOp), n_members);
	g_array_set_size (group->members, n_members);
	return group;
}

static void
proxy_group_unref (ProxyGroup *group)
{
	if (!g_atomic_ref_count_dec (&group->ref_count))
		return;
	g_mutex_clear (&group->mutex);
	g_object_unref (group->store);
	g_ref_string_release (group->key);
	g_object_unref (group->proxy);
	g_array_unref (group->members);
	g_free (group);
}

static void
proxy_member_free (ProxyMember *member)
{
	proxy_group_unref (member->group);
	g_free (member);
}

/* The average progress of the related apps, and of the proxy if it runs
 * itself: an ended one is complete, and one which did not start yet, or
 * reported none, has not progressed. So the progress grows from the first
 * to the last when they run one after the other, where an average of the
 * started ones only would fall back with each start. Unknown until a
 * member reported a progress. The mutex must be held. */
static guint
proxy_group_get_progress_unlocked (ProxyGroup *group)
{
	guint64 sum = 0;
	guint n = 0;

	if (!group->progress_known)
		return GS_OP_PROGRESS_UNKNOWN;

	for (guint i = 0; i < group->members->len; i++) {
		const MemberOp *op = &g_array_index (group->members, MemberOp, i);

		if (i == 0 && op->status == MEMBER_IDLE)
			continue;
		n++;
		if (op->status == MEMBER_ENDED)
			sum += 100;
		else if (op->status == MEMBER_RUNNING && op->progress != GS_APP_PROGRESS_UNKNOWN)
			sum += MIN (op->progress, 100);
	}
	if (n == 0)
		return GS_OP_PROGRESS_UNKNOWN;
	return sum / n;
}

/* Whether the operation of each related app ended, with none running. The
 * mutex must be held. */
static gboolean
proxy_group_is_done_unlocked (ProxyGroup *group)
{
	if (group->n_running > 0)
		return FALSE;
	for (guint i = 1; i < group->members->len; i++) {
		if (g_array_index (group->members, MemberOp, i).status != MEMBER_ENDED)
			return FALSE;
	}
	return TRUE;
}

/* Ends the operation of the group with a snapshot of the proxy. Nothing
 * runs the proxy of an update, so its state is still the one it had
 * before: once every related app ended installed, with no update left,
 * the proxy is installed too, as an app is at the end of its own update.
 * One which ended in an unknown state is installed: the plugin looks its
 * state up, as Flatpak does, while a failed or cancelled one recovers its
 * state, and a downloaded one is still updatable. The mutex must be held. */
static void
proxy_group_end_unlocked (ProxyGroup *group)
{
	GsGens gens = { 0, 0 };
	GsAppFacts *facts;
	gboolean all_installed = group->members->len > 1;

	for (guint i = 1; i < group->members->len; i++) {
		const MemberOp *op = &g_array_index (group->members, MemberOp, i);

		if (op->status != MEMBER_ENDED ||
		    (op->end_state != GS_APP_STATE_INSTALLED && op->end_state != GS_APP_STATE_UNKNOWN))
			all_installed = FALSE;
	}

	facts = gs_app_snapshot_facts (group->proxy, 0, &gens, GS_PROVENANCE_OPERATION, TRUE);
	if (all_installed &&
	    g_array_index (group->members, MemberOp, 0).status == MEMBER_IDLE &&
	    facts->install != NULL &&
	    gs_app_state_is_updatable (facts->install->presence))
		facts->install->presence = GS_APP_STATE_INSTALLED;

	/* one starting later is a new operation */
	for (guint i = 0; i < group->members->len; i++)
		g_array_index (group->members, MemberOp, i).status = MEMBER_IDLE;
	group->n_running = 0;
	group->started = FALSE;
	group->progress_known = FALSE;
	group->progress_posted = FALSE;
	gs_store_post (group->store, gs_msg_new_job_op_done (group->job_id, group->key, facts));
}

/* As observer_cb(), for one member of a #ProxyGroup, on the thread running
 * its operation. The reports are posted under the group's mutex, so they
 * reach the store in the order the members' threads made them. */
static void
proxy_member_cb (GsApp      *app,
		 GsAppState  state,
		 guint       progress,
		 gboolean    allow_cancel,
		 gpointer    user_data)
{
	ProxyMember *member = user_data;
	ProxyGroup *group = member->group;
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&group->mutex);
	MemberOp *op = &g_array_index (group->members, MemberOp, member->index);

	if (state_is_operation (state)) {
		guint group_progress;

		if (op->status != MEMBER_RUNNING) {
			op->status = MEMBER_RUNNING;
			group->n_running++;
		}
		if (!group->started) {
			group->started = TRUE;
			gs_store_post (group->store, gs_msg_new_job_op_started (group->job_id, group->key,
										op_type_for_state (state)));
		}
		op->progress = progress;
		if (progress != GS_APP_PROGRESS_UNKNOWN)
			group->progress_known = TRUE;

		/* one report per change of the average, not one per member:
		 * rpm-ostree sets each download progress on every package of
		 * the update, hundreds of them, and each report is a commit */
		group_progress = proxy_group_get_progress_unlocked (group);
		if (group->progress_posted &&
		    group->posted_progress == group_progress &&
		    group->posted_allow_cancel == allow_cancel)
			return;
		group->progress_posted = TRUE;
		group->posted_progress = group_progress;
		group->posted_allow_cancel = allow_cancel;
		gs_store_post (group->store, gs_msg_new_job_progress (group->job_id, group->key,
								      group_progress, allow_cancel));
		return;
	}

	if (op->status != MEMBER_RUNNING)
		return;
	op->status = MEMBER_ENDED;
	op->end_state = state;
	group->n_running--;
	if (proxy_group_is_done_unlocked (group))
		proxy_group_end_unlocked (group);
}

/* At the end of the job, on the main thread: an operation of the group
 * which started is done, although some of its members never ran, as in a
 * cancelled or failed job, or one whose plugins had nothing to do on
 * them. Posted before the end of the job, which would otherwise look the
 * proxy up. */
static void
proxy_group_job_ended (ProxyGroup *group)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&group->mutex);

	if (group->started)
		proxy_group_end_unlocked (group);
}

static void
observe (GArray                  *observations,
	 GsApp                   *app,
	 GsOperationObserverFunc  func,
	 gpointer                 data,
	 GDestroyNotify           data_free)
{
	Observation observation;

	observation.app = g_object_ref (app);
	observation.id = gs_app_add_operation_observer (app, func, data, data_free);
	g_array_append_val (observations, observation);
}

/* Observes @proxy and its related apps as one operation of @key, except
 * those in @observed, which have their own observers: an app's observers
 * bind to threads, so one app is observed once per job. */
static void
observe_proxy (GsStore    *store,
	       guint64     job_id,
	       GRefString *key,
	       GsApp      *proxy,
	       GHashTable *observed,
	       GArray     *observations,
	       GPtrArray  *groups)
{
	GsAppList *related = gs_app_get_related (proxy);
	g_autoptr(GPtrArray) members = g_ptr_array_new ();
	ProxyGroup *group;

	g_ptr_array_add (members, proxy);
	for (guint i = 0; i < gs_app_list_length (related); i++) {
		GsApp *app = gs_app_list_index (related, i);

		if (g_hash_table_add (observed, app))
			g_ptr_array_add (members, app);
	}

	group = proxy_group_new (store, job_id, key, proxy, members->len);
	for (guint i = 0; i < members->len; i++) {
		ProxyMember *member = g_new0 (ProxyMember, 1);

		g_atomic_ref_count_inc (&group->ref_count);
		member->group = group;
		member->index = i;
		observe (observations, g_ptr_array_index (members, i), proxy_member_cb,
			 member, (GDestroyNotify) proxy_member_free);
	}
	g_ptr_array_add (groups, group);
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
	GsJobOutcome outcome = GS_JOB_OUTCOME_OK;

	gs_plugin_loader_job_process_finish (plugin_loader, result, NULL, &local_error);
	if (g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
	    g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		outcome = GS_JOB_OUTCOME_CANCELLED;
	} else if (local_error != NULL) {
		outcome = GS_JOB_OUTCOME_FAILED;
		g_debug ("operation job %" G_GUINT64_FORMAT " failed: %s", running->job_id, local_error->message);
	}

	/* the job's end, after everything its operations reported: the
	 * reducer drops the operations which never started and looks up
	 * those which started and reported no end. The committed state is
	 * not read here, as what the operations reported may not be reduced
	 * yet. The plugin may report the change the job made later, as from
	 * an idle: a report of a change requested by now is the job's. How
	 * it ended reaches the views with the commit (GsChangeset.ended). */
	for (guint i = 0; i < running->proxy_groups->len; i++)
		proxy_group_job_ended (g_ptr_array_index (running->proxy_groups, i));
	gs_store_post (runner->store,
		       gs_msg_new_job_ended (running->job_id, gs_plugin_get_change_serial (),
					     outcome, (outcome == GS_JOB_OUTCOME_FAILED) ? local_error : NULL,
					     G_OBJECT (running->plugin_job)));
	gs_plugin_loader_emit_operation_finished (plugin_loader, running->plugin_job, local_error);

	g_hash_table_remove (runner->running, &running->job_id);
}

static void
run_job (GsStoreRunner *runner,
	 guint64        job_id)
{
	const GsJobRecord *job = gs_state_lookup_job (gs_store_get_state (runner->store), job_id);
	g_autoptr(GsAppList) apps = gs_app_list_new ();
	g_autoptr(GArray) observations = g_array_new (FALSE, FALSE, sizeof (Observation));
	g_autoptr(GHashTable) observed = g_hash_table_new (NULL, NULL);
	g_autoptr(GPtrArray) proxy_keys = g_ptr_array_new ();
	g_autoptr(GPtrArray) proxies = g_ptr_array_new ();
	g_autoptr(GPtrArray) proxy_groups = g_ptr_array_new_with_free_func ((GDestroyNotify) proxy_group_unref);
	g_autoptr(GsPluginJob) plugin_job = NULL;
	RunningJob *running;

	if (job == NULL)
		return;

	g_array_set_clear_func (observations, (GDestroyNotify) observation_clear);
	for (guint i = 0; i < job->keys->len; i++) {
		GRefString *key = g_ptr_array_index (job->keys, i);
		g_autoptr(GsApp) app = gs_store_dup_object (runner->store, key);
		ObserverData *data;
		guint n_apps;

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
		g_hash_table_add (observed, app);

		/* observed with its related apps, once all the job's apps
		 * are known (the list holds it) */
		if (gs_app_has_quirk (app, GS_APP_QUIRK_IS_PROXY) &&
		    gs_app_list_length (gs_app_get_related (app)) > 0) {
			g_ptr_array_add (proxy_keys, key);
			g_ptr_array_add (proxies, app);
			continue;
		}

		data = g_new0 (ObserverData, 1);
		data->store = g_object_ref (runner->store);
		data->job_id = job_id;
		data->key = g_ref_string_acquire (key);
		observe (observations, app, observer_cb, data, (GDestroyNotify) observer_data_free);
	}
	for (guint i = 0; i < proxies->len; i++)
		observe_proxy (runner->store, job_id, g_ptr_array_index (proxy_keys, i),
			       g_ptr_array_index (proxies, i), observed, observations, proxy_groups);

	if (gs_app_list_length (apps) == 0) {
		gs_store_post (runner->store, gs_msg_new_job_ended (job_id, 0, GS_JOB_OUTCOME_FAILED, NULL, NULL));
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
	case GS_JOB_KIND_UPGRADE_TRIGGER:
		plugin_job = gs_plugin_job_trigger_upgrade_new (gs_app_list_index (apps, 0),
								GS_PLUGIN_TRIGGER_UPGRADE_FLAGS_INTERACTIVE);
		break;
	case GS_JOB_KIND_UPDATE_DOWNLOAD:
		plugin_job = gs_plugin_job_update_apps_new (apps, GS_PLUGIN_UPDATE_APPS_FLAGS_NO_APPLY |
								  GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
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
	running->observations = g_array_ref (observations);
	running->proxy_groups = g_ptr_array_ref (proxy_groups);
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

typedef struct {
	RunnerRef	*ref;	/* (owned) */
	GRefString	*key;	/* (owned) */
} LookupRun;

static void lookup_state (GsStoreRunner *runner,
			  GRefString    *key);

static void
lookup_state_done_cb (GObject      *source_object,
		      GAsyncResult *result,
		      gpointer      user_data)
{
	LookupRun *run = user_data;
	GsStoreRunner *runner = run->ref->runner;
	g_autoptr(GRefString) key = run->key;
	g_autoptr(GError) local_error = NULL;
	gpointer again;

	gs_plugin_loader_job_process_finish (GS_PLUGIN_LOADER (source_object), result, NULL, &local_error);
	g_rc_box_release (run->ref);
	g_free (run);
	if (runner == NULL)
		return;

	/* a lookup asked for while this one ran may have come after what it
	 * read: one more reads it */
	again = g_hash_table_lookup (runner->lookups, key);
	g_hash_table_remove (runner->lookups, key);
	if (GPOINTER_TO_INT (again))
		lookup_state (runner, key);
}

/* A refine which looks the app's install state up; its facts reach the
 * store as looked up, as every job's do. It is not filtered as a list is:
 * the key is asked for by name, and an app no list shows, as an addon,
 * has a state an operation waits for. One lookup of a key runs at a
 * time: those asked for while it runs cost one more after it, so a burst
 * of changes does not cost a lookup each. */
static void
lookup_state (GsStoreRunner *runner,
	      GRefString    *key)
{
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	LookupRun *run;

	/* this one reads what the change waiting to settle made */
	g_hash_table_remove (runner->settling, key);
	if (g_hash_table_contains (runner->lookups, key)) {
		g_hash_table_insert (runner->lookups, g_ref_string_acquire (key), GINT_TO_POINTER (TRUE));
		return;
	}
	app = gs_store_dup_object (runner->store, key);
	if (app == NULL)
		return;
	plugin_job = gs_plugin_job_refine_new_for_app (app,
						       GS_PLUGIN_REFINE_FLAGS_INTERACTIVE |
						       GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE |
						       GS_PLUGIN_REFINE_FLAGS_DISABLE_FILTERING,
						       GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID);
	g_hash_table_insert (runner->lookups, g_ref_string_acquire (key), GINT_TO_POINTER (FALSE));
	run = g_new0 (LookupRun, 1);
	run->ref = g_rc_box_acquire (runner->self_ref);
	run->key = g_ref_string_acquire (key);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL,
					    lookup_state_done_cb, run);
}

static gboolean
settle_lookups_cb (gpointer user_data)
{
	GsStoreRunner *runner = user_data;
	g_autoptr(GHashTable) settled = g_steal_pointer (&runner->settling);
	GHashTableIter iter;
	gpointer key;

	runner->settle_id = 0;
	runner->settling = g_hash_table_new_full (g_str_hash, g_str_equal,
						  (GDestroyNotify) g_ref_string_release, NULL);
	g_hash_table_iter_init (&iter, settled);
	while (g_hash_table_iter_next (&iter, &key, NULL))
		lookup_state (runner, key);

	return G_SOURCE_REMOVE;
}

/* A lookup after a change no operation of ours made waits until the
 * source reported no further change for LOOKUP_SETTLE_MS, so that a burst
 * of reports of one change costs one lookup. A change which comes once
 * the lookup started still costs one more (lookup_state()). */
static void
settle_lookup (GsStoreRunner *runner,
	       GRefString    *key)
{
	gint64 now = g_get_monotonic_time ();

	g_hash_table_add (runner->settling, g_ref_string_acquire (key));
	if (runner->settle_id != 0 &&
	    now - runner->settle_since >= LOOKUP_SETTLE_MAX_MS * G_TIME_SPAN_MILLISECOND)
		return;
	if (runner->settle_id == 0)
		runner->settle_since = now;
	g_clear_handle_id (&runner->settle_id, g_source_remove);
	runner->settle_id = g_timeout_add (LOOKUP_SETTLE_MS, settle_lookups_cb, runner);
}

/* A refine for what a view needs (ARCHITECTURE.md, 6.6); its facts reach
 * the store as every job's do, and then its end (GS_NEED_OP_DONE), which
 * the loader posts. A need is the subject of the page the user looks at,
 * so it is refined interactively. */
static void
refine_for_need (GsStoreRunner   *runner,
		 const GsCommand *command)
{
	g_autoptr(GsApp) app = gs_store_dup_object (runner->store, command->key);
	g_autoptr(GsPluginJob) plugin_job = NULL;

	/* nothing to refine: the need ends, so it is not taken for running */
	if (app == NULL) {
		g_debug ("no object for %s to refine", command->key);
		gs_store_post (runner->store, gs_msg_new_need_done (command->key, command->need_serial, FALSE));
		return;
	}
	plugin_job = gs_plugin_job_refine_new_for_app (app, GS_PLUGIN_REFINE_FLAGS_INTERACTIVE, command->flags);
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
	if (run->presort_func != NULL)
		gs_plugin_job_list_apps_set_presort_func (GS_PLUGIN_JOB_LIST_APPS (plugin_job),
							  run->presort_func, run->presort_data);
	gs_plugin_loader_job_process_async (runner->plugin_loader, plugin_job, NULL,
					    callback, callback_data);
}

/* Starts the next prefetch, one at a time. The plugins run it in their
 * background lane, which a load a view waits for (the interactive lane)
 * does not queue behind. The runner looks again after every commit. */
static void
run_next_background_query (GsStoreRunner *runner)
{
	g_autoptr(QueryRun) run = NULL;

	if (runner->background_running || g_queue_is_empty (&runner->background))
		return;
	run = g_queue_pop_head (&runner->background);
	runner->background_running = TRUE;
	dispatch_query (runner, run, FALSE, background_query_done_cb, g_rc_box_acquire (runner->self_ref));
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

/* The reducer reset the downloaded upgrade of @key, which the updates made
 * stale: its object says so too, as a plugin recovers the state of the
 * object after a failed or cancelled download, and must not recover the
 * stale download. On the main thread, where no operation runs on it. */
static void
reset_upgrade (GsStoreRunner *runner,
	       GRefString    *key)
{
	g_autoptr(GsApp) app = gs_store_dup_object (runner->store, key);

	if (app == NULL || gs_app_get_state (app) != GS_APP_STATE_UPDATABLE)
		return;
	g_debug ("resetting %s to available as the updates have changed", key);
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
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
			if (command->settle)
				settle_lookup (runner, command->key);
			else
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
		case GS_COMMAND_RESET_UPGRADE:
			reset_upgrade (runner, command->key);
			break;
		default:
			break;
		}
	}

	/* the previous prefetch may have ended: the next goes on */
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
	runner->lookups = g_hash_table_new_full (g_str_hash, g_str_equal,
						 (GDestroyNotify) g_ref_string_release, NULL);
	runner->settling = g_hash_table_new_full (g_str_hash, g_str_equal,
						  (GDestroyNotify) g_ref_string_release, NULL);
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
	g_clear_signal_handler (&runner->committed_id, runner->store);
	g_clear_signal_handler (&runner->network_id, runner->plugin_loader);
	g_clear_signal_handler (&runner->metered_id, runner->plugin_loader);
	g_hash_table_unref (runner->running);
	g_hash_table_unref (runner->lookups);
	g_clear_handle_id (&runner->settle_id, g_source_remove);
	g_hash_table_unref (runner->settling);
	g_queue_clear_full (&runner->background, (GDestroyNotify) query_run_free);
	runner->self_ref->runner = NULL;
	g_rc_box_release (runner->self_ref);
	g_object_unref (runner->store);
	g_free (runner);
}
