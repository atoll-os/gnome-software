/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-app-record.h"
#include "gs-msg.h"
#include "gs-state.h"

#define SOURCE 1

static GRefString *
key_n (guint n)
{
	g_autofree gchar *id = g_strdup_printf ("org.example.App%u", n);

	return gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
			       "flathub", id, "stable");
}

static GsMsg *
facts_msg (guint key, GsProvenance provenance, guint32 install_gen, GsAppState presence)
{
	g_autoptr(GRefString) k = key_n (key);
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsGens gens = { 0, install_gen };

	g_ptr_array_add (facts, gs_app_facts_new (k, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
						  gs_app_install_new (install_gen, provenance, presence)));
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

static GsMsg *
result_msg (const gchar *query, guint32 install_gen, gboolean installed, guint n, ...)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	GsGens gens = { 0, install_gen };
	va_list args;

	va_start (args, n);
	for (guint i = 0; i < n; i++)
		g_ptr_array_add (keys, key_n (va_arg (args, guint)));
	va_end (args);
	return gs_msg_new_result (SOURCE, &gens, query, keys, installed);
}

/* reduces @msgs as one batch and commits it */
static GsChangeset *
commit (GsState *state, GsPatch *patch, guint n, GsMsg **msgs)
{
	for (guint i = 0; i < n; i++) {
		gs_reduce (state, msgs[i], patch);
		gs_msg_unref (msgs[i]);
	}
	return gs_state_apply (state, patch);
}

static GsAppState
presence_of (GsState *state, guint key)
{
	g_autoptr(GRefString) k = key_n (key);
	const GsAppRecord *record = gs_state_lookup_record (state, k);

	g_assert_nonnull (record);
	g_assert_nonnull (record->install);
	return record->install->presence;
}

static void
test_facts_create_record (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *msgs[] = { facts_msg (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED) };
	g_autoptr(GsChangeset) changes = commit (state, patch, 1, msgs);

	g_assert_cmpuint (gs_state_get_n_records (state), ==, 1);
	g_assert_cmpuint (changes->keys->len, ==, 1);
	g_assert_cmpuint (gs_state_get_version (state), ==, 1);
	g_assert_cmpint (presence_of (state, 1), ==, GS_APP_STATE_INSTALLED);
}

static void
test_batch_reads_through_patch (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	/* the lookup is in the patch only when the carried state arrives */
	GsMsg *msgs[] = {
		facts_msg (1, GS_PROVENANCE_LOOKUP, 0, GS_APP_STATE_AVAILABLE),
		facts_msg (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED),
	};
	g_autoptr(GsChangeset) changes = commit (state, patch, 2, msgs);

	g_assert_cmpint (presence_of (state, 1), ==, GS_APP_STATE_AVAILABLE);
}

static void
test_source_changed_drops_older (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *first[] = { facts_msg (1, GS_PROVENANCE_OPERATION, 0, GS_APP_STATE_INSTALLED) };
	/* an uninstall finished (install generation 1), then a refine which
	 * read the installation before it reports the app installed (R6) */
	GsMsg *second[] = {
		gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL),
		facts_msg (1, GS_PROVENANCE_OPERATION, 1, GS_APP_STATE_AVAILABLE),
		facts_msg (1, GS_PROVENANCE_LOOKUP, 0, GS_APP_STATE_INSTALLED),
	};
	g_autoptr(GsChangeset) c1 = commit (state, patch, 1, first);
	g_autoptr(GsChangeset) c2 = commit (state, patch, 3, second);
	GsGens gens;

	gs_state_get_gens (state, SOURCE, &gens);
	g_assert_cmpuint (gens.install, ==, 1);
	g_assert_cmpint (presence_of (state, 1), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpuint (c2->sources->len, ==, 1);
}

