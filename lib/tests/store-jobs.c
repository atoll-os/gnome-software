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
#include "gs-store-runner.h"

#define SOURCE 1

typedef struct {
	GsState *state;
	GsPatch *patch;
	GPtrArray *commands;	/* (element-type GsCommand), of the last commit */
	guint job_kinds;	/* of the last commit */
	GPtrArray *ended;	/* (owned) (nullable) (element-type GsJobEnd), of the last commit */
	GArray *refused;	/* (owned) (nullable) (element-type guint64), of the last commit */
} Fixture;

static GRefString *
key_n (guint n)
{
	g_autofree gchar *id = g_strdup_printf ("org.example.App%u", n);

	return gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
			       "flathub", id, "stable");
}

static GPtrArray *
keys (guint n, ...)
{
	GPtrArray *array = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	va_list args;

	va_start (args, n);
	for (guint i = 0; i < n; i++)
		g_ptr_array_add (array, key_n (va_arg (args, guint)));
	va_end (args);
	return array;
}

static GsAppFacts *
facts_for (guint key, GsProvenance provenance, guint32 gen, GsAppState presence)
{
	g_autoptr(GRefString) k = key_n (key);
	GsAppFacts *facts = gs_app_facts_new (k, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
					      gs_app_install_new (gen, provenance, presence));

	facts->source = SOURCE;
	return facts;
}

/* What a list read of an operating system of @key */
static GsMsg *
os_facts_msg (guint key, GsAppState presence)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	g_autoptr(GRefString) k = key_n (key);
	GsAppFacts *os = gs_app_facts_new (k, AS_COMPONENT_KIND_OPERATING_SYSTEM, 0, NULL,
					   gs_app_install_new (0, GS_PROVENANCE_CARRIED, presence));
	GsGens gens = { 0, 0 };

	os->source = SOURCE;
	g_ptr_array_add (facts, os);
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

static GsMsg *
facts_msg (guint key, GsProvenance provenance, guint32 gen, GsAppState presence)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsGens gens = { 0, gen };

	g_ptr_array_add (facts, facts_for (key, provenance, gen, presence));
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

/* Reduces @msg (transfer full) alone and commits it; the commands it asked
 * for are in @fx->commands. */
static void
post (Fixture *fx, GsMsg *msg)
{
	g_autoptr(GsMsg) owned = msg;
	GPtrArray *commands = gs_patch_get_commands (fx->patch);
	g_autoptr(GsChangeset) changes = NULL;

	g_ptr_array_set_size (commands, 0);
	gs_reduce (fx->state, owned, fx->patch);
	changes = gs_state_apply (fx->state, fx->patch);
	fx->commands = commands;
	fx->job_kinds = changes->job_kinds;
	g_clear_pointer (&fx->ended, g_ptr_array_unref);
	fx->ended = g_steal_pointer (&changes->ended);
	g_clear_pointer (&fx->refused, g_array_unref);
	fx->refused = g_steal_pointer (&changes->refused);
}

static guint
n_commands (Fixture *fx, GsCommandType type)
{
	guint n = 0;

	for (guint i = 0; i < fx->commands->len; i++) {
		if (((GsCommand *) g_ptr_array_index (fx->commands, i))->type == type)
			n++;
	}
	return n;
}

static guint64
job_of (Fixture *fx, guint key)
{
	g_autoptr(GRefString) k = key_n (key);
	const GsJobRecord *job = gs_state_lookup_job_for_key (fx->state, k, NULL);

	return (job != NULL) ? job->id : 0;
}

static GsAppState
state_of (Fixture *fx, guint key)
{
	g_autoptr(GRefString) k = key_n (key);
	const GsOpState *op = NULL;
	const GsJobRecord *job = gs_state_lookup_job_for_key (fx->state, k, &op);

	return gs_compute_state (gs_state_lookup_record (fx->state, k), job, op);
}

static GsAppActions
actions_of (Fixture *fx, guint key)
{
	g_autoptr(GRefString) k = key_n (key);
	const GsOpState *op = NULL;
	const GsJobRecord *job = gs_state_lookup_job_for_key (fx->state, k, &op);

	return gs_compute_actions (gs_state_lookup_record (fx->state, k), job, op);
}

static void
fixture_setup (Fixture *fx, gconstpointer data)
{
	fx->state = gs_state_new ();
	fx->patch = gs_patch_new ();
	/* two available apps and an installed one, all of one source */
	post (fx, facts_msg (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_AVAILABLE));
	post (fx, facts_msg (2, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_AVAILABLE));
	post (fx, facts_msg (3, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED));
}

static void
fixture_teardown (Fixture *fx, gconstpointer data)
{
	g_clear_pointer (&fx->ended, g_ptr_array_unref);
	g_clear_pointer (&fx->refused, g_array_unref);
	gs_patch_free (fx->patch);
	gs_state_free (fx->state);
}

static void
test_install_runs (Fixture *fx, gconstpointer data)
{
	g_assert_cmpint (actions_of (fx, 1), ==, GS_APP_ACTIONS_INSTALL);

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 1);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_INSTALLING);
	g_assert_cmpint (actions_of (fx, 1), ==,
			 GS_APP_ACTIONS_CANCEL | GS_APP_ACTIONS_CANCEL_SENSITIVE | GS_APP_ACTIONS_PENDING);

	post (fx, gs_msg_new_job_op_started (job_of (fx, 1), key_n (1), GS_OP_TYPE_INSTALL));
	g_assert_cmpint (actions_of (fx, 1), ==, GS_APP_ACTIONS_CANCEL | GS_APP_ACTIONS_CANCEL_SENSITIVE);
}

static void
test_one_install_per_app (Fixture *fx, gconstpointer data)
{
	/* R3: a second install of an app being installed starts nothing */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);
	g_assert_cmpuint (gs_state_get_n_jobs (fx->state), ==, 1);
}

static void
test_jobs_run_at_once (Fixture *fx, gconstpointer data)
{
	guint64 first;

	/* the plugin runs the operations one at a time; a job runs at once and
	 * its operation shows as pending until the plugin starts it */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	first = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (first, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 1);
	g_assert_true (actions_of (fx, 2) & GS_APP_ACTIONS_PENDING);
	g_assert_false (actions_of (fx, 1) & GS_APP_ACTIONS_PENDING);

	post (fx, gs_msg_new_job_op_started (job_of (fx, 2), key_n (2), GS_OP_TYPE_INSTALL));
	g_assert_false (actions_of (fx, 2) & GS_APP_ACTIONS_PENDING);
}

