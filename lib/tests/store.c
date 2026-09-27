/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-key.h"
#include "gs-store.h"

#define N_THREADS 4
#define N_PER_THREAD 100

static GsMsg *
facts_msg (GsSourceId source, guint key, GsProvenance provenance, GsAppState presence)
{
	g_autofree gchar *id = g_strdup_printf ("org.example.App%u", key);
	g_autoptr(GRefString) k = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						  "flathub", id, "stable");
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);

	g_ptr_array_add (facts, gs_app_facts_new (k, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
						  gs_app_install_new (0, provenance, presence)));
	return gs_msg_new_facts (source, NULL, facts);
}

typedef struct {
	guint n_commits;
	guint n_msgs;
} CommitCount;

static void
committed_cb (GsStore *store, GsCommit *commit, gpointer user_data)
{
	CommitCount *count = user_data;

	count->n_commits++;
	count->n_msgs += commit->msgs->len;
}

typedef struct {
	GsStore *store;
	GsSourceId source;
	guint first_key;
} PosterData;

static gpointer
poster_thread (gpointer user_data)
{
	PosterData *data = user_data;

	for (guint i = 0; i < N_PER_THREAD; i++)
		gs_store_post (data->store, facts_msg (data->source, data->first_key + i,
						       GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED));
	return NULL;
}

static void
test_post_from_threads (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	GsSourceId source = gs_store_register_source (store, "test");
	PosterData data[N_THREADS];
	GThread *threads[N_THREADS];
	CommitCount count = { 0, 0 };

	g_signal_connect (store, "committed", G_CALLBACK (committed_cb), &count);

	for (guint i = 0; i < N_THREADS; i++) {
		data[i].store = store;
		data[i].source = source;
		data[i].first_key = i * N_PER_THREAD;
		threads[i] = g_thread_new ("poster", poster_thread, &data[i]);
	}
	for (guint i = 0; i < N_THREADS; i++)
		g_thread_join (threads[i]);

	while (count.n_msgs < N_THREADS * N_PER_THREAD)
		g_main_context_iteration (NULL, TRUE);

	g_assert_cmpuint (gs_state_get_n_records (gs_store_get_state (store)), ==, N_THREADS * N_PER_THREAD);
	g_assert_cmpuint (gs_state_get_version (gs_store_get_state (store)), ==, count.n_commits);
	/* posted before the main loop ran: one batch */
	g_assert_cmpuint (count.n_commits, ==, 1);
}

static void
test_register_source (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	GsSourceId a = gs_store_register_source (store, "a");
	GsSourceId b = gs_store_register_source (store, "b");

	g_assert_cmpuint (a, !=, 0);
	g_assert_cmpuint (a, !=, b);
	g_assert_cmpuint (gs_store_register_source (store, "a"), ==, a);
}

static void
schedule_cb (GsStore *store, gpointer user_data)
{
	guint *n_scheduled = user_data;

	(*n_scheduled)++;
}

static void
test_scheduler_once_per_burst (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	GsSourceId source = gs_store_register_source (store, "test");
	guint n_scheduled = 0;

	gs_store_set_scheduler (store, schedule_cb, &n_scheduled, NULL);
	for (guint i = 0; i < 10; i++)
		gs_store_post (store, facts_msg (source, i, GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED));
	while (g_main_context_iteration (NULL, FALSE));
	g_assert_cmpuint (n_scheduled, ==, 1);
	g_assert_cmpuint (gs_state_get_n_records (gs_store_get_state (store)), ==, 0);

	/* more posts before the flush do not schedule again */
	gs_store_post (store, facts_msg (source, 10, GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED));
	while (g_main_context_iteration (NULL, FALSE));
	g_assert_cmpuint (n_scheduled, ==, 1);

	gs_store_flush (store);
	g_assert_cmpuint (gs_state_get_n_records (gs_store_get_state (store)), ==, 11);

	/* after a flush, the next post schedules again */
	gs_store_post (store, facts_msg (source, 11, GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED));
	while (g_main_context_iteration (NULL, FALSE));
	g_assert_cmpuint (n_scheduled, ==, 2);
}

