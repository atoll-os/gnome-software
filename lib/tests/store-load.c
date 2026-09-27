/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* A view's watched loads (ARCHITECTURE.md, 9.5): when the reducer asks for
 * a load which is not a list-apps query, and when it does not. */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-msg.h"
#include "gs-state.h"
#include "gs-store.h"

#define SOURCE 1
#define LOAD "overview-categories"

typedef struct {
	GsState *state;
	GsPatch *patch;
	guint n_runs;	/* the loads of LOAD the last commit asked for */
	gboolean changed;	/* whether the last commit changed LOAD */
} Fixture;

static void
fixture_set_up (Fixture *fx, gconstpointer data)
{
	fx->state = gs_state_new ();
	fx->patch = gs_patch_new ();
}

static void
fixture_tear_down (Fixture *fx, gconstpointer data)
{
	gs_state_free (fx->state);
	gs_patch_free (fx->patch);
}

/* Reduces the messages as one batch and commits it; counts the loads of
 * LOAD it asked for in @fx->n_runs. */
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
	fx->changed = gs_changeset_has_load (changes, LOAD);
	fx->n_runs = 0;
	commands = gs_patch_get_commands (fx->patch);
	for (guint i = 0; i < commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commands, i);

		if (command->type == GS_COMMAND_RUN_LOAD && g_str_equal (command->load, LOAD))
			fx->n_runs++;
	}
	g_ptr_array_set_size (commands, 0);
}

static GsMsg *
watch (GsSourceChanged deps)
{
	return gs_msg_new_load (GS_LOAD_OP_WATCH, LOAD, deps, NULL, FALSE);
}

static GsMsg *
watch_subject (GRefString *subject)
{
	return gs_msg_new_load (GS_LOAD_OP_WATCH, LOAD, GS_SOURCE_CHANGED_META, subject, FALSE);
}

static GsMsg *
load_op (GsLoadOp op, gboolean flag)
{
	return gs_msg_new_load (op, LOAD, 0, NULL, flag);
}

static GsMsg *
changed (GsSourceChanged what)
{
	return gs_msg_new_source_changed (SOURCE, what);
}

static const GsLoad *
lookup (Fixture *fx)
{
	const GsLoad *load = gs_state_lookup_load (fx->state, LOAD);

	g_assert_nonnull (load);
	return load;
}

/* A watch of a load which never loaded asks for it once, and a load which
 * ended is current until a generation it reads passes */
static void
test_watch_loads (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	g_assert_true (fx->changed);
	g_assert_true (gs_state_load_is_running (fx->state, LOAD));

	/* watched again, as for another subject: no second load */
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_false (gs_state_load_is_running (fx->state, LOAD));
	g_assert_true (lookup (fx)->loaded);
	g_assert_false (gs_load_is_stale (lookup (fx), fx->state));

	/* a change of what it does not read */
	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_false (gs_load_is_stale (lookup (fx), fx->state));

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
}

/* An install change loads a load which reads it */
static void
test_install_deps (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL), NULL);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);

	commit (fx, changed (GS_SOURCE_CHANGED_INSTALL), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
}

/* A burst of changes during a load costs one more load, once it ended */
static void
test_burst_coalesced (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	g_assert_true (gs_state_load_is_running (fx->state, LOAD));

	/* nothing changed during the second one */
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_false (gs_load_is_stale (lookup (fx), fx->state));
}

/* An unwatched load is loaded when it is watched again, if it is stale by
 * then, and only then */
static void
test_unwatched (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), NULL);

	/* shown again with nothing changed */
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), NULL);

	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_true (gs_load_is_stale (lookup (fx), fx->state));

	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
}

/* An invalidated load is loaded while watched, or once the load which runs
 * ended; an unwatched one only if asked to */
static void
test_invalidate (Fixture *fx, gconstpointer data)
{
	/* invalidated before the first watch: one load */
	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, FALSE), watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, FALSE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);

	/* during the load: once more after it */
	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, FALSE), NULL);
	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, FALSE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), NULL);
	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, FALSE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_false (gs_load_is_stale (lookup (fx), fx->state));
}

