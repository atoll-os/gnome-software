/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-app-handle.h"
#include "gs-app-private.h"
#include "gs-app-key.h"
#include "gs-store.h"

/* What the plugins returned for a key: the object a job for the key is run
 * on (ARCHITECTURE.md, 7.1), and, in a build with the UI trace, every
 * object seen, to measure how many there are (audit 01, A0). Views never
 * read these. The weak references cost more than the rest of the table,
 * so only the trace pays for them.
 *
 * An entry lives while something may still ask for its object: a result
 * set in the state names the key, a handle of the key is alive, or a job
 * in the state operates on it (prune_objects()). A record alone does not
 * keep it: records are never dropped, so it would keep every app ever
 * returned, and whatever runs a job on a key notes its object first. */
typedef struct {
	GsApp		*last;		/* (owned) */
	guint64		 noted_drain;	/* GsStore.n_drains when @last was noted */
	/* the metadata the store was sent from @last, to send it only once;
	 * the fields no refine flag asks for are compared by value, as they
	 * change without a new generation or field (a quirk the provenance
	 * plugin adds, a release date) */
	gboolean	 has_meta;
	guint32		 meta_gen;
	GsPluginRefineRequireFlags meta_have;
	guint64		 meta_quirk;
	guint64		 meta_release_date;
	GsAppSpecialKind meta_special_kind;
#ifdef ENABLE_UI_TRACE
	GPtrArray	*seen;		/* (owned) (element-type GWeakRef) */
#endif
} ObjectEntry;

static void
object_entry_free (ObjectEntry *entry)
{
	g_clear_object (&entry->last);
#ifdef ENABLE_UI_TRACE
	g_ptr_array_unref (entry->seen);
#endif
	g_free (entry);
}

#ifdef ENABLE_UI_TRACE
static void
weak_ref_free (GWeakRef *ref)
{
	g_weak_ref_clear (ref);
	g_free (ref);
}

/* Counts @app among the objects seen for @entry's key. */
static void
object_entry_add_seen (ObjectEntry *entry,
		       GsApp       *app)
{
	GWeakRef *ref;

	for (guint i = 0; i < entry->seen->len; i++) {
		g_autoptr(GsApp) seen = g_weak_ref_get (g_ptr_array_index (entry->seen, i));

		if (seen == app)
			return;
		if (seen == NULL)
			g_ptr_array_remove_index_fast (entry->seen, i--);
	}
	ref = g_new0 (GWeakRef, 1);
	g_weak_ref_init (ref, app);
	g_ptr_array_add (entry->seen, ref);
}
#endif

/* How to load the result of a watched query (ARCHITECTURE.md, 9.5): it
 * holds functions and objects, so it is not in the state. */
typedef struct {
	GsAppQuery		*query;		/* (owned) */
	GsPluginListAppsFlags	 flags;
	GsAppListSortFunc	 presort_func;
	gpointer		 presort_data;
	guint			 n_watchers;	/* gs_store_watch_query() calls not unwatched */
} QuerySpec;

static void
query_spec_free (QuerySpec *spec)
{
	g_object_unref (spec->query);
	g_free (spec);
}

/* How to load a view's watched load (gs_store_add_load()): it holds a
 * function, so it is not in the state. */
typedef struct {
	GsSourceChanged	 deps;
	GsStoreLoadFunc	 func;
	gpointer	 user_data;
} LoadEntry;

/* A live handle: the table of handles holds these, not the handles, and a
 * handle's weak reference removes its entry when the last widget drops it. */
typedef struct {
	GsStore		*store;		/* (unowned) */
	GRefString	*key;		/* (unowned), the table's key */
	GsAppHandle	*handle;	/* (unowned) */
} HandleEntry;

/* The inbox's source: ready as soon as something was posted, it hands the
 * batch to the scheduler on the main thread. */
typedef struct {
	GSource		 parent;
	GsStore		*store;  /* (unowned) */
} InboxSource;

struct _GsStore {
	GObject			 parent_instance;

	GsState			*state;		/* (owned), main thread only */
	GsPatch			*patch;		/* (owned), main thread only */

	GMutex			 mutex;		/* protects the fields below */
	GQueue			 inbox;		/* (element-type GsMsg) (owned) */
	gboolean		 scheduled;	/* flush requested since the last one */
	GHashTable		*sources;	/* (owned) utf8 name → GsSourceId */
	GArray			*gens;		/* (owned) (element-type GsGens), as of the last commit */
	GHashTable		*objects;	/* (owned) GRefString key → (owned) ObjectEntry */
	GHashTable		*object_keys;	/* (owned) GsApp → (owned) GRefString, the key each
						 * object was last noted under, while the entry of
						 * that key holds it (note_object_locked()) */
	GHashTable		*moved;		/* (owned) (element-type GRefString) keys a move
						 * was posted from and not forgotten since */
	guint64			 n_drains;	/* inboxes drained by gs_store_flush() */

	GHashTable		*result_keys;	/* (owned) GRefString query → (owned) GPtrArray, the keys
						 * each result set may list as of the last commit
						 * (gs_result_set_get_candidates()), main thread only */
	GHashTable		*result_refs;	/* (owned) GRefString key → count of the result sets
						 * naming it, main thread only */
	GHashTable		*unreferenced;	/* (owned) (element-type GRefString) keys which lost
						 * their last result set or handle, or left a job,
						 * to prune, main thread only */

	GHashTable		*handles;	/* (owned) GRefString key → (owned) HandleEntry, main thread only */
	GHashTable		*specs;		/* (owned) utf8 query key → (owned) QuerySpec, main thread only */

	GSource			*inbox_source;	/* (owned) */
	GsStoreScheduleFunc	 schedule_func;
	gpointer		 schedule_data;
	GDestroyNotify		 schedule_data_free;

	GHashTable		*loads;		/* (owned) utf8 key → (owned) LoadEntry, main thread only */
};

