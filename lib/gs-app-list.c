/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2016 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2017-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-app-list
 * @title: GsAppList
 * @include: gnome-software.h
 * @stability: Unstable
 * @short_description: An application list
 *
 * These functions provide a refcounted list of #GsApp objects.
 */

#include "config.h"

#include <glib.h>
#include <string.h>

#include "gs-app-private.h"
#include "gs-app-list-private.h"
#include "gs-app-collation.h"
#include "gs-enums.h"

struct _GsAppList
{
	GObject			 parent_instance;
	GPtrArray		*array;
	GPtrArray		*pending;	/* (owned) (element-type GsApp), added and not
						 * yet merged, see gs_app_list_lock() */
	struct _GsAppListDupeIndex *pending_index; /* (owned) (nullable), the members and
						 * @pending, see gs_app_list_queue_add() */
	GRecMutex		 mutex;		/* see gs_app_list_lock() */
	guint			 lock_depth;	/* protected by @mutex */
	gboolean		 progress_changed; /* protected by @mutex, notified on unlock */
	guint			 size_peak;
	GsAppListFlags		 flags;
	guint			 progress;  /* 0–100 inclusive, or %GS_APP_PROGRESS_UNKNOWN */
	guint			 custom_progress; /* overrides the 'progress', if not %GS_APP_PROGRESS_UNKNOWN */
};

G_DEFINE_TYPE (GsAppList, gs_app_list, G_TYPE_OBJECT)

enum {
	PROP_PROGRESS = 1,
	PROP_LAST
};

enum {
	SIGNAL_APP_STATE_CHANGED,
	SIGNAL_LAST
};

static GParamSpec *properties [PROP_LAST];
static guint signals [SIGNAL_LAST] = { 0 };

/**
 * gs_app_list_get_progress:
 * @list: A #GsAppList
 *
 * Gets the average percentage completion of all apps in the list. If any of the
 * apps in the list has progress %GS_APP_PROGRESS_UNKNOWN, or if the app list
 * is empty, %GS_APP_PROGRESS_UNKNOWN will be returned.
 *
 * This method will only return a valid result if gs_app_list_add_flag() has
 * been called with %GS_APP_LIST_FLAG_WATCH_APPS.
 *
 * Returns: the percentage completion (0–100 inclusive), or %GS_APP_PROGRESS_UNKNOWN for unknown
 *
 * Since: 3.30
 **/
static void gs_app_list_merge_pending (GsAppList *list);

/* The list's lock is recursive, as upstream's list could be read from the
 * callbacks it calls: a #GsAppListFilterFunc or #GsAppListSortFunc is called
 * with the lock held, and may read the list from the same thread, but must
 * not change it. #GsAppList:progress is notified once the outermost lock is
 * released, so a handler never runs with the lock held and may do anything
 * with the list. Lock order: a list, then apps, as adding an app reads its
 * unique ID and the members'; an app which takes the lock of one of its own
 * lists (the addons, related or history) with its lock held must not be in
 * that list, and must not hold the lock while reading another app's. */
typedef void GsAppListLocker;

static GsAppListLocker *
gs_app_list_lock_unmerged (GsAppList *list)
{
	g_rec_mutex_lock (&list->mutex);
	list->lock_depth++;
	return list;
}

static void
gs_app_list_unlock (GsAppListLocker *locker)
{
	GsAppList *list = locker;
	gboolean notify = FALSE;

	list->lock_depth--;
	if (list->lock_depth == 0) {
		notify = list->progress_changed;
		list->progress_changed = FALSE;
	}
	g_rec_mutex_unlock (&list->mutex);

	if (notify)
		g_object_notify_by_pspec (G_OBJECT (list), properties[PROP_PROGRESS]);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsAppListLocker, gs_app_list_unlock)

/* Locks @list and merges the apps added since it was last read: whoever
 * reads or changes the list does so through this */
static GsAppListLocker *
gs_app_list_lock (GsAppList *list)
{
	GsAppListLocker *locker = gs_app_list_lock_unmerged (list);

	gs_app_list_merge_pending (list);
	return locker;
}

/* Merges the apps added since the list was last read, for the accessors
 * which read it without holding its lock */
static void
gs_app_list_ensure_merged (GsAppList *list)
{
	g_autoptr(GsAppListLocker) locker = gs_app_list_lock (list);
}

guint
gs_app_list_get_progress (GsAppList *list)
{
	g_return_val_if_fail (GS_IS_APP_LIST (list), GS_APP_PROGRESS_UNKNOWN);
	if (list->custom_progress != GS_APP_PROGRESS_UNKNOWN)
		return list->custom_progress;
	return list->progress;
}

static gboolean
app_list_notify_progress_idle_cb (gpointer user_data)
{
	GsAppList *list = user_data;

	g_object_notify_by_pspec (G_OBJECT (list), properties[PROP_PROGRESS]);
	g_object_unref (list);

	return G_SOURCE_REMOVE;
}

/**
 * gs_app_list_override_progress:
 * @list: a #GsAppList
 * @progress: a progress to set, between 0 and 100 inclusive, or %GS_APP_PROGRESS_UNKNOWN
 *
 * Override the progress property to be this value, or use %GS_APP_PROGRESS_UNKNOWN,
 * to unset the override. This can be used when only the overall progress is known,
 * instead of a per-application progress.
 *
 * Since: 42
 **/
void
gs_app_list_override_progress (GsAppList *list,
			       guint progress)
{
	g_return_if_fail (GS_IS_APP_LIST (list));

	if (list->custom_progress != progress) {
		list->custom_progress = progress;
		g_idle_add (app_list_notify_progress_idle_cb, g_object_ref (list));
	}
}

