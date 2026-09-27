/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Red Hat <www.redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-silo-wrapper
 * @title: GsSiloWrapper
 * @include: gnome-software.h
 * @stability: Unstable
 * @short_description: A thread-safe XbSilo wrapper
 *
 * The XbSilo contains valid data only until the underlying file (which
 * is mmap-ed into the memory) does not change. Adding a reference
 * on the XbSilo instance is not enough to make it work properly.
 *
 * The GsSiloWrapper object wraps the XbSilo in a thread-safe way, thus
 * when there's a need to rebuild the XbSilo, them a calling thread waits
 * for all the readers to release the wrapper object to regenerate it.
 * There can be more users of the wrapper at the same time.
 *
 * The way of work with the wrapper is to create one at the start, with
 * provided GsSiloWrapperBuildFunc rebuild function. Then call gs_silo_wrapper_acquire()
 * to refresh the silo if needed and to obtain a read access to the wrapper's
 * members. Once finished with the silo call gs_silo_wrapper_release(), which
 * can signal any pending threads that the readers of it are finished
 * and the content can be rebuilt, if needed. When the acquire is called
 * on a valid silo wrapper, it grants the read access to the wrapper
 * members and returns immediately.
 *
 * A silo which is only out of date, but still valid to read, is marked
 * with gs_silo_wrapper_mark_stale() instead of gs_silo_wrapper_invalidate():
 * the readers go on reading it while gs_silo_wrapper_rebuild() builds the
 * new one, which replaces it once no reader holds the wrapper. The build
 * writes a new file in place of the old one, which a silo still in use
 * keeps mapped.
 *
 * Since: 50
 **/
#include "config.h"

#include <glib-object.h>
#include <xmlb.h>

#include "gs-silo-wrapper.h"

/* What one build made; the wrapper's members are those of the one in use */
typedef struct {
	XbSilo *silo;  /* (owned) (nullable) */
	gchar *filename;  /* (owned) (nullable) */
	GHashTable *installed_by_desktopid; /* (element-type utf8 GPtrArray (element-type XbNode)) (owned) (nullable) */
	AsComponentScope scope;
	GPtrArray *file_monitors; /* (owned) (element-type GFileMonitor) */
} GsSiloData;

static void
gs_silo_data_free (GsSiloData *data)
{
	if (data == NULL)
		return;
	g_clear_pointer (&data->file_monitors, g_ptr_array_unref);
	g_clear_pointer (&data->filename, g_free);
	g_clear_pointer (&data->installed_by_desktopid, g_hash_table_unref);
	g_clear_object (&data->silo);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsSiloData, gs_silo_data_free)

struct _GsSiloWrapper
{
	GObject parent_instance;

	GMutex mutex;
	GCond cond;  /* broadcast when a reader released, a build ended or the silo was replaced */

	GsSiloWrapperBuildFunc build_func;  /* (not nullable) */
	gpointer user_data;
	GDestroyNotify free_user_data;  /* (nullable) */

	guint n_acquired; /* current active users, those whom acquired and did not release yet */
	gboolean building; /* a build runs: in gs_silo_wrapper_acquire() with the mutex held, or in gs_silo_wrapper_rebuild() without */
	GsSiloData *build_data; /* (unowned) (nullable); what the running build makes, only for its thread */

	GsSiloData *data; /* (owned) (nullable); the silo in use */
	GsSiloData *pending; /* (owned) (nullable); built by gs_silo_wrapper_rebuild(), to replace @data once no reader holds it */
	gint pending_change_stamp;
	gint pending_stale_stamp;

	/* The stamps help to avoid locking the silo lock in the main thread
	   and also to detect changes while loading other appstream data. */
	gint change_stamp; /* the silo change stamp, increased on every silo change */
	gint change_stamp_current; /* the currently known silo change stamp, checked for changes */
	gint stale_stamp; /* (atomic) increased when the silo is out of date but can still be read */
	gint stale_stamp_current; /* the stale stamp the silo in use was built at */
};

G_DEFINE_TYPE (GsSiloWrapper, gs_silo_wrapper, G_TYPE_OBJECT)

/* Calls the build function; with or without the mutex held, as only one
 * build runs at a time */
