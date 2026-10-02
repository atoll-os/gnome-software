/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2007-2018 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2020 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <locale.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <appstream.h>
#include <math.h>

#ifdef HAVE_SYSPROF
#include <sysprof-capture.h>
#endif

#include "gs-app-collation.h"
#include "gs-app-key.h"
#include "gs-app-private.h"
#include "gs-app-list-private.h"
#include "gs-category-manager.h"
#include "gs-category-private.h"
#include "gs-external-appstream-utils.h"
#include "gs-icon-downloader.h"
#include "gs-ioprio.h"
#include "gs-os-release.h"
#include "gs-plugin-loader.h"
#include "gs-plugin.h"
#include "gs-plugin-event.h"
#include "gs-plugin-job-private.h"
#include "gs-plugin-private.h"
#include "gs-profiler.h"
#include "gs-store.h"
#include "gs-store-runner.h"
#include "gs-utils.h"

struct _GsPluginLoader
{
	GObject			 parent;

	gboolean		 setup_complete;
	GCancellable		*setup_complete_cancellable;  /* (nullable) (owned) */

	GPtrArray		*plugins;
	GPtrArray		*locations;
	gchar			*language;
	gboolean		 plugin_dir_dirty;
	GPtrArray		*file_monitors;

	GSettings		*settings;

	GMutex			 events_by_id_mutex;
	GHashTable		*events_by_id;		/* unique-id : GsPluginEvent */

	gchar			**compatible_projects;
	guint			 scale;
	int			 cpu_priority;  /* a `G_PRIORITY_*` value */

	GHashTable		*disallow_updates;	/* GsPlugin : const char *name */
	GHashTable		*set_up_plugins;	/* (owned) (element-type GsPlugin); plugins whose setup was started */

	GNetworkMonitor		*network_monitor;
	gulong			 network_changed_handler;
	gulong			 network_available_notify_handler;
	gulong			 network_metered_notify_handler;

	GPowerProfileMonitor	*power_profile_monitor;  /* (owned) (nullable) */

	GMutex			 jobs_mutex;  /* protects active_plugin_jobs, idle_tasks and shutting_down */
	GPtrArray		*active_plugin_jobs;  /* (owned) (not nullable) (element-type GsPluginJob) */
	gboolean		 shutting_down;  /* main thread only */
	GPtrArray		*idle_tasks;  /* (owned) (not nullable) (element-type GTask); pending gs_plugin_loader_wait_until_idle_async() calls */
	GsStore			*store;  /* (owned) (not nullable) */
	gulong			 store_committed_id;
	GsStoreRunner		*store_runner;  /* (owned) (not nullable) */
	GsCategoryManager	*category_manager;
	GsOdrsProvider		*odrs_provider;  /* (owned) (nullable) */
	SoupSession		*icon_downloader_soup_session; /* (owned) (not nullable) */
	GsIconDownloader	*icon_downloader; /* (owned) (nullable) */
	GThread			*tls_preload_thread; /* (owned) (nullable), joined in gs_plugin_loader_shutdown() */

	GDBusConnection		*session_bus_connection;  /* (owned); (not nullable) after setup */
	GDBusConnection		*system_bus_connection;  /* (owned); (not nullable) after setup */

	GMutex			 idle_queue_mutex;
	GPtrArray		*idle_queue;  /* (owned) (not nullable) (element-type GSource) */
};

static void gs_plugin_loader_monitor_network (GsPluginLoader *plugin_loader);

G_DEFINE_TYPE (GsPluginLoader, gs_plugin_loader, G_TYPE_OBJECT)

enum {
	SIGNAL_PENDING_APPS_CHANGED,
	SIGNAL_BASIC_AUTH_START,
	SIGNAL_ASK_UNTRUSTED,
	SIGNAL_OPERATION_FINISHED,
	SIGNAL_JOB_ADDED,
	SIGNAL_JOB_REMOVED,
	SIGNAL_LAST
};

static guint signals [SIGNAL_LAST] = { 0 };

typedef enum {
	PROP_EVENTS = 1,
	PROP_ALLOW_UPDATES,
	PROP_NETWORK_AVAILABLE,
	PROP_NETWORK_METERED,
	PROP_SESSION_BUS_CONNECTION,
	PROP_SYSTEM_BUS_CONNECTION,
	PROP_CPU_PRIORITY,
} GsPluginLoaderProperty;

static GParamSpec *obj_props[PROP_CPU_PRIORITY + 1] = { NULL, };

GsPlugin *
gs_plugin_loader_find_plugin (GsPluginLoader *plugin_loader,
			      const gchar *plugin_name)
{
	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugin_loader->plugins, i);
		if (g_strcmp0 (gs_plugin_get_name (plugin), plugin_name) == 0)
			return plugin;
	}
	return NULL;
}

/* Could be called in any thread.
 *
 * @data should not hold a strong reference on the `GsPluginLoader` as that
 * could cause it to be kept alive longer than the last external strong
 * reference held on it. Instead, the idle queue will be cleared on
 * `dispose()`, essentially cancelling any idle callbacks which haven’t yet been
 * invoked. */
static void
_gs_plugin_loader_queue_idle_callback (GsPluginLoader *plugin_loader,
                                       const char     *name,
                                       GSourceFunc     func,
                                       void           *data,
                                       GDestroyNotify  notify)
{
	g_autoptr(GMutexLocker) locker = NULL;
	g_autoptr(GSource) source = NULL;

	source = g_idle_source_new ();
	g_source_set_callback (source, func, data, notify);
	g_source_set_name (source, name);
	g_source_attach (source, NULL);

	locker = g_mutex_locker_new (&plugin_loader->idle_queue_mutex);
	g_ptr_array_add (plugin_loader->idle_queue, g_steal_pointer (&source));
}

#define gs_plugin_loader_queue_idle_callback(p,f,d,n) \
	(_gs_plugin_loader_queue_idle_callback) (p, G_STRINGIFY (f), f, d, n)

/* Could be called in any thread
 *
 * This should be called from any idle callback passed to
 * `gs_plugin_loader_queue_idle_callback()`.
 *
 * It will clean the `GSource` for the current callback (if `!keep_current_source`),
 * plus all previous ones which have been destroyed. This will prevent the queue
 * growing unbounded. It keeps the queue in order. */
static void
gs_plugin_loader_clean_idle_queue (GsPluginLoader *plugin_loader,
                                   gboolean        keep_current_source)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&plugin_loader->idle_queue_mutex);
	GSource *current_source = g_main_current_source ();

	for (unsigned int i = 0; i < plugin_loader->idle_queue->len;) {
		GSource *source = plugin_loader->idle_queue->pdata[i];

		if (g_source_is_destroyed (source) ||
		    (keep_current_source == G_SOURCE_REMOVE &&
		     current_source != NULL && source == current_source))
			g_ptr_array_remove_index (plugin_loader->idle_queue, i);
		else
			i++;
	}
}

static gboolean
gs_plugin_loader_notify_idle_cb (gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (user_data);
	gboolean keep_current_source = G_SOURCE_REMOVE;

	g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_EVENTS]);

	gs_plugin_loader_clean_idle_queue (plugin_loader, keep_current_source);

	return keep_current_source;
}

/* Could be called in any thread. */
void
gs_plugin_loader_add_event (GsPluginLoader *plugin_loader, GsPluginEvent *event)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&plugin_loader->events_by_id_mutex);

	g_debug ("%s: Adding event %s", G_STRFUNC, gs_plugin_event_get_unique_id (event));

	g_hash_table_replace (plugin_loader->events_by_id,
			      g_strdup (gs_plugin_event_get_unique_id (event)),
			      g_object_ref (event));
	gs_plugin_loader_queue_idle_callback (plugin_loader,
					      gs_plugin_loader_notify_idle_cb,
					      plugin_loader,
					      NULL);
}

static void
gs_plugin_loader_claim_error_internal (GsPluginLoader *plugin_loader,
				       GsPluginJob *job,
				       GsApp *app,
				       gboolean interactive,
				       const GError *error)
{
	g_autoptr(GError) error_copy = NULL;
	g_autofree gchar *app_id = NULL;
	g_autofree gchar *origin_id = NULL;
	g_autoptr(GsPluginEvent) event = NULL;
	g_autoptr(GsApp) event_app = NULL;
	g_autoptr(GsApp) event_origin = NULL;

	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (error != NULL);

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
	    g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;

	/* find and strip any unique IDs from the error message */
	error_copy = g_error_copy (error);

	for (guint i = 0; i < 2; i++) {
		if (app_id == NULL)
			app_id = gs_utils_error_strip_app_id (error_copy);
		if (origin_id == NULL)
			origin_id = gs_utils_error_strip_origin_id (error_copy);
	}

	/* invalid */
	if (error_copy->domain != GS_PLUGIN_ERROR) {
		if (g_strcmp0 (BUILD_TYPE, "debug") == 0) {
			g_warning ("not GsPlugin error %s:%i: %s",
				   g_quark_to_string (error_copy->domain),
				   error_copy->code,
				   error_copy->message);
		} else {
			g_debug ("not GsPlugin error %s:%i: %s",
				 g_quark_to_string (error_copy->domain),
				 error_copy->code,
				 error_copy->message);
		}
		error_copy->domain = GS_PLUGIN_ERROR;
		error_copy->code = GS_PLUGIN_ERROR_FAILED;
	}

	/* set the app and origin IDs if we managed to scrape them from the error above */
	if (app != NULL)
		event_app = g_object_ref (app);
	event_origin = NULL;

	/* create event which is handled by the GsShell */
	event = gs_plugin_event_new ("error", error_copy,
				     "app", event_app,
				     "origin", event_origin,
				     "job", job,
				     NULL);
	if (interactive)
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
	gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);

	/* add event to the queue */
	gs_plugin_loader_add_event (plugin_loader, event);
}

/**
 * gs_plugin_loader_claim_error:
 * @plugin_loader: a #GsPluginLoader
 * @app: (nullable): a #GsApp for the event, or %NULL
 * @interactive: whether to set interactive flag
 * @error: a #GError to claim
 *
 * Convert the @error into a plugin event and add it to the queue.
 *
 * The %GS_PLUGIN_ERROR_CANCELLED and %G_IO_ERROR_CANCELLED errors
 * are automatically ignored.
 *
 * Since: 49
 **/
void
gs_plugin_loader_claim_error (GsPluginLoader *plugin_loader,
			      GsApp *app,
			      gboolean interactive,
			      const GError *error)
{
	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (error != NULL);

	gs_plugin_loader_claim_error_internal (plugin_loader, NULL, app, interactive, error);
}

/**
 * gs_plugin_loader_claim_job_error:
 * @plugin_loader: a #GsPluginLoader
 * @job: a #GsPluginJob for the @error
 * @app: (nullable): a #GsApp for the event, or %NULL
 * @error: a #GError to claim
 *
 * The same as gs_plugin_loader_claim_error(), only reads the information
 * from the @job.
 *
 * Since: 49
 **/
void
gs_plugin_loader_claim_job_error (GsPluginLoader *plugin_loader,
				  GsPluginJob *job,
				  GsApp *app,
				  const GError *error)
{
	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (GS_IS_PLUGIN_JOB (job));
	g_return_if_fail (error != NULL);

	gs_plugin_loader_claim_error_internal (plugin_loader,
		job,
		app,
		gs_plugin_job_get_interactive (job),
		error);
}

/**
 * gs_plugin_loader_run_adopt:
 * @plugin_loader: a #GsPluginLoader
 * @list: list of apps to try and adopt
 *
 * Call the gs_plugin_adopt_app() function on each plugin on each app in @list
 * to try and find the plugin which should manage each app.
 *
 * This function is intended to be used by internal gnome-software code.
 *
 * Since: 42
 */
void
gs_plugin_loader_run_adopt (GsPluginLoader *plugin_loader, GsAppList *list)
{
	guint i;
	guint j;

	/* go through each plugin in order */
	for (i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugin_loader->plugins, i);
		if (!gs_plugin_get_enabled (plugin))
			continue;
		for (j = 0; j < gs_app_list_length (list); j++) {
			GsApp *app = gs_app_list_index (list, j);

			if (gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD))
				continue;
			if (!gs_app_has_management_plugin (app, NULL))
				continue;

			gs_plugin_adopt_app (plugin, app);

			if (!gs_app_has_management_plugin (app, NULL)) {
				g_debug ("%s adopted %s",
					 gs_plugin_get_name (plugin),
					 gs_app_get_unique_id (app));
			}
		}
	}
	for (j = 0; j < gs_app_list_length (list); j++) {
		GsApp *app = gs_app_list_index (list, j);

		if (gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD))
			continue;
		if (!gs_app_has_management_plugin (app, NULL))
			continue;

		g_debug ("nothing adopted %s", gs_app_get_unique_id (app));
	}
}

static const gchar *
gs_plugin_loader_get_app_str (GsApp *app)
{
	const gchar *id;

	/* first try the actual id */
	id = gs_app_get_unique_id (app);
	if (id != NULL)
		return id;

	/* then try the source */
	id = gs_app_get_default_source (app);
	if (id != NULL)
		return id;

	/* lastly try the source id */
	id = gs_app_get_default_source_id (app);
	if (id != NULL)
		return id;

	/* urmmm */
	return "<invalid>";
}