static void
gs_app_list_add_watched_for_app (GsAppList *list, GPtrArray *apps, GsApp *app)
{
	if (list->flags & GS_APP_LIST_FLAG_WATCH_APPS)
		g_ptr_array_add (apps, app);
	if (list->flags & GS_APP_LIST_FLAG_WATCH_APPS_ADDONS) {
		g_autoptr(GsAppList) list2 = gs_app_dup_addons (app);

		for (guint i = 0; list2 != NULL && i < gs_app_list_length (list2); i++) {
			GsApp *app2 = gs_app_list_index (list2, i);
			g_ptr_array_add (apps, app2);
		}
	}
	if (list->flags & GS_APP_LIST_FLAG_WATCH_APPS_RELATED) {
		GsAppList *list2 = gs_app_get_related (app);
		for (guint i = 0; i < gs_app_list_length (list2); i++) {
			GsApp *app2 = gs_app_list_index (list2, i);
			g_ptr_array_add (apps, app2);
		}
	}
}

static GPtrArray *
gs_app_list_get_watched_for_app (GsAppList *list, GsApp *app)
{
	g_autoptr(GPtrArray) apps = NULL;

	if (!(list->flags & (GS_APP_LIST_FLAG_WATCH_APPS |
			     GS_APP_LIST_FLAG_WATCH_APPS_RELATED |
			     GS_APP_LIST_FLAG_WATCH_APPS_ADDONS)))
		return NULL;

	apps = g_ptr_array_new ();
	gs_app_list_add_watched_for_app (list, apps, app);
	return g_steal_pointer (&apps);
}

static GPtrArray *
gs_app_list_get_watched (GsAppList *list)
{
	g_autoptr(GPtrArray) apps = NULL;

	if (!(list->flags & (GS_APP_LIST_FLAG_WATCH_APPS |
			     GS_APP_LIST_FLAG_WATCH_APPS_RELATED |
			     GS_APP_LIST_FLAG_WATCH_APPS_ADDONS)))
		return NULL;

	apps = g_ptr_array_new ();

	for (guint i = 0; i < list->array->len; i++) {
		GsApp *app_tmp = g_ptr_array_index (list->array, i);
		gs_app_list_add_watched_for_app (list, apps, app_tmp);
	}

	return g_steal_pointer (&apps);
}

static void
gs_app_list_invalidate_progress (GsAppList *self)
{
	guint progress = 0;
	g_autoptr(GPtrArray) apps = gs_app_list_get_watched (self);

	/* find the average percentage complete of the list */
	if (apps != NULL && apps->len > 0) {
		guint64 pc_cnt = 0;
		gboolean unknown_seen = FALSE;

		for (guint i = 0; i < apps->len; i++) {
			GsApp *app_tmp = g_ptr_array_index (apps, i);
			guint app_progress = gs_app_get_progress (app_tmp);

			if (app_progress == GS_APP_PROGRESS_UNKNOWN) {
				unknown_seen = TRUE;
				break;
			}
			pc_cnt += gs_app_get_progress (app_tmp);
		}

		progress = (!unknown_seen) ? pc_cnt / apps->len : GS_APP_PROGRESS_UNKNOWN;
	} else {
		progress = GS_APP_PROGRESS_UNKNOWN;
	}

	/* notified by gs_app_list_unlock() */
	if (self->progress != progress) {
		self->progress = progress;
		self->progress_changed = TRUE;
	}
}

static void
gs_app_list_progress_notify_cb (GsApp *app, GParamSpec *pspec, GsAppList *self)
{
	g_autoptr(GsAppListLocker) locker = gs_app_list_lock (self);

	gs_app_list_invalidate_progress (self);
}

static void
gs_app_list_state_notify_cb (GsApp *app, GParamSpec *pspec, GsAppList *self)
{
	g_signal_emit (self, signals[SIGNAL_APP_STATE_CHANGED], 0, app);
}

static void
gs_app_list_maybe_watch_app (GsAppList *list, GsApp *app)
{
	g_autoptr(GPtrArray) apps = gs_app_list_get_watched_for_app (list, app);

	for (guint i = 0; apps != NULL && i < apps->len; i++) {
		GsApp *app_tmp = g_ptr_array_index (apps, i);
		g_signal_connect_object (app_tmp, "notify::progress",
					 G_CALLBACK (gs_app_list_progress_notify_cb),
					 list, 0);
		g_signal_connect_object (app_tmp, "notify::state",
					 G_CALLBACK (gs_app_list_state_notify_cb),
					 list, 0);
	}
}

static void
gs_app_list_maybe_unwatch_app (GsAppList *list, GsApp *app)
{
	g_autoptr(GPtrArray) apps = gs_app_list_get_watched_for_app (list, app);

	for (guint i = 0; apps != NULL && i < apps->len; i++) {
		GsApp *app_tmp = g_ptr_array_index (apps, i);
		g_signal_handlers_disconnect_by_data (app_tmp, list);
	}
}

/**
 * gs_app_list_get_size_peak:
 * @list: A #GsAppList
 *
 * Returns the largest size the list has ever been.
 *
 * Returns: integer
 *
 * Since: 3.24
 **/
guint
gs_app_list_get_size_peak (GsAppList *list)
{
	gs_app_list_ensure_merged (list);
	return list->size_peak;
}

/**
 * gs_app_list_set_size_peak:
 * @list: A #GsAppList
 * @size_peak: A value to set
 *
 * Sets the largest size the list has ever been.
 *
 * Since: 43
 **/