static void
test_result_lookups (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *first[] = { result_msg ("is-installed", 0, TRUE, 2, 1, 2) };
	GsMsg *same_gen[] = { result_msg ("is-installed", 0, TRUE, 2, 2, 3) };
	GsMsg *newer[] = {
		gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL),
		result_msg ("is-installed", 1, TRUE, 2, 3, 4),
	};
	g_autoptr(GsChangeset) c1 = commit (state, patch, 1, first);
	g_autoptr(GsChangeset) c2 = NULL;
	g_autoptr(GsChangeset) c3 = NULL;
	GPtrArray *commands;
	const GsResultSet *result;

	g_assert_cmpuint (gs_patch_get_commands (patch)->len, ==, 0);

	/* keys moving at the same generation: no lookups */
	c2 = commit (state, patch, 1, same_gen);
	g_assert_cmpuint (gs_patch_get_commands (patch)->len, ==, 0);

	/* at a newer generation, key 4 entered and key 2 left */
	c3 = commit (state, patch, 2, newer);
	commands = gs_patch_get_commands (patch);
	g_assert_cmpuint (commands->len, ==, 2);
	for (guint i = 0; i < commands->len; i++) {
		GsCommand *command = g_ptr_array_index (commands, i);
		g_autoptr(GRefString) k2 = key_n (2);
		g_autoptr(GRefString) k4 = key_n (4);

		g_assert_cmpint (command->type, ==, GS_COMMAND_LOOKUP_STATE);
		g_assert_true (command->key == k2 || command->key == k4);
	}

	result = gs_state_lookup_result (state, "is-installed");
	g_assert_cmpuint (result->keys->len, ==, 2);
	g_assert_cmpuint (result->gens.install, ==, 1);
}

static void
test_older_result_ignored (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *msgs[] = {
		gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL),
		result_msg ("is-installed", 1, TRUE, 1, 1),
		result_msg ("is-installed", 0, TRUE, 1, 2),
	};
	g_autoptr(GsChangeset) changes = commit (state, patch, 3, msgs);
	const GsResultSet *result = gs_state_lookup_result (state, "is-installed");
	g_autoptr(GRefString) k1 = key_n (1);

	g_assert_cmpuint (result->keys->len, ==, 1);
	g_assert_true (g_ptr_array_index (result->keys, 0) == k1);
}

static void
test_result_status (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *started[] = { gs_msg_new_result_started ("is-installed", TRUE) };
	GsMsg *loaded[] = { result_msg ("is-installed", 0, TRUE, 1, 1) };
	GsMsg *again[] = { gs_msg_new_result_started ("is-installed", TRUE) };
	GsMsg *failed[] = { gs_msg_new_result_failed ("is-installed") };
	g_autoptr(GsChangeset) c1 = NULL;
	g_autoptr(GsChangeset) c2 = NULL;
	g_autoptr(GsChangeset) c3 = NULL;
	g_autoptr(GsChangeset) c4 = NULL;
	const GsResultSet *result;

	/* a first load: no keys, a spinner */
	c1 = commit (state, patch, 1, started);
	result = gs_state_lookup_result (state, "is-installed");
	g_assert_cmpint (gs_result_set_get_status (result), ==, GS_RESULT_STATUS_LOADING);
	g_assert_cmpuint (result->keys->len, ==, 0);
	g_assert_true (gs_changeset_has_query (c1, "is-installed"));

	c2 = commit (state, patch, 1, loaded);
	result = gs_state_lookup_result (state, "is-installed");
	g_assert_cmpint (gs_result_set_get_status (result), ==, GS_RESULT_STATUS_READY);
	g_assert_cmpuint (result->keys->len, ==, 1);

	/* a load again keeps the keys; so does its failure */
	c3 = commit (state, patch, 1, again);
	result = gs_state_lookup_result (state, "is-installed");
	g_assert_cmpint (gs_result_set_get_status (result), ==, GS_RESULT_STATUS_REFRESHING);
	g_assert_cmpuint (result->keys->len, ==, 1);
	c4 = commit (state, patch, 1, failed);
	result = gs_state_lookup_result (state, "is-installed");
	g_assert_cmpint (gs_result_set_get_status (result), ==, GS_RESULT_STATUS_FAILED);
	g_assert_cmpuint (result->keys->len, ==, 1);
}

