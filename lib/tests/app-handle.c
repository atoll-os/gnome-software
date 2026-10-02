/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-app-handle.h"
#include "gs-app-key.h"
#include "gs-store.h"

typedef struct {
	GsStore		*store;
	GsSourceId	 source;
	GRefString	*key;
	GsAppHandle	*handle;
	GHashTable	*notified;	/* property name → number of notifies */
} Fixture;

static GRefString *
key_n (guint n)
{
	g_autofree gchar *id = g_strdup_printf ("org.example.App%u", n);

	return gs_app_key_new (AS_COMPONENT_SCOPE_SYSTEM, AS_BUNDLE_KIND_FLATPAK,
			       "flathub", id, "stable");
}

static GsAppMeta *
meta_new (const gchar *name,
	  const gchar *summary)
{
	GsAppMeta *meta = gs_app_meta_new (0);

	meta->name = g_ref_string_new (name);
	meta->name_quality = GS_APP_QUALITY_NORMAL;
	meta->summary = g_ref_string_new (summary);
	meta->summary_quality = GS_APP_QUALITY_NORMAL;
	return meta;
}

/* Posts facts for @fx's key with the parts given (transfer full). */
static void
post_facts (Fixture      *fx,
	    GsAppMeta    *meta,
	    GsAppInstall *install)
{
	GPtrArray *facts = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_app_facts_free);
	GsAppFacts *f = gs_app_facts_new (fx->key, AS_COMPONENT_KIND_DESKTOP_APP, 0, meta, install);

	f->source = fx->source;
	g_ptr_array_add (facts, f);
	gs_store_post (fx->store, gs_msg_new_facts (fx->source, NULL, facts));
}

static GsAppInstall *
install_new (GsProvenance  provenance,
	     GsAppState    presence,
	     const gchar  *version)
{
	GsAppInstall *install = gs_app_install_new (0, provenance, presence);

	if (version != NULL)
		install->version = g_ref_string_new (version);
	return install;
}

static void
notify_cb (GObject    *object,
	   GParamSpec *pspec,
	   gpointer    user_data)
{
	Fixture *fx = user_data;
	guint n = GPOINTER_TO_UINT (g_hash_table_lookup (fx->notified, pspec->name));

	g_hash_table_insert (fx->notified, (gpointer) pspec->name, GUINT_TO_POINTER (n + 1));
}

static guint
n_notified (Fixture     *fx,
	    const gchar *name)
{
	return GPOINTER_TO_UINT (g_hash_table_lookup (fx->notified, name));
}

/* Flushes and forgets the notifies before it. */
static void
flush (Fixture *fx)
{
	g_hash_table_remove_all (fx->notified);
	gs_store_flush (fx->store);
}

static void
fixture_setup (Fixture       *fx,
	       gconstpointer  data)
{
	fx->store = gs_store_new ();
	fx->source = gs_store_register_source (fx->store, "test");
	fx->key = key_n (1);
	fx->notified = g_hash_table_new (g_str_hash, g_str_equal);

	/* an available app with a name and summary */
	post_facts (fx, meta_new ("App", "Does things"),
		    install_new (GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE, NULL));
	gs_store_flush (fx->store);

	fx->handle = gs_store_get_handle (fx->store, fx->key);
	g_signal_connect (fx->handle, "notify", G_CALLBACK (notify_cb), fx);
}

static void
fixture_teardown (Fixture       *fx,
		  gconstpointer  data)
{
	g_clear_object (&fx->handle);
	g_clear_object (&fx->store);
	g_ref_string_release (fx->key);
	g_hash_table_unref (fx->notified);
}

/* A quirk the plugin sets or clears, as fwupd's "needs user action" when
 * the device changed, reaches the handle with the next facts of the app */
static void
test_quirk (Fixture       *fx,
	    gconstpointer  data)
{
	GsAppMeta *meta = meta_new ("App", "Does things");

	meta->quirk = GS_APP_QUIRK_NEEDS_USER_ACTION;
	post_facts (fx, meta, NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "quirk"), ==, 1);
	g_assert_true (gs_app_record_has_quirk (gs_app_handle_get_record (fx->handle),
						GS_APP_QUIRK_NEEDS_USER_ACTION));

	/* the same facts again change nothing */
	meta = meta_new ("App", "Does things");
	meta->quirk = GS_APP_QUIRK_NEEDS_USER_ACTION;
	post_facts (fx, meta, NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "quirk"), ==, 0);

	post_facts (fx, meta_new ("App", "Does things"), NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "quirk"), ==, 1);
	g_assert_false (gs_app_record_has_quirk (gs_app_handle_get_record (fx->handle),
						 GS_APP_QUIRK_NEEDS_USER_ACTION));
}

