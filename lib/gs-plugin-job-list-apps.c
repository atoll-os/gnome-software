/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2022 Endless OS Foundation LLC
 *
 * Author: Philip Withnall <pwithnall@endlessos.org>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-plugin-job-list-apps
 * @short_description: A plugin job to list apps according to a search query
 *
 * #GsPluginJobListApps is a #GsPluginJob representing an operation to
 * list apps which match a given query, from all #GsPlugins.
 *
 * The known properties on the set of apps returned by this operation can be
 * controlled with the #GsAppQuery:refine-flags property of the query. All
 * results will be refined using the given set of refine flags. See
 * #GsPluginJobRefine.
 *
 * This class is a wrapper around #GsPluginClass.list_apps_async,
 * calling it for all loaded plugins, with #GsPluginJobRefine used to refine
 * them.
 *
 * Retrieve the resulting #GsAppList using
 * gs_plugin_job_list_apps_get_result_list().
 *
 * See also: #GsPluginClass.list_apps_async
 * Since: 43
 */

#include "config.h"

#include <glib.h>
#include <glib-object.h>

#include "gs-app.h"
#include "gs-app-list-private.h"
#include "gs-app-query.h"
#include "gs-enums.h"
#include "gs-plugin-job.h"
#include "gs-plugin-job-list-apps.h"
#include "gs-plugin-job-private.h"
#include "gs-plugin-job-refine.h"
#include "gs-plugin-private.h"
#include "gs-plugin-types.h"
#include "gs-profiler.h"
#include "gs-utils.h"

struct _GsPluginJobListApps
{
	GsPluginJob parent;

	/* Input arguments. */
	GsAppQuery *query;  /* (owned) (nullable) */
	GsPluginListAppsFlags flags;
	GsAppListSortFunc presort_func;  /* (nullable) */
	gpointer presort_func_data;

	/* In-progress data. */
	GsAppList *merged_list;  /* (owned) (nullable) */
	GError *saved_error;  /* (owned) (nullable) */
	guint n_pending_ops;

	/* Apps waiting to be refined, and the ones which were refined and
	 * filtered. They are refined in batches with
	 * %GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED, otherwise at once. */
	GsAppList *unrefined_list;  /* (owned) (nullable) */
	guint n_unrefined_done;
	guint batch_size;
	GsAppList *refined_list;  /* (owned) (nullable) */
	GsPluginRefineRequireFlags require_flags;

	/* Results. */
	GsAppList *result_list;  /* (owned) (nullable) */
	GHashTable *dedupe_groups;  /* (owned) (nullable) (element-type GsApp GPtrArray),
				     * the duplicates of each app kept, with
				     * %GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED only */

#ifdef HAVE_SYSPROF
	gint64 begin_time_nsec;
#endif
};

G_DEFINE_TYPE (GsPluginJobListApps, gs_plugin_job_list_apps, GS_TYPE_PLUGIN_JOB)

/* With %GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED, apps are refined in batches
 * of this many times #GsAppQuery:max-results, as some of them are filtered out */
#define REFINE_BATCH_FACTOR 3

typedef enum {
	PROP_QUERY = 1,
	PROP_FLAGS,
} GsPluginJobListAppsProperty;

static GParamSpec *props[PROP_FLAGS + 1] = { NULL, };

static void
gs_plugin_job_list_apps_dispose (GObject *object)
{
	GsPluginJobListApps *self = GS_PLUGIN_JOB_LIST_APPS (object);

	g_assert (self->merged_list == NULL);
	g_assert (self->saved_error == NULL);
	g_assert (self->n_pending_ops == 0);
	g_assert (self->unrefined_list == NULL);
	g_assert (self->refined_list == NULL);

	g_clear_object (&self->result_list);
	g_clear_pointer (&self->dedupe_groups, g_hash_table_unref);
	g_clear_object (&self->query);

	G_OBJECT_CLASS (gs_plugin_job_list_apps_parent_class)->dispose (object);
}

