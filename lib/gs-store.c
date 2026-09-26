/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-store.h"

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
gs_store_finalize (GObject *object)
{
	GsStore *self = GS_STORE (object);

	g_queue_clear_full (&self->inbox, (GDestroyNotify) gs_msg_unref);
	g_hash_table_unref (self->sources);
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
	 * reduced, what changed and the commands the reducer asked for.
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

	commit.msgs = msgs;
	commit.changes = changes;
	commit.commands = gs_patch_get_commands (self->patch);
	g_signal_emit (self, signals[SIGNAL_COMMITTED], 0, &commit);

	/* the commands have been handed out */
	g_ptr_array_set_size (gs_patch_get_commands (self->patch), 0);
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
