/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* The requests (ARCHITECTURE.md, 6.7): what every kind shares, the table,
 * the staleness, the rerun after a change, the end of a run, the commands
 * of a batch and the pruning, tested once across the kinds. */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-msg.h"
#include "gs-state.h"

#define SOURCE 1
#define QUERY "keywords=gimp"
#define LOAD "overview-categories"
#define REVIEWS GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEWS

typedef struct {
	GsState *state;
	GsPatch *patch;
	GsChangeset *changes;	/* of the last commit */
	guint n_queries;	/* the commands of the last commit, by type */
	guint n_loads;
	guint n_refines;
	GsQueryPriority priority;	/* of the last load of a query asked for */
	guint64 refine_serial;	/* of the last refine asked for */
	GRefString *app;
	GRefString *other;
} Fixture;

static void
fixture_set_up (Fixture *fx, gconstpointer data)
{
	fx->state = gs_state_new ();
	fx->patch = gs_patch_new ();
	fx->app = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
				  "flathub", "org.example.App", "stable");
	fx->other = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
				    "flathub", "org.example.Other", "stable");
}

static void
fixture_tear_down (Fixture *fx, gconstpointer data)
{
	g_clear_pointer (&fx->changes, gs_changeset_free);
	gs_state_free (fx->state);
	gs_patch_free (fx->patch);
	g_ref_string_release (fx->app);
	g_ref_string_release (fx->other);
}

/* Reduces the messages as one batch, commits it and counts the commands */
static void
commit (Fixture *fx, GsMsg *first, ...)
{
	GPtrArray *commands;
	va_list args;

	va_start (args, first);
	for (GsMsg *msg = first; msg != NULL; msg = va_arg (args, GsMsg *)) {
		gs_reduce (fx->state, msg, fx->patch);
		gs_msg_unref (msg);
	}
	va_end (args);

	g_clear_pointer (&fx->changes, gs_changeset_free);
	fx->changes = gs_state_apply (fx->state, fx->patch);
	fx->n_queries = fx->n_loads = fx->n_refines = 0;
	commands = gs_patch_get_commands (fx->patch);
	for (guint i = 0; i < commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commands, i);

		switch (command->type) {
		case GS_COMMAND_RUN_QUERY:
			fx->n_queries++;
			fx->priority = command->query_priority;
			break;
		case GS_COMMAND_RUN_LOAD:
			fx->n_loads++;
			break;
		case GS_COMMAND_REFINE:
			fx->n_refines++;
			fx->refine_serial = command->need_serial;
			break;
		default:
			break;
		}
	}
	g_ptr_array_set_size (commands, 0);
}

static GsMsg *
changed (GsSourceChanged what)
{
	return gs_msg_new_source_changed (SOURCE, what);
}

/* The result of @query read at the current generations */
static GsMsg *
result (Fixture *fx, const gchar *query)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	g_autoptr(GArray) all = gs_state_dup_gens (fx->state);
	GsGens gens = { gs_gens_array_sum_meta (all), gs_gens_array_sum_install (all) };

	g_ptr_array_add (keys, g_ref_string_acquire (fx->app));
	return gs_msg_new_result (0, &gens, query, keys, FALSE);
}

static GsMsg *
watch_load (GRefString *subject)
{
	return gs_msg_new_load (GS_LOAD_OP_WATCH, LOAD, GS_SOURCE_CHANGED_META, subject, FALSE);
}

static GsMsg *
end_load (void)
{
	return gs_msg_new_load (GS_LOAD_OP_END, LOAD, 0, NULL, TRUE);
}

/* A watched query, a watched load and a watched need of @fx->app, each
 * answered */
static void
watch_one_of_each (Fixture *fx)
{
	commit (fx,
		gs_msg_new_watch (QUERY, FALSE, GS_QUERY_PRIORITY_FOCUS),
		watch_load (fx->app),
		gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->app, REVIEWS, FALSE, GS_NEED_PRIORITY_FOCUS),
		NULL);
	g_assert_cmpuint (fx->n_queries, ==, 1);
	g_assert_cmpuint (fx->n_loads, ==, 1);
	g_assert_cmpuint (fx->n_refines, ==, 1);
	commit (fx,
		gs_msg_new_result_started (QUERY, FALSE),
		result (fx, QUERY),
		end_load (),
		gs_msg_new_need_done (fx->app, fx->refine_serial, GS_NEED_DONE_OK, NULL),
		NULL);
	g_assert_cmpuint (fx->n_queries + fx->n_loads + fx->n_refines, ==, 0);
}

