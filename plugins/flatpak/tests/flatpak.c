/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2018 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2017 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gstdio.h>

#include "gnome-software-private.h"

#include "../gs-flatpak-app.h"
#include "../gs-flatpak-utils.h"

#include "gs-test.h"

const gchar * const allowlist[] = {
	"appstream",
	"flatpak",
	"icons",
	NULL
};

static void
async_result_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GAsyncResult **result_out = user_data;

	*result_out = g_object_ref (result);
}

/* Creates the app with @unique_id, waiting for the loader */
static GsApp *
app_create (GsPluginLoader  *plugin_loader,
            const gchar     *unique_id,
            GError         **error)
{
	g_autoptr(GAsyncResult) result = NULL;

	gs_plugin_loader_app_create_async (plugin_loader, unique_id, NULL, async_result_cb, &result);
	while (result == NULL)
		g_main_context_iteration (NULL, TRUE);
	return gs_plugin_loader_app_create_finish (plugin_loader, result, error);
}

/* Returns the path of a file or directory of the test data, which meson
 * extracts into the build directory. A missing one means the build is
 * broken, so the test fails instead of passing without testing anything. */
static gchar *
gs_flatpak_test_get_filename (const gchar *filename)
{
	gchar *path = gs_test_get_filename (TESTDATADIR, filename);

	if (path == NULL)
		g_test_fail_printf ("test data ‘%s’ not found in %s", filename, TESTDATADIR);
	return path;
}

static gboolean
gs_flatpak_test_write_repo_file (const gchar *fn, const gchar *testdir, GFile **file_out, GError **error)
{
	g_autofree gchar *testdir_repourl = NULL;
	g_autoptr(GString) str = g_string_new (NULL);
	g_autofree gchar *path = NULL;

	/* create file */
	testdir_repourl = g_strdup_printf ("file://%s/repo", testdir);
	g_string_append (str, "[Flatpak Repo]\n");
	g_string_append (str, "Title=foo-bar\n");
	g_string_append (str, "Comment=Longer one line comment\n");
	g_string_append (str, "Description=Longer multiline comment that "
			      "does into detail.\n");
	g_string_append (str, "DefaultBranch=master\n");
	g_string_append_printf (str, "Url=%s\n", testdir_repourl);
	g_string_append (str, "Homepage=http://foo.bar\n");

	path = g_build_filename (g_getenv ("GS_TEST_FLATPAK_DATADIR"), fn, NULL);
	*file_out = g_file_new_for_path (path);

	return g_file_set_contents (path, str->str, -1, error);
}

static gboolean
gs_flatpak_test_write_ref_file (const gchar *filename, const gchar *url, const gchar *runtimerepo, GFile **file_out, GError **error)
{
	g_autoptr(GString) str = g_string_new (NULL);
	g_autofree gchar *path = NULL;

	g_return_val_if_fail (filename != NULL, FALSE);
	g_return_val_if_fail (url != NULL, FALSE);
	g_return_val_if_fail (runtimerepo != NULL, FALSE);

	g_string_append (str, "[Flatpak Ref]\n");
	g_string_append (str, "Title=Chiron\n");
	g_string_append (str, "Name=org.test.Chiron\n");
	g_string_append (str, "Branch=master\n");
	g_string_append_printf (str, "Url=%s\n", url);
	g_string_append (str, "IsRuntime=false\n");
	g_string_append (str, "Comment=Single line synopsis\n");
	g_string_append (str, "Description=A Testing Application\n");
	g_string_append (str, "Icon=https://getfedora.org/static/images/fedora-logotext.png\n");
	g_string_append_printf (str, "RuntimeRepo=%s\n", runtimerepo);

	path = g_build_filename (g_getenv ("GS_TEST_FLATPAK_DATADIR"), filename, NULL);
	*file_out = g_file_new_for_path (path);

	return g_file_set_contents (path, str->str, -1, error);
}

/* create duplicate file as if downloaded in firefox */
static void
gs_plugins_flatpak_repo_non_ascii_func (GsPluginLoader *plugin_loader)
{
	const gchar *fn = "example (1)….flatpakrepo";
	gboolean ret;
	g_autofree gchar *testdir = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
	GsAppList *list;
	GsApp *app;
	g_autoptr(GsPluginJob) plugin_job = NULL;

	/* get a resolvable  */
	testdir = gs_flatpak_test_get_filename ("app-with-runtime");
	if (testdir == NULL)
		return;

	ret = gs_flatpak_test_write_repo_file (fn, testdir, &file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	plugin_job = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
						    GS_PLUGIN_REFINE_REQUIRE_FLAGS_NONE);
	gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
	gs_test_flush_main_context ();
	list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job));
	g_assert_no_error (error);
	g_assert_nonnull (list);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_unique_id (app), ==, "user/*/*/example__1____/master");
}

static void
gs_plugins_flatpak_repo_func (GsPluginLoader *plugin_loader)
{
	const gchar *group_name = "remote \"example\"";
	const gchar *root = NULL;
	const gchar *fn = "example.flatpakrepo";
	gboolean ret;
	g_autofree gchar *config_fn = NULL;
	g_autofree gchar *remote_url = NULL;
	g_autofree gchar *testdir = NULL;
	g_autofree gchar *testdir_repourl = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GKeyFile) kf = NULL;
	GsAppList *list;
	GsAppList *list2;
	GsApp *app, *app2;
	g_autoptr(GsPluginJob) plugin_job_file_to_app = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository4 = NULL;
	g_autoptr(GIcon) icon = NULL;
	g_autoptr(GsPlugin) management_plugin = NULL;

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* get a resolvable  */
	testdir = gs_flatpak_test_get_filename ("app-with-runtime");
	if (testdir == NULL)
		return;
	testdir_repourl = g_strdup_printf ("file://%s/repo", testdir);

	/* create file */
	ret = gs_flatpak_test_write_repo_file (fn, testdir, &file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* load local file */
	plugin_job_file_to_app = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								GS_PLUGIN_REFINE_REQUIRE_FLAGS_NONE);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app, NULL, &error);
	gs_test_flush_main_context ();
	list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app));
	g_assert_no_error (error);
	g_assert_nonnull (list);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_REPOSITORY);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE_LOCAL);
	g_assert_cmpstr (gs_app_get_id (app), ==, "example");
	management_plugin = gs_app_dup_management_plugin (app);
	g_assert_nonnull (management_plugin);
	g_assert_cmpstr (gs_plugin_get_name (management_plugin), ==, "flatpak");
	g_assert_cmpstr (gs_app_get_origin_hostname (app), ==, "localhost");
	g_assert_cmpstr (gs_app_get_url (app, AS_URL_KIND_HOMEPAGE), ==, "http://foo.bar");
	g_assert_cmpstr (gs_app_get_name (app), ==, "foo-bar");
	g_assert_cmpstr (gs_app_get_summary (app), ==, "Longer one line comment");
	g_assert_cmpstr (gs_app_get_description (app), ==,
			 "Longer multiline comment that does into detail.");
	g_assert_true (gs_app_get_local_file (app) != NULL);
	/* The app has an icon, but cannot be found since it is not installed */
	g_assert_true (gs_app_has_icons (app));
	icon = gs_app_get_icon_for_size (app, 64, 1, NULL);
	g_assert_null (icon);

	/* now install the remote */
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);

	/* check config file was updated */
	root = g_getenv ("GS_TEST_FLATPAK_DATADIR");
	config_fn = g_build_filename (root, "flatpak", "repo", "config", NULL);
	kf = g_key_file_new ();
	ret = g_key_file_load_from_file (kf, config_fn, 0, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_assert_true (g_key_file_has_group (kf, "core"));
	g_assert_true (g_key_file_has_group (kf, group_name));
	g_assert_true (!g_key_file_get_boolean (kf, group_name, "gpg-verify", NULL));

	/* check the URL was unmangled */
	remote_url = g_key_file_get_string (kf, group_name, "url", &error);
	g_assert_no_error (error);
	g_assert_cmpstr (remote_url, ==, testdir_repourl);

	/* try again, check state is correct */
	plugin_job_file_to_app2 = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_NONE);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app2, NULL, &error);
	gs_test_flush_main_context ();
	list2 = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app2));
	g_assert_no_error (error);
	g_assert_nonnull (list2);
	g_assert_cmpuint (gs_app_list_length (list2), ==, 1);
	app2 = gs_app_list_index (list2, 0);
	g_assert_cmpint (gs_app_get_state (app2), ==, GS_APP_STATE_INSTALLED);

	/* disable repo */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_DISABLE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (gs_app_get_progress (app), ==, GS_APP_PROGRESS_UNKNOWN);

	/* enable repo */
	plugin_job_manage_repository3 = gs_plugin_job_manage_repository_new (app, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_ENABLE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository3, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpint (gs_app_get_progress (app), ==, GS_APP_PROGRESS_UNKNOWN);

	/* remove it */
	plugin_job_manage_repository4 = gs_plugin_job_manage_repository_new (app, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository4, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UNAVAILABLE);
	g_assert_cmpint (gs_app_get_progress (app), ==, GS_APP_PROGRESS_UNKNOWN);
}

/* The operation observer (ARCHITECTURE.md, 7.3): called on the thread
 * which runs the operation, as a #GsApp notifies nothing */
