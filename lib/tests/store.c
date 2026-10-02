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

	/* a quirk added to the same object, at the same generation and
	 * with no field asked for, is news */
	gs_app_add_quirk (app, GS_APP_QUIRK_PROVENANCE);
	g_assert_false (gs_store_has_meta_from (store, key, app, 1, 0));
	facts = gs_app_snapshot_facts (app, icon, &gens, GS_PROVENANCE_CARRIED, TRUE);
	gs_store_note_facts (store, app, facts);
	g_clear_pointer (&facts, gs_app_facts_free);
	g_assert_true (gs_store_has_meta_from (store, key, app, 1, icon));

	/* so are review ratings, which change the rating */
	gs_app_set_review_ratings (app, (const unsigned int[]) { 0, 0, 0, 0, 10, 40 }, 6);
	g_assert_false (gs_store_has_meta_from (store, key, app, 1, 0));
	facts = gs_app_snapshot_facts (app, icon, &gens, GS_PROVENANCE_CARRIED, TRUE);
	g_assert_cmpint (facts->meta->rating, ==, gs_app_get_rating (app));
	gs_store_note_facts (store, app, facts);
	g_clear_pointer (&facts, gs_app_facts_free);
	g_assert_true (gs_store_has_meta_from (store, key, app, 1, icon));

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

/* Posts a loaded result of @query with @keys and commits it. */
static void
commit_result (GsStore *store, const gchar *query, GRefString *key1, GRefString *key2)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	GsGens gens = { 0, 0 };

	if (key1 != NULL)
		g_ptr_array_add (keys, g_ref_string_acquire (key1));
	if (key2 != NULL)
		g_ptr_array_add (keys, g_ref_string_acquire (key2));
	gs_store_post (store, gs_msg_new_result_started (query, FALSE));
	gs_store_post (store, gs_msg_new_result (0, &gens, query, keys, FALSE));
	gs_store_flush (store);
}

static void
assert_no_object (GsStore *store, GRefString *key)
{
	g_autoptr(GsApp) object = gs_store_dup_object (store, key);

	g_assert_null (object);
}

static void
assert_object (GsStore *store, GRefString *key)
{
	g_autoptr(GsApp) object = gs_store_dup_object (store, key);

	g_assert_nonnull (object);
}

/* The store drops the object of a key once no result set, handle or job
 * names it, as when the result set which named it is pruned, even though
 * its record stays; a live handle keeps it until it goes. */
static void
test_objects_pruned (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	GsApp *app = gs_app_new ("org.example.App0");
	g_autoptr(GsApp) shown = gs_app_new ("org.example.App1");
	g_autoptr(GRefString) key = NULL;
	g_autoptr(GRefString) shown_key = NULL;
	g_autoptr(GsAppHandle) handle = NULL;
	g_autoptr(GsApp) alive = NULL;
	GWeakRef weak;

	set_up_flathub_app (app);
	set_up_flathub_app (shown);
	key = gs_app_key_for_app (app);
	shown_key = gs_app_key_for_app (shown);
	g_assert_true (key != shown_key);

	gs_store_note_object (store, key, app);
	gs_store_note_object (store, shown_key, shown);
	commit_result (store, "keywords=first", key, shown_key);
	handle = gs_store_get_handle (store, shown_key);

	/* the store holds the only reference now, once the app's queued
	 * notifications, which hold one each, have run */
	while (g_main_context_iteration (NULL, FALSE));
	g_weak_ref_init (&weak, app);
	g_object_unref (app);
	assert_object (store, key);

	/* a result set naming the key again keeps it */
	commit_result (store, "keywords=again", key, NULL);
	commit_result (store, "keywords=again", NULL, NULL);
	assert_object (store, key);

	/* enough other result sets prune the first one, the least recently used */
	for (guint i = 0; i < GS_STATE_MAX_UNWATCHED_RESULTS; i++) {
		g_autofree gchar *query = g_strdup_printf ("keywords=term%u", i);

		commit_result (store, query, NULL, NULL);
	}
	g_assert_null (gs_state_lookup_result (gs_store_get_state (store), "keywords=first"));

	alive = g_weak_ref_get (&weak);
	g_assert_null (alive);
	g_weak_ref_clear (&weak);
	assert_no_object (store, key);

	/* the shown app's handle keeps its object until it goes */
	assert_object (store, shown_key);
	g_clear_object (&handle);
	commit_result (store, "keywords=last", NULL, NULL);
	assert_no_object (store, shown_key);

	/* a key which is returned again has its object again */
	gs_store_note_object (store, shown_key, shown);
	commit_result (store, "keywords=shown", shown_key, NULL);
	assert_object (store, shown_key);
}