gboolean
gs_plugin_loader_app_is_valid (GsApp               *app,
                               GsPluginRefineFlags  refine_flags)
{
	/* never show addons */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_ADDON) {
		g_debug ("app invalid as addon %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* never show CLI apps */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_CONSOLE_APP) {
		g_debug ("app invalid as console %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show unknown state */
	if (gs_app_get_state (app) == GS_APP_STATE_UNKNOWN) {
		g_debug ("app invalid as state unknown %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show unconverted unavailables */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_UNKNOWN &&
		gs_app_get_state (app) == GS_APP_STATE_UNAVAILABLE) {
		g_debug ("app invalid as unconverted unavailable %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show blocklisted apps */
	if (gs_app_has_quirk (app, GS_APP_QUIRK_HIDE_EVERYWHERE)) {
		g_debug ("app invalid as blocklisted %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* Don’t show parentally filtered apps unless they’re already
	 * installed. See the comments in gs-details-page.c for details. */
	if (!gs_app_is_installed (app) &&
	    gs_app_has_quirk (app, GS_APP_QUIRK_PARENTAL_FILTER)) {
		g_debug ("app invalid as parentally filtered %s",
		         gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show apps with hide-from-search quirk, unless they are already installed */
	if (!gs_app_is_installed (app) &&
	    gs_app_has_quirk (app, GS_APP_QUIRK_HIDE_FROM_SEARCH)) {
		g_debug ("app invalid as hide-from-search quirk set %s",
		         gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show sources, unless the caller explicitly allows them */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_REPOSITORY) {
		if ((refine_flags & GS_PLUGIN_REFINE_FLAGS_ALLOW_REPOSITORIES) != 0) {
			g_debug ("app allowed as source by flag %s",
				 gs_plugin_loader_get_app_str (app));
			return TRUE;
		}
		g_debug ("app invalid as source %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show unknown kind */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_UNKNOWN) {
		g_debug ("app invalid as kind unknown %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show unconverted packages in the application view */
	if (!(refine_flags & GS_PLUGIN_REFINE_FLAGS_ALLOW_PACKAGES) &&
	    gs_app_get_kind (app) == AS_COMPONENT_KIND_GENERIC &&
	    gs_app_get_special_kind (app) == GS_APP_SPECIAL_KIND_NONE) {
		g_debug ("app invalid as only a %s: %s",
			 as_component_kind_to_string (gs_app_get_kind (app)),
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* don't show apps that do not have the required details */
	if (gs_app_get_name (app) == NULL) {
		g_debug ("app invalid as no name %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}
	if (gs_app_get_summary (app) == NULL) {
		g_debug ("app invalid as no summary %s",
			 gs_plugin_loader_get_app_str (app));
		return FALSE;
	}

	/* ignore this crazy application */
	if (g_strcmp0 (gs_app_get_id (app), "gnome-system-monitor-kde.desktop") == 0) {
		g_debug ("Ignoring KDE version of %s", gs_app_get_id (app));
		return FALSE;
	}
	return TRUE;
}

gboolean
gs_plugin_loader_app_is_compatible (GsPluginLoader *plugin_loader,
                                    GsApp          *app)
{
	const gchar *tmp;
	guint i;

	/* search for any compatible projects */
	tmp = gs_app_get_project_group (app);
	if (tmp == NULL)
		return TRUE;
	for (i = 0; plugin_loader->compatible_projects[i] != NULL; i++) {
		if (g_strcmp0 (tmp,  plugin_loader->compatible_projects[i]) == 0)
			return TRUE;
	}
	g_debug ("removing incompatible %s from project group %s",
		 gs_app_get_id (app), gs_app_get_project_group (app));
	return FALSE;
}

/******************************************************************************/

typedef struct {
	gint64 begin_time_nsec;
	GsPluginJob *plugin_job;  /* (owned) */
	unsigned long event_handler_id;
	GArray *gens;  /* (owned) (element-type GsGens), the store's generations at dispatch */
	gchar *query;  /* (owned) (nullable), of the result set the store keeps for a list */
} JobProcessData;

static void
job_process_data_free (JobProcessData *data)
{
	g_clear_signal_handler (&data->event_handler_id, data->plugin_job);
	g_clear_object (&data->plugin_job);
	g_clear_pointer (&data->gens, g_array_unref);
	g_free (data->query);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (JobProcessData, job_process_data_free)

/**
 * gs_plugin_loader_job_process_finish:
 * @plugin_loader: A #GsPluginLoader
 * @res: a #GAsyncResult
 * @out_job: (out) (optional) (not nullable) (transfer full): return location
 *   for a pointer to the original #GsPluginJob, or %NULL to ignore
 * @error: A #GError, or %NULL
 *
 * Finish an asynchronous job started with gs_plugin_loader_job_process_async().
 *
 * The original job can be returned, for convenience, using @out_job. This
 * happens regardless of whether an error is returned.
 *
 * The results from the original job must be queried from the #GsPluginJob
 * object using methods specific to the job subclass.
 *
 * Return value: %TRUE on success, %FALSE otherwise
 * Since: 49
 **/
gboolean
gs_plugin_loader_job_process_finish (GsPluginLoader *plugin_loader,
				     GAsyncResult *res,
				     GsPluginJob **out_job,
				     GError **error)
{
	GTask *task;
	gboolean retval;
	JobProcessData *data;

	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), FALSE);
	g_return_val_if_fail (G_IS_TASK (res), FALSE);
	g_return_val_if_fail (g_task_is_valid (res, plugin_loader), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	task = G_TASK (res);
	data = g_task_get_task_data (task);

	if (out_job != NULL)
		*out_job = g_object_ref (data->plugin_job);

	/* Return cancelled if the task was cancelled and there is no other error set.
	 *
	 * This is needed because we set the task `check_cancellable` to FALSE,
	 * to be able to catch other errors such as timeout, but that means
	 * g_task_propagate_boolean() will ignore if the task was cancelled and only
	 * check if there was an error (i.e. g_task_return_*error*).
	 *
	 * We only do this if there is no error already set in the task (e.g.
	 * timeout) because in that case we want to return the existing error.
	 */
	if (!g_task_had_error (task)) {
		GCancellable *cancellable = g_task_get_cancellable (task);

		if (g_cancellable_set_error_if_cancelled (cancellable, error)) {
			gs_utils_error_convert_gio (error);
			return FALSE;
		}
	}

	retval = g_task_propagate_boolean (task, error);
	gs_utils_error_convert_gio (error);
	return retval;
}

/******************************************************************************/

gboolean
gs_plugin_loader_get_allow_updates (GsPluginLoader *plugin_loader)
{
	GHashTableIter iter;
	gpointer value;

	/* nothing */
	if (g_hash_table_size (plugin_loader->disallow_updates) == 0)
		return TRUE;

	/* list */
	g_hash_table_iter_init (&iter, plugin_loader->disallow_updates);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		const gchar *reason = value;
		g_debug ("managed updates inhibited by %s", reason);
	}
	return FALSE;
}

static void
add_pending_objects_cb (gpointer key,
			gpointer value,
			gpointer user_data)
{
	const GsJobRecord *job = value;
	GsPluginLoader *plugin_loader = ((gpointer *) user_data)[0];
	GsAppList *list = ((gpointer *) user_data)[1];

	if (job->kind != GS_JOB_KIND_INSTALL && job->kind != GS_JOB_KIND_UNINSTALL)
		return;
	for (guint i = 0; i < job->keys->len; i++) {
		g_autoptr(GsApp) app = gs_store_dup_object (plugin_loader->store,
							    g_ptr_array_index (job->keys, i));

		if (app != NULL)
			gs_app_list_add (list, app);
	}
}

/**
 * gs_plugin_loader_get_pending:
 * @plugin_loader: a #GsPluginLoader
 *
 * Get the apps with an install or uninstall job in the store, whether it
 * runs, waits or is queued for the network. Main thread only.
 *
 * Returns: (transfer full): the apps, possibly empty
 */
GsAppList *
gs_plugin_loader_get_pending (GsPluginLoader *plugin_loader)
{
	GsAppList *list = gs_app_list_new ();
	gpointer data[] = { plugin_loader, list };

	gs_state_foreach_job (gs_store_get_state (plugin_loader->store), add_pending_objects_cb, data);
	return list;
}

gboolean
gs_plugin_loader_get_enabled (GsPluginLoader *plugin_loader,
			      const gchar *plugin_name)
{
	GsPlugin *plugin;
	plugin = gs_plugin_loader_find_plugin (plugin_loader, plugin_name);
	if (plugin == NULL)
		return FALSE;
	return gs_plugin_get_enabled (plugin);
}

/**
 * gs_plugin_loader_get_events:
 * @plugin_loader: A #GsPluginLoader
 *
 * Gets all plugin events, even ones that are not active or visible anymore.
 *
 * Returns: (transfer container) (element-type GsPluginEvent): events
 **/
GPtrArray *
gs_plugin_loader_get_events (GsPluginLoader *plugin_loader)
{
	GPtrArray *events = g_ptr_array_new_with_free_func ((GDestroyNotify) g_object_unref);
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&plugin_loader->events_by_id_mutex);
	GHashTableIter iter;
	gpointer key, value;

	/* just add everything */
	g_hash_table_iter_init (&iter, plugin_loader->events_by_id);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		const gchar *id = key;
		GsPluginEvent *event = value;
		if (event == NULL) {
			g_warning ("failed to get event for '%s'", id);
			continue;
		}
		g_ptr_array_add (events, g_object_ref (event));
	}
	return events;
}

/**
 * gs_plugin_loader_get_event_default:
 * @plugin_loader: A #GsPluginLoader
 *
 * Gets an active plugin event where active means that it was not been
 * already dismissed by the user.
 *
 * Returns: (transfer full): a #GsPluginEvent, or %NULL for none
 **/
GsPluginEvent *
gs_plugin_loader_get_event_default (GsPluginLoader *plugin_loader)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&plugin_loader->events_by_id_mutex);
	GHashTableIter iter;
	gpointer key, value;

	/* just add everything */
	g_hash_table_iter_init (&iter, plugin_loader->events_by_id);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		const gchar *id = key;
		GsPluginEvent *event = value;
		if (event == NULL) {
			g_warning ("failed to get event for '%s'", id);
			continue;
		}
		if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INVALID))
			return g_object_ref (event);
	}
	return NULL;
}

/**
 * gs_plugin_loader_remove_events:
 * @plugin_loader: A #GsPluginLoader
 *
 * Removes all plugin events from the loader. This function should only be
 * called from the tests.
 **/
void
gs_plugin_loader_remove_events (GsPluginLoader *plugin_loader)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&plugin_loader->events_by_id_mutex);
	g_hash_table_remove_all (plugin_loader->events_by_id);
}

/* Could be called in any thread. */
static void
gs_plugin_loader_report_event_cb (GsPlugin *plugin,
				  GsPluginEvent *event,
				  GsPluginLoader *plugin_loader)
{
	GsPluginJob *plugin_job = gs_plugin_event_get_job (event);
	if (plugin_job != NULL && gs_plugin_job_get_interactive (plugin_job))
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
	gs_plugin_loader_add_event (plugin_loader, event);
}

typedef struct {
	GsPluginLoader *plugin_loader; /* (not owned) */
	GsPlugin *plugin; /* owned */
	gboolean allow_updates;
} AllowUpdatesData;

static void
allow_updates_data_free (AllowUpdatesData *data)
{
	g_clear_object (&data->plugin);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (AllowUpdatesData, allow_updates_data_free)

static gboolean
gs_plugin_loader_allow_updates_idle_cb (gpointer user_data)
{
	AllowUpdatesData *data = user_data;
	GsPluginLoader *plugin_loader = data->plugin_loader;
	GsPlugin *plugin = data->plugin;
	gboolean allow_updates = data->allow_updates;
	gboolean changed = FALSE;
	gboolean keep_current_source = G_SOURCE_REMOVE;

	/* plugin now allowing gnome-software to show updates panel */
	if (allow_updates) {
		if (g_hash_table_remove (plugin_loader->disallow_updates, plugin)) {
			g_debug ("plugin %s no longer inhibited managed updates",
				 gs_plugin_get_name (plugin));
			changed = TRUE;
		}

	/* plugin preventing the updates panel from being shown */
	} else {
		if (g_hash_table_replace (plugin_loader->disallow_updates,
					  (gpointer) plugin,
					  (gpointer) gs_plugin_get_name (plugin))) {
			g_debug ("plugin %s inhibited managed updates",
				 gs_plugin_get_name (plugin));
			changed = TRUE;
		}
	}

	/* notify display layer */
	if (changed)
		g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_ALLOW_UPDATES]);

	gs_plugin_loader_clean_idle_queue (plugin_loader, keep_current_source);

	return keep_current_source;
}

static void
gs_plugin_loader_allow_updates_cb (GsPlugin *plugin,
				   gboolean allow_updates,
				   GsPluginLoader *plugin_loader)
{
	g_autoptr(AllowUpdatesData) data = NULL;

	data = g_new0 (AllowUpdatesData, 1);
	data->plugin_loader = plugin_loader;
	data->plugin = g_object_ref (plugin);
	data->allow_updates = allow_updates;

	gs_plugin_loader_queue_idle_callback (plugin_loader,
					      gs_plugin_loader_allow_updates_idle_cb,
					      g_steal_pointer (&data),
					      (GDestroyNotify) allow_updates_data_free);
}

static void
gs_plugin_loader_basic_auth_start_cb (GsPlugin *plugin,
                                      const gchar *remote,
                                      const gchar *realm,
                                      GCallback callback,
                                      gpointer user_data,
                                      GsPluginLoader *plugin_loader)
{
	g_debug ("emitting basic-auth-start %s", realm);
	g_signal_emit (plugin_loader,
		       signals[SIGNAL_BASIC_AUTH_START], 0,
		       remote,
		       realm,
		       callback,
		       user_data);
}

static gboolean
gs_plugin_loader_ask_untrusted_cb (GsPlugin *plugin,
				   const gchar *title,
				   const gchar *msg,
				   const gchar *details,
				   const gchar *accept_label,
				   GsPluginLoader *plugin_loader)
{
	gboolean accepts = FALSE;
	g_debug ("emitting ask-untrusted title:'%s', msg:'%s' details:'%s' accept-label:'%s'", title, msg, details, accept_label);
	g_signal_emit (plugin_loader,
		       signals[SIGNAL_ASK_UNTRUSTED], 0,
		       title, msg, details, accept_label, &accepts);
	return accepts;
}

static GsSourceId
gs_plugin_loader_source_of (GsPluginLoader *plugin_loader,
			    GsPlugin       *plugin)
{
	return gs_store_register_source (plugin_loader->store, gs_plugin_get_name (plugin));
}

/* Tells the store the data of @plugin changed because that of @cause did,
 * which is how every view learns about it (ARCHITECTURE.md, 9.5) */
static void
gs_plugin_loader_post_source_changed_by (GsPluginLoader  *plugin_loader,
					 GsPlugin        *plugin,
					 GsSourceChanged  what,
					 GsPlugin        *cause)
{
	gs_store_post (plugin_loader->store,
		       gs_msg_new_source_changed_by (gs_plugin_loader_source_of (plugin_loader, plugin),
						     what,
						     gs_plugin_loader_source_of (plugin_loader, cause)));
}

static void
gs_plugin_loader_post_source_changed (GsPluginLoader  *plugin_loader,
				      GsPlugin        *plugin,
				      GsSourceChanged  what)
{
	gs_plugin_loader_post_source_changed_by (plugin_loader, plugin, what, plugin);
}

static void
gs_plugin_loader_job_updates_changed_cb (GsPlugin *plugin,
					 GsPluginLoader *plugin_loader)
{
	/* the store loads the list of updates again when a view watches it,
	 * and the Updates page tells the list changed from its keys */
	gs_plugin_loader_post_source_changed (plugin_loader, plugin, GS_SOURCE_CHANGED_INSTALL);
}

/* A plugin's data changed. This is the only way a change reaches the
 * views: the store loads again what they watch (ARCHITECTURE.md, 9.5), so
 * a burst of reloads during a load costs one more load of each query
 * shown, not one per reload. */
static void
gs_plugin_loader_reload_cb (GsPlugin *in_plugin,
			    GsPluginLoader *plugin_loader)
{
	/* the plugin posts this only after its caches reflect the change */
	gs_plugin_loader_post_source_changed (plugin_loader, in_plugin,
					      GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL);

	/* Let also the plugins know that the reload had been initiated;
	   The GsPluginClass::reload is a signal function, but its default
	   implementation can be used to notify the plugin. Such a plugin
	   drops what it read (AppStream its silo), so its data changed too. */
	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugin_loader->plugins, i);
		GsPluginClass *plugin_class = GS_PLUGIN_GET_CLASS (plugin);
		if (plugin != in_plugin && plugin_class != NULL && plugin_class->reload != NULL) {
			g_signal_handlers_block_by_func (plugin, gs_plugin_loader_reload_cb, plugin_loader);
			plugin_class->reload (plugin);
			g_signal_handlers_unblock_by_func (plugin, gs_plugin_loader_reload_cb, plugin_loader);
			gs_plugin_loader_post_source_changed_by (plugin_loader, plugin,
								 GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL,
								 in_plugin);
		}
	}
}

static void
gs_plugin_loader_repository_changed_cb (GsPlugin *plugin,
					GsApp *repository,
					GsPluginLoader *plugin_loader)
{
	GApplication *application = g_application_get_default ();
	GsPlugin *appstream;

	/* Can be NULL when running the tests */
	if (application) {
		g_signal_emit_by_name (application,
			"repository-changed",
			repository);
	}

	/* the apps of the repository change state, not what is known about
	 * them; AppStream has updated the state it caches for them above */
	gs_plugin_loader_post_source_changed (plugin_loader, plugin, GS_SOURCE_CHANGED_INSTALL);
	appstream = gs_plugin_loader_find_plugin (plugin_loader, "appstream");
	if (appstream != NULL && appstream != plugin)
		gs_plugin_loader_post_source_changed_by (plugin_loader, appstream, GS_SOURCE_CHANGED_INSTALL, plugin);
}

static void
gs_plugin_loader_open_plugin (GsPluginLoader *plugin_loader,
			      const gchar *filename)
{
	GsPlugin *plugin;
	g_autoptr(GError) error = NULL;

	/* create plugin from file */
	plugin = gs_plugin_create (filename,
				   plugin_loader->cpu_priority,
				   plugin_loader->session_bus_connection,
				   plugin_loader->system_bus_connection,
				   &error);
	if (plugin == NULL) {
		g_warning ("Failed to load %s: %s", filename, error->message);
		return;
	}
	g_signal_connect (plugin, "updates-changed",
			  G_CALLBACK (gs_plugin_loader_job_updates_changed_cb),
			  plugin_loader);
	g_signal_connect (plugin, "reload",
			  G_CALLBACK (gs_plugin_loader_reload_cb),
			  plugin_loader);
	g_signal_connect (plugin, "basic-auth-start",
			  G_CALLBACK (gs_plugin_loader_basic_auth_start_cb),
			  plugin_loader);
	g_signal_connect (plugin, "report-event",
			  G_CALLBACK (gs_plugin_loader_report_event_cb),
			  plugin_loader);
	g_signal_connect (plugin, "allow-updates",
			  G_CALLBACK (gs_plugin_loader_allow_updates_cb),
			  plugin_loader);
	g_signal_connect (plugin, "repository-changed",
			  G_CALLBACK (gs_plugin_loader_repository_changed_cb),
			  plugin_loader);
	g_signal_connect (plugin, "ask-untrusted",
			  G_CALLBACK (gs_plugin_loader_ask_untrusted_cb),
			  plugin_loader);
	gs_plugin_set_language (plugin, plugin_loader->language);
	gs_plugin_set_scale (plugin, gs_plugin_loader_get_scale (plugin_loader));
	gs_plugin_set_network_monitor (plugin, plugin_loader->network_monitor);

	g_object_bind_property (plugin_loader, "cpu-priority", plugin, "cpu-priority", G_BINDING_DEFAULT);

	g_debug ("opened plugin %s: %s", filename, gs_plugin_get_name (plugin));
	gs_store_register_source (plugin_loader->store, gs_plugin_get_name (plugin));

	/* add to array */
	g_ptr_array_add (plugin_loader->plugins, plugin);
}

static void
gs_plugin_loader_remove_all_plugins (GsPluginLoader *plugin_loader)
{
	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = GS_PLUGIN (plugin_loader->plugins->pdata[i]);
		g_signal_handlers_disconnect_by_data (plugin, plugin_loader);
	}

	g_ptr_array_set_size (plugin_loader->plugins, 0);
}

void
gs_plugin_loader_set_scale (GsPluginLoader *plugin_loader, guint scale)
{
	/* save globally, and update each plugin */
	plugin_loader->scale = scale;
	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugin_loader->plugins, i);
		gs_plugin_set_scale (plugin, scale);
	}

	if (plugin_loader->icon_downloader != NULL)
		g_object_set (G_OBJECT (plugin_loader->icon_downloader), "scale", scale, NULL);
}

guint
gs_plugin_loader_get_scale (GsPluginLoader *plugin_loader)
{
	return plugin_loader->scale;
}

void
gs_plugin_loader_add_location (GsPluginLoader *plugin_loader, const gchar *location)
{
	for (guint i = 0; i < plugin_loader->locations->len; i++) {
		const gchar *location_tmp = g_ptr_array_index (plugin_loader->locations, i);
		if (g_strcmp0 (location_tmp, location) == 0)
			return;
	}
	g_info ("adding plugin location %s", location);
	g_ptr_array_add (plugin_loader->locations, g_strdup (location));
}

static gint
gs_plugin_loader_plugin_sort_fn (gconstpointer a, gconstpointer b)
{
	GsPlugin *pa = *((GsPlugin **) a);
	GsPlugin *pb = *((GsPlugin **) b);
	if (gs_plugin_get_order (pa) < gs_plugin_get_order (pb))
		return -1;
	if (gs_plugin_get_order (pa) > gs_plugin_get_order (pb))
		return 1;
	return g_strcmp0 (gs_plugin_get_name (pa), gs_plugin_get_name (pb));
}

static void
gs_plugin_loader_software_app_created_cb (GObject *source_object,
					  GAsyncResult *result,
					  gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GsPluginEvent) event = NULL;
	g_autoptr(GError) error = NULL;

	app = gs_plugin_loader_app_create_finish (plugin_loader, result, NULL);

	g_set_error_literal (&error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_RESTART_REQUIRED,
			     "A restart is required");
	event = gs_plugin_event_new ("app", app,
				     "error", error,
				     NULL);
	gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);

	gs_plugin_loader_add_event (plugin_loader, event);
}

