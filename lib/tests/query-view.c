/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* The view of one result set (ARCHITECTURE.md, 9.1, 9.5): what it watches,
 * in which order, and what its model and status show. */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-msg.h"
#include "gs-query-view.h"
#include "gs-result-model.h"
#include "gs-store.h"

typedef struct {
	GsStore *store;
	GsSourceId source;
	GPtrArray *msgs;	/* (element-type GsMsg), the WATCH and UNWATCH of the last flush */
	guint n_changed;
	guint n_status;
} Fixture;

static void
schedule_cb (GsStore *store, gpointer user_data)
{
	/* the tests flush themselves */
}

static void
committed_cb (GsStore *store, GsCommit *commit, Fixture *fx)
{
	g_ptr_array_set_size (fx->msgs, 0);
	for (guint i = 0; i < commit->msgs->len; i++) {
		GsMsg *msg = g_ptr_array_index (commit->msgs, i);

		if (msg->type == GS_MSG_WATCH || msg->type == GS_MSG_UNWATCH)
			g_ptr_array_add (fx->msgs, gs_msg_ref (msg));
	}
}

static void
fixture_set_up (Fixture *fx, gconstpointer data)
{
	fx->store = gs_store_new ();
	fx->source = gs_store_register_source (fx->store, "test");
	fx->msgs = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_msg_unref);
	gs_store_set_scheduler (fx->store, schedule_cb, NULL, NULL);
	g_signal_connect (fx->store, "committed", G_CALLBACK (committed_cb), fx);
}

static void
fixture_tear_down (Fixture *fx, gconstpointer data)
{
	g_signal_handlers_disconnect_by_func (fx->store, committed_cb, fx);
	g_ptr_array_unref (fx->msgs);
	g_object_unref (fx->store);
}

static void
flush (Fixture *fx)
{
	g_ptr_array_set_size (fx->msgs, 0);
	gs_store_flush (fx->store);
}

static GsAppQuery *
keywords_query (const gchar *keyword)
{
	const gchar *keywords[2] = { keyword, NULL };

	return gs_app_query_new ("keywords", keywords, NULL);
}

/* Posts the result of @query with @n_keys keys, read at the current
 * generations, as its list job would */
static void
post_result (Fixture *fx, const gchar *query, guint n_keys)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	g_autoptr(GArray) all = gs_state_dup_gens (gs_store_get_state (fx->store));
	GsGens gens = { gs_gens_array_sum_meta (all), gs_gens_array_sum_install (all) };

	for (guint i = 0; i < n_keys; i++) {
		g_autofree gchar *id = g_strdup_printf ("org.example.App%u", i);

		g_ptr_array_add (keys, gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						       "flathub", id, "stable"));
	}
	gs_store_post (fx->store, gs_msg_new_result_started (query, FALSE));
	gs_store_post (fx->store, gs_msg_new_result (fx->source, &gens, query, keys, FALSE));
}

static void
assert_msg (Fixture *fx, guint i, GsMsgType type, const gchar *query, GsQueryPriority priority)
{
	const GsMsg *msg;

	g_assert_cmpuint (i, <, fx->msgs->len);
	msg = g_ptr_array_index (fx->msgs, i);
	g_assert_cmpint (msg->type, ==, type);
	g_assert_cmpstr (msg->watch.query, ==, query);
	g_assert_cmpint (msg->watch.priority, ==, priority);
}

static guint
n_watchers (Fixture *fx, const gchar *query, GsQueryPriority priority)
{
	const GsResultSet *result = gs_state_lookup_result (gs_store_get_state (fx->store), query);

	return (result != NULL) ? result->n_watchers[priority] : 0;
}

static GObject *
make_item (GRefString *key, gpointer user_data)
{
	return g_object_new (G_TYPE_OBJECT, NULL);
}

static void
changed_cb (GsQueryView *view, Fixture *fx)
{
	fx->n_changed++;
}

static void
notify_status_cb (GObject *object, GParamSpec *pspec, Fixture *fx)
{
	fx->n_status++;
}

/* An inactive view watches nothing; activating it watches its query once,
 * at its priority, and deactivating it or disposing it unwatches it */
