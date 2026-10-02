/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2023 Endless OS Foundation LLC
 *
 * Authors:
 *  - Georges Basile Stavracas Neto <georges@endlessos.org>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-icon-downloader
 * @title: Icon downloader
 * @include: gnome-software.h
 * @stability: Unstable
 * @short_description: Utility object to download remote icons
 *
 * #GsIconDownloader is a helper object that is responsible for downloading
 * remote icons of #GsApp instances. Plugins can put apps in the queue to
 * download using gs_icon_downloader_queue_app(). The actual download may
 * happen at any arbitrary time in the future.
 *
 * Since: 44
 */

#include "gs-icon-downloader.h"

#include "gs-app-key.h"
#include "gs-app-private.h"
#include "gs-remote-icon.h"
#include "gs-store.h"
#include "gs-worker-thread.h"

struct _GsIconDownloader
{
	GObject 	 parent_instance;

	guint		 scale;
	guint		 maximum_size_px;
	SoupSession	*soup_session; /* (owned) */
	GsStore		*store; /* (owned) (nullable), set before the first download */

	GsWorkerThread	*worker; /* (owned) */
	GCancellable	*cancellable; /* (owned) */
	guint		 n_active;  /* only accessed in @worker */

	/* Apps which are queued or being downloaded, see QueuedFlags */
	GMutex		 queued_mutex;
	GHashTable	*queued;  /* (owned) (mutex queued_mutex) (element-type GsApp QueuedFlags) */
};

typedef enum {
	QUEUED_FLAGS_NONE = 0,
	QUEUED_FLAGS_INTERACTIVE = 1 << 0,
	QUEUED_FLAGS_ACTIVE = 1 << 1,
} QueuedFlags;

/* Apps whose icons are downloaded at the same time. The others wait in the
 * queue of the worker thread, where interactive requests come first. */
#define MAX_ACTIVE_APPS 8

G_DEFINE_FINAL_TYPE (GsIconDownloader, gs_icon_downloader, G_TYPE_OBJECT)

typedef enum {
	PROP_MAXIMUM_SIZE = 1,
	PROP_SCALE,
	PROP_SOUP_SESSION,
} GsIconDownloaderProperty;

static GParamSpec *properties [PROP_SOUP_SESSION + 1] = { NULL, };

static void
gs_icon_downloader_finalize (GObject *object)
{
	GsIconDownloader *self = (GsIconDownloader *)object;

	g_cancellable_cancel (self->cancellable);
	g_clear_object (&self->cancellable);
	g_clear_object (&self->worker);
	g_clear_pointer (&self->queued, g_hash_table_unref);
	g_mutex_clear (&self->queued_mutex);
	g_clear_object (&self->soup_session);
	g_clear_object (&self->store);

	G_OBJECT_CLASS (gs_icon_downloader_parent_class)->finalize (object);
}

static void
gs_icon_downloader_get_property (GObject    *object,
                                 guint       prop_id,
                                 GValue     *value,
                                 GParamSpec *pspec)
{
	GsIconDownloader *self = GS_ICON_DOWNLOADER (object);

	switch ((GsIconDownloaderProperty) prop_id) {
	case PROP_MAXIMUM_SIZE:
		g_value_set_uint (value, self->maximum_size_px);
		break;
	case PROP_SCALE:
		g_value_set_uint (value, self->scale);
		break;
	case PROP_SOUP_SESSION:
		g_value_set_object (value, self->soup_session);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
	}
}

static void
gs_icon_downloader_set_property (GObject      *object,
                                 guint         prop_id,
                                 const GValue *value,
                                 GParamSpec   *pspec)
{
	GsIconDownloader *self = GS_ICON_DOWNLOADER (object);

	switch ((GsIconDownloaderProperty) prop_id) {
	case PROP_MAXIMUM_SIZE:
		g_assert (self->maximum_size_px == 0);
		self->maximum_size_px = g_value_get_uint (value);
		g_assert (self->maximum_size_px != 0);
		break;
	case PROP_SCALE:
		self->scale = g_value_get_uint (value);
		break;
	case PROP_SOUP_SESSION:
		g_assert (self->soup_session == NULL);
		self->soup_session = g_value_dup_object (value);
		g_assert (self->soup_session != NULL);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
	  }
}