static void
gs_plugin_loader_plugin_dir_changed_cb (GFileMonitor *monitor,
					GFile *file,
					GFile *other_file,
					GFileMonitorEvent event_type,
					GsPluginLoader *plugin_loader)
{
	/* already triggered */
	if (plugin_loader->plugin_dir_dirty)
		return;

	gs_plugin_loader_app_create_async (plugin_loader, "system/*/*/org.gnome.Software.desktop/*",
		NULL, gs_plugin_loader_software_app_created_cb, NULL);

	plugin_loader->plugin_dir_dirty = TRUE;
}

void
gs_plugin_loader_clear_caches (GsPluginLoader *plugin_loader)
{
	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugin_loader->plugins, i);
		gs_plugin_cache_invalidate (plugin);
	}
}

static void
gs_plugin_loader_remove_all_file_monitors (GsPluginLoader *plugin_loader)
{
	for (guint i = 0; i < plugin_loader->file_monitors->len; i++) {
		GFileMonitor *file_monitor = G_FILE_MONITOR (plugin_loader->file_monitors->pdata[i]);

		g_signal_handlers_disconnect_by_data (file_monitor, plugin_loader);
		g_file_monitor_cancel (file_monitor);
	}

	g_ptr_array_set_size (plugin_loader->file_monitors, 0);
}

typedef struct {
	GsPluginLoader *plugin_loader;  /* (unowned) */
	GMainContext *context;  /* (owned) */
	guint n_pending;
} ShutdownData;

static void plugin_shutdown_cb (GObject      *source_object,
                                GAsyncResult *result,
                                gpointer      user_data);
static void icon_downloader_shutdown_cb (GObject      *source_object,
                                         GAsyncResult *result,
                                         gpointer      user_data);

/**
 * gs_plugin_loader_shutdown:
 * @plugin_loader: a #GsPluginLoader
 * @cancellable: a #GCancellable, or %NULL
 *
 * Shut down the plugins, and stop the threads of the loader itself: the icon
 * downloader, and the preload of the TLS database. Once it returns, none of
 * them is working any more, so the process can exit.
 *
 * This blocks until the operation is complete. It may be refactored in future
 * to be asynchronous. Calling it again does nothing, until the plugins are
 * set up again.
 *
 * Since: 42
 */
void
gs_plugin_loader_shutdown (GsPluginLoader *plugin_loader,
                           GCancellable   *cancellable)
{
	ShutdownData shutdown_data;

	shutdown_data.plugin_loader = plugin_loader;
	shutdown_data.n_pending = 1;  /* incremented until all operations have been started */
	shutdown_data.context = g_main_context_new ();

	g_main_context_push_thread_default (shutdown_data.context);

	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = GS_PLUGIN (plugin_loader->plugins->pdata[i]);

		/* A plugin whose setup failed is disabled, but its setup may
		 * have started a worker thread, which has to be stopped. */
		if (!gs_plugin_get_enabled (plugin) &&
		    !g_hash_table_contains (plugin_loader->set_up_plugins, plugin))
			continue;

		gs_plugin_shutdown_async (plugin, cancellable, plugin_shutdown_cb, &shutdown_data);
		shutdown_data.n_pending++;
	}

	if (plugin_loader->icon_downloader != NULL) {
		shutdown_data.n_pending++;
		gs_icon_downloader_shutdown_async (plugin_loader->icon_downloader, cancellable, icon_downloader_shutdown_cb, &shutdown_data);
	}

	/* Wait for shutdown to complete in all plugins. */
	shutdown_data.n_pending--;

	while (shutdown_data.n_pending > 0)
		g_main_context_iteration (shutdown_data.context, TRUE);

	g_main_context_pop_thread_default (shutdown_data.context);
	g_clear_pointer (&shutdown_data.context, g_main_context_unref);

	/* Clear some internal data structures. */
	g_hash_table_remove_all (plugin_loader->set_up_plugins);
	gs_plugin_loader_remove_all_plugins (plugin_loader);
	gs_plugin_loader_remove_all_file_monitors (plugin_loader);
	plugin_loader->setup_complete = FALSE;
	g_clear_object (&plugin_loader->setup_complete_cancellable);
	plugin_loader->setup_complete_cancellable = g_cancellable_new ();
	g_clear_object (&plugin_loader->icon_downloader);

	/* the process may exit next, which p11-kit must not do under it */
	if (plugin_loader->tls_preload_thread != NULL)
		g_thread_join (g_steal_pointer (&plugin_loader->tls_preload_thread));
}

static void
plugin_shutdown_cb (GObject      *source_object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
	GsPlugin *plugin = GS_PLUGIN (source_object);
	ShutdownData *data = user_data;
	g_autoptr(GError) local_error = NULL;

	if (!gs_plugin_shutdown_finish (plugin, result, &local_error)) {
		g_debug ("disabling %s as shutdown failed: %s",
			 gs_plugin_get_name (plugin),
			 local_error->message);
		gs_plugin_set_enabled (plugin, FALSE);
	}

	/* Indicate this plugin has finished shutting down. */
	data->n_pending--;
	g_main_context_wakeup (data->context);
}

static void
icon_downloader_shutdown_cb (GObject      *source_object,
                             GAsyncResult *result,
                             gpointer      user_data)
{
	GsIconDownloader *icon_downloader = GS_ICON_DOWNLOADER (source_object);
	ShutdownData *data = user_data;
	g_autoptr(GError) local_error = NULL;

	if (!gs_icon_downloader_shutdown_finish (icon_downloader, result, &local_error))
		g_debug ("Failed to shutdown icon downloader: %s", local_error->message);

	/* Indicate this has finished shutting down. */
	data->n_pending--;
	g_main_context_wakeup (data->context);
}

static gint
gs_plugin_loader_path_sort_fn (gconstpointer a, gconstpointer b)
{
	const gchar *sa = *((const gchar **) a);
	const gchar *sb = *((const gchar **) b);
	return g_strcmp0 (sa, sb);
}

static GPtrArray *
gs_plugin_loader_find_plugins (const gchar *path, GError **error)
{
	const gchar *fn_tmp;
	g_autoptr(GPtrArray) fns = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GDir) dir = g_dir_open (path, 0, error);
	if (dir == NULL)
		return NULL;
	while ((fn_tmp = g_dir_read_name (dir)) != NULL) {
		if (!g_str_has_suffix (fn_tmp, ".so"))
			continue;
		g_ptr_array_add (fns, g_build_filename (path, fn_tmp, NULL));
	}
	g_ptr_array_sort (fns, gs_plugin_loader_path_sort_fn);
	return g_steal_pointer (&fns);
}

typedef struct {
	guint n_pending;
	gchar **allowlist;
	gchar **blocklist;
#ifdef HAVE_SYSPROF
	gint64 setup_begin_time_nsec;
	gint64 plugins_begin_time_nsec;
#endif
} SetupData;

static void
setup_data_free (SetupData *data)
{
	g_clear_pointer (&data->allowlist, g_strfreev);
	g_clear_pointer (&data->blocklist, g_strfreev);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (SetupData, setup_data_free)

static void get_session_bus_cb (GObject      *object,
                                GAsyncResult *result,
                                gpointer      user_data);
static void get_system_bus_cb (GObject      *object,
                               GAsyncResult *result,
                               gpointer      user_data);
static void finish_setup_get_bus (GTask *task);
static void plugin_setup_cb (GObject      *source_object,
                             GAsyncResult *result,
                             gpointer      user_data);
static void finish_setup_op (GTask *task);

/* Mark the asynchronous setup operation as complete. This will notify any
 * waiting tasks by cancelling the #GCancellable. It’s safe to clear the
 * #GCancellable as each waiting task holds its own reference. */
static void
notify_setup_complete (GsPluginLoader *plugin_loader)
{
	plugin_loader->setup_complete = TRUE;
	g_cancellable_cancel (plugin_loader->setup_complete_cancellable);
	g_clear_object (&plugin_loader->setup_complete_cancellable);

	g_assert (plugin_loader->icon_downloader == NULL);
	/* Currently a 160px icon is needed for #GsFeatureTile, at most.
	   Scaling is applied inside the downloader. */
	plugin_loader->icon_downloader = gs_icon_downloader_new (plugin_loader->icon_downloader_soup_session, 160);
	gs_icon_downloader_set_store (plugin_loader->icon_downloader, plugin_loader->store);
}

/**
 * gs_plugin_loader_setup_async:
 * @plugin_loader: a #GsPluginLoader
 * @allowlist: list of plugin names, or %NULL
 * @blocklist: list of plugin names, or %NULL
 * @cancellable: A #GCancellable, or %NULL
 * @callback: callback to indicate completion of the asynchronous operation
 * @user_data: data to pass to @callback
 *
 * Sets up the plugin loader ready for use.
 *
 * Since: 42
 */
void
gs_plugin_loader_setup_async (GsPluginLoader      *plugin_loader,
                              const gchar * const *allowlist,
                              const gchar * const *blocklist,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data)
{
	SetupData *setup_data;
	g_autoptr(SetupData) setup_data_owned = NULL;
	g_autoptr(GTask) task = NULL;
#ifdef HAVE_SYSPROF
	gint64 begin_time_nsec G_GNUC_UNUSED = SYSPROF_CAPTURE_CURRENT_TIME;
#endif

	task = g_task_new (plugin_loader, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_loader_setup_async);

	/* If setup is already complete, return immediately. */
	if (plugin_loader->setup_complete) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	/* Setup data closure. */
	setup_data = setup_data_owned = g_new0 (SetupData, 1);
	setup_data->allowlist = g_strdupv ((gchar **) allowlist);
	setup_data->blocklist = g_strdupv ((gchar **) blocklist);
#ifdef HAVE_SYSPROF
	setup_data->setup_begin_time_nsec = begin_time_nsec;
#endif

	g_task_set_task_data (task, g_steal_pointer (&setup_data_owned), (GDestroyNotify) setup_data_free);

	/* Connect to D-Bus if connections haven’t been provided at construction
	 * time. */
	if (plugin_loader->session_bus_connection == NULL)
		g_bus_get (G_BUS_TYPE_SESSION, cancellable, get_session_bus_cb, g_object_ref (task));
	if (plugin_loader->system_bus_connection == NULL)
		g_bus_get (G_BUS_TYPE_SYSTEM, cancellable, get_system_bus_cb, g_object_ref (task));

	finish_setup_get_bus (task);
}

static void
get_session_bus_cb (GObject      *object,
                    GAsyncResult *result,
                    gpointer      user_data)
{
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
	GsPluginLoader *plugin_loader = g_task_get_source_object (task);
	g_autoptr(GError) local_error = NULL;

	plugin_loader->session_bus_connection = g_bus_get_finish (result, &local_error);
	if (plugin_loader->session_bus_connection == NULL) {
		notify_setup_complete (plugin_loader);
		g_prefix_error_literal (&local_error, "Error getting session bus: ");
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_SESSION_BUS_CONNECTION]);

	finish_setup_get_bus (task);
}

static void
get_system_bus_cb (GObject      *object,
                   GAsyncResult *result,
                   gpointer      user_data)
{
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
	GsPluginLoader *plugin_loader = g_task_get_source_object (task);
	g_autoptr(GError) local_error = NULL;

	plugin_loader->system_bus_connection = g_bus_get_finish (result, &local_error);
	if (plugin_loader->system_bus_connection == NULL) {
		notify_setup_complete (plugin_loader);
		g_prefix_error_literal (&local_error, "Error getting system bus: ");
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_SYSTEM_BUS_CONNECTION]);

	finish_setup_get_bus (task);
}

