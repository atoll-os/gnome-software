/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"

typedef struct {
	GMutex mutex;
	GCond cond;
	gboolean blocked;
	GString *order;  /* (owned) */
	guint n_pending;
} OrderData;

static void
block_cb (GTask        *task,
          gpointer      source_object,
          gpointer      task_data,
          GCancellable *cancellable)
{
	OrderData *data = task_data;

	g_mutex_lock (&data->mutex);
	while (data->blocked)
		g_cond_wait (&data->cond, &data->mutex);
	g_mutex_unlock (&data->mutex);

	g_task_return_boolean (task, TRUE);
}

static void
record_cb (GTask        *task,
           gpointer      source_object,
           gpointer      task_data,
           GCancellable *cancellable)
{
	OrderData *data = task_data;

	g_assert_true (gs_worker_thread_is_in_worker_context (GS_WORKER_THREAD (source_object)));

	g_mutex_lock (&data->mutex);
	g_string_append (data->order, g_task_get_name (task));
	g_mutex_unlock (&data->mutex);

	g_task_return_boolean (task, TRUE);
}

static void
task_done_cb (GObject      *source_object,
              GAsyncResult *result,
              gpointer      user_data)
{
	OrderData *data = user_data;

	g_assert_true (g_task_propagate_boolean (G_TASK (result), NULL));
	data->n_pending--;
}

static void
async_result_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GAsyncResult **result_out = user_data;

	*result_out = g_object_ref (result);
}

static void
queue_task (GsWorkerThread  *worker,
            OrderData       *data,
            const gchar     *name,
            gint             priority,
            GTaskThreadFunc  func)
{
	g_autoptr(GTask) task = g_task_new (worker, NULL, task_done_cb, data);

	g_task_set_name (task, name);
	g_task_set_task_data (task, data, NULL);
	data->n_pending++;
	gs_worker_thread_queue (worker, priority, func, g_steal_pointer (&task));
}

static void
test_worker_thread_order (void)
{
	g_autoptr(GsWorkerThread) worker = gs_worker_thread_new ("test-worker");
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) local_error = NULL;
	OrderData data = { 0, };

	g_mutex_init (&data.mutex);
	g_cond_init (&data.cond);
	data.blocked = TRUE;
	data.order = g_string_new (NULL);

	/* hold the worker so the other tasks are queued behind this one */
	queue_task (worker, &data, "", G_PRIORITY_DEFAULT, block_cb);

	queue_task (worker, &data, "a", G_PRIORITY_DEFAULT, record_cb);
	queue_task (worker, &data, "b", G_PRIORITY_DEFAULT, record_cb);
	queue_task (worker, &data, "L", G_PRIORITY_LOW, record_cb);
	queue_task (worker, &data, "c", G_PRIORITY_DEFAULT, record_cb);
	queue_task (worker, &data, "H", G_PRIORITY_HIGH, record_cb);

	g_mutex_lock (&data.mutex);
	data.blocked = FALSE;
	g_cond_signal (&data.cond);
	g_mutex_unlock (&data.mutex);

	while (data.n_pending > 0)
		g_main_context_iteration (NULL, TRUE);

	g_assert_cmpstr (data.order->str, ==, "HabcL");

	gs_worker_thread_shutdown_async (worker, NULL, async_result_cb, &result);
	while (result == NULL)
		g_main_context_iteration (NULL, TRUE);
	g_assert_true (gs_worker_thread_shutdown_finish (worker, result, &local_error));
	g_assert_no_error (local_error);

	g_string_free (data.order, TRUE);
	g_cond_clear (&data.cond);
	g_mutex_clear (&data.mutex);
}

static void
shutdown_worker (GsWorkerThread *worker)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) local_error = NULL;

	gs_worker_thread_shutdown_async (worker, NULL, async_result_cb, &result);
	while (result == NULL)
		g_main_context_iteration (NULL, TRUE);
	g_assert_true (gs_worker_thread_shutdown_finish (worker, result, &local_error));
	g_assert_no_error (local_error);
}

/* An interactive task runs while a background task still runs. */
static void
test_worker_thread_lanes (void)
{
	g_autoptr(GsWorkerThread) worker = gs_worker_thread_new_with_lanes ("test-lanes");
	OrderData data = { 0, };

	g_mutex_init (&data.mutex);
	g_cond_init (&data.cond);
	data.blocked = TRUE;
	data.order = g_string_new (NULL);

	g_assert_false (gs_worker_thread_is_in_worker_context (worker));

	/* hold the background lane */
	queue_task (worker, &data, "", G_PRIORITY_LOW, block_cb);
	queue_task (worker, &data, "L", G_PRIORITY_LOW, record_cb);
	queue_task (worker, &data, "i", G_PRIORITY_DEFAULT, record_cb);

	/* the interactive task ends although the background lane is held */
	while (data.n_pending > 2)
		g_main_context_iteration (NULL, TRUE);
	g_mutex_lock (&data.mutex);
	g_assert_cmpstr (data.order->str, ==, "i");
	data.blocked = FALSE;
	g_cond_signal (&data.cond);
	g_mutex_unlock (&data.mutex);

	while (data.n_pending > 0)
		g_main_context_iteration (NULL, TRUE);
	g_assert_cmpstr (data.order->str, ==, "iL");

	/* shutting down stops both lanes, and joins both threads */
	shutdown_worker (worker);

	g_string_free (data.order, TRUE);
	g_cond_clear (&data.cond);
	g_mutex_clear (&data.mutex);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/worker-thread/order", test_worker_thread_order);
	g_test_add_func ("/worker-thread/lanes", test_worker_thread_lanes);

	return g_test_run ();
}