static void
gs_icon_downloader_class_init (GsIconDownloaderClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->finalize = gs_icon_downloader_finalize;
	object_class->get_property = gs_icon_downloader_get_property;
	object_class->set_property = gs_icon_downloader_set_property;

	/**
	 * GsIconDownloader:maximum-size:
	 *
	 * The maximum size of the icon, in pixels.
	 *
	 * Since: 44
	 */
	properties[PROP_MAXIMUM_SIZE] =
		g_param_spec_uint ("maximum-size", NULL, NULL,
				   0, G_MAXUINT, 0,
				   G_PARAM_WRITABLE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsIconDownloader:soup-session:
	 *
	 * The #SoupSession to use to download remote icons.
	 *
	 * Since: 44
	 */
	properties[PROP_SOUP_SESSION] =
		g_param_spec_object ("soup-session", NULL, NULL,
				     SOUP_TYPE_SESSION,
				     G_PARAM_WRITABLE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsIconDownloader:scale:
	 *
	 * The window scale factor. It will be applied on the maximum-size.
	 *
	 * Since: 48
	 */
	properties[PROP_SCALE] =
		g_param_spec_uint ("scale", NULL, NULL,
				   1, G_MAXUINT, 1,
				   G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (properties), properties);
}

static void
gs_icon_downloader_init (GsIconDownloader *self)
{
	self->scale = 1;
	self->worker = gs_worker_thread_new ("gs-icon-downloader");
	self->cancellable = g_cancellable_new ();
	self->queued = g_hash_table_new_full (g_direct_hash, g_direct_equal, g_object_unref, NULL);
	g_mutex_init (&self->queued_mutex);
}

/**
 * gs_icon_downloader_new:
 * @soup_session: a #SoupSession
 * @maximum_size_px: the maximum size of the icons, in pixels
 *
 * Creates a new #GsIconDownloader.
 *
 * Since: 44
 */
GsIconDownloader *
gs_icon_downloader_new (SoupSession *soup_session,
                        guint        maximum_size_px)
{
	return g_object_new (GS_TYPE_ICON_DOWNLOADER,
			     "soup-session", soup_session,
			     "maximum-size", maximum_size_px,
			     NULL);
}

/**
 * gs_icon_downloader_set_store:
 * @self: an icon downloader
 * @store: the store to tell when the icons of an app can be drawn
 *
 * Call before the first download: each app whose icons become available
 * posts %GS_MSG_ICON_READY to @store, whose handle of the app notifies its
 * icons (ARCHITECTURE.md, 9.4), so no widget listens to the #GsApp.
 */
void
gs_icon_downloader_set_store (GsIconDownloader *self,
			      GsStore          *store)
{
	g_return_if_fail (GS_IS_ICON_DOWNLOADER (self));
	g_return_if_fail (GS_IS_STORE (store));

	g_set_object (&self->store, store);
}

/* The icons of @app are available: tells the store; any thread */
static void
post_icon_ready (GsIconDownloader *self,
		 GsApp            *app)
{
	g_autoptr(GRefString) key = NULL;

	if (self->store == NULL)
		return;
	key = gs_app_key_for_app (app);
	if (key != NULL)
		gs_store_post (self->store, gs_msg_new_icon_ready (key));
}

/**
 * gs_icon_downloader_update_priority:
 * @self: an icon downloader
 * @system_bus_connection: a connection to the D-Bus system bus
 * @priority: new priority for the icon downloader’s worker thread to use,
 *   using the `G_PRIORITY_*` constants; default to `G_PRIORITY_DEFAULT`
 *
 * Sets the priority of the icon downloader’s worker thread.
 *
 * This is intended to be used for long-term priority changes (for example, if
 * the main gnome-software window is closed or opened) rather than changing the
 * priority of individual icon downloads.
 *
 * Since: 50
 */
void
gs_icon_downloader_update_priority (GsIconDownloader *self,
                                    GDBusConnection  *system_bus_connection,
                                    int               priority)
{
	g_return_if_fail (GS_IS_ICON_DOWNLOADER (self));
	g_return_if_fail (G_IS_DBUS_CONNECTION (system_bus_connection));

	gs_worker_thread_update_cpu_priority (self->worker, system_bus_connection, priority);
}

typedef struct {
	GsApp *app;  /* (owned) */
	guint n_pending;
} DownloadData;

static void
download_data_free (DownloadData *data)
{
	g_clear_object (&data->app);
	g_free (data);
}

static void download_remote_icons_of_the_app_cb (GTask        *task,
                                                 gpointer      source_object,
                                                 gpointer      task_data,
                                                 GCancellable *cancellable);

static void app_remote_icons_download_finished (GObject      *source_object,
                                                GAsyncResult *result,
                                                gpointer      user_data);

/**
 * gs_icon_downloader_queue_app:
 * @self: a #GsIconDownloader
 * @app: (transfer none): a #GsApp
 * @interactive: whether this icon download was triggered by user action
 *
 * Puts @app in the queue to download icons.
 *
 * Since: 44
 */
void
gs_icon_downloader_queue_app (GsIconDownloader *self,
			      GsApp            *app,
			      gboolean          interactive)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GPtrArray) icons = NULL;
	g_autoptr(GMutexLocker) locker = NULL;
	DownloadData *data;
	gpointer value;
	gboolean has_remote_icon = FALSE;

	g_return_if_fail (GS_IS_ICON_DOWNLOADER (self));
	g_return_if_fail (GS_IS_APP (app));

	icons = gs_app_dup_icons (app);

	for (guint j = 0; icons && j < icons->len; j++) {
		has_remote_icon |= GS_IS_REMOTE_ICON (g_ptr_array_index (icons, j));
		if (has_remote_icon)
			break;
	}

	/* Nothing to download; most apps are already available, and say
	 * nothing new */
	if (!has_remote_icon) {
		if (gs_app_get_icons_state (app) == GS_APP_ICONS_STATE_AVAILABLE)
			return;
		gs_app_set_icons_state (app, GS_APP_ICONS_STATE_AVAILABLE);
		post_icon_ready (self, app);
		return;
	}

	/* Queue each app only once, unless it is now needed interactively */
	locker = g_mutex_locker_new (&self->queued_mutex);
	if (g_hash_table_lookup_extended (self->queued, app, NULL, &value)) {
		QueuedFlags flags = GPOINTER_TO_UINT (value);

		if ((flags & QUEUED_FLAGS_ACTIVE) || (flags & QUEUED_FLAGS_INTERACTIVE) || !interactive)
			return;
	}
	g_hash_table_replace (self->queued, g_object_ref (app),
			      GUINT_TO_POINTER (interactive ? QUEUED_FLAGS_INTERACTIVE : QUEUED_FLAGS_NONE));
	g_clear_pointer (&locker, g_mutex_locker_free);

	/* Keep showing icons which are already available while the cache is
	 * checked again, which is quick unless something has to be downloaded. */
	if (gs_app_get_icons_state (app) != GS_APP_ICONS_STATE_AVAILABLE)
		gs_app_set_icons_state (app, GS_APP_ICONS_STATE_PENDING_DOWNLOAD);

	task = g_task_new (self, self->cancellable, app_remote_icons_download_finished, NULL);
	data = g_new0 (DownloadData, 1);
	data->app = g_object_ref (app);
	g_task_set_task_data (task, data, (GDestroyNotify) download_data_free);
	g_task_set_source_tag (task, gs_icon_downloader_queue_app);

	gs_worker_thread_queue (self->worker, interactive ? G_PRIORITY_DEFAULT : G_PRIORITY_LOW,
				download_remote_icons_of_the_app_cb, g_steal_pointer (&task));
}