static GsSiloData *
gs_silo_wrapper_build_data (GsSiloWrapper *self,
			    gboolean interactive,
			    GCancellable *cancellable,
			    GError **error)
{
	g_autoptr(GMainContext) old_thread_default = NULL;
	g_autoptr(GsSiloData) data = g_new0 (GsSiloData, 1);
	g_autoptr(GPtrArray) installed = NULL;
	g_autoptr(XbNode) node = NULL;

	data->file_monitors = g_ptr_array_new_with_free_func (g_object_unref);
	data->scope = AS_COMPONENT_SCOPE_UNKNOWN;

	/* FIXME: https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1422 */
	old_thread_default = g_main_context_ref_thread_default ();
	if (old_thread_default == g_main_context_default ())
		g_clear_pointer (&old_thread_default, g_main_context_unref);
	if (old_thread_default != NULL)
		g_main_context_pop_thread_default (old_thread_default);

	self->build_data = data;
	data->silo = self->build_func (self, interactive, self->user_data, cancellable, error);
	self->build_data = NULL;

	/* FIXME: https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1422 */
	if (old_thread_default != NULL)
		g_main_context_push_thread_default (old_thread_default);

	if (data->silo == NULL)
		return NULL;

	/* libxmlb keeps every node it ever returned for the life of the
	 * silo unless told not to; nothing here needs a node to stay the
	 * same object, and a category prefetch or a search would
	 * otherwise hold most of the silo's nodes */
	xb_silo_set_enable_node_cache (data->silo, FALSE);

	data->installed_by_desktopid = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_ptr_array_unref);

	installed = xb_silo_query (data->silo, "/component[@type='desktop-application']/launchable[@type='desktop-id']", 0, NULL);
	for (guint i = 0; installed != NULL && i < installed->len; i++) {
		XbNode *launchable = g_ptr_array_index (installed, i);
		const gchar *id = xb_node_get_text (launchable);
		GPtrArray *nodes;

		if (id == NULL || *id == '\0')
			continue;
		nodes = g_hash_table_lookup (data->installed_by_desktopid, id);
		if (nodes == NULL) {
			nodes = g_ptr_array_new_with_free_func (g_object_unref);
			g_hash_table_insert (data->installed_by_desktopid, g_strdup (id), nodes);
		}
		g_ptr_array_add (nodes, xb_node_get_parent (launchable));
	}

	/* the 'info' node is added by the plugins (appstream, flatpak, ...) */
	node = xb_silo_query_first (data->silo, "/components/info", NULL);
	if (node != NULL) {
		g_autoptr(XbNode) child = NULL;
		g_autoptr(XbNode) next = NULL;
		for (child = xb_node_get_child (node);
		     child != NULL && (data->filename == NULL || data->scope == AS_COMPONENT_SCOPE_UNKNOWN);
		     g_object_unref (child), child = g_steal_pointer (&next)) {
			const gchar *elem = xb_node_get_element (child);
			next = xb_node_get_next (child);
			if (data->filename == NULL && g_strcmp0 (elem, "filename") == 0) {
				data->filename = g_strdup (xb_node_get_text (child));
			} else if (data->scope == AS_COMPONENT_SCOPE_UNKNOWN && g_strcmp0 (elem, "scope") == 0) {
				const gchar *tmp = xb_node_get_text (child);
				if (tmp != NULL)
					data->scope = as_component_scope_from_string (tmp);
			}
		}
	}

	return g_steal_pointer (&data);
}

/* Builds the silo while the caller waits, with the mutex held and no
 * reader: the silo in use is dropped first */
static gboolean
gs_silo_wrapper_build (GsSiloWrapper *self,
		       gboolean interactive,
		       GCancellable *cancellable,
		       GError **error)
{
	g_assert (!self->building);

	self->building = TRUE;

	do {
		gint stale_stamp = g_atomic_int_get (&self->stale_stamp);

		g_clear_pointer (&self->data, gs_silo_data_free);
		g_clear_pointer (&self->pending, gs_silo_data_free);
		g_atomic_int_set (&self->change_stamp_current, g_atomic_int_get (&self->change_stamp));

		self->data = gs_silo_wrapper_build_data (self, interactive, cancellable, error);
		self->stale_stamp_current = stale_stamp;
	} while (self->data != NULL && g_atomic_int_get (&self->change_stamp_current) != g_atomic_int_get (&self->change_stamp));

	self->building = FALSE;

	return self->data != NULL;
}

/* Puts the silo gs_silo_wrapper_rebuild() built in use, once no reader
 * holds the one in use. Called with the mutex held. */