static void
test_active (Fixture *fx, gconstpointer data)
{
	g_autoptr(GsAppQuery) query = keywords_query ("gimp");
	g_autofree gchar *key = gs_app_query_dup_key (query);
	GsQueryView *view = gs_query_view_new (fx->store, NULL, GS_QUERY_PRIORITY_FOCUS);

	g_assert_true (gs_query_view_set_query (view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	g_assert_cmpstr (gs_query_view_get_key (view), ==, key);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 0);
	g_assert_null (gs_query_view_get_result (view));
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_LOADING);

	gs_query_view_set_active (view, TRUE);
	gs_query_view_set_active (view, TRUE);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 1);
	assert_msg (fx, 0, GS_MSG_WATCH, key, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_FOCUS), ==, 1);

	gs_query_view_set_active (view, FALSE);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 1);
	assert_msg (fx, 0, GS_MSG_UNWATCH, key, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_FOCUS), ==, 0);
	/* the keys stay: the result set is still there */
	g_assert_nonnull (gs_query_view_get_result (view));

	gs_query_view_set_active (view, TRUE);
	flush (fx);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_FOCUS), ==, 1);
	g_object_unref (view);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 1);
	assert_msg (fx, 0, GS_MSG_UNWATCH, key, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_FOCUS), ==, 0);
}

/* A new query is watched before the old one is unwatched; a query of the
 * same key changes nothing, and an active view without a query watches
 * the next one */
static void
test_switch_order (Fixture *fx, gconstpointer data)
{
	g_autoptr(GsAppQuery) query_a = keywords_query ("gimp");
	g_autoptr(GsAppQuery) query_a2 = keywords_query ("gimp");
	g_autoptr(GsAppQuery) query_b = keywords_query ("inkscape");
	g_autofree gchar *key_a = gs_app_query_dup_key (query_a);
	g_autofree gchar *key_b = gs_app_query_dup_key (query_b);
	g_autoptr(GsQueryView) view = gs_query_view_new (fx->store, NULL, GS_QUERY_PRIORITY_VISIBLE);

	gs_query_view_set_active (view, TRUE);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 0);

	g_assert_true (gs_query_view_set_query (view, query_a, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 1);
	assert_msg (fx, 0, GS_MSG_WATCH, key_a, GS_QUERY_PRIORITY_VISIBLE);

	g_assert_false (gs_query_view_set_query (view, query_a2, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 0);
	g_assert_cmpuint (n_watchers (fx, key_a, GS_QUERY_PRIORITY_VISIBLE), ==, 1);

	g_assert_true (gs_query_view_set_query (view, query_b, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 2);
	assert_msg (fx, 0, GS_MSG_WATCH, key_b, GS_QUERY_PRIORITY_VISIBLE);
	assert_msg (fx, 1, GS_MSG_UNWATCH, key_a, GS_QUERY_PRIORITY_VISIBLE);
	g_assert_cmpuint (n_watchers (fx, key_a, GS_QUERY_PRIORITY_VISIBLE), ==, 0);
	g_assert_cmpuint (n_watchers (fx, key_b, GS_QUERY_PRIORITY_VISIBLE), ==, 1);

	g_assert_true (gs_query_view_set_query (view, NULL, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	g_assert_null (gs_query_view_get_key (view));
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 1);
	assert_msg (fx, 0, GS_MSG_UNWATCH, key_b, GS_QUERY_PRIORITY_VISIBLE);
	g_assert_true (gs_query_view_get_active (view));

	/* an inactive view only remembers its query */
	gs_query_view_set_active (view, FALSE);
	g_assert_true (gs_query_view_set_query (view, query_a, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 0);
}

/* A page which keeps its query live at BACKGROUND raises it to FOCUS while
 * shown: the new priority is watched before the old one is unwatched */
static void
test_priority (Fixture *fx, gconstpointer data)
{
	g_autoptr(GsAppQuery) query = keywords_query ("gimp");
	g_autofree gchar *key = gs_app_query_dup_key (query);
	g_autoptr(GsQueryView) view = gs_query_view_new (fx->store, NULL, GS_QUERY_PRIORITY_BACKGROUND);

	/* inactive: only remembered */
	gs_query_view_set_query (view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	gs_query_view_set_priority (view, GS_QUERY_PRIORITY_VISIBLE);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 0);
	gs_query_view_set_priority (view, GS_QUERY_PRIORITY_BACKGROUND);

	gs_query_view_set_active (view, TRUE);
	flush (fx);
	assert_msg (fx, 0, GS_MSG_WATCH, key, GS_QUERY_PRIORITY_BACKGROUND);

	gs_query_view_set_priority (view, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpint (gs_query_view_get_priority (view), ==, GS_QUERY_PRIORITY_FOCUS);
	flush (fx);
	g_assert_cmpuint (fx->msgs->len, ==, 2);
	assert_msg (fx, 0, GS_MSG_WATCH, key, GS_QUERY_PRIORITY_FOCUS);
	assert_msg (fx, 1, GS_MSG_UNWATCH, key, GS_QUERY_PRIORITY_BACKGROUND);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_FOCUS), ==, 1);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_BACKGROUND), ==, 0);

	gs_query_view_set_priority (view, GS_QUERY_PRIORITY_BACKGROUND);
	flush (fx);
	assert_msg (fx, 0, GS_MSG_WATCH, key, GS_QUERY_PRIORITY_BACKGROUND);
	assert_msg (fx, 1, GS_MSG_UNWATCH, key, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_FOCUS), ==, 0);
	g_assert_cmpuint (n_watchers (fx, key, GS_QUERY_PRIORITY_BACKGROUND), ==, 1);
}