enum {
	SIGNAL_COMMITTED,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

G_DEFINE_TYPE (GsStore, gs_store, G_TYPE_OBJECT)

static gboolean
inbox_dispatch (GSource     *source,
		GSourceFunc  callback,
		gpointer     user_data)
{
	GsStore *self = ((InboxSource *) source)->store;

	g_source_set_ready_time (source, -1);
	if (self->schedule_func != NULL)
		self->schedule_func (self, self->schedule_data);
	else
		gs_store_flush (self);
	return G_SOURCE_CONTINUE;
}

static GSourceFuncs inbox_source_funcs = {
	.dispatch = inbox_dispatch,
};

static void
gs_store_dispose (GObject *object)
{
	GsStore *self = GS_STORE (object);

	if (self->inbox_source != NULL) {
		g_source_destroy (self->inbox_source);
		g_clear_pointer (&self->inbox_source, g_source_unref);
	}
	if (self->schedule_data_free != NULL)
		g_clear_pointer (&self->schedule_data, self->schedule_data_free);

	G_OBJECT_CLASS (gs_store_parent_class)->dispose (object);
}

static void
handle_gone_cb (gpointer  user_data,
		GObject  *where_the_object_was)
{
	HandleEntry *entry = user_data;
	GsStore *self = entry->store;

	/* the next flush drops its object if nothing else names it */
	if (!g_hash_table_contains (self->result_refs, entry->key))
		g_hash_table_add (self->unreferenced, g_ref_string_acquire (entry->key));
	g_hash_table_remove (self->handles, entry->key);
}

static void
gs_store_finalize (GObject *object)
{
	GsStore *self = GS_STORE (object);
	GHashTableIter iter;
	gpointer value;

	/* handles outliving the store keep their last values */
	g_hash_table_iter_init (&iter, self->handles);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		HandleEntry *entry = value;

		g_object_weak_unref (G_OBJECT (entry->handle), handle_gone_cb, entry);
	}
	g_hash_table_unref (self->handles);
	g_hash_table_unref (self->specs);
	g_hash_table_unref (self->result_keys);
	g_hash_table_unref (self->result_refs);
	g_hash_table_unref (self->unreferenced);

	g_queue_clear_full (&self->inbox, (GDestroyNotify) gs_msg_unref);
	g_hash_table_unref (self->sources);
	g_array_unref (self->gens);
	g_hash_table_unref (self->objects);
	g_hash_table_unref (self->object_keys);
	g_hash_table_unref (self->moved);
	gs_patch_free (self->patch);
	gs_state_free (self->state);
	g_hash_table_unref (self->loads);
	g_mutex_clear (&self->mutex);

	G_OBJECT_CLASS (gs_store_parent_class)->finalize (object);
}

static void
gs_store_class_init (GsStoreClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->dispose = gs_store_dispose;
	object_class->finalize = gs_store_finalize;

	/**
	 * GsStore::committed:
	 * @commit: (type gpointer): the #GsCommit
	 *
	 * Emitted on the main thread after every commit, with the messages
	 * reduced, what changed and the commands the reducer asked for. The
	 * handles of the keys the commit changed have been updated before,
	 * and the watched loads the commit asks for have been started.
	 */
	signals[SIGNAL_COMMITTED] =
		g_signal_new ("committed",
			      G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__POINTER,
			      G_TYPE_NONE, 1, G_TYPE_POINTER);
}

static void
gs_store_init (GsStore *self)
{
	self->state = gs_state_new ();
	self->patch = gs_patch_new ();
	g_mutex_init (&self->mutex);
	g_queue_init (&self->inbox);
	self->sources = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	self->gens = g_array_new (FALSE, TRUE, sizeof (GsGens));
	self->objects = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       (GDestroyNotify) g_ref_string_release,
					       (GDestroyNotify) object_entry_free);
	self->object_keys = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL,
						   (GDestroyNotify) g_ref_string_release);
	self->moved = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					     (GDestroyNotify) g_ref_string_release, NULL);
	self->result_keys = g_hash_table_new_full (g_str_hash, g_str_equal,
						   (GDestroyNotify) g_ref_string_release,
						   (GDestroyNotify) g_ptr_array_unref);
	self->result_refs = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						   (GDestroyNotify) g_ref_string_release, NULL);
	self->unreferenced = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						    (GDestroyNotify) g_ref_string_release, NULL);
	self->handles = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       (GDestroyNotify) g_ref_string_release, g_free);
	self->specs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
					     (GDestroyNotify) query_spec_free);

	self->inbox_source = g_source_new (&inbox_source_funcs, sizeof (InboxSource));
	((InboxSource *) self->inbox_source)->store = self;
	g_source_set_name (self->inbox_source, "[gnome-software] store inbox");
	g_source_set_priority (self->inbox_source, G_PRIORITY_DEFAULT);
	g_source_set_ready_time (self->inbox_source, -1);
	g_source_attach (self->inbox_source, g_main_context_default ());

	self->loads = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * gs_store_new:
 *
 * Creates a store on the thread-default main context of the main thread.
 *
 * Returns: (transfer full): a new #GsStore
 */
GsStore *
gs_store_new (void)
{
	return g_object_new (GS_TYPE_STORE, NULL);
}

/**
 * gs_store_register_source:
 * @self: a #GsStore
 * @name: the source's unique name, such as a plugin's
 *
 * Gets the ID of the source called @name, registering it the first time.
 * Safe from any thread. Source IDs start at 1.
 *
 * Returns: the source's ID
 */
GsSourceId
gs_store_register_source (GsStore     *self,
			  const gchar *name)
{
	g_autoptr(GMutexLocker) locker = NULL;
	gpointer id;

	g_return_val_if_fail (GS_IS_STORE (self), 0);
	g_return_val_if_fail (name != NULL, 0);

	locker = g_mutex_locker_new (&self->mutex);
	if (!g_hash_table_lookup_extended (self->sources, name, NULL, &id)) {
		id = GUINT_TO_POINTER (g_hash_table_size (self->sources) + 1);
		g_hash_table_insert (self->sources, g_strdup (name), id);
	}
	return GPOINTER_TO_UINT (id);
}

/**
 * gs_store_post:
 * @self: a #GsStore
 * @msg: (transfer full): a message
 *
 * Posts @msg; it is reduced with the next flush, in the order posted.
 * Safe from any thread.
 */
void
gs_store_post (GsStore *self,
	       GsMsg   *msg)
{
	g_autoptr(GMutexLocker) locker = NULL;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (msg != NULL);

	locker = g_mutex_locker_new (&self->mutex);
	g_queue_push_tail (&self->inbox, msg);
	if (!self->scheduled) {
		self->scheduled = TRUE;
		g_source_set_ready_time (self->inbox_source, 0);
	}
}

/**
 * gs_store_set_scheduler:
 * @self: a #GsStore
 * @func: (nullable): the scheduler, or %NULL to flush at once
 * @user_data: data for @func
 * @user_data_free: (nullable): frees @user_data
 *
 * Sets what decides when the store flushes. Main thread only.
 */