static void
gs_silo_wrapper_swap_pending_locked (GsSiloWrapper *self)
{
	if (self->pending == NULL || self->n_acquired > 0)
		return;

	/* invalidated since it was built: the next acquire builds anew */
	if (self->pending_change_stamp != g_atomic_int_get (&self->change_stamp)) {
		g_clear_pointer (&self->pending, gs_silo_data_free);
		return;
	}

	gs_silo_data_free (self->data);
	self->data = g_steal_pointer (&self->pending);
	g_atomic_int_set (&self->change_stamp_current, self->pending_change_stamp);
	self->stale_stamp_current = self->pending_stale_stamp;
	g_cond_broadcast (&self->cond);
}

static void
gs_silo_wrapper_finalize (GObject *object)
{
	GsSiloWrapper *self = GS_SILO_WRAPPER (object);

	if (self->free_user_data != NULL)
		self->free_user_data (self->user_data);

	g_mutex_clear (&self->mutex);
	g_cond_clear (&self->cond);
	g_clear_pointer (&self->pending, gs_silo_data_free);
	g_clear_pointer (&self->data, gs_silo_data_free);

	G_OBJECT_CLASS (gs_silo_wrapper_parent_class)->finalize (object);
}

static void
gs_silo_wrapper_class_init (GsSiloWrapperClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = gs_silo_wrapper_finalize;
}

static void
gs_silo_wrapper_init (GsSiloWrapper *self)
{
	g_mutex_init (&self->mutex);
	g_cond_init (&self->cond);

	/* it needs rebuild at the start */
	self->change_stamp = 0;
	self->change_stamp_current = 1;
}

/**
 * gs_silo_wrapper_new:
 * @build_func: (scope notified) (closure user_data): a #GsSiloWrapperBuildFunc callback
 * @user_data: (destroy free_user_data): user data passed to @build_func
 * @free_user_data: (nullable): a function to free @user_data, or %NULL
 *
 * Creates a new #GsSiloWrapper. The @build_func is called every time the silo
 * needs to be rebuilt.
 *
 * Returns: (transfer full): a new #GsSiloWrapper
 *
 * Since: 50
 **/
GsSiloWrapper *
gs_silo_wrapper_new (GsSiloWrapperBuildFunc build_func,
		     gpointer user_data,
		     GDestroyNotify free_user_data)
{
	GsSiloWrapper *self;

	g_assert (build_func != NULL);

	self = g_object_new (GS_TYPE_SILO_WRAPPER, NULL);

	self->build_func = build_func;
	self->user_data = user_data;
	self->free_user_data = free_user_data;

	return self;
}

static void
gs_silo_wrapper_file_monitor_changed_cb (GFileMonitor *monitor,
					 GFile *file,
					 GFile *other_file,
					 GFileMonitorEvent event_type,
					 gpointer user_data)
{
	GsSiloWrapper *self = user_data;

	gs_silo_wrapper_invalidate (self);
}

/**
 * gs_silo_wrapper_add_file_monitor:
 * @self: a #GsSiloWrapper
 * @file_monitor: (transfer none): a #GFileMonitor
 *
 * Adds the @file_monitor as a file monitor, which
 * on change invalidates the @self. The @file_monitor
 * can be %NULL, then the function does nothing and returns.
 *
 * This function can be called only from within the build_func
 * passed to the gs_silo_wrapper_new().
 *
 * Since: 50
 **/
void
gs_silo_wrapper_add_file_monitor (GsSiloWrapper *self,
				  GFileMonitor *file_monitor)
{
	g_return_if_fail (GS_IS_SILO_WRAPPER (self));
	g_return_if_fail (self->build_data != NULL);
	g_return_if_fail (G_IS_FILE_MONITOR (file_monitor));

	g_signal_connect_object (file_monitor, "changed",
		G_CALLBACK (gs_silo_wrapper_file_monitor_changed_cb), self, 0);

	g_ptr_array_add (self->build_data->file_monitors, g_object_ref (file_monitor));
}

/**
 * gs_silo_wrapper_acquire:
 * @self: a #GsSiloWrapper
 * @interactive: whether the call is part of an interactive job
 * @cancellable: a #GCancellable, or %NULL
 * @error: return locationfor a #GError, or %NULL
 *
 * Acquires read access on the @self members. If needed, refreshes
 * the underlying silo and all the members before returning, waiting
 * for already acquired users to finish first.
 *
 * A silo which is only stale (gs_silo_wrapper_mark_stale()) is read as it
 * is, without waiting for gs_silo_wrapper_rebuild().
 *
 * Call gs_silo_wrapper_release() when the silo or other members
 * are not needed anymore.
 *
 * Returns: whether succeeded, which means whether was able to acquire
 *    the @self
 *
 * Since: 50
 **/