static void
gs_plugin_job_list_apps_get_property (GObject    *object,
                                      guint       prop_id,
                                      GValue     *value,
                                      GParamSpec *pspec)
{
	GsPluginJobListApps *self = GS_PLUGIN_JOB_LIST_APPS (object);

	switch ((GsPluginJobListAppsProperty) prop_id) {
	case PROP_QUERY:
		g_value_set_object (value, self->query);
		break;
	case PROP_FLAGS:
		g_value_set_flags (value, self->flags);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_plugin_job_list_apps_set_property (GObject      *object,
                                      guint         prop_id,
                                      const GValue *value,
                                      GParamSpec   *pspec)
{
	GsPluginJobListApps *self = GS_PLUGIN_JOB_LIST_APPS (object);

	switch ((GsPluginJobListAppsProperty) prop_id) {
	case PROP_QUERY:
		/* Construct only. */
		g_assert (self->query == NULL);
		self->query = g_value_dup_object (value);
		g_object_notify_by_pspec (object, props[prop_id]);
		break;
	case PROP_FLAGS:
		/* Construct only. */
		g_assert (self->flags == 0);
		self->flags = g_value_get_flags (value);
		g_object_notify_by_pspec (object, props[prop_id]);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static gboolean
gs_plugin_job_list_apps_get_interactive (GsPluginJob *job)
{
	GsPluginJobListApps *self = GS_PLUGIN_JOB_LIST_APPS (job);
	return (self->flags & GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE) != 0;
}

/* Whether the result is filtered with filter_valid_apps(), which lists of
 * apps are and lists of repositories are not: its refine then tells the
 * plugins so (%GS_PLUGIN_REFINE_FLAGS_FILTERED). */
static gboolean
filters_valid_apps (GsPluginJobListApps *self)
{
	const AsComponentKind *component_kinds = NULL;

	if (self->query != NULL)
		component_kinds = gs_app_query_get_component_kinds (self->query);

	return !gs_component_kind_array_contains (component_kinds, AS_COMPONENT_KIND_REPOSITORY);
}

static gboolean
filter_valid_apps (GsApp    *app,
                   gpointer  user_data)
{
	GsPluginJobListApps *self = GS_PLUGIN_JOB_LIST_APPS (user_data);
	GsPluginRefineFlags refine_flags = GS_PLUGIN_REFINE_FLAGS_NONE;

	if (self->query)
		refine_flags = gs_app_query_get_refine_flags (self->query);

	return gs_plugin_loader_app_is_valid (app, refine_flags);
}

/* Callers mark the job as interactive, and the refine done as part of it has to
 * be too, or plugins run it at a low priority. */
static GsPluginRefineFlags
get_refine_flags (GsPluginJobListApps *self)
{
	GsPluginRefineFlags refine_flags = GS_PLUGIN_REFINE_FLAGS_NONE;

	if (self->query != NULL)
		refine_flags = gs_app_query_get_refine_flags (self->query);
	if (self->flags & GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE)
		refine_flags |= GS_PLUGIN_REFINE_FLAGS_INTERACTIVE;

	return refine_flags;
}

static gboolean
filter_freely_licensed_apps (GsApp    *app,
			     gpointer  user_data)
{
	return (gs_app_get_kind (app) != AS_COMPONENT_KIND_GENERIC &&
		gs_app_get_kind (app) != AS_COMPONENT_KIND_DESKTOP_APP &&
		gs_app_get_kind (app) != AS_COMPONENT_KIND_CONSOLE_APP &&
		gs_app_get_kind (app) != AS_COMPONENT_KIND_WEB_APP) ||
	       gs_app_get_state (app) == GS_APP_STATE_INSTALLED ||
	       gs_app_get_state (app) == GS_APP_STATE_UPDATABLE ||
	       gs_app_get_state (app) == GS_APP_STATE_UPDATABLE_LIVE ||
	       gs_app_get_license_is_free (app);
}

static gboolean
filter_developer_verified_apps (GsApp    *app,
				gpointer  user_data)
{
	return gs_app_has_quirk (app, GS_APP_QUIRK_DEVELOPER_VERIFIED);
}

static gboolean
filter_updatable_apps (GsApp    *app,
                       gpointer  user_data)
{
	return (gs_app_is_updatable (app) ||
		gs_app_get_state (app) == GS_APP_STATE_DOWNLOADING ||
		gs_app_get_state (app) == GS_APP_STATE_INSTALLING);
}

static gboolean
filter_nonupdatable_apps (GsApp    *app,
                          gpointer  user_data)
{
	return !gs_app_is_updatable (app);
}

static gboolean
filter_sources (GsApp    *app,
                gpointer  user_data)
{
	return (gs_app_get_kind (app) == AS_COMPONENT_KIND_REPOSITORY);
}

static gboolean
app_filter_qt_for_gtk_and_compatible (GsApp    *app,
                                      gpointer  user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (user_data);

	/* hide the QT versions in preference to the GTK ones */
	if (g_strcmp0 (gs_app_get_id (app), "transmission-qt.desktop") == 0 ||
	    g_strcmp0 (gs_app_get_id (app), "nntpgrab_qt.desktop") == 0 ||
	    g_strcmp0 (gs_app_get_id (app), "gimagereader-qt4.desktop") == 0 ||
	    g_strcmp0 (gs_app_get_id (app), "gimagereader-qt5.desktop") == 0 ||
	    g_strcmp0 (gs_app_get_id (app), "nntpgrab_server_qt.desktop") == 0 ||
	    g_strcmp0 (gs_app_get_id (app), "hotot-qt.desktop") == 0) {
		g_debug ("removing QT version of %s",
			 gs_app_get_unique_id (app));
		return FALSE;
	}

	/* hide the KDE version in preference to the GTK one */
	if (g_strcmp0 (gs_app_get_id (app), "qalculate_kde.desktop") == 0) {
		g_debug ("removing KDE version of %s",
			 gs_app_get_unique_id (app));
		return FALSE;
	}

	/* hide the KDE version in preference to the Qt one */
	if (g_strcmp0 (gs_app_get_id (app), "kid3.desktop") == 0 ||
	    g_strcmp0 (gs_app_get_id (app), "kchmviewer.desktop") == 0) {
		g_debug ("removing KDE version of %s",
			 gs_app_get_unique_id (app));
		return FALSE;
	}

	return gs_plugin_loader_app_is_compatible (plugin_loader, app);
}

static void plugin_event_cb (GsPlugin      *plugin,
                             GsPluginEvent *event,
                             void          *user_data);
static void plugin_list_apps_cb (GObject      *source_object,
                                 GAsyncResult *result,
                                 gpointer      user_data);
static void finish_op (GTask  *task,
                       GError *error);
static void refine_next_batch (GTask *task);
static void finish_task (GTask     *task,
                         GsAppList *merged_list);

static void
gs_plugin_job_list_apps_run_async (GsPluginJob         *job,
                                   GsPluginLoader      *plugin_loader,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
	GsPluginJobListApps *self = GS_PLUGIN_JOB_LIST_APPS (job);
	g_autoptr(GTask) task = NULL;
	GPtrArray *plugins;  /* (element-type GsPlugin) */
	gboolean anything_ran = FALSE;
	g_autoptr(GError) local_error = NULL;

	task = g_task_new (job, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_job_list_apps_run_async);
	g_task_set_task_data (task, g_object_ref (plugin_loader), (GDestroyNotify) g_object_unref);

	/* run each plugin, keeping a counter of pending operations which is
	 * initialised to 1 until all the operations are started */
	self->n_pending_ops = 1;
	self->merged_list = gs_app_list_new ();
	plugins = gs_plugin_loader_get_plugins (plugin_loader);

#ifdef HAVE_SYSPROF
	self->begin_time_nsec = SYSPROF_CAPTURE_CURRENT_TIME;
#endif

	for (guint i = 0; i < plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugins, i);
		GsPluginClass *plugin_class = GS_PLUGIN_GET_CLASS (plugin);

		if (!gs_plugin_get_enabled (plugin))
			continue;
		if (plugin_class->list_apps_async == NULL)
			continue;

		/* at least one plugin supports this vfunc */
		anything_ran = TRUE;

		/* Handle cancellation */
		if (g_cancellable_set_error_if_cancelled (cancellable, &local_error))
			break;

		/* run the plugin */
		self->n_pending_ops++;
		plugin_class->list_apps_async (plugin, self->query, self->flags, plugin_event_cb, task, cancellable, plugin_list_apps_cb, g_object_ref (task));
	}

	if (!anything_ran) {
		g_set_error_literal (&local_error,
				     GS_PLUGIN_ERROR,
				     GS_PLUGIN_ERROR_NOT_SUPPORTED,
				     "no plugin could handle listing apps");
	}

	finish_op (task, g_steal_pointer (&local_error));
}

static void
plugin_event_cb (GsPlugin      *plugin,
                 GsPluginEvent *event,
                 void          *user_data)
{
	GTask *task = G_TASK (user_data);
	GsPluginJob *plugin_job = g_task_get_source_object (task);

	gs_plugin_job_emit_event (plugin_job, plugin, event);
}

static void
plugin_list_apps_cb (GObject      *source_object,
                     GAsyncResult *result,
                     gpointer      user_data)
{
	GsPlugin *plugin = GS_PLUGIN (source_object);
	GsPluginClass *plugin_class = GS_PLUGIN_GET_CLASS (plugin);
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginJobListApps *self = g_task_get_source_object (task);
	g_autoptr(GsAppList) plugin_apps = NULL;
	g_autoptr(GError) local_error = NULL;

	plugin_apps = plugin_class->list_apps_finish (plugin, result, &local_error);

	if (plugin_apps != NULL)
		gs_app_list_add_list (self->merged_list, plugin_apps);

	/* Only log errors from plugins. No need to discard everything when one plugin fails. */
	if (local_error != NULL &&
	    !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
	    !g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED)) {
		g_debug ("plugin '%s' failed to list apps: %s",
			 gs_plugin_get_name (plugin),
			 local_error->message);
		g_clear_error (&local_error);
	}

	GS_PROFILER_ADD_MARK_TAKE (PluginJobListApps,
				   self->begin_time_nsec,
				   g_strdup_printf ("%s:%s",
						    G_OBJECT_TYPE_NAME (self),
						    gs_plugin_get_name (plugin)),
				   NULL);

	finish_op (task, g_steal_pointer (&local_error));
}

/* Removes the duplicates in @list the query asks to. Which of them an
 * installed app is kept over depends on the install state, so then the
 * others are noted in @self->dedupe_groups: the store keeps them with the
 * result, and chooses among them from its records (ARCHITECTURE.md, 9.1). */
static void
filter_duplicates (GsPluginJobListApps *self,
		   GsAppList           *list)
{
	GsAppListFilterFlags dedupe_flags = GS_APP_LIST_FILTER_FLAG_NONE;

	if (self->query != NULL)
		dedupe_flags = gs_app_query_get_dedupe_flags (self->query);
	if (dedupe_flags == GS_APP_LIST_FILTER_FLAG_NONE)
		return;
	if ((dedupe_flags & GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED) && self->dedupe_groups == NULL)
		self->dedupe_groups = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
							     (GDestroyNotify) g_ptr_array_unref);
	gs_app_list_filter_duplicates_full (list, dedupe_flags, self->dedupe_groups);
}

/* Filters @list as requested by the query, and removes duplicates. */
static void
filter_apps (GsPluginJobListApps *self,
             GsPluginLoader      *plugin_loader,
             GsAppList           *list)
{
	GsAppQueryLicenseType license_type = GS_APP_QUERY_LICENSE_ANY;
	GsAppQueryDeveloperVerifiedType developer_verified_type = GS_APP_QUERY_DEVELOPER_VERIFIED_ANY;
	GsAppQueryTristate is_for_update = GS_APP_QUERY_TRISTATE_UNSET;
	GsAppListFilterFunc filter_func = NULL;
	gpointer filter_func_data = NULL;

	if (self->query != NULL) {
		license_type = gs_app_query_get_license_type (self->query);
		developer_verified_type = gs_app_query_get_developer_verified_type (self->query);
		is_for_update = gs_app_query_get_is_for_update (self->query);
	}

	if (!filters_valid_apps (self)) {
		/* Filtering for sources/repositories. */
		gs_app_list_filter (list, filter_sources, self);
	} else {
		/* Standard filtering for apps.
		 *
		 * FIXME: It feels like this filter should be done in a different layer. */
		gs_app_list_filter (list, filter_valid_apps, self);
		gs_app_list_filter (list, app_filter_qt_for_gtk_and_compatible, plugin_loader);

		if (license_type == GS_APP_QUERY_LICENSE_FOSS)
			gs_app_list_filter (list, filter_freely_licensed_apps, self);
		if (developer_verified_type == GS_APP_QUERY_DEVELOPER_VERIFIED_ONLY)
			gs_app_list_filter (list, filter_developer_verified_apps, self);
		if (is_for_update == GS_APP_QUERY_TRISTATE_TRUE)
			gs_app_list_filter (list, filter_updatable_apps, self);
		else if (is_for_update == GS_APP_QUERY_TRISTATE_FALSE)
			gs_app_list_filter (list, filter_nonupdatable_apps, self);
	}

	/* Caller-specified filtering. */
	if (self->query != NULL)
		filter_func = gs_app_query_get_filter_func (self->query, &filter_func_data);

	if (filter_func != NULL)
		gs_app_list_filter (list, filter_func, filter_func_data);

	/* Filter duplicates with priority, taking into account the source name
	 * & version, so we combine available updates with the installed app */
	filter_duplicates (self, list);
}

/* Only as many apps as needed are refined if requested, and if there are a lot
 * more apps than needed. */
static gboolean
refine_as_needed (GsPluginJobListApps *self,
                  GsAppList           *list)
{
	guint max_results;

	if (!(self->flags & GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED) ||
	    self->query == NULL)
		return FALSE;

	max_results = gs_app_query_get_max_results (self->query);

	return max_results > 0 && gs_app_list_length (list) > max_results * REFINE_BATCH_FACTOR;
}

/* @error is (transfer full) if non-%NULL */
static void
finish_op (GTask  *task,
           GError *error)
{
	GsPluginJobListApps *self = g_task_get_source_object (task);
	GsPluginLoader *plugin_loader = g_task_get_task_data (task);
	g_autoptr(GsAppList) merged_list = NULL;
	GsPluginRefineRequireFlags require_flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_NONE;
	GsAppQueryLicenseType license_type = GS_APP_QUERY_LICENSE_ANY;
	g_autoptr(GError) error_owned = g_steal_pointer (&error);

	if (error_owned != NULL && self->saved_error == NULL)
		self->saved_error = g_steal_pointer (&error_owned);
	else if (error_owned != NULL)
		g_debug ("Additional error while listing apps: %s", error_owned->message);

	g_assert (self->n_pending_ops > 0);
	self->n_pending_ops--;

	if (self->n_pending_ops > 0)
		return;

	/* Get the results of the parallel ops. */
	merged_list = g_steal_pointer (&self->merged_list);

	if (self->saved_error != NULL) {
		g_task_return_error (task, g_steal_pointer (&self->saved_error));
		g_signal_emit_by_name (G_OBJECT (self), "completed");
		return;
	}

	/* run refine() on each one if required */
	if (self->query != NULL) {
		require_flags = gs_app_query_get_refine_require_flags (self->query);
		license_type = gs_app_query_get_license_type (self->query);
	}

	if (!(require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE) &&
	    license_type != GS_APP_QUERY_LICENSE_ANY) {
		/* Needs the license information when filtering with it */
		require_flags |= GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE;
	}

	/* Icon content implies metadata. */
	if (require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_CONTENT)
		require_flags |= GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_METADATA;

	/* …but we delay fetching the icon content until after filtering, which
	 * we can do because it’s done via the GsIconDownloader rather than
	 * actually part of the refine job. */
	require_flags &= ~GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_CONTENT;

	if (merged_list == NULL ||
	    gs_app_list_length (merged_list) == 0 ||
	    require_flags == GS_PLUGIN_REFINE_REQUIRE_FLAGS_NONE) {
		g_debug ("No apps to refine");
		if (merged_list != NULL)
			filter_apps (self, plugin_loader, merged_list);
		finish_task (task, merged_list);
		return;
	}

	/* Refining takes long, so if possible only refine the apps which will
	 * be shown, in the order they would be shown in */
	if (refine_as_needed (self, merged_list)) {
		GsAppListSortFunc sort_func;
		gpointer sort_func_data = NULL;

		sort_func = gs_app_query_get_sort_func (self->query, &sort_func_data);
		if (self->presort_func != NULL)
			gs_app_list_sort (merged_list, self->presort_func, self->presort_func_data);
		else if (sort_func != NULL)
			gs_app_list_sort (merged_list, sort_func, sort_func_data);
		else
			gs_app_list_randomize (merged_list);

		self->batch_size = gs_app_query_get_max_results (self->query) * REFINE_BATCH_FACTOR;
	} else {
		self->batch_size = G_MAXUINT;
	}

	self->unrefined_list = g_steal_pointer (&merged_list);
	self->n_unrefined_done = 0;
	self->require_flags = require_flags;

	refine_next_batch (task);
}

static void refine_batch_cb (GObject      *source_object,
                             GAsyncResult *result,
                             gpointer      user_data);

static void
refine_next_batch (GTask *task)
{
	GsPluginJobListApps *self = g_task_get_source_object (task);
	GsPluginLoader *plugin_loader = g_task_get_task_data (task);
	GCancellable *cancellable = g_task_get_cancellable (task);
	guint n_unrefined = gs_app_list_length (self->unrefined_list);
	g_autoptr(GsAppList) batch = NULL;
	g_autoptr(GsPluginJob) refine_job = NULL;

	if (self->n_unrefined_done == 0 && self->batch_size >= n_unrefined) {
		batch = g_object_ref (self->unrefined_list);
		self->n_unrefined_done = n_unrefined;
	} else {
		GsApp *last = NULL;

		batch = gs_app_list_new ();
		for (guint i = 0; i < self->batch_size && self->n_unrefined_done < n_unrefined; i++) {
			last = gs_app_list_index (self->unrefined_list, self->n_unrefined_done++);
			gs_app_list_add (batch, last);
		}

		/* The apps the pre-sort function cannot tell apart from the
		 * last one may be sorted before it once refined, so refine
		 * them along with it. */
		while (self->presort_func != NULL && last != NULL &&
		       self->n_unrefined_done < n_unrefined &&
		       self->presort_func (last, gs_app_list_index (self->unrefined_list, self->n_unrefined_done),
					   self->presort_func_data) == 0) {
			gs_app_list_add (batch, gs_app_list_index (self->unrefined_list, self->n_unrefined_done++));
		}
	}

	refine_job = gs_plugin_job_refine_new (batch,
					       get_refine_flags (self) | GS_PLUGIN_REFINE_FLAGS_DISABLE_FILTERING |
					       (filters_valid_apps (self) ? GS_PLUGIN_REFINE_FLAGS_FILTERED : 0),
					       self->require_flags);
	/* the apps reach the store with the list's result, filtered */
	gs_plugin_job_set_store_posting (refine_job, GS_PLUGIN_JOB_STORE_POST_NOTHING);
	gs_plugin_loader_job_process_async (plugin_loader, refine_job,
					    cancellable,
					    refine_batch_cb,
					    g_object_ref (task));
}

static void
refine_batch_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginJobListApps *self = g_task_get_source_object (task);
	g_autoptr(GsPluginJobRefine) refine_job = NULL;
	g_autoptr(GsAppList) refined_list = NULL;
	GsAppList *batch;
	g_autoptr(GError) local_error = NULL;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, result, (GsPluginJob **) &refine_job, &local_error)) {
		gs_utils_error_convert_gio (&local_error);
		g_clear_object (&self->unrefined_list);
		g_clear_object (&self->refined_list);
		g_task_return_error (task, g_steal_pointer (&local_error));
		g_signal_emit_by_name (G_OBJECT (self), "completed");
		return;
	}

	/* only the new apps need filtering, and duplicates across batches
	 * removing */
	batch = gs_plugin_job_refine_get_result_list (refine_job);
	filter_apps (self, plugin_loader, batch);

	if (self->refined_list == NULL) {
		self->refined_list = g_object_ref (batch);
	} else {
		gs_app_list_add_list (self->refined_list, batch);
		filter_duplicates (self, self->refined_list);
	}

	/* refine until there are more apps than needed, so the results are
	 * only marked as truncated if more apps matched */
	if (self->query != NULL &&
	    gs_app_list_length (self->refined_list) <= gs_app_query_get_max_results (self->query) &&
	    self->n_unrefined_done < gs_app_list_length (self->unrefined_list)) {
		refine_next_batch (task);
		return;
	}

	g_debug ("refined %u of %u apps",
		 self->n_unrefined_done, gs_app_list_length (self->unrefined_list));

	refined_list = g_steal_pointer (&self->refined_list);

	/* callers show how many more apps matched from the peak size, which
	 * has to count the apps which were never refined */
	if (gs_app_list_get_size_peak (refined_list) < gs_app_list_length (self->unrefined_list))
		gs_app_list_set_size_peak (refined_list, gs_app_list_length (self->unrefined_list));

	g_clear_object (&self->unrefined_list);
	finish_task (task, refined_list);
}

