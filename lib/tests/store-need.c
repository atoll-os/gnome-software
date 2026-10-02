/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-derive.h"
#include "gs-msg.h"
#include "gs-state.h"
#include "gs-store.h"

#define SOURCE 1
#define SIZE GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE
#define PERMISSIONS GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS
/* a field no record holds (GS_APP_RECORD_FIELDS) */
#define REVIEWS GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEWS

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

/* The refine the last commit asked for, if any; it asks for one at most. */
static const GsCommand *
last_refine (Fixture *fx)
{
	const GsCommand *refine = NULL;

	for (guint i = 0; i < fx->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (fx->commands, i);

		if (command->type != GS_COMMAND_REFINE)
			continue;
		g_assert_null (refine);
		refine = command;
	}
	return refine;
}

/* Reduces @first and @second (both transfer full) in one batch and
 * commits them. */
static void
post_two (Fixture *fx,
	  GsMsg   *first,
	  GsMsg   *second)
{
	g_autoptr(GsMsg) owned_first = first;
	g_autoptr(GsMsg) owned_second = second;
	GPtrArray *commands = gs_patch_get_commands (fx->patch);

	g_ptr_array_set_size (commands, 0);
	gs_reduce (fx->state, owned_first, fx->patch);
	gs_reduce (fx->state, owned_second, fx->patch);
	gs_changeset_free (gs_state_apply (fx->state, fx->patch));
	fx->commands = commands;
}

/* Needs @flags of @fx's key once: a view watches them for one batch.
 * Returns the refine it asked for, if any. */
static const GsCommand *
need (Fixture                    *fx,
      GsPluginRefineRequireFlags  flags)
{
	post_two (fx, gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->key, flags),
		  gs_msg_new_need_watch (GS_NEED_OP_UNWATCH, fx->key, flags));
	return last_refine (fx);
}

/* The refine @refine of @fx's key ends, having read the fields if @ok */
static void
done (Fixture         *fx,
      const GsCommand *refine,
      gboolean         ok)
{
	post (fx, gs_msg_new_need_done (fx->key, refine->need_serial, ok));
}

static GsNeedStatus
status (Fixture                    *fx,
	GsPluginRefineRequireFlags  flags)
{
	return gs_need_entry_get_status (gs_state_lookup_need (fx->state, fx->key), flags);
}

/* An install of @fx's key, an available app, started; returns its job */
static guint64
start_install (Fixture *fx)
{
	GsGens gens = { 0, 0 };
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	const GsJobRecord *job;
	guint64 job_id;

	post (fx, facts_msg (fx, &gens, 0, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_ptr_array_add (keys, g_ref_string_acquire (fx->key));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys, 0));
	job = gs_state_lookup_job_for_key (fx->state, fx->key, NULL);
	g_assert_nonnull (job);
	job_id = job->id;
	post (fx, gs_msg_new_job_op_started (job_id, fx->key, GS_OP_TYPE_INSTALL));
	return job_id;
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
	g_assert_null (need (fx, SIZE));
	g_assert_null (need (fx, 0));

	/* but not the permissions */
	refine = need (fx, SIZE | PERMISSIONS);
	g_assert_nonnull (refine);
	g_assert_true (refine->key == fx->key);
	g_assert_cmpuint (refine->flags, ==, SIZE | PERMISSIONS);
	g_assert_cmpuint (refine->need_serial, !=, 0);

	/* what the record has is ready, the rest is being loaded */
	g_assert_cmpint (status (fx, SIZE), ==, GS_NEED_STATUS_READY);
	g_assert_cmpint (status (fx, PERMISSIONS), ==, GS_NEED_STATUS_LOADING);
}

static void
test_inflight_dropped (Fixture       *fx,
		       gconstpointer  data)
{
	/* a key the store has no record of */
	g_assert_nonnull (need (fx, SIZE | PERMISSIONS));

	/* the refine on its way covers the same need and a smaller one */
	g_assert_null (need (fx, SIZE | PERMISSIONS));
	g_assert_null (need (fx, SIZE));

	/* but not more fields */
	g_assert_nonnull (need (fx, SIZE | GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME));
	g_assert_null (need (fx, SIZE));
}