/* A load the view starts itself makes the load current as of its start */
static void
test_begin (Fixture *fx, gconstpointer data)
{
	commit (fx, load_op (GS_LOAD_OP_BEGIN, FALSE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_true (gs_state_load_is_running (fx->state, LOAD));

	/* the view watches it only once its own load ended */
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_false (gs_load_is_stale (lookup (fx), fx->state));

	/* a change during a load the view started, then another start
	 * which drops the first: current as of the second */
	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), load_op (GS_LOAD_OP_BEGIN, FALSE), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, load_op (GS_LOAD_OP_BEGIN, FALSE), NULL);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	/* a change during it */
	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), load_op (GS_LOAD_OP_BEGIN, FALSE), NULL);
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
}

/* A declined load stays stale and is loaded when the view watches it
 * again */
static void
test_declined (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);

	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), load_op (GS_LOAD_OP_END, FALSE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_false (gs_state_load_is_running (fx->state, LOAD));
	g_assert_false (lookup (fx)->loaded);

	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
}

static GsMsg *
facts_msg (GRefString *key)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsAppFacts *f = gs_app_facts_new (key, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
					  gs_app_install_new (0, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	GsGens gens = { 0, 0 };

	f->source = SOURCE;
	g_ptr_array_add (facts, f);
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

/* A lookup of @key, which settles an operation on it */
static GsMsg *
lookup_msg (Fixture *fx, GRefString *key, GsAppState presence)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsAppFacts *f;
	GsGens gens;

	gs_state_get_gens (fx->state, SOURCE, &gens);
	f = gs_app_facts_new (key, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
			      gs_app_install_new (gens.install, GS_PROVENANCE_LOOKUP, presence));
	f->source = SOURCE;
	g_ptr_array_add (facts, f);
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

static guint64
install (Fixture *fx, GRefString *key)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	const GsJobRecord *job;
	guint64 job_id;

	g_ptr_array_add (keys, g_ref_string_acquire (key));
	commit (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys, 0), NULL);
	job = gs_state_lookup_job_for_key (fx->state, key, NULL);
	g_assert_nonnull (job);
	job_id = job->id;
	commit (fx, gs_msg_new_job_op_started (job_id, key, GS_OP_TYPE_INSTALL), NULL);
	return job_id;
}

/* An operation on the load's subject which ended makes it stale; one on
 * another app does not */
static void
test_subject (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) subject = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
							"flathub", "org.example.Subject", "stable");
	g_autoptr(GRefString) other = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						      "flathub", "org.example.Other", "stable");
	guint64 job_id;

	commit (fx, facts_msg (subject), facts_msg (other), NULL);
	commit (fx, watch_subject (subject), NULL);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);

	job_id = install (fx, other);
	commit (fx, gs_msg_new_job_op_done (job_id, other, NULL), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	commit (fx, gs_msg_new_job_finished (job_id), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	/* the view does not load while the app is busy: it unwatches */
	job_id = install (fx, subject);
	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), NULL);
	commit (fx, gs_msg_new_job_op_done (job_id, subject, NULL), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);
	g_assert_true (gs_load_is_stale (lookup (fx), fx->state));
	commit (fx, gs_msg_new_job_finished (job_id), NULL);
	commit (fx, watch_subject (subject), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 0);

	/* an operation which ended with its job, without a result */
	commit (fx, lookup_msg (fx, subject, GS_APP_STATE_INSTALLED), NULL);
	g_assert_null (gs_state_lookup_job_for_key (fx->state, subject, NULL));
	job_id = install (fx, subject);
	commit (fx, gs_msg_new_job_finished (job_id), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
}

/* A removed load is forgotten */
static void
test_remove (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	commit (fx, load_op (GS_LOAD_OP_REMOVE, FALSE), NULL);
	g_assert_true (fx->changed);
	g_assert_null (gs_state_lookup_load (fx->state, LOAD));

	/* what a load which ran after it posts changes nothing */
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_null (gs_state_lookup_load (fx->state, LOAD));
	g_assert_cmpuint (fx->n_runs, ==, 0);
}

/* A watched load's first load is the foreground, for which the runner
 * holds the prefetch; a load which ended, loads again, or runs unwatched,
 * is not */