static void
progress_observer_cb (GsApp      *app,
		      GsAppState  state,
		      guint       progress,
		      gboolean    allow_cancel,
		      gpointer    user_data)
{
	gint *seen_unknown = user_data;

	if (progress == GS_APP_PROGRESS_UNKNOWN)
		g_atomic_int_set (seen_unknown, TRUE);
}

static void
gs_plugins_flatpak_app_with_runtime_func (GsPluginLoader *plugin_loader)
{
	GsApp *app;
	GsApp *runtime;
	const gchar *root;
	gboolean ret;
	gint kf_remote_repo_version;
	g_autofree gchar *changed_fn = NULL;
	g_autofree gchar *config_fn = NULL;
	g_autofree gchar *desktop_fn = NULL;
	g_autofree gchar *kf_remote_url = NULL;
	g_autofree gchar *metadata_fn = NULL;
	g_autofree gchar *repodir_fn = NULL;
	g_autofree gchar *runtime_fn = NULL;
	g_autofree gchar *testdir = NULL;
	g_autofree gchar *testdir_repourl = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GKeyFile) kf1 = g_key_file_new ();
	g_autoptr(GKeyFile) kf2 = g_key_file_new ();
	g_autoptr(GsApp) app_source = NULL;
	GsApp *app2;
	GsAppList *list_all;
	GsAppList *list;
	GsAppList *list2;
	GsAppList *sources;
	g_autoptr(GsAppList) runtime_list = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps4 = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository3 = NULL;
	guint observer_id;
	gint seen_unknown;
	GsPlugin *plugin;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* no files to use */
	repodir_fn = gs_flatpak_test_get_filename ("app-with-runtime/repo");
	if (repodir_fn == NULL)
		return;

	/* check changed file exists */
	root = g_getenv ("GS_TEST_FLATPAK_DATADIR");
	changed_fn = g_build_filename (root, "flatpak", ".changed", NULL);
	g_assert_true (g_file_test (changed_fn, G_FILE_TEST_IS_REGULAR));

	/* check repo is set up */
	config_fn = g_build_filename (root, "flatpak", "repo", "config", NULL);
	ret = g_key_file_load_from_file (kf1, config_fn, G_KEY_FILE_NONE, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	kf_remote_repo_version = g_key_file_get_integer (kf1, "core", "repo_version", &error);
	g_assert_no_error (error);
	g_assert_cmpint (kf_remote_repo_version, ==, 1);

	/* add a remote */
	app_source = gs_flatpak_app_new ("test");
	testdir = gs_flatpak_test_get_filename ("app-with-runtime");
	if (testdir == NULL)
		return;
	testdir_repourl = g_strdup_printf ("file://%s/repo", testdir);
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
	gs_app_set_management_plugin (app_source, plugin);
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	gs_flatpak_app_set_repo_url (app_source, testdir_repourl);
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* check remote was set up */
	ret = g_key_file_load_from_file (kf2, config_fn, G_KEY_FILE_NONE, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	kf_remote_url = g_key_file_get_string (kf2, "remote \"test\"", "url", &error);
	g_assert_no_error (error);
	g_assert_cmpstr (kf_remote_url, !=, NULL);

	/* check the source now exists */
	query = gs_app_query_new ("component-kinds", (AsComponentKind[]) { AS_COMPONENT_KIND_REPOSITORY, 0 }, NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	sources = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	g_assert_no_error (error);
	g_assert_nonnull (sources);
	g_assert_cmpint (gs_app_list_length (sources), ==, 1);
	app = gs_app_list_index (sources, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "test");
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_REPOSITORY);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata = gs_plugin_job_refresh_metadata_new (G_MAXUINT64,
									  GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* all the apps should have the flatpak keyword */
	keywords[0] = "flatpak";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps2 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps2, NULL, &error);
	list_all = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps2));
	g_assert_no_error (error);
	g_assert_nonnull (list_all);
	g_assert_cmpint (gs_app_list_length (list_all), ==, 2);

	/* find available application */
	keywords[0] = "Bingo";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN_HOSTNAME |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_KUDOS |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps3 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps3, NULL, &error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps3));
	g_assert_no_error (error);
	g_assert_nonnull (list);

	/* make sure there is one entry, the flatpak app */
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_true (gs_app_has_kudo (app, GS_APP_KUDO_MY_LANGUAGE));
	g_assert_true (gs_app_has_kudo (app, GS_APP_KUDO_HAS_KEYWORDS));
	g_assert_true (gs_app_has_kudo (app, GS_APP_KUDO_HI_DPI_ICON));
	g_assert_true (gs_app_has_kudo (app, GS_APP_KUDO_SANDBOXED_SECURE));
	g_assert_true (gs_app_has_kudo (app, GS_APP_KUDO_SANDBOXED));
	g_assert_cmpstr (gs_app_get_origin_hostname (app), ==, "localhost");
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, NULL);
	g_assert_cmpstr (gs_app_get_update_details_markup (app), ==, NULL);
	g_assert_cmpint (gs_app_get_update_urgency (app), ==, AS_URGENCY_KIND_UNKNOWN);

	/* check runtime */
	runtime = gs_app_get_runtime (app);
	g_assert_true (runtime != NULL);
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/master");
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* install, also installing runtime */
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_true (gs_app_get_progress (app) == GS_APP_PROGRESS_UNKNOWN ||
		       gs_app_get_progress (app) == 100);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);

	/* check the application exists in the right places */
	metadata_fn = g_build_filename (root,
					"flatpak",
					"app",
					"org.test.Chiron",
					"current",
					"active",
					"metadata",
					NULL);
	g_assert_true (g_file_test (metadata_fn, G_FILE_TEST_IS_REGULAR));
	desktop_fn = g_build_filename (root,
					"flatpak",
					"app",
					"org.test.Chiron",
					"current",
					"active",
					"export",
					"share",
					"applications",
					"org.test.Chiron.desktop",
					NULL);
	g_assert_true (g_file_test (desktop_fn, G_FILE_TEST_IS_REGULAR));

	/* check the runtime was installed as well */
	runtime_fn = g_build_filename (root,
					"flatpak",
					"runtime",
					"org.test.Runtime",
					"x86_64",
					"master",
					"active",
					"files",
					"share",
					"libtest",
					"README",
					NULL);
	g_assert_true (g_file_test (runtime_fn, G_FILE_TEST_IS_REGULAR));

	/* get a second instance of the application, as a page would after
	 * the plugin cache was invalidated */
	gs_plugin_cache_invalidate (plugin);
	keywords[0] = "Bingo";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  NULL);
	plugin_job_list_apps4 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps4, NULL, &error);
	list2 = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps4));
	g_assert_no_error (error);
	g_assert_nonnull (list2);
	app2 = gs_app_list_lookup (list2, gs_app_get_unique_id (app));
	g_assert_nonnull (app2);
	g_assert_true (app2 != app);
	g_assert_cmpint (gs_app_get_state (app2), ==, GS_APP_STATE_INSTALLED);

	/* remove the application */
	plugin_job_uninstall_apps = gs_plugin_job_uninstall_apps_new (list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);

	/* The plugin no longer corrects the second instance: app2 keeps the
	 * state it was refined with. Nothing shows it, as the pages read the
	 * state from the store's record, which the store looks up again once
	 * the uninstall is done; this test runs the jobs without a store. */

	g_assert_true (!g_file_test (metadata_fn, G_FILE_TEST_IS_REGULAR));
	g_assert_true (!g_file_test (desktop_fn, G_FILE_TEST_IS_REGULAR));

	/* install again, to check whether the progress gets initialized;
	 * since installation happens in another thread, we have to monitor all
	 * changes to the progress and see if we see the one we want */
	seen_unknown = FALSE;
	observer_id = gs_app_add_operation_observer (app, progress_observer_cb, &seen_unknown, NULL);

	plugin_job_install_apps2 = gs_plugin_job_install_apps_new (list,
								   GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps2, NULL, &error);

	/* progress should be set to unknown right before installing */
	g_assert_true (g_atomic_int_get (&seen_unknown));
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_true (gs_app_get_progress (app) == GS_APP_PROGRESS_UNKNOWN ||
		       gs_app_get_progress (app) == 100);
	gs_app_remove_operation_observer (app, observer_id);

	/* remove the application */
	plugin_job_uninstall_apps2 = gs_plugin_job_uninstall_apps_new (list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);
	g_assert_true (!g_file_test (metadata_fn, G_FILE_TEST_IS_REGULAR));
	g_assert_true (!g_file_test (desktop_fn, G_FILE_TEST_IS_REGULAR));

	/* remove the remote (fail, as the runtime is still installed) */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED);
	g_assert_true (!ret);
	g_clear_error (&error);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* remove the runtime */
	runtime_list = gs_app_list_new ();
	gs_app_list_add (runtime_list, runtime);
	plugin_job_uninstall_apps3 = gs_plugin_job_uninstall_apps_new (runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps3, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* remove the remote */
	plugin_job_manage_repository3 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository3, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_UNAVAILABLE);
}