void
gs_store_set_scheduler (GsStore             *self,
			GsStoreScheduleFunc  func,
			gpointer             user_data,
			GDestroyNotify       user_data_free)
{
	g_return_if_fail (GS_IS_STORE (self));

	if (self->schedule_data_free != NULL)
		g_clear_pointer (&self->schedule_data, self->schedule_data_free);
	self->schedule_func = func;
	self->schedule_data = user_data;
	self->schedule_data_free = user_data_free;
}

/* Brings the live handles of the keys @changes names up to date; each
 * notifies what changed in one freeze/thaw pair. */
static void
update_handles (GsStore     *self,
		GsChangeset *changes)
{
	if (g_hash_table_size (self->handles) == 0)
		return;

	for (guint i = 0; i < changes->keys->len; i++) {
		GRefString *key = g_ptr_array_index (changes->keys, i);
		HandleEntry *entry = g_hash_table_lookup (self->handles, key);
		const GsOpState *op = NULL;
		const GsJobRecord *job;
		g_autoptr(GsAppHandle) handle = NULL;

		if (entry == NULL)
			continue;
		/* a notify handler may drop the last other reference */
		handle = g_object_ref (entry->handle);
		job = gs_state_lookup_job_for_key (self->state, key, &op);
		g_object_freeze_notify (G_OBJECT (handle));
		gs_app_handle_update (handle, gs_state_lookup_record (self->state, key), job, op);
		gs_app_handle_set_need (handle, gs_state_lookup_need (self->state, key));
		g_object_thaw_notify (G_OBJECT (handle));
	}

	/* after the records: a widget following a move takes the handle of
	 * the new key, which is up to date then */
	for (guint i = 0; i < changes->moved->len; i++) {
		GRefString *key = g_ptr_array_index (changes->moved, i);
		HandleEntry *entry = g_hash_table_lookup (self->handles, key);
		g_autoptr(GsAppHandle) handle = NULL;

		if (entry == NULL)
			continue;
		handle = g_object_ref (entry->handle);
		gs_app_handle_set_moved_to (handle, gs_state_lookup_forward (self->state, key));
	}
}

/* Drops the specs of the queries no view watches any more, once the state
 * says so too: a command reduced before the last unwatch still runs. */
static void
drop_unwatched_specs (GsStore *self)
{
	GHashTableIter iter;
	gpointer key, value;

	g_hash_table_iter_init (&iter, self->specs);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		const QuerySpec *spec = value;
		const GsResultSet *result;

		if (spec->n_watchers > 0)
			continue;
		result = gs_state_lookup_result (self->state, key);
		if (result == NULL || gs_result_set_get_n_watchers (result) == 0)
			g_hash_table_iter_remove (&iter);
	}
}

/* Counts the result sets naming each key of @keys. */
static void
ref_result_keys (GsStore   *self,
		 GPtrArray *keys)
{
	for (guint i = 0; i < keys->len; i++) {
		GRefString *key = g_ptr_array_index (keys, i);
		guint n = GPOINTER_TO_UINT (g_hash_table_lookup (self->result_refs, key));

		g_hash_table_insert (self->result_refs, g_ref_string_acquire (key), GUINT_TO_POINTER (n + 1));
	}
}

/* Uncounts @keys; a key no result set names any more may be pruned. */
static void
unref_result_keys (GsStore   *self,
		   GPtrArray *keys)
{
	for (guint i = 0; i < keys->len; i++) {
		GRefString *key = g_ptr_array_index (keys, i);
		guint n = GPOINTER_TO_UINT (g_hash_table_lookup (self->result_refs, key));

		g_assert (n > 0);
		if (n > 1) {
			g_hash_table_insert (self->result_refs, g_ref_string_acquire (key), GUINT_TO_POINTER (n - 1));
			continue;
		}
		g_hash_table_add (self->unreferenced, g_ref_string_acquire (key));
		g_hash_table_remove (self->result_refs, key);
	}
}

/* Follows the keys of the result sets @changes replaced or removed. The
 * keys of a result set are never modified, so the same array means the
 * same keys, as after a watch or an unwatch. */
static void
update_result_refs (GsStore     *self,
		    GsChangeset *changes)
{
	for (guint i = 0; i < changes->requests->len; i++) {
		const GsRequestId *id = &g_array_index (changes->requests, GsRequestId, i);
		const GsResultSet *result;
		GPtrArray *keys;
		g_autoptr(GRefString) old_query = NULL;
		g_autoptr(GPtrArray) old = NULL;

		if (id->kind != GS_REQUEST_QUERY)
			continue;
		result = gs_state_lookup_result (self->state, id->key);
		keys = (result != NULL) ? gs_result_set_get_candidates (result) : NULL;
		if (g_hash_table_lookup (self->result_keys, id->key) == keys)
			continue;
		g_hash_table_steal_extended (self->result_keys, id->key,
					     (gpointer *) &old_query, (gpointer *) &old);
		if (keys != NULL) {
			ref_result_keys (self, keys);
			g_hash_table_insert (self->result_keys, g_ref_string_acquire (id->key), g_ptr_array_ref (keys));
		}
		if (old != NULL)
			unref_result_keys (self, old);
	}

	/* a job which ended no longer needs the objects of its keys */
	if (changes->job_kinds == 0)
		return;
	for (guint i = 0; i < changes->keys->len; i++) {
		GRefString *key = g_ptr_array_index (changes->keys, i);

		if (!g_hash_table_contains (self->result_refs, key))
			g_hash_table_add (self->unreferenced, g_ref_string_acquire (key));
	}
}

/* Forgets that @app was last noted under @key, if it was: the entry of
 * @key no longer holds it. Called with the store's lock held. */
static void
forget_object_key_locked (GsStore    *self,
			  GsApp      *app,
			  GRefString *key)
{
	if (g_hash_table_lookup (self->object_keys, app) == key)
		g_hash_table_remove (self->object_keys, app);
}

static void
add_job_keys_cb (gpointer key,
		 gpointer value,
		 gpointer user_data)
{
	const GsJobRecord *job = value;
	GHashTable *keys = user_data;

	for (guint i = 0; i < job->keys->len; i++)
		g_hash_table_add (keys, g_ptr_array_index (job->keys, i));
}