static void
finish_setup_get_bus (GTask *task)
{
	SetupData *data = g_task_get_task_data (task);
	GsPluginLoader *plugin_loader = g_task_get_source_object (task);
	GCancellable *cancellable = g_task_get_cancellable (task);
	const gchar *plugin_name;
	gboolean changes;
	GPtrArray *deps;
	GsPlugin *dep;
	GsPlugin *plugin;
	guint dep_loop_check = 0;
	guint i;
	guint j;
	g_autoptr(GPtrArray) locations = NULL;
	g_autoptr(GError) local_error = NULL;

	/* Wait until we’ve got all the buses we need. */
	if (plugin_loader->session_bus_connection == NULL ||
	    plugin_loader->system_bus_connection == NULL)
		return;

	/* use the default, but this requires a 'make install' */
	if (plugin_loader->locations->len == 0) {
		g_autofree gchar *filename = NULL;
		filename = g_strdup_printf ("plugins-%s", GS_PLUGIN_API_VERSION);
		locations = g_ptr_array_new_with_free_func (g_free);
		g_ptr_array_add (locations, g_build_filename (LIBDIR, "gnome-software", filename, NULL));
	} else {
		locations = g_ptr_array_ref (plugin_loader->locations);
	}

	for (i = 0; i < locations->len; i++) {
		GFileMonitor *monitor;
		const gchar *location = g_ptr_array_index (locations, i);
		g_autoptr(GFile) plugin_dir = g_file_new_for_path (location);
		g_debug ("monitoring plugin location %s", location);
		monitor = g_file_monitor_directory (plugin_dir,
						    G_FILE_MONITOR_NONE,
						    cancellable,
						    &local_error);
		if (monitor == NULL) {
			notify_setup_complete (plugin_loader);
			g_task_return_error (task, g_steal_pointer (&local_error));
			return;
		}

		g_signal_connect (monitor, "changed",
				  G_CALLBACK (gs_plugin_loader_plugin_dir_changed_cb), plugin_loader);
		g_ptr_array_add (plugin_loader->file_monitors, monitor);
	}

	/* search for plugins */
	for (i = 0; i < locations->len; i++) {
		const gchar *location = g_ptr_array_index (locations, i);
		g_autoptr(GPtrArray) fns = NULL;

		/* search in the plugin directory for plugins */
		g_debug ("searching for plugins in %s", location);
		fns = gs_plugin_loader_find_plugins (location, &local_error);
		if (fns == NULL) {
			notify_setup_complete (plugin_loader);
			g_task_return_error (task, g_steal_pointer (&local_error));
			return;
		}

		for (j = 0; j < fns->len; j++) {
			const gchar *fn = g_ptr_array_index (fns, j);
			gs_plugin_loader_open_plugin (plugin_loader, fn);
		}
	}

	/* optional allowlist */
	if (data->allowlist != NULL) {
		for (i = 0; i < plugin_loader->plugins->len; i++) {
			gboolean ret;
			plugin = g_ptr_array_index (plugin_loader->plugins, i);
			if (!gs_plugin_get_enabled (plugin))
				continue;
			ret = g_strv_contains ((const gchar * const *) data->allowlist,
					       gs_plugin_get_name (plugin));
			if (!ret) {
				g_debug ("%s not in allowlist, disabling",
					 gs_plugin_get_name (plugin));
			}
			gs_plugin_set_enabled (plugin, ret);
		}
	}

	/* optional blocklist */
	if (data->blocklist != NULL) {
		for (i = 0; i < plugin_loader->plugins->len; i++) {
			gboolean ret;
			plugin = g_ptr_array_index (plugin_loader->plugins, i);
			if (!gs_plugin_get_enabled (plugin))
				continue;
			ret = g_strv_contains ((const gchar * const *) data->blocklist,
					       gs_plugin_get_name (plugin));
			if (ret)
				gs_plugin_set_enabled (plugin, FALSE);
		}
	}

	/* order by deps */
	do {
		changes = FALSE;
		for (i = 0; i < plugin_loader->plugins->len; i++) {
			plugin = g_ptr_array_index (plugin_loader->plugins, i);
			deps = gs_plugin_get_rules (plugin, GS_PLUGIN_RULE_RUN_AFTER);
			for (j = 0; j < deps->len && !changes; j++) {
				plugin_name = g_ptr_array_index (deps, j);
				dep = gs_plugin_loader_find_plugin (plugin_loader,
								    plugin_name);
				if (dep == NULL) {
					g_debug ("cannot find plugin '%s' "
						 "requested by '%s'",
						 plugin_name,
						 gs_plugin_get_name (plugin));
					continue;
				}
				if (!gs_plugin_get_enabled (dep))
					continue;
				if (gs_plugin_get_order (plugin) <= gs_plugin_get_order (dep)) {
					gs_plugin_set_order (plugin, gs_plugin_get_order (dep) + 1);
					changes = TRUE;
				}
			}
		}
		for (i = 0; i < plugin_loader->plugins->len; i++) {
			plugin = g_ptr_array_index (plugin_loader->plugins, i);
			deps = gs_plugin_get_rules (plugin, GS_PLUGIN_RULE_RUN_BEFORE);
			for (j = 0; j < deps->len && !changes; j++) {
				plugin_name = g_ptr_array_index (deps, j);
				dep = gs_plugin_loader_find_plugin (plugin_loader,
								    plugin_name);
				if (dep == NULL) {
					g_debug ("cannot find plugin '%s' "
						 "requested by '%s'",
						 plugin_name,
						 gs_plugin_get_name (plugin));
					continue;
				}
				if (!gs_plugin_get_enabled (dep))
					continue;
				if (gs_plugin_get_order (plugin) >= gs_plugin_get_order (dep)) {
					gs_plugin_set_order (dep, gs_plugin_get_order (plugin) + 1);
					changes = TRUE;
				}
			}
		}

		/* check we're not stuck */
		if (dep_loop_check++ > 100) {
			notify_setup_complete (plugin_loader);
			g_task_return_new_error (task,
						 GS_PLUGIN_ERROR,
						 GS_PLUGIN_ERROR_PLUGIN_DEPSOLVE_FAILED,
						 "got stuck in dep loop");
			return;
		}
	} while (changes);

	/* check for conflicts */
	for (i = 0; i < plugin_loader->plugins->len; i++) {
		plugin = g_ptr_array_index (plugin_loader->plugins, i);
		if (!gs_plugin_get_enabled (plugin))
			continue;
		deps = gs_plugin_get_rules (plugin, GS_PLUGIN_RULE_CONFLICTS);
		for (j = 0; j < deps->len && !changes; j++) {
			plugin_name = g_ptr_array_index (deps, j);
			dep = gs_plugin_loader_find_plugin (plugin_loader,
							    plugin_name);
			if (dep == NULL)
				continue;
			if (!gs_plugin_get_enabled (dep))
				continue;
			g_debug ("disabling %s as conflicts with %s",
				 gs_plugin_get_name (dep),
				 gs_plugin_get_name (plugin));
			gs_plugin_set_enabled (dep, FALSE);
		}
	}

	/* sort by order */
	g_ptr_array_sort (plugin_loader->plugins,
			  gs_plugin_loader_plugin_sort_fn);

	/* assign priority values */
	do {
		changes = FALSE;
		for (i = 0; i < plugin_loader->plugins->len; i++) {
			plugin = g_ptr_array_index (plugin_loader->plugins, i);
			deps = gs_plugin_get_rules (plugin, GS_PLUGIN_RULE_BETTER_THAN);
			for (j = 0; j < deps->len && !changes; j++) {
				plugin_name = g_ptr_array_index (deps, j);
				dep = gs_plugin_loader_find_plugin (plugin_loader,
								    plugin_name);
				if (dep == NULL) {
					g_debug ("cannot find plugin '%s' "
						 "requested by '%s'",
						 plugin_name,
						 gs_plugin_get_name (plugin));
					continue;
				}
				if (!gs_plugin_get_enabled (dep))
					continue;
				if (gs_plugin_get_priority (plugin) <= gs_plugin_get_priority (dep)) {
					gs_plugin_set_priority (plugin, gs_plugin_get_priority (dep) + 1);
					changes = TRUE;
				}
			}
		}

		/* check we're not stuck */
		if (dep_loop_check++ > 100) {
			notify_setup_complete (plugin_loader);
			g_task_return_new_error (task,
						 GS_PLUGIN_ERROR,
						 GS_PLUGIN_ERROR_PLUGIN_DEPSOLVE_FAILED,
						 "got stuck in priority loop");
			return;
		}
	} while (changes);

	/* run setup */
	data->n_pending = 1;  /* incremented until all operations have been started */
#ifdef HAVE_SYSPROF
	data->plugins_begin_time_nsec = SYSPROF_CAPTURE_CURRENT_TIME;
#endif

	for (i = 0; i < plugin_loader->plugins->len; i++) {
		plugin = GS_PLUGIN (plugin_loader->plugins->pdata[i]);

		if (!gs_plugin_get_enabled (plugin))
			continue;

		if (GS_PLUGIN_GET_CLASS (plugin)->setup_async != NULL) {
			g_hash_table_add (plugin_loader->set_up_plugins, plugin);
			data->n_pending++;
			GS_PLUGIN_GET_CLASS (plugin)->setup_async (plugin, cancellable,
								   plugin_setup_cb, g_object_ref (task));
		}
	}

	finish_setup_op (task);
}

static void
plugin_setup_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GsPlugin *plugin = GS_PLUGIN (source_object);
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
	g_autoptr(GError) local_error = NULL;
#ifdef HAVE_SYSPROF
	SetupData *data = g_task_get_task_data (task);
#endif

	g_assert (GS_PLUGIN_GET_CLASS (plugin)->setup_finish != NULL);

	if (!GS_PLUGIN_GET_CLASS (plugin)->setup_finish (plugin, result, &local_error)) {
		g_debug ("disabling %s as setup failed: %s",
			 gs_plugin_get_name (plugin),
			 local_error->message);
		gs_plugin_set_enabled (plugin, FALSE);
	}

	GS_PROFILER_ADD_MARK (PluginLoader,
			      data->plugins_begin_time_nsec,
			      "setup-plugin", NULL);

	/* Indicate this plugin has finished setting up. */
	finish_setup_op (task);
}

static void
finish_setup_op (GTask *task)
{
	SetupData *data = g_task_get_task_data (task);
	GsPluginLoader *plugin_loader = g_task_get_source_object (task);

	g_assert (data->n_pending > 0);
	data->n_pending--;

	if (data->n_pending > 0)
		return;

	/* Mark setup as complete as it’s now safe for other jobs to be
	 * processed, such as the refine of the offline install queue. */
	notify_setup_complete (plugin_loader);

	GS_PROFILER_ADD_MARK (PluginLoader, data->setup_begin_time_nsec, "setup", NULL);

	gs_store_runner_load_offline_queue (plugin_loader->store_runner);

	g_task_return_boolean (task, TRUE);
}

/**
 * gs_plugin_loader_setup_finish:
 * @plugin_loader: a #GsPluginLoader
 * @result: result of the asynchronous operation
 * @error: return location for a #GError, or %NULL
 *
 * Finish an asynchronous setup operation started with
 * gs_plugin_loader_setup_async().
 *
 * Returns: %TRUE on success, %FALSE otherwise
 * Since: 42
 */
gboolean
gs_plugin_loader_setup_finish (GsPluginLoader  *plugin_loader,
                               GAsyncResult    *result,
                               GError         **error)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), FALSE);
	g_return_val_if_fail (g_task_is_valid (result, plugin_loader), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (result, gs_plugin_loader_setup_async), FALSE);

	return g_task_propagate_boolean (G_TASK (result), error);
}

void
gs_plugin_loader_dump_state (GsPluginLoader *plugin_loader)
{
	g_autoptr(GString) str_enabled = g_string_new (NULL);
	g_autoptr(GString) str_disabled = g_string_new (NULL);

	/* print what the priorities are if verbose */
	for (guint i = 0; i < plugin_loader->plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugin_loader->plugins, i);
		GString *str = gs_plugin_get_enabled (plugin) ? str_enabled : str_disabled;
		g_string_append_printf (str, "%s, ", gs_plugin_get_name (plugin));
		g_debug ("[%s]\t%u\t->\t%s",
			 gs_plugin_get_enabled (plugin) ? "enabled" : "disabld",
			 gs_plugin_get_order (plugin),
			 gs_plugin_get_name (plugin));
	}
	if (str_enabled->len > 2)
		g_string_truncate (str_enabled, str_enabled->len - 2);
	if (str_disabled->len > 2)
		g_string_truncate (str_disabled, str_disabled->len - 2);
	g_info ("enabled plugins: %s", str_enabled->str);
	g_info ("disabled plugins: %s", str_disabled->str);
}