void
gs_app_list_set_size_peak (GsAppList *list,
			   guint size_peak)
{
	g_return_if_fail (GS_IS_APP_LIST (list));
	list->size_peak = size_peak;
}

/* Like as_utils_data_id_equal(), which splits the IDs into parts, but faster
 * when neither ID contains a wildcard part, as they are then only equal if
 * they are the same. */
static gboolean
unique_ids_equal (const gchar *unique_id1,
                  const gchar *unique_id2)
{
	if (g_strcmp0 (unique_id1, unique_id2) == 0)
		return TRUE;
	if (unique_id1 == NULL || unique_id2 == NULL ||
	    (strchr (unique_id1, '*') == NULL && strchr (unique_id2, '*') == NULL))
		return FALSE;
	return as_utils_data_id_equal (unique_id1, unique_id2);
}

static GsApp *
gs_app_list_lookup_safe (GsAppList *list, const gchar *unique_id)
{
	for (guint i = 0; i < list->array->len; i++) {
		GsApp *app = g_ptr_array_index (list->array, i);
		if (unique_ids_equal (gs_app_get_unique_id (app), unique_id))
			return app;
	}
	return NULL;
}

/**
 * gs_app_list_lookup:
 * @list: A #GsAppList
 * @unique_id: A unique_id
 *
 * Finds the first matching application in the list using the usual wildcard
 * rules allowed in unique_ids.
 *
 * Returns: (transfer none): a #GsApp, or %NULL if not found
 *
 * Since: 3.22
 **/
GsApp *
gs_app_list_lookup (GsAppList *list, const gchar *unique_id)
{
	g_autoptr(GsAppListLocker) locker = gs_app_list_lock (list);
	return gs_app_list_lookup_safe (list, unique_id);
}

/**
 * gs_app_list_has_flag:
 * @list: A #GsAppList
 * @flag: A flag to test, e.g. %GS_APP_LIST_FLAG_IS_TRUNCATED
 *
 * Gets if a specific flag is set.
 *
 * Returns: %TRUE if the flag is set
 *
 * Since: 3.24
 **/
gboolean
gs_app_list_has_flag (GsAppList *list, GsAppListFlags flag)
{
	return (list->flags & flag) > 0;
}

/**
 * gs_app_list_add_flag:
 * @list: A #GsAppList
 * @flag: A flag to test, e.g. %GS_APP_LIST_FLAG_IS_TRUNCATED
 *
 * Gets if a specific flag is set.
 *
 * Returns: %TRUE if the flag is set
 *
 * Since: 3.30
 **/
void
gs_app_list_add_flag (GsAppList *list, GsAppListFlags flag)
{
	if (list->flags & flag)
		return;
	list->flags |= flag;

	/* turn this on for existing apps */
	for (guint i = 0; i < list->array->len; i++) {
		GsApp *app = g_ptr_array_index (list->array, i);
		gs_app_list_maybe_watch_app (list, app);
	}
}

/* Finds the ID part of a unique ID, setting @out_len to its length, or
 * returns %NULL if the unique ID may be equal to unique IDs with a different
 * ID part, as it does not have the usual five parts, or its ID part is empty
 * or contains a wildcard. */
static const gchar *
unique_id_find_id_part (const gchar *unique_id,
			gsize       *out_len)
{
	const gchar *start = unique_id;
	const gchar *end;

	/* skip the scope, bundle kind and origin parts */
	for (guint i = 0; i < 3; i++) {
		start = strchr (start, '/');
		if (start == NULL)
			return NULL;
		start++;
	}

	end = strchr (start, '/');
	if (end == NULL || end == start || strchr (end + 1, '/') != NULL ||
	    memchr (start, '*', end - start) != NULL)
		return NULL;

	*out_len = end - start;
	return start;
}

/* Finds duplicates of many apps without comparing each of them with every app
 * in the list. An app is a duplicate if the list holds it already, or an app
 * which is not a wildcard with an equal unique ID (wildcard parts match any
 * part); a wildcard is a duplicate only of a wildcard with the same unique
 * ID, and an existing wildcard keeps no app out. The index holds the unique
 * IDs the apps had when they were indexed, and is only valid while the
 * members do not change: see gs_app_list_queue_add().
 *
 * An index is often built on a plugin's thread and freed on the main thread,
 * where freeing an object per app took tens of milliseconds for a large
 * list. So it is a few allocations whatever its size: the strings are kept
 * in one chunk, and the IDs with the same ID part are linked through
 * @id_links rather than kept in an array each. */
typedef struct _GsAppListDupeIndex {
	GHashTable	*apps;		/* (element-type GsApp) (unowned) */
	GStringChunk	*strings;	/* (owned), holds the strings below */
	GHashTable	*wildcard_ids;	/* (element-type utf8) */
	gboolean	 wildcard_null_id;
	GPtrArray	*ids;		/* (element-type utf8), of apps which are not wildcards */
	GArray		*id_links;	/* (element-type guint), for each of @ids, 1 + the index of the
					 * one before it with the same ID part, or 0 */
	GHashTable	*ids_by_id_part; /* (element-type utf8 guint), ID part → 1 + the index in @ids
					  * of the last ID with it */
	GPtrArray	*loose_ids;	/* (element-type utf8), from @ids, which have no ID part */
} GsAppListDupeIndex;