static void
test_uninstall_unstarted (Fixture *fx, gconstpointer data)
{
	guint64 second;

	/* R2: uninstalling an app whose install the plugin has not started
	 * cancels the install, and runs no uninstall */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	post (fx, gs_msg_new_job_op_started (job_of (fx, 1), key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	second = job_of (fx, 2);
	post (fx, gs_msg_new_intent (GS_INTENT_UNINSTALL, keys (1, 2), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_CANCEL_JOB), ==, 1);
	g_assert_cmpuint (gs_state_get_n_jobs (fx->state), ==, 2);

	/* the cancelled job ends; its operation never started, so nothing is
	 * looked up and the app is as it was */
	post (fx, gs_msg_new_job_finished (second, 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 0);
	g_assert_cmpint (state_of (fx, 2), ==, GS_APP_STATE_AVAILABLE);
}

static void
test_cancel (Fixture *fx, gconstpointer data)
{
	guint64 running;
	g_autoptr(GRefString) k1 = key_n (1);

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	running = job_of (fx, 1);

	/* a job queued for the network is removed */
	post (fx, gs_msg_new_environment (FALSE, FALSE));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	g_assert_cmpint (state_of (fx, 2), ==, GS_APP_STATE_QUEUED_FOR_INSTALL);
	post (fx, gs_msg_new_intent (GS_INTENT_CANCEL, NULL, job_of (fx, 2)));
	g_assert_cmpuint (job_of (fx, 2), ==, 0);
	g_assert_cmpint (state_of (fx, 2), ==, GS_APP_STATE_AVAILABLE);

	/* a running one is cancelled; its progress no longer counts */
	post (fx, gs_msg_new_job_op_started (running, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_progress (running, key_n (1), 10, TRUE));
	post (fx, gs_msg_new_intent (GS_INTENT_CANCEL, NULL, running));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_CANCEL_JOB), ==, 1);
	g_assert_cmpint (gs_state_lookup_job (fx->state, running)->status, ==, GS_JOB_CANCELLING);
	g_assert_false (actions_of (fx, 1) & GS_APP_ACTIONS_CANCEL_SENSITIVE);
	post (fx, gs_msg_new_job_progress (running, key_n (1), 50, TRUE));
	g_assert_cmpuint (gs_state_lookup_job (fx->state, running)->ops != NULL, ==, TRUE);
	g_assert_cmpuint (gs_job_record_get_op (gs_state_lookup_job (fx->state, running), k1)->progress, ==, 10);

	/* the cancelled job ends; its app was never done, so it is looked up
	 * at a new install generation, which the operation may have changed */
	post (fx, gs_msg_new_job_finished (running, 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 1);
	{
		GsGens gens;

		gs_state_get_gens (fx->state, SOURCE, &gens);
		g_assert_cmpuint (gens.install, ==, 1);
	}
}

/* A failure reported for an operation which started does not overwrite
 * what it reported, and the end of a job drops the operations which never
 * started, as of an app nothing returned */
static void
test_failed_job (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) k1 = key_n (1);
	g_autoptr(GRefString) k2 = key_n (2);
	g_autoptr(GRefString) k3 = key_n (3);
	const GsJobRecord *record;
	guint64 job;

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (3, 1, 2, 3), 0));
	job = job_of (fx, 1);
	g_assert_cmpuint (job_of (fx, 2), ==, job);
	g_assert_cmpuint (job_of (fx, 3), ==, job);

	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	post (fx, gs_msg_new_job_op_failed (job, k1));
	record = gs_state_lookup_job (fx->state, job);
	g_assert_cmpint (gs_job_record_get_op (record, k1)->status, ==, GS_OP_DONE);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_INSTALLED);

	post (fx, gs_msg_new_job_op_started (job, k2, GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_failed (job, k2));
	record = gs_state_lookup_job (fx->state, job);
	g_assert_cmpint (gs_job_record_get_op (record, k2)->status, ==, GS_OP_RUNNING);

	/* the job fails: the started operation is looked up, the other
	 * one no longer shows */
	post (fx, gs_msg_new_job_finished (job, 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 1);
	record = gs_state_lookup_job (fx->state, job);
	g_assert_nonnull (record);
	g_assert_cmpint (gs_job_record_get_op (record, k2)->status, ==, GS_OP_DONE_AWAITING_FACTS);
	g_assert_cmpint (gs_job_record_get_op (record, k3)->status, ==, GS_OP_FAILED);
	g_assert_cmpuint (job_of (fx, 3), ==, 0);
}

static void
test_progress_never_goes_down (Fixture *fx, gconstpointer data)
{
	guint64 job;
	g_autoptr(GRefString) k1 = key_n (1);
	const GsOpState *op = NULL;

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_progress (job, key_n (1), 10, TRUE));
	post (fx, gs_msg_new_job_progress (job, key_n (1), 50, TRUE));
	post (fx, gs_msg_new_job_progress (job, key_n (1), 30, TRUE));
	gs_state_lookup_job_for_key (fx->state, k1, &op);
	g_assert_cmpuint (op->progress, ==, 50);
	g_assert_cmpuint (gs_compute_progress (gs_state_lookup_job (fx->state, job), op), ==, 50);
}

static void
test_install_done (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) k1 = key_n (1);
	const GsAppRecord *record;
	GsGens gens;
	guint64 job;

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));

	/* the app is installed as soon as its operation is, before the job ends */
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_INSTALLED);
	record = gs_state_lookup_record (fx->state, k1);
	g_assert_cmpint (record->install->provenance, ==, GS_PROVENANCE_OPERATION);
	gs_state_get_gens (fx->state, SOURCE, &gens);
	g_assert_cmpuint (gens.install, ==, 1);
	g_assert_cmpuint (record->install->gen, ==, 1);

	/* a refine which read the installation before still says available (R6) */
	post (fx, facts_msg (1, GS_PROVENANCE_LOOKUP, 0, GS_APP_STATE_AVAILABLE));
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_INSTALLED);

	post (fx, gs_msg_new_job_finished (job, 0));
	g_assert_cmpuint (gs_state_get_n_jobs (fx->state), ==, 0);
	g_assert_cmpint (actions_of (fx, 1), ==, GS_APP_ACTIONS_REMOVE);
}

static void
test_uninstall_awaits_lookup (Fixture *fx, gconstpointer data)
{
	guint64 job;
	GsGens gens;

	post (fx, gs_msg_new_intent (GS_INTENT_UNINSTALL, keys (1, 3), 0));
	job = job_of (fx, 3);
	post (fx, gs_msg_new_job_op_started (job, key_n (3), GS_OP_TYPE_REMOVE));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_REMOVING);

	/* done, presence unknown: a lookup is asked for and the app keeps
	 * showing the uninstall, never an unknown state (R7, I2) */
	post (fx, gs_msg_new_job_op_done (job, key_n (3), NULL));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 1);
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_REMOVING);
	post (fx, gs_msg_new_job_finished (job, 0));
	g_assert_nonnull (gs_state_lookup_job (fx->state, job));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_REMOVING);

	/* facts read before the operation, such as the job's own end, do
	 * not settle it */
	post (fx, facts_msg (3, GS_PROVENANCE_LOOKUP, 0, GS_APP_STATE_INSTALLED));
	g_assert_nonnull (gs_state_lookup_job (fx->state, job));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_REMOVING);

	/* the lookup lands: available, and the job is gone */
	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, facts_msg (3, GS_PROVENANCE_LOOKUP, gens.install, GS_APP_STATE_AVAILABLE));
	g_assert_null (gs_state_lookup_job (fx->state, job));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (actions_of (fx, 3), ==, GS_APP_ACTIONS_INSTALL);
}