static void
gs_plugin_loader_get_property (GObject *object, guint prop_id,
			       GValue *value, GParamSpec *pspec)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (object);

	switch ((GsPluginLoaderProperty) prop_id) {
	case PROP_EVENTS:
		g_value_set_pointer (value, plugin_loader->events_by_id);
		break;
	case PROP_ALLOW_UPDATES:
		g_value_set_boolean (value, gs_plugin_loader_get_allow_updates (plugin_loader));
		break;
	case PROP_NETWORK_AVAILABLE:
		g_value_set_boolean (value, gs_plugin_loader_get_network_available (plugin_loader));
		break;
	case PROP_NETWORK_METERED:
		g_value_set_boolean (value, gs_plugin_loader_get_network_metered (plugin_loader));
		break;
	case PROP_SESSION_BUS_CONNECTION:
		g_value_set_object (value, plugin_loader->session_bus_connection);
		break;
	case PROP_SYSTEM_BUS_CONNECTION:
		g_value_set_object (value, plugin_loader->system_bus_connection);
		break;
	case PROP_CPU_PRIORITY:
		g_value_set_int (value, gs_plugin_loader_get_cpu_priority (plugin_loader));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_plugin_loader_set_property (GObject *object, guint prop_id,
			       const GValue *value, GParamSpec *pspec)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (object);

	switch ((GsPluginLoaderProperty) prop_id) {
	case PROP_EVENTS:
	case PROP_ALLOW_UPDATES:
	case PROP_NETWORK_AVAILABLE:
	case PROP_NETWORK_METERED:
		/* Read only */
		g_assert_not_reached ();
		break;
	case PROP_SESSION_BUS_CONNECTION:
		/* Construct only */
		g_assert (plugin_loader->session_bus_connection == NULL);
		plugin_loader->session_bus_connection = g_value_dup_object (value);
		break;
	case PROP_SYSTEM_BUS_CONNECTION:
		/* Construct only */
		g_assert (plugin_loader->system_bus_connection == NULL);
		plugin_loader->system_bus_connection = g_value_dup_object (value);
		break;
	case PROP_CPU_PRIORITY:
		gs_plugin_loader_set_cpu_priority (plugin_loader, g_value_get_int (value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_plugin_loader_dispose (GObject *object)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (object);

	if (plugin_loader->plugins != NULL) {
		/* Shut down all the plugins first. */
		gs_plugin_loader_shutdown (plugin_loader, NULL);

		g_clear_pointer (&plugin_loader->plugins, g_ptr_array_unref);
	}

	/* Cancel any pending idle callbacks */
	g_mutex_lock (&plugin_loader->idle_queue_mutex);
	for (unsigned int i = plugin_loader->idle_queue->len; i > 0; i--) {
		GSource *source = plugin_loader->idle_queue->pdata[i - 1];
		g_source_destroy (source);
	}
	g_ptr_array_set_size (plugin_loader->idle_queue, 0);
	g_mutex_unlock (&plugin_loader->idle_queue_mutex);

	if (plugin_loader->network_changed_handler != 0) {
		g_signal_handler_disconnect (plugin_loader->network_monitor,
					     plugin_loader->network_changed_handler);
		plugin_loader->network_changed_handler = 0;
	}
	if (plugin_loader->network_available_notify_handler != 0) {
		g_signal_handler_disconnect (plugin_loader->network_monitor,
					     plugin_loader->network_available_notify_handler);
		plugin_loader->network_available_notify_handler = 0;
	}
	if (plugin_loader->network_metered_notify_handler != 0) {
		g_signal_handler_disconnect (plugin_loader->network_monitor,
					     plugin_loader->network_metered_notify_handler);
		plugin_loader->network_metered_notify_handler = 0;
	}

	g_clear_object (&plugin_loader->network_monitor);
	g_clear_object (&plugin_loader->power_profile_monitor);
	g_clear_object (&plugin_loader->settings);
	/* All jobs should have completed or been cancelled by now, and any
	 * gs_plugin_loader_wait_until_idle_async() call finished. */
	g_assert (plugin_loader->active_plugin_jobs == NULL ||
		  plugin_loader->active_plugin_jobs->len == 0);
	g_assert (plugin_loader->idle_tasks == NULL ||
		  plugin_loader->idle_tasks->len == 0);
	g_clear_pointer (&plugin_loader->active_plugin_jobs, g_ptr_array_unref);
	g_clear_pointer (&plugin_loader->idle_tasks, g_ptr_array_unref);
	g_clear_pointer (&plugin_loader->store_runner, gs_store_runner_free);
	if (plugin_loader->store != NULL)
		g_clear_signal_handler (&plugin_loader->store_committed_id, plugin_loader->store);
	g_clear_object (&plugin_loader->store);
	g_clear_object (&plugin_loader->category_manager);
	g_clear_object (&plugin_loader->odrs_provider);
	g_clear_object (&plugin_loader->icon_downloader);
	g_clear_object (&plugin_loader->icon_downloader_soup_session);
	g_clear_object (&plugin_loader->setup_complete_cancellable);

	g_clear_object (&plugin_loader->session_bus_connection);
	g_clear_object (&plugin_loader->system_bus_connection);

	G_OBJECT_CLASS (gs_plugin_loader_parent_class)->dispose (object);
}

static void
gs_plugin_loader_finalize (GObject *object)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (object);

	g_mutex_lock (&plugin_loader->idle_queue_mutex);
	g_assert (plugin_loader->idle_queue->len == 0);
	g_ptr_array_unref (plugin_loader->idle_queue);
	g_mutex_unlock (&plugin_loader->idle_queue_mutex);
	g_mutex_clear (&plugin_loader->idle_queue_mutex);
	g_mutex_clear (&plugin_loader->jobs_mutex);

	g_strfreev (plugin_loader->compatible_projects);
	g_ptr_array_unref (plugin_loader->locations);
	g_free (plugin_loader->language);
	g_ptr_array_unref (plugin_loader->file_monitors);
	g_hash_table_unref (plugin_loader->events_by_id);
	g_hash_table_unref (plugin_loader->disallow_updates);
	g_hash_table_unref (plugin_loader->set_up_plugins);

	g_mutex_clear (&plugin_loader->events_by_id_mutex);

	G_OBJECT_CLASS (gs_plugin_loader_parent_class)->finalize (object);
}

static void
gs_plugin_loader_class_init (GsPluginLoaderClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->get_property = gs_plugin_loader_get_property;
	object_class->set_property = gs_plugin_loader_set_property;
	object_class->dispose = gs_plugin_loader_dispose;
	object_class->finalize = gs_plugin_loader_finalize;

	/**
	 * GsPluginLoader:events:
	 *
	 * Events added on the plugin loader using gs_plugin_loader_add_event().
	 */
	obj_props[PROP_EVENTS] =
		g_param_spec_string ("events", NULL, NULL,
				     NULL,
				     G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginLoader:allow-updates:
	 *
	 * Whether updates and upgrades are managed by gnome-software.
	 *
	 * If not, the updates UI should be hidden and no automatic updates
	 * performed.
	 */
	obj_props[PROP_ALLOW_UPDATES] =
		g_param_spec_boolean ("allow-updates", NULL, NULL,
				      TRUE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginLoader:network-available:
	 *
	 * Whether the network is considered available.
	 *
	 * This has the same semantics as #GNetworkMonitor:network-available.
	 */
	obj_props[PROP_NETWORK_AVAILABLE] =
		g_param_spec_boolean ("network-available", NULL, NULL,
				      FALSE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginLoader:network-metered:
	 *
	 * Whether the network is considered metered.
	 *
	 * This has the same semantics as #GNetworkMonitor:network-metered.
	 */
	obj_props[PROP_NETWORK_METERED] =
		g_param_spec_boolean ("network-metered", NULL, NULL,
				      FALSE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginLoader:session-bus-connection: (nullable)
	 *
	 * A connection to the D-Bus session bus.
	 *
	 * This may be %NULL at construction time. If so, the default session
	 * bus connection will be used (and returned as the value of this
	 * property) after gs_plugin_loader_setup_async() is called.
	 *
	 * Since: 43
	 */
	obj_props[PROP_SESSION_BUS_CONNECTION] =
		g_param_spec_object ("session-bus-connection", NULL, NULL,
				     G_TYPE_DBUS_CONNECTION,
				     G_PARAM_CONSTRUCT_ONLY | G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginLoader:system-bus-connection: (not nullable)
	 *
	 * A connection to the D-Bus system bus.
	 *
	 * This may be %NULL at construction time. If so, the default system
	 * bus connection will be used (and returned as the value of this
	 * property) after gs_plugin_loader_setup_async() is called.
	 *
	 * Since: 43
	 */
	obj_props[PROP_SYSTEM_BUS_CONNECTION] =
		g_param_spec_object ("system-bus-connection", NULL, NULL,
				     G_TYPE_DBUS_CONNECTION,
				     G_PARAM_CONSTRUCT_ONLY | G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginLoader:cpu-priority:
	 *
	 * CPU priority to use for all plugins.
	 *
	 * This is given as a `G_PRIORITY_*` value.
	 *
	 * Since: 50
	 */
	obj_props[PROP_CPU_PRIORITY] =
		g_param_spec_int ("cpu-priority", NULL, NULL,
				  INT_MIN, INT_MAX, G_PRIORITY_DEFAULT,
				  G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	/**
	 * GsPluginLoader::operation-finished:
	 * @plugin_job: (type GsPluginJob): the operation's loader job
	 * @error: (type gpointer) (nullable): the #GError it failed with
	 *
	 * Emitted on the main thread when an operation the store ran, such as
	 * an install asked for as an intent, finished; what the user sees of
	 * it besides the apps' state, such as an error, is up to the handlers.
	 */
	signals [SIGNAL_OPERATION_FINISHED] =
		g_signal_new ("operation-finished",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, NULL,
			      G_TYPE_NONE, 2, GS_TYPE_PLUGIN_JOB, G_TYPE_POINTER);
	/**
	 * GsPluginLoader::job-added:
	 * @plugin_job: (type GsPluginJob): the job that started running
	 *
	 * Emitted on the main thread when a #GsPluginJob of any kind starts
	 * running, and again with ::job-removed when it completes. Debugging
	 * only: the UI trace is the one user (ARCHITECTURE.md, 3.6).
	 */
	signals [SIGNAL_JOB_ADDED] =
		g_signal_new ("job-added",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, NULL,
			      G_TYPE_NONE, 1, GS_TYPE_PLUGIN_JOB);
	signals [SIGNAL_JOB_REMOVED] =
		g_signal_new ("job-removed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, NULL,
			      G_TYPE_NONE, 1, GS_TYPE_PLUGIN_JOB);
	signals [SIGNAL_PENDING_APPS_CHANGED] =
		g_signal_new ("pending-apps-changed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);
	signals [SIGNAL_BASIC_AUTH_START] =
		g_signal_new ("basic-auth-start",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_generic,
			      G_TYPE_NONE, 4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_POINTER, G_TYPE_POINTER);
	signals [SIGNAL_ASK_UNTRUSTED] =
		g_signal_new ("ask-untrusted",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_generic,
			      G_TYPE_BOOLEAN, 4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
}

static void
gs_plugin_loader_allow_updates_recheck (GsPluginLoader *plugin_loader)
{
	gboolean changed;

	if (g_settings_get_boolean (plugin_loader->settings, "allow-updates")) {
		changed = g_hash_table_remove (plugin_loader->disallow_updates, plugin_loader);
	} else {
		changed = g_hash_table_insert (plugin_loader->disallow_updates,
					       (gpointer) plugin_loader,
					       (gpointer) "GSettings");
	}

	if (changed)
		g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_ALLOW_UPDATES]);
}

static void
gs_plugin_loader_settings_changed_cb (GSettings *settings,
				      const gchar *key,
				      GsPluginLoader *plugin_loader)
{
	if (g_strcmp0 (key, "allow-updates") == 0)
		gs_plugin_loader_allow_updates_recheck (plugin_loader);
}

/* The pending apps are those of the install and uninstall jobs, so they
 * change when such a job is added or removed; commits are on the main
 * thread. */
static void
store_committed_cb (GsStore  *store,
		    GsCommit *commit,
		    gpointer  user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (user_data);

	if (commit->changes->job_kinds & ((1u << GS_JOB_KIND_INSTALL) | (1u << GS_JOB_KIND_UNINSTALL)))
		g_signal_emit (plugin_loader, signals[SIGNAL_PENDING_APPS_CHANGED], 0);
}

static void
gs_plugin_loader_init (GsPluginLoader *plugin_loader)
{
	const gchar *tmp;
	gchar *match;
	gchar **projects;
	guint i;
	g_autofree gchar *review_server = NULL;
	g_autofree gchar *user_hash = NULL;
	g_autoptr(GError) local_error = NULL;
	const guint64 odrs_review_max_cache_age_secs = 237000;  /* 1 week */
	const guint odrs_review_n_results_max = 50;
	const gchar *locale;

	plugin_loader->setup_complete_cancellable = g_cancellable_new ();
	plugin_loader->scale = 1;
	plugin_loader->cpu_priority = G_PRIORITY_DEFAULT;
	plugin_loader->plugins = g_ptr_array_new_with_free_func (g_object_unref);
	plugin_loader->file_monitors = g_ptr_array_new_with_free_func (g_object_unref);
	plugin_loader->locations = g_ptr_array_new_with_free_func (g_free);
	plugin_loader->settings = g_settings_new ("org.gnome.software");
	g_signal_connect (plugin_loader->settings, "changed",
			  G_CALLBACK (gs_plugin_loader_settings_changed_cb), plugin_loader);
	plugin_loader->events_by_id = g_hash_table_new_full ((GHashFunc) as_utils_data_id_hash,
							     (GEqualFunc) as_utils_data_id_equal,
							     g_free,
							     (GDestroyNotify) g_object_unref);

	g_mutex_init (&plugin_loader->idle_queue_mutex);
	plugin_loader->idle_queue = g_ptr_array_new_with_free_func ((GDestroyNotify) g_source_unref);

	g_mutex_init (&plugin_loader->jobs_mutex);
	plugin_loader->active_plugin_jobs = g_ptr_array_new_with_free_func (g_object_unref);
	plugin_loader->idle_tasks = g_ptr_array_new_with_free_func (g_object_unref);
	plugin_loader->store = gs_store_new ();
	plugin_loader->store_runner = gs_store_runner_new (plugin_loader, plugin_loader->store);
	plugin_loader->store_committed_id = g_signal_connect (plugin_loader->store, "committed",
							      G_CALLBACK (store_committed_cb), plugin_loader);

	/* get the category manager */
	plugin_loader->category_manager = gs_category_manager_new ();

	/* set up the ODRS provider */

	/* get the machine+user ID hash value */
	user_hash = gs_utils_get_user_hash (&local_error);
	if (user_hash == NULL) {
		g_warning ("Failed to get machine+user hash: %s", local_error->message);
		plugin_loader->odrs_provider = NULL;
	} else {
		review_server = g_settings_get_string (plugin_loader->settings, "review-server");

		if (review_server != NULL && *review_server != '\0') {
			const gchar *distro = NULL;
			g_autoptr(GsOsRelease) os_release = NULL;
			g_autoptr(SoupSession) odrs_soup_session = NULL;

			/* get the distro name (e.g. 'Fedora') but allow a fallback */
			os_release = gs_os_release_new (&local_error);
			if (os_release != NULL) {
				distro = gs_os_release_get_name (os_release);
				if (distro == NULL)
					g_warning ("no distro name specified");
			} else {
				g_warning ("failed to get distro name: %s", local_error->message);
			}

			/* Fallback */
			if (distro == NULL)
				distro = C_("Distribution name", "Unknown");

			odrs_soup_session = gs_build_soup_session ();
			plugin_loader->odrs_provider = gs_odrs_provider_new (review_server,
									     user_hash,
									     distro,
									     odrs_review_max_cache_age_secs,
									     odrs_review_n_results_max,
									     odrs_soup_session);
		}
	}

	/* the settings key sets the initial override */
	plugin_loader->disallow_updates = g_hash_table_new (g_direct_hash, g_direct_equal);
	plugin_loader->set_up_plugins = g_hash_table_new (g_direct_hash, g_direct_equal);
	gs_plugin_loader_allow_updates_recheck (plugin_loader);

	/* get the language from the locale (i.e. strip the territory, codeset
	 * and modifier) */
	locale = setlocale (LC_MESSAGES, NULL);
	plugin_loader->language = g_strdup (locale);
	match = strpbrk (plugin_loader->language, "._@");
	if (match != NULL)
		*match = '\0';

	g_debug ("Using locale = %s, language = %s", locale, plugin_loader->language);

	g_mutex_init (&plugin_loader->events_by_id_mutex);

	/* monitor the network as the many UI operations need the network */
	gs_plugin_loader_monitor_network (plugin_loader);

	plugin_loader->power_profile_monitor = g_power_profile_monitor_dup_default ();

	plugin_loader->icon_downloader_soup_session = gs_build_soup_session ();

	/* so that the first download does not load it in the main context */
	plugin_loader->tls_preload_thread = gs_download_preload_tls_database ();

	/* by default we only show project-less apps or compatible projects */
	tmp = g_getenv ("GNOME_SOFTWARE_COMPATIBLE_PROJECTS");
	if (tmp == NULL) {
		projects = g_settings_get_strv (plugin_loader->settings,
						"compatible-projects");
	} else {
		projects = g_strsplit (tmp, ",", -1);
	}
	for (i = 0; projects[i] != NULL; i++)
		g_debug ("compatible-project: %s", projects[i]);
	plugin_loader->compatible_projects = projects;
}

/**
 * gs_plugin_loader_new:
 * @session_bus_connection: (nullable) (transfer none): a D-Bus session bus
 *   connection to use, or %NULL to use the default
 * @system_bus_connection: (nullable) (transfer none): a D-Bus system bus
 *   connection to use, or %NULL to use the default
 *
 * Create a new #GsPluginLoader.
 *
 * The D-Bus connection arguments should typically be %NULL, and only be
 * non-%NULL when doing unit tests.
 *
 * Return value: (transfer full) (not nullable): a new #GsPluginLoader
 * Since: 43
 **/
GsPluginLoader *
gs_plugin_loader_new (GDBusConnection *session_bus_connection,
                      GDBusConnection *system_bus_connection)
{
	g_return_val_if_fail (session_bus_connection == NULL || G_IS_DBUS_CONNECTION (session_bus_connection), NULL);
	g_return_val_if_fail (system_bus_connection == NULL || G_IS_DBUS_CONNECTION (system_bus_connection), NULL);

	return g_object_new (GS_TYPE_PLUGIN_LOADER,
			     "session-bus-connection", session_bus_connection,
			     "system-bus-connection", system_bus_connection,
			     NULL);
}

/**
 * gs_plugin_loader_get_session_bus_connection:
 * @plugin_loader: a plugin loader
 *
 * Gets the session D-Bus connection used by the plugin loader.
 *
 * This is guaranteed to return a non-`NULL` D-Bus connection after the plugin
 * loader has been successfully set up (and before it’s shut down). Otherwise,
 * it will return `NULL`.
 *
 * Returns: (nullable) (transfer none): session D-Bus connection, or `NULL` if
 *   the plugin loader is not set up
 * Since: 50
 */
GDBusConnection *
gs_plugin_loader_get_session_bus_connection (GsPluginLoader *plugin_loader)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);

	return plugin_loader->session_bus_connection;
}

/**
 * gs_plugin_loader_get_system_bus_connection:
 * @plugin_loader: a plugin loader
 *
 * Gets the system D-Bus connection used by the plugin loader.
 *
 * This is guaranteed to return a non-`NULL` D-Bus connection after the plugin
 * loader has been successfully set up (and before it’s shut down). Otherwise,
 * it will return `NULL`.
 *
 * Returns: (nullable) (transfer none): system D-Bus connection, or `NULL` if
 *   the plugin loader is not set up
 * Since: 50
 */
GDBusConnection *
gs_plugin_loader_get_system_bus_connection (GsPluginLoader *plugin_loader)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);

	return plugin_loader->system_bus_connection;
}

gboolean
gs_plugin_loader_get_network_available (GsPluginLoader *plugin_loader)
{
	if (plugin_loader->network_monitor == NULL) {
		g_debug ("no network monitor, so returning network-available=TRUE");
		return TRUE;
	}
	return g_network_monitor_get_network_available (plugin_loader->network_monitor);
}

gboolean
gs_plugin_loader_get_network_metered (GsPluginLoader *plugin_loader)
{
	if (plugin_loader->network_monitor == NULL) {
		g_debug ("no network monitor, so returning network-metered=FALSE");
		return FALSE;
	}
	return g_network_monitor_get_network_metered (plugin_loader->network_monitor);
}

gboolean
gs_plugin_loader_get_power_saver (GsPluginLoader *plugin_loader)
{
	return plugin_loader->power_profile_monitor != NULL &&
	       g_power_profile_monitor_get_power_saver_enabled (plugin_loader->power_profile_monitor);
}

gboolean
gs_plugin_loader_get_game_mode (GsPluginLoader *plugin_loader)
{
	g_autoptr(GDBusProxy) proxy = NULL;
	g_autoptr(GVariant) val = NULL;

	/* This supports https://github.com/FeralInteractive/gamemode ;
	   it's okay when it's not installed, nor running. */
	proxy = g_dbus_proxy_new_for_bus_sync (G_BUS_TYPE_SESSION,
					       G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START |
#if GLIB_CHECK_VERSION(2, 72, 0)
					       G_DBUS_PROXY_FLAGS_NO_MATCH_RULE |
#endif
					       G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS,
					       NULL,
					       "com.feralinteractive.GameMode",
					       "/com/feralinteractive/GameMode",
					       "com.feralinteractive.GameMode",
					       NULL,
					       NULL);
	if (proxy == NULL)
		return FALSE;

	val = g_dbus_proxy_get_cached_property (proxy, "ClientCount");
	if (val != NULL)
		return g_variant_get_int32 (val) > 0;

	return FALSE;
}

static void
gs_plugin_loader_network_changed_cb (GNetworkMonitor *monitor,
				     gboolean available,
				     GsPluginLoader *plugin_loader)
{
	gboolean metered = g_network_monitor_get_network_metered (plugin_loader->network_monitor);

	g_debug ("network status change: %s [%s]",
		 available ? "online" : "offline",
		 metered ? "metered" : "unmetered");

	g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_NETWORK_AVAILABLE]);
	g_object_notify_by_pspec (G_OBJECT (plugin_loader), obj_props[PROP_NETWORK_METERED]);
}

static void
gs_plugin_loader_network_available_notify_cb (GObject    *obj,
					      GParamSpec *pspec,
					      gpointer    user_data)
{
	GNetworkMonitor *monitor = G_NETWORK_MONITOR (obj);
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (user_data);

	gs_plugin_loader_network_changed_cb (monitor, g_network_monitor_get_network_available (monitor), plugin_loader);
}

static void
gs_plugin_loader_network_metered_notify_cb (GObject    *obj,
					    GParamSpec *pspec,
					    gpointer    user_data)
{
	GNetworkMonitor *monitor = G_NETWORK_MONITOR (obj);
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (user_data);

	gs_plugin_loader_network_changed_cb (monitor, g_network_monitor_get_network_available (monitor), plugin_loader);
}

static void
gs_plugin_loader_monitor_network (GsPluginLoader *plugin_loader)
{
	GNetworkMonitor *network_monitor;

	network_monitor = g_network_monitor_get_default ();
	if (network_monitor == NULL || plugin_loader->network_changed_handler != 0)
		return;
	plugin_loader->network_monitor = g_object_ref (network_monitor);

	plugin_loader->network_changed_handler =
		g_signal_connect (plugin_loader->network_monitor, "network-changed",
				  G_CALLBACK (gs_plugin_loader_network_changed_cb), plugin_loader);
	plugin_loader->network_available_notify_handler =
		g_signal_connect (plugin_loader->network_monitor, "notify::network-available",
				  G_CALLBACK (gs_plugin_loader_network_available_notify_cb), plugin_loader);
	plugin_loader->network_metered_notify_handler =
		g_signal_connect (plugin_loader->network_monitor, "notify::network-metered",
				  G_CALLBACK (gs_plugin_loader_network_metered_notify_cb), plugin_loader);

	gs_plugin_loader_network_changed_cb (plugin_loader->network_monitor,
			    g_network_monitor_get_network_available (plugin_loader->network_monitor),
			    plugin_loader);
}

/******************************************************************************/

/* The key of the result set of a list job (ARCHITECTURE.md, 9.1); every
 * list of apps has one. The installed and the updatable lists ask for
 * state lookups of the keys which enter or leave them (5.3). */
static gchar *
store_query_for_job (GsPluginJob *plugin_job,
		     gboolean    *out_installed)
{
	g_autoptr(GsAppQuery) query = NULL;

	if (!GS_IS_PLUGIN_JOB_LIST_APPS (plugin_job) ||
	    gs_plugin_job_get_store_posting (plugin_job) == GS_PLUGIN_JOB_STORE_POST_NOTHING)
		return NULL;
	g_object_get (plugin_job, "query", &query, NULL);
	if (query == NULL)
		return NULL;
	*out_installed = gs_app_query_get_is_installed (query) == GS_APP_QUERY_TRISTATE_TRUE ||
			 gs_app_query_get_is_for_update (query) == GS_APP_QUERY_TRISTATE_TRUE;
	/* the key the job was asked for, or started with, although the
	 * query's changed since (gs_plugin_job_set_store_query()) */
	if (gs_plugin_job_get_store_query (plugin_job) != NULL)
		return g_strdup (gs_plugin_job_get_store_query (plugin_job));
	/* GS_QUERY_INSTALLED and GS_QUERY_FOR_UPDATE are two of these */
	return gs_app_query_dup_key (query);
}

/* Whether the store was sent the metadata of @app, read at @gens with at
 * least @have, already: lists return the same objects again and again,
 * and a copy of their metadata each time would cost allocations, not
 * news. A looked-up app is sent in full, as an operation may have changed
 * what it says. */
static gboolean
meta_was_sent (GsStore                    *store,
	       GsApp                      *app,
	       const GsGens               *gens,
	       GsPluginRefineRequireFlags  have,
	       GsProvenance                provenance)
{
	g_autoptr(GRefString) key = NULL;

	if (provenance != GS_PROVENANCE_CARRIED)
		return FALSE;
	key = gs_app_key_for_app (app);
	return key != NULL &&
	       gs_store_has_meta_from (store, key, app, gens->meta, have & GS_APP_RECORD_FIELDS);
}

static gint
compare_priority_cb (gconstpointer a,
		     gconstpointer b)
{
	return gs_app_compare_priority (*(GsApp * const *) a, *(GsApp * const *) b);
}

/* The duplicates of @apps of which a list job kept the installed one
 * (gs_plugin_job_list_apps_get_dedupe_groups()): @out_extras gets the
 * apps it did not keep, and @out_alternates each key of a group → its
 * keys, in the order of priority, from which the store chooses the one
 * the result lists (ARCHITECTURE.md, 9.1). Both %NULL if there are none. */
static void
collect_alternates (GPtrArray   *apps,
		    GHashTable  *groups,
		    GPtrArray  **out_extras,
		    GHashTable **out_alternates)
{
	g_autoptr(GPtrArray) extras = NULL;
	g_autoptr(GHashTable) alternates = NULL;

	*out_extras = NULL;
	*out_alternates = NULL;
	if (groups == NULL)
		return;

	for (guint i = 0; i < apps->len; i++) {
		GsApp *app = g_ptr_array_index (apps, i);
		GPtrArray *group = g_hash_table_lookup (groups, app);
		g_autoptr(GPtrArray) sorted = NULL;
		g_autoptr(GPtrArray) keys = NULL;

		if (group == NULL || group->len < 2)
			continue;
		/* borrowed: the copy must not unref what the group owns */
		sorted = g_ptr_array_copy (group, NULL, NULL);
		g_ptr_array_set_free_func (sorted, NULL);
		/* stable: ties keep the order the job met them in */
		g_ptr_array_sort (sorted, compare_priority_cb);
		keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
		for (guint j = 0; j < sorted->len; j++) {
			GsApp *member = g_ptr_array_index (sorted, j);
			GRefString *key = gs_app_key_for_app (member);

			if (key == NULL || g_ptr_array_find (keys, key, NULL)) {
				g_clear_pointer (&key, g_ref_string_release);
				continue;
			}
			g_ptr_array_add (keys, key);
			if (member == app)
				continue;
			if (extras == NULL)
				extras = g_ptr_array_new ();
			g_ptr_array_add (extras, member);
		}
		if (keys->len < 2)
			continue;
		if (alternates == NULL)
			alternates = g_hash_table_new_full (g_direct_hash, g_direct_equal,
							    (GDestroyNotify) g_ref_string_release,
							    (GDestroyNotify) g_ptr_array_unref);
		for (guint j = 0; j < keys->len; j++)
			g_hash_table_insert (alternates, g_ref_string_acquire (g_ptr_array_index (keys, j)),
					     g_ptr_array_ref (keys));
	}
	*out_extras = g_steal_pointer (&extras);
	*out_alternates = g_steal_pointer (&alternates);
}

/* Posts @app's facts, or with @keys_only notes its object (11.1), adding
 * them to @facts_by_source. Returns: (transfer full) (nullable): its key */
static GRefString *
post_app (GsStore                    *store,
	  GsApp                      *app,
	  GsPluginRefineRequireFlags  have,
	  GsProvenance                provenance,
	  GArray                     *gens,
	  gboolean                    keys_only,
	  GHashTable                 *facts_by_source)
{
	g_autoptr(GsPlugin) plugin = NULL;
	GsSourceId app_source;
	GPtrArray *source_facts;
	GsAppFacts *app_facts;
	GsGens app_gens;

	if (keys_only) {
		GRefString *key = gs_app_key_for_app (app);

		if (key != NULL)
			gs_store_note_object (store, key, app);
		return key;
	}

	plugin = gs_app_dup_management_plugin (app);
	app_source = (plugin != NULL) ? gs_store_register_source (store, gs_plugin_get_name (plugin)) : 0;
	gs_gens_array_get (gens, app_source, &app_gens);
	app_facts = gs_app_snapshot_facts (app, have, &app_gens, provenance,
					   !meta_was_sent (store, app, &app_gens, have, provenance));
	if (app_facts == NULL)
		return NULL;
	app_facts->source = app_source;

	gs_store_note_facts (store, app, app_facts);
	source_facts = g_hash_table_lookup (facts_by_source, GUINT_TO_POINTER (app_source));
	if (source_facts == NULL) {
		source_facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
		g_hash_table_insert (facts_by_source, GUINT_TO_POINTER (app_source), source_facts);
	}
	g_ptr_array_add (source_facts, app_facts);
	return g_ref_string_acquire (app_facts->key);
}

/* Posts @apps to the store (ARCHITECTURE.md, 7.1): one FACTS message per
 * source, stamped with the generations @gens the apps were read at, and,
 * with a @query, the result set they are, truncated from @truncated_peak
 * matches unless 0. A @keys_only result notes the objects and posts no
 * facts (11.1). The @extras are posted the same way and are not in the
 * result: they are the duplicates the store chooses among by @alternates. */
static void
post_facts (GsPluginLoader             *plugin_loader,
	    GPtrArray                  *apps,
	    GPtrArray                  *extras,
	    GHashTable                 *alternates,
	    GsPluginRefineRequireFlags  have,
	    GsProvenance                provenance,
	    GArray                     *gens,
	    const gchar                *query,
	    gboolean                    installed,
	    gboolean                    keys_only,
	    guint                       truncated_peak)
{
	GsStore *store = plugin_loader->store;
	g_autoptr(GHashTable) facts_by_source = NULL;
	g_autoptr(GPtrArray) keys = NULL;
	GHashTableIter iter;
	gpointer source, facts;
	GsGens result_gens;
	GsMsg *msg;

	facts_by_source = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
						 (GDestroyNotify) g_ptr_array_unref);
	if (query != NULL)
		keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	keys_only = keys_only && keys != NULL;

	for (guint i = 0; i < apps->len; i++) {
		GRefString *key = post_app (store, g_ptr_array_index (apps, i), have, provenance,
					    gens, keys_only, facts_by_source);

		if (key == NULL)
			continue;
		if (keys != NULL)
			g_ptr_array_add (keys, key);
		else
			g_ref_string_release (key);
	}
	for (guint i = 0; extras != NULL && i < extras->len; i++) {
		GRefString *key = post_app (store, g_ptr_array_index (extras, i), have, provenance,
					    gens, keys_only, facts_by_source);

		g_clear_pointer (&key, g_ref_string_release);
	}

	g_hash_table_iter_init (&iter, facts_by_source);
	while (g_hash_table_iter_next (&iter, &source, &facts)) {
		GsGens source_gens;

		gs_gens_array_get (gens, GPOINTER_TO_UINT (source), &source_gens);
		g_hash_table_iter_steal (&iter);
		gs_store_post (store, gs_msg_new_facts (GPOINTER_TO_UINT (source), &source_gens, facts));
	}

	if (keys == NULL)
		return;

	/* a list spans sources: its generations are the sums of theirs,
	 * which increase whenever any of them changes */
	result_gens.meta = gs_gens_array_sum_meta (gens);
	result_gens.install = gs_gens_array_sum_install (gens);
	if (truncated_peak > 0)
		msg = gs_msg_new_result_truncated (0, &result_gens, query,
						   g_steal_pointer (&keys), installed,
						   truncated_peak);
	else
		msg = gs_msg_new_result (0, &result_gens, query,
					 g_steal_pointer (&keys), installed);
	msg->result.keys_only = keys_only;
	if (alternates != NULL && g_hash_table_size (alternates) > 0) {
		g_autoptr(GHashTable) shown = g_hash_table_new (g_direct_hash, g_direct_equal);
		GHashTableIter alt_iter;
		gpointer key;

		msg->result.alternates = g_hash_table_ref (alternates);
		msg->result.candidates = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
		for (guint i = 0; i < msg->result.keys->len; i++) {
			GRefString *shown_key = g_ptr_array_index (msg->result.keys, i);

			g_hash_table_add (shown, shown_key);
			g_ptr_array_add (msg->result.candidates, g_ref_string_acquire (shown_key));
		}
		g_hash_table_iter_init (&alt_iter, alternates);
		while (g_hash_table_iter_next (&alt_iter, &key, NULL)) {
			if (!g_hash_table_contains (shown, key))
				g_ptr_array_add (msg->result.candidates, g_ref_string_acquire (key));
		}
	}
	gs_store_post (store, msg);
}

/**
 * gs_plugin_loader_post_list_facts:
 * @plugin_loader: a #GsPluginLoader
 * @apps: (element-type GsApp): the apps of the result, in order
 * @query: the key of the result set they are
 * @installed: whether the query lists installed apps
 * @truncated_peak: how many apps matched, if @apps is truncated; else 0
 * @have: what the apps were refined with
 * @gens: (element-type GsGens): the generations the apps were read at
 * @extras: (element-type GsApp) (nullable): the duplicates of @apps the
 *   result may list instead, which @alternates names
 * @alternates: (nullable): the result set's #GsResultSet:alternates
 *
 * Posts @apps to the store exactly as a finished list job of @query
 * which read them would: their facts, carried, and the result set.
 */
void
gs_plugin_loader_post_list_facts (GsPluginLoader             *plugin_loader,
				  GPtrArray                  *apps,
				  GPtrArray                  *extras,
				  GHashTable                 *alternates,
				  const gchar                *query,
				  gboolean                    installed,
				  guint                       truncated_peak,
				  GsPluginRefineRequireFlags  have,
				  GArray                     *gens)
{
	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (query != NULL);

	post_facts (plugin_loader, apps, extras, alternates, have, GS_PROVENANCE_CARRIED, gens,
		    query, installed, FALSE, truncated_peak);
}

/* Posts the addons of @apps, which a job asking for the addons refined with
 * them, with the fields it asked for but the addons' own
 * (gs-plugin-job-refine.c): the details page shows a row for each, which
 * reads the addon's state off the store (ARCHITECTURE.md, 5.2) */
static void
post_addons (GsPluginLoader             *plugin_loader,
	     GPtrArray                  *apps,
	     GsPluginRefineRequireFlags  have,
	     GsProvenance                provenance,
	     GArray                     *gens)
{
	g_autoptr(GsAppList) addons = gs_app_list_new ();
	g_autoptr(GPtrArray) addon_apps = NULL;

	for (guint i = 0; i < apps->len; i++) {
		g_autoptr(GsAppList) app_addons = gs_app_dup_addons (g_ptr_array_index (apps, i));

		if (app_addons != NULL)
			gs_app_list_add_list (addons, app_addons);
	}
	if (gs_app_list_length (addons) == 0)
		return;

	/* the list keeps its apps while they are posted */
	addon_apps = g_ptr_array_sized_new (gs_app_list_length (addons));
	for (guint i = 0; i < gs_app_list_length (addons); i++)
		g_ptr_array_add (addon_apps, gs_app_list_index (addons, i));
	have &= ~(GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS |
		  GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEWS |
		  GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEW_RATINGS);
	post_facts (plugin_loader, addon_apps, NULL, NULL, have, provenance, gens, NULL, FALSE, FALSE, 0);
}

/* Posts what a finished job returned to the store (ARCHITECTURE.md, 7.1):
 * one FACTS message per source, stamped with the generations the job was
 * dispatched with, and the result set of a list the store keeps. */
static void
post_job_facts (GsPluginLoader *plugin_loader,
		GsPluginJob    *plugin_job,
		GArray         *gens)
{
	GsAppList *list = NULL;
	GsProvenance provenance = GS_PROVENANCE_CARRIED;
	GsPluginRefineRequireFlags have = 0;  /* what the job asked the plugins for */
	g_autofree gchar *query = NULL;
	gboolean installed = FALSE;
	g_autoptr(GPtrArray) apps = NULL;
	g_autoptr(GPtrArray) extras = NULL;
	g_autoptr(GHashTable) alternates = NULL;
	GHashTable *groups = NULL;
	guint truncated_peak = 0;

	/* its apps reach the store another way, or not at all (11.1) */
	if (gs_plugin_job_get_store_posting (plugin_job) == GS_PLUGIN_JOB_STORE_POST_NOTHING)
		return;

	if (GS_IS_PLUGIN_JOB_LIST_APPS (plugin_job)) {
		g_autoptr(GsAppQuery) app_query = NULL;

		list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job));
		query = store_query_for_job (plugin_job, &installed);
		groups = gs_plugin_job_list_apps_get_dedupe_groups (GS_PLUGIN_JOB_LIST_APPS (plugin_job));
		g_object_get (plugin_job, "query", &app_query, NULL);
		if (app_query != NULL)
			have = gs_app_query_get_refine_require_flags (app_query);
	} else if (GS_IS_PLUGIN_JOB_REFINE (plugin_job)) {
		GsPluginRefineFlags job_flags = 0;

		list = gs_plugin_job_refine_get_result_list (GS_PLUGIN_JOB_REFINE (plugin_job));
		g_object_get (plugin_job, "job-flags", &job_flags, "require-flags", &have, NULL);
		if (job_flags & GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE)
			provenance = GS_PROVENANCE_LOOKUP;
	} else if (GS_IS_PLUGIN_JOB_FILE_TO_APP (plugin_job)) {
		/* the job refines the app it made with these */
		list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job));
		g_object_get (plugin_job, "refine-require-flags", &have, NULL);
	} else if (GS_IS_PLUGIN_JOB_URL_TO_APP (plugin_job)) {
		list = gs_plugin_job_url_to_app_get_result_list (GS_PLUGIN_JOB_URL_TO_APP (plugin_job));
		g_object_get (plugin_job, "refine-require-flags", &have, NULL);
	} else if (GS_IS_PLUGIN_JOB_LIST_DISTRO_UPGRADES (plugin_job)) {
		list = gs_plugin_job_list_distro_upgrades_get_result_list (GS_PLUGIN_JOB_LIST_DISTRO_UPGRADES (plugin_job));
	} else if (GS_IS_PLUGIN_JOB_INSTALL_APPS (plugin_job) ||
		   GS_IS_PLUGIN_JOB_UNINSTALL_APPS (plugin_job) ||
		   GS_IS_PLUGIN_JOB_UPDATE_APPS (plugin_job)) {
		/* the operation jobs refine their apps with a state lookup at
		 * their end; the operation observer comes with stage 3 */
		if (GS_IS_PLUGIN_JOB_INSTALL_APPS (plugin_job))
			list = gs_plugin_job_install_apps_get_apps (GS_PLUGIN_JOB_INSTALL_APPS (plugin_job));
		else if (GS_IS_PLUGIN_JOB_UNINSTALL_APPS (plugin_job))
			list = gs_plugin_job_uninstall_apps_get_apps (GS_PLUGIN_JOB_UNINSTALL_APPS (plugin_job));
		else
			list = gs_plugin_job_update_apps_get_apps (GS_PLUGIN_JOB_UPDATE_APPS (plugin_job));
		provenance = GS_PROVENANCE_LOOKUP;
	}
	if (list == NULL) {
		/* every dispatched list of a kept query ends with one message */
		if (query != NULL)
			gs_store_post (plugin_loader->store, gs_msg_new_result_failed (query));
		return;
	}

	/* the list keeps its apps while they are posted */
	apps = g_ptr_array_sized_new (gs_app_list_length (list));
	for (guint i = 0; i < gs_app_list_length (list); i++)
		g_ptr_array_add (apps, gs_app_list_index (list, i));
	if (gs_app_list_has_flag (list, GS_APP_LIST_FLAG_IS_TRUNCATED))
		truncated_peak = MAX (gs_app_list_get_size_peak (list), 1);

	if (query != NULL)
		collect_alternates (apps, groups, &extras, &alternates);

	/* a prefetch posts the keys and notes their objects, without facts (11.1) */
	post_facts (plugin_loader, apps, extras, alternates, have, provenance, gens, query, installed,
		    gs_plugin_job_get_store_posting (plugin_job) == GS_PLUGIN_JOB_STORE_POST_KEYS_ONLY,
		    truncated_peak);

	if ((have & GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS) != 0 &&
	    gs_plugin_job_get_store_posting (plugin_job) != GS_PLUGIN_JOB_STORE_POST_KEYS_ONLY)
		post_addons (plugin_loader, apps, have, provenance, gens);
}