static void
gs_app_list_dupe_index_add (GsAppListDupeIndex *index,
			    GsApp              *app,
			    const gchar        *id,
			    gboolean            wildcard)
{
	gchar *id_copy;
	const gchar *id_part;
	gsize id_part_len;
	gchar *id_part_copy;
	guint link = 0;

	g_hash_table_add (index->apps, app);

	if (wildcard) {
		if (id == NULL) {
			index->wildcard_null_id = TRUE;
			return;
		}
		g_hash_table_add (index->wildcard_ids, g_string_chunk_insert (index->strings, id));
		return;
	}

	if (id == NULL)
		return;

	id_copy = g_string_chunk_insert (index->strings, id);
	g_ptr_array_add (index->ids, id_copy);

	id_part = unique_id_find_id_part (id_copy, &id_part_len);
	if (id_part == NULL) {
		g_array_append_val (index->id_links, link);
		g_ptr_array_add (index->loose_ids, id_copy);
		return;
	}

	id_part_copy = g_string_chunk_insert_len (index->strings, id_part, id_part_len);
	link = GPOINTER_TO_UINT (g_hash_table_lookup (index->ids_by_id_part, id_part_copy));
	g_array_append_val (index->id_links, link);
	g_hash_table_insert (index->ids_by_id_part, id_part_copy, GUINT_TO_POINTER (index->ids->len));
}

static GsAppListDupeIndex *
gs_app_list_dupe_index_new (GsAppList *list)
{
	GsAppListDupeIndex *index = g_new0 (GsAppListDupeIndex, 1);

	index->apps = g_hash_table_new (g_direct_hash, g_direct_equal);
	index->strings = g_string_chunk_new (4096);
	index->wildcard_ids = g_hash_table_new (g_str_hash, g_str_equal);
	index->wildcard_null_id = FALSE;
	index->ids = g_ptr_array_sized_new (list->array->len);
	index->id_links = g_array_sized_new (FALSE, FALSE, sizeof (guint), list->array->len);
	index->ids_by_id_part = g_hash_table_new (g_str_hash, g_str_equal);
	index->loose_ids = g_ptr_array_new ();

	for (guint i = 0; i < list->array->len; i++) {
		GsApp *app = g_ptr_array_index (list->array, i);

		gs_app_list_dupe_index_add (index, app, gs_app_get_unique_id (app),
					    gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD));
	}

	return index;
}

static void
gs_app_list_dupe_index_free (GsAppListDupeIndex *index)
{
	g_hash_table_unref (index->apps);
	g_hash_table_unref (index->wildcard_ids);
	g_hash_table_unref (index->ids_by_id_part);
	g_ptr_array_unref (index->loose_ids);
	g_array_unref (index->id_links);
	g_ptr_array_unref (index->ids);
	g_string_chunk_free (index->strings);
	g_free (index);
}

static gboolean
unique_id_in_array (GPtrArray *ids, const gchar *unique_id)
{
	for (guint i = 0; ids != NULL && i < ids->len; i++) {
		if (unique_ids_equal (g_ptr_array_index (ids, i), unique_id))
			return TRUE;
	}
	return FALSE;
}

/* Whether an ID with the ID part @id_part in @index is equal to @unique_id */
static gboolean
id_part_has_unique_id (GsAppListDupeIndex *index,
		       const gchar        *id_part,
		       const gchar        *unique_id)
{
	guint link = GPOINTER_TO_UINT (g_hash_table_lookup (index->ids_by_id_part, id_part));

	while (link > 0) {
		if (unique_ids_equal (g_ptr_array_index (index->ids, link - 1), unique_id))
			return TRUE;
		link = g_array_index (index->id_links, guint, link - 1);
	}
	return FALSE;
}

/* Returns %TRUE if @app, of unique ID @id, is not a duplicate of an app in
 * @index */
static gboolean
gs_app_list_dupe_index_check (GsAppListDupeIndex *index,
			      GsApp              *app,
			      const gchar        *id,
			      gboolean            wildcard)
{
	const gchar *id_part_start;
	gsize id_part_len;
	g_autofree gchar *id_part = NULL;

	if (g_hash_table_contains (index->apps, app))
		return FALSE;

	/* adding a wildcard, only exactly the same wildcard is a duplicate */
	if (wildcard) {
		if (id == NULL)
			return !index->wildcard_null_id;
		return !g_hash_table_contains (index->wildcard_ids, id);
	}

	if (id == NULL)
		return TRUE;

	/* IDs with different ID parts can only be equal if one of them
	 * has no ID part */
	id_part_start = unique_id_find_id_part (id, &id_part_len);
	if (id_part_start == NULL)
		return !unique_id_in_array (index->ids, id);

	id_part = g_strndup (id_part_start, id_part_len);
	return !id_part_has_unique_id (index, id_part, id) &&
	       !unique_id_in_array (index->loose_ids, id);
}

/* Adds @app, which is no duplicate. Called with the list's mutex held. */
static void
gs_app_list_add_safe (GsAppList *list, GsApp *app)
{
	gs_app_list_maybe_watch_app (list, app);
	g_ptr_array_add (list->array, g_object_ref (app));

	/* update the historical max */
	if (list->array->len > list->size_peak)
		list->size_peak = list->array->len;
}

/* A copy of @list, whose mutex is held */
static GsAppList *
gs_app_list_copy_locked (GsAppList *list)
{
	GsAppList *new = gs_app_list_new ();

	for (guint i = 0; i < list->array->len; i++)
		gs_app_list_add_safe (new, g_ptr_array_index (list->array, i));
	return new;
}