static void
gs_plugins_flatpak_app_missing_runtime_func (GsPluginLoader *plugin_loader)
{
	GsApp *app;
	gboolean ret;
	g_autofree gchar *repodir_fn = NULL;
	g_autofree gchar *testdir = NULL;
	g_autofree gchar *testdir_repourl = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsApp) app_source = NULL;
	GsAppList *list;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	GsPlugin *plugin;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };
	g_autoptr(GPtrArray) events_before = NULL;
	g_autoptr(GPtrArray) events_after = NULL;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* no files to use */
	repodir_fn = gs_flatpak_test_get_filename ("app-missing-runtime/repo");
	if (repodir_fn == NULL)
		return;

	/* add a remote */
	app_source = gs_flatpak_app_new ("test");
	testdir = gs_flatpak_test_get_filename ("app-missing-runtime");
	if (testdir == NULL)
		return;
	testdir_repourl = g_strdup_printf ("file://%s/repo", testdir);
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
	gs_app_set_management_plugin (app_source, plugin);
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	gs_flatpak_app_set_repo_url (app_source, testdir_repourl);
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata = gs_plugin_job_refresh_metadata_new (G_MAXUINT64,
									  GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* find available application */
	keywords[0] = "Bingo";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	gs_test_flush_main_context ();
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	g_assert_no_error (error);
	g_assert_nonnull (list);

	/* make sure there is one entry, the flatpak app */
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);

	/* Install, also installing runtime. This should fail because the
	 * runtime doesn’t exist. Job failure should be reported as an event. */
	events_before = gs_plugin_loader_get_events (plugin_loader);
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	events_after = gs_plugin_loader_get_events (plugin_loader);
	g_assert_cmpuint (events_after->len, >, events_before->len);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpint (gs_app_get_progress (app), ==, GS_APP_PROGRESS_UNKNOWN);

	/* remove the remote */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_UNAVAILABLE);
}

typedef struct {
	gint	 got_progress_installing;  /* atomic */
	gint	 progress_cnt;  /* atomic */
} UpdateObserved;

/* The operation observer (ARCHITECTURE.md, 7.3): called on the thread
 * which runs the update, as a #GsApp notifies nothing */
static void
update_app_observer_cb (GsApp      *app,
			GsAppState  state,
			guint       progress,
			gboolean    allow_cancel,
			gpointer    user_data)
{
	UpdateObserved *observed = user_data;

	g_debug ("state now %s, progress %u%%", gs_app_state_to_string (state), progress);
	if (state == GS_APP_STATE_INSTALLING)
		g_atomic_int_set (&observed->got_progress_installing, TRUE);
	g_atomic_int_inc (&observed->progress_cnt);
}

static gboolean
update_app_action_delay_cb (gpointer user_data)
{
	GMainLoop *loop = (GMainLoop *) user_data;
	g_main_loop_quit (loop);
	return FALSE;
}

static void
update_app_action_finish_sync (GObject *source, GAsyncResult *res, gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source);
	gboolean ret;
	g_autoptr(GError) error = NULL;
	ret = gs_plugin_loader_job_process_finish (plugin_loader, res, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_timeout_add_seconds (5, update_app_action_delay_cb, user_data);
}

static void
gs_plugins_flatpak_runtime_repo_func (GsPluginLoader *plugin_loader)
{
	GsApp *app_source;
	GsApp *runtime;
	const gchar *fn_ref = "test.flatpakref";
	const gchar *fn_repo = "test.flatpakrepo";
	gboolean ret;
	g_autoptr(GFile) fn_repo_file = NULL;
	g_autofree gchar *fn_repourl = NULL;
	g_autofree gchar *testdir2 = NULL;
	g_autofree gchar *testdir2_repourl = NULL;
	g_autofree gchar *testdir = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
	GsApp *app;
	GsAppList *list;
	GsAppList *sources2;
	GsAppList *sources;
	g_autoptr(GsAppList) runtime_list = NULL;
	g_autoptr(GsAppQuery) query = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* write a flatpakrepo file */
	testdir = gs_flatpak_test_get_filename ("only-runtime");
	if (testdir == NULL)
		return;
	ret = gs_flatpak_test_write_repo_file (fn_repo, testdir, &fn_repo_file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* write a flatpakref file */
	fn_repourl = g_file_get_uri (fn_repo_file);
	testdir2 = gs_flatpak_test_get_filename ("app-missing-runtime");
	if (testdir2 == NULL)
		return;
	testdir2_repourl = g_strdup_printf ("file://%s/repo", testdir2);
	ret = gs_flatpak_test_write_ref_file (fn_ref, testdir2_repourl, fn_repourl, &file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* convert it to a GsApp */
	plugin_job_file_to_app = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
								GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app, NULL, &error);
	gs_test_flush_main_context ();
	list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app));
	g_assert_no_error (error);
	g_assert_nonnull (list);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app),
			"user/flatpak/*/org.test.Chiron/master"));
	g_assert_true (gs_app_get_local_file (app) != NULL);

	/* get runtime */
	runtime = gs_app_get_runtime (app);
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/master");
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* check the number of sources */
	query = gs_app_query_new ("component-kinds", (AsComponentKind[]) { AS_COMPONENT_KIND_REPOSITORY, 0 }, NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	sources = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	g_assert_no_error (error);
	g_assert_nonnull (sources);
	g_assert_cmpint (gs_app_list_length (sources), ==, 0);

	/* install, which will install the runtime from the new remote */
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	gs_plugin_loader_job_process_async (plugin_loader, plugin_job_install_apps,
					    NULL,
					    update_app_action_finish_sync,
					    loop);
	g_main_loop_run (loop);
	gs_test_flush_main_context ();
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);

	/* check the number of sources */
	query = gs_app_query_new ("component-kinds", (AsComponentKind[]) { AS_COMPONENT_KIND_REPOSITORY, 0 }, NULL);
	plugin_job_list_apps2 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps2, NULL, &error);
	sources2 = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps2));
	g_assert_no_error (error);
	g_assert_nonnull (sources2);
	g_assert_cmpint (gs_app_list_length (sources2), ==, 1);

	/* remove the app */
	plugin_job_uninstall_apps = gs_plugin_job_uninstall_apps_new (list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UNKNOWN);

	/* remove the runtime */
	runtime_list = gs_app_list_new ();
	gs_app_list_add (runtime_list, runtime);
	plugin_job_uninstall_apps2 = gs_plugin_job_uninstall_apps_new (runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* remove the remote */
	app_source = gs_app_list_index (sources2, 0);
	g_assert_true (app_source != NULL);
	g_assert_cmpstr (gs_app_get_unique_id (app_source), ==, "user/flatpak/*/test/*");
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_UNAVAILABLE);
}

/* same as gs_plugins_flatpak_runtime_repo_func, but this time manually
 * installing the flatpakrepo BEFORE the flatpakref is installed */
static void
gs_plugins_flatpak_runtime_repo_redundant_func (GsPluginLoader *plugin_loader)
{
	GsApp *app_source;
	GsApp *runtime;
	const gchar *fn_ref = "test.flatpakref";
	const gchar *fn_repo = "test.flatpakrepo";
	gboolean ret;
	g_autofree gchar *fn_repourl = NULL;
	g_autofree gchar *testdir2 = NULL;
	g_autofree gchar *testdir2_repourl = NULL;
	g_autofree gchar *testdir = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFile) file_repo = NULL;
	GsApp *app, *app_src;
	GsAppList *app_src_list;
	GsAppList *list;
	GsAppList *sources2;
	GsAppList *sources;
	g_autoptr(GsAppList) runtime_list = NULL;
	g_autoptr(GsAppQuery) query = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* write a flatpakrepo file */
	testdir = gs_flatpak_test_get_filename ("only-runtime");
	if (testdir == NULL)
		return;
	ret = gs_flatpak_test_write_repo_file (fn_repo, testdir, &file_repo, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* convert it to a GsApp */
	plugin_job_file_to_app = gs_plugin_job_file_to_app_new (file_repo, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
								GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app, NULL, &error);
	app_src_list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app));
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (app_src_list);
	g_assert_cmpuint (gs_app_list_length (app_src_list), ==, 1);
	app_src = gs_app_list_index (app_src_list, 0);
	g_assert_cmpint (gs_app_get_kind (app_src), ==, AS_COMPONENT_KIND_REPOSITORY);
	g_assert_cmpint (gs_app_get_state (app_src), ==, GS_APP_STATE_AVAILABLE_LOCAL);
	g_assert_cmpstr (gs_app_get_id (app_src), ==, "test");
	g_assert_cmpstr (gs_app_get_unique_id (app_src), ==, "user/*/*/test/master");
	g_assert_true (gs_app_get_local_file (app_src) != NULL);

	/* install the source manually */
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_src, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);;
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_src), ==, GS_APP_STATE_INSTALLED);

	/* write a flatpakref file */
	fn_repourl = g_file_get_uri (file_repo);
	testdir2 = gs_flatpak_test_get_filename ("app-missing-runtime");
	if (testdir2 == NULL)
		return;
	testdir2_repourl = g_strdup_printf ("file://%s/repo", testdir2);
	ret = gs_flatpak_test_write_ref_file (fn_ref, testdir2_repourl, fn_repourl, &file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* convert it to a GsApp */
	plugin_job_file_to_app2 = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app2, NULL, &error);
	list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app2));
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (list);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app),
			"user/flatpak/*/org.test.Chiron/master"));
	g_assert_true (gs_app_get_local_file (app) != NULL);

	/* get runtime */
	runtime = gs_app_get_runtime (app);
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/master");
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* check the number of sources */
	query = gs_app_query_new ("component-kinds", (AsComponentKind[]) { AS_COMPONENT_KIND_REPOSITORY, 0 }, NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	sources = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	g_assert_no_error (error);
	g_assert_nonnull (sources);
	g_assert_cmpint (gs_app_list_length (sources), ==, 1); /* repo */

	/* install, which will NOT install the runtime from the RuntimeRemote,
	 * but from the existing test repo */
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);

	/* check the number of sources */
	query = gs_app_query_new ("component-kinds", (AsComponentKind[]) { AS_COMPONENT_KIND_REPOSITORY, 0 }, NULL);
	plugin_job_list_apps2 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps2, NULL, &error);
	sources2 = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps2));
	g_assert_no_error (error);
	g_assert_nonnull (sources2);

	/* remove the app */
	plugin_job_uninstall_apps = gs_plugin_job_uninstall_apps_new (list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UNKNOWN);

	/* remove the runtime */
	runtime_list = gs_app_list_new ();
	gs_app_list_add (runtime_list, runtime);
	plugin_job_uninstall_apps2 = gs_plugin_job_uninstall_apps_new (runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* remove the remote */
	app_source = gs_app_list_index (sources2, 0);
	g_assert_true (app_source != NULL);
	g_assert_cmpstr (gs_app_get_unique_id (app_source), ==, "user/flatpak/*/test/*");
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_UNAVAILABLE);
}