static void
test_uninstall_shows_until_job_end (Fixture *fx, gconstpointer data)
{
	guint64 uninstall, install;
	GsGens gens;

	post (fx, gs_msg_new_intent (GS_INTENT_UNINSTALL, keys (1, 3), 0));
	uninstall = job_of (fx, 3);
	post (fx, gs_msg_new_job_op_started (uninstall, key_n (3), GS_OP_TYPE_REMOVE));

	/* the operation is done and the lookup lands while the job still
	 * runs, as Flatpak removes related refs and prunes the repository:
	 * the app is not gone yet, and keeps showing the uninstall, with no
	 * progress and nothing offered but Cancel */
	post (fx, gs_msg_new_job_op_done (uninstall, key_n (3), NULL));
	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, facts_msg (3, GS_PROVENANCE_LOOKUP, gens.install, GS_APP_STATE_AVAILABLE));
	g_assert_cmpuint (job_of (fx, 3), ==, uninstall);
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_REMOVING);
	g_assert_cmpint (actions_of (fx, 3) & ~GS_APP_ACTIONS_CANCEL_SENSITIVE, ==, GS_APP_ACTIONS_CANCEL);

	/* an install asked for meanwhile is what the app shows: it is still
	 * to come, the uninstall is done */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 3), 0));
	install = job_of (fx, 3);
	g_assert_cmpuint (install, !=, uninstall);
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_INSTALLING);
	g_assert_true (actions_of (fx, 3) & GS_APP_ACTIONS_PENDING);
	post (fx, gs_msg_new_intent (GS_INTENT_CANCEL, NULL, install));
	post (fx, gs_msg_new_job_finished (install, 0));
	g_assert_cmpuint (job_of (fx, 3), ==, uninstall);
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_REMOVING);

	/* the job ends: the app is gone, and can be installed again */
	post (fx, gs_msg_new_job_finished (uninstall, 0));
	g_assert_null (gs_state_lookup_job (fx->state, uninstall));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (actions_of (fx, 3), ==, GS_APP_ACTIONS_INSTALL);
}

static gboolean
result_has (Fixture *fx, const gchar *query, guint key)
{
	g_autoptr(GRefString) k = key_n (key);
	const GsResultSet *result = gs_state_lookup_result (fx->state, query);

	g_assert_nonnull (result);
	return g_ptr_array_find (result->keys, k, NULL);
}

static void
test_live_results (Fixture *fx, gconstpointer data)
{
	GsGens gens = { 0, 0 };
	guint64 job;

	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (1, 3), TRUE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));

	/* an install adds its app to the installed apps, without a load */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 3));
	g_assert_false (result_has (fx, GS_QUERY_FOR_UPDATE, 1));
	post (fx, gs_msg_new_job_finished (job, 0));

	/* a load which read the installation before the install is out of date */
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (1, 3), TRUE));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));

	/* an uninstall removes it at once, although its state is looked up */
	post (fx, gs_msg_new_intent (GS_INTENT_UNINSTALL, keys (1, 3), 0));
	job = job_of (fx, 3);
	post (fx, gs_msg_new_job_op_started (job, key_n (3), GS_OP_TYPE_REMOVE));
	post (fx, gs_msg_new_job_op_done (job, key_n (3), NULL));
	g_assert_false (result_has (fx, GS_QUERY_INSTALLED, 3));
	g_assert_false (result_has (fx, GS_QUERY_FOR_UPDATE, 3));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));
}

/* The download of a distro upgrade is a job like an install: it shows as
 * downloading with its progress, can be cancelled, and leaves the upgrade
 * as the plugin reported it. The upgrade is no app of the installation, so
 * the live results do not list it. */
static void
test_upgrade_download (Fixture *fx, gconstpointer data)
{
	GsGens gens = { 0, 0 };
	guint64 job;

	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (1, 3), TRUE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));

	post (fx, gs_msg_new_intent (GS_INTENT_DOWNLOAD_UPGRADE, keys (1, 1), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 1);
	job = job_of (fx, 1);
	g_assert_cmpint (gs_state_lookup_job (fx->state, job)->kind, ==, GS_JOB_KIND_UPGRADE_DOWNLOAD);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_DOWNLOADING);

	/* one download per upgrade */
	post (fx, gs_msg_new_intent (GS_INTENT_DOWNLOAD_UPGRADE, keys (1, 1), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);

	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_DOWNLOAD));
	post (fx, gs_msg_new_job_progress (job, key_n (1), 40, TRUE));
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_DOWNLOADING);
	g_assert_true (actions_of (fx, 1) & GS_APP_ACTIONS_CANCEL_SENSITIVE);

	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE)));
	post (fx, gs_msg_new_job_finished (job, 0));
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_UPDATABLE);
	g_assert_false (result_has (fx, GS_QUERY_INSTALLED, 1));
	g_assert_false (result_has (fx, GS_QUERY_FOR_UPDATE, 1));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 0);
}

/* The single end of the last commit */
static const GsJobEnd *
the_end (Fixture *fx)
{
	g_assert_nonnull (fx->ended);
	g_assert_cmpuint (fx->ended->len, ==, 1);
	return g_ptr_array_index (fx->ended, 0);
}

static void
test_kind_changes_installation (Fixture *fx, gconstpointer data)
{
	g_assert_true (gs_job_kind_changes_installation (GS_JOB_KIND_INSTALL));
	g_assert_true (gs_job_kind_changes_installation (GS_JOB_KIND_UNINSTALL));
	g_assert_true (gs_job_kind_changes_installation (GS_JOB_KIND_UPDATE));
	g_assert_false (gs_job_kind_changes_installation (GS_JOB_KIND_UPGRADE_DOWNLOAD));
	g_assert_false (gs_job_kind_changes_installation (GS_JOB_KIND_UPDATE_DOWNLOAD));
	g_assert_false (gs_job_kind_changes_installation (GS_JOB_KIND_UPGRADE_TRIGGER));
}

/* The commit of a job's end tells how it ended, although the job is gone
 * from the table by then; a commit in which no job ended tells nothing */
static void
test_job_end_outcome (Fixture *fx, gconstpointer data)
{
	g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "no space");
	g_autoptr(GObject) plugin_job = g_object_new (G_TYPE_OBJECT, NULL);
	const GsJobEnd *end;
	guint64 job;

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	g_assert_null (fx->ended);
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_ended (job, 0, GS_JOB_OUTCOME_FAILED, error, plugin_job));
	g_assert_null (gs_state_lookup_job (fx->state, job));
	end = the_end (fx);
	g_assert_cmpuint (end->id, ==, job);
	g_assert_cmpint (end->kind, ==, GS_JOB_KIND_INSTALL);
	g_assert_cmpint (end->outcome, ==, GS_JOB_OUTCOME_FAILED);
	g_assert_error (end->error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_assert_true (end->plugin_job == plugin_job);
	g_assert_cmpuint (end->keys->len, ==, 1);

	/* an unknown job ends without the views hearing of it */
	post (fx, gs_msg_new_job_finished (job, 0));
	g_assert_null (fx->ended);

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	post (fx, gs_msg_new_job_finished (job_of (fx, 2), 0));
	g_assert_cmpint (the_end (fx)->outcome, ==, GS_JOB_OUTCOME_OK);
	g_assert_null (the_end (fx)->error);
}