/**
 * gs_icon_downloader_queue_app_list:
 * @self: a #GsIconDownloader
 * @list: (transfer none): a #GsAppList
 * @interactive: whether this icon download was triggered by user action
 *
 * Puts each app in the @list in the queue to download icons.
 *
 * Since: 51
 **/
void
gs_icon_downloader_queue_app_list (GsIconDownloader *self,
				   GsAppList *list,
				   gboolean interactive)
{
	g_return_if_fail (GS_IS_ICON_DOWNLOADER (self));
	g_return_if_fail (GS_IS_APP_LIST (list));

	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);
		gs_icon_downloader_queue_app (self, app, interactive);
	}
}

static void icon_cached_cb (GObject      *source_object,
                            GAsyncResult *result,
                            gpointer      user_data);

/* Run in @worker. The icons are downloaded asynchronously, so the next app is
 * started while they download, and apps with cached icons do not wait for the
 * downloads of other apps. */
static void
download_remote_icons_of_the_app_cb (GTask        *task,
                                     gpointer      source_object,
                                     gpointer      task_data,
                                     GCancellable *cancellable)
{
	GsIconDownloader *self = GS_ICON_DOWNLOADER (source_object);
	DownloadData *data = task_data;
	g_autoptr(GPtrArray) icons = NULL;
	gpointer value;
	gboolean handled;

	g_assert (gs_worker_thread_is_in_worker_context (self->worker));

	/* The app may have been queued again with a higher priority, and is
	 * then already being handled, or was handled already */
	g_mutex_lock (&self->queued_mutex);
	handled = !g_hash_table_lookup_extended (self->queued, data->app, NULL, &value) ||
		  (GPOINTER_TO_UINT (value) & QUEUED_FLAGS_ACTIVE);
	if (!handled)
		g_hash_table_replace (self->queued, g_object_ref (data->app), GUINT_TO_POINTER (QUEUED_FLAGS_ACTIVE));
	g_mutex_unlock (&self->queued_mutex);
	if (handled) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	/* limit the downloads in progress, this will start the next app once
	 * the downloads of another one are done */
	while (self->n_active >= MAX_ACTIVE_APPS)
		g_main_context_iteration (g_main_context_get_thread_default (), TRUE);

	icons = gs_app_dup_icons (data->app);

	g_debug ("Checking remote icons for app %s", gs_app_get_id (data->app));

	/* Hold one reference so the task cannot complete before all
	 * downloads have been started. */
	data->n_pending = 1;
	self->n_active++;

	for (guint j = 0; icons && j < icons->len; j++) {
		GObject *icon = g_ptr_array_index (icons, j);

		if (!GS_IS_REMOTE_ICON (icon))
			continue;

		data->n_pending++;
		gs_remote_icon_ensure_cached_async (GS_REMOTE_ICON (icon),
						    self->soup_session,
						    self->maximum_size_px,
						    self->scale,
						    cancellable,
						    icon_cached_cb,
						    g_object_ref (task));
	}

	icon_cached_cb (NULL, NULL, g_object_ref (task));
}