static void
test_reduced_in_order (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	GsSourceId source = gs_store_register_source (store, "test");
	g_autoptr(GRefString) key = gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
						    "flathub", "org.example.App0", "stable");
	const GsAppRecord *record;

	/* the same generation and provenance: the later one wins */
	gs_store_post (store, facts_msg (source, 0, GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED));
	gs_store_post (store, facts_msg (source, 0, GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE));
	gs_store_flush (store);

	record = gs_state_lookup_record (gs_store_get_state (store), key);
	g_assert_cmpint (record->install->presence, ==, GS_APP_STATE_AVAILABLE);
}

static void
set_up_flathub_app (GsApp *app)
{
	gs_app_set_scope (app, AS_COMPONENT_SCOPE_SYSTEM);
	gs_app_set_bundle_kind (app, AS_BUNDLE_KIND_FLATPAK);
	gs_app_set_origin (app, "flathub");
	gs_app_set_branch (app, "stable");
	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, "App");
}

/* A list which returns the same object again sends its metadata once per
 * generation and set of fields; another object, a newer generation or
 * more fields send it again. */
static void
test_meta_sent_once (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	g_autoptr(GsApp) app = gs_app_new ("org.example.App0");
	g_autoptr(GsApp) other = gs_app_new ("org.example.App0");
	g_autoptr(GsAppFacts) facts = NULL;
	g_autoptr(GRefString) key = NULL;
	GsGens gens = { 1, 1 };
	const GsPluginRefineRequireFlags icon = GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_METADATA;
	const GsPluginRefineRequireFlags license = GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE;

	set_up_flathub_app (app);
	set_up_flathub_app (other);
	key = gs_app_key_for_app (app);
	g_assert_false (gs_store_has_meta_from (store, key, app, 1, icon));

	facts = gs_app_snapshot_facts (app, icon, &gens, GS_PROVENANCE_CARRIED, TRUE);
	g_assert_nonnull (facts->meta);
	gs_store_note_facts (store, app, facts);
	g_clear_pointer (&facts, gs_app_facts_free);

	g_assert_true (gs_store_has_meta_from (store, key, app, 1, icon));
	g_assert_true (gs_store_has_meta_from (store, key, app, 1, 0));
	g_assert_false (gs_store_has_meta_from (store, key, app, 1, icon | license));
	g_assert_false (gs_store_has_meta_from (store, key, app, 2, icon));
	g_assert_false (gs_store_has_meta_from (store, key, other, 1, icon));

	/* facts without the metadata part change nothing of that */
	facts = gs_app_snapshot_facts (app, icon, &gens, GS_PROVENANCE_CARRIED, FALSE);
	g_assert_null (facts->meta);
	gs_store_note_facts (store, app, facts);
	g_clear_pointer (&facts, gs_app_facts_free);
	g_assert_true (gs_store_has_meta_from (store, key, app, 1, icon));

	/* another object for the key is the one sent next */
	gs_store_note_object (store, key, other);
	g_assert_false (gs_store_has_meta_from (store, key, app, 1, icon));
	g_assert_false (gs_store_has_meta_from (store, key, other, 1, icon));
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	/* the tests are the main thread */
	g_main_context_acquire (g_main_context_default ());

	g_test_add_func ("/store/post-from-threads", test_post_from_threads);
	g_test_add_func ("/store/register-source", test_register_source);
	g_test_add_func ("/store/scheduler-once-per-burst", test_scheduler_once_per_burst);
	g_test_add_func ("/store/reduced-in-order", test_reduced_in_order);
	g_test_add_func ("/store/meta-sent-once", test_meta_sent_once);

	return g_test_run ();
}