/* An intent which the store posted carries the id of the job it makes,
 * which the reducer gives the job, so the view knows it before the flush;
 * one which makes none, as every app has a job already, is refused by that
 * id in the commit */
static void
test_intent_job_id (Fixture *fx, gconstpointer data)
{
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 7));
	g_assert_cmpuint (job_of (fx, 1), ==, 7);
	g_assert_null (fx->refused);

	/* the reducer's own ids, of an intent without one, follow it */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	g_assert_cmpuint (job_of (fx, 2), ==, 8);

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (2, 1, 2), 9));
	g_assert_null (gs_state_lookup_job (fx->state, 9));
	g_assert_nonnull (fx->refused);
	g_assert_cmpuint (fx->refused->len, ==, 1);
	g_assert_cmpuint (g_array_index (fx->refused, guint64, 0), ==, 9);
	g_assert_cmpuint (job_of (fx, 1), ==, 7);
}

/* The download of updates is a job: its apps show as downloading with
 * their progress, and the download leaves them updatable, in the live
 * results, which stay current as a download installs nothing */
static void
test_update_download (Fixture *fx, gconstpointer data)
{
	GsGens gens = { 0, 0 };
	guint64 job;

	post (fx, facts_msg (3, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (1, 3), TRUE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));

	post (fx, gs_msg_new_intent (GS_INTENT_DOWNLOAD_UPDATES, keys (1, 3), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 1);
	job = job_of (fx, 3);
	g_assert_cmpint (gs_state_lookup_job (fx->state, job)->kind, ==, GS_JOB_KIND_UPDATE_DOWNLOAD);
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_DOWNLOADING);

	/* one download per update */
	post (fx, gs_msg_new_intent (GS_INTENT_DOWNLOAD_UPDATES, keys (1, 3), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);

	post (fx, gs_msg_new_job_op_started (job, key_n (3), GS_OP_TYPE_DOWNLOAD));
	post (fx, gs_msg_new_job_progress (job, key_n (3), 30, TRUE));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_DOWNLOADING);
	g_assert_true (actions_of (fx, 3) & GS_APP_ACTIONS_CANCEL_SENSITIVE);

	post (fx, gs_msg_new_job_op_done (job, key_n (3), facts_for (3, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE_LIVE)));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_UPDATABLE_LIVE);
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 3));
	g_assert_true (result_has (fx, GS_QUERY_FOR_UPDATE, 3));
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, GS_QUERY_FOR_UPDATE), fx->state));

	post (fx, gs_msg_new_job_ended (job, 0, GS_JOB_OUTCOME_OK, NULL, NULL));
	g_assert_cmpint (the_end (fx)->kind, ==, GS_JOB_KIND_UPDATE_DOWNLOAD);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 0);
}

/* Preparing the install of a downloaded upgrade is a job: the upgrade is
 * pending while it runs, whatever state the plugin passes through, can be
 * cancelled, and is ready to install again after a cancel */
static void
test_upgrade_trigger (Fixture *fx, gconstpointer data)
{
	guint64 job;

	post (fx, facts_msg (1, GS_PROVENANCE_OPERATION, 0, GS_APP_STATE_UPDATABLE));
	post (fx, gs_msg_new_intent (GS_INTENT_TRIGGER_UPGRADE, keys (1, 1), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 1);
	job = job_of (fx, 1);
	g_assert_cmpint (gs_state_lookup_job (fx->state, job)->kind, ==, GS_JOB_KIND_UPGRADE_TRIGGER);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_PENDING_INSTALL);

	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_PENDING_INSTALL);

	post (fx, gs_msg_new_intent (GS_INTENT_CANCEL, NULL, job));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_CANCEL_JOB), ==, 1);
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE)));
	post (fx, gs_msg_new_job_ended (job, 0, GS_JOB_OUTCOME_CANCELLED, NULL, NULL));
	g_assert_cmpint (the_end (fx)->outcome, ==, GS_JOB_OUTCOME_CANCELLED);
	g_assert_null (gs_state_lookup_job (fx->state, job));
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_UPDATABLE);
}

/* The key of the first command of @type of the last commit */
static GRefString *
command_key (Fixture *fx, GsCommandType type)
{
	for (guint i = 0; i < fx->commands->len; i++) {
		GsCommand *command = g_ptr_array_index (fx->commands, i);

		if (command->type == type)
			return command->key;
	}
	return NULL;
}

/* Downloads the upgrade of @key, which then has @presence, as the download
 * reports it or, if @looked_up, as the lookup after it tells */
static void
download_upgrade (Fixture *fx, guint key, GsAppState presence, gboolean looked_up)
{
	guint64 job;

	post (fx, gs_msg_new_intent (GS_INTENT_DOWNLOAD_UPGRADE, keys (1, key), 0));
	job = job_of (fx, key);
	post (fx, gs_msg_new_job_op_started (job, key_n (key), GS_OP_TYPE_DOWNLOAD));
	if (looked_up) {
		GsGens gens;

		post (fx, gs_msg_new_job_op_done (job, key_n (key), NULL));
		gs_state_get_gens (fx->state, SOURCE, &gens);
		post (fx, facts_msg (key, GS_PROVENANCE_LOOKUP, gens.install, presence));
	} else {
		post (fx, gs_msg_new_job_op_done (job, key_n (key), facts_for (key, GS_PROVENANCE_CARRIED, 0, presence)));
	}
	post (fx, gs_msg_new_job_finished (job, 0));
}

/* A downloaded distro upgrade is out of date once the updates changed: it
 * is available to download again. It is downloaded from the end of its
 * download until its presence changes otherwise or its install is
 * prepared, whatever the record looks like; not while a job runs on it */
