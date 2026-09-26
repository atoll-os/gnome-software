/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-msg.h"
#include "gs-state.h"
#include "gs-store.h"

#define SOURCE 1
#define SIZE GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE
#define PERMISSIONS GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS

typedef struct {
	GsState *state;
	GsPatch *patch;
	GPtrArray *commands;	/* (element-type GsCommand), of the last commit */
	GRefString *key;
} Fixture;

/* Facts about @fx's key from SOURCE at @gens: a metadata part with @have,
 * and an install part of @provenance if it is not CARRIED + UNKNOWN. */
static GsMsg *
facts_msg (Fixture                    *fx,
	   const GsGens               *gens,
	   GsPluginRefineRequireFlags  have,
	   GsProvenance                provenance,
	   GsAppState                  presence)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsAppInstall *install = NULL;
	GsAppFacts *f;

	if (presence != GS_APP_STATE_UNKNOWN)
		install = gs_app_install_new (gens->install, provenance, presence);
	f = gs_app_facts_new (fx->key, AS_COMPONENT_KIND_DESKTOP_APP, have,
			      gs_app_meta_new (gens->meta), install);
	f->source = SOURCE;
	g_ptr_array_add (facts, f);
	return gs_msg_new_facts (SOURCE, gens, facts);
}

/* Reduces @msg (transfer full) alone and commits it. */
static void
post (Fixture *fx,
      GsMsg   *msg)
{
	g_autoptr(GsMsg) owned = msg;
	GPtrArray *commands = gs_patch_get_commands (fx->patch);

	g_ptr_array_set_size (commands, 0);
	gs_reduce (fx->state, owned, fx->patch);
	gs_changeset_free (gs_state_apply (fx->state, fx->patch));
	fx->commands = commands;
}

/* Posts a need for @fx's key; returns the refine it asked for, if any. */
static const GsCommand *
need (Fixture                    *fx,
      GsPluginRefineRequireFlags  flags,
      gboolean                    lookup_state)
{
	const GsCommand *refine = NULL;

	post (fx, gs_msg_new_need (fx->key, flags, lookup_state, GS_NEED_PRIORITY_FOCUS));
	for (guint i = 0; i < fx->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (fx->commands, i);

		if (command->type != GS_COMMAND_REFINE)
			continue;
		g_assert_null (refine);
		refine = command;
	}
	return refine;
}

static void
fixture_setup (Fixture       *fx,
	       gconstpointer  data)
{
	fx->state = gs_state_new ();
	fx->patch = gs_patch_new ();
	fx->key = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
				  "flathub", "org.example.App", "stable");
}

static void
fixture_teardown (Fixture       *fx,
		  gconstpointer  data)
{
	gs_patch_free (fx->patch);
	gs_state_free (fx->state);
	g_ref_string_release (fx->key);
}

static void
test_fresh_dropped (Fixture       *fx,
		    gconstpointer  data)
{
	GsGens gens = { 0, 0 };
	const GsCommand *refine;

	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));

	/* the record has the sizes, read at the current generation */
	g_assert_null (need (fx, SIZE, FALSE));
	g_assert_null (need (fx, 0, FALSE));

	/* but not the permissions */
	refine = need (fx, SIZE | PERMISSIONS, FALSE);
	g_assert_nonnull (refine);
	g_assert_true (refine->key == fx->key);
	g_assert_cmpuint (refine->source, ==, SOURCE);
	g_assert_cmpuint (refine->flags, ==, SIZE | PERMISSIONS);
	g_assert_false (refine->lookup_state);
	g_assert_cmpint (refine->priority, ==, GS_NEED_PRIORITY_FOCUS);
}

static void
test_inflight_dropped (Fixture       *fx,
		       gconstpointer  data)
{
	/* a key the store has no record of */
	g_assert_nonnull (need (fx, SIZE | PERMISSIONS, FALSE));

	/* the refine on its way covers the same need and a smaller one */
	g_assert_null (need (fx, SIZE | PERMISSIONS, FALSE));
	g_assert_null (need (fx, SIZE, FALSE));

	/* but neither more fields nor a state lookup */
	g_assert_nonnull (need (fx, SIZE | GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME, FALSE));
	g_assert_nonnull (need (fx, SIZE, TRUE));
	g_assert_null (need (fx, SIZE, FALSE));
	g_assert_null (need (fx, 0, TRUE));
}

static void
test_stale_meta (Fixture       *fx,
		 gconstpointer  data)
{
	GsGens gens = { 0, 0 };

	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_assert_null (need (fx, SIZE, FALSE));

	/* the source's metadata changed: what the record has is stale */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_nonnull (need (fx, SIZE, FALSE));
	g_assert_null (need (fx, SIZE, FALSE));

	/* and changed again before the refine reported back: the refine in
	 * flight read the old metadata */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_nonnull (need (fx, SIZE, FALSE));

	/* the new facts make it fresh */
	gens.meta = 2;
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_UNKNOWN));
	g_assert_null (need (fx, SIZE, FALSE));

	/* facts at a newer generation which did not read the sizes: what
	 * was read at the older one is not had any more */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	gens.meta = 3;
	post (fx, facts_msg (fx, &gens, PERMISSIONS, GS_PROVENANCE_CARRIED, GS_APP_STATE_UNKNOWN));
	g_assert_null (need (fx, PERMISSIONS, FALSE));
	g_assert_nonnull (need (fx, SIZE, FALSE));
}