/* One table, found by kind and key: requests of different kinds may have
 * the same key, and a commit lists what it replaced of each */
static void
test_table (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) same = g_ref_string_new_intern (LOAD);

	commit (fx,
		gs_msg_new_watch (LOAD, FALSE, GS_QUERY_PRIORITY_VISIBLE),
		watch_load (NULL),
		gs_msg_new_need (same, REVIEWS, FALSE, GS_NEED_PRIORITY_VISIBLE),
		NULL);
	g_assert_true (gs_changeset_has_request (fx->changes, GS_REQUEST_QUERY, LOAD));
	g_assert_true (gs_changeset_has_request (fx->changes, GS_REQUEST_LOAD, LOAD));
	g_assert_true (gs_changeset_has_request (fx->changes, GS_REQUEST_NEED, LOAD));
	g_assert_cmpuint (gs_state_get_n_requests (fx->state, GS_REQUEST_QUERY), ==, 1);
	g_assert_cmpuint (gs_state_get_n_requests (fx->state, GS_REQUEST_LOAD), ==, 1);
	g_assert_cmpuint (gs_state_get_n_requests (fx->state, GS_REQUEST_NEED), ==, 1);
	g_assert_true (gs_state_lookup_result (fx->state, LOAD) != gs_state_lookup_load (fx->state, LOAD));

	/* only the request a message is about changes */
	commit (fx, end_load (), NULL);
	g_assert_true (gs_changeset_has_load (fx->changes, LOAD));
	g_assert_false (gs_changeset_has_query (fx->changes, LOAD));
	g_assert_false (gs_changeset_has_request (fx->changes, GS_REQUEST_NEED, LOAD));
}

/* A change asks again for every watched request it made stale, of every
 * kind, in one commit; one it did not make stale is left alone */
static void
test_change_reruns (Fixture *fx, gconstpointer data)
{
	watch_one_of_each (fx);

	/* the query depends on the metadata only, as the load does */
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->n_queries + fx->n_loads + fx->n_refines, ==, 0);

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_queries, ==, 1);
	g_assert_cmpuint (fx->n_loads, ==, 1);
	g_assert_cmpuint (fx->n_refines, ==, 1);
}

/* Changes while a request runs ask for one more run once it ended, not one
 * per change */
static void
test_burst_coalesced (Fixture *fx, gconstpointer data)
{
	watch_one_of_each (fx);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, gs_msg_new_result_started (QUERY, FALSE), NULL);

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_queries + fx->n_loads + fx->n_refines, ==, 0);

	/* each ended with what it read before the changes */
	commit (fx, gs_msg_new_result_failed (QUERY), end_load (), NULL);
	g_assert_cmpuint (fx->n_queries, ==, 1);
	g_assert_cmpuint (fx->n_loads, ==, 1);
}

/* What failed is not asked for again until something changes */
static void
test_failure_not_looped (Fixture *fx, gconstpointer data)
{
	commit (fx, gs_msg_new_watch (QUERY, FALSE, GS_QUERY_PRIORITY_FOCUS),
		gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->app, REVIEWS, FALSE, GS_NEED_PRIORITY_FOCUS),
		NULL);
	commit (fx, gs_msg_new_result_started (QUERY, FALSE), gs_msg_new_result_failed (QUERY),
		gs_msg_new_need_done (fx->app, fx->refine_serial, GS_NEED_DONE_FAILED, NULL),
		NULL);
	g_assert_cmpuint (fx->n_queries + fx->n_refines, ==, 0);
	g_assert_cmpint (gs_result_set_get_status (gs_state_lookup_result (fx->state, QUERY)), ==,
			 GS_RESULT_STATUS_FAILED);
	g_assert_cmpint (gs_need_entry_get_status (gs_state_lookup_need (fx->state, fx->app), REVIEWS), ==,
			 GS_NEED_STATUS_FAILED);

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_queries, ==, 1);
	g_assert_cmpuint (fx->n_refines, ==, 1);
}

/* Asking for the same request twice in one batch is one command, at the
 * higher priority */
static void
test_batch_merged (Fixture *fx, gconstpointer data)
{
	commit (fx,
		gs_msg_new_watch (QUERY, FALSE, GS_QUERY_PRIORITY_BACKGROUND),
		gs_msg_new_watch (QUERY, FALSE, GS_QUERY_PRIORITY_FOCUS),
		gs_msg_new_need (fx->app, REVIEWS, FALSE, GS_NEED_PRIORITY_VISIBLE),
		gs_msg_new_need (fx->app, GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE, FALSE, GS_NEED_PRIORITY_FOCUS),
		NULL);
	g_assert_cmpuint (fx->n_queries, ==, 1);
	g_assert_cmpint (fx->priority, ==, GS_QUERY_PRIORITY_FOCUS);
	g_assert_cmpuint (fx->n_refines, ==, 1);
}