static void
test_downloaded_upgrade_invalidated (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) upgrade = key_n (5);
	GsGens gens = { 0, 0 };
	guint64 job;

	post (fx, os_facts_msg (5, GS_APP_STATE_AVAILABLE));
	post (fx, os_facts_msg (6, GS_APP_STATE_UPDATABLE));
	post (fx, facts_msg (3, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (2, 3, 6), TRUE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 3, 6), TRUE));
	download_upgrade (fx, 5, GS_APP_STATE_UPDATABLE, FALSE);
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_UPDATABLE);

	/* the same updates again change nothing */
	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 6, 3), TRUE));
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_UPDATABLE);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);

	/* an update installed live leaves the updates; an operating system
	 * the plugin reports updatable is no download the store saw */
	post (fx, gs_msg_new_intent (GS_INTENT_UPDATE, keys (1, 3), 0));
	job = job_of (fx, 3);
	post (fx, gs_msg_new_job_op_started (job, key_n (3), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (3), facts_for (3, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	g_assert_false (result_has (fx, GS_QUERY_FOR_UPDATE, 3));
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (state_of (fx, 6), ==, GS_APP_STATE_UPDATABLE);
	/* and its object, which a plugin recovers after a failed download */
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 1);
	g_assert_true (command_key (fx, GS_COMMAND_RESET_UPGRADE) == upgrade);

	/* a list carries no presence over the one reset, and the reset is
	 * done with */
	post (fx, os_facts_msg (5, GS_APP_STATE_UPDATABLE));
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_AVAILABLE);
	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 6, 7), TRUE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);

	/* downloaded again, here as a lookup tells, and while its install is
	 * prepared, nothing resets it */
	download_upgrade (fx, 5, GS_APP_STATE_UPDATABLE, TRUE);
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_UPDATABLE);
	post (fx, gs_msg_new_intent (GS_INTENT_TRIGGER_UPGRADE, keys (1, 5), 0));
	job = job_of (fx, 5);
	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 6), TRUE));
	g_assert_false (result_has (fx, GS_QUERY_FOR_UPDATE, 2));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);
	post (fx, gs_msg_new_job_ended (job, 0, GS_JOB_OUTCOME_CANCELLED, NULL, NULL));
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_UPDATABLE);

	/* a new list of other updates resets it */
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 2, 6), TRUE));
	g_assert_true (result_has (fx, GS_QUERY_FOR_UPDATE, 2));
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 1);

	/* an upgrade whose install was prepared is no download to reset */
	download_upgrade (fx, 5, GS_APP_STATE_UPDATABLE, FALSE);
	post (fx, gs_msg_new_intent (GS_INTENT_TRIGGER_UPGRADE, keys (1, 5), 0));
	job = job_of (fx, 5);
	post (fx, gs_msg_new_job_op_started (job, key_n (5), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (5), facts_for (5, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE)));
	post (fx, gs_msg_new_job_finished (job, 0));
	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 6), TRUE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_UPDATABLE);

	/* nor is one a lookup found available after its download */
	download_upgrade (fx, 5, GS_APP_STATE_AVAILABLE, TRUE);
	gs_state_get_gens (fx->state, SOURCE, &gens);
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_AVAILABLE);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 2, 6), TRUE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);
}

/* An upgrade a previous run of the application downloaded is one too: the
 * list of the distro upgrades reports it updatable, and a change of the
 * updates resets it. An operating system another list reports updatable
 * is none, and the list of the upgrades does not undo the reset */
static void
test_upgrade_downloaded_before (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) upgrade = key_n (5);
	GsGens gens = { 0, 0 };
	GsMsg *msg;

	post (fx, os_facts_msg (6, GS_APP_STATE_UPDATABLE));
	msg = os_facts_msg (5, GS_APP_STATE_UPDATABLE);
	msg->facts.upgrades = TRUE;
	post (fx, msg);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);

	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 3, 2), TRUE));
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (state_of (fx, 6), ==, GS_APP_STATE_UPDATABLE);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 1);
	g_assert_true (command_key (fx, GS_COMMAND_RESET_UPGRADE) == upgrade);

	/* the plugin's stale presence, listed again, marks nothing */
	msg = os_facts_msg (5, GS_APP_STATE_UPDATABLE);
	msg->facts.upgrades = TRUE;
	post (fx, msg);
	g_assert_cmpint (state_of (fx, 5), ==, GS_APP_STATE_AVAILABLE);
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RESET_UPGRADE), ==, 0);
}

static void
test_lookup_keeps_results_live (Fixture *fx, gconstpointer data)
{
	GsGens gens = { 0, 0 };

	post (fx, facts_msg (3, GS_PROVENANCE_LOOKUP, 0, GS_APP_STATE_UPDATABLE_LIVE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (1, 3), TRUE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));

	/* the end of an update the store did not observe looks the app up */
	post (fx, facts_msg (3, GS_PROVENANCE_LOOKUP, 0, GS_APP_STATE_INSTALLED));
	g_assert_false (result_has (fx, GS_QUERY_FOR_UPDATE, 3));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 3));

	/* a list carries what a plugin's object says, which is not a lookup */
	post (fx, facts_msg (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED));
	g_assert_false (result_has (fx, GS_QUERY_INSTALLED, 1));
}

/* What a lookup the store asked for found: installed, not knowing whether
 * an update is available, as Flatpak's */
static GsMsg *
check_lookup_msg (guint key, guint32 gen)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsGens gens = { 0, gen };
	GsAppFacts *f = facts_for (key, GS_PROVENANCE_LOOKUP, gen, GS_APP_STATE_INSTALLED);

	f->install->update_unknown = TRUE;
	g_ptr_array_add (facts, f);
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

/* What a list of updates read: an update */
static GsMsg *
listed_update_msg (guint key, guint32 gen)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsGens gens = { 0, gen };
	GsAppFacts *f = facts_for (key, GS_PROVENANCE_CARRIED, gen, GS_APP_STATE_UPDATABLE_LIVE);

	f->install->from_update_list = TRUE;
	g_ptr_array_add (facts, f);
	return gs_msg_new_facts (SOURCE, &gens, facts);
}

/* A lookup the store asked for does not refute an update the list of
 * updates names (fork issue #66): the update stays listed and its record
 * an update, also when the lookup came first. Once the list no longer
 * names the key, the lookup applies, as after an update made elsewhere. */
static void
test_check_lookup_keeps_update (Fixture *fx, gconstpointer data)
{
	GsGens gens = { 0, 0 };

	post (fx, listed_update_msg (3, 0));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (1, 3), TRUE));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (1, 3), TRUE));

	post (fx, check_lookup_msg (3, 0));
	g_assert_true (result_has (fx, GS_QUERY_FOR_UPDATE, 3));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_UPDATABLE_LIVE);

	/* the lookup first: the update the list reports refines it */
	post (fx, check_lookup_msg (4, 0));
	g_assert_cmpint (state_of (fx, 4), ==, GS_APP_STATE_INSTALLED);
	post (fx, facts_msg (4, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_UPDATABLE_LIVE));
	g_assert_cmpint (state_of (fx, 4), ==, GS_APP_STATE_INSTALLED);
	post (fx, listed_update_msg (4, 0));
	g_assert_cmpint (state_of (fx, 4), ==, GS_APP_STATE_UPDATABLE_LIVE);

	/* nor does another list, as the installed apps at a newer generation */
	post (fx, facts_msg (3, GS_PROVENANCE_CARRIED, 1, GS_APP_STATE_INSTALLED));
	g_assert_true (result_has (fx, GS_QUERY_FOR_UPDATE, 3));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_UPDATABLE_LIVE);

	/* but an operation does */
	post (fx, facts_msg (1, GS_PROVENANCE_OPERATION, 1, GS_APP_STATE_INSTALLED));
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (2, 1, 3), TRUE));
	post (fx, facts_msg (1, GS_PROVENANCE_OPERATION, 2, GS_APP_STATE_INSTALLED));
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_INSTALLED);

	/* the list no longer names 3: a lookup applies again */
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_FOR_UPDATE, keys (0), TRUE));
	post (fx, check_lookup_msg (3, 0));
	g_assert_cmpint (state_of (fx, 3), ==, GS_APP_STATE_INSTALLED);
}

static guint
n_runs (Fixture *fx, const gchar *query)
{
	guint n = 0;

	for (guint i = 0; i < fx->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (fx->commands, i);

		if (command->type == GS_COMMAND_RUN_QUERY && g_str_equal (command->key, query))
			n++;
	}
	return n;
}