/* Posts the end of a refine the store asked for a need (6.6), after its
 * facts: with the key the object has now, if the refine gave it another */
static void
post_need_done (GsPluginLoader *plugin_loader,
		GsPluginJob    *plugin_job,
		GsNeedOutcome   outcome)
{
	guint64 serial = 0;
	GRefString *key = gs_plugin_job_get_store_need (plugin_job, &serial);
	g_autoptr(GRefString) moved_to = NULL;

	if (key == NULL)
		return;
	if (outcome == GS_NEED_DONE_OK && GS_IS_PLUGIN_JOB_REFINE (plugin_job)) {
		GsAppList *list = gs_plugin_job_refine_get_result_list (GS_PLUGIN_JOB_REFINE (plugin_job));

		for (guint i = 0; list != NULL && i < gs_app_list_length (list) && moved_to == NULL; i++)
			moved_to = gs_app_key_for_app (gs_app_list_index (list, i));
	}
	gs_store_post (plugin_loader->store, gs_msg_new_need_done (key, serial, outcome, moved_to));
}

static void
run_job_cb (GObject      *source_object,
            GAsyncResult *result,
            gpointer      user_data)
{
	GsPluginJob *plugin_job = GS_PLUGIN_JOB (source_object);
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
#ifdef HAVE_SYSPROF
	JobProcessData *data = g_task_get_task_data (task);
#endif
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (g_task_get_source_object (task));
	g_autoptr(GError) local_error = NULL;

	GS_PROFILER_ADD_MARK_TAKE (PluginLoader,
				   data->begin_time_nsec,
				   g_strdup_printf ("process-thread:%s", G_OBJECT_TYPE_NAME (plugin_job)),
				   gs_plugin_job_to_string (plugin_job));

	if (!gs_plugin_job_run_finish (plugin_job, result, &local_error)) {
		const gchar *query = ((JobProcessData *) g_task_get_task_data (task))->query;
		gboolean cancelled = gs_utils_error_is_cancelled (local_error);
		guint64 need_serial;
		GRefString *need_key = gs_plugin_job_get_store_need (plugin_job, &need_serial);

		/* a view only learns that its need failed from the store */
		if (need_key != NULL && !cancelled)
			g_warning ("failed to refine %s: %s", need_key, local_error->message);
		g_task_return_error (task, g_steal_pointer (&local_error));
		if (query != NULL)
			gs_store_post (plugin_loader->store, gs_msg_new_result_failed (query));
		post_need_done (plugin_loader, plugin_job,
				cancelled ? GS_NEED_DONE_CANCELLED : GS_NEED_DONE_FAILED);
		return;
	}

	if (GS_IS_PLUGIN_JOB_INSTALL_APPS (plugin_job) ||
	    GS_IS_PLUGIN_JOB_UNINSTALL_APPS (plugin_job)) {
		GsAppList *apps = NULL;

		if (GS_IS_PLUGIN_JOB_INSTALL_APPS (plugin_job))
			apps = gs_plugin_job_install_apps_get_apps (GS_PLUGIN_JOB_INSTALL_APPS (plugin_job));
		else
			apps = gs_plugin_job_uninstall_apps_get_apps (GS_PLUGIN_JOB_UNINSTALL_APPS (plugin_job));

		/* unstage the addons of the apps the operation was done on;
		 * an app the plugin left queued for the network keeps them */
		for (guint i = 0; i < gs_app_list_length (apps); i++) {
			GsApp *app = gs_app_list_index (apps, i);
			g_autoptr(GsAppList) addons = NULL;

			if (gs_app_get_state (app) == GS_APP_STATE_QUEUED_FOR_INSTALL)
				continue;

			addons = gs_app_dup_addons (app);
			for (guint j = 0; addons != NULL && j < gs_app_list_length (addons); j++) {
				GsApp *addon = gs_app_list_index (addons, j);
				if (gs_app_get_to_be_installed (addon))
					gs_app_set_to_be_installed (addon, FALSE);
			}
		}
	}

	g_task_return_boolean (task, TRUE);

	/* after the caller has its result, which it should not wait for this */
	post_job_facts (plugin_loader, plugin_job,
			((JobProcessData *) g_task_get_task_data (task))->gens);
	post_need_done (plugin_loader, plugin_job, GS_NEED_DONE_OK);
}