/* Drops the objects of the keys nothing names any more: no result set in
 * the state, no live handle and no job, queued, waiting or running. Runs
 * after #GsStore::committed, whose handlers dispatched the commit's jobs
 * and lookups on the objects already. Main thread only.
 *
 * Whoever notes an object posts what names its key, a result or an
 * intent, before the main loop flushes again; the object of a key noted
 * since the drain before this one waits for a later flush, for a job
 * which ends on another thread. */
static void
prune_objects (GsStore *self)
{
	g_autoptr(GHashTable) job_keys = NULL;
	g_autoptr(GPtrArray) dropped = NULL;
	g_autoptr(GPtrArray) forgotten = NULL;
	GHashTableIter iter;
	gpointer key;

	if (g_hash_table_size (self->unreferenced) == 0)
		return;

	/* the keys whose move to forget, posted after the lock */
	forgotten = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

	/* freed after the lock: the last reference to an app goes with them */
	dropped = g_ptr_array_new_with_free_func ((GDestroyNotify) object_entry_free);

	job_keys = g_hash_table_new (g_direct_hash, g_direct_equal);
	gs_state_foreach_job (self->state, add_job_keys_cb, job_keys);

	g_mutex_lock (&self->mutex);
	g_hash_table_iter_init (&iter, self->unreferenced);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		ObjectEntry *entry;

		/* named again: it is a candidate once it loses that, too */
		if (g_hash_table_contains (self->result_refs, key) ||
		    g_hash_table_contains (self->handles, key) ||
		    g_hash_table_contains (job_keys, key)) {
			g_hash_table_iter_remove (&iter);
			continue;
		}
		entry = g_hash_table_lookup (self->objects, key);
		if (entry != NULL && entry->noted_drain + 1 >= self->n_drains)
			continue;
		if (entry != NULL) {
			gpointer table_key;

			g_hash_table_steal_extended (self->objects, key, &table_key, NULL);
			g_ref_string_release (table_key);
			if (entry->last != NULL)
				forget_object_key_locked (self, entry->last, key);
			g_ptr_array_add (dropped, entry);
		}
		/* nothing reads the move of the key any more */
		if (g_hash_table_remove (self->moved, key))
			g_ptr_array_add (forgotten, g_ref_string_acquire (key));
		g_hash_table_iter_remove (&iter);
	}
	g_mutex_unlock (&self->mutex);

	for (guint i = 0; i < forgotten->len; i++)
		gs_store_post (self, gs_msg_new_key_moved (g_ptr_array_index (forgotten, i), NULL));
}

/* Starts the loads of views' watched loads @commands ask for; a load whose
 * view is gone ends at once. */
static void
run_loads (GsStore   *self,
	   GPtrArray *commands)
{
	for (guint i = 0; i < commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commands, i);
		const LoadEntry *entry;

		if (command->type != GS_COMMAND_RUN_LOAD)
			continue;
		/* a load before it may have removed it */
		entry = g_hash_table_lookup (self->loads, command->load);
		if (entry == NULL) {
			gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_END, command->load, 0, NULL, FALSE));
			continue;
		}
		entry->func (self, command->load, entry->user_data);
	}
}

/**
 * gs_store_flush:
 * @self: a #GsStore
 *
 * Reduces everything posted since the last flush as one batch, commits it,
 * starts the watched loads it asks for and emits #GsStore::committed. Does
 * nothing if nothing was posted. Main thread only.
 */
void
gs_store_flush (GsStore *self)
{
	g_autoptr(GPtrArray) msgs = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_msg_unref);
	g_autoptr(GsChangeset) changes = NULL;
	GsCommit commit;

	g_return_if_fail (GS_IS_STORE (self));
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	g_mutex_lock (&self->mutex);
	while (!g_queue_is_empty (&self->inbox))
		g_ptr_array_add (msgs, g_queue_pop_head (&self->inbox));
	self->scheduled = FALSE;
	if (msgs->len > 0)
		self->n_drains++;
	g_mutex_unlock (&self->mutex);

	if (msgs->len == 0)
		return;

	for (guint i = 0; i < msgs->len; i++)
		gs_reduce (self->state, g_ptr_array_index (msgs, i), self->patch);
	changes = gs_state_apply (self->state, self->patch);
	if (changes->sources->len > 0) {
		g_mutex_lock (&self->mutex);
		g_clear_pointer (&self->gens, g_array_unref);
		self->gens = gs_state_dup_gens (self->state);
		g_mutex_unlock (&self->mutex);
	}

	update_handles (self, changes);
	update_result_refs (self, changes);

	commit.msgs = msgs;
	commit.changes = changes;
	commit.commands = gs_patch_get_commands (self->patch);
	/* the watched loads first: a view's load, as the overview's
	 * categories, dispatches its jobs ahead of the list jobs the
	 * handlers of #GsStore::committed dispatch for the same commit,
	 * which would otherwise queue before them on the plugins' worker
	 * threads. The state is committed already, so a load reads what
	 * the handlers do. */
	run_loads (self, commit.commands);
	g_signal_emit (self, signals[SIGNAL_COMMITTED], 0, &commit);

	/* the commands have been handed out */
	g_ptr_array_set_size (gs_patch_get_commands (self->patch), 0);

	drop_unwatched_specs (self);
	prune_objects (self);
}

/**
 * gs_store_get_handle:
 * @self: a #GsStore
 * @key: a key
 *
 * Gets the handle of @key (ARCHITECTURE.md, 9.3), creating it if there is
 * none alive. Every caller gets the same handle while one is alive. A handle
 * of a key the store has no record of yet has no record and the state
 * %GS_APP_STATE_UNKNOWN; it updates when the record arrives. The handle
 * of a key whose object moved says where to (#GsAppHandle:moved-to), but
 * stays the handle of @key. Main thread only.
 *
 * Returns: (transfer full): the handle of @key
 */
