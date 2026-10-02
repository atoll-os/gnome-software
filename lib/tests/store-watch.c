/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* The watched queries (ARCHITECTURE.md, 9.5): when the reducer asks for a
 * load of a query's result, and when it does not. */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-msg.h"
#include "gs-state.h"
#include "gs-store.h"

#define SOURCE 1
/* a query whose result depends on the install state too, as it has a
 * filter function (gs_query_get_deps()), so any change makes it stale */
#define QUERY "keywords=gimp;filter=1,0"

typedef struct {
	GsState *state;
	GsPatch *patch;
	GPtrArray *runs;	/* (element-type utf8), the queries the last commit asked to load */
	GPtrArray *promotes;	/* (element-type utf8), the queries it asked to promote */
	GsQueryPriority priority;	/* of the last load asked for */
} Fixture;

static void
fixture_set_up (Fixture *fx, gconstpointer data)
{
	fx->state = gs_state_new ();
	fx->patch = gs_patch_new ();
	fx->runs = g_ptr_array_new_with_free_func (g_free);
	fx->promotes = g_ptr_array_new_with_free_func (g_free);
}

static void
fixture_tear_down (Fixture *fx, gconstpointer data)
{
	gs_state_free (fx->state);
	gs_patch_free (fx->patch);
	g_ptr_array_unref (fx->runs);
	g_ptr_array_unref (fx->promotes);
}

/* Reduces the messages as one batch, commits it and keeps the loads it
 * asked for in @fx->runs. */
static void
commit (Fixture *fx, GsMsg *first, ...)
{
	g_autoptr(GsChangeset) changes = NULL;
	GPtrArray *commands;
	va_list args;

	va_start (args, first);
	for (GsMsg *msg = first; msg != NULL; msg = va_arg (args, GsMsg *)) {
		gs_reduce (fx->state, msg, fx->patch);
		gs_msg_unref (msg);
	}
	va_end (args);

	changes = gs_state_apply (fx->state, fx->patch);
	g_ptr_array_set_size (fx->runs, 0);
	g_ptr_array_set_size (fx->promotes, 0);
	commands = gs_patch_get_commands (fx->patch);
	for (guint i = 0; i < commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commands, i);

		if (command->type == GS_COMMAND_PROMOTE_QUERY) {
			g_ptr_array_add (fx->promotes, g_strdup (command->key));
			continue;
		}
		if (command->type != GS_COMMAND_RUN_QUERY)
			continue;
		g_ptr_array_add (fx->runs, g_strdup (command->key));
		fx->priority = command->query_priority;
	}
	g_ptr_array_set_size (commands, 0);
}

static GsMsg *
watch (GsQueryPriority priority)
{
	return gs_msg_new_watch (QUERY, FALSE, priority);
}

static GsMsg *
unwatch (GsQueryPriority priority)
{
	return gs_msg_new_unwatch (QUERY, priority);
}

static GsMsg *
started (void)
{
	return gs_msg_new_result_started (QUERY, FALSE);
}

static GsMsg *
changed (GsSourceChanged what)
{
	return gs_msg_new_source_changed (SOURCE, what);
}

/* The result of QUERY read at the current generations of @fx's state */
static GsMsg *
result (Fixture *fx, guint n_keys)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	g_autoptr(GArray) all = gs_state_dup_gens (fx->state);
	GsGens gens = { gs_gens_array_sum_meta (all), gs_gens_array_sum_install (all) };

	for (guint i = 0; i < n_keys; i++) {
		g_autofree gchar *id = g_strdup_printf ("org.example.App%u", i);

		g_ptr_array_add (keys, gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						       "flathub", id, "stable"));
	}
	return gs_msg_new_result (0, &gens, QUERY, keys, FALSE);
}

static const GsResultSet *
lookup (Fixture *fx)
{
	const GsResultSet *r = gs_state_lookup_result (fx->state, QUERY);

	g_assert_nonnull (r);
	return r;
}

/* A watch of a query which never loaded asks for a load, at the watcher's
 * priority, and the result shows as loading at once */
static void
test_watch_loads (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpstr (g_ptr_array_index (fx->runs, 0), ==, QUERY);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_LOADING);
	g_assert_cmpuint (gs_result_set_get_n_watchers (lookup (fx)), ==, 1);

	/* a second view before the job started: no second load */
	commit (fx, watch (GS_QUERY_PRIORITY_VISIBLE), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);

	commit (fx, started (), NULL);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_LOADING);
	commit (fx, result (fx, 2), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_READY);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 2);
}

/* A watch of a current result asks for nothing; the keys a view unwatched
 * stay, and a watch after a change loads them again */