gboolean
gs_silo_wrapper_acquire (GsSiloWrapper *self,
			 gboolean interactive,
			 GCancellable *cancellable,
			 GError **error)
{
	gboolean success = FALSE;

	g_return_val_if_fail (GS_IS_SILO_WRAPPER (self), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	g_mutex_lock (&self->mutex);

	do {
		gs_silo_wrapper_swap_pending_locked (self);

		if (self->data != NULL && g_atomic_int_get (&self->change_stamp_current) == g_atomic_int_get (&self->change_stamp)) {
			success = TRUE;
		} else if (self->n_acquired == 0 && !self->building) {
			success = gs_silo_wrapper_build (self, interactive, cancellable, error);
			break;
		} else if (g_cancellable_set_error_if_cancelled (cancellable, error)) {
			break;
		} else {
			g_cond_wait (&self->cond, &self->mutex);
		}
	} while (!success);

	if (success)
		self->n_acquired++;

	/* in case more threads had been waiting for a rebuild,
	   to not have starved the other threads */
	g_cond_broadcast (&self->cond);

	g_mutex_unlock (&self->mutex);

	return success;
}

/**
 * gs_silo_wrapper_release:
 * @self: a #GsSiloWrapper
 *
 * A part call to gs_silo_wrapper_acquire(), to release
 * successully acquired @self.
 *
 * Since: 50
 **/
void
gs_silo_wrapper_release (GsSiloWrapper *self)
{
	g_return_if_fail (GS_IS_SILO_WRAPPER (self));

	g_mutex_lock (&self->mutex);

	if (!self->n_acquired) {
		g_assert_not_reached ();
		g_mutex_unlock (&self->mutex);

		return;
	}

	self->n_acquired--;
	gs_silo_wrapper_swap_pending_locked (self);
	g_cond_broadcast (&self->cond);

	g_mutex_unlock (&self->mutex);
}

/**
 * gs_silo_wrapper_invalidate:
 * @self: a #GsSiloWrapper
 *
 * Marks the @self to need rebuild the next time
 * the gs_silo_wrapper_acquire() is called.
 *
 * It does not invalidate the members of the @self
 * for any current users of the @self.
 *
 * Since: 50
 **/
void
gs_silo_wrapper_invalidate (GsSiloWrapper *self)
{
	g_return_if_fail (GS_IS_SILO_WRAPPER (self));

	g_atomic_int_inc (&self->change_stamp);
}

/**
 * gs_silo_wrapper_mark_stale:
 * @self: a #GsSiloWrapper
 *
 * Marks the silo of @self as out of date, but still valid to read: unlike
 * after gs_silo_wrapper_invalidate(), gs_silo_wrapper_acquire() goes on
 * returning it until gs_silo_wrapper_rebuild() replaced it.
 *
 * Since: 52
 **/
void
gs_silo_wrapper_mark_stale (GsSiloWrapper *self)
{
	g_return_if_fail (GS_IS_SILO_WRAPPER (self));

	g_atomic_int_inc (&self->stale_stamp);
}

/**
 * gs_silo_wrapper_rebuild:
 * @self: a #GsSiloWrapper
 * @interactive: whether the call is part of an interactive job
 * @out_replaced: (out) (optional): return location for whether a new silo
 *    is now in use
 * @cancellable: a #GCancellable, or %NULL
 * @error: return location for a #GError, or %NULL
 *
 * Builds the silo of @self again if it is stale (gs_silo_wrapper_mark_stale()),
 * while the readers go on reading the one in use, and puts the new one in
 * use once no reader holds @self, which this waits for. Only one build runs
 * at a time: this waits for one which runs.
 *
 * Nothing is built while no silo is in use or it was invalidated, as the
 * next gs_silo_wrapper_acquire() builds it then. The caller must not hold
 * @self acquired.
 *
 * Returns: %FALSE if the build failed
 *
 * Since: 52
 **/
gboolean
gs_silo_wrapper_rebuild (GsSiloWrapper *self,
			 gboolean interactive,
			 gboolean *out_replaced,
			 GCancellable *cancellable,
			 GError **error)
{
	g_autoptr(GMutexLocker) locker = NULL;
	GsSiloData *data;
	gint change_stamp, stale_stamp;

	g_return_val_if_fail (GS_IS_SILO_WRAPPER (self), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	if (out_replaced != NULL)
		*out_replaced = FALSE;

	locker = g_mutex_locker_new (&self->mutex);
	while (self->building)
		g_cond_wait (&self->cond, &self->mutex);

	change_stamp = g_atomic_int_get (&self->change_stamp);
	stale_stamp = g_atomic_int_get (&self->stale_stamp);
	if (self->data == NULL ||
	    g_atomic_int_get (&self->change_stamp_current) != change_stamp ||
	    self->stale_stamp_current == stale_stamp)
		return TRUE;

	self->building = TRUE;
	g_clear_pointer (&locker, g_mutex_locker_free);

	data = gs_silo_wrapper_build_data (self, interactive, cancellable, error);

	locker = g_mutex_locker_new (&self->mutex);
	self->building = FALSE;
	g_cond_broadcast (&self->cond);
	if (data == NULL)
		return FALSE;

	gs_silo_data_free (self->pending);
	self->pending = data;
	self->pending_change_stamp = change_stamp;
	self->pending_stale_stamp = stale_stamp;

	/* the readers of the silo in use are short, so wait for them */
	gs_silo_wrapper_swap_pending_locked (self);
	while (self->pending == data)
		g_cond_wait (&self->cond, &self->mutex);

	if (out_replaced != NULL)
		*out_replaced = (self->data == data);

	return TRUE;
}

/**
 * gs_silo_wrapper_get_silo:
 * @self: a #GsSiloWrapper
 *
 * Gets an #XbSilo instance of the @self.
 *
 * Note: The value is valid only after successful call to gs_silo_wrapper_acquire()
 *    and before gs_silo_wrapper_release() is called.
 *
 * Returns: (transfer none): an #XbSilo instance
 *
 * Since: 50
 **/
XbSilo *
gs_silo_wrapper_get_silo (GsSiloWrapper *self)
{
	g_return_val_if_fail (GS_IS_SILO_WRAPPER (self), NULL);

	return (self->data != NULL) ? self->data->silo : NULL;
}

/**
 * gs_silo_wrapper_get_scope:
 * @self: a #GsSiloWrapper
 *
 * Gets an #AsComponentScope as stored in the silo of the @self.
 * It can return %AS_COMPONENT_SCOPE_UNKNOWN when the silo does
 * not have stored such information.
 *
 * Note: The value is valid only after successful call to gs_silo_wrapper_acquire()
 *    and before gs_silo_wrapper_release() is called.
 *
 * Returns: an #AsComponentScope or %AS_COMPONENT_SCOPE_UNKNOWN when not known
 *
 * Since: 50
 **/
AsComponentScope
gs_silo_wrapper_get_scope (GsSiloWrapper *self)
{
	g_return_val_if_fail (GS_IS_SILO_WRAPPER (self), AS_COMPONENT_SCOPE_UNKNOWN);

	return (self->data != NULL) ? self->data->scope : AS_COMPONENT_SCOPE_UNKNOWN;
}

/**
 * gs_silo_wrapper_get_filename:
 * @self: a #GsSiloWrapper
 *
 * Gets a silo filename.
 *
 * Note: The value is valid only after successful call to gs_silo_wrapper_acquire()
 *    and before gs_silo_wrapper_release() is called.
 *
 * Returns: (nullable) (type filename): a silo filename, or %NULL when not known
 *
 * Since: 50
 **/
const gchar *
gs_silo_wrapper_get_filename (GsSiloWrapper *self)
{
	g_return_val_if_fail (GS_IS_SILO_WRAPPER (self), NULL);

	return (self->data != NULL) ? self->data->filename : NULL;
}

/**
 * gs_silo_wrapper_get_installed_by_desktopid:
 * @self: a #GsSiloWrapper
 *
 * Gets installed components indexed by their desktop ID.
 * The key of the returned hash table is the desktop ID,
 * the value is a #GPtrArray, which contains #XbNode-s
 * of the corresponding components.
 *
 * Note: The value is valid only after successful call to gs_silo_wrapper_acquire()
 *    and before gs_silo_wrapper_release() is called.
 *
 * Returns: (transfer none) (element-type utf8 GPtrArray): installed
 *    components indexed by their desktop ID
 *
 * Since: 50
 **/
GHashTable *
gs_silo_wrapper_get_installed_by_desktopid (GsSiloWrapper *self)
{
	g_return_val_if_fail (GS_IS_SILO_WRAPPER (self), NULL);

	return (self->data != NULL) ? self->data->installed_by_desktopid : NULL;
}