static void
icon_cached_cb (GObject      *source_object,
                GAsyncResult *result,
                gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsIconDownloader *self = g_task_get_source_object (task);
	DownloadData *data = g_task_get_task_data (task);

	if (result != NULL) {
		g_autoptr(GError) local_error = NULL;

		if (!gs_remote_icon_ensure_cached_finish (GS_REMOTE_ICON (source_object), result, &local_error) &&
		    !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_debug ("Error downloading remote icon: %s", local_error->message);
	}

	if (--data->n_pending > 0)
		return;

	self->n_active--;

	g_mutex_lock (&self->queued_mutex);
	g_hash_table_remove (self->queued, data->app);
	g_mutex_unlock (&self->queued_mutex);

	gs_app_set_icons_state (data->app, GS_APP_ICONS_STATE_AVAILABLE);
	post_icon_ready (self, data->app);

	if (!g_task_return_error_if_cancelled (task))
		g_task_return_boolean (task, TRUE);
}

static void
app_remote_icons_download_finished (GObject      *source_object,
                                    GAsyncResult *result,
                                    gpointer      user_data)
{
	g_autoptr(GError) error = NULL;

	g_assert (g_task_is_valid (result, source_object));

	if (!g_task_propagate_boolean (G_TASK (result), &error) &&
	    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_warning ("Failed to download icons of one app: %s", error->message);
}

static void drain_thread_cb (GTask        *task,
                             gpointer      source_object,
                             gpointer      task_data,
                             GCancellable *cancellable);
static void drained_cb (GObject      *source_object,
                        GAsyncResult *result,
                        gpointer      user_data);
static void shutdown_cb (GObject      *source_object,
                         GAsyncResult *result,
                         gpointer      user_data);

/**
 * gs_icon_downloader_shutdown_async:
 * @self: a #GsIconDownloader
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: callback for once the asynchronous operation is complete
 * @user_data: data to pass to @callback
 *
 * Shut down the icon downloader.
 *
 * This will shut down the internal worker thread that @self uses to
 * queue app downloads.
 *
 * This is a no-op if called subsequently.
 *
 * Since: 44
 */
void
gs_icon_downloader_shutdown_async (GsIconDownloader    *self,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) drain_task = NULL;

	g_return_if_fail (GS_IS_ICON_DOWNLOADER (self));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_icon_downloader_shutdown_async);

	/* Already called? */
	if (g_cancellable_is_cancelled (self->cancellable)) {
		gs_worker_thread_shutdown_async (self->worker, cancellable, shutdown_cb,
						 g_steal_pointer (&task));
		return;
	}

	/* The worker thread stops iterating its main context when it is shut
	 * down, so stop the downloads in progress and wait for them first. */
	g_cancellable_cancel (self->cancellable);

	drain_task = g_task_new (self, NULL, drained_cb, g_steal_pointer (&task));
	g_task_set_source_tag (drain_task, drain_thread_cb);
	gs_worker_thread_queue (self->worker, G_MAXINT  /* after all queued apps */,
				drain_thread_cb, g_steal_pointer (&drain_task));
}