static void
test_unwatch_keeps_keys (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, result (fx, 3), NULL);
	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (gs_result_set_get_n_watchers (lookup (fx)), ==, 0);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 3);

	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_READY);
	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);

	/* an unwatched result is not loaded again by a change */
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_true (gs_result_set_is_stale (lookup (fx), fx->state));

	/* but by the next watch, which shows the kept keys meanwhile */
	commit (fx, watch (GS_QUERY_PRIORITY_VISIBLE), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_VISIBLE);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_REFRESHING);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 3);
}

/* A change reloads a watched result which no load reads */
static void
test_change_reloads (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, result (fx, 1), NULL);

	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_REFRESHING);

	/* the load asked for covers a second change before it started */
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	commit (fx, started (), NULL);
	commit (fx, result (fx, 2), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_false (gs_result_set_is_stale (lookup (fx), fx->state));
}

/* A metadata refresh makes a search result stale too */
static void
test_meta_change_reloads (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, result (fx, 1), NULL);

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
}

/* Five changes while a load runs cost one more load, not five */
static void
test_burst_coalesced (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, result (fx, 1), NULL);

	/* a load runs, read before the changes */
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	commit (fx, started (), NULL);
	for (guint i = 0; i < 5; i++) {
		commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
		g_assert_cmpuint (fx->runs->len, ==, 0);
	}
	g_assert_true (lookup (fx)->rerun);

	/* its result is out of date: the keys stay, one more load */
	{
		g_autoptr(GArray) all = gs_state_dup_gens (fx->state);
		GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
		GsGens old = { 0, gs_gens_array_sum_install (all) - 5 };

		commit (fx, gs_msg_new_result (0, &old, QUERY, keys, FALSE), NULL);
	}
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 1);
	g_assert_false (lookup (fx)->rerun);

	/* that one is current: nothing more */
	commit (fx, started (), NULL);
	commit (fx, result (fx, 4), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 4);
}

/* A change during a load another view started (not the store) counts too */
static void
test_change_during_foreign_load (Fixture *fx, gconstpointer data)
{
	commit (fx, started (), NULL);
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);

	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	{
		GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
		GsGens old = { 0, 0 };

		commit (fx, gs_msg_new_result (0, &old, QUERY, keys, FALSE), NULL);
	}
	g_assert_cmpuint (fx->runs->len, ==, 1);
}

/* A failed load is tried again after a change during it, once; not for
 * ever without one */
static void
test_failure_not_looped (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, gs_msg_new_result_failed (QUERY), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_FAILED);

	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	commit (fx, started (), changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	commit (fx, gs_msg_new_result_failed (QUERY), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	commit (fx, started (), NULL);
	commit (fx, gs_msg_new_result_failed (QUERY), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
}

/* A watch and an unwatch in one batch still load once, at the background
 * priority: that is the prefetch; its result is kept once it loaded */
static void
test_prefetch (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), unwatch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_BACKGROUND);
	g_assert_cmpuint (gs_result_set_get_n_watchers (lookup (fx)), ==, 0);

	commit (fx, started (), NULL);
	commit (fx, result (fx, 5), NULL);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 5);

	/* the page then shows it at once */
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_READY);
}

/* The result of QUERY as a prefetch posts it: keys, no records */
static GsMsg *
result_keys_only (Fixture *fx, guint n_keys)
{
	GsMsg *msg = result (fx, n_keys);

	msg->result.keys_only = TRUE;
	return msg;
}

/* A prefetch which posted keys and no records is promoted once a view
 * shows it: its records are posted from its objects, not listed again,
 * and only once */
static void
test_keys_only_prefetch_reloaded (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), unwatch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	commit (fx, started (), NULL);
	commit (fx, result_keys_only (fx, 5), NULL);
	g_assert_true (lookup (fx)->keys_only);

	/* another prefetch does not promote it */
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 0);

	/* a view does, showing the keys meanwhile */
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 1);
	g_assert_cmpstr (g_ptr_array_index (fx->promotes, 0), ==, QUERY);
	g_assert_cmpuint (lookup (fx)->keys->len, ==, 5);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_REFRESHING);

	/* no second promote, nor a load, while it runs */
	commit (fx, watch (GS_QUERY_PRIORITY_VISIBLE), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 0);

	/* the runner posts the records as a finished load would */
	commit (fx, started (), NULL);
	commit (fx, result (fx, 5), NULL);
	g_assert_false (lookup (fx)->keys_only);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_READY);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 0);

	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 0);
}

/* A stale keys-only result is loaded again, not promoted: its objects
 * were read before the change */
