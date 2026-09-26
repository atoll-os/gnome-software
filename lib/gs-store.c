/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-app-handle.h"
#include "gs-store.h"

/* What the plugins returned for a key: the object a job for the key is run
 * on (ARCHITECTURE.md, 7.1), and every object seen, to measure how many
 * there are (audit 01, A0). Views never read these. */
typedef struct {
	GsApp		*last;		/* (owned) */
	GPtrArray	*seen;		/* (owned) (element-type GWeakRef) */
} ObjectEntry;

static void
object_entry_free (ObjectEntry *entry)
{
	g_clear_object (&entry->last);
	g_ptr_array_unref (entry->seen);
	g_free (entry);
}

static void
weak_ref_free (GWeakRef *ref)
{
	g_weak_ref_clear (ref);
	g_free (ref);
}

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

	GHashTable		*handles;	/* (owned) GRefString key → (owned) HandleEntry, main thread only */

	GSource			*inbox_source;	/* (owned) */
	GsStoreScheduleFunc	 schedule_func;
	gpointer		 schedule_data;
	GDestroyNotify		 schedule_data_free;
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

	g_hash_table_remove (entry->store->handles, entry->key);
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

	g_queue_clear_full (&self->inbox, (GDestroyNotify) gs_msg_unref);
	g_hash_table_unref (self->sources);
	g_array_unref (self->gens);
	g_hash_table_unref (self->objects);
	gs_patch_free (self->patch);
	gs_state_free (self->state);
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
	 * handles of the keys the commit changed have been updated before.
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
	self->handles = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       (GDestroyNotify) g_ref_string_release, g_free);

	self->inbox_source = g_source_new (&inbox_source_funcs, sizeof (InboxSource));
	((InboxSource *) self->inbox_source)->store = self;
	g_source_set_name (self->inbox_source, "[gnome-software] store inbox");
	g_source_set_priority (self->inbox_source, G_PRIORITY_DEFAULT);
	g_source_set_ready_time (self->inbox_source, -1);
	g_source_attach (self->inbox_source, g_main_context_default ());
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
		gs_app_handle_update (handle, gs_state_lookup_record (self->state, key), job, op);
	}
}

/**
 * gs_store_flush:
 * @self: a #GsStore
 *
 * Reduces everything posted since the last flush as one batch, commits it
 * and emits #GsStore::committed. Does nothing if nothing was posted. Main
 * thread only.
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

	commit.msgs = msgs;
	commit.changes = changes;
	commit.commands = gs_patch_get_commands (self->patch);
	g_signal_emit (self, signals[SIGNAL_COMMITTED], 0, &commit);

	/* the commands have been handed out */
	g_ptr_array_set_size (gs_patch_get_commands (self->patch), 0);
}

/**
 * gs_store_get_handle:
 * @self: a #GsStore
 * @key: a key
 *
 * Gets the handle of @key (ARCHITECTURE.md, 9.3), creating it if there is
 * none alive. Every caller gets the same handle while one is alive. A handle
 * of a key the store has no record of yet has no record and the state
 * %GS_APP_STATE_UNKNOWN; it updates when the record arrives. Main thread
 * only.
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
 * gs_store_note_object:
 * @self: a #GsStore
 * @key: the key of @app
 * @app: an object a plugin returned for @key
 *
 * Records @app as the object to run the next job for @key on, and counts it
 * among the objects seen for @key. Safe from any thread.
 */
void
gs_store_note_object (GsStore    *self,
		      GRefString *key,
		      GsApp      *app)
{
	g_autoptr(GMutexLocker) locker = NULL;
	ObjectEntry *entry;
	GWeakRef *ref;

	g_return_if_fail (GS_IS_STORE (self));
	g_return_if_fail (GS_IS_APP (app));

	locker = g_mutex_locker_new (&self->mutex);
	entry = g_hash_table_lookup (self->objects, key);
	if (entry == NULL) {
		entry = g_new0 (ObjectEntry, 1);
		entry->seen = g_ptr_array_new_with_free_func ((GDestroyNotify) weak_ref_free);
		g_hash_table_insert (self->objects, g_ref_string_acquire (key), entry);
	}
	if (entry->last != app)
		g_set_object (&entry->last, app);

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

/**
 * gs_store_dup_object:
 * @self: a #GsStore
 * @key: a key
 *
 * Safe from any thread.
 *
 * Returns: (transfer full) (nullable): the object a plugin last returned
 *   for @key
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

/**
 * gs_store_count_objects:
 * @self: a #GsStore
 * @key: a key
 * @record: (nullable): the key's record
 * @out_differ: (out): whether an object's state differs from the record's
 *   presence (transient and unknown states do not count)
 *
 * Audit 01's A0 metric: how many distinct objects the plugins returned
 * for @key are alive, and whether they disagree with the store.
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

	for (guint i = 0; i < entry->seen->len; i++) {
		g_autoptr(GsApp) app = g_weak_ref_get (g_ptr_array_index (entry->seen, i));
		GsAppState state;

		if (app == NULL)
			continue;
		n++;
		state = gs_app_get_state (app);
		if (record != NULL && record->install != NULL &&
		    gs_app_state_is_presence (state) && state != record->install->presence)
			*out_differ = TRUE;
	}
	return n;
}