static void
finish_task (GTask     *task,
             GsAppList *merged_list)
{
	GsPluginJobListApps *self = g_task_get_source_object (task);
	GsPluginLoader *plugin_loader = g_task_get_task_data (task);
	GsPluginRefineRequireFlags refine_require_flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_NONE;
	GsAppListSortFunc sort_func = NULL;
	gpointer sort_func_data = NULL;
	guint max_results = 0;
	gboolean interactive;
	g_autofree gchar *job_debug = NULL;

	/* Sort the results. The refine may have added useful metadata. */
	if (self->query != NULL)
		sort_func = gs_app_query_get_sort_func (self->query, &sort_func_data);

	if (sort_func != NULL) {
		gs_app_list_sort (merged_list, sort_func, sort_func_data);
	} else {
		g_debug ("no ->sort_func() set, using random!");
		gs_app_list_randomize (merged_list);
	}

	/* Truncate the results if needed. */
	if (self->query != NULL) {
		max_results = gs_app_query_get_max_results (self->query);
		refine_require_flags = gs_app_query_get_refine_require_flags (self->query);
	}

	interactive = (get_refine_flags (self) & GS_PLUGIN_REFINE_FLAGS_INTERACTIVE) != 0;

	if (max_results > 0 && gs_app_list_length (merged_list) > max_results) {
		g_debug ("truncating results from %u to %u",
			 gs_app_list_length (merged_list), max_results);
		gs_app_list_truncate (merged_list, max_results);
	}

	/* ensure icons only on the truncated list */
	if (refine_require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_CONTENT) {
		GsIconDownloader *icon_downloader = gs_plugin_loader_get_icon_downloader (plugin_loader);
		if (icon_downloader != NULL)
			gs_icon_downloader_queue_app_list (icon_downloader, merged_list, interactive);
	}

	/* show elapsed time */
	job_debug = gs_plugin_job_to_string (GS_PLUGIN_JOB (self));
	g_debug ("%s", job_debug);

	/* Check the intermediate working values are all cleared. */
	g_assert (self->merged_list == NULL);
	g_assert (self->saved_error == NULL);
	g_assert (self->n_pending_ops == 0);

	/* success */
	g_set_object (&self->result_list, merged_list);
	g_task_return_boolean (task, TRUE);
	g_signal_emit_by_name (G_OBJECT (self), "completed");

#ifdef HAVE_SYSPROF
	sysprof_collector_mark (self->begin_time_nsec,
				SYSPROF_CAPTURE_CURRENT_TIME - self->begin_time_nsec,
				"gnome-software",
				G_OBJECT_TYPE_NAME (self),
				NULL);
#endif
}