static void
gs_plugins_flatpak_broken_remote_func (GsPluginLoader *plugin_loader)
{
	gboolean ret;
	const gchar *fn = "test.flatpakref";
	const gchar *fn_repo = "test.flatpakrepo";
	g_autoptr(GFile) fn_repo_file = NULL;
	g_autofree gchar *fn_repourl = NULL;
	g_autofree gchar *testdir2 = NULL;
	g_autofree gchar *testdir2_repourl = NULL;
	g_autofree gchar *testdir = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
	GsApp *app;
	GsAppList *list;
	g_autoptr(GsApp) app_source = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	GsPlugin *plugin;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* add a remote with only the runtime in */
	app_source = gs_flatpak_app_new ("test");
	testdir = gs_flatpak_test_get_filename ("only-runtime");
	if (testdir == NULL)
		return;
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
	gs_app_set_management_plugin (app_source, plugin);
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	gs_flatpak_app_set_repo_url (app_source, "file:///wont/work");
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* write a flatpakrepo file (the flatpakref below must have a RuntimeRepo=
	 * to avoid a warning) */
	testdir2 = gs_flatpak_test_get_filename ("app-with-runtime");
	if (testdir2 == NULL)
		return;
	ret = gs_flatpak_test_write_repo_file (fn_repo, testdir2, &fn_repo_file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* write a flatpakref file */
	fn_repourl = g_file_get_uri (fn_repo_file);
	testdir2_repourl = g_strdup_printf ("file://%s/repo", testdir2);
	ret = gs_flatpak_test_write_ref_file (fn, testdir2_repourl, fn_repourl, &file, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* convert it to a GsApp */
	plugin_job_file_to_app = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app, NULL, &error);
	list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app));
	g_assert_no_error (error);
	g_assert_nonnull (list);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app),
			"user/flatpak/test/org.test.Chiron/master"));
	g_assert_cmpstr (gs_app_get_url (app, AS_URL_KIND_HOMEPAGE), ==, "http://127.0.0.1/");
	g_assert_cmpstr (gs_app_get_name (app), ==, "Chiron");
	g_assert_cmpstr (gs_app_get_summary (app), ==, "Single line synopsis");
	g_assert_cmpstr (gs_app_get_description (app), ==, "Long description.");
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_true (gs_app_get_local_file (app) != NULL);

	/* remove source */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
}

static void
flatpak_bundle_or_ref_helper (GsPluginLoader *plugin_loader,
                              gboolean        is_bundle)
{
	GsApp *app_tmp;
	GsApp *runtime;
	gboolean ret;
	GsPluginRefineRequireFlags require_flags;
	g_autofree gchar *fn = NULL;
	g_autofree gchar *testdir = NULL;
	g_autofree gchar *testdir_repourl = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = NULL;
	GsApp *app, *app2;
	g_autoptr(GsApp) app_source = NULL;
	GsAppList *list;
	GsAppList *search1;
	GsAppList *search2;
	GsAppList *sources;
	GsAppList *app_list;
	GsAppList *app2_list;
	g_autoptr(GsAppList) runtime_list = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_file_to_app2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps4 = NULL;
	GsPlugin *plugin;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* add a remote with only the runtime in */
	app_source = gs_flatpak_app_new ("test");
	testdir = gs_flatpak_test_get_filename ("only-runtime");
	if (testdir == NULL)
		return;
	testdir_repourl = g_strdup_printf ("file://%s/repo", testdir);
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
	gs_app_set_management_plugin (app_source, plugin);
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	gs_flatpak_app_set_repo_url (app_source, testdir_repourl);
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata = gs_plugin_job_refresh_metadata_new (0,
									  GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* find available application */
	keywords[0] = "runtime";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	g_assert_no_error (error);
	g_assert_nonnull (list);

	/* make sure there is one entry, the flatpak runtime */
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	runtime = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (runtime), ==, "org.test.Runtime");
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/master");
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* install the runtime ahead of time */
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);

	if (is_bundle) {
		/* find the flatpak bundle file */
		fn = gs_flatpak_test_get_filename ("chiron.flatpak");
		if (fn == NULL)
			return;
		file = g_file_new_for_path (fn);
		require_flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME;
	} else {
		const gchar *fn_repo = "test.flatpakrepo";
		g_autoptr(GFile) fn_repo_file = NULL;
		g_autofree gchar *fn_repourl = NULL;
		g_autofree gchar *testdir2 = NULL;
		g_autofree gchar *testdir2_repourl = NULL;

		/* write a flatpakrepo file (the flatpakref below must have a RuntimeRepo=
		 * to avoid a warning) */
		testdir2 = gs_flatpak_test_get_filename ("app-with-runtime");
		if (testdir2 == NULL)
			return;
		ret = gs_flatpak_test_write_repo_file (fn_repo, testdir2, &fn_repo_file, &error);
		g_assert_no_error (error);
		g_assert_true (ret);

		/* write a flatpakref file */
		fn_repourl = g_file_get_uri (fn_repo_file);
		testdir2_repourl = g_strdup_printf ("file://%s/repo", testdir2);
		fn = g_strdup ("test.flatpakref");
		ret = gs_flatpak_test_write_ref_file (fn, testdir2_repourl, fn_repourl, &file, &error);
		g_assert_no_error (error);
		g_assert_true (ret);

		require_flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_URL |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME;
	}

	/* Wait for the flatpak changes to be delivered through the file
	   monitor notifications, which will cleanup plugin cache. */
	g_usleep (G_USEC_PER_SEC);

	/* convert it to a GsApp */
	plugin_job_file_to_app = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE, require_flags);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app, NULL, &error);
	app_list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app));
	g_assert_no_error (error);
	g_assert_nonnull (app_list);
	g_assert_cmpuint (gs_app_list_length (app_list), ==, 1);
	app = gs_app_list_index (app_list, 0);
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_cmpstr (gs_app_get_name (app), ==, "Chiron");
	g_assert_cmpstr (gs_app_get_summary (app), ==, "Single line synopsis");
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_true (gs_app_get_local_file (app) != NULL);
	if (is_bundle) {
		/* Note: The origin is set to "flatpak" here because an origin remote
		 * won't be created until the app is installed.
		 */
		g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app),
				"user/flatpak/flatpak/org.test.Chiron/master"));
		g_assert_true (gs_flatpak_app_get_file_kind (app) == GS_FLATPAK_APP_FILE_KIND_BUNDLE);
		g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE_LOCAL);
	} else {
		g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app),
				"user/flatpak/test/org.test.Chiron/master"));
		g_assert_true (gs_flatpak_app_get_file_kind (app) == GS_FLATPAK_APP_FILE_KIND_REF);
		g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
		g_assert_cmpstr (gs_app_get_url (app, AS_URL_KIND_HOMEPAGE), ==, "http://127.0.0.1/");
		g_assert_cmpstr (gs_app_get_description (app), ==, "Long description.");
	}

	/* get runtime */
	runtime = gs_app_get_runtime (app);
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/master");
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_INSTALLED);

	/* install */
	plugin_job_install_apps2 = gs_plugin_job_install_apps_new (app_list,
								   GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, NULL);
	g_assert_cmpstr (gs_app_get_update_details_markup (app), ==, NULL);

	/* search for the application */
	keywords[0] = "chiron";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps2 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps2, NULL, &error);
	gs_test_flush_main_context ();
	search1 = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps2));
	g_assert_no_error (error);
	g_assert_nonnull (search1);
	g_assert_cmpint (gs_app_list_length (search1), ==, 1);
	app_tmp = gs_app_list_index (search1, 0);
	g_assert_cmpstr (gs_app_get_id (app_tmp), ==, "org.test.Chiron");

	/* convert it to a GsApp again, and get the installed thing */
	plugin_job_file_to_app2 = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_NONE,
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_file_to_app2, NULL, &error);
	app2_list = gs_plugin_job_file_to_app_get_result_list (GS_PLUGIN_JOB_FILE_TO_APP (plugin_job_file_to_app2));
	g_assert_no_error (error);
	g_assert_nonnull (app2_list);
	g_assert_cmpuint (gs_app_list_length (app2_list), ==, 1);
	app2 = gs_app_list_index (app2_list, 0);
	g_assert_cmpint (gs_app_get_state (app2), ==, GS_APP_STATE_INSTALLED);
	if (is_bundle) {
		g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app2),
				"user/flatpak/chiron-origin/org.test.Chiron/master"));
	} else {
		/* Note: the origin is now test-1 because that remote was created from the
		 * RuntimeRepo= setting
		 */
		g_assert_true (as_utils_data_id_equal (gs_app_get_unique_id (app2),
			  "user/flatpak/test-1/org.test.Chiron/master"));
	}

	/* remove app */
	plugin_job_uninstall_apps = gs_plugin_job_uninstall_apps_new (app2_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* remove runtime */
	runtime_list = gs_app_list_new ();
	gs_app_list_add (runtime_list, runtime);
	plugin_job_uninstall_apps2 = gs_plugin_job_uninstall_apps_new (runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* remove source */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	if (!is_bundle) {
		/* remove remote added by RuntimeRepo= in flatpakref */
		g_autoptr(GsApp) runtime_source = gs_flatpak_app_new ("test-1");
		gs_app_set_kind (runtime_source, AS_COMPONENT_KIND_REPOSITORY);
		plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
		gs_app_set_management_plugin (runtime_source, plugin);
		gs_app_set_state (runtime_source, GS_APP_STATE_INSTALLED);
		plugin_job_manage_repository3 = gs_plugin_job_manage_repository_new (runtime_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
		ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository3, NULL, &error);
		g_assert_no_error (error);
		g_assert_true (ret);
	}

	/* there should be no sources now */
	query = gs_app_query_new ("component-kinds", (AsComponentKind[]) { AS_COMPONENT_KIND_REPOSITORY, 0 }, NULL);
	plugin_job_list_apps3 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps3, NULL, &error);
	sources = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps3));
	g_assert_no_error (error);
	g_assert_true (sources != NULL);
	g_assert_cmpint (gs_app_list_length (sources), ==, 0);

	/* there should be no matches now */
	keywords[0] = "chiron";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps4 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps4, NULL, &error);
	gs_test_flush_main_context ();
	search2 = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps4));
	g_assert_no_error (error);
	g_assert_true (search2 != NULL);
	g_assert_cmpint (gs_app_list_length (search2), ==, 0);
}