/* The relations, the content rating and the URLs reach the handle with the
 * facts which carry them, and the readers prefer them to the object's */
static void
test_dialog_fields (Fixture       *fx,
		    gconstpointer  data)
{
	GsAppMeta *meta = meta_new ("App", "Does things");
	g_autoptr(AsContentRating) content_rating = as_content_rating_new ();
	g_autoptr(GsApp) app = gs_app_new ("org.example.App1");
	g_autoptr(AsContentRating) app_rating = NULL;
	g_autoptr(GPtrArray) relations = NULL;

	gs_app_set_url (app, AS_URL_KIND_HOMEPAGE, "https://object.example.org");
	g_assert_cmpstr (gs_app_handle_get_url_or_app (fx->handle, app, AS_URL_KIND_HOMEPAGE), ==,
			 "https://object.example.org");

	meta->relations = g_ptr_array_new_with_free_func (g_object_unref);
	g_ptr_array_add (meta->relations, as_relation_new ());
	meta->content_rating = g_object_ref (content_rating);
	meta->urls = gs_app_urls_new ();
	g_ptr_array_index (meta->urls, AS_URL_KIND_HOMEPAGE) = g_ref_string_new ("https://example.org");
	post_facts (fx, meta, NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "relations"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "content-rating"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "urls"), ==, 1);

	g_assert_cmpstr (gs_app_handle_get_url_or_app (fx->handle, app, AS_URL_KIND_HOMEPAGE), ==,
			 "https://example.org");
	app_rating = gs_app_handle_dup_content_rating_or_app (fx->handle, app);
	g_assert_true (app_rating == content_rating);
	relations = gs_app_handle_dup_relations_or_app (fx->handle, app);
	g_assert_cmpuint (relations->len, ==, 1);

	/* facts without them keep them */
	post_facts (fx, meta_new ("App", "Does other things"), NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "summary"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "relations"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "content-rating"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "urls"), ==, 0);
}

/* A rating reaches the handle with the facts which carry one, and facts
 * without one keep it */
static void
test_rating (Fixture       *fx,
	     gconstpointer  data)
{
	GsAppMeta *meta = meta_new ("App", "Does things");
	g_autoptr(GsApp) app = gs_app_new ("org.example.App1");

	g_assert_cmpint (gs_app_handle_get_rating_or_app (fx->handle, app), ==, -1);

	meta->rating = 80;
	post_facts (fx, meta, NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "rating"), ==, 1);
	g_assert_cmpint (gs_app_handle_get_rating_or_app (fx->handle, app), ==, 80);

	post_facts (fx, meta_new ("App", "Does things"), NULL);
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "rating"), ==, 0);
	g_assert_cmpint (gs_app_handle_get_rating_or_app (fx->handle, app), ==, 80);
}

/* The icons of an app becoming available change no record: the handle of
 * its key notifies its icons, once per commit, and no other handle does */
static void
test_icon_ready (Fixture       *fx,
		 gconstpointer  data)
{
	const GsAppRecord *record = gs_app_handle_get_record (fx->handle);
	g_autoptr(GRefString) other_key = key_n (2);
	g_autoptr(GsAppHandle) other = gs_store_get_handle (fx->store, other_key);

	gs_store_post (fx->store, gs_msg_new_icon_ready (fx->key));
	gs_store_post (fx->store, gs_msg_new_icon_ready (fx->key));
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "icons"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);
	g_assert_true (gs_app_handle_get_record (fx->handle) == record);

	/* the icons of another app are that app's handle's */
	gs_store_post (fx->store, gs_msg_new_icon_ready (other_key));
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "icons"), ==, 0);
}