GsAppHandle *
gs_store_get_handle (GsStore    *self,
		     GRefString *key)
{
	HandleEntry *entry;
	const GsOpState *op = NULL;
	const GsJobRecord *job;

	g_return_val_if_fail (GS_IS_STORE (self), NULL);
	g_return_val_if_fail (key != NULL, NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	entry = g_hash_table_lookup (self->handles, key);
	if (entry != NULL)
		return g_object_ref (entry->handle);

	job = gs_state_lookup_job_for_key (self->state, key, &op);
	entry = g_new0 (HandleEntry, 1);
	entry->store = self;
	entry->key = g_ref_string_acquire (key);
	entry->handle = gs_app_handle_new (key, gs_state_lookup_record (self->state, key), job, op);
	gs_app_handle_set_moved_to (entry->handle, gs_state_lookup_forward (self->state, key));
	gs_app_handle_set_need (entry->handle, gs_state_lookup_need (self->state, key));
	g_hash_table_insert (self->handles, entry->key, entry);
	g_object_weak_ref (G_OBJECT (entry->handle), handle_gone_cb, entry);
	return entry->handle;
}

/**
 * gs_store_need:
 * @self: a #GsStore
 * @key: the app a view shows
 * @flags: the fields the view needs
 * @lookup_state: whether the view needs a looked-up state (ARCHITECTURE.md, 7.2)
 * @priority: how urgently
 *
 * Posts what a view needs of @key (ARCHITECTURE.md, 6.6). The reducer
 * drops the need if the record already has it at the source's current
 * generations, or if a refine asked for at those generations covers it;
 * otherwise it asks for a %GS_COMMAND_REFINE. A need is never released:
 * a refine asked for finishes, and its facts land in the store. Main
 * thread only.
 */
void
gs_store_need (GsStore                    *self,
	       GRefString                 *key,
	       GsPluginRefineRequireFlags  flags,
	       gboolean                    lookup_state,
	       GsNeedPriority              priority)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_need (key, flags, lookup_state, priority));
}

/**
 * gs_store_watch_need:
 * @self: a #GsStore
 * @key: the app a view shows
 * @flags: the fields the view needs
 * @lookup_state: whether the view needs a looked-up state (ARCHITECTURE.md, 7.2)
 * @priority: how urgently
 *
 * As gs_store_need(), and the store asks for the fields again whenever
 * they go stale, until gs_store_unwatch_need() with the same arguments:
 * when a source's metadata changed, or an operation on @key ended. One
 * refine of them runs at a time; a change while it runs asks for one more
 * once it ended. The status of the fields is on the handle of @key
 * (gs_app_handle_get_need_status()). Every call needs its own unwatch.
 * Main thread only.
 */
void
gs_store_watch_need (GsStore                    *self,
		     GRefString                 *key,
		     GsPluginRefineRequireFlags  flags,
		     gboolean                    lookup_state,
		     GsNeedPriority              priority)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_need_watch (GS_NEED_OP_WATCH, key, flags, lookup_state, priority));
}

/**
 * gs_store_unwatch_need:
 * @self: a #GsStore
 * @key: the app a view showed
 * @flags: the fields gs_store_watch_need() was called with
 * @lookup_state: as for gs_store_watch_need()
 * @priority: as for gs_store_watch_need()
 *
 * The view does not show the fields any more: the store does not ask for
 * them again when they go stale. A refine of them which runs goes on, and
 * what it reads lands in the store. Main thread only.
 */
void
gs_store_unwatch_need (GsStore                    *self,
		       GRefString                 *key,
		       GsPluginRefineRequireFlags  flags,
		       gboolean                    lookup_state,
		       GsNeedPriority              priority)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_need_watch (GS_NEED_OP_UNWATCH, key, flags, lookup_state, priority));
}

/**
 * gs_store_watch_query:
 * @self: a #GsStore
 * @query: the query a view shows the result of
 * @flags: the flags of the list job, besides
 *   %GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE, which @priority decides
 * @presort_func: (nullable) (scope forever): the list job's presort function
 * @presort_data: data for @presort_func
 * @priority: how urgently the view needs the result
 *
 * Watches the result set of @query (ARCHITECTURE.md, 9.5): the store loads
 * it if it has no keys, or keys read before a change, and no load runs,
 * and loads it again whenever a source changes, until
 * gs_store_unwatch_query() is called with the same priority. The view
 * reads the result set under the returned key, and learns of every change
 * to it from #GsStore::committed. %GS_QUERY_PRIORITY_BACKGROUND loads one
 * query at a time, once the foreground settled (gs_state_foreground_busy()):
 * watching and unwatching at once prefetches a result.
 *
 * Every call needs its own gs_store_unwatch_query(). Main thread only.
 *
 * Returns: (transfer full): the key of @query's result set
 */