static void
test_lookup_carried (Fixture       *fx,
		     gconstpointer  data)
{
	GsGens gens = { 0, 0 };

	/* a list carried the presence; the fields are fresh, the state is not
	 * looked up */
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED));
	g_assert_null (need (fx, SIZE, FALSE));
	g_assert_nonnull (need (fx, SIZE, TRUE));
	g_assert_null (need (fx, SIZE, TRUE));

	/* the lookup reports back */
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_LOOKUP, GS_APP_STATE_INSTALLED));
	g_assert_null (need (fx, SIZE, TRUE));

	/* the installation changed: the looked-up presence is stale */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_null (need (fx, SIZE, FALSE));
	g_assert_nonnull (need (fx, SIZE, TRUE));
}

static void
test_facts_clear_inflight (Fixture       *fx,
			   gconstpointer  data)
{
	GsGens gens = { 0, 0 };

	g_assert_nonnull (need (fx, PERMISSIONS, FALSE));
	g_assert_null (need (fx, PERMISSIONS, FALSE));

	/* facts for the key at that generation answer the refine, even
	 * without the fields asked for, so the next need asks again */
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_assert_nonnull (need (fx, PERMISSIONS, FALSE));

	/* facts of an older generation do not */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_nonnull (need (fx, PERMISSIONS, FALSE));
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_assert_null (need (fx, PERMISSIONS, FALSE));
}

static void
test_batch (Fixture       *fx,
	    gconstpointer  data)
{
	/* two needs in one batch: the second reads the first's refine
	 * through the patch */
	GPtrArray *commands = gs_patch_get_commands (fx->patch);
	g_autoptr(GsMsg) first = gs_msg_new_need (fx->key, SIZE, FALSE, GS_NEED_PRIORITY_VISIBLE);
	g_autoptr(GsMsg) second = gs_msg_new_need (fx->key, SIZE, FALSE, GS_NEED_PRIORITY_FOCUS);

	gs_reduce (fx->state, first, fx->patch);
	gs_reduce (fx->state, second, fx->patch);
	g_assert_false (gs_patch_is_empty (fx->patch));
	gs_changeset_free (gs_state_apply (fx->state, fx->patch));
	g_assert_cmpuint (commands->len, ==, 1);
	g_ptr_array_set_size (commands, 0);
}

static void
count_refines_cb (GsStore  *store,
		  GsCommit *commit,
		  gpointer  user_data)
{
	guint *n_refines = user_data;

	for (guint i = 0; i < commit->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commit->commands, i);

		if (command->type == GS_COMMAND_REFINE)
			(*n_refines)++;
	}
}

static void
test_store_need (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	g_autoptr(GRefString) key = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						    "flathub", "org.example.App", "stable");
	guint n_refines = 0;

	g_signal_connect (store, "committed", G_CALLBACK (count_refines_cb), &n_refines);

	/* a details page and a tile need the same app in one frame */
	gs_store_need (store, key, PERMISSIONS | SIZE, FALSE, GS_NEED_PRIORITY_FOCUS);
	gs_store_need (store, key, SIZE, FALSE, GS_NEED_PRIORITY_VISIBLE);
	gs_store_flush (store);
	g_assert_cmpuint (n_refines, ==, 1);

	/* and again in the next frame */
	gs_store_need (store, key, SIZE, FALSE, GS_NEED_PRIORITY_VISIBLE);
	gs_store_flush (store);
	g_assert_cmpuint (n_refines, ==, 1);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	/* the tests are the main thread */
	g_main_context_acquire (g_main_context_default ());

	g_test_add ("/store-need/fresh-dropped", Fixture, NULL, fixture_setup, test_fresh_dropped, fixture_teardown);
	g_test_add ("/store-need/inflight-dropped", Fixture, NULL, fixture_setup, test_inflight_dropped, fixture_teardown);
	g_test_add ("/store-need/stale-meta", Fixture, NULL, fixture_setup, test_stale_meta, fixture_teardown);
	g_test_add ("/store-need/lookup-carried", Fixture, NULL, fixture_setup, test_lookup_carried, fixture_teardown);
	g_test_add ("/store-need/facts-clear-inflight", Fixture, NULL, fixture_setup, test_facts_clear_inflight, fixture_teardown);
	g_test_add ("/store-need/batch", Fixture, NULL, fixture_setup, test_batch, fixture_teardown);
	g_test_add_func ("/store-need/store", test_store_need);

	return g_test_run ();
}