static void
moved_to_cb (GObject    *object,
	     GParamSpec *pspec,
	     gpointer    user_data)
{
	guint *n_moved = user_data;

	if (g_strcmp0 (pspec->name, "moved-to") == 0)
		(*n_moved)++;
}

/* A refine which gives an object the store holds its origin moves it to
 * another key: the handle of the old key says so, binding the app again
 * gives the handle of the new key, which knows the app, and so does
 * binding a copy of the app which missed the move. The move is forgotten
 * with the object of the old key. */
static void
test_key_moved (void)
{
	g_autoptr(GsStore) store = gs_store_new ();
	g_autoptr(GsApp) app = gs_app_new ("org.example.App0");
	g_autoptr(GsApp) copy = gs_app_new ("org.example.App0");
	g_autoptr(GRefString) old_key = NULL;
	g_autoptr(GRefString) copy_key = NULL;
	g_autoptr(GRefString) new_key = NULL;
	g_autoptr(GsAppHandle) handle = NULL;
	g_autoptr(GsAppHandle) copy_handle = NULL;
	GPtrArray *facts;
	GsAppFacts *app_facts;
	gulong notify_id = 0;
	gulong copy_notify_id = 0;
	guint n_moved = 0;
	GsGens gens = { 0, 0 };

	/* an app without its origin yet, as a list may return it */
	set_up_flathub_app (app);
	gs_app_set_origin (app, NULL);
	set_up_flathub_app (copy);
	gs_app_set_origin (copy, NULL);
	old_key = gs_app_key_for_app (app);
	copy_key = gs_app_key_for_app (copy);
	g_assert_true (old_key == copy_key);

	gs_store_note_object (store, old_key, app);
	commit_result (store, "keywords=first", old_key, NULL);
	g_assert_true (gs_store_bind_handle (store, app, &handle, &notify_id,
					     G_CALLBACK (moved_to_cb), &n_moved));
	g_assert_true (gs_app_handle_get_key (handle) == old_key);
	g_assert_null (gs_app_handle_get_moved_to (handle));

	/* a refine gives it its origin, and the loader posts its facts */
	gs_app_set_origin (app, "flathub");
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
	new_key = gs_app_key_for_app (app);
	g_assert_true (new_key != old_key);
	app_facts = gs_app_snapshot_facts (app, 0, &gens, GS_PROVENANCE_CARRIED, TRUE);
	g_assert_nonnull (app_facts);
	gs_store_note_facts (store, app, app_facts);
	facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	g_ptr_array_add (facts, app_facts);
	gs_store_post (store, gs_msg_new_facts (0, &gens, facts));
	gs_store_flush (store);

	/* the handle of the old key says where the app went */
	g_assert_cmpuint (n_moved, ==, 1);
	g_assert_true (gs_app_handle_get_moved_to (handle) == new_key);
	g_assert_true (gs_state_resolve_key (gs_store_get_state (store), old_key) == new_key);

	/* the widget binds the app again, and reads the new key's record */
	g_assert_true (gs_store_bind_handle (store, app, &handle, &notify_id,
					     G_CALLBACK (moved_to_cb), &n_moved));
	g_assert_true (gs_app_handle_get_key (handle) == new_key);
	g_assert_nonnull (gs_app_handle_get_record (handle));
	g_assert_null (gs_app_handle_get_moved_to (handle));
	g_assert_false (gs_store_bind_handle (store, app, &handle, &notify_id,
					      G_CALLBACK (moved_to_cb), &n_moved));

	/* a copy which never had its origin follows the move */
	g_assert_true (gs_store_bind_handle (store, copy, &copy_handle, &copy_notify_id,
					     G_CALLBACK (moved_to_cb), &n_moved));
	g_assert_true (copy_handle == handle);

	/* once nothing names the old key, its move is forgotten: the flush
	 * which drops its object posts that, the next reduces it */
	commit_result (store, "keywords=first", NULL, NULL);
	assert_no_object (store, old_key);
	gs_store_flush (store);
	g_assert_null (gs_state_lookup_forward (gs_store_get_state (store), old_key));
	assert_object (store, new_key);

	g_clear_signal_handler (&notify_id, handle);
	g_clear_signal_handler (&copy_notify_id, copy_handle);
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
	g_test_add_func ("/store/objects-pruned", test_objects_pruned);
	g_test_add_func ("/store/key-moved", test_key_moved);

	return g_test_run ();
}