gchar *
gs_store_watch_query (GsStore               *self,
		      GsAppQuery            *query,
		      GsPluginListAppsFlags  flags,
		      GsAppListSortFunc      presort_func,
		      gpointer               presort_data,
		      GsQueryPriority        priority)
{
	g_autofree gchar *key = NULL;
	QuerySpec *spec;
	gboolean installed;

	g_return_val_if_fail (GS_IS_STORE (self), NULL);
	g_return_val_if_fail (GS_IS_APP_QUERY (query), NULL);
	g_return_val_if_fail (priority < GS_QUERY_PRIORITY_LAST, NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	key = gs_app_query_dup_key (query);
	spec = g_hash_table_lookup (self->specs, key);
	if (spec == NULL) {
		spec = g_new0 (QuerySpec, 1);
		g_hash_table_insert (self->specs, g_strdup (key), spec);
	} else {
		g_object_unref (spec->query);
	}
	/* the latest watcher's query: its functions are the ones alive */
	spec->query = g_object_ref (query);
	spec->flags = flags & ~GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE;
	spec->presort_func = presort_func;
	spec->presort_data = presort_data;
	spec->n_watchers++;

	installed = gs_app_query_get_is_installed (query) == GS_APP_QUERY_TRISTATE_TRUE ||
		    gs_app_query_get_is_for_update (query) == GS_APP_QUERY_TRISTATE_TRUE;
	gs_store_post (self, gs_msg_new_watch (key, installed, priority));
	return g_steal_pointer (&key);
}

/**
 * gs_store_unwatch_query:
 * @self: a #GsStore
 * @key: a key gs_store_watch_query() returned
 * @priority: the priority it was watched with
 *
 * Ends one gs_store_watch_query(). The result set stays, and is what a
 * view which watches it again shows at once. Main thread only.
 */
void
gs_store_unwatch_query (GsStore         *self,
			const gchar     *key,
			GsQueryPriority  priority)
{
	QuerySpec *spec;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	spec = g_hash_table_lookup (self->specs, key);
	g_return_if_fail (spec != NULL && spec->n_watchers > 0);
	spec->n_watchers--;
	gs_store_post (self, gs_msg_new_unwatch (key, priority));
}

/**
 * gs_store_dup_query_spec:
 * @self: a #GsStore
 * @key: the key of a watched query
 * @out_flags: (out): the flags of the list job, without
 *   %GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE
 * @out_presort_func: (out) (nullable): its presort function
 * @out_presort_data: (out): data for it
 *
 * Gets how to load the result of @key, for a %GS_COMMAND_RUN_QUERY. Main
 * thread only.
 *
 * Returns: (transfer full) (nullable): the query, or %NULL if no view has
 *   watched @key since the last commit which unwatched it
 */
GsAppQuery *
gs_store_dup_query_spec (GsStore               *self,
			 const gchar           *key,
			 GsPluginListAppsFlags *out_flags,
			 GsAppListSortFunc     *out_presort_func,
			 gpointer              *out_presort_data)
{
	const QuerySpec *spec;

	g_return_val_if_fail (GS_IS_STORE (self), NULL);
	g_return_val_if_fail (key != NULL, NULL);

	spec = g_hash_table_lookup (self->specs, key);
	if (spec == NULL)
		return NULL;
	*out_flags = spec->flags;
	*out_presort_func = spec->presort_func;
	*out_presort_data = spec->presort_data;
	return g_object_ref (spec->query);
}

/**
 * gs_store_get_state:
 * @self: a #GsStore
 *
 * Main thread only.
 *
 * Returns: (transfer none): the state
 */
const GsState *
gs_store_get_state (GsStore *self)
{
	g_return_val_if_fail (GS_IS_STORE (self), NULL);

	return self->state;
}

/**
 * gs_store_dup_gens:
 * @self: a #GsStore
 *
 * Gets every source's generations as of the last commit, to stamp a job
 * with at its dispatch. Safe from any thread.
 *
 * Returns: (transfer full) (element-type GsGens): the generations, read
 *   with gs_gens_array_get()
 */
GArray *
gs_store_dup_gens (GsStore *self)
{
	g_autoptr(GMutexLocker) locker = NULL;

	g_return_val_if_fail (GS_IS_STORE (self), NULL);

	locker = g_mutex_locker_new (&self->mutex);
	return g_array_copy (self->gens);
}

/**
 * gs_store_handle_item_func:
 * @key: a key of a result set
 * @store: (type GsStore): the store
 *
 * A #GsResultModelItemFunc whose items are the store's handles; pass the
 * store as its data.
 *
 * Returns: (transfer full): the handle for @key
 */
GObject *
gs_store_handle_item_func (GRefString *key,
			   gpointer    store)
{
	return G_OBJECT (gs_store_get_handle (GS_STORE (store), key));
}

static gboolean point_handle (GsStore      *self,
			      GRefString   *key,
			      GsAppHandle **handle,
			      gulong       *notify_id,
			      GCallback     notify_cb,
			      gpointer      user_data);

/**
 * gs_store_bind_handle:
 * @self: (nullable): a #GsStore
 * @app: (nullable): the app a widget shows
 * @handle: (inout) (nullable) (transfer full): the widget's handle
 * @notify_id: (inout): the widget's handler of @handle's #GObject::notify
 * @notify_cb: the handler to connect
 * @user_data: its data
 *
 * Points a widget's handle at the key of @app (ARCHITECTURE.md, 9.3); the
 * key can change while the plugins learn more about the app, such as its
 * origin. The store follows the moves it saw from that key, so a copy of
 * the app which missed them shows the app where it is now; a widget calls
 * this again when its handle notifies #GsAppHandle:moved-to. Without a
 * store or an app, the widget has no handle.
 *
 * Returns: whether the handle changed
 */
gboolean
gs_store_bind_handle (GsStore      *self,
		      GsApp        *app,
		      GsAppHandle **handle,
		      gulong       *notify_id,
		      GCallback     notify_cb,
		      gpointer      user_data)
{
	g_autoptr(GRefString) key = NULL;
	GRefString *resolved = NULL;

	if (self != NULL && app != NULL)
		key = gs_app_key_for_app (app);
	if (key != NULL)
		resolved = gs_state_resolve_key (self->state, key);
	return point_handle (self, resolved, handle, notify_id, notify_cb, user_data);
}

/**
 * gs_store_follow_handle:
 * @self: a #GsStore
 * @handle: (inout) (transfer full): the widget's handle
 * @notify_id: (inout): the widget's handler of @handle's #GObject::notify
 * @notify_cb: the handler to connect
 * @user_data: its data
 *
 * As gs_store_bind_handle(), for a widget with a handle but no app yet:
 * points the handle at the key the object of its key moved to, if it did.
 *
 * Returns: whether the handle changed
 */
gboolean
gs_store_follow_handle (GsStore      *self,
			GsAppHandle **handle,
			gulong       *notify_id,
			GCallback     notify_cb,
			gpointer      user_data)
{
	g_return_val_if_fail (GS_IS_STORE (self), FALSE);
	g_return_val_if_fail (GS_IS_APP_HANDLE (*handle), FALSE);

	return point_handle (self, gs_state_resolve_key (self->state, gs_app_handle_get_key (*handle)),
			     handle, notify_id, notify_cb, user_data);
}

/* Points *@handle at @key, or at none; returns whether it changed. */
static gboolean
point_handle (GsStore      *self,
	      GRefString   *key,
	      GsAppHandle **handle,
	      gulong       *notify_id,
	      GCallback     notify_cb,
	      gpointer      user_data)
{
	if (*handle != NULL && key != NULL && gs_app_handle_get_key (*handle) == key)
		return FALSE;
	if (*handle == NULL && key == NULL)
		return FALSE;

	if (*handle != NULL) {
		g_clear_signal_handler (notify_id, *handle);
		g_clear_object (handle);
	}
	if (key == NULL)
		return TRUE;

	*handle = gs_store_get_handle (self, key);
	*notify_id = g_signal_connect (*handle, "notify", notify_cb, user_data);
	return TRUE;
}

/**
 * gs_store_note_object:
 * @self: a #GsStore
 * @key: the key of @app
 * @app: an object a plugin returned for @key
 *
 * Records @app as the object to run the next job for @key on, and, in a
 * build with the UI trace, counts it among the objects seen for @key. The
 * store keeps it while a result set, a handle or a job names @key, so post
 * what names @key right after (prune_objects()).
 *
 * If the store holds @app under another key, the app moved: the plugins
 * learnt more about it, such as its origin. The store posts the move
 * (%GS_MSG_KEY_MOVED), and the handle of the old key follows it. Safe from
 * any thread.
 */
static ObjectEntry *
note_object_locked (GsStore     *self,
		    GRefString  *key,
		    GsApp       *app,
		    gboolean     may_move,
		    GRefString **out_moved_from)
{
	ObjectEntry *entry = g_hash_table_lookup (self->objects, key);
	GRefString *old_key;

	if (entry == NULL) {
		entry = g_new0 (ObjectEntry, 1);
#ifdef ENABLE_UI_TRACE
		entry->seen = g_ptr_array_new_with_free_func ((GDestroyNotify) weak_ref_free);
#endif
		g_hash_table_insert (self->objects, g_ref_string_acquire (key), entry);
	}
	if (entry->last != app) {
		if (entry->last != NULL)
			forget_object_key_locked (self, entry->last, key);
		g_set_object (&entry->last, app);
		entry->has_meta = FALSE;
	}
	entry->noted_drain = self->n_drains;
#ifdef ENABLE_UI_TRACE
	object_entry_add_seen (entry, app);
#endif

	/* the entry of @key holds @app now, so the table may name @key for it */
	old_key = g_hash_table_lookup (self->object_keys, app);
	if (old_key == key)
		return entry;
	if (old_key != NULL && may_move) {
		g_hash_table_add (self->moved, g_ref_string_acquire (old_key));
		*out_moved_from = g_ref_string_acquire (old_key);
	}
	g_hash_table_insert (self->object_keys, app, g_ref_string_acquire (key));
	return entry;
}

void
gs_store_note_object (GsStore    *self,
		      GRefString *key,
		      GsApp      *app)
{
	g_autoptr(GRefString) moved_from = NULL;
	gboolean may_move;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (GS_IS_APP (app));

	/* only the key the app has is one it moved to: a caller may note it
	 * under a key it had when the caller looked, as the offline queue
	 * does. Read before taking the store's lock, so no app is read
	 * under it. */
	may_move = g_strcmp0 (gs_app_get_unique_id (app), key) == 0;

	g_mutex_lock (&self->mutex);
	note_object_locked (self, key, app, may_move, &moved_from);
	g_mutex_unlock (&self->mutex);

	if (moved_from != NULL)
		gs_store_post (self, gs_msg_new_key_moved (moved_from, key));
}

/**
 * gs_store_note_facts:
 * @self: a #GsStore
 * @app: the object a plugin returned
 * @facts: the facts about to be posted, snapshotted from @app
 *
 * As gs_store_note_object(), and remembers which metadata @facts send from
 * @app, for gs_store_has_meta_from(). Safe from any thread.
 */
void
gs_store_note_facts (GsStore          *self,
		     GsApp            *app,
		     const GsAppFacts *facts)
{
	g_autoptr(GRefString) moved_from = NULL;
	ObjectEntry *entry;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (GS_IS_APP (app));
	g_return_if_fail (facts != NULL);

	g_mutex_lock (&self->mutex);
	/* the facts' key was snapshotted from @app: it is the one @app has */
	entry = note_object_locked (self, facts->key, app, TRUE, &moved_from);
	if (facts->meta != NULL) {
		if (!entry->has_meta || entry->meta_gen != facts->meta->gen) {
			entry->has_meta = TRUE;
			entry->meta_gen = facts->meta->gen;
			entry->meta_have = 0;
		}
		entry->meta_have |= facts->have;
		entry->meta_quirk = facts->meta->quirk;
		entry->meta_release_date = facts->meta->release_date;
		entry->meta_special_kind = facts->meta->special_kind;
	}
	g_mutex_unlock (&self->mutex);

	/* before the facts, so the move and the record of the new key
	 * usually land in the same commit */
	if (moved_from != NULL)
		gs_store_post (self, gs_msg_new_key_moved (moved_from, facts->key));
}

/**
 * gs_store_has_meta_from:
 * @self: a #GsStore
 * @key: the key of @app
 * @app: an object a plugin returned for @key
 * @meta_gen: the metadata generation a job read @app at
 * @have: the fields the job asked for
 *
 * Whether facts with the metadata of @app, read at @meta_gen with at least
 * @have, were posted already, and @app is still the object of @key, with
 * the quirks, release date and special kind it had then: a job which
 * returns the same object again then only needs to send its install part.
 * Safe from any thread.
 *
 * Returns: %TRUE if the metadata part of @app need not be sent again
 */
gboolean
gs_store_has_meta_from (GsStore                    *self,
			GRefString                 *key,
			GsApp                      *app,
			guint32                     meta_gen,
			GsPluginRefineRequireFlags  have)
{
	g_autoptr(GMutexLocker) locker = NULL;
	ObjectEntry *entry;
	guint64 quirk;
	guint64 release_date;
	GsAppSpecialKind special_kind;

	g_return_val_if_fail (GS_IS_STORE (self), FALSE);
	g_return_val_if_fail (GS_IS_APP (app), FALSE);

	/* read before taking the store's lock, so no app is read under it */
	quirk = gs_app_get_quirks (app);
	release_date = gs_app_get_release_date (app);
	special_kind = gs_app_get_special_kind (app);

	locker = g_mutex_locker_new (&self->mutex);
	entry = g_hash_table_lookup (self->objects, key);
	return entry != NULL &&
	       entry->last == app &&
	       entry->has_meta &&
	       entry->meta_gen == meta_gen &&
	       (have & ~entry->meta_have) == 0 &&
	       entry->meta_quirk == quirk &&
	       entry->meta_release_date == release_date &&
	       entry->meta_special_kind == special_kind;
}

/**
 * gs_store_dup_object:
 * @self: a #GsStore
 * @key: a key
 *
 * Safe from any thread.
 *
 * Returns: (transfer full) (nullable): the object a plugin last returned
 *   for @key, if a result set, a live handle or a job still names @key
 */
GsApp *
gs_store_dup_object (GsStore    *self,
		     GRefString *key)
{
	g_autoptr(GMutexLocker) locker = NULL;
	ObjectEntry *entry;

	g_return_val_if_fail (GS_IS_STORE (self), NULL);

	locker = g_mutex_locker_new (&self->mutex);
	entry = g_hash_table_lookup (self->objects, key);
	return (entry != NULL && entry->last != NULL) ? g_object_ref (entry->last) : NULL;
}

/* Counts @app, if alive, and whether its state differs from @record's
 * presence (transient and unknown states do not count). */
static void
count_object (GsApp             *app,
	      const GsAppRecord *record,
	      guint             *n,
	      gboolean          *differ)
{
	GsAppState state;

	if (app == NULL)
		return;
	(*n)++;
	state = gs_app_get_state (app);
	if (record != NULL && record->install != NULL &&
	    gs_app_state_is_presence (state) && state != record->install->presence)
		*differ = TRUE;
}

/**
 * gs_store_count_objects:
 * @self: a #GsStore
 * @key: a key
 * @record: (nullable): the key's record
 * @out_differ: (out): whether an object's state differs from the record's
 *   presence (transient and unknown states do not count)
 *
 * Audit 01's A0 metric: how many distinct objects the plugins returned
 * for @key are alive, and whether they disagree with the store. Only a
 * build with the UI trace keeps every object seen; any other counts the
 * last one only.
 *
 * Returns: the number of objects alive
 */
guint
gs_store_count_objects (GsStore           *self,
			GRefString        *key,
			const GsAppRecord *record,
			gboolean          *out_differ)
{
	g_autoptr(GMutexLocker) locker = NULL;
	ObjectEntry *entry;
	guint n = 0;

	g_return_val_if_fail (GS_IS_STORE (self), 0);
	g_return_val_if_fail (out_differ != NULL, 0);

	*out_differ = FALSE;
	locker = g_mutex_locker_new (&self->mutex);
	entry = g_hash_table_lookup (self->objects, key);
	if (entry == NULL)
		return 0;

#ifdef ENABLE_UI_TRACE
	for (guint i = 0; i < entry->seen->len; i++) {
		g_autoptr(GsApp) app = g_weak_ref_get (g_ptr_array_index (entry->seen, i));

		count_object (app, record, &n, out_differ);
	}
#else
	count_object (entry->last, record, &n, out_differ);
#endif
	return n;
}

/**
 * gs_store_add_load:
 * @self: a #GsStore
 * @key: a key for the load, unique among the views alive
 * @deps: the generations of the sources what it loads reads
 * @func: (scope forever): starts a load
 * @user_data: data for @func, which must stay alive until
 *   gs_store_remove_load()
 *
 * Adds a view's watched load (#GsLoad): something the view loads itself
 * which is not the result of a list-apps query. The store calls @func
 * while the view watches it (gs_store_watch_load()) and it is stale: it
 * never loaded, a generation of @deps passed the one its last load started
 * at, or it was invalidated. One load runs at a time; a change during it
 * loads it once more after it ended, however many changes there were.
 * The view keeps what it loaded, and ends every load @func started with
 * gs_store_end_load(). Main thread only.
 */
void
gs_store_add_load (GsStore          *self,
		   const gchar      *key,
		   GsSourceChanged   deps,
		   GsStoreLoadFunc   func,
		   gpointer          user_data)
{
	LoadEntry *entry;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_return_if_fail (func != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	entry = g_new0 (LoadEntry, 1);
	entry->deps = deps;
	entry->func = func;
	entry->user_data = user_data;
	g_hash_table_replace (self->loads, g_strdup (key), entry);
}

/**
 * gs_store_remove_load:
 * @self: a #GsStore
 * @key: a key gs_store_add_load() added
 *
 * Removes a view's watched load: the store calls its function no more,
 * and forgets when it loaded it. Main thread only.
 */
void
gs_store_remove_load (GsStore     *self,
		      const gchar *key)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	g_hash_table_remove (self->loads, key);
	gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_REMOVE, key, 0, NULL, FALSE));
}