static gboolean
gs_plugin_job_list_apps_run_finish (GsPluginJob   *self,
                                    GAsyncResult  *result,
                                    GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_job_list_apps_class_init (GsPluginJobListAppsClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPluginJobClass *job_class = GS_PLUGIN_JOB_CLASS (klass);

	object_class->dispose = gs_plugin_job_list_apps_dispose;
	object_class->get_property = gs_plugin_job_list_apps_get_property;
	object_class->set_property = gs_plugin_job_list_apps_set_property;

	job_class->get_interactive = gs_plugin_job_list_apps_get_interactive;
	job_class->run_async = gs_plugin_job_list_apps_run_async;
	job_class->run_finish = gs_plugin_job_list_apps_run_finish;

	/**
	 * GsPluginJobListApps:query: (nullable)
	 *
	 * A #GsAppQuery defining the query parameters.
	 *
	 * If this is %NULL, all apps will be returned.
	 *
	 * Since: 43
	 */
	props[PROP_QUERY] =
		g_param_spec_object ("query", "Query",
				     "A #GsAppQuery defining the query parameters.",
				     GS_TYPE_APP_QUERY,
				     G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
				     G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsPluginJobListApps:flags:
	 *
	 * Flags to specify how the operation should run.
	 *
	 * Since: 43
	 */
	props[PROP_FLAGS] =
		g_param_spec_flags ("flags", "Flags",
				    "Flags to specify how the operation should run.",
				    GS_TYPE_PLUGIN_LIST_APPS_FLAGS,
				    GS_PLUGIN_LIST_APPS_FLAGS_NONE,
				    G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
				    G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (props), props);
}

static void
gs_plugin_job_list_apps_init (GsPluginJobListApps *self)
{
}

/**
 * gs_plugin_job_list_apps_new:
 * @query: (nullable) (transfer none): query to affect which apps to return
 * @flags: flags affecting how the operation runs
 *
 * Create a new #GsPluginJobListApps for listing apps according to the given
 * @query.
 *
 * Returns: (transfer full): a new #GsPluginJobListApps
 * Since: 43
 */
GsPluginJob *
gs_plugin_job_list_apps_new (GsAppQuery            *query,
                             GsPluginListAppsFlags  flags)
{
	g_return_val_if_fail (query == NULL || GS_IS_APP_QUERY (query), NULL);

	return g_object_new (GS_TYPE_PLUGIN_JOB_LIST_APPS,
			     "query", query,
			     "flags", flags,
			     NULL);
}

/**
 * gs_plugin_job_list_apps_set_presort_func:
 * @self: a #GsPluginJobListApps
 * @presort_func: (nullable) (scope forever): function to sort the apps before
 *   they are refined, or %NULL to use the sort function of the query
 * @user_data: data to pass to @presort_func
 *
 * Set a function to sort the apps with before they are refined, when only
 * the apps needed are refined with %GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED.
 *
 * This lets a query use a sort function which needs refined data, such as
 * the rating. @presort_func must only compare data which is known before
 * refining, and sort the apps in the same order as the sort function of the
 * query where it does not return 0. All the apps which compare equal to the
 * last app needed are refined, so the results are the same as when refining
 * all apps.
 *
 * This must be called before the job is run.
 *
 * Since: 51
 */
void
gs_plugin_job_list_apps_set_presort_func (GsPluginJobListApps *self,
                                          GsAppListSortFunc    presort_func,
                                          gpointer             user_data)
{
	g_return_if_fail (GS_IS_PLUGIN_JOB_LIST_APPS (self));

	self->presort_func = presort_func;
	self->presort_func_data = user_data;
}

/**
 * gs_plugin_job_list_apps_get_result_list:
 * @self: a #GsPluginJobListApps
 *
 * Get the full list of apps matching the query.
 *
 * If this is called before the job is complete, %NULL will be returned.
 *
 * Returns: (transfer none) (nullable): the job results, or %NULL on error
 *   or if called before the job has completed
 * Since: 43
 */
GsAppList *
gs_plugin_job_list_apps_get_result_list (GsPluginJobListApps *self)
{
	g_return_val_if_fail (GS_IS_PLUGIN_JOB_LIST_APPS (self), NULL);

	return self->result_list;
}

/**
 * gs_plugin_job_list_apps_get_dedupe_groups:
 * @self: a #GsPluginJobListApps
 *
 * Gets the duplicates the job removed in favour of each app it kept, for
 * a query whose #GsAppQuery:dedupe-flags prefer installed apps: which of
 * them is kept depends on the install state then. The job must have
 * finished.
 *
 * Returns: (transfer none) (nullable) (element-type GsApp GPtrArray): an
 *   app kept → every app it was kept over and itself, or %NULL if the
 *   query does not prefer installed apps
 */
GHashTable *
gs_plugin_job_list_apps_get_dedupe_groups (GsPluginJobListApps *self)
{
	g_return_val_if_fail (GS_IS_PLUGIN_JOB_LIST_APPS (self), NULL);

	return self->dedupe_groups;
}