/* Queues @app to be added to @list, unless it is a duplicate. Called with
 * the list's mutex held.
 *
 * As upstream, which checked each app against the list when it was added,
 * an app is checked with the unique ID it has now, so a lazy-loaded app
 * without an ID yet is always added. Instead of comparing it with every
 * member, the members are indexed once, with the IDs they have when the
 * first app is queued after the list was last read, and each queued app is
 * added to the index with the ID it had when queued. This differs from
 * upstream only for an app whose ID changes while apps are being queued:
 * it is compared with its old ID until the list is next read, so a queued
 * lazy-loaded app which gets its ID keeps no app out until then. The index
 * lives until the queue is merged, which every read and change of the
 * members does first (gs_app_list_lock()), so it never outlives them. */
static void
gs_app_list_queue_add (GsAppList *list, GsApp *app)
{
	const gchar *id = gs_app_get_unique_id (app);
	gboolean wildcard = gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD);

	if (list->pending_index == NULL)
		list->pending_index = gs_app_list_dupe_index_new (list);
	if (!gs_app_list_dupe_index_check (list->pending_index, app, id, wildcard))
		return;
	gs_app_list_dupe_index_add (list->pending_index, app, id, wildcard);
	g_ptr_array_add (list->pending, g_object_ref (app));
}

/* Adds the apps queued by gs_app_list_queue_add(), already checked for
 * duplicates. Called with the list's mutex held. */
static void
gs_app_list_merge_pending (GsAppList *list)
{
	g_autoptr(GPtrArray) pending = NULL;

	g_clear_pointer (&list->pending_index, gs_app_list_dupe_index_free);
	if (list->pending->len == 0)
		return;

	/* taken first, as adding them may read the list again */
	pending = g_steal_pointer (&list->pending);
	list->pending = g_ptr_array_new_with_free_func (g_object_unref);
	for (guint i = 0; i < pending->len; i++)
		gs_app_list_add_safe (list, g_ptr_array_index (pending, i));

	/* recalculate global state */
	gs_app_list_invalidate_progress (list);
}

/**
 * gs_app_list_add:
 * @list: A #GsAppList
 * @app: A #GsApp
 *
 * If the application does not already exist in the list then it is added,
 * incrementing the reference count.
 * If the application already exists then a warning is printed to the console.
 *
 * Applications that have the application ID lazy-loaded will always be added
 * to the list, and to clean these up the plugin loader will also call the
 * gs_app_list_filter_duplicates() method when all plugins have run.
 *
 * Since: 3.22
 **/
void
gs_app_list_add (GsAppList *list, GsApp *app)
{
	g_autoptr(GsAppListLocker) locker = NULL;
	g_return_if_fail (GS_IS_APP_LIST (list));
	g_return_if_fail (GS_IS_APP (app));
	locker = gs_app_list_lock_unmerged (list);

	/* queued until the list is next read (gs_app_list_queue_add()):
	 * checking each app alone compared it with every app in the list, so
	 * a loop adding a category's apps took quadratic time. A list which
	 * watches its apps takes them at once, for their signals. */
	gs_app_list_queue_add (list, app);
	if (list->flags & (GS_APP_LIST_FLAG_WATCH_APPS |
			   GS_APP_LIST_FLAG_WATCH_APPS_RELATED |
			   GS_APP_LIST_FLAG_WATCH_APPS_ADDONS))
		gs_app_list_merge_pending (list);
}

/**
 * gs_app_list_remove:
 * @list: A #GsAppList
 * @app: A #GsApp
 *
 * Removes an application from the list. If the application does not exist the
 * request is ignored.
 *
 * Returns: %TRUE if the app was removed, %FALSE if it did not exist in the @list
 * Since: 43
 **/
gboolean
gs_app_list_remove (GsAppList *list, GsApp *app)
{
	g_autoptr(GsAppListLocker) locker = NULL;
	gboolean removed;

	g_return_val_if_fail (GS_IS_APP_LIST (list), FALSE);
	g_return_val_if_fail (GS_IS_APP (app), FALSE);

	locker = gs_app_list_lock (list);
	removed = g_ptr_array_remove (list->array, app);
	if (removed) {
		gs_app_list_maybe_unwatch_app (list, app);

		/* recalculate global state */
		gs_app_list_invalidate_progress (list);
	}

	return removed;
}

/* Returns the apps of @list, referenced */
static GPtrArray *
gs_app_list_dup_array (GsAppList *list)
{
	g_autoptr(GsAppListLocker) locker = gs_app_list_lock (list);
	GPtrArray *apps = g_ptr_array_new_full (list->array->len, g_object_unref);

	for (guint i = 0; i < list->array->len; i++)
		g_ptr_array_add (apps, g_object_ref (g_ptr_array_index (list->array, i)));
	return apps;
}

/**
 * gs_app_list_add_list:
 * @list: A #GsAppList
 * @donor: Another #GsAppList
 *
 * Adds all the applications in @donor to @list.
 *
 * Since: 3.22
 **/
void
gs_app_list_add_list (GsAppList *list, GsAppList *donor)
{
	g_autoptr(GsAppListLocker) locker = NULL;
	g_autoptr(GPtrArray) apps = NULL;

	g_return_if_fail (GS_IS_APP_LIST (list));
	g_return_if_fail (GS_IS_APP_LIST (donor));
	g_return_if_fail (list != donor);

	/* a snapshot of @donor, so the two lists are never locked at once:
	 * two threads adding each list to the other would deadlock */
	apps = gs_app_list_dup_array (donor);

	locker = gs_app_list_lock_unmerged (list);
	for (guint i = 0; i < apps->len; i++)
		gs_app_list_queue_add (list, g_ptr_array_index (apps, i));
	gs_app_list_merge_pending (list);
}

/**
 * gs_app_list_index:
 * @list: A #GsAppList
 * @idx: An index into the list
 *
 * Gets an application at a specific position in the list.
 *
 * Returns: (transfer none): a #GsApp, or %NULL if invalid
 *
 * Since: 3.22
 **/