static void
test_keys_only_stale_reloaded (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), unwatch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	commit (fx, started (), NULL);
	commit (fx, result_keys_only (fx, 5), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);

	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpuint (fx->promotes->len, ==, 0);
}

/* A prefetch which ends while a view already shows it is promoted when
 * it ends; a promoted result which arrives out of date is loaded again */
static void
test_keys_only_promoted_when_ended (Fixture *fx, gconstpointer data)
{
	GsMsg *promoted;

	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	commit (fx, started (), NULL);
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 0);

	commit (fx, result_keys_only (fx, 5), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpuint (fx->promotes->len, ==, 1);

	/* the records, read before a change, arrive after it */
	commit (fx, started (), NULL);
	promoted = result (fx, 5);
	commit (fx, changed (GS_SOURCE_CHANGED_META), promoted, NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpuint (fx->promotes->len, ==, 0);
}

/* A view which watches a prefetch that waits to start asks for it again
 * at its own priority; once it started, it waits for it */
static void
test_prefetch_promoted (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), unwatch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);

	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_FOCUS);
	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);

	/* asked for at the focus priority already: not again */
	commit (fx, watch (GS_QUERY_PRIORITY_VISIBLE), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	commit (fx, unwatch (GS_QUERY_PRIORITY_VISIBLE), NULL);

	/* a prefetch which started is waited for */
	commit (fx, started (), NULL);
	commit (fx, result (fx, 2), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), unwatch (GS_QUERY_PRIORITY_BACKGROUND), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	commit (fx, started (), NULL);
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 0);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_REFRESHING);
}

/* The highest priority a view watches with is the load's */
static void
test_priority (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_BACKGROUND), watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, result (fx, 1), NULL);
	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);
	commit (fx, watch (GS_QUERY_PRIORITY_VISIBLE), NULL);

	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_VISIBLE);

	/* an unwatch at a priority nobody watches with changes nothing */
	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_cmpuint (gs_result_set_get_n_watchers (lookup (fx)), ==, 2);
}

/* The foreground is busy, and the runner holds the prefetch, while a view
 * waits for the first load of a result it shows: not for a prefetch, a
 * result which loads again with its keys shown, or one which failed */