/**
 * gs_store_watch_load:
 * @self: a #GsStore
 * @key: a key gs_store_add_load() added
 * @subject: (nullable): an app whose operations change what the load
 *   reads, as the app a page shows
 *
 * The view shows the load: the store starts it whenever it is stale and
 * none runs, until gs_store_unwatch_load(). A load has one view, so a
 * second call only replaces @subject. Main thread only.
 */
void
gs_store_watch_load (GsStore     *self,
		     const gchar *key,
		     GRefString  *subject)
{
	const LoadEntry *entry;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	entry = g_hash_table_lookup (self->loads, key);
	g_return_if_fail (entry != NULL);
	gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_WATCH, key, entry->deps, subject, FALSE));
}

/**
 * gs_store_unwatch_load:
 * @self: a #GsStore
 * @key: a key gs_store_add_load() added
 *
 * The view does not show the load any more, or cannot load it now: the
 * store starts no load of it until it is watched again, and then only if
 * it is stale by then. A load which runs goes on. Main thread only.
 */
void
gs_store_unwatch_load (GsStore     *self,
		       const gchar *key)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_UNWATCH, key, 0, NULL, FALSE));
}

/**
 * gs_store_invalidate_load:
 * @self: a #GsStore
 * @key: a key gs_store_add_load() added
 * @unwatched: whether to load it even if the view does not watch it
 *
 * What the load reads changed otherwise than by a generation, as the
 * filters the view applies: it is stale, and loaded again now, or once
 * the load which runs ended. Main thread only.
 */