GsApp *
gs_app_list_index (GsAppList *list, guint idx)
{
	gs_app_list_ensure_merged (list);
	return GS_APP (g_ptr_array_index (list->array, idx));
}

/**
 * gs_app_list_length:
 * @list: A #GsAppList
 *
 * Gets the length of the application list.
 *
 * Returns: Integer
 *
 * Since: 3.22
 **/
guint
gs_app_list_length (GsAppList *list)
{
	g_return_val_if_fail (GS_IS_APP_LIST (list), 0);
	gs_app_list_ensure_merged (list);
	return list->array->len;
}

static void
gs_app_list_remove_all_safe (GsAppList *list)
{
	for (guint i = 0; i < list->array->len; i++) {
		GsApp *app = g_ptr_array_index (list->array, i);
		gs_app_list_maybe_unwatch_app (list, app);
	}
	g_ptr_array_set_size (list->array, 0);
	gs_app_list_invalidate_progress (list);
}

/**
 * gs_app_list_remove_all:
 * @list: A #GsAppList
 *
 * Removes all applications from the list.
 *
 * Since: 3.22
 **/
void
gs_app_list_remove_all (GsAppList *list)
{
	g_autoptr(GsAppListLocker) locker = NULL;
	g_return_if_fail (GS_IS_APP_LIST (list));
	locker = gs_app_list_lock (list);
	gs_app_list_remove_all_safe (list);
}

/**
 * gs_app_list_filter:
 * @list: A #GsAppList
 * @func: A #GsAppListFilterFunc
 * @user_data: the user pointer to pass to @func
 *
 * If func() returns TRUE for the GsApp, then the app is kept.
 *
 * @func is called with the list locked: it may read @list, but must not
 * change it.
 *
 * Since: 3.22
 **/
void
gs_app_list_filter (GsAppList *list, GsAppListFilterFunc func, gpointer user_data)
{
	guint i;
	GsApp *app;
	g_autoptr(GsAppList) old = NULL;
	g_autoptr(GsAppListLocker) locker = NULL;

	g_return_if_fail (GS_IS_APP_LIST (list));
	g_return_if_fail (func != NULL);

	locker = gs_app_list_lock (list);

	/* deep copy to a temp list and clear the current one */
	old = gs_app_list_copy_locked (list);
	gs_app_list_remove_all_safe (list);

	/* see if any of the apps need filtering */
	for (i = 0; i < old->array->len; i++) {
		app = gs_app_list_index (old, i);
		if (func (app, user_data))
			gs_app_list_add_safe (list, app);
	}
}

typedef struct {
	GsAppListSortFunc	 func;
	gpointer		 user_data;
} GsAppListSortHelper;

static gint
gs_app_list_sort_cb (gconstpointer a, gconstpointer b, gpointer user_data)
{
	GsApp *app1 = GS_APP (*(GsApp **) a);
	GsApp *app2 = GS_APP (*(GsApp **) b);
	const GsAppListSortHelper *helper = (GsAppListSortHelper *) user_data;
	return helper->func (app1, app2, helper->user_data);
}

/**
 * gs_app_list_sort:
 * @list: A #GsAppList
 * @func: A #GsAppListSortFunc
 * @user_data: user data to pass to @func
 *
 * Sorts the application list.
 *
 * @func is called with the list locked: it may read @list, but must not
 * change it.
 *
 * Since: 3.22
 **/
void
gs_app_list_sort (GsAppList *list, GsAppListSortFunc func, gpointer user_data)
{
	g_autoptr(GsAppListLocker) locker = NULL;
	GsAppListSortHelper helper;
	g_return_if_fail (GS_IS_APP_LIST (list));
	locker = gs_app_list_lock (list);
	helper.func = func;
	helper.user_data = user_data;
	g_ptr_array_sort_with_data (list->array, gs_app_list_sort_cb, &helper);
}

/**
 * gs_app_list_truncate:
 * @list: A #GsAppList
 * @length: the new length
 *
 * Truncates the application list. It is an error if @length is larger than the
 * size of the list.
 *
 * Since: 3.24
 **/
void
gs_app_list_truncate (GsAppList *list, guint length)
{
	g_autoptr(GsAppListLocker) locker = NULL;

	g_return_if_fail (GS_IS_APP_LIST (list));

	/* the apps added since the list was last read count */
	locker = gs_app_list_lock (list);
	g_return_if_fail (length <= list->array->len);

	/* mark this list as unworthy */
	list->flags |= GS_APP_LIST_FLAG_IS_TRUNCATED;

	/* everything */
	if (length == 0) {
		gs_app_list_remove_all_safe (list);
		return;
	}

	/* remove the apps in the positions larger than the length */
	for (guint i = length; i < list->array->len; i++)
		gs_app_list_maybe_unwatch_app (list, g_ptr_array_index (list->array, i));
	g_ptr_array_set_size (list->array, length);
	gs_app_list_invalidate_progress (list);
}

/**
 * gs_app_list_randomize:
 * @list: A #GsAppList
 *
 * Randomize the order of the list, but don't change the order until
 * the next day.
 *
 * Since: 3.22
 **/