static void
gs_plugins_flatpak_ref_func (GsPluginLoader *plugin_loader)
{
	flatpak_bundle_or_ref_helper (plugin_loader, FALSE);
}

static void
gs_plugins_flatpak_bundle_func (GsPluginLoader *plugin_loader)
{
	flatpak_bundle_or_ref_helper (plugin_loader, TRUE);
}

static void
gs_plugins_flatpak_count_signal_cb (GObject *object, guint *cnt)
{
	if (cnt != NULL)
		(*cnt)++;
}

static void
gs_plugins_flatpak_app_update_func (GsPluginLoader *plugin_loader)
{
	GsApp *app;
	GsApp *app_tmp;
	GsApp *runtime;
	UpdateObserved observed = { FALSE, 0 };
	gboolean ret;
	guint observer_id;
	guint pending_app_changed_cnt = 0;
	guint pending_apps_changed_id;
	guint updates_changed_cnt = 0;
	guint updates_changed_id;
	g_autofree gchar *repodir1_fn = NULL;
	g_autofree gchar *repodir2_fn = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsApp) app_source = NULL;
	g_autoptr(GsApp) old_runtime = NULL;
	GsAppList *list;
	GsAppList *list_updates;
	g_autoptr(GsAppList) old_runtime_list = NULL;
	g_autoptr(GsAppList) runtime_list = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_update_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
	g_autofree gchar *repo_path = NULL;
	g_autofree gchar *repo_url = NULL;
	GsPlugin *plugin;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };
	g_autoptr(GsAppList) update_apps_list = NULL;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* no files to use */
	repodir1_fn = gs_flatpak_test_get_filename ("app-with-runtime/repo");
	if (repodir1_fn == NULL)
		return;
	repodir2_fn = gs_flatpak_test_get_filename ("app-update/repo");
	if (repodir2_fn == NULL)
		return;

	/* add indirection so we can switch this after install */
	repo_path = g_build_filename (g_getenv ("GS_TEST_FLATPAK_DATADIR"), "repo", NULL);
	unlink (repo_path);
	g_assert_true (symlink (repodir1_fn, repo_path) == 0);

	/* add a remote */
	app_source = gs_flatpak_app_new ("test");
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
	gs_app_set_management_plugin (app_source, plugin);
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	repo_url = g_strdup_printf ("file://%s", repo_path);
	gs_flatpak_app_set_repo_url (app_source, repo_url);
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata = gs_plugin_job_refresh_metadata_new (G_MAXUINT64,
									  GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);

	/* find available application */
	keywords[0] = "Bingo";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (list);

	/* make sure there is one entry, the flatpak app */
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);

	/* install, also installing runtime */
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, NULL);
	g_assert_cmpstr (gs_app_get_update_details_markup (app), ==, NULL);

	/* switch to the new repo */
	g_assert_true (unlink (repo_path) == 0);
	g_assert_true (symlink (repodir2_fn, repo_path) == 0);

	/* invalidate plugin cache now, do not wait on internal bits to do it on idle */
	gs_plugin_cache_invalidate (plugin);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata2 = gs_plugin_job_refresh_metadata_new (0,  /* force now */
									   GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);

	/* get the updates list */
	query = gs_app_query_new ("is-for-update", GS_APP_QUERY_TRISTATE_TRUE,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPDATE_DETAILS,
				  NULL);
	plugin_job_list_apps2 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps2, NULL, &error);
	gs_test_flush_main_context ();
	list_updates = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps2));
	g_assert_no_error (error);
	g_assert_nonnull (list_updates);

	/* make sure there is one entry */
	g_assert_cmpint (gs_app_list_length (list_updates), ==, 1);
	for (guint i = 0; i < gs_app_list_length (list_updates); i++) {
		app_tmp = gs_app_list_index (list_updates, i);
		g_debug ("got update %s", gs_app_get_unique_id (app_tmp));
	}

	/* check that the runtime is not the update's one */
	old_runtime = gs_app_get_runtime (app);
	g_assert_true (old_runtime != NULL);
	g_object_ref (old_runtime);
	g_assert_cmpstr (gs_app_get_branch (old_runtime), !=, "new_master");

	/* use the returned app, which can be a different object instance from previously */
	app = gs_app_list_lookup (list_updates, "*/flatpak/test/org.test.Chiron/*");
	g_assert_nonnull (app);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE_LIVE);
	g_assert_cmpstr (gs_app_get_update_details_markup (app), ==, "Version 1.2.4:\nThis is best.");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, "1.2.4");

	/* care about signals */
	pending_apps_changed_id =
		g_signal_connect (plugin_loader, "pending-apps-changed",
				  G_CALLBACK (gs_plugins_flatpak_count_signal_cb),
				  &pending_app_changed_cnt);
	updates_changed_id =
		g_signal_connect (plugin, "updates-changed",
				  G_CALLBACK (gs_plugins_flatpak_count_signal_cb),
				  &updates_changed_cnt);
	observer_id = gs_app_add_operation_observer (app, update_app_observer_cb, &observed, NULL);

	/* use a mainloop so we get the events in the default context */
	update_apps_list = gs_app_list_new ();
	gs_app_list_add (update_apps_list, app);
	plugin_job_update_apps = gs_plugin_job_update_apps_new (update_apps_list, GS_PLUGIN_UPDATE_APPS_FLAGS_NO_DOWNLOAD);
	gs_plugin_loader_job_process_async (plugin_loader, plugin_job_update_apps,
					    NULL,
					    update_app_action_finish_sync,
					    loop);
	g_main_loop_run (loop);
	gs_test_flush_main_context ();
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.4");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, NULL);
	g_assert_cmpstr (gs_app_get_update_details_markup (app), ==, NULL);
	g_assert_true (gs_app_get_progress (app) == GS_APP_PROGRESS_UNKNOWN ||
		       gs_app_get_progress (app) == 100);
	g_assert_true (g_atomic_int_get (&observed.got_progress_installing));
	//g_assert_cmpint (g_atomic_int_get (&observed.progress_cnt), >, 20); //FIXME: bug in OSTree
	g_assert_cmpint (pending_app_changed_cnt, ==, 0);
	g_assert_cmpint (updates_changed_cnt, ==, 1);

	/* check that the app's runtime has changed */
	runtime = gs_app_get_runtime (app);
	g_assert_true (runtime != NULL);
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/new_master");
	g_assert_true (old_runtime != runtime);
	g_assert_cmpstr (gs_app_get_branch (runtime), ==, "new_master");
	g_assert_true (gs_app_get_state (runtime) == GS_APP_STATE_INSTALLED);

	/* no longer care */
	g_signal_handler_disconnect (plugin_loader, pending_apps_changed_id);
	g_signal_handler_disconnect (plugin, updates_changed_id);
	gs_app_remove_operation_observer (app, observer_id);

	/* remove the app */
	plugin_job_uninstall_apps = gs_plugin_job_uninstall_apps_new (update_apps_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* remove the old_runtime */
	g_assert_cmpstr (gs_app_get_unique_id (old_runtime), ==, "user/flatpak/test/org.test.Runtime/master");
	old_runtime_list = gs_app_list_new ();
	gs_app_list_add (old_runtime_list, old_runtime);
	plugin_job_uninstall_apps2 = gs_plugin_job_uninstall_apps_new (old_runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);

	/* remove the runtime */
	g_assert_cmpstr (gs_app_get_unique_id (runtime), ==, "user/flatpak/test/org.test.Runtime/new_master");
	runtime_list = gs_app_list_new ();
	gs_app_list_add (runtime_list, runtime);
	plugin_job_uninstall_apps3 = gs_plugin_job_uninstall_apps_new (runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps3, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);

	/* remove the remote */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_UNAVAILABLE);

	/* to not have deleted the "flatpak/tests/app-update/repo" content */
	unlink (repo_path);
}