#define OTHER_QUERY "keywords=example"
#define INSTALL_QUERY "alternate-of=example"

/* A load of @query starts and returns @keys (transfer full), read at the
 * current generations */
static void
load (Fixture *fx, const gchar *query, gboolean installed, GPtrArray *keys)
{
	g_autoptr(GArray) all = gs_state_dup_gens (fx->state);
	GsGens gens = { gs_gens_array_sum_meta (all), gs_gens_array_sum_install (all) };

	post (fx, gs_msg_new_result_started (query, installed));
	post (fx, gs_msg_new_result (SOURCE, &gens, query, keys, installed));
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, query), fx->state));
}

static void
watch_loaded (Fixture *fx, const gchar *query, gboolean installed, GPtrArray *keys)
{
	post (fx, gs_msg_new_watch (query, installed, GS_QUERY_PRIORITY_BACKGROUND));
	load (fx, query, installed, keys);
}

/* The serial of the refine the last commit asked for, or 0 */
static guint64
refine_serial (Fixture *fx)
{
	for (guint i = 0; i < fx->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (fx->commands, i);

		if (command->type == GS_COMMAND_REFINE)
			return command->need_serial;
	}
	return 0;
}

/* The source's reload after an install the store observed changes nothing
 * the live results do not have: they are not loaded again. Its metadata
 * part is no change either: a result which selects by the catalogues alone
 * is not loaded again, and what a view needs of another app does not go
 * stale. The other watched results which select by the installation are
 * loaded again */
static void
test_own_change_keeps_live_results (Fixture *fx, gconstpointer data)
{
	g_autoptr(GRefString) other = key_n (2);
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	watch_loaded (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));
	watch_loaded (fx, OTHER_QUERY, FALSE, keys (2, 1, 2));
	watch_loaded (fx, INSTALL_QUERY, FALSE, keys (1, 2));
	post (fx, gs_msg_new_need_watch (GS_NEED_OP_WATCH, other, GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION));
	post (fx, gs_msg_new_need_done (other, refine_serial (fx), TRUE));
	g_assert_cmpint (gs_need_entry_get_status (gs_state_lookup_need (fx->state, other),
						   GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION), ==,
			 GS_NEED_STATUS_READY);

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));

	/* a plugin's reload carries metadata and installation */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 0);
	g_assert_cmpuint (n_runs (fx, OTHER_QUERY), ==, 0);
	g_assert_cmpuint (n_runs (fx, INSTALL_QUERY), ==, 1);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_REFINE), ==, 0);
	g_assert_false (gs_result_set_is_stale (gs_state_lookup_result (fx->state, OTHER_QUERY), fx->state));
	g_assert_cmpint (gs_need_entry_get_status (gs_state_lookup_need (fx->state, other),
						   GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION), ==,
			 GS_NEED_STATUS_READY);
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));
	g_assert_false (gs_result_set_is_stale (gs_state_lookup_result (fx->state, GS_QUERY_FOR_UPDATE), fx->state));

	/* so does a plugin the reload reaches, and a burst of them */
	post (fx, gs_msg_new_source_changed_by (SOURCE + 1, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL, SOURCE, 0));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 0);
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));

	/* a change of the metadata alone is no operation's */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_true (gs_result_set_is_stale (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));
}

/* A change of the installation while no operation runs, as another program
 * installing an app, loads the live results again; so does one of another
 * source than the operation's, and one while an operation only waits */
static void
test_other_change_loads_live_results (Fixture *fx, gconstpointer data)
{
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	watch_loaded (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* an install which the plugin has not started */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* a source which runs no operation, while another one does */
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_source_changed (SOURCE + 1, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* the job ended and was settled before the change was requested: it
	 * is not its own */
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	post (fx, gs_msg_new_job_finished (job, 0));
	g_assert_cmpuint (gs_state_get_n_jobs (fx->state), ==, 0);
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
}

/* Another program installs an app while an install of the store's runs:
 * the load for the other change was dispatched before the operation
 * ended, so it is out of date when it arrives, and the operation does not
 * make the stale result current, so the load runs again rather than the
 * other app being lost */
static void
test_own_change_keeps_other_change (Fixture *fx, gconstpointer data)
{
	g_autoptr(GArray) all = NULL;
	GsGens gens;
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));

	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	post (fx, gs_msg_new_result_started (GS_QUERY_INSTALLED, TRUE));
	all = gs_state_dup_gens (fx->state);
	gens.meta = gs_gens_array_sum_meta (all);
	gens.install = gs_gens_array_sum_install (all);

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));
	g_assert_true (gs_result_set_is_stale (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));

	/* the load read the other program's app, not the store's */
	post (fx, gs_msg_new_result (SOURCE, &gens, GS_QUERY_INSTALLED, keys (2, 2, 3), TRUE));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (3, 1, 2, 3));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 2));
}

/* An install which reports no presence has its app looked up, which adds
 * it to the installed apps: the live results are not loaded for it, nor
 * for the plugin's reload */
static void
test_own_change_after_lookup (Fixture *fx, gconstpointer data)
{
	GsGens gens;
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	watch_loaded (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), NULL));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_LOOKUP_STATE), ==, 1);
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));
	g_assert_false (result_has (fx, GS_QUERY_INSTALLED, 1));

	post (fx, gs_msg_new_job_finished (job, 0));
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 0);

	gs_state_get_gens (fx->state, SOURCE, &gens);
	post (fx, facts_msg (1, GS_PROVENANCE_LOOKUP, gens.install, GS_APP_STATE_INSTALLED));
	g_assert_null (gs_state_lookup_job (fx->state, job));
	g_assert_true (result_has (fx, GS_QUERY_INSTALLED, 1));
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));
}

/* The plugin reports the change after the job ended, as a reload from an
 * idle or a file monitor: a report of a change requested by the job's end
 * is the job's own, however late it comes; one requested after it, or of
 * an unknown request, is another's */
static void
test_own_change_after_job (Fixture *fx, gconstpointer data)
{
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	watch_loaded (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	post (fx, gs_msg_new_job_finished (job, 5));
	g_assert_cmpuint (gs_state_get_n_jobs (fx->state), ==, 0);

	/* the reloads of two requests the job made, one of them reaching
	 * another plugin, and its report of the updates */
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL, SOURCE, 4));
	post (fx, gs_msg_new_source_changed_by (SOURCE + 1, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL, SOURCE, 4));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 5));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 0);
	g_assert_true (gs_result_set_is_current (gs_state_lookup_result (fx->state, GS_QUERY_INSTALLED), fx->state));

	/* another source's report, of an earlier request, is not the job's */
	post (fx, gs_msg_new_source_changed_by (SOURCE + 1, GS_SOURCE_CHANGED_INSTALL, SOURCE + 1, 3));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* a change requested after the job ended, as another program
	 * installing an app, is not its own */
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 6));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* nor is one of an unknown request */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* a late report of the job's request is still its own */
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 5));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 0);

	/* a check for updates started: what it finds is no operation's, and
	 * neither, conservatively, is a request made before it */
	post (fx, gs_msg_new_refresh_started ());
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 5));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_FOR_UPDATE), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	load (fx, GS_QUERY_FOR_UPDATE, TRUE, keys (0));

	/* a job whose operation never started claims no change */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	job = job_of (fx, 2);
	post (fx, gs_msg_new_job_finished (job, 9));
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 7));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
}