static void
test_one_per_key (Fixture       *fx,
		  gconstpointer  data)
{
	g_autoptr(GsAppHandle) again = gs_store_get_handle (fx->store, fx->key);
	g_autoptr(GRefString) other_key = key_n (2);
	g_autoptr(GsAppHandle) other = gs_store_get_handle (fx->store, other_key);
	GsAppHandle *weak = NULL;

	g_assert_true (again == fx->handle);
	g_assert_true (other != fx->handle);
	g_assert_true (gs_app_handle_get_key (other) == other_key);

	/* once the last reference is gone, the next request makes a new one */
	weak = other;
	g_object_add_weak_pointer (G_OBJECT (other), (gpointer *) &weak);
	g_clear_object (&other);
	g_assert_null (weak);
	other = gs_store_get_handle (fx->store, other_key);
	g_assert_nonnull (other);

	/* and the store updates it as it did the first */
	g_assert_cmpint (gs_app_handle_get_state (other), ==, GS_APP_STATE_UNKNOWN);
}

static void
test_values (Fixture       *fx,
	     gconstpointer  data)
{
	g_autofree gchar *name = NULL;
	GsAppState state;

	g_assert_nonnull (gs_app_handle_get_record (fx->handle));
	g_assert_cmpint (gs_app_handle_get_state (fx->handle), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpuint (gs_app_handle_get_actions (fx->handle), ==, GS_APP_ACTIONS_INSTALL);
	g_assert_cmpuint (gs_app_handle_get_progress (fx->handle), ==, GS_OP_PROGRESS_UNKNOWN);

	g_object_get (fx->handle, "name", &name, "state", &state, NULL);
	g_assert_cmpstr (name, ==, "App");
	g_assert_cmpint (state, ==, GS_APP_STATE_AVAILABLE);
}

static void
test_install_part_only (Fixture       *fx,
			gconstpointer  data)
{
	/* a lookup says it is installed now */
	post_facts (fx, NULL, install_new (GS_PROVENANCE_LOOKUP, GS_APP_STATE_INSTALLED, "1.0"));
	flush (fx);

	g_assert_cmpint (gs_app_handle_get_state (fx->handle), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpuint (n_notified (fx, "state"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "actions"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "version"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "name"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "summary"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "icons"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "progress"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "update-version"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "size-installed"), ==, 0);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 3);

	/* the same facts again change nothing */
	post_facts (fx, NULL, install_new (GS_PROVENANCE_LOOKUP, GS_APP_STATE_INSTALLED, "1.0"));
	flush (fx);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 0);
}

