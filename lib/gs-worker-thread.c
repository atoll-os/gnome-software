/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2021 Endless OS Foundation LLC
 *
 * Author: Philip Withnall <pwithnall@endlessos.org>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-worker-thread
 * @short_description: A worker thread which executes queued #GTasks until stopped
 *
 * #GsWorkerThread is a thread-safe wrapper around a #GTask queue and a single
 * worker thread which executes tasks on that queue.
 *
 * Tasks can be added to the queue using gs_worker_thread_queue(). The worker
 * thread (which is created when #GsWorkerThread is constructed) will execute
 * them in (priority, queue order) order. Each #GTaskThreadFunc is responsible
 * for calling `g_task_return_*()` on its #GTask to complete that task.
 *
 * The priority passed to gs_worker_thread_queue() will be used to adjust the
 * worker thread’s I/O priority (using `ioprio_set()`) when executing that task.
 *
 * It is intended that gs_worker_thread_queue() is an alternative to using
 * g_task_run_in_thread(). g_task_run_in_thread() queues tasks into a single
 * process-wide thread pool, so they are mixed in with other tasks, and it can
 * become hard to ensure the thread pool isn’t overwhelmed and that tasks are
 * executed in the right order.
 *
 * A #GsWorkerThread created with gs_worker_thread_new_with_lanes() has two
 * lanes, each its own thread and queue: tasks queued at #G_PRIORITY_DEFAULT
 * or a higher priority run in the interactive lane, the others in the
 * background lane. A task cannot be interrupted once it runs, so with one
 * lane an interactive task waits for whatever background task is running,
 * such as a long list or refine; with two it does not. The two lanes run
 * their tasks at the same time, so whatever the tasks share must be
 * thread-safe. gs_worker_thread_is_in_worker_context() is true in either
 * lane. A task which changes an object the other lane's tasks may change
 * too, in steps which only hold together if nothing else changes it in
 * between, claims it first (gs_worker_thread_claim()).
 *
 * The worker thread will continue executing tasks until
 * gs_worker_thread_shutdown_async() is called. This must be called before the
 * final reference to the #GsWorkerThread is dropped.
 *
 * Since: 42
 */

#include "config.h"

#include <glib.h>
#include <glib-object.h>

#include "gs-ioprio.h"
#include "gs-worker-thread.h"

typedef enum {
	GS_WORKER_THREAD_STATE_RUNNING = 0,
	GS_WORKER_THREAD_STATE_SHUTTING_DOWN = 1,
	GS_WORKER_THREAD_STATE_SHUT_DOWN = 2,
} GsWorkerThreadState;

struct _GsWorkerThread
{
	GObject			 parent;

	gchar			*name;  /* (nullable) (owned) */

	GsWorkerThreadState	 worker_state;  /* (atomic) */
	GMainContext		*worker_context;  /* (owned); may be NULL before setup or after shutdown */
	GThread			*worker_thread;  /* (atomic); may be NULL before setup or after shutdown */

	pid_t			 tid;  /* (mutex tid_mutex); will be zero if not known yet */
	GMutex			 tid_mutex;
	GCond			 tid_cond;

	GMutex			 queue_mutex;
	GQueue			 queue;

	/* the lane of the tasks below %G_PRIORITY_DEFAULT; set at construction
	 * and kept until dispose */
	GsWorkerThread		*background;  /* (owned) (nullable) */

	/* the objects claimed by the tasks of either lane */
	GMutex			 claims_mutex;
	GCond			 claims_cond;
	GHashTable		*claims;  /* (owned) (mutex claims_mutex) (element-type gpointer Claim) */
};

/* An object claimed by a thread, @depth times */
typedef struct {
	GThread		*owner;  /* (unowned) */
	guint		 depth;
} Claim;

struct _GsWorkerThreadClaim {
	GsWorkerThread	*worker;  /* (unowned), outlives its tasks */
	gpointer	 object;  /* (unowned), referenced by the claimant */
};

typedef enum {
	PROP_NAME = 1,
} GsWorkerThreadProperty;

static GParamSpec *props[PROP_NAME + 1] = { NULL, };

G_DEFINE_TYPE (GsWorkerThread, gs_worker_thread, G_TYPE_OBJECT)

typedef struct {
	GTaskThreadFunc work_func;
	GTask *task;  /* (owned) */
	gint priority;
} WorkData;

static void
work_data_free (WorkData *data)
{
	g_clear_object (&data->task);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (WorkData, work_data_free)

static void
gs_worker_thread_get_property (GObject    *object,
                               guint       prop_id,
                               GValue     *value,
                               GParamSpec *pspec)
{
	GsWorkerThread *self = GS_WORKER_THREAD (object);

	switch ((GsWorkerThreadProperty) prop_id) {
	case PROP_NAME:
		g_value_set_string (value, self->name);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_worker_thread_set_property (GObject      *object,
                               guint         prop_id,
                               const GValue *value,
                               GParamSpec   *pspec)
{
	GsWorkerThread *self = GS_WORKER_THREAD (object);

	switch ((GsWorkerThreadProperty) prop_id) {
	case PROP_NAME:
		/* Construct only */
		g_assert (self->name == NULL);
		self->name = g_value_dup_string (value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_worker_thread_dispose (GObject *object)
{
	GsWorkerThread *self = GS_WORKER_THREAD (object);

	/* Should have stopped by now. */
	g_assert (self->worker_thread == NULL);

	g_clear_pointer (&self->name, g_free);
	g_clear_pointer (&self->worker_context, g_main_context_unref);
	g_clear_object (&self->background);

	g_mutex_lock (&self->queue_mutex);
	g_queue_clear_full (&self->queue, (GDestroyNotify) work_data_free);
	g_mutex_unlock (&self->queue_mutex);

	G_OBJECT_CLASS (gs_worker_thread_parent_class)->dispose (object);
}

static void
gs_worker_thread_finalize (GObject *object)
{
	GsWorkerThread *self = GS_WORKER_THREAD (object);

	g_mutex_clear (&self->queue_mutex);
	g_mutex_clear (&self->tid_mutex);
	g_cond_clear (&self->tid_cond);
	g_hash_table_unref (self->claims);
	g_mutex_clear (&self->claims_mutex);
	g_cond_clear (&self->claims_cond);

	G_OBJECT_CLASS (gs_worker_thread_parent_class)->finalize (object);
}

static gpointer thread_cb (gpointer data);

static void
gs_worker_thread_constructed (GObject *object)
{
	GsWorkerThread *self = GS_WORKER_THREAD (object);

	G_OBJECT_CLASS (gs_worker_thread_parent_class)->constructed (object);

	/* Start up a worker thread and its #GMainContext. The worker will run
	 * and process events on @worker_context until @worker_state changes
	 * from %GS_WORKER_THREAD_STATE_RUNNING. */
	self->worker_state = GS_WORKER_THREAD_STATE_RUNNING;
	self->worker_context = g_main_context_new ();
	self->worker_thread = g_thread_new (self->name, thread_cb, self);
}

static void
gs_worker_thread_class_init (GsWorkerThreadClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->constructed = gs_worker_thread_constructed;
	object_class->get_property = gs_worker_thread_get_property;
	object_class->set_property = gs_worker_thread_set_property;
	object_class->dispose = gs_worker_thread_dispose;
	object_class->finalize = gs_worker_thread_finalize;

	/**
	 * GsWorkerThread:name: (not nullable):
	 *
	 * Name for the worker thread to use in debug output. This must be set.
	 *
	 * Since: 42
	 */
	props[PROP_NAME] =
		g_param_spec_string ("name",
				     "Name",
				     "Name for the worker thread to use in debug output.",
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (props), props);
}

static void
gs_worker_thread_run_queue (GsWorkerThread *self)
{
	g_mutex_lock (&self->queue_mutex);
	while (!g_queue_is_empty (&self->queue)) {
		g_autoptr(WorkData) data = g_queue_pop_head (&self->queue);
		GTask *task;
		gpointer source_object;
		gpointer task_data;
		GCancellable *cancellable;

		/* thus the other threads can queue more work */
		g_mutex_unlock (&self->queue_mutex);

		task = data->task;
		source_object = g_task_get_source_object (task);
		task_data = g_task_get_task_data (task);
		cancellable = g_task_get_cancellable (task);

		/* Set the I/O priority of the thread to match the priority of the task. */
		gs_ioprio_set (data->priority);

		data->work_func (task, source_object, task_data, cancellable);

		g_mutex_lock (&self->queue_mutex);
	}
	g_mutex_unlock (&self->queue_mutex);
}

static gpointer
thread_cb (gpointer data)
{
	GsWorkerThread *self = GS_WORKER_THREAD (data);
	g_autoptr(GMainContextPusher) pusher = g_main_context_pusher_new (self->worker_context);

	/* Store the thread ID. */
	g_mutex_lock (&self->tid_mutex);
	self->tid = gettid ();
	g_assert (self->tid != 0);
	g_cond_broadcast (&self->tid_cond);
	g_mutex_unlock (&self->tid_mutex);

	/* Run until shut down. */
	while (g_atomic_int_get (&self->worker_state) != GS_WORKER_THREAD_STATE_SHUT_DOWN) {
		g_main_context_iteration (self->worker_context, TRUE);
		gs_worker_thread_run_queue (self);
	}

	return NULL;
}

static void
gs_worker_thread_init (GsWorkerThread *self)
{
	g_mutex_init (&self->queue_mutex);
	g_queue_init (&self->queue);
	g_mutex_init (&self->tid_mutex);
	g_cond_init (&self->tid_cond);
	g_mutex_init (&self->claims_mutex);
	g_cond_init (&self->claims_cond);
	self->claims = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
}

/**
 * gs_worker_thread_new:
 * @name: (not nullable): name for the worker thread
 *
 * Create and start a new #GsWorkerThread.
 *
 * @name will be used to set the thread name and in debug output.
 *
 * Returns: (transfer full): a new #GsWorkerThread
 * Since: 42
 */
GsWorkerThread *
gs_worker_thread_new (const gchar *name)
{
	g_return_val_if_fail (name != NULL, NULL);

	return g_object_new (GS_TYPE_WORKER_THREAD,
			     "name", name,
			     NULL);
}

/**
 * gs_worker_thread_new_with_lanes:
 * @name: (not nullable): name for the worker thread
 *
 * Create and start a new #GsWorkerThread with an interactive and a
 * background lane: tasks queued with gs_worker_thread_queue() at a lower
 * priority than #G_PRIORITY_DEFAULT run in the background lane, the others
 * in the interactive lane, so an interactive task never waits for a
 * background one to finish. Whatever the tasks share must be thread-safe.
 *
 * Returns: (transfer full): a new #GsWorkerThread
 * Since: 52
 */
GsWorkerThread *
gs_worker_thread_new_with_lanes (const gchar *name)
{
	g_autoptr(GsWorkerThread) self = NULL;
	g_autofree gchar *background_name = NULL;

	g_return_val_if_fail (name != NULL, NULL);

	self = gs_worker_thread_new (name);
	background_name = g_strconcat (name, "-bg", NULL);
	self->background = gs_worker_thread_new (background_name);

	return g_steal_pointer (&self);
}

/**
 * gs_worker_thread_update_cpu_priority:
 * @self: a worker thread
 * @system_bus_connection: a connection to the D-Bus system bus
 * @priority: new priority for the worker thread to use, using the
 *   `G_PRIORITY_*` constants; default to `G_PRIORITY_DEFAULT`
 *
 * Sets the CPU priority of the worker thread.
 *
 * This is intended to be used for long-term priority changes (for example, if
 * the main gnome-software window is closed or opened) rather than changing the
 * priority of individual jobs (which can be done using the `priority` argument
 * to [method@Gs.WorkerThread.queue]).
 *
 * Specifically, that argument sets the I/O priority of the worker thread for
 * the duration of that job. This method, however, sets the CPU priority of the
 * worker thread for all jobs until it is next called. This is because setting
 * the CPU priority (several D-Bus calls) is a lot more expensive than setting
 * the I/O priority (one syscall).
 *
 * The background lane of a #GsWorkerThread with lanes always runs at
 * %G_PRIORITY_LOW, so it does not take the CPU from the interactive lane.
 *
 * Since: 50
 */
void
gs_worker_thread_update_cpu_priority (GsWorkerThread  *self,
                                      GDBusConnection *system_bus_connection,
                                      int              priority)
{
	pid_t tid;
	int new_niceness;

	g_return_if_fail (GS_IS_WORKER_THREAD (self));
	g_return_if_fail (G_IS_DBUS_CONNECTION (system_bus_connection));

	/* Can’t do anything if the thread is shutting down. */
	if (g_atomic_int_get (&self->worker_state) != GS_WORKER_THREAD_STATE_RUNNING)
		return;

	/* If the thread hasn’t started yet, it will start shortly (as it’s
	 * started on construction of the `GsWorkerThread`), so wait until it’s
	 * ready. */
	g_mutex_lock (&self->tid_mutex);
	while (self->tid == 0)
		g_cond_wait (&self->tid_cond, &self->tid_mutex);
	tid = self->tid;
	g_mutex_unlock (&self->tid_mutex);

	/* Simplistic mapping of G_PRIORITY_* to niceness for now. */
	new_niceness = (priority == G_PRIORITY_DEFAULT) ? 0 : 15;

	gs_set_thread_cpu_niceness (system_bus_connection, tid, new_niceness);

	if (self->background != NULL)
		gs_worker_thread_update_cpu_priority (self->background, system_bus_connection, G_PRIORITY_LOW);
}

/* Queues @task in the lane of @self itself, whatever its @priority. */
static void
queue_in_lane (GsWorkerThread  *self,
               gint             priority,
               GTaskThreadFunc  work_func,
               GTask           *task)
{
	g_autoptr(WorkData) data = NULL;
	g_autoptr(GMutexLocker) locker = NULL;
	GList *sibling;

	data = g_new0 (WorkData, 1);
	data->work_func = work_func;
	data->task = g_steal_pointer (&task);
	data->priority = priority;

	locker = g_mutex_locker_new (&self->queue_mutex);

	/* Queue after all tasks of the same or a higher priority, so tasks of
	 * equal priority run in the order they were queued. */
	for (sibling = self->queue.tail;
	     sibling != NULL && ((WorkData *) sibling->data)->priority > priority;
	     sibling = sibling->prev);
	g_queue_insert_after (&self->queue, sibling, g_steal_pointer (&data));
	g_main_context_wakeup (self->worker_context);
}

/**
 * gs_worker_thread_queue:
 * @self: a #GsWorkerThread
 * @priority: (default G_PRIORITY_DEFAULT): priority to queue the task at,
 *   typically #G_PRIORITY_DEFAULT
 * @work_func: (not nullable) (scope async): function to run the task
 * @task: (transfer full) (not nullable): the #GTask containing context data to
 *   pass to @work_func
 *
 * Queue @task to be run in the worker thread at the given @priority.
 *
 * This function takes ownership of @task.
 *
 * @priority sets the order of the task in the queue, and also affects the I/O
 * priority of the worker thread when the task is executed — high priorities
 * result in a high I/O priority, low priorities result in an idle I/O priority,
 * as per `ioprio_set()`. Tasks of the same priority are run in the order they
 * were queued.
 *
 * When the task is run, @work_func will be executed and passed @task and the
 * source object, task data and cancellable set on @task.
 *
 * @work_func is responsible for calling `g_task_return_*()` on @task once the
 * task is complete.
 *
 * If a task is cancelled using its #GCancellable after it’s queued to the
 * #GsWorkerThread, @work_func will still be executed. @work_func is responsible
 * for checking whether the #GCancellable has been cancelled.
 *
 * With lanes (gs_worker_thread_new_with_lanes()), a @priority lower than
 * #G_PRIORITY_DEFAULT queues @task in the background lane.
 *
 * It is an error to call this function after gs_worker_thread_shutdown_async()
 * has called.
 *
 * Since: 42
 */
void
gs_worker_thread_queue (GsWorkerThread  *self,
                        gint             priority,
                        GTaskThreadFunc  work_func,
                        GTask           *task)
{
	g_return_if_fail (GS_IS_WORKER_THREAD (self));
	g_return_if_fail (work_func != NULL);
	g_return_if_fail (G_IS_TASK (task));

	g_assert (g_atomic_int_get (&self->worker_state) == GS_WORKER_THREAD_STATE_RUNNING);

	if (self->background != NULL && priority > G_PRIORITY_DEFAULT) {
		gs_worker_thread_queue (self->background, priority, work_func, task);
		return;
	}

	queue_in_lane (self, priority, work_func, task);
}

/**
 * gs_worker_thread_is_in_worker_context:
 * @self: a #GsWorkerThread
 *
 * Returns whether the calling thread is the worker thread, or with lanes,
 * the thread of either lane.
 *
 * This is intended to be used as a precondition check to ensure that worker
 * code is not accidentally run from the wrong thread.
 *
 * |[
 * static void
 * do_work (MyPlugin *self)
 * {
 *   g_assert (gs_worker_thread_is_in_worker_context (self->worker_thread));
 *
 *   // do some work
 * }
 * ]|
 *
 * Returns: %TRUE if running in the worker context, %FALSE otherwise
 * Since: 42
 */
gboolean
gs_worker_thread_is_in_worker_context (GsWorkerThread *self)
{
	if (g_main_context_is_owner (self->worker_context))
		return TRUE;

	return self->background != NULL &&
	       gs_worker_thread_is_in_worker_context (self->background);
}

/**
 * gs_worker_thread_claim:
 * @self: a #GsWorkerThread
 * @object: (not nullable): the object to claim, referenced by the caller
 *   until the claim is released
 *
 * Claims @object for the calling task, waiting until no task of the other
 * lane has it claimed: with lanes, two tasks may otherwise change the same
 * object at once, such as two refines of one app, which check what the app
 * has and then add to it. A task may claim an object it has claimed
 * already.
 *
 * To never deadlock, a task claims one object at a time, and holds no lock
 * the other lane may wait for while it claims one.
 *
 * Returns: (transfer full): the claim, to release with
 *   gs_worker_thread_claim_release()
 * Since: 52
 */
GsWorkerThreadClaim *
gs_worker_thread_claim (GsWorkerThread *self,
                        gpointer        object)
{
	GThread *thread = g_thread_self ();
	GsWorkerThreadClaim *handle;
	Claim *claim;

	g_return_val_if_fail (GS_IS_WORKER_THREAD (self), NULL);
	g_return_val_if_fail (object != NULL, NULL);

	g_mutex_lock (&self->claims_mutex);
	claim = g_hash_table_lookup (self->claims, object);
	while (claim != NULL && claim->owner != thread) {
		g_cond_wait (&self->claims_cond, &self->claims_mutex);
		claim = g_hash_table_lookup (self->claims, object);
	}
	if (claim == NULL) {
		claim = g_new0 (Claim, 1);
		claim->owner = thread;
		g_hash_table_insert (self->claims, object, claim);
	}
	claim->depth++;
	g_mutex_unlock (&self->claims_mutex);

	handle = g_new0 (GsWorkerThreadClaim, 1);
	handle->worker = self;
	handle->object = object;
	return handle;
}

/**
 * gs_worker_thread_claim_release:
 * @claim: (transfer full): a claim from gs_worker_thread_claim()
 *
 * Releases @claim, on the thread which made it.
 *
 * Since: 52
 */
void
gs_worker_thread_claim_release (GsWorkerThreadClaim *claim)
{
	GsWorkerThread *self;
	Claim *entry;

	g_return_if_fail (claim != NULL);

	self = claim->worker;
	g_mutex_lock (&self->claims_mutex);
	entry = g_hash_table_lookup (self->claims, claim->object);
	if (entry == NULL || entry->owner != g_thread_self ()) {
		g_mutex_unlock (&self->claims_mutex);
		g_free (claim);
		g_return_if_reached ();
	}
	entry->depth--;
	if (entry->depth == 0) {
		g_hash_table_remove (self->claims, claim->object);
		g_cond_broadcast (&self->claims_cond);
	}
	g_mutex_unlock (&self->claims_mutex);
	g_free (claim);
}

static void shutdown_cb (GTask        *task,
                         gpointer      source_object,
                         gpointer      task_data,
                         GCancellable *cancellable);

/* The background lane stopped: stop the interactive lane, which kept
 * running its tasks meanwhile. */
static void
background_shutdown_cb (GObject      *source_object,
                        GAsyncResult *result,
                        gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsWorkerThread *self = g_task_get_source_object (task);
	g_autoptr(GError) local_error = NULL;

	if (!gs_worker_thread_shutdown_finish (GS_WORKER_THREAD (source_object), result, &local_error))
		g_warning ("Failed to stop the background lane of %s: %s", self->name, local_error->message);

	queue_in_lane (self, G_MAXINT  /* lowest priority */,
		       shutdown_cb, g_steal_pointer (&task));
}

/**
 * gs_worker_thread_shutdown_async:
 * @self: a #GsWorkerThread
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: callback for once the asynchronous operation is complete
 * @user_data: data to pass to @callback
 *
 * Shut down the worker thread.
 *
 * The thread will finish processing whatever task it’s currently processing
 * (if any), will return %G_IO_ERROR_CANCELLED for all remaining queued
 * tasks, and will then join the main process.
 *
 * With lanes, the background lane stops first, then the interactive lane.
 *
 * This is a no-op if called subsequently.
 *
 * Since: 42
 */
void
gs_worker_thread_shutdown_async (GsWorkerThread      *self,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;

	g_return_if_fail (GS_IS_WORKER_THREAD (self));
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_worker_thread_shutdown_async);

	/* Already called? */
	if (g_atomic_int_get (&self->worker_state) != GS_WORKER_THREAD_STATE_RUNNING) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	/* Signal the worker thread to stop processing tasks. */
	g_atomic_int_set (&self->worker_state, GS_WORKER_THREAD_STATE_SHUTTING_DOWN);

	if (self->background != NULL) {
		gs_worker_thread_shutdown_async (self->background, NULL,
						 background_shutdown_cb, g_steal_pointer (&task));
		return;
	}

	queue_in_lane (self, G_MAXINT  /* lowest priority */,
		       shutdown_cb, g_steal_pointer (&task));
}

static void
shutdown_cb (GTask        *task,
             gpointer      source_object,
             gpointer      task_data,
             GCancellable *cancellable)
{
	GsWorkerThread *self = GS_WORKER_THREAD (source_object);
	gboolean updated_state;

	updated_state = g_atomic_int_compare_and_exchange (&self->worker_state,
							   GS_WORKER_THREAD_STATE_SHUTTING_DOWN,
							   GS_WORKER_THREAD_STATE_SHUT_DOWN);
	g_assert (updated_state);

	/* Tidy up. We can’t join the thread here as this function is executing
	 * within the thread and that would deadlock. */
	g_clear_pointer (&self->worker_context, g_main_context_unref);

	g_task_return_boolean (task, TRUE);
}

/**
 * gs_worker_thread_shutdown_finish:
 * @self: a #GsWorkerThread
 * @result: a #GAsyncResult
 * @error: return location for a #GError, or %NULL
 *
 * Finish an asynchronous shutdown operation started with
 * gs_worker_thread_shutdown_async();
 *
 * Returns: %TRUE on success, %FALSE otherwise
 * Since: 42
 */
gboolean
gs_worker_thread_shutdown_finish (GsWorkerThread  *self,
                                  GAsyncResult    *result,
                                  GError         **error)
{
	gboolean success;

	g_return_val_if_fail (GS_IS_WORKER_THREAD (self), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (result, gs_worker_thread_shutdown_async), FALSE);
	g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	success = g_task_propagate_boolean (G_TASK (result), error);

	if (success)
		g_thread_join (g_steal_pointer (&self->worker_thread));

	return success;
}