/* The end of an operation makes stale what is about its app, whatever the
 * kind, and nothing else */
static void
test_op_ends_subject (Fixture *fx, gconstpointer data)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	const GsJobRecord *job;
	guint64 job_id;

	watch_one_of_each (fx);
	g_ptr_array_add (keys, g_ref_string_acquire (fx->other));
	commit (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys, 0), NULL);
	job = gs_state_lookup_job_for_key (fx->state, fx->other, NULL);
	g_assert_nonnull (job);
	job_id = job->id;
	commit (fx, gs_msg_new_job_op_started (job_id, fx->other, GS_OP_TYPE_INSTALL), NULL);
	commit (fx, gs_msg_new_job_op_done (job_id, fx->other, NULL), NULL);
	g_assert_cmpuint (fx->n_loads + fx->n_refines, ==, 0);
	g_assert_false (gs_load_is_stale (gs_state_lookup_load (fx->state, LOAD), fx->state));

	keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	g_ptr_array_add (keys, g_ref_string_acquire (fx->app));
	commit (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys, 0), NULL);
	job = gs_state_lookup_job_for_key (fx->state, fx->app, NULL);
	g_assert_nonnull (job);
	job_id = job->id;
	commit (fx, gs_msg_new_job_op_started (job_id, fx->app, GS_OP_TYPE_INSTALL), NULL);
	commit (fx, gs_msg_new_job_op_done (job_id, fx->app, NULL), NULL);
	g_assert_cmpuint (fx->n_loads, ==, 1);
	g_assert_cmpuint (fx->n_refines, ==, 1);
	g_assert_cmpint (gs_need_entry_get_status (gs_state_lookup_need (fx->state, fx->app), REVIEWS), ==,
			 GS_NEED_STATUS_REFRESHING);
	/* a query has no subject: the operation keeps the live results */
	g_assert_cmpuint (fx->n_queries, ==, 0);
}

/* What nothing keeps is pruned by kind: the least recently used result
 * sets beyond GS_STATE_MAX_UNWATCHED_RESULTS, a need entry no view watches
 * once what it read is stale, and never a load, which its view removes */
static void
test_prune_by_kind (Fixture *fx, gconstpointer data)
{
	commit (fx,
		watch_load (NULL),
		gs_msg_new_need (fx->app, REVIEWS, FALSE, GS_NEED_PRIORITY_VISIBLE),
		NULL);
	commit (fx, gs_msg_new_load (GS_LOAD_OP_UNWATCH, LOAD, 0, NULL, FALSE), end_load (),
		gs_msg_new_need_done (fx->app, fx->refine_serial, GS_NEED_DONE_OK, NULL),
		NULL);
	g_assert_nonnull (gs_state_lookup_need (fx->state, fx->app));

	for (guint i = 0; i < GS_STATE_MAX_UNWATCHED_RESULTS + 3; i++) {
		g_autofree gchar *query = g_strdup_printf ("keywords=q%u", i);

		commit (fx, gs_msg_new_watch (query, FALSE, GS_QUERY_PRIORITY_VISIBLE),
			gs_msg_new_unwatch (query, GS_QUERY_PRIORITY_VISIBLE),
			gs_msg_new_result_started (query, FALSE), NULL);
		commit (fx, result (fx, query), NULL);
	}
	g_assert_cmpuint (gs_state_get_n_requests (fx->state, GS_REQUEST_QUERY), ==, GS_STATE_MAX_UNWATCHED_RESULTS);
	g_assert_null (gs_state_lookup_result (fx->state, "keywords=q0"));
	g_assert_nonnull (gs_state_lookup_need (fx->state, fx->app));

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_null (gs_state_lookup_need (fx->state, fx->app));
	g_assert_nonnull (gs_state_lookup_load (fx->state, LOAD));
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add ("/store-request/" path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)
	ADD ("table", test_table);
	ADD ("change-reruns", test_change_reruns);
	ADD ("burst-coalesced", test_burst_coalesced);
	ADD ("failure-not-looped", test_failure_not_looped);
	ADD ("batch-merged", test_batch_merged);
	ADD ("op-ends-subject", test_op_ends_subject);
	ADD ("prune-by-kind", test_prune_by_kind);
#undef ADD

	return g_test_run ();
}