static void
test_out_of_date_result_ignored (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *first[] = { result_msg ("is-installed", 0, TRUE, 1, 1) };
	/* the source changed while a load read it: that load cannot replace
	 * the keys shown, the load after the change does */
	GsMsg *second[] = {
		gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL),
		result_msg ("is-installed", 0, TRUE, 1, 2),
	};
	GsMsg *third[] = { result_msg ("is-installed", 1, TRUE, 1, 2) };
	g_autoptr(GsChangeset) c1 = commit (state, patch, 1, first);
	g_autoptr(GsChangeset) c2 = NULL;
	g_autoptr(GsChangeset) c3 = NULL;
	g_autoptr(GRefString) k1 = key_n (1);
	g_autoptr(GRefString) k2 = key_n (2);
	const GsResultSet *result;

	c2 = commit (state, patch, 2, second);
	result = gs_state_lookup_result (state, "is-installed");
	g_assert_true (g_ptr_array_index (result->keys, 0) == k1);
	g_assert_false (gs_result_set_is_current (result, state));

	c3 = commit (state, patch, 1, third);
	result = gs_state_lookup_result (state, "is-installed");
	g_assert_true (g_ptr_array_index (result->keys, 0) == k2);
	g_assert_true (gs_result_set_is_current (result, state));
}

/* A truncated result keeps how many apps matched */
static void
test_result_truncated (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	GsGens gens = { 0, 0 };
	GsMsg *first[1];
	GsMsg *second[] = { result_msg ("keywords=gimp", 0, FALSE, 1, 1) };
	g_autoptr(GsChangeset) c1 = NULL;
	g_autoptr(GsChangeset) c2 = NULL;
	const GsResultSet *result;

	g_ptr_array_add (keys, key_n (1));
	g_ptr_array_add (keys, key_n (2));
	first[0] = gs_msg_new_result_truncated (SOURCE, &gens, "keywords=gimp", keys, FALSE, 7);
	c1 = commit (state, patch, 1, first);
	result = gs_state_lookup_result (state, "keywords=gimp");
	g_assert_true (result->truncated);
	g_assert_cmpuint (result->size_peak, ==, 7);
	g_assert_cmpuint (result->keys->len, ==, 2);

	c2 = commit (state, patch, 1, second);
	result = gs_state_lookup_result (state, "keywords=gimp");
	g_assert_false (result->truncated);
	g_assert_cmpuint (result->size_peak, ==, 1);
}

/* A metadata change makes a result stale, as an install change does; a
 * result read before it does not replace the keys there */
static void
test_meta_change_makes_stale (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *first[] = { result_msg ("keywords=gimp", 0, FALSE, 1, 1) };
	GsMsg *second[] = {
		gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META),
		result_msg ("keywords=gimp", 0, FALSE, 1, 2),
	};
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	GsGens after = { 1, 0 };
	GsMsg *third[1];
	g_autoptr(GsChangeset) c1 = NULL;
	g_autoptr(GsChangeset) c2 = NULL;
	g_autoptr(GsChangeset) c3 = NULL;
	g_autoptr(GRefString) k1 = key_n (1);
	const GsResultSet *result;

	c1 = commit (state, patch, 1, first);
	result = gs_state_lookup_result (state, "keywords=gimp");
	g_assert_false (gs_result_set_is_stale (result, state));

	c2 = commit (state, patch, 2, second);
	result = gs_state_lookup_result (state, "keywords=gimp");
	g_assert_true (gs_result_set_is_stale (result, state));
	g_assert_true (g_ptr_array_index (result->keys, 0) == k1);
	/* the install generation alone says nothing about the metadata */
	g_assert_true (gs_result_set_is_current (result, state));

	g_ptr_array_add (keys, key_n (3));
	third[0] = gs_msg_new_result (SOURCE, &after, "keywords=gimp", keys, FALSE);
	c3 = commit (state, patch, 1, third);
	result = gs_state_lookup_result (state, "keywords=gimp");
	g_assert_false (gs_result_set_is_stale (result, state));
	g_assert_cmpuint (result->keys->len, ==, 1);
}

/* At most GS_STATE_MAX_UNWATCHED_RESULTS result sets are kept, the least
 * recently used dropped first; the live ones, and one which is loading,
 * are never dropped */