void
gs_app_list_randomize (GsAppList *list)
{
	GRand *rand;
	g_autoptr(GDateTime) date = NULL;
	g_autoptr(GsAppListLocker) locker = NULL;

	g_return_if_fail (GS_IS_APP_LIST (list));

	locker = gs_app_list_lock (list);

	if (list->array->len == 0)
		return;

	rand = g_rand_new ();
	date = g_date_time_new_now_utc ();
	g_rand_set_seed (rand, (guint32) g_date_time_get_day_of_year (date));

	/* Fisher–Yates shuffle of the array.
	 * See https://en.wikipedia.org/wiki/Fisher%E2%80%93Yates_shuffle */
	for (guint i = list->array->len - 1; i >= 1; i--) {
		gpointer tmp;
		guint j = g_rand_int_range (rand, 0, i + 1);

		tmp = list->array->pdata[i];
		list->array->pdata[i] = list->array->pdata[j];
		list->array->pdata[j] = tmp;
	}

	g_rand_free (rand);
}

static gboolean
gs_app_list_filter_app_is_better (GsApp *app, GsApp *found, GsAppListFilterFlags flags)
{
	/* optional 1st layer sort */
	if ((flags & GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED) > 0) {
		if (gs_app_is_installed (app) && !gs_app_is_installed (found))
			return TRUE;
		if (!gs_app_is_installed (app) && gs_app_is_installed (found))
			return FALSE;
	}

	/* 2nd layer, priority and bundle kind */
	if (gs_app_compare_priority (app, found) < 0)
		return TRUE;

	/* assume is worse */
	return FALSE;
}

static GPtrArray *
gs_app_list_filter_app_get_keys (GsApp *app, GsAppListFilterFlags flags)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GString) key = NULL;

	/* just use the unique ID */
	if (flags == GS_APP_LIST_FILTER_FLAG_NONE) {
		if (gs_app_get_unique_id (app) != NULL)
			g_ptr_array_add (keys, g_strdup (gs_app_get_unique_id (app)));
		return keys;
	}

	/* use the ID and any provided items */
	if (flags & GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES) {
		GPtrArray *provided = gs_app_get_provided (app);
		g_ptr_array_add (keys, g_strdup (gs_app_get_id (app)));
		for (guint i = 0; i < provided->len; i++) {
			AsProvided *prov = g_ptr_array_index (provided, i);
			GPtrArray *items;
			if (as_provided_get_kind (prov) != AS_PROVIDED_KIND_ID)
				continue;
			items = as_provided_get_items (prov);
			for (guint j = 0; j < items->len; j++)
				g_ptr_array_add (keys, g_strdup (g_ptr_array_index (items, j)));
		}
		return keys;
	}

	/* specific compound type */
	key = g_string_new (NULL);
	if (flags & GS_APP_LIST_FILTER_FLAG_KEY_ID) {
		const gchar *tmp = gs_app_get_id (app);
		if (tmp != NULL)
			g_string_append (key, gs_app_get_id (app));
	}
	if (flags & GS_APP_LIST_FILTER_FLAG_KEY_DEFAULT_SOURCE) {
		const gchar *tmp = gs_app_get_default_source (app);
		if (tmp != NULL)
			g_string_append_printf (key, ":%s", tmp);
	}
	if (flags & GS_APP_LIST_FILTER_FLAG_KEY_VERSION) {
		const gchar *tmp = gs_app_get_version (app);
		if (tmp != NULL)
			g_string_append_printf (key, ":%s", tmp);
	}
	if (key->len == 0)
		return keys;
	g_ptr_array_add (keys, g_string_free (g_steal_pointer (&key), FALSE));
	return keys;
}

/* Adds the duplicates of @app, @app itself unless it has a group in
 * @groups, to the group of @into, which gets one if it has none. */
static void
dedupe_group_merge (GHashTable *groups,
		    GsApp      *into,
		    GsApp      *app)
{
	GPtrArray *group = g_hash_table_lookup (groups, into);
	g_autoptr(GPtrArray) from = NULL;

	if (group == NULL) {
		group = g_ptr_array_new_with_free_func (g_object_unref);
		g_ptr_array_add (group, g_object_ref (into));
		g_hash_table_insert (groups, into, group);
	}
	if (app == into)
		return;
	if (!g_hash_table_steal_extended (groups, app, NULL, (gpointer *) &from)) {
		g_ptr_array_add (group, g_object_ref (app));
		return;
	}
	for (guint i = 0; i < from->len; i++)
		g_ptr_array_add (group, g_object_ref (g_ptr_array_index (from, i)));
}

/**
 * gs_app_list_filter_duplicates:
 * @list: A #GsAppList
 * @flags: a #GsAppListFilterFlags, e.g. GS_APP_LIST_FILTER_KEY_ID
 *
 * Filter any duplicate applications from the list.
 *
 * Since: 3.22
 **/
void
gs_app_list_filter_duplicates (GsAppList *list, GsAppListFilterFlags flags)
{
	gs_app_list_filter_duplicates_full (list, flags, NULL);
}

/**
 * gs_app_list_filter_duplicates_full:
 * @list: A #GsAppList
 * @flags: a #GsAppListFilterFlags, e.g. GS_APP_LIST_FILTER_KEY_ID
 * @groups: (nullable) (element-type GsApp GPtrArray): the duplicates
 *   of each kept app, updated
 *
 * Like gs_app_list_filter_duplicates(), and notes in @groups, for each
 * app kept, every app it was kept over and itself, in the order they
 * were met, in no particular order: an app kept → a #GPtrArray of
 * #GsApp. Filtering again with the same @groups, as after adding more
 * apps, merges the groups of the duplicates it removes into those of the
 * apps it keeps.
 **/