static void
test_stale_meta (Fixture       *fx,
		 gconstpointer  data)
{
	GsGens gens = { 0, 0 };

	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_assert_null (need (fx, SIZE));

	/* the source's metadata changed: what the record has is stale */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_nonnull (need (fx, SIZE));
	g_assert_null (need (fx, SIZE));

	/* and changed again before the refine reported back: the refine in
	 * flight read the old metadata */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_nonnull (need (fx, SIZE));

	/* the new facts make it fresh */
	gens.meta = 2;
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_UNKNOWN));
	g_assert_null (need (fx, SIZE));

	/* facts at a newer generation which did not read the sizes: what
	 * was read at the older one is not had any more */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	gens.meta = 3;
	post (fx, facts_msg (fx, &gens, PERMISSIONS, GS_PROVENANCE_CARRIED, GS_APP_STATE_UNKNOWN));
	g_assert_null (need (fx, PERMISSIONS));
	g_assert_nonnull (need (fx, SIZE));
}

static void
test_facts_keep_inflight (Fixture       *fx,
			  gconstpointer  data)
{
	GsGens gens = { 0, 0 };
	const GsCommand *refine;
	guint64 serial;

	refine = need (fx, PERMISSIONS);
	g_assert_nonnull (refine);
	serial = refine->need_serial;
	g_assert_null (need (fx, PERMISSIONS));

	/* a list read the key meanwhile, without the fields: the refine
	 * still runs, and the need is not asked for twice */
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_assert_null (need (fx, PERMISSIONS));
	g_assert_cmpint (status (fx, PERMISSIONS), ==, GS_NEED_STATUS_LOADING);

	/* its end answers it */
	post (fx, gs_msg_new_need_done (fx->key, serial, TRUE));
	g_assert_cmpint (status (fx, PERMISSIONS), ==, GS_NEED_STATUS_READY);
	g_assert_null (need (fx, PERMISSIONS));
}

static void
test_out_of_record (Fixture       *fx,
		    gconstpointer  data)
{
	GsGens gens = { 0, 0 };
	const GsCommand *refine;

	/* the record never says it read the reviews, which it does not hold */
	post (fx, facts_msg (fx, &gens, SIZE, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_NEVER);
	refine = need (fx, REVIEWS);
	g_assert_nonnull (refine);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);

	/* the end of the refine says it did */
	done (fx, refine, TRUE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
	g_assert_null (need (fx, REVIEWS));
	g_assert_null (need (fx, REVIEWS | SIZE));
	g_assert_cmpint (status (fx, REVIEWS | SIZE), ==, GS_NEED_STATUS_READY);

	/* until the metadata changes; nothing watches the need, so what was
	 * read is not kept */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_NEVER);
	g_assert_nonnull (need (fx, REVIEWS));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);
}

static void
test_failure_ends (Fixture       *fx,
		   gconstpointer  data)
{
	const GsCommand *refine = need (fx, REVIEWS);

	g_assert_nonnull (refine);

	/* a refine which failed, or found no object, ends the need */
	done (fx, refine, FALSE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_FAILED);

	/* a view asking again tries again */
	refine = need (fx, REVIEWS);
	g_assert_nonnull (refine);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);
	done (fx, refine, TRUE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
}

static void
test_cancelled_ends (Fixture       *fx,
		     gconstpointer  data)
{
	const GsCommand *refine = need (fx, REVIEWS);

	g_assert_nonnull (refine);
	done (fx, refine, FALSE);
	g_assert_cmpint (status (fx, REVIEWS), !=, GS_NEED_STATUS_LOADING);
	g_assert_nonnull (need (fx, REVIEWS));

	/* an end of a refine which does not run changes nothing */
	post (fx, gs_msg_new_need_done (fx->key, 12345, TRUE));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);
}

static void
test_stale_after_op (Fixture       *fx,
		     gconstpointer  data)
{
	const GsCommand *refine;
	guint64 serial;
	guint64 job;

	refine = need (fx, REVIEWS);
	g_assert_nonnull (refine);
	serial = refine->need_serial;
	job = start_install (fx);

	/* the operation on the key ended while the refine ran: what the
	 * refine read may be out of date */
	post (fx, gs_msg_new_job_op_done (job, fx->key, NULL));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);
	post (fx, gs_msg_new_need_done (fx->key, serial, TRUE));
	g_assert_cmpint (status (fx, REVIEWS), !=, GS_NEED_STATUS_LOADING);
	refine = need (fx, REVIEWS);
	g_assert_nonnull (refine);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);

	/* one asked for after it is current */
	done (fx, refine, TRUE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
	g_assert_null (need (fx, REVIEWS));
}