static void
test_results_pruned (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *live[] = {
		result_msg (GS_QUERY_INSTALLED, 0, TRUE, 1, 1),
		result_msg (GS_QUERY_FOR_UPDATE, 0, TRUE, 1, 1),
		gs_msg_new_result_started ("keywords=loading", FALSE),
	};
	g_autoptr(GsChangeset) c1 = commit (state, patch, G_N_ELEMENTS (live), live);

	for (guint i = 0; i < GS_STATE_MAX_UNWATCHED_RESULTS + 10; i++) {
		g_autofree gchar *query = g_strdup_printf ("keywords=term%u", i);
		GsMsg *msgs[] = {
			gs_msg_new_result_started (query, FALSE),
			result_msg (query, 0, FALSE, 1, i),
		};
		g_autoptr(GsChangeset) changes = commit (state, patch, 2, msgs);

		/* touching the first one keeps it */
		if (i % 8 == 0) {
			GsMsg *again[] = { result_msg ("keywords=term0", 0, FALSE, 1, 0) };
			g_autoptr(GsChangeset) c = commit (state, patch, 1, again);
		}
	}

	g_assert_cmpuint (gs_state_get_n_requests (state, GS_REQUEST_QUERY), ==, GS_STATE_MAX_UNWATCHED_RESULTS + 3);
	g_assert_nonnull (gs_state_lookup_result (state, GS_QUERY_INSTALLED));
	g_assert_nonnull (gs_state_lookup_result (state, GS_QUERY_FOR_UPDATE));
	g_assert_nonnull (gs_state_lookup_result (state, "keywords=loading"));
	g_assert_nonnull (gs_state_lookup_result (state, "keywords=term0"));
	g_assert_null (gs_state_lookup_result (state, "keywords=term1"));
	g_assert_nonnull (gs_state_lookup_result (state, "keywords=term73"));
}

/* Random message orders and batch splits; after every commit the
 * invariants of the records hold. */
typedef struct {
	GsState *state;
	GsGens gens;
} InvariantData;

static void
check_record_cb (gpointer key, gpointer value, gpointer user_data)
{
	InvariantData *data = user_data;
	const GsAppRecord *record = value;

	/* at most one record per key, filed under its own key */
	g_assert_true (record->key == key);
	if (record->install == NULL)
		return;
	/* never a transient state, never newer than the source */
	g_assert_true (gs_app_state_is_presence (record->install->presence));
	g_assert_cmpuint (record->install->gen, <=, data->gens.install);
}

static void
test_shuffled_orders (void)
{
	const GsAppState presences[] = { GS_APP_STATE_INSTALLED, GS_APP_STATE_AVAILABLE, GS_APP_STATE_UPDATABLE };

	for (guint seed = 1; seed <= 200; seed++) {
		g_autoptr(GRand) rand = g_rand_new_with_seed (seed);
		g_autoptr(GsState) state = gs_state_new ();
		g_autoptr(GsPatch) patch = gs_patch_new ();
		/* per key, the best (generation, provenance) an operation or lookup reported */
		guint32 best_gen[5] = { 0 };
		gint best_prov[5] = { -1, -1, -1, -1, -1 };

		for (guint step = 0; step < 50; step++) {
			guint n = g_rand_int_range (rand, 1, 5);
			g_autoptr(GsChangeset) changes = NULL;
			InvariantData data;

			for (guint i = 0; i < n; i++) {
				GsGens current;
				g_autoptr(GsMsg) msg = NULL;

				gs_patch_get_gens (patch, state, SOURCE, &current);
				if (g_rand_int_range (rand, 0, 10) == 0) {
					msg = gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL);
				} else {
					guint key = g_rand_int_range (rand, 0, 5);
					GsProvenance prov = g_rand_int_range (rand, 0, 3);
					/* read at the current generation, or at an older one */
					guint32 back = (guint32) g_rand_int_range (rand, 0, 2);
					guint32 gen = current.install - MIN (current.install, back);

					msg = facts_msg (key, prov, gen,
							 presences[g_rand_int_range (rand, 0, G_N_ELEMENTS (presences))]);
					if (prov != GS_PROVENANCE_CARRIED && gen >= current.install &&
					    (gen > best_gen[key] || (gen == best_gen[key] && (gint) prov >= best_prov[key]))) {
						best_gen[key] = gen;
						best_prov[key] = prov;
					}
				}
				gs_reduce (state, msg, patch);
			}
			changes = gs_state_apply (state, patch);
			g_ptr_array_set_size (gs_patch_get_commands (patch), 0);

			data.state = state;
			gs_state_get_gens (state, SOURCE, &data.gens);
			gs_state_foreach_record (state, check_record_cb, &data);

			/* a looked-up or operation presence is never replaced by a carried one */
			for (guint key = 0; key < 5; key++) {
				g_autoptr(GRefString) k = key_n (key);
				const GsAppRecord *record = gs_state_lookup_record (state, k);

				if (best_prov[key] < 0)
					continue;
				g_assert_nonnull (record);
				g_assert_nonnull (record->install);
				g_assert_cmpint (record->install->provenance, !=, GS_PROVENANCE_CARRIED);
				g_assert_cmpuint (record->install->gen, ==, best_gen[key]);
			}
		}
	}
}