void
gs_app_list_filter_duplicates_full (GsAppList            *list,
				    GsAppListFilterFlags  flags,
				    GHashTable           *groups)
{
	g_autoptr(GHashTable) hash = NULL;
	g_autoptr(GHashTable) kept_apps = NULL;
	g_autoptr(GsAppList) old = NULL;
	g_autoptr(GsAppListLocker) locker = NULL;

	g_return_if_fail (GS_IS_APP_LIST (list));

	locker = gs_app_list_lock (list);

	/* a hash table to hold apps with unique app ids */
	hash = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	/* a hash table containing apps we want to keep */
	kept_apps = g_hash_table_new (g_direct_hash, g_direct_equal);

	for (guint i = 0; i < list->array->len; i++) {
		GsApp *app = g_ptr_array_index (list->array, i);
		GsApp *found = NULL;
		g_autoptr(GPtrArray) keys = NULL;

		/* get all the keys used to identify this app */
		keys = gs_app_list_filter_app_get_keys (app, flags);
		for (guint j = 0; j < keys->len; j++) {
			const gchar *key = g_ptr_array_index (keys, j);
			found = g_hash_table_lookup (hash, key);
			if (found != NULL)
				break;
		}

		/* new app */
		if (found == NULL) {
			for (guint j = 0; j < keys->len; j++) {
				const gchar *key = g_ptr_array_index (keys, j);
				g_hash_table_insert (hash, g_strdup (key), app);
			}
			g_hash_table_add (kept_apps, app);
			continue;
		}

		/* better? */
		if (flags != GS_APP_LIST_FILTER_FLAG_NONE &&
		    gs_app_list_filter_app_is_better (app, found, flags)) {
			for (guint j = 0; j < keys->len; j++) {
				const gchar *key = g_ptr_array_index (keys, j);
				g_hash_table_insert (hash, g_strdup (key), app);
			}
			g_hash_table_remove (kept_apps, found);
			g_hash_table_add (kept_apps, app);
			if (groups != NULL)
				dedupe_group_merge (groups, app, found);
			continue;
		}
		if (groups != NULL)
			dedupe_group_merge (groups, found, app);
	}

	/* deep copy to a temp list and clear the current one */
	old = gs_app_list_copy_locked (list);
	gs_app_list_remove_all_safe (list);

	/* add back the apps we want to keep */
	for (guint i = 0; i < old->array->len; i++) {
		GsApp *app = gs_app_list_index (old, i);
		if (g_hash_table_contains (kept_apps, app)) {
			gs_app_list_add_safe (list, app);
			/* In case the same instance is in the 'list' multiple times */
			g_hash_table_remove (kept_apps, app);
		}
	}
}

/**
 * gs_app_list_copy:
 * @list: A #GsAppList
 *
 * Returns a deep copy of the application list.
 *
 * Returns: A newly allocated #GsAppList
 *
 * Since: 3.22
 **/
GsAppList *
gs_app_list_copy (GsAppList *list)
{
	g_autoptr(GsAppListLocker) locker = NULL;

	g_return_val_if_fail (GS_IS_APP_LIST (list), NULL);

	locker = gs_app_list_lock (list);
	return gs_app_list_copy_locked (list);
}

static void
gs_app_list_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	GsAppList *self = GS_APP_LIST (object);
	switch (prop_id) {
	case PROP_PROGRESS:
		g_value_set_uint (value, self->progress);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_app_list_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	switch (prop_id) {
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_app_list_finalize (GObject *object)
{
	GsAppList *list = GS_APP_LIST (object);
	g_ptr_array_unref (list->array);
	g_ptr_array_unref (list->pending);
	g_clear_pointer (&list->pending_index, gs_app_list_dupe_index_free);
	g_rec_mutex_clear (&list->mutex);
	G_OBJECT_CLASS (gs_app_list_parent_class)->finalize (object);
}

static void
gs_app_list_class_init (GsAppListClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->get_property = gs_app_list_get_property;
	object_class->set_property = gs_app_list_set_property;
	object_class->finalize = gs_app_list_finalize;

	/**
	 * GsAppList:progress:
	 *
	 * A percentage (0–100, inclusive) indicating the progress through the
	 * current task on this app list. The value may otherwise be
	 * %GS_APP_PROGRESS_UNKNOWN if the progress is unknown or has a wide
	 * confidence interval on any app, or if the app list is empty.
	 */
	properties[PROP_PROGRESS] =
		g_param_spec_uint ("progress", NULL, NULL,
				   0, GS_APP_PROGRESS_UNKNOWN, GS_APP_PROGRESS_UNKNOWN,
				   G_PARAM_READABLE);

	g_object_class_install_properties (object_class, PROP_LAST, properties);

	/**
	 * GsAppList:app-state-changed:
	 * @app: a #GsApp
	 *
	 * Emitted when any of the internal #GsApp instances changes its state.
	 *
	 * Since: 3.40
	 */
	signals [SIGNAL_APP_STATE_CHANGED] =
		g_signal_new ("app-state-changed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_generic,
			      G_TYPE_NONE, 1, GS_TYPE_APP);
}

static void
gs_app_list_init (GsAppList *list)
{
	g_rec_mutex_init (&list->mutex);
	list->array = g_ptr_array_new_with_free_func ((GDestroyNotify) g_object_unref);
	list->pending = g_ptr_array_new_with_free_func (g_object_unref);
	list->custom_progress = GS_APP_PROGRESS_UNKNOWN;
}

/**
 * gs_app_list_new:
 *
 * Creates a new list.
 *
 * Returns: A newly allocated #GsAppList
 *
 * Since: 3.22
 **/
GsAppList *
gs_app_list_new (void)
{
	GsAppList *list;
	list = g_object_new (GS_TYPE_APP_LIST, NULL);
	return GS_APP_LIST (list);
}