static void
gs_plugins_flatpak_runtime_extension_func (GsPluginLoader *plugin_loader)
{
	GsApp *app;
	GsApp *runtime;
	GsApp *app_tmp;
	UpdateObserved observed = { FALSE, 0 };
	gboolean ret;
	guint observer_id;
	guint pending_app_changed_cnt = 0;
	guint pending_apps_changed_id;
	guint updates_changed_cnt = 0;
	guint updates_changed_id;
	g_autofree gchar *repodir1_fn = NULL;
	g_autofree gchar *repodir2_fn = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsApp) app_source = NULL;
	g_autoptr(GsApp) extension = NULL;
	GsAppList *list;
	GsAppList *list_updates;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_install_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_refresh_metadata2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_update_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_list_apps3 = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps = NULL;
	g_autoptr(GsPluginJob) plugin_job_uninstall_apps2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;
	g_autoptr(GMainLoop) loop = g_main_loop_new (NULL, FALSE);
	g_autofree gchar *repo_path = NULL;
	g_autofree gchar *repo_url = NULL;
	GsPlugin *plugin;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };
	g_autoptr(GsAppList) update_apps_list = NULL;
	g_autoptr(GsAppList) runtime_list = NULL;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	g_assert_true (gs_plugin_loader_get_enabled (plugin_loader, "flatpak"));

	/* no files to use */
	repodir1_fn = gs_flatpak_test_get_filename ("app-extension/repo");
	if (repodir1_fn == NULL)
		return;
	repodir2_fn = gs_flatpak_test_get_filename ("app-extension-update/repo");
	if (repodir2_fn == NULL)
		return;

	/* add indirection so we can switch this after install */
	repo_path = g_build_filename (g_getenv ("GS_TEST_FLATPAK_DATADIR"), "repo", NULL);
	g_assert_cmpint (symlink (repodir1_fn, repo_path), ==, 0);

	/* add a remote */
	app_source = gs_flatpak_app_new ("test");
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	plugin = gs_plugin_loader_find_plugin (plugin_loader, "flatpak");
	gs_app_set_management_plugin (app_source, plugin);
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	repo_url = g_strdup_printf ("file://%s", repo_path);
	gs_flatpak_app_set_repo_url (app_source, repo_url);
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_INSTALLED);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata = gs_plugin_job_refresh_metadata_new (G_MAXUINT64,
									  GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);

	/* find available application */
	keywords[0] = "Bingo";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps, NULL, &error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps));
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (list);

	/* make sure there is one entry, the flatpak app */
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);

	/* install, also installing runtime and suggested extensions */
	plugin_job_install_apps = gs_plugin_job_install_apps_new (list,
								  GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_install_apps, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");

	/* check if the extension was installed */
	extension = app_create (plugin_loader,
				"user/flatpak/*/org.test.Chiron.Extension/master",
				&error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (extension);

	g_assert_cmpint (gs_app_get_state (extension), ==, GS_APP_STATE_INSTALLED);

	/* switch to the new repo (to get the update) */
	g_assert_cmpint (unlink (repo_path), ==, 0);
	g_assert_cmpint (symlink (repodir2_fn, repo_path), ==, 0);

	/* refresh the appstream metadata */
	plugin_job_refresh_metadata2 = gs_plugin_job_refresh_metadata_new (0,  /* force now */
									   GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_refresh_metadata2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* get the updates list */
	query = gs_app_query_new ("is-for-update", GS_APP_QUERY_TRISTATE_TRUE,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPDATE_DETAILS,
				  NULL);
	plugin_job_list_apps2 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);
	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps2, NULL, &error);
	list_updates = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps2));
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (list_updates);

	g_assert_cmpint (gs_app_list_length (list_updates), ==, 1);
	for (guint i = 0; i < gs_app_list_length (list_updates); i++) {
		app_tmp = gs_app_list_index (list_updates, i);
		g_debug ("got update %s", gs_app_get_unique_id (app_tmp));
	}

	/* check that the extension has no update */
	app_tmp = gs_app_list_lookup (list_updates, "*/flatpak/test/org.test.Chiron.Extension/*");
	g_assert_null (app_tmp);

	/* check that the app has an update (it's affected by the extension's update) */
	app = gs_app_list_lookup (list_updates, "*/flatpak/test/org.test.Chiron/*");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE_LIVE);

	/* care about signals */
	pending_apps_changed_id =
		g_signal_connect (plugin_loader, "pending-apps-changed",
				  G_CALLBACK (gs_plugins_flatpak_count_signal_cb),
				  &pending_app_changed_cnt);
	updates_changed_id =
		g_signal_connect (plugin, "updates-changed",
				  G_CALLBACK (gs_plugins_flatpak_count_signal_cb),
				  &updates_changed_cnt);
	observer_id = gs_app_add_operation_observer (app, update_app_observer_cb, &observed, NULL);

	/* use a mainloop so we get the events in the default context */
	update_apps_list = gs_app_list_new ();
	gs_app_list_add (update_apps_list, app);
	plugin_job_update_apps = gs_plugin_job_update_apps_new (update_apps_list, GS_PLUGIN_UPDATE_APPS_FLAGS_NO_DOWNLOAD);
	gs_plugin_loader_job_process_async (plugin_loader, plugin_job_update_apps,
					    NULL,
					    update_app_action_finish_sync,
					    loop);
	g_main_loop_run (loop);
	gs_test_flush_main_context ();

	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1.2.3");
	g_assert_true (g_atomic_int_get (&observed.got_progress_installing));
	g_assert_cmpint (pending_app_changed_cnt, ==, 0);

	/* The install refreshes GsApp-s cache, thus re-get the extension */
	g_clear_object (&extension);
	extension = app_create (plugin_loader,
				"user/flatpak/*/org.test.Chiron.Extension/master",
				&error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (extension);

	/* check the extension's state after the update */
	g_assert_cmpint (gs_app_get_state (extension), ==, GS_APP_STATE_INSTALLED);

	/* no longer care */
	g_signal_handler_disconnect (plugin_loader, pending_apps_changed_id);
	g_signal_handler_disconnect (plugin, updates_changed_id);
	gs_app_remove_operation_observer (app, observer_id);

	/* Reload the 'app', as it could change due to repo change */
	keywords[0] = "Bingo";
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  NULL);
	plugin_job_list_apps3 = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_clear_object (&query);

	gs_plugin_loader_job_process (plugin_loader, plugin_job_list_apps3, NULL, &error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job_list_apps3));
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_nonnull (list);

	/* make sure there is one entry, the flatpak app */
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.test.Chiron");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);

	/* getting the runtime for later removal */
	runtime = gs_app_get_runtime (app);
	g_assert_nonnull (runtime);

	/* remove the app */
	plugin_job_uninstall_apps = gs_plugin_job_uninstall_apps_new (list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* remove the runtime */
	runtime_list = gs_app_list_new ();
	gs_app_list_add (runtime_list, runtime);
	plugin_job_uninstall_apps2 = gs_plugin_job_uninstall_apps_new (runtime_list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_uninstall_apps2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (runtime), ==, GS_APP_STATE_AVAILABLE);

	/* remove the remote */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (ret);
	g_assert_cmpint (gs_app_get_state (app_source), ==, GS_APP_STATE_UNAVAILABLE);

	/* verify that the extension has been removed by the app's removal */
	g_assert_false (gs_app_is_installed (extension));
}

static void
assert_compare_bus_policies (const GsBusPolicy * const *bus_policies,
                             size_t                     n_bus_policies,
                             const GsBusPolicy * const *expected_bus_policies,
                             size_t                     n_expected_bus_policies)
{
	g_assert_true ((bus_policies == NULL) == (n_bus_policies == 0));
	g_assert_true ((expected_bus_policies == NULL) == (n_expected_bus_policies == 0));
	g_assert_cmpuint (n_bus_policies, ==, n_expected_bus_policies);

	for (size_t i = 0; i < n_bus_policies; i++) {
		const GsBusPolicy *a = bus_policies[i], *b = expected_bus_policies[i];

		g_assert_cmpint (a->bus_type, ==, b->bus_type);
		g_assert_cmpstr (a->bus_name, ==, b->bus_name);
		g_assert_cmpint (a->permission, ==, b->permission);
	}
}