/* Two jobs of a source end, one after the other: a request made before the
 * later end is an operation's. The reducer keeps one end per source, and
 * drops it when a check for updates starts, also in the batch of an end */
static void
test_own_change_two_jobs (Fixture *fx, gconstpointer data)
{
	g_autoptr(GsChangeset) changes = NULL;
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));

	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	post (fx, gs_msg_new_job_finished (job, 6));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	job = job_of (fx, 2);
	post (fx, gs_msg_new_job_op_started (job, key_n (2), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (2), facts_for (2, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	post (fx, gs_msg_new_job_finished (job, 8));
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 7));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 9));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (3, 1, 2, 3));

	/* an end and the start of a check in one batch */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 4), 0));
	job = job_of (fx, 4);
	post (fx, gs_msg_new_job_op_started (job, key_n (4), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (4), facts_for (4, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	{
		g_autoptr(GsMsg) finished = gs_msg_new_job_finished (job, 12);
		g_autoptr(GsMsg) refresh = gs_msg_new_refresh_started ();

		gs_reduce (fx->state, finished, fx->patch);
		gs_reduce (fx->state, refresh, fx->patch);
		changes = gs_state_apply (fx->state, fx->patch);
	}
	post (fx, gs_msg_new_source_changed_by (SOURCE, GS_SOURCE_CHANGED_INSTALL, SOURCE, 10));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
}

static void
test_offline_queue (Fixture *fx, gconstpointer data)
{
	post (fx, gs_msg_new_environment (FALSE, FALSE));
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_PERSIST_OFFLINE_QUEUE), ==, 1);
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);
	g_assert_cmpuint (fx->job_kinds, ==, 1u << GS_JOB_KIND_INSTALL);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_QUEUED_FOR_INSTALL);
	g_assert_true (actions_of (fx, 1) & GS_APP_ACTIONS_PENDING);

	/* the network comes back, metered: the queued job waits, as the old
	 * install queue did */
	post (fx, gs_msg_new_environment (TRUE, TRUE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_QUEUED_FOR_INSTALL);

	/* and unmetered: the job starts, once (R3) */
	post (fx, gs_msg_new_environment (TRUE, FALSE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 1);
	g_assert_cmpint (state_of (fx, 1), ==, GS_APP_STATE_INSTALLING);
	/* a job which changes its status is not a job added or removed */
	g_assert_cmpuint (fx->job_kinds, ==, 0);
	post (fx, gs_msg_new_environment (TRUE, FALSE));
	g_assert_cmpuint (n_commands (fx, GS_COMMAND_RUN_JOB), ==, 0);
}

/* The runner's file has a key per line, and can end without a newline */
static void
test_parse_offline_queue (void)
{
	g_auto(GStrv) keys = NULL;
	const gchar * const expected[] = {
		"system/flatpak/flathub/org.example.App1/stable",
		"user/flatpak/flathub/org.example.App2/stable",
		NULL
	};

	keys = gs_store_runner_parse_offline_queue ("system/flatpak/flathub/org.example.App1/stable\n"
						    "\n"
						    "user/flatpak/flathub/org.example.App2/stable");
	g_assert_cmpstrv (keys, expected);

	g_clear_pointer (&keys, g_strfreev);
	keys = gs_store_runner_parse_offline_queue ("");
	g_assert_cmpuint (g_strv_length (keys), ==, 0);
}

/* A result selected by the catalogues alone (ARCHITECTURE.md, 9.1) is not
 * loaded again for a change of the installation, one which selects by the
 * install state is; a change of the metadata loads both */
#define CATALOGUE_QUERY "category=a/b;dedupe=24"
#define SELECTING_QUERY "is-installed=0;keywords=example"

static void
test_install_spares_catalogue_results (Fixture *fx, gconstpointer data)
{
	guint64 job;

	watch_loaded (fx, GS_QUERY_INSTALLED, TRUE, keys (1, 3));
	watch_loaded (fx, CATALOGUE_QUERY, FALSE, keys (2, 1, 2));
	watch_loaded (fx, SELECTING_QUERY, FALSE, keys (2, 1, 2));

	/* an install of the store's, and the source's change after it */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 1), 0));
	job = job_of (fx, 1);
	post (fx, gs_msg_new_job_op_started (job, key_n (1), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (1), facts_for (1, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	g_assert_false (gs_result_set_is_stale (gs_state_lookup_result (fx->state, CATALOGUE_QUERY), fx->state));
	g_assert_true (gs_result_set_is_stale (gs_state_lookup_result (fx->state, SELECTING_QUERY), fx->state));
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, CATALOGUE_QUERY), ==, 0);
	g_assert_cmpuint (n_runs (fx, SELECTING_QUERY), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 0);
	load (fx, SELECTING_QUERY, FALSE, keys (1, 2));

	/* a view which shows it again loads nothing either */
	post (fx, gs_msg_new_watch (CATALOGUE_QUERY, FALSE, GS_QUERY_PRIORITY_FOCUS));
	g_assert_cmpuint (n_runs (fx, CATALOGUE_QUERY), ==, 0);

	/* another program's install loads the installed apps, not the category */
	post (fx, gs_msg_new_source_changed (SOURCE + 1, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
	g_assert_cmpuint (n_runs (fx, SELECTING_QUERY), ==, 1);
	g_assert_cmpuint (n_runs (fx, CATALOGUE_QUERY), ==, 0);
	load (fx, GS_QUERY_INSTALLED, TRUE, keys (2, 1, 3));
	load (fx, SELECTING_QUERY, FALSE, keys (1, 2));

	/* the metadata: every one */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_META));
	g_assert_cmpuint (n_runs (fx, CATALOGUE_QUERY), ==, 1);
	g_assert_cmpuint (n_runs (fx, SELECTING_QUERY), ==, 1);
	g_assert_cmpuint (n_runs (fx, GS_QUERY_INSTALLED), ==, 1);
}

/* The result of a query which prefers installed duplicates lists the one
 * the records say is installed: an install or an uninstall changes which,
 * without a load */