void
gs_store_invalidate_load (GsStore     *self,
			  const gchar *key,
			  gboolean     unwatched)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_INVALIDATE, key, 0, NULL, unwatched));
}

/**
 * gs_store_begin_load:
 * @self: a #GsStore
 * @key: a key gs_store_add_load() added
 *
 * The view starts a load itself, as for another app it shows: it reads
 * what the sources hold now, and runs until gs_store_end_load(). The
 * view drops the load it started before, if one runs. Main thread only.
 */
void
gs_store_begin_load (GsStore     *self,
		     const gchar *key)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_BEGIN, key, 0, NULL, FALSE));
}

/**
 * gs_store_end_load:
 * @self: a #GsStore
 * @key: a key gs_store_add_load() added
 * @loaded: whether the load read what it loads, even if that failed; not
 *   if the view declined a load the store started, which it unwatches first
 *
 * The load which runs ended. The store starts another if the load is
 * watched and stale: a change arrived while it ran, or it was declined.
 * Main thread only.
 */
void
gs_store_end_load (GsStore     *self,
		   const gchar *key,
		   gboolean     loaded)
{
	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (key != NULL);
	g_assert (g_main_context_is_owner (g_main_context_default ()));

	gs_store_post (self, gs_msg_new_load (GS_LOAD_OP_END, key, 0, NULL, loaded));
}