static void
test_foreground_busy (Fixture *fx, gconstpointer data)
{
	commit (fx, watch (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	g_assert_true (gs_state_foreground_busy (fx->state));
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_false (gs_state_foreground_busy (fx->state));

	/* loaded again after a change: the view shows the last load meanwhile */
	commit (fx, changed (GS_SOURCE_CHANGED_META), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	g_assert_true (gs_state_load_is_running (fx->state, LOAD));
	g_assert_false (gs_state_foreground_busy (fx->state));
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);

	/* invalidated to load while unwatched */
	commit (fx, load_op (GS_LOAD_OP_UNWATCH, FALSE), NULL);
	commit (fx, load_op (GS_LOAD_OP_INVALIDATE, TRUE), NULL);
	g_assert_cmpuint (fx->n_runs, ==, 1);
	g_assert_true (gs_state_load_is_running (fx->state, LOAD));
	g_assert_false (gs_state_foreground_busy (fx->state));
	commit (fx, load_op (GS_LOAD_OP_END, TRUE), NULL);
	g_assert_false (gs_state_foreground_busy (fx->state));
}

static void
count_load_cb (GsStore     *store,
	       const gchar *key,
	       gpointer     user_data)
{
	guint *n = user_data;

	g_assert_cmpstr (key, ==, LOAD);
	(*n)++;
}

/* The store calls the view's function for the loads the reducer asks for,
 * after the commit, and not once the view removed it */
static void
test_store_runs (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	guint n = 0;

	/* the store is main thread only */
	g_assert_true (g_main_context_acquire (NULL));

	gs_store_add_load (store, LOAD, GS_SOURCE_CHANGED_META, count_load_cb, &n);
	gs_store_watch_load (store, LOAD, NULL);
	g_assert_cmpuint (n, ==, 0);
	gs_store_flush (store);
	g_assert_cmpuint (n, ==, 1);
	g_assert_true (gs_state_load_is_running (gs_store_get_state (store), LOAD));

	gs_store_post (store, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	gs_store_flush (store);
	g_assert_cmpuint (n, ==, 1);
	gs_store_end_load (store, LOAD, TRUE);
	gs_store_flush (store);
	g_assert_cmpuint (n, ==, 2);

	gs_store_end_load (store, LOAD, TRUE);
	gs_store_invalidate_load (store, LOAD, FALSE);
	gs_store_remove_load (store, LOAD);
	gs_store_flush (store);
	g_assert_cmpuint (n, ==, 2);
	g_assert_null (gs_state_lookup_load (gs_store_get_state (store), LOAD));

	g_main_context_release (NULL);
}

typedef struct {
	guint n_loads;		/* the loads started */
	guint n_loads_at_commit;	/* @n_loads when the last commit was emitted */
} OrderData;

static void
order_load_cb (GsStore     *store,
	       const gchar *key,
	       gpointer     user_data)
{
	OrderData *data = user_data;

	data->n_loads++;
}

static void
order_committed_cb (GsStore  *store,
		    GsCommit *commit,
		    gpointer  user_data)
{
	OrderData *data = user_data;

	data->n_loads_at_commit = data->n_loads;
}

/* The store starts the watched loads of a commit before it emits
 * GsStore::committed, whose handlers dispatch the list jobs: a view's
 * load so gets to the plugins first */
static void
test_store_loads_before_committed (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	OrderData data = { 0, 0 };

	/* the store is main thread only */
	g_assert_true (g_main_context_acquire (NULL));

	g_signal_connect (store, "committed", G_CALLBACK (order_committed_cb), &data);
	gs_store_add_load (store, LOAD, GS_SOURCE_CHANGED_META, order_load_cb, &data);
	gs_store_watch_load (store, LOAD, NULL);
	gs_store_flush (store);
	g_assert_cmpuint (data.n_loads, ==, 1);
	g_assert_cmpuint (data.n_loads_at_commit, ==, 1);

	gs_store_end_load (store, LOAD, TRUE);
	gs_store_remove_load (store, LOAD);
	gs_store_flush (store);
	g_signal_handlers_disconnect_by_data (store, &data);

	g_main_context_release (NULL);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add ("/store-load/" path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)
	ADD ("watch-loads", test_watch_loads);
	ADD ("install-deps", test_install_deps);
	ADD ("burst-coalesced", test_burst_coalesced);
	ADD ("unwatched", test_unwatched);
	ADD ("invalidate", test_invalidate);
	ADD ("begin", test_begin);
	ADD ("declined", test_declined);
	ADD ("subject", test_subject);
	ADD ("remove", test_remove);
	ADD ("foreground-busy", test_foreground_busy);
#undef ADD
	g_test_add_func ("/store-load/store-runs", test_store_runs);
	g_test_add_func ("/store-load/store-loads-before-committed", test_store_loads_before_committed);

	return g_test_run ();
}