/* The status follows the result set, and the model shows its keys once it
 * has any; a new query keeps the old keys while it loads for the first
 * time, a query loaded before shows its keys at once */
static void
test_status_and_model (Fixture *fx, gconstpointer data)
{
	g_autoptr(GsAppQuery) query_a = keywords_query ("gimp");
	g_autoptr(GsAppQuery) query_b = keywords_query ("inkscape");
	g_autofree gchar *key_a = gs_app_query_dup_key (query_a);
	g_autofree gchar *key_b = gs_app_query_dup_key (query_b);
	g_autoptr(GsResultModel) model = gs_result_model_new (G_TYPE_OBJECT, make_item, NULL, NULL);
	g_autoptr(GsQueryView) view = gs_query_view_new (fx->store, model, GS_QUERY_PRIORITY_FOCUS);

	g_assert_true (gs_query_view_get_model (view) == model);
	g_signal_connect (view, "changed", G_CALLBACK (changed_cb), fx);
	g_signal_connect (view, "notify::status", G_CALLBACK (notify_status_cb), fx);

	gs_query_view_set_query (view, query_a, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	gs_query_view_set_active (view, TRUE);
	flush (fx);
	g_assert_cmpuint (fx->n_changed, ==, 1);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_LOADING);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 0);

	post_result (fx, key_a, 2);
	flush (fx);
	g_assert_cmpuint (fx->n_changed, ==, 2);
	g_assert_cmpuint (fx->n_status, ==, 1);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_READY);
	g_assert_cmpuint (gs_query_view_get_result (view)->keys->len, ==, 2);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);

	/* a commit which does not touch the result set is not announced */
	gs_store_post (fx->store, gs_msg_new_watch ("keywords=other", FALSE, GS_QUERY_PRIORITY_BACKGROUND));
	flush (fx);
	g_assert_cmpuint (fx->n_changed, ==, 2);

	/* the next query loads: the keys of the last one stay */
	g_assert_true (gs_query_view_set_query (view, query_b, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
	flush (fx);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_LOADING);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);
	post_result (fx, key_b, 1);
	flush (fx);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_READY);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 1);

	/* the first query's keys stayed in the store, and show at once */
	g_assert_true (gs_query_view_set_query (view, query_a, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL));
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);

	/* a failed load keeps the keys and says so */
	gs_store_post (fx->store, gs_msg_new_result_started (key_a, FALSE));
	flush (fx);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_REFRESHING);
	gs_store_post (fx->store, gs_msg_new_result_failed (key_a));
	flush (fx);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_FAILED);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 2);

	/* without a query, the model is empty */
	gs_query_view_set_query (view, NULL, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 0);
	g_assert_cmpint (gs_query_view_get_status (view), ==, GS_RESULT_STATUS_LOADING);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	/* the store runs on the thread which owns the default context */
	g_main_context_acquire (g_main_context_default ());

	g_test_add ("/gnome-software/lib/query-view/active", Fixture, NULL,
		    fixture_set_up, test_active, fixture_tear_down);
	g_test_add ("/gnome-software/lib/query-view/switch-order", Fixture, NULL,
		    fixture_set_up, test_switch_order, fixture_tear_down);
	g_test_add ("/gnome-software/lib/query-view/priority", Fixture, NULL,
		    fixture_set_up, test_priority, fixture_tear_down);
	g_test_add ("/gnome-software/lib/query-view/status-and-model", Fixture, NULL,
		    fixture_set_up, test_status_and_model, fixture_tear_down);

	return g_test_run ();
}