static void
test_foreground_busy (Fixture *fx, gconstpointer data)
{
	const gchar *prefetch = "keywords=prefetch";
	const gchar *visible = "keywords=visible";

	g_assert_false (gs_state_foreground_busy (fx->state));

	/* a prefetch alone is not the foreground */
	commit (fx, gs_msg_new_watch (prefetch, FALSE, GS_QUERY_PRIORITY_BACKGROUND), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_BACKGROUND);
	g_assert_false (gs_state_foreground_busy (fx->state));

	/* the page shown asks for its result in the same commit as a second
	 * prefetch: that one is held, also once the page's job started */
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS),
		gs_msg_new_watch ("keywords=later", FALSE, GS_QUERY_PRIORITY_BACKGROUND), NULL);
	g_assert_cmpuint (fx->runs->len, ==, 2);
	g_assert_true (gs_result_set_is_foreground (lookup (fx)));
	g_assert_true (gs_state_foreground_busy (fx->state));
	commit (fx, started (), NULL);
	g_assert_true (gs_state_foreground_busy (fx->state));

	/* and released once it loaded */
	commit (fx, result (fx, 3), NULL);
	g_assert_false (gs_state_foreground_busy (fx->state));

	/* loading again, it shows its keys meanwhile */
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpint (gs_result_set_get_status (lookup (fx)), ==, GS_RESULT_STATUS_REFRESHING);
	g_assert_false (gs_state_foreground_busy (fx->state));
	commit (fx, started (), NULL);
	commit (fx, result (fx, 3), NULL);

	/* a visible list which failed does not hold it for ever */
	commit (fx, gs_msg_new_watch (visible, FALSE, GS_QUERY_PRIORITY_VISIBLE), NULL);
	g_assert_true (gs_state_foreground_busy (fx->state));
	commit (fx, gs_msg_new_result_started (visible, FALSE), NULL);
	commit (fx, gs_msg_new_result_failed (visible), NULL);
	g_assert_cmpint (gs_state_get_result_status (fx->state, visible), ==, GS_RESULT_STATUS_FAILED);
	g_assert_false (gs_state_foreground_busy (fx->state));

	/* nor one its view stopped showing */
	commit (fx, gs_msg_new_unwatch (visible, GS_QUERY_PRIORITY_VISIBLE),
		gs_msg_new_watch ("keywords=gone", FALSE, GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_true (gs_state_foreground_busy (fx->state));
	commit (fx, gs_msg_new_unwatch ("keywords=gone", GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_false (gs_result_set_is_foreground (gs_state_lookup_result (fx->state, "keywords=gone")));
	g_assert_false (gs_state_foreground_busy (fx->state));
}

static void
load_other_results (Fixture *fx, guint first, guint n)
{
	for (guint i = first; i < first + n; i++) {
		g_autofree gchar *query = g_strdup_printf ("keywords=term%u", i);
		GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
		GsGens gens = { 0, 0 };

		commit (fx, gs_msg_new_result_started (query, FALSE),
			gs_msg_new_result (0, &gens, query, keys, FALSE), NULL);
	}
}

/* Watched results are not pruned; unwatched ones are, the least recently
 * watched first */
static void
test_watched_not_pruned (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_QUERY_PRIORITY_FOCUS), started (), NULL);
	commit (fx, result (fx, 1), NULL);

	load_other_results (fx, 0, GS_STATE_MAX_UNWATCHED_RESULTS + 5);
	g_assert_nonnull (gs_state_lookup_result (fx->state, QUERY));
	g_assert_cmpuint (gs_state_get_n_requests (fx->state, GS_REQUEST_QUERY), ==, GS_STATE_MAX_UNWATCHED_RESULTS + 1);

	/* unwatched now, so used now: the oldest other result goes */
	commit (fx, unwatch (GS_QUERY_PRIORITY_FOCUS), NULL);
	g_assert_nonnull (gs_state_lookup_result (fx->state, QUERY));
	g_assert_cmpuint (gs_state_get_n_requests (fx->state, GS_REQUEST_QUERY), ==, GS_STATE_MAX_UNWATCHED_RESULTS);

	load_other_results (fx, 1000, GS_STATE_MAX_UNWATCHED_RESULTS);
	g_assert_null (gs_state_lookup_result (fx->state, QUERY));
}

/* The store keeps what a watched query loads with until the commit after
 * the last unwatch, so a load asked for in the same batch finds it */
static void
test_store_specs (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	const gchar *keywords[] = { "gimp", NULL };
	g_autoptr(GsAppQuery) query = gs_app_query_new ("keywords", keywords, "max-results", 10, NULL);
	g_autofree gchar *key = NULL;
	g_autoptr(GsAppQuery) spec = NULL;
	GsPluginListAppsFlags flags = 0;
	GsAppListSortFunc presort = NULL;
	gpointer presort_data = NULL;

	/* the store is main thread only */
	g_assert_true (g_main_context_acquire (NULL));

	key = gs_store_watch_query (store, query,
				    GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE | GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED,
				    NULL, NULL, GS_QUERY_PRIORITY_BACKGROUND);
	g_assert_cmpstr (key, ==, "keywords=gimp;max-results=10");
	gs_store_unwatch_query (store, key, GS_QUERY_PRIORITY_BACKGROUND);

	/* before the commit */
	spec = gs_store_dup_query_spec (store, key, &flags, &presort, &presort_data);
	g_assert_true (spec == query);
	g_assert_cmpint (flags, ==, GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED);
	g_clear_object (&spec);

	gs_store_flush (store);
	g_assert_null (gs_store_dup_query_spec (store, key, &flags, &presort, &presort_data));
	g_assert_nonnull (gs_state_lookup_result (gs_store_get_state (store), key));

	g_main_context_release (NULL);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add ("/store-watch/" path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)
	ADD ("watch-loads", test_watch_loads);
	ADD ("keys-only-prefetch-reloaded", test_keys_only_prefetch_reloaded);
	ADD ("keys-only-stale-reloaded", test_keys_only_stale_reloaded);
	ADD ("keys-only-promoted-when-ended", test_keys_only_promoted_when_ended);
	ADD ("unwatch-keeps-keys", test_unwatch_keeps_keys);
	ADD ("change-reloads", test_change_reloads);
	ADD ("meta-change-reloads", test_meta_change_reloads);
	ADD ("burst-coalesced", test_burst_coalesced);
	ADD ("change-during-foreign-load", test_change_during_foreign_load);
	ADD ("failure-not-looped", test_failure_not_looped);
	ADD ("prefetch", test_prefetch);
	ADD ("prefetch-promoted", test_prefetch_promoted);
	ADD ("priority", test_priority);
	ADD ("foreground-busy", test_foreground_busy);
	ADD ("watched-not-pruned", test_watched_not_pruned);
#undef ADD
	g_test_add_func ("/store-watch/store-specs", test_store_specs);

	return g_test_run ();
}