#if !GLIB_CHECK_VERSION(2,89,0)
/*
 * Copied as a fallback from GLib. We can drop this once we depend on
 * GLib ≥ 2.89.0.
 * Copyright 2026 Philip Withnall
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
static inline gboolean
g_set_str_take (char **str_pointer,
                char  *new_str)
{
  /* You could pass the value of `*str_pointer` in to this function, but you
   * really should do it using g_steal_pointer() to document the ownership
   * transfer. */
  if (*str_pointer == new_str)
    return FALSE;

  if (*str_pointer != NULL &&
      new_str != NULL &&
      strcmp (*str_pointer, new_str) == 0)
    {
      g_free (new_str);
      return FALSE;
    }

  g_free (*str_pointer);
  *str_pointer = new_str;
  new_str = NULL;  /* stolen */

  return TRUE;
}
#endif

/* Replaces the repository served at @serverdir by the one of @testdir, as
 * publishing to a remote does. */
static void
gs_flatpak_test_serve_repo (const gchar *testdir,
                            const gchar *serverdir)
{
	g_autofree gchar *src = g_build_filename (testdir, "repo", NULL);
	g_autofree gchar *dest = g_build_filename (serverdir, "repo", NULL);
	const gchar *argv[] = { "cp", "-a", src, dest, NULL };
	gint wait_status = 0;
	g_autoptr(GError) error = NULL;

	gs_utils_rmtree (dest, NULL);
	g_assert_cmpint (g_mkdir_with_parents (serverdir, 0755), ==, 0);
	g_spawn_sync (NULL, (gchar **) argv, NULL, G_SPAWN_SEARCH_PATH,
		      NULL, NULL, NULL, NULL, &wait_status, &error);
	g_assert_no_error (error);
	g_spawn_check_wait_status (wait_status, &error);
	g_assert_no_error (error);
}

/* Refines an app which is not installed, and whose remote is not known, so
 * that the flatpak plugin looks its ref up in the remotes. */
static GsApp *
gs_flatpak_test_refine_chiron (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsApp) app = gs_flatpak_app_new ("org.test.Chiron");
	g_autofree gchar *ref = g_strdup_printf ("app/org.test.Chiron/%s/master",
						 flatpak_get_default_arch ());
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ret;

	gs_app_set_kind (app, AS_COMPONENT_KIND_DESKTOP_APP);
	gs_app_set_bundle_kind (app, AS_BUNDLE_KIND_FLATPAK);
	gs_app_add_source (app, ref);
	gs_app_set_management_plugin (app, gs_plugin_loader_find_plugin (plugin_loader, "flatpak"));

	plugin_job = gs_plugin_job_refine_new_for_app (app, GS_PLUGIN_REFINE_FLAGS_NONE,
						       GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	return g_steal_pointer (&app);
}

/* The refs of a remote are listed once and kept. A ref published to the
 * remote after that is not in the listing, and must still be found. */
static void
gs_plugins_flatpak_ref_published_later_func (GsPluginLoader *plugin_loader)
{
	gboolean ret;
	g_autofree gchar *testdir = NULL;
	g_autofree gchar *testdir2 = NULL;
	g_autofree gchar *serverdir = NULL;
	g_autofree gchar *serverdir_repourl = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsApp) app_source = NULL;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GsApp) app2 = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository = NULL;
	g_autoptr(GsPluginJob) plugin_job_manage_repository2 = NULL;

	/* drop all caches */
	gs_utils_rmtree (g_getenv ("GS_TEST_CACHEDIR"), NULL);
	gs_test_reinitialise_plugin_loader (plugin_loader, allowlist, NULL);

	/* no flatpak, abort */
	if (!gs_plugin_loader_get_enabled (plugin_loader, "flatpak"))
		return;

	/* the remote first serves only the runtime */
	testdir = gs_flatpak_test_get_filename ("only-runtime");
	testdir2 = gs_flatpak_test_get_filename ("app-with-runtime");
	if (testdir == NULL || testdir2 == NULL)
		return;
	serverdir = g_build_filename (g_getenv ("GS_TEST_FLATPAK_DATADIR"), "published-later", NULL);
	gs_flatpak_test_serve_repo (testdir, serverdir);

	app_source = gs_flatpak_app_new ("test");
	gs_app_set_kind (app_source, AS_COMPONENT_KIND_REPOSITORY);
	gs_app_set_management_plugin (app_source, gs_plugin_loader_find_plugin (plugin_loader, "flatpak"));
	gs_app_set_state (app_source, GS_APP_STATE_AVAILABLE);
	serverdir_repourl = g_strdup_printf ("file://%s/repo", serverdir);
	gs_flatpak_app_set_repo_url (app_source, serverdir_repourl);
	plugin_job_manage_repository = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* this lists the refs of the remote, which has no app yet */
	app = gs_flatpak_test_refine_chiron (plugin_loader);
	g_assert_null (gs_app_get_origin (app));

	/* publish the app; nothing on this machine changes */
	gs_flatpak_test_serve_repo (testdir2, serverdir);

	app2 = gs_flatpak_test_refine_chiron (plugin_loader);
	g_assert_cmpstr (gs_app_get_origin (app2), ==, "test");

	/* remove the remote */
	plugin_job_manage_repository2 = gs_plugin_job_manage_repository_new (app_source, GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE);
	ret = gs_plugin_loader_job_process (plugin_loader, plugin_job_manage_repository2, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);
	gs_utils_rmtree (serverdir, NULL);
}