static void
test_stale_in_batch (Fixture       *fx,
		     gconstpointer  data)
{
	/* a refine asked for in the batch of a change runs after it, so it
	 * reads what changed */
	guint64 serial;

	post_two (fx, gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->key, REVIEWS),
		  gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_cmpuint (fx->commands->len, ==, 1);
	serial = last_refine (fx)->need_serial;

	post (fx, gs_msg_new_need_done (fx->key, serial, TRUE));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
	g_assert_null (need (fx, REVIEWS));
}

static void
test_batch (Fixture       *fx,
	    gconstpointer  data)
{
	/* two needs in one batch: the second reads the first's refine
	 * through the patch */
	post_two (fx, gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->key, SIZE),
		  gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->key, SIZE));
	g_assert_cmpuint (fx->commands->len, ==, 1);
}

static void
test_merge (Fixture       *fx,
	    gconstpointer  data)
{
	/* needs of one key with different fields in one batch: one refine
	 * of all of them */
	const GsCommand *refine;
	guint64 serial;

	post_two (fx, gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->key, SIZE),
		  gs_msg_new_need_watch (GS_NEED_OP_WATCH, fx->key, REVIEWS));
	g_assert_cmpuint (fx->commands->len, ==, 1);
	refine = g_ptr_array_index (fx->commands, 0);
	g_assert_cmpint (refine->type, ==, GS_COMMAND_REFINE);
	g_assert_cmpuint (refine->flags, ==, SIZE | REVIEWS);
	serial = refine->need_serial;

	/* each need waits for it, and its end answers them all */
	g_assert_null (need (fx, SIZE | REVIEWS));
	g_assert_cmpint (status (fx, SIZE | REVIEWS), ==, GS_NEED_STATUS_LOADING);
	post (fx, gs_msg_new_need_done (fx->key, serial, TRUE));
	g_assert_cmpint (status (fx, SIZE | REVIEWS), ==, GS_NEED_STATUS_READY);

	/* the next batch asks for a refine of its own */
	g_assert_nonnull (need (fx, GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME));
}

static gboolean
details_failed (GsAppState   state,
		gboolean     parental_filter,
		GsNeedStatus fast)
{
	return gs_compute_details_failed (AS_COMPONENT_KIND_DESKTOP_APP, state, parental_filter, fast);
}

static void
test_details_failed (void)
{
	/* the spinner until the fast fields are settled */
	g_assert_false (details_failed (GS_APP_STATE_UNKNOWN, FALSE, GS_NEED_STATUS_NEVER));
	g_assert_false (details_failed (GS_APP_STATE_UNKNOWN, FALSE, GS_NEED_STATUS_LOADING));
	g_assert_false (details_failed (GS_APP_STATE_AVAILABLE, FALSE, GS_NEED_STATUS_READY));
	g_assert_false (details_failed (GS_APP_STATE_AVAILABLE, FALSE, GS_NEED_STATUS_REFRESHING));

	/* a refine which failed shows what is known */
	g_assert_false (details_failed (GS_APP_STATE_INSTALLED, FALSE, GS_NEED_STATUS_FAILED));

	/* an app the plugins could not say what it is */
	g_assert_true (details_failed (GS_APP_STATE_UNKNOWN, FALSE, GS_NEED_STATUS_READY));
	g_assert_true (details_failed (GS_APP_STATE_UNKNOWN, FALSE, GS_NEED_STATUS_FAILED));
	g_assert_true (gs_compute_details_failed (AS_COMPONENT_KIND_UNKNOWN, GS_APP_STATE_AVAILABLE, FALSE,
						  GS_NEED_STATUS_READY));

	/* one not suitable for the user looks as if it does not exist,
	 * unless it is installed */
	g_assert_true (details_failed (GS_APP_STATE_AVAILABLE, TRUE, GS_NEED_STATUS_READY));
	g_assert_false (details_failed (GS_APP_STATE_INSTALLED, TRUE, GS_NEED_STATUS_READY));
	g_assert_false (details_failed (GS_APP_STATE_UPDATABLE, TRUE, GS_NEED_STATUS_READY));
	g_assert_false (details_failed (GS_APP_STATE_REMOVING, TRUE, GS_NEED_STATUS_READY));
	g_assert_false (details_failed (GS_APP_STATE_AVAILABLE, TRUE, GS_NEED_STATUS_LOADING));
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

/* Posts a watch, or with @unwatch an unwatch, of @fx's key; returns the
 * refine it asked for, if any. */
static const GsCommand *
watch (Fixture                    *fx,
       GsPluginRefineRequireFlags  flags,
       gboolean                    unwatch)
{
	post (fx, gs_msg_new_need_watch (unwatch ? GS_NEED_OP_UNWATCH : GS_NEED_OP_WATCH,
					 fx->key, flags));
	return last_refine (fx);
}

static void
test_watch_meta (Fixture       *fx,
		 gconstpointer  data)
{
	const GsCommand *refine = watch (fx, REVIEWS, FALSE);
	guint64 serial;

	/* a watch is a need */
	g_assert_nonnull (refine);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);
	done (fx, refine, TRUE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);

	/* the metadata changed: refined again in the same commit, what was
	 * read is shown meanwhile */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	refine = last_refine (fx);
	g_assert_nonnull (refine);
	serial = refine->need_serial;
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_REFRESHING);
	post (fx, gs_msg_new_need_done (fx->key, serial, TRUE));
	g_assert_null (last_refine (fx));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);

	/* a change of the installation alone is not one of the fields, and
	 * the key has no record to look up (test_watch_install()) */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_null (last_refine (fx));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
}