typedef struct {
	GWeakRef parent_cancellable_weak;
	gulong handler_id;
} CancellableData;

static void
cancellable_data_free (CancellableData *data)
{
	g_autoptr(GCancellable) parent_cancellable = g_weak_ref_get (&data->parent_cancellable_weak);

	if (parent_cancellable != NULL)
		g_cancellable_disconnect (parent_cancellable, data->handler_id);

	g_weak_ref_clear (&data->parent_cancellable_weak);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (CancellableData, cancellable_data_free)

static void job_process_event_cb (GsPluginJob   *plugin_job,
                                  GsPlugin      *plugin,
                                  GsPluginEvent *event,
                                  void          *user_data);
static gboolean job_process_setup_complete_cb (GCancellable *cancellable,
                                               gpointer      user_data);
static void job_process_cb (GTask *task);
static void plugin_job_completed_cb (GsPluginJob *plugin_job,
                                     gpointer     user_data);

typedef struct {
	GsPluginLoader	*plugin_loader;  /* (owned) */
	GsPluginJob	*plugin_job;  /* (owned) */
	guint		 signal_id;
} JobSignalData;

static void
job_signal_data_free (JobSignalData *data)
{
	g_object_unref (data->plugin_loader);
	g_object_unref (data->plugin_job);
	g_free (data);
}

static gboolean
emit_job_signal_cb (gpointer user_data)
{
	JobSignalData *data = user_data;

	g_signal_emit (data->plugin_loader, data->signal_id, 0, data->plugin_job);
	return G_SOURCE_REMOVE;
}

/* The job-added and job-removed signals are for the UI (the trace), so they
 * are emitted on the main context whichever thread added or removed the
 * job, in the order the jobs came and went. */
static void
emit_job_signal (GsPluginLoader *plugin_loader,
		 guint           signal_id,
		 GsPluginJob    *plugin_job)
{
	JobSignalData *data;

	/* only the UI trace listens; don't queue an idle per job without it */
	if (!g_signal_has_handler_pending (plugin_loader, signal_id, 0, FALSE))
		return;

	data = g_new0 (JobSignalData, 1);
	data->plugin_loader = g_object_ref (plugin_loader);
	data->plugin_job = g_object_ref (plugin_job);
	data->signal_id = signal_id;
	/* always from an idle, as the job manager's watches were, so the
	 * trace sees a job after the call which started it has returned */
	g_idle_add_full (G_PRIORITY_DEFAULT, emit_job_signal_cb, data,
			 (GDestroyNotify) job_signal_data_free);
}

/* Tracks @plugin_job for as long as it is running: the job manager of old,
 * folded into the loader that is its only owner. Jobs are added and
 * removed from any thread (plugin tests and sync helpers run them off the
 * main thread), so the list is locked. */
static void
gs_plugin_loader_track_job_added (GsPluginLoader *plugin_loader,
                                  GsPluginJob    *plugin_job)
{
	gboolean shutting_down;

	g_mutex_lock (&plugin_loader->jobs_mutex);
	g_ptr_array_add (plugin_loader->active_plugin_jobs, g_object_ref (plugin_job));
	shutting_down = plugin_loader->shutting_down;
	g_mutex_unlock (&plugin_loader->jobs_mutex);

	g_signal_connect (plugin_job, "completed", G_CALLBACK (plugin_job_completed_cb), plugin_loader);
	emit_job_signal (plugin_loader, signals[SIGNAL_JOB_ADDED], plugin_job);

	/* the updates a check for updates finds are no operation's, however
	 * soon after one the plugin reports them (ARCHITECTURE.md, 9.5) */
	if (GS_IS_PLUGIN_JOB_REFRESH_METADATA (plugin_job))
		gs_store_post (plugin_loader->store, gs_msg_new_job_tail_ended (0));

	/* A job started after gs_plugin_loader_wait_until_idle_async() is
	 * cancelled as soon as it is added, as the old job manager did */
	if (shutting_down)
		gs_plugin_job_cancel (plugin_job);
}

static void
gs_plugin_loader_track_job_removed (GsPluginLoader *plugin_loader,
                                    GsPluginJob    *plugin_job)
{
	g_autoptr(GPtrArray) done = NULL;
	g_autoptr(GsPluginJob) job_ref = NULL;
	guint index;

	g_mutex_lock (&plugin_loader->jobs_mutex);
	if (!g_ptr_array_find (plugin_loader->active_plugin_jobs, plugin_job, &index)) {
		g_mutex_unlock (&plugin_loader->jobs_mutex);
		return;
	}
	job_ref = g_ptr_array_steal_index_fast (plugin_loader->active_plugin_jobs, index);
	if (plugin_loader->shutting_down && plugin_loader->active_plugin_jobs->len == 0) {
		done = g_steal_pointer (&plugin_loader->idle_tasks);
		plugin_loader->idle_tasks = g_ptr_array_new_with_free_func (g_object_unref);
	}
	g_mutex_unlock (&plugin_loader->jobs_mutex);

	g_signal_handlers_disconnect_by_func (plugin_job, plugin_job_completed_cb, plugin_loader);
	emit_job_signal (plugin_loader, signals[SIGNAL_JOB_REMOVED], plugin_job);

	for (guint i = 0; done != NULL && i < done->len; i++)
		g_task_return_boolean (g_ptr_array_index (done, i), TRUE);
}

static void
plugin_job_completed_cb (GsPluginJob *plugin_job,
                         gpointer     user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (user_data);

	gs_plugin_loader_track_job_removed (plugin_loader, plugin_job);
}

/**
 * gs_plugin_loader_wait_until_idle_async:
 * @plugin_loader: a #GsPluginLoader
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: a callback to call when done
 * @user_data: user data for @callback
 *
 * Cancels every #GsPluginJob currently running and waits until none are
 * left, so shutdown does not tear down a plugin backend mid-operation. Any
 * job added after this call is cancelled as soon as it starts.
 *
 * Finish the call with gs_plugin_loader_wait_until_idle_finish().
 *
 * Since: 49
 */
void
gs_plugin_loader_wait_until_idle_async (GsPluginLoader *plugin_loader,
					GCancellable *cancellable,
					GAsyncReadyCallback callback,
					gpointer user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GPtrArray) running = NULL;

	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));

	task = g_task_new (plugin_loader, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_loader_wait_until_idle_async);

	g_mutex_lock (&plugin_loader->jobs_mutex);
	plugin_loader->shutting_down = TRUE;
	running = g_ptr_array_copy (plugin_loader->active_plugin_jobs, (GCopyFunc) (void (*)(void)) g_object_ref, NULL);
	g_ptr_array_set_free_func (running, g_object_unref);
	/* Completed from gs_plugin_loader_track_job_removed() once the last
	 * active job (including any started while shutting down) is gone.
	 * More than one caller can be waiting at once (quit and restart share
	 * this path). */
	if (running->len > 0)
		g_ptr_array_add (plugin_loader->idle_tasks, g_object_ref (task));
	g_mutex_unlock (&plugin_loader->jobs_mutex);

	if (running->len == 0) {
		g_task_return_boolean (task, TRUE);
		return;
	}
	for (guint i = 0; i < running->len; i++)
		gs_plugin_job_cancel (g_ptr_array_index (running, i));
}