static void
gs_plugins_flatpak_app_permissions (GsPluginLoader *plugin_loader)
{
	const struct {
		/* Input; any of these can contain multiple lines separated by \n */
		const char *app_metadata_context;
		const char *app_metadata_session_bus_policy;
		const char *app_metadata_system_bus_policy;

		/* Output */
		GsAppPermissionsFlags expected_flags;
		const char * const *expected_filesystem_read;
		const char * const *expected_filesystem_full;
		const GsBusPolicy * const *expected_bus_policies;
		size_t n_expected_bus_policies;
	} vectors[] = {
		{
			.app_metadata_context = "sockets=system-bus;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SYSTEM_BUS | GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_context = "sockets=session-bus;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SESSION_BUS | GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_context = "sockets=x11;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_X11,
		},
		{
			.app_metadata_context = "sockets=x11;fallback-x11",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_X11,
		},
		{
			.app_metadata_context = "sockets=wayland;fallback-x11",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_context = "sockets=inherit-wayland-socket;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_context = "sockets=pulseaudio;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_AUDIO_DEVICES,
		},
		{
			.app_metadata_context = "sockets=gpg-agent;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_context = "sockets=cups;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_DEVICES,
		},
		{
			.app_metadata_context = "sockets=pcsc;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_DEVICES,
		},
		{
			.app_metadata_context = "sockets=ssh-auth;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_context = "sockets=new-and-unknown-value;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_context = "sockets=",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_context = "devices=all;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_DEVICES,
		},
		{
			.app_metadata_context = "devices=input;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_INPUT_DEVICES,
		},
		{
			.app_metadata_context = "devices=shm;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SYSTEM_DEVICES,
		},
		{
			.app_metadata_context = "devices=kvm;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SYSTEM_DEVICES,
		},
		{
			.app_metadata_context = "devices=all;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_DEVICES,
		},
		{
			.app_metadata_context = "shared=network;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NETWORK,
		},
		{
			.app_metadata_context = "filesystems=home;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_HOME_FULL,
		},
		{
			.app_metadata_context = "filesystems=home:rw;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_HOME_FULL,
		},
		{
			.app_metadata_context = "filesystems=home:ro;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_HOME_READ,
		},
		{
			.app_metadata_context = "filesystems=xdg-config/kdeglobals:ro;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_context = "filesystems=xdg-download;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_DOWNLOADS_FULL,
		},
		{
			.app_metadata_context = "filesystems=home;home:ro",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_HOME_FULL,
		},
		{
			.app_metadata_context = "filesystems=~:rw;~:ro;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_HOME_FULL,
		},
		{
			.app_metadata_context = "filesystems=host;host:ro",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_FULL,
		},
		{
			.app_metadata_context = "filesystems=xdg-run/pipewire-0;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SCREEN | GS_APP_PERMISSIONS_FLAGS_AUDIO_DEVICES,
		},
		{
			.app_metadata_context = "filesystems=xdg-run/gvfsd;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_FULL,
		},
		{
			.app_metadata_context = "filesystems=xdg-download/blobby;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_full = (const char *[]) { "Downloads subfolder blobby", NULL },
		},
		{
			.app_metadata_context = "filesystems=xdg-templates/blobfish:ro;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_read = (const char *[]) { "Templates subfolder blobfish", NULL },
		},
		{
			.app_metadata_context = "filesystems=xdg-videos/music:rw;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_full = (const char *[]) { "Videos subfolder music", NULL },
		},
		{
			.app_metadata_context = "filesystems=xdg-run/my-app:create;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_full = (const char *[]) { "User runtime subfolder my-app", NULL },
		},
		{
			.app_metadata_context = "filesystems=/some/arbitrary/blobfish/path:ro;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_read = (const char *[]) { "System folder /some/arbitrary/blobfish/path", NULL },
		},
		{
			.app_metadata_context = "filesystems=/some/arbitrary/blobfish/path:rw;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_full = (const char *[]) { "System folder /some/arbitrary/blobfish/path", NULL },
		},
		{
			.app_metadata_context = "filesystems=something-unexpected:ro;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_read = (const char *[]) { "Filesystem access to something-unexpected", NULL },
		},
		{
			.app_metadata_context = "filesystems=something-unexpected:rw;",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER,
			.expected_filesystem_full = (const char *[]) { "Filesystem access to something-unexpected", NULL },
		},
		{
			.app_metadata_session_bus_policy = "ca.desrt.dconf=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SETTINGS,
		},
		{
			.app_metadata_session_bus_policy = "org.freedesktop.Flatpak=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_session_bus_policy = "org.freedesktop.impl.portal.PermissionStore=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
		},
		{
			.app_metadata_session_bus_policy = "org.gtk.vfs.anything=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_FULL,
		},
		{
			.app_metadata_session_bus_policy = "org.example.Test=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_session_bus_policy = "org.example.Test.AnotherLevel=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_session_bus_policy = "org.mpris.MediaPlayer2.org.example.Test=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_session_bus_policy = "org.example.Test.Devel=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_session_bus_policy = "org.freedesktop.DBus=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_session_bus_policy = "org.freedesktop.DBus=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_BUS_POLICY_OTHER,
			.expected_bus_policies = (const GsBusPolicy*[]) {
				&(const GsBusPolicy) { G_BUS_TYPE_SESSION, (char *) "org.freedesktop.DBus", GS_BUS_POLICY_PERMISSION_OWN },
			},
			.n_expected_bus_policies = 1,
		},
		{
			.app_metadata_context = "sockets=session-bus;",
			.app_metadata_session_bus_policy = "org.freedesktop.DBus=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_SESSION_BUS | GS_APP_PERMISSIONS_FLAGS_ESCAPE_SANDBOX,
			.n_expected_bus_policies = 0,  /* the SESSION_BUS flag overrides ‘other’ policies */
		},
		{
			.app_metadata_session_bus_policy = "org.freedesktop.portal.SomePortal=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_NONE,
		},
		{
			.app_metadata_session_bus_policy = "org.freedesktop.portal.SomeOtherPortal=own",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_BUS_POLICY_OTHER,
			.expected_bus_policies = (const GsBusPolicy*[]) {
				&(const GsBusPolicy) { G_BUS_TYPE_SESSION, (char *) "org.freedesktop.portal.SomeOtherPortal", GS_BUS_POLICY_PERMISSION_OWN },
			},
			.n_expected_bus_policies = 1,
		},
		{
			.app_metadata_system_bus_policy = "org.freedesktop.SomeDaemon=talk",
			.expected_flags = GS_APP_PERMISSIONS_FLAGS_BUS_POLICY_OTHER,
			.expected_bus_policies = (const GsBusPolicy*[]) {
				&(const GsBusPolicy) { G_BUS_TYPE_SYSTEM, (char *) "org.freedesktop.SomeDaemon", GS_BUS_POLICY_PERMISSION_TALK },
			},
			.n_expected_bus_policies = 1,
		},
	};

	for (size_t i = 0; i < G_N_ELEMENTS (vectors); i++) {
		g_autofree char *app_metadata = NULL;
		g_autoptr(GKeyFile) key_file = NULL;
		g_autoptr(GError) local_error = NULL;
		g_autoptr(GsAppPermissions) permissions = NULL;
		GsAppPermissionsFlags flags;
		const GPtrArray *read, *full;
		const GsBusPolicy * const *bus_policies;
		size_t n_bus_policies;

		/* Build the metadata, to save the @vectors array being really repetitive */
		app_metadata = g_strdup_printf (
			"# Test %" G_GSIZE_FORMAT "\n"
			"[Application]\n"
			"name=org.example.Test\n",
			i);
		if (vectors[i].app_metadata_context != NULL)
			g_set_str_take (&app_metadata,
					g_strconcat (app_metadata,
						     "[Context]\n",
						     vectors[i].app_metadata_context,
						     "\n",
						     NULL));
		if (vectors[i].app_metadata_session_bus_policy != NULL)
			g_set_str_take (&app_metadata,
					g_strconcat (app_metadata,
						     "[Session Bus Policy]\n",
						     vectors[i].app_metadata_session_bus_policy,
						     "\n",
						     NULL));
		if (vectors[i].app_metadata_system_bus_policy != NULL)
			g_set_str_take (&app_metadata,
					g_strconcat (app_metadata,
						     "[System Bus Policy]\n",
						     vectors[i].app_metadata_system_bus_policy,
						     "\n",
						     NULL));

		g_test_message ("%s", app_metadata);

		key_file = g_key_file_new ();
		g_key_file_load_from_data (key_file,
					   app_metadata, strlen (app_metadata),
					   G_KEY_FILE_NONE, &local_error);
		g_assert_no_error (local_error);

		permissions = gs_flatpak_app_build_permissions_from_metadata (key_file);
		g_assert_nonnull (permissions);
		g_assert_true (gs_app_permissions_is_sealed (permissions));

		flags = gs_app_permissions_get_flags (permissions);
		g_assert_cmpint (flags, ==, vectors[i].expected_flags);

		read = gs_app_permissions_get_filesystem_read (permissions);
		full = gs_app_permissions_get_filesystem_full (permissions);

		/* It’s convenient if these APIs return `NULL` iff they are empty */
		g_assert_true (read == NULL || read->len > 0);
		g_assert_true (full == NULL || full->len > 0);

		/* If this flag is set, it needs to list at least one ‘other’ filesystem */
		g_assert_true (((flags & GS_APP_PERMISSIONS_FLAGS_FILESYSTEM_OTHER) != 0) == (read != NULL || full != NULL));

		g_assert_cmpstrv ((read != NULL) ? read->pdata : NULL, vectors[i].expected_filesystem_read);
		g_assert_cmpstrv ((full != NULL) ? full->pdata : NULL, vectors[i].expected_filesystem_full);

		/* Finally, check the bus policies */
		bus_policies = gs_app_permissions_get_bus_policies (permissions, &n_bus_policies);

		/* If this flag is set, it needs to list at least one ‘other’ bus policy */
		g_assert_true (((flags & GS_APP_PERMISSIONS_FLAGS_BUS_POLICY_OTHER) != 0) == (n_bus_policies > 0));

		assert_compare_bus_policies (bus_policies, n_bus_policies,
					     vectors[i].expected_bus_policies, vectors[i].n_expected_bus_policies);
	}
}

int
main (int argc, char **argv)
{
	g_autofree gchar *tmp_root = NULL;
	gboolean ret;
	int retval;
	g_autofree gchar *xml = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginLoader) plugin_loader = NULL;

	/* While we use %G_TEST_OPTION_ISOLATE_DIRS to create temporary directories
	 * for each of the tests, we want to use the system MIME registry, assuming
	 * that it exists and correctly has shared-mime-info installed. */
	g_content_type_set_mime_dirs (NULL);

	/* Similarly, add the system-wide icon theme path before it’s
	 * overwritten by %G_TEST_OPTION_ISOLATE_DIRS. */
	gs_test_expose_icon_theme_paths ();

	gs_test_init (&argc, &argv);
	g_setenv ("GS_XMLB_VERBOSE", "1", TRUE);
	g_setenv ("GS_TEST_PLUGIN_ERROR_FAIL_HARD", "1", TRUE);

	/* Use a common cache directory for all tests, since the appstream
	 * plugin uses it and cannot be reinitialised for each test. */
	tmp_root = g_dir_make_tmp ("gnome-software-flatpak-test-XXXXXX", NULL);
	g_assert_true (tmp_root != NULL);
	g_setenv ("GS_TEST_CACHEDIR", tmp_root, TRUE);
	g_setenv ("GS_TEST_FLATPAK_DATADIR", tmp_root, TRUE);

	/* allow dist'ing with no gnome-software installed */
	if (g_getenv ("GS_TEST_SKIP_ALL") != NULL)
		return 0;

	xml = g_strdup ("<?xml version=\"1.0\"?>\n"
		"<components version=\"0.9\">\n"
		"  <component type=\"desktop\">\n"
		"    <id>zeus.desktop</id>\n"
		"    <name>Zeus</name>\n"
		"    <summary>A teaching application</summary>\n"
		"  </component>\n"
		"</components>\n");
	g_setenv ("GS_TEST_APPSTREAM_XML", xml, TRUE);

	/* we can only load this once per process */
	plugin_loader = gs_plugin_loader_new (NULL, NULL);
	gs_plugin_loader_add_location (plugin_loader, LOCALPLUGINDIR);
	gs_plugin_loader_add_location (plugin_loader, LOCALPLUGINDIR_CORE);
	ret = gs_plugin_loader_setup (plugin_loader,
				      allowlist,
				      NULL,
				      NULL,
				      &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	/* plugin tests go here */
	g_test_add_data_func ("/gnome-software/plugins/flatpak/app-with-runtime",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_app_with_runtime_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/app-missing-runtime",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_app_missing_runtime_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/ref",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_ref_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/bundle",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_bundle_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/broken-remote",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_broken_remote_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/runtime-repo",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_runtime_repo_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/runtime-repo-redundant",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_runtime_repo_redundant_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/app-runtime-extension",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_runtime_extension_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/app-update-runtime",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_app_update_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/repo",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_repo_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/repo{non-ascii}",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_repo_non_ascii_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/ref-published-later",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_ref_published_later_func);
	g_test_add_data_func ("/gnome-software/plugins/flatpak/app-permissions",
			      plugin_loader,
			      (GTestDataFunc) gs_plugins_flatpak_app_permissions);
	retval = g_test_run ();

	/* Clean up. */
	gs_utils_rmtree (tmp_root, NULL);

	return retval;
}