static void
test_watch_op (Fixture       *fx,
	       gconstpointer  data)
{
	const GsCommand *refine = watch (fx, REVIEWS, FALSE);
	guint64 job;

	done (fx, refine, TRUE);
	job = start_install (fx);
	g_assert_null (last_refine (fx));

	/* the operation on the key ended: refined again */
	post (fx, gs_msg_new_job_op_done (job, fx->key, NULL));
	refine = last_refine (fx);
	g_assert_nonnull (refine);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_REFRESHING);
	done (fx, refine, TRUE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
}

static void
test_watch_one_at_a_time (Fixture       *fx,
			  gconstpointer  data)
{
	const GsCommand *refine = watch (fx, REVIEWS, FALSE);
	guint64 serial = refine->need_serial;

	/* changes while the refine runs ask for no second one */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_null (last_refine (fx));
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_null (last_refine (fx));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_LOADING);

	/* but one more once it ended, as it read the old metadata */
	post (fx, gs_msg_new_need_done (fx->key, serial, TRUE));
	refine = last_refine (fx);
	g_assert_nonnull (refine);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_REFRESHING);
	done (fx, refine, TRUE);
	g_assert_null (last_refine (fx));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
}

static void
test_watch_failed (Fixture       *fx,
		   gconstpointer  data)
{
	const GsCommand *refine = watch (fx, REVIEWS, FALSE);

	/* a failure is not asked for again at once, which would loop */
	done (fx, refine, FALSE);
	g_assert_null (last_refine (fx));
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_FAILED);

	/* but once the fields go stale */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_nonnull (last_refine (fx));
}

static void
test_watch_merge (Fixture       *fx,
		  gconstpointer  data)
{
	const GsCommand *refine;

	/* a view watches two needs of the key, as the details page does */
	done (fx, watch (fx, SIZE, FALSE), TRUE);
	done (fx, watch (fx, REVIEWS, FALSE), TRUE);

	/* both go stale at once: one refine of both */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	refine = last_refine (fx);
	g_assert_nonnull (refine);
	g_assert_cmpuint (refine->flags, ==, SIZE | REVIEWS);
	done (fx, refine, TRUE);
	g_assert_cmpint (status (fx, SIZE), ==, GS_NEED_STATUS_READY);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
}

static void
test_unwatch (Fixture       *fx,
	      gconstpointer  data)
{
	/* watched twice, as by two views */
	done (fx, watch (fx, REVIEWS, FALSE), TRUE);
	g_assert_null (watch (fx, REVIEWS, FALSE));

	/* one stops watching: still asked for again */
	watch (fx, REVIEWS, TRUE);
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	done (fx, last_refine (fx), TRUE);

	/* both stopped: nothing is asked for, and what was read is not kept
	 * once it is stale */
	watch (fx, REVIEWS, TRUE);
	g_assert_cmpint (status (fx, REVIEWS), ==, GS_NEED_STATUS_READY);
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_null (last_refine (fx));
	g_assert_null (gs_state_lookup_need (fx->state, fx->key));
}