static void
test_duplicate_follows_install (Fixture *fx, gconstpointer data)
{
	GsGens gens = { 0, 0 };
	g_autoptr(GRefString) k1 = key_n (1);
	g_autoptr(GRefString) k2 = key_n (2);
	g_autoptr(GRefString) k3 = key_n (3);
	g_autoptr(GPtrArray) group = keys (2, 1, 2);
	const GsResultSet *result;
	GsMsg *msg;
	guint64 job;

	msg = gs_msg_new_result (SOURCE, &gens, CATALOGUE_QUERY, keys (2, 3, 1), FALSE);
	msg->result.alternates = g_hash_table_new_full (g_direct_hash, g_direct_equal,
							(GDestroyNotify) g_ref_string_release,
							(GDestroyNotify) g_ptr_array_unref);
	g_hash_table_insert (msg->result.alternates, g_ref_string_acquire (k1), g_ptr_array_ref (group));
	g_hash_table_insert (msg->result.alternates, g_ref_string_acquire (k2), g_ptr_array_ref (group));
	msg->result.candidates = keys (3, 3, 1, 2);
	post (fx, gs_msg_new_watch (CATALOGUE_QUERY, FALSE, GS_QUERY_PRIORITY_FOCUS));
	post (fx, gs_msg_new_result_started (CATALOGUE_QUERY, FALSE));
	post (fx, msg);
	result = gs_state_lookup_result (fx->state, CATALOGUE_QUERY);
	g_assert_cmpuint (result->keys->len, ==, 2);
	g_assert_true (g_ptr_array_index (result->keys, 0) == k3);
	g_assert_true (g_ptr_array_index (result->keys, 1) == k1);
	g_assert_cmpuint (gs_result_set_get_candidates (result)->len, ==, 3);

	/* the other duplicate installed: listed in its place */
	post (fx, gs_msg_new_intent (GS_INTENT_INSTALL, keys (1, 2), 0));
	job = job_of (fx, 2);
	post (fx, gs_msg_new_job_op_started (job, key_n (2), GS_OP_TYPE_INSTALL));
	post (fx, gs_msg_new_job_op_done (job, key_n (2), facts_for (2, GS_PROVENANCE_CARRIED, 0, GS_APP_STATE_INSTALLED)));
	result = gs_state_lookup_result (fx->state, CATALOGUE_QUERY);
	g_assert_cmpuint (result->keys->len, ==, 2);
	g_assert_true (g_ptr_array_index (result->keys, 0) == k3);
	g_assert_true (g_ptr_array_index (result->keys, 1) == k2);
	g_assert_false (gs_result_set_is_stale (result, fx->state));
	post (fx, gs_msg_new_job_finished (job, 0));

	/* both installed: the first in the order of priority */
	post (fx, facts_msg (1, GS_PROVENANCE_LOOKUP, 1, GS_APP_STATE_INSTALLED));
	result = gs_state_lookup_result (fx->state, CATALOGUE_QUERY);
	g_assert_true (g_ptr_array_index (result->keys, 1) == k1);

	/* uninstalled again by another program: the other installed one */
	post (fx, gs_msg_new_source_changed (SOURCE, GS_SOURCE_CHANGED_INSTALL));
	g_assert_cmpuint (n_runs (fx, CATALOGUE_QUERY), ==, 0);
	post (fx, facts_msg (1, GS_PROVENANCE_LOOKUP, 2, GS_APP_STATE_AVAILABLE));
	result = gs_state_lookup_result (fx->state, CATALOGUE_QUERY);
	g_assert_true (g_ptr_array_index (result->keys, 1) == k2);
	g_assert_cmpuint (n_runs (fx, CATALOGUE_QUERY), ==, 0);
}

/* Which parts of a query's key make its result depend on the install state */
static void
test_query_deps (void)
{
	const GsSourceChanged both = GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL;

	g_assert_cmpint (gs_query_get_deps (CATALOGUE_QUERY), ==, GS_SOURCE_CHANGED_META);
	g_assert_cmpint (gs_query_get_deps ("keywords=gimp;max-results=10;sort=1,2;dedupe=24;developer-verified-type=1"),
			 ==, GS_SOURCE_CHANGED_META);
	g_assert_cmpint (gs_query_get_deps ("is-featured=1;is-curated=1;deployment-featured=x;developers=y;released-since=30"),
			 ==, GS_SOURCE_CHANGED_META);
	g_assert_cmpint (gs_query_get_deps ("component-kinds=desktop-application"), ==, GS_SOURCE_CHANGED_META);
	g_assert_cmpint (gs_query_get_deps (GS_QUERY_INSTALLED), ==, both);
	g_assert_cmpint (gs_query_get_deps (GS_QUERY_FOR_UPDATE), ==, both);
	g_assert_cmpint (gs_query_get_deps ("is-installed=0;keywords=gimp"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("is-historical-update=1"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("component-kinds=desktop-application,repository"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("category=a/b;filter=1,0"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("category=a/b;license-type=1"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("alternate-of=x;dedupe=0"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("provides=1:x"), ==, both);
	g_assert_cmpint (gs_query_get_deps ("something-new=1"), ==, both);
	g_assert_cmpint (gs_query_get_deps (""), ==, both);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

#define ADD(path, func) g_test_add ((path), Fixture, NULL, fixture_setup, (func), fixture_teardown)
	ADD ("/store-jobs/install-runs", test_install_runs);
	ADD ("/store-jobs/one-install-per-app", test_one_install_per_app);
	ADD ("/store-jobs/jobs-run-at-once", test_jobs_run_at_once);
	ADD ("/store-jobs/uninstall-unstarted", test_uninstall_unstarted);
	ADD ("/store-jobs/cancel", test_cancel);
	ADD ("/store-jobs/failed-job", test_failed_job);
	ADD ("/store-jobs/progress-never-goes-down", test_progress_never_goes_down);
	ADD ("/store-jobs/install-done", test_install_done);
	ADD ("/store-jobs/uninstall-awaits-lookup", test_uninstall_awaits_lookup);
	ADD ("/store-jobs/uninstall-shows-until-job-end", test_uninstall_shows_until_job_end);
	ADD ("/store-jobs/offline-queue", test_offline_queue);
	ADD ("/store-jobs/live-results", test_live_results);
	ADD ("/store-jobs/upgrade-download", test_upgrade_download);
	ADD ("/store-jobs/kind-changes-installation", test_kind_changes_installation);
	ADD ("/store-jobs/job-end-outcome", test_job_end_outcome);
	ADD ("/store-jobs/intent-job-id", test_intent_job_id);
	ADD ("/store-jobs/update-download", test_update_download);
	ADD ("/store-jobs/upgrade-trigger", test_upgrade_trigger);
	ADD ("/store-jobs/downloaded-upgrade-invalidated", test_downloaded_upgrade_invalidated);
	ADD ("/store-jobs/upgrade-downloaded-before", test_upgrade_downloaded_before);
	ADD ("/store-jobs/lookup-keeps-results-live", test_lookup_keeps_results_live);
	ADD ("/store-jobs/check-lookup-keeps-update", test_check_lookup_keeps_update);
	ADD ("/store-jobs/own-change-keeps-live-results", test_own_change_keeps_live_results);
	ADD ("/store-jobs/other-change-loads-live-results", test_other_change_loads_live_results);
	ADD ("/store-jobs/own-change-after-job", test_own_change_after_job);
	ADD ("/store-jobs/own-change-two-jobs", test_own_change_two_jobs);
	ADD ("/store-jobs/own-change-keeps-other-change", test_own_change_keeps_other_change);
	ADD ("/store-jobs/own-change-after-lookup", test_own_change_after_lookup);
	ADD ("/store-jobs/install-spares-catalogue-results", test_install_spares_catalogue_results);
	ADD ("/store-jobs/duplicate-follows-install", test_duplicate_follows_install);
#undef ADD
	g_test_add_func ("/store-jobs/parse-offline-queue", test_parse_offline_queue);
	g_test_add_func ("/store-jobs/query-deps", test_query_deps);

	return g_test_run ();
}