/* Run in @worker. */
static void
drain_thread_cb (GTask        *task,
                 gpointer      source_object,
                 gpointer      task_data,
                 GCancellable *cancellable)
{
	GsIconDownloader *self = GS_ICON_DOWNLOADER (source_object);

	while (self->n_active > 0)
		g_main_context_iteration (g_main_context_get_thread_default (), TRUE);

	g_task_return_boolean (task, TRUE);
}

static void
drained_cb (GObject      *source_object,
            GAsyncResult *result,
            gpointer      user_data)
{
	GsIconDownloader *self = GS_ICON_DOWNLOADER (source_object);
	GTask *task = G_TASK (user_data);

	gs_worker_thread_shutdown_async (self->worker, g_task_get_cancellable (task), shutdown_cb, task);
}

static void
shutdown_cb (GObject      *source_object,
             GAsyncResult *result,
             gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsIconDownloader *self = g_task_get_source_object (user_data);
	g_autoptr(GError) local_error = NULL;
	gboolean success;

	success = gs_worker_thread_shutdown_finish (self->worker, result, &local_error);

	if (local_error)
		g_task_return_error (task, g_steal_pointer (&local_error));
	else
		g_task_return_boolean (task, success);
}

/**
 * gs_icon_downloader_shutdown_finish:
 * @self: a #GsIconDownloader
 * @result: a #GAsyncResult
 * @error: return location for a #GError, or %NULL
 *
 * Finish an asynchronous shutdown operation started with
 * gs_icon_downloader_shutdown_async();
 *
 * Returns: %TRUE on success, %FALSE otherwise
 * Since: 44
 */
gboolean
gs_icon_downloader_shutdown_finish (GsIconDownloader  *self,
                                    GAsyncResult      *result,
                                    GError           **error)
{
	g_return_val_if_fail (GS_IS_ICON_DOWNLOADER (self), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (result, gs_icon_downloader_shutdown_async), FALSE);
	g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return g_task_propagate_boolean (G_TASK (result), error);
}