/* The lookups of @fx's key the last commit asked for; they wait for the
 * change to settle */
static guint
n_lookups (Fixture *fx)
{
	guint n = 0;

	for (guint i = 0; i < fx->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (fx->commands, i);

		if (command->type != GS_COMMAND_LOOKUP_STATE || command->key != fx->key)
			continue;
		g_assert_true (command->settle);
		n++;
	}
	return n;
}

/* A change of the installation of the source of a key a view watches, as
 * when its repository is disabled, looks the key up: once per batch, and
 * not for a change of another source or an operation's own */
static void
test_watch_install (Fixture       *fx,
		    gconstpointer  data)
{
	GsGens gens = { 0, 0 };
	guint64 job;

	/* a key nothing watches is not looked up */
	post (fx, facts_msg (fx, &gens, 0, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_lookups (fx), ==, 0);

	done (fx, watch (fx, REVIEWS, FALSE), TRUE);
	post (fx, gs_msg_new_source_changed (SOURCE + 1, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_lookups (fx), ==, 0);

	/* the watched key of the source is looked up, and no field of the
	 * need is refined for it */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_lookups (fx), ==, 1);
	g_assert_null (last_refine (fx));

	/* once for a batch of changes */
	post_two (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL),
		  gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_lookups (fx), ==, 1);

	/* a change an operation on the source makes is left to the lookup
	 * at its end */
	job = start_install (fx);
	g_assert_cmpuint (job, !=, 0);
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_lookups (fx), ==, 0);
}

static void
test_store_need (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	g_autoptr(GRefString) key = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						    "flathub", "org.example.App", "stable");
	guint n_refines = 0;

	g_signal_connect (store, "committed", G_CALLBACK (count_refines_cb), &n_refines);

	/* two views need the same app in one frame */
	gs_store_watch_need (store, key, NULL, PERMISSIONS | SIZE);
	gs_store_watch_need (store, key, NULL, SIZE);
	gs_store_flush (store);
	g_assert_cmpuint (n_refines, ==, 1);

	/* and another in the next frame */
	gs_store_watch_need (store, key, NULL, SIZE);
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
	g_test_add ("/store-need/facts-keep-inflight", Fixture, NULL, fixture_setup, test_facts_keep_inflight, fixture_teardown);
	g_test_add ("/store-need/out-of-record", Fixture, NULL, fixture_setup, test_out_of_record, fixture_teardown);
	g_test_add ("/store-need/failure-ends", Fixture, NULL, fixture_setup, test_failure_ends, fixture_teardown);
	g_test_add ("/store-need/cancelled-ends", Fixture, NULL, fixture_setup, test_cancelled_ends, fixture_teardown);
	g_test_add ("/store-need/stale-after-op", Fixture, NULL, fixture_setup, test_stale_after_op, fixture_teardown);
	g_test_add ("/store-need/stale-in-batch", Fixture, NULL, fixture_setup, test_stale_in_batch, fixture_teardown);
	g_test_add ("/store-need/batch", Fixture, NULL, fixture_setup, test_batch, fixture_teardown);
	g_test_add ("/store-need/merge", Fixture, NULL, fixture_setup, test_merge, fixture_teardown);
	g_test_add ("/store-need/watch-meta", Fixture, NULL, fixture_setup, test_watch_meta, fixture_teardown);
	g_test_add ("/store-need/watch-op", Fixture, NULL, fixture_setup, test_watch_op, fixture_teardown);
	g_test_add ("/store-need/watch-one-at-a-time", Fixture, NULL, fixture_setup, test_watch_one_at_a_time, fixture_teardown);
	g_test_add ("/store-need/watch-failed", Fixture, NULL, fixture_setup, test_watch_failed, fixture_teardown);
	g_test_add ("/store-need/watch-merge", Fixture, NULL, fixture_setup, test_watch_merge, fixture_teardown);
	g_test_add ("/store-need/unwatch", Fixture, NULL, fixture_setup, test_unwatch, fixture_teardown);
	g_test_add ("/store-need/watch-install", Fixture, NULL, fixture_setup, test_watch_install, fixture_teardown);
	g_test_add_func ("/store-need/store", test_store_need);
	g_test_add_func ("/store-need/details-failed", test_details_failed);

	return g_test_run ();
}