/**
 * gs_plugin_loader_wait_until_idle_finish:
 * @plugin_loader: a #GsPluginLoader
 * @result: a #GAsyncResult
 * @error: (out) (nullable): a reference to an #GError, or %NULL
 *
 * Finish the call of gs_plugin_loader_wait_until_idle_async().
 *
 * Returns: %TRUE, when succeeded, or %FALSE on failure with the @error set
 *
 * Since: 49
 */
gboolean
gs_plugin_loader_wait_until_idle_finish (GsPluginLoader *plugin_loader,
					 GAsyncResult *result,
					 GError **error)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), FALSE);
	g_return_val_if_fail (g_task_is_valid (G_TASK (result), plugin_loader), FALSE);

	return g_task_propagate_boolean (G_TASK (result), error);
}

/**
 * gs_plugin_loader_job_process_async:
 * @plugin_loader: A #GsPluginLoader
 * @plugin_job: job to process
 * @cancellable: a #GCancellable, or %NULL
 * @callback: function to call when complete
 * @user_data: user data to pass to @callback
 *
 * This method calls all plugins.
 *
 * If the #GsPluginLoader is still being set up, this function will wait until
 * setup is complete before running.
 **/
void
gs_plugin_loader_job_process_async (GsPluginLoader *plugin_loader,
				    GsPluginJob *plugin_job,
				    GCancellable *cancellable,
				    GAsyncReadyCallback callback,
				    gpointer user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GCancellable) cancellable_job = NULL;
	g_autofree gchar *task_name = NULL;
	g_autoptr(JobProcessData) data = NULL;
	gboolean installed = FALSE;

	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (GS_IS_PLUGIN_JOB (plugin_job));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task_name = g_strdup_printf ("%s %s", G_STRFUNC, G_OBJECT_TYPE_NAME (plugin_job));
	cancellable_job = (cancellable != NULL) ? g_object_ref (cancellable) : NULL;

	gs_plugin_loader_track_job_added (plugin_loader, plugin_job);

	task = g_task_new (plugin_loader, cancellable_job, callback, user_data);
	g_task_set_name (task, task_name);
	data = g_new0 (JobProcessData, 1);
	data->plugin_job = g_object_ref (plugin_job);
	data->begin_time_nsec = 0;  /* set in job_process_cb() */
	data->gens = gs_store_dup_gens (plugin_loader->store);
	data->query = store_query_for_job (plugin_job, &installed);
	if (data->query != NULL) {
		/* the load ends under the key it started with */
		gs_plugin_job_set_store_query (plugin_job, data->query);
		gs_store_post (plugin_loader->store, gs_msg_new_result_started (data->query, installed));
	}
	data->event_handler_id = g_signal_connect (plugin_job, "event", G_CALLBACK (job_process_event_cb), task);
	g_task_set_task_data (task, g_steal_pointer (&data), (GDestroyNotify) job_process_data_free);

	/* Wait until the plugin has finished setting up.
	 *
	 * Do this using a #GCancellable. While we’re not using the #GCancellable
	 * to cancel anything, it is a reliable way to signal between threads
	 * without polling, waking up all waiting #GMainContexts when it’s
	 * ‘cancelled’. */
	if (plugin_loader->setup_complete) {
		job_process_cb (task);
	} else {
		g_autoptr(GSource) cancellable_source = g_cancellable_source_new (plugin_loader->setup_complete_cancellable);
		g_task_attach_source (task, cancellable_source, G_SOURCE_FUNC (job_process_setup_complete_cb));
	}
}

static void
job_process_event_cb (GsPluginJob   *plugin_job,
                      GsPlugin      *plugin,
                      GsPluginEvent *event,
                      void          *user_data)
{
	GTask *task = G_TASK (user_data);
	GsPluginLoader *plugin_loader = g_task_get_source_object (task);

	gs_plugin_event_set_job (event, plugin_job);
	gs_plugin_loader_add_event (plugin_loader, event);
}

static gboolean
job_process_setup_complete_cb (GCancellable *cancellable,
                               gpointer      user_data)
{
	GTask *task = G_TASK (user_data);

	job_process_cb (task);

	return G_SOURCE_REMOVE;
}

static void
job_process_cb (GTask *task)
{
	JobProcessData *data = g_task_get_task_data (task);
	GsPluginJob *plugin_job = data->plugin_job;
	GsPluginLoader *plugin_loader = g_task_get_source_object (task);
	GCancellable *cancellable = g_task_get_cancellable (task);

#ifdef HAVE_SYSPROF
	data->begin_time_nsec = SYSPROF_CAPTURE_CURRENT_TIME;
#endif

	gs_plugin_job_run_async (plugin_job, plugin_loader, cancellable,
				 run_job_cb, g_object_ref (task));
}

/******************************************************************************/

/**
 * gs_plugin_loader_get_plugins:
 * @plugin_loader: a #GsPluginLoader
 *
 * Get the set of currently loaded plugins.
 *
 * This includes disabled plugins, which should be checked for using
 * gs_plugin_get_enabled().
 *
 * This is intended to be used by internal gnome-software code. Plugin and UI
 * code should typically use #GsPluginJob to run operations.
 *
 * Returns: (transfer none) (element-type GsPlugin): list of #GsPlugins
 * Since: 42
 */
GPtrArray *
gs_plugin_loader_get_plugins (GsPluginLoader *plugin_loader)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);

	return plugin_loader->plugins;
}

static void app_create_cb (GObject      *source_object,
                           GAsyncResult *result,
                           gpointer      user_data);

/**
 * gs_plugin_loader_app_create_async:
 * @plugin_loader: a #GsPluginLoader
 * @unique_id: a unique_id
 * @cancellable: a #GCancellable, or %NULL
 * @callback: function to call when complete
 * @user_data: user data to pass to @callback
 *
 * Create a #GsApp identified by @unique_id asynchronously.
 * Finish the call with gs_plugin_loader_app_create_finish().
 *
 * If the #GsPluginLoader is still being set up, this function will wait until
 * setup is complete before running.
 *
 * Since: 41
 **/
void
gs_plugin_loader_app_create_async (GsPluginLoader *plugin_loader,
				   const gchar *unique_id,
				   GCancellable *cancellable,
				   GAsyncReadyCallback callback,
				   gpointer user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GsPluginJob) refine_job = NULL;

	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (unique_id != NULL);
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (plugin_loader, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_loader_app_create_async);
	g_task_set_task_data (task, g_strdup (unique_id), g_free);

	/* use the plugin loader to convert a wildcard app */
	app = gs_app_new (NULL);
	gs_app_add_quirk (app, GS_APP_QUIRK_IS_WILDCARD);
	gs_app_set_from_unique_id (app, unique_id, AS_COMPONENT_KIND_UNKNOWN);
	gs_app_list_add (list, app);

	/* Refine the wildcard app. */
	refine_job = gs_plugin_job_refine_new (list, GS_PLUGIN_REFINE_FLAGS_DISABLE_FILTERING, GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID);
	gs_plugin_loader_job_process_async (plugin_loader, refine_job,
					    cancellable,
					    app_create_cb,
					    g_steal_pointer (&task));
}

static void
app_create_cb (GObject      *source_object,
               GAsyncResult *result,
               gpointer      user_data)
{
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (g_task_get_source_object (task));
	const gchar *unique_id = g_task_get_task_data (task);
	g_autoptr(GsPluginJobRefine) refine_job = NULL;
	GsAppList *list = NULL;
	g_autoptr(GError) local_error = NULL;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, result, (GsPluginJob **) &refine_job, &local_error)) {
		g_prefix_error (&local_error, "Failed to refine '%s': ", unique_id);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	/* return the matching GsApp */
	list = gs_plugin_job_refine_get_result_list (refine_job);
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app_tmp = gs_app_list_index (list, i);
		if (g_strcmp0 (unique_id, gs_app_get_unique_id (app_tmp)) == 0) {
			g_task_return_pointer (task, g_object_ref (app_tmp), g_object_unref);
			return;
		}
	}

	/* return the first returned app that's not a wildcard */
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app_tmp = gs_app_list_index (list, i);
		if (!gs_app_has_quirk (app_tmp, GS_APP_QUIRK_IS_WILDCARD)) {
			g_debug ("returning imperfect match: %s != %s",
				 unique_id, gs_app_get_unique_id (app_tmp));
			g_task_return_pointer (task, g_object_ref (app_tmp), g_object_unref);
			return;
		}
	}

	/* does not exist */
	g_task_return_new_error (task,
				 GS_PLUGIN_ERROR,
				 GS_PLUGIN_ERROR_FAILED,
				 "Failed to create an app for '%s'", unique_id);
}

/**
 * gs_plugin_loader_app_create_finish:
 * @plugin_loader: a #GsPluginLoader
 * @res: a #GAsyncResult
 * @error: A #GError, or %NULL
 *
 * Finishes call to gs_plugin_loader_app_create_async().
 *
 * Returns: (transfer full): a #GsApp, or %NULL on error.
 *
 * Since: 41
 **/
GsApp *
gs_plugin_loader_app_create_finish (GsPluginLoader *plugin_loader,
				    GAsyncResult *res,
				    GError **error)
{
	GsApp *app;

	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);
	g_return_val_if_fail (G_IS_TASK (res), NULL);
	g_return_val_if_fail (g_task_is_valid (res, plugin_loader), NULL);
	g_return_val_if_fail (error == NULL || *error == NULL, NULL);

	app = g_task_propagate_pointer (G_TASK (res), error);
	gs_utils_error_convert_gio (error);
	return app;
}

/**
 * gs_plugin_loader_get_system_app_async:
 * @plugin_loader: a #GsPluginLoader
 * @cancellable: a #GCancellable, or %NULL
 * @callback: function to call when complete
 * @user_data: user data to pass to @callback
 *
 * Get the application that represents the currently installed OS
 * asynchronously. Finish the call with gs_plugin_loader_get_system_app_finish().
 *
 * Since: 41
 **/
void
gs_plugin_loader_get_system_app_async (GsPluginLoader *plugin_loader,
				       GCancellable *cancellable,
				       GAsyncReadyCallback callback,
				       gpointer user_data)
{
	gs_plugin_loader_app_create_async (plugin_loader, "*/*/*/system/*", cancellable, callback, user_data);
}

/**
 * gs_plugin_loader_get_system_app_finish:
 * @plugin_loader: a #GsPluginLoader
 * @res: a #GAsyncResult
 * @error: A #GError, or %NULL
 *
 * Finishes call to gs_plugin_loader_get_system_app_async().
 *
 * Returns: (transfer full): a #GsApp, which represents
 *    the currently installed OS, or %NULL on error.
 *
 * Since: 41
 **/
GsApp *
gs_plugin_loader_get_system_app_finish (GsPluginLoader *plugin_loader,
					GAsyncResult *res,
					GError **error)
{
	return gs_plugin_loader_app_create_finish (plugin_loader, res, error);
}

/**
 * gs_plugin_loader_get_odrs_provider:
 * @plugin_loader: a #GsPluginLoader
 *
 * Get the singleton #GsOdrsProvider which provides access to ratings and
 * reviews data from ODRS.
 *
 * Returns: (transfer none) (nullable): a #GsOdrsProvider, or %NULL if disabled
 * Since: 41
 */
GsOdrsProvider *
gs_plugin_loader_get_odrs_provider (GsPluginLoader *plugin_loader)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);

	return plugin_loader->odrs_provider;
}

void
gs_plugin_loader_emit_operation_finished (GsPluginLoader *plugin_loader,
					  GsPluginJob    *plugin_job,
					  const GError   *error)
{
	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));

	g_signal_emit (plugin_loader, signals[SIGNAL_OPERATION_FINISHED], 0, plugin_job, error);
}

/**
 * gs_plugin_loader_post_app_state:
 * @plugin_loader: a #GsPluginLoader
 * @app: an object of a plugin whose state the caller changed itself
 *
 * Posts what @app says now to the store, as the end of an operation does
 * (ARCHITECTURE.md, 7.3), at the current generations: for the rare state a
 * page sets on a plugin's object, such as a downloaded upgrade it learns is
 * out of date. Main thread only.
 */
void
gs_plugin_loader_post_app_state (GsPluginLoader *plugin_loader,
				 GsApp          *app)
{
	g_autoptr(GArray) gens = NULL;
	g_autoptr(GPtrArray) apps = NULL;

	g_return_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader));
	g_return_if_fail (GS_IS_APP (app));

	gens = gs_store_dup_gens (plugin_loader->store);
	apps = g_ptr_array_new ();
	g_ptr_array_add (apps, app);
	post_facts (plugin_loader, apps, NULL, NULL, 0, GS_PROVENANCE_OPERATION, gens,
		    NULL, FALSE, FALSE, 0);
}

/**
 * gs_plugin_loader_get_store:
 * @plugin_loader: a #GsPluginLoader
 *
 * Get the store (ARCHITECTURE.md, section 6).
 *
 * Returns: (transfer none): the store
 */
GsStore *
gs_plugin_loader_get_store (GsPluginLoader *plugin_loader)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);

	return plugin_loader->store;
}

/**
 * gs_plugin_loader_get_category_manager:
 * @plugin_loader: a #GsPluginLoader
 *
 * Get the category manager singleton.
 *
 * Returns: (transfer none): a category manager
 * Since: 40
 */
GsCategoryManager *
gs_plugin_loader_get_category_manager (GsPluginLoader *plugin_loader)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (plugin_loader), NULL);

	return plugin_loader->category_manager;
}

/**
 * gs_plugin_loader_get_cpu_priority:
 * @self: a plugin loader
 *
 * Gets the CPU priority of the plugins.
 *
 * Returns: a CPU priority, as a `G_PRIORITY_*` value
 * Since: 50
 */
int
gs_plugin_loader_get_cpu_priority (GsPluginLoader *self)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (self), G_PRIORITY_DEFAULT);

	return self->cpu_priority;
}

/**
 * gs_plugin_loader_set_cpu_priority:
 * @self: a plugin loader
 * @cpu_priority: new priority for the plugins to use, using the `G_PRIORITY_*`
 *   constants; default to `G_PRIORITY_DEFAULT`
 *
 * Sets the CPU priority of the plugins, for example for their worker threads.
 *
 * This is intended to be used for long-term priority changes (for example, if
 * the main gnome-software window is closed or opened) rather than changing the
 * priority of individual jobs.
 *
 * Since: 50
 */
void
gs_plugin_loader_set_cpu_priority (GsPluginLoader *self,
                                   int             cpu_priority)
{
	g_return_if_fail (GS_IS_PLUGIN_LOADER (self));

	if (self->cpu_priority != cpu_priority) {
		self->cpu_priority = cpu_priority;
		g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_CPU_PRIORITY]);

		if (self->icon_downloader != NULL)
			gs_icon_downloader_update_priority (self->icon_downloader, self->system_bus_connection, cpu_priority);
	}
}

/**
 * gs_plugin_loader_get_icon_downloader:
 * @self: a plugin loader
 *
 * Returns an internal #GsIconDownloader. It can be %NULL, like
 * before setup() and after shutdown().
 *
 * Returns: (transfer none) (nullable): a #GsIconDownloader, or %NULL
 *
 * Since: 51
 **/
GsIconDownloader *
gs_plugin_loader_get_icon_downloader (GsPluginLoader *self)
{
	g_return_val_if_fail (GS_IS_PLUGIN_LOADER (self), NULL);

	return self->icon_downloader;
}