static void
test_meta_part_only (Fixture       *fx,
			gconstpointer  data)
{
	const GsAppRecord *before = gs_app_handle_get_record (fx->handle);
	const GsAppInstall *install = before->install;

	/* a new summary; the name is the same */
	post_facts (fx, meta_new ("App", "Does other things"), NULL);
	flush (fx);

	g_assert_true (gs_app_handle_get_record (fx->handle)->install == install);
	g_assert_cmpuint (n_notified (fx, "summary"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);
}

static void
test_cache_size_only (Fixture       *fx,
		      gconstpointer  data)
{
	GsAppInstall *install;
	guint64 cache_size = 0;

	/* the same version and presence as the fixture's install, but the
	 * cache size becomes known: the only field that differs */
	install = install_new (GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE, NULL);
	install->size_cache_data = 42;
	post_facts (fx, NULL, install);
	flush (fx);

	g_assert_cmpuint (n_notified (fx, "size-cache-data"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);

	g_object_get (fx->handle, "size-cache-data", &cache_size, NULL);
	g_assert_cmpuint (cache_size, ==, 42);
}

/* The dependencies' download size is notified when it becomes known, and a
 * known size of 0 is a size, not the object's to answer for. */
static void
test_dependencies_size (Fixture       *fx,
			gconstpointer  data)
{
	g_autoptr(GsApp) app = gs_app_new ("org.example.App1");
	GsAppInstall *install;
	guint64 size = 1;

	/* unknown in the record: the object's, an app without a runtime */
	g_assert_cmpint (gs_app_handle_get_size_download_dependencies_or_app (fx->handle, app, &size), ==, GS_SIZE_TYPE_VALID);
	g_assert_cmpuint (size, ==, 0);

	install = install_new (GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE, NULL);
	install->size_download_dependencies_type = GS_SIZE_TYPE_VALID;
	install->size_download_dependencies = 42;
	post_facts (fx, NULL, install);
	flush (fx);

	g_assert_cmpuint (n_notified (fx, "size-download-dependencies"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);
	g_object_get (fx->handle, "size-download-dependencies", &size, NULL);
	g_assert_cmpuint (size, ==, 42);
	g_assert_cmpint (gs_app_handle_get_size_download_dependencies_or_app (fx->handle, app, &size), ==, GS_SIZE_TYPE_VALID);
	g_assert_cmpuint (size, ==, 42);

	/* nothing more to download is a size too */
	install = install_new (GS_PROVENANCE_CARRIED, GS_APP_STATE_AVAILABLE, NULL);
	install->size_download_dependencies_type = GS_SIZE_TYPE_VALID;
	post_facts (fx, NULL, install);
	flush (fx);

	g_assert_cmpuint (n_notified (fx, "size-download-dependencies"), ==, 1);
	g_assert_cmpint (gs_app_handle_get_size_download_dependencies_or_app (fx->handle, app, &size), ==, GS_SIZE_TYPE_VALID);
	g_assert_cmpuint (size, ==, 0);
}

typedef struct {
	Fixture	*fx;
	guint	 progress_at_state;
	gint	 state_at_progress;
} BatchData;

static void
state_notify_cb (GObject    *object,
		 GParamSpec *pspec,
		 gpointer    user_data)
{
	BatchData *batch = user_data;

	batch->progress_at_state = gs_app_handle_get_progress (GS_APP_HANDLE (object));
}

static void
progress_notify_cb (GObject    *object,
		    GParamSpec *pspec,
		    gpointer    user_data)
{
	BatchData *batch = user_data;

	batch->state_at_progress = gs_app_handle_get_state (GS_APP_HANDLE (object));
}

static void
test_job_progress (Fixture       *fx,
		   gconstpointer  data)
{
	g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	BatchData batch = { fx, 0, GS_APP_STATE_UNKNOWN };
	const GsJobRecord *job;
	guint64 job_id;

	/* the intent, the start and the first progress in one commit: the
	 * state and the progress arrive together, each notify seeing both */
	g_signal_connect (fx->handle, "notify::state", G_CALLBACK (state_notify_cb), &batch);
	g_signal_connect (fx->handle, "notify::progress", G_CALLBACK (progress_notify_cb), &batch);
	g_ptr_array_add (keys, g_ref_string_acquire (fx->key));
	gs_store_post (fx->store, gs_msg_new_intent (GS_INTENT_INSTALL, g_steal_pointer (&keys), 0));
	gs_store_flush (fx->store);
	job = gs_state_lookup_job_for_key (gs_store_get_state (fx->store), fx->key, NULL);
	g_assert_nonnull (job);
	job_id = job->id;
	g_assert_cmpint (gs_app_handle_get_state (fx->handle), ==, GS_APP_STATE_INSTALLING);

	gs_store_post (fx->store, gs_msg_new_job_op_started (job_id, fx->key, GS_OP_TYPE_INSTALL));
	gs_store_post (fx->store, gs_msg_new_job_progress (job_id, fx->key, 30, TRUE));
	flush (fx);
	g_assert_cmpuint (n_notified (fx, "progress"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "state"), ==, 0);
	g_assert_cmpint (batch.state_at_progress, ==, GS_APP_STATE_INSTALLING);

	/* progress only: no other property notifies */
	gs_store_post (fx->store, gs_msg_new_job_progress (job_id, fx->key, 60, TRUE));
	flush (fx);
	g_assert_cmpuint (gs_app_handle_get_progress (fx->handle), ==, 60);
	g_assert_cmpuint (n_notified (fx, "progress"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);

	/* the operation is done: state, actions and progress in one thaw,
	 * with the values they were committed with */
	gs_store_post (fx->store,
		       gs_msg_new_job_op_done (job_id, fx->key,
					       gs_app_facts_new (fx->key, AS_COMPONENT_KIND_DESKTOP_APP, 0, NULL,
								 install_new (GS_PROVENANCE_OPERATION,
									      GS_APP_STATE_INSTALLED, "2.0"))));
	gs_store_post (fx->store, gs_msg_new_job_finished (job_id, 0));
	flush (fx);
	g_assert_cmpint (gs_app_handle_get_state (fx->handle), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpuint (n_notified (fx, "state"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "progress"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "actions"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "version"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "name"), ==, 0);
	g_assert_cmpuint (batch.progress_at_state, ==, GS_OP_PROGRESS_UNKNOWN);
	g_assert_cmpint (batch.state_at_progress, ==, GS_APP_STATE_INSTALLED);
}

static void
test_no_record (Fixture       *fx,
		gconstpointer  data)
{
	g_autoptr(GRefString) key = key_n (3);
	g_autoptr(GsAppHandle) handle = gs_store_get_handle (fx->store, key);
	g_autofree gchar *name = NULL;

	g_assert_null (gs_app_handle_get_record (handle));
	g_assert_cmpint (gs_app_handle_get_state (handle), ==, GS_APP_STATE_UNKNOWN);
	g_assert_cmpuint (gs_app_handle_get_actions (handle), ==, GS_APP_ACTIONS_NONE);
	g_assert_null (gs_app_handle_get_icons (handle));

	/* the record arrives */
	g_signal_connect (handle, "notify", G_CALLBACK (notify_cb), fx);
	g_ref_string_release (fx->key);
	fx->key = g_ref_string_acquire (key);
	post_facts (fx, meta_new ("Late", "Arrives later"),
		    install_new (GS_PROVENANCE_CARRIED, GS_APP_STATE_INSTALLED, NULL));
	flush (fx);

	g_assert_nonnull (gs_app_handle_get_record (handle));
	g_assert_cmpint (gs_app_handle_get_state (handle), ==, GS_APP_STATE_INSTALLED);
	g_object_get (handle, "name", &name, NULL);
	g_assert_cmpstr (name, ==, "Late");
	g_assert_cmpuint (n_notified (fx, "name"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "summary"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "state"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "actions"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "kind"), ==, 1);
	g_assert_cmpuint (n_notified (fx, "progress"), ==, 0);
	g_assert_cmpuint (n_notified (fx, "version"), ==, 0);
}

/* The record's fields win once it has them; the object answers for what the
 * record does not hold, and for a handle without a record. */
static void
test_or_app (Fixture       *fx,
	     gconstpointer  data)
{
	g_autoptr(GsApp) app = gs_app_new ("org.example.App1");
	g_autoptr(GRefString) key = key_n (4);
	g_autoptr(GsAppHandle) unknown = gs_store_get_handle (fx->store, key);

	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, "Object name");
	gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, "Object summary");
	gs_app_set_license (app, GS_APP_QUALITY_NORMAL, "GPL-2.0-or-later");
	gs_app_set_developer_name (app, "Object developer");
	gs_app_set_kind (app, AS_COMPONENT_KIND_CONSOLE_APP);
	gs_app_set_state (app, GS_APP_STATE_INSTALLED);

	/* the record's name, summary, kind and state; the object's license
	 * and developer, which the record does not have */
	g_assert_cmpstr (gs_app_handle_get_name_or_app (fx->handle, app), ==, "App");
	g_assert_cmpstr (gs_app_handle_get_summary_or_app (fx->handle, app), ==, "Does things");
	g_assert_cmpstr (gs_app_handle_get_license_or_app (fx->handle, app), ==, "GPL-2.0-or-later");
	g_assert_true (gs_app_handle_get_license_is_free_or_app (fx->handle, app));
	g_assert_cmpstr (gs_app_handle_get_developer_or_app (fx->handle, app), ==, "Object developer");
	g_assert_cmpint (gs_app_handle_get_kind_or_app (fx->handle, app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_true (gs_app_handle_is_application_or_app (fx->handle, app));
	g_assert_false (gs_app_handle_is_installed_or_app (fx->handle, app));

	/* no record: all the object's */
	g_assert_cmpstr (gs_app_handle_get_name_or_app (unknown, app), ==, "Object name");
	g_assert_cmpint (gs_app_handle_get_kind_or_app (unknown, app), ==, AS_COMPONENT_KIND_CONSOLE_APP);
	g_assert_true (gs_app_handle_is_installed_or_app (unknown, app));
	g_assert_cmpstr (gs_app_handle_get_name_or_app (NULL, app), ==, "Object name");

	/* no object either */
	g_assert_null (gs_app_handle_get_name_or_app (unknown, NULL));
	g_assert_false (gs_app_handle_get_license_is_free_or_app (unknown, NULL));
	g_assert_false (gs_app_handle_is_installed_or_app (NULL, NULL));
}

static void
refine_serial_cb (GsStore  *store,
		  GsCommit *commit,
		  gpointer  user_data)
{
	guint64 *serial = user_data;

	for (guint i = 0; i < commit->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commit->commands, i);

		if (command->type == GS_COMMAND_REFINE)
			*serial = command->need_serial;
	}
}

static void
test_need_status (Fixture       *fx,
		  gconstpointer  data)
{
	GsPluginRefineRequireFlags reviews = GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEWS;
	guint64 serial = 0;
	gulong committed_id;

	committed_id = g_signal_connect (fx->store, "committed", G_CALLBACK (refine_serial_cb), &serial);
	g_assert_cmpint (gs_app_handle_get_need_status (fx->handle, reviews), ==, GS_NEED_STATUS_NEVER);

	/* a view watches the reviews: the commit which asks for them says
	 * so, and nothing else */
	gs_store_watch_need (fx->store, fx->key, reviews, FALSE, GS_NEED_PRIORITY_FOCUS);
	flush (fx);
	g_assert_cmpuint (serial, !=, 0);
	g_assert_cmpint (gs_app_handle_get_need_status (fx->handle, reviews), ==, GS_NEED_STATUS_LOADING);
	g_assert_cmpuint (n_notified (fx, "need"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);

	/* the refine ended */
	gs_store_post (fx->store, gs_msg_new_need_done (fx->key, serial, GS_NEED_DONE_OK, NULL));
	flush (fx);
	g_assert_cmpint (gs_app_handle_get_need_status (fx->handle, reviews), ==, GS_NEED_STATUS_READY);
	g_assert_cmpuint (n_notified (fx, "need"), ==, 1);
	g_assert_cmpuint (g_hash_table_size (fx->notified), ==, 1);

	/* new metadata: refreshed, and shown as such */
	serial = 0;
	gs_store_post (fx->store, gs_msg_new_source_changed (fx->source, GS_SOURCE_CHANGED_META));
	flush (fx);
	g_assert_cmpuint (serial, !=, 0);
	g_assert_cmpint (gs_app_handle_get_need_status (fx->handle, reviews), ==, GS_NEED_STATUS_REFRESHING);
	g_assert_cmpuint (n_notified (fx, "need"), ==, 1);

	gs_store_unwatch_need (fx->store, fx->key, reviews, FALSE, GS_NEED_PRIORITY_FOCUS);
	g_signal_handler_disconnect (fx->store, committed_id);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	/* the tests are the main thread */
	g_main_context_acquire (g_main_context_default ());

	g_test_add ("/app-handle/one-per-key", Fixture, NULL, fixture_setup, test_one_per_key, fixture_teardown);
	g_test_add ("/app-handle/values", Fixture, NULL, fixture_setup, test_values, fixture_teardown);
	g_test_add ("/app-handle/install-part-only", Fixture, NULL, fixture_setup, test_install_part_only, fixture_teardown);
	g_test_add ("/app-handle/meta-part-only", Fixture, NULL, fixture_setup, test_meta_part_only, fixture_teardown);
	g_test_add ("/app-handle/cache-size-only", Fixture, NULL, fixture_setup, test_cache_size_only, fixture_teardown);
	g_test_add ("/app-handle/dependencies-size", Fixture, NULL, fixture_setup, test_dependencies_size, fixture_teardown);
	g_test_add ("/app-handle/job-progress", Fixture, NULL, fixture_setup, test_job_progress, fixture_teardown);
	g_test_add ("/app-handle/no-record", Fixture, NULL, fixture_setup, test_no_record, fixture_teardown);
	g_test_add ("/app-handle/or-app", Fixture, NULL, fixture_setup, test_or_app, fixture_teardown);
	g_test_add ("/app-handle/need-status", Fixture, NULL, fixture_setup, test_need_status, fixture_teardown);
	g_test_add ("/app-handle/quirk", Fixture, NULL, fixture_setup, test_quirk, fixture_teardown);
	g_test_add ("/app-handle/icon-ready", Fixture, NULL, fixture_setup, test_icon_ready, fixture_teardown);
	g_test_add ("/app-handle/dialog-fields", Fixture, NULL, fixture_setup, test_dialog_fields, fixture_teardown);
	g_test_add ("/app-handle/rating", Fixture, NULL, fixture_setup, test_rating, fixture_teardown);

	return g_test_run ();
}