/* A move of the object of @from to @to, or with 0 the move forgotten. */
static GsMsg *
moved_msg (guint from, guint to)
{
	g_autoptr(GRefString) from_key = key_n (from);
	g_autoptr(GRefString) to_key = (to != 0) ? key_n (to) : NULL;

	return gs_msg_new_key_moved (from_key, to_key);
}

static gboolean
resolves_to (GsState *state, guint from, guint to)
{
	g_autoptr(GRefString) from_key = key_n (from);
	g_autoptr(GRefString) to_key = key_n (to);

	return gs_state_resolve_key (state, from_key) == to_key;
}

/* Moves chain; a move back to a key which forwarded makes it the current
 * key again rather than a cycle; forgetting a move ends the chain there;
 * a move changes no record. */
static void
test_key_moves (void)
{
	g_autoptr(GsState) state = gs_state_new ();
	g_autoptr(GsPatch) patch = gs_patch_new ();
	GsMsg *first[] = { moved_msg (1, 2) };
	GsMsg *chain[] = { moved_msg (2, 3) };
	GsMsg *back[] = { moved_msg (3, 1), moved_msg (1, 1) };
	GsMsg *forget[] = { moved_msg (3, 0), moved_msg (4, 0) };
	g_autoptr(GsChangeset) changes = NULL;

	changes = commit (state, patch, G_N_ELEMENTS (first), first);
	g_assert_cmpuint (changes->moved->len, ==, 1);
	g_assert_cmpuint (changes->keys->len, ==, 0);
	g_assert_true (resolves_to (state, 1, 2));
	g_assert_true (resolves_to (state, 2, 2));
	g_clear_pointer (&changes, gs_changeset_free);

	changes = commit (state, patch, G_N_ELEMENTS (chain), chain);
	g_assert_cmpuint (changes->moved->len, ==, 1);
	g_assert_true (resolves_to (state, 1, 3));
	g_clear_pointer (&changes, gs_changeset_free);

	/* 1 is current again: it forwards nowhere, 3 forwards to it */
	changes = commit (state, patch, G_N_ELEMENTS (back), back);
	g_assert_cmpuint (changes->moved->len, ==, 2);
	g_assert_true (resolves_to (state, 1, 1));
	g_assert_true (resolves_to (state, 2, 1));
	g_assert_true (resolves_to (state, 3, 1));
	g_clear_pointer (&changes, gs_changeset_free);

	/* a key which never moved has nothing to forget */
	changes = commit (state, patch, G_N_ELEMENTS (forget), forget);
	g_assert_cmpuint (changes->moved->len, ==, 1);
	g_assert_true (resolves_to (state, 2, 3));
	g_assert_true (resolves_to (state, 3, 3));
	g_assert_true (gs_patch_is_empty (patch));
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/store-reduce/key-moves", test_key_moves);
	g_test_add_func ("/store-reduce/facts-create-record", test_facts_create_record);
	g_test_add_func ("/store-reduce/batch-reads-through-patch", test_batch_reads_through_patch);
	g_test_add_func ("/store-reduce/source-changed-drops-older", test_source_changed_drops_older);
	g_test_add_func ("/store-reduce/result-lookups", test_result_lookups);
	g_test_add_func ("/store-reduce/older-result-ignored", test_older_result_ignored);
	g_test_add_func ("/store-reduce/result-status", test_result_status);
	g_test_add_func ("/store-reduce/out-of-date-result-ignored", test_out_of_date_result_ignored);
	g_test_add_func ("/store-reduce/result-truncated", test_result_truncated);
	g_test_add_func ("/store-reduce/meta-change-makes-stale", test_meta_change_makes_stale);
	g_test_add_func ("/store-reduce/results-pruned", test_results_pruned);
	g_test_add_func ("/store-reduce/shuffled-orders", test_shuffled_orders);

	return g_test_run ();
}
