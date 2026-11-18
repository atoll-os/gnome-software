/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2015-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gstdio.h>

#include "gnome-software-private.h"

#include "gs-debug.h"
#include "gs-test.h"

static gboolean
gs_app_list_filter_cb (GsApp *app, gpointer user_data)
{
	if (g_strcmp0 (gs_app_get_id (app), "a") == 0)
		return FALSE;
	if (g_strcmp0 (gs_app_get_id (app), "c") == 0)
		return FALSE;
	return TRUE;
}

static void
gs_utils_url_func (void)
{
	g_autofree gchar *path1 = NULL;
	g_autofree gchar *path2 = NULL;
	g_autofree gchar *path3 = NULL;
	g_autofree gchar *scheme1 = NULL;
	g_autofree gchar *scheme2 = NULL;

	scheme1 = gs_utils_get_url_scheme ("appstream://gimp.desktop");
	g_assert_cmpstr (scheme1, ==, "appstream");
	scheme2 = gs_utils_get_url_scheme ("appstream:gimp.desktop");
	g_assert_cmpstr (scheme2, ==, "appstream");

	path1 = gs_utils_get_url_path ("appstream://gimp.desktop");
	g_assert_cmpstr (path1, ==, "gimp.desktop");
	path2 = gs_utils_get_url_path ("appstream:gimp.desktop");
	g_assert_cmpstr (path2, ==, "gimp.desktop");
	path3 = gs_utils_get_url_path ("apt:/gimp");
	g_assert_cmpstr (path3, ==, "gimp");
}

static void
test_estimate_average_rating_score (void)
{
	const struct {
		uint64_t votes[5];
		unsigned int expected_score;
		gboolean expected_should_show_score;
	} vectors[] = {
		{ { 0, 0, 0, 0, 0 }, 45, FALSE },
		{ { 0, 0, 0, 0, 400 }, 99, TRUE },
		{ { 10, 0, 0, 0, 400 }, 96, TRUE },
		{ { 0, 0, 10, 0, 0 }, 54, FALSE },
		{ { 0, 0, 0, 0, 1 }, 52, FALSE },
		{ { 5, 4, 20, 100, 400 }, 92, TRUE },
		{ { 0, 0, 0, 2, 4 }, 68, FALSE },
		{ { 0, 0, 0, 1, 1 }, 55, FALSE },
		{ { 0, 0, 0, 10, 20 }, 84, TRUE },
		{ { 0, 0, 0, 7, 14 }, 82, TRUE },
		{ { 0, 0, 0, 6, 12 }, 80, FALSE },
		{ { 29, 0, 0, 0, 58 }, 67, TRUE },
		{ { 28, 0, 0, 0, 56 }, 67, FALSE },
		{ { 10, 10, 10, 10, 10 }, 55, TRUE },
		{ { 9, 9, 9, 9, 9 }, 54, FALSE },
	};

	for (size_t i = 0; i < G_N_ELEMENTS (vectors); i++) {
		gboolean should_show_score;
		unsigned int simple_mean, total_votes;

		g_test_message ("Test %zu", i);
		g_assert_cmpuint (gs_utils_estimate_average_rating_score ((const uint64_t[]) { 1, 2, 3, 4, 5 },
									  G_N_ELEMENTS (vectors[i].votes),
									  vectors[i].votes,
									  &should_show_score), ==, vectors[i].expected_score);
		g_assert_true (should_show_score == vectors[i].expected_should_show_score);

		/* Test that the estimated average rating is similar to the simple mean,
		 * if we’re being asked to display it. i.e. within half a star */
		simple_mean = 0;
		total_votes = 0;

		for (size_t j = 0; j < G_N_ELEMENTS (vectors[i].votes); j++) {
			simple_mean += (j + 1) * vectors[i].votes[j];
			total_votes += vectors[i].votes[j];
		}

		/* a score is never shown without votes, which have no mean */
		if (should_show_score) {
			const unsigned int tolerance = 11;  /* half a star, in percentage points, allowing for rounding */

			g_assert_cmpuint (total_votes, >, 0);
			simple_mean = simple_mean * 20 /* convert to percentage points */ / total_votes;
			g_assert_cmpuint (vectors[i].expected_score, >=, simple_mean - tolerance);
			g_assert_cmpuint (vectors[i].expected_score, <=, simple_mean + tolerance);
		}
	}
}

static void
gs_os_release_func (void)
{
	g_autofree gchar *fn = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsOsRelease) os_release = NULL;

	fn = gs_test_get_filename (TESTDATADIR, "tests/os-release");
	g_assert (fn != NULL);
	g_setenv ("GS_TEST_OS_RELEASE_FILENAME", fn, TRUE);

	os_release = gs_os_release_new (&error);
	g_assert_no_error (error);
	g_assert (os_release != NULL);
	g_assert_cmpstr (gs_os_release_get_id (os_release), ==, "fedora");
	g_assert_cmpstr (gs_os_release_get_name (os_release), ==, "Fedora");
	g_assert_cmpstr (gs_os_release_get_version (os_release), ==, "25 (Workstation Edition)");
	g_assert_cmpstr (gs_os_release_get_version_id (os_release), ==, "25");
	g_assert_cmpstr (gs_os_release_get_pretty_name (os_release), ==, "Fedora 25 (Workstation Edition)");
}

static void
gs_utils_append_kv_func (void)
{
	g_autoptr(GString) str = g_string_new (NULL);

	/* normal */
	gs_utils_append_key_value (str, 5, "key", "val");
	g_assert_cmpstr (str->str, ==, "key:  val\n");

	/* oversize */
	g_string_truncate (str, 0);
	gs_utils_append_key_value (str, 5, "longkey", "val");
	g_assert_cmpstr (str->str, ==, "longkey: val\n");

	/* null key */
	g_string_truncate (str, 0);
	gs_utils_append_key_value (str, 5, NULL, "val");
	g_assert_cmpstr (str->str, ==, "      val\n");

	/* zero align key */
	g_string_truncate (str, 0);
	gs_utils_append_key_value (str, 0, "key", "val");
	g_assert_cmpstr (str->str, ==, "key: val\n");
}

static void
gs_utils_cache_func (void)
{
	g_autofree gchar *fn1 = NULL;
	g_autofree gchar *fn2 = NULL;
	g_autoptr(GError) error = NULL;

	fn1 = gs_utils_get_cache_filename ("test",
					   "http://www.foo.bar/baz",
					   GS_UTILS_CACHE_FLAG_WRITEABLE |
					   GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY,
					   &error);
	g_assert_no_error (error);
	g_assert_cmpstr (fn1, !=, NULL);
	g_assert (g_str_has_prefix (fn1, g_get_user_cache_dir ()));
	g_assert (g_str_has_suffix (fn1, "test/baz"));

	fn2 = gs_utils_get_cache_filename ("test",
					   "http://www.foo.bar/baz",
					   GS_UTILS_CACHE_FLAG_WRITEABLE |
					   GS_UTILS_CACHE_FLAG_USE_HASH |
					   GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY,
					   &error);
	g_assert_no_error (error);
	g_assert_cmpstr (fn2, !=, NULL);
	g_assert (g_str_has_prefix (fn2, g_get_user_cache_dir ()));
	g_assert (g_str_has_suffix (fn2, "test/295099f59d12b3eb0b955325fcb699cd23792a89-baz"));
}

static void
gs_utils_error_func (void)
{
	g_autofree gchar *app_id = NULL;
	g_autofree gchar *origin_id = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsApp) app = gs_app_new ("gimp.desktop");
	g_autoptr(GsApp) origin = gs_app_new ("gimp-repo");

	for (guint i = 0; i < GS_PLUGIN_ERROR_LAST; i++)
		g_assert (gs_plugin_error_to_string (i) != NULL);

	/* noop */
	gs_utils_error_add_app_id (&error, app);
	gs_utils_error_add_origin_id (&error, origin);

	g_set_error (&error,
		     GS_PLUGIN_ERROR,
		     GS_PLUGIN_ERROR_DOWNLOAD_FAILED,
		     "failed");
	g_assert_cmpstr (error->message, ==, "failed");
	gs_utils_error_add_app_id (&error, app);
	gs_utils_error_add_origin_id (&error, origin);
	g_assert_cmpstr (error->message, ==, "[*/*/*/gimp-repo/*] {*/*/*/gimp.desktop/*} failed");

	/* find and strip any unique IDs from the error message */
	for (guint i = 0; i < 2; i++) {
		if (app_id == NULL)
			app_id = gs_utils_error_strip_app_id (error);
		if (origin_id == NULL)
			origin_id = gs_utils_error_strip_origin_id (error);
	}

	g_assert_cmpstr (app_id, ==, "*/*/*/gimp.desktop/*");
	g_assert_cmpstr (origin_id, ==, "*/*/*/gimp-repo/*");
	g_assert_cmpstr (error->message, ==, "failed");

	/* cancellation errors of both domains */
	g_assert_false (gs_utils_error_is_cancelled (NULL));
	g_assert_false (gs_utils_error_is_cancelled (error));
	g_clear_error (&error);
	g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
	g_assert_true (gs_utils_error_is_cancelled (error));
	g_clear_error (&error);
	g_set_error_literal (&error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED, "cancelled");
	g_assert_true (gs_utils_error_is_cancelled (error));
}

static void
async_result_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GAsyncResult **result_out = user_data;

	g_assert (*result_out == NULL);
	*result_out = g_object_ref (result);
	g_main_context_wakeup (g_main_context_get_thread_default ());
}

static void
gs_plugin_download_rewrite_func (void)
{
	g_autofree gchar *css = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GMainContext) context = g_main_context_new ();
	g_autoptr(GMainContextPusher) context_pusher = g_main_context_pusher_new (context);
	const gchar *resource = "background:\n"
				" url('file://" DATADIR "/gnome-software/featured-maps.png')\n"
				" url('file://" DATADIR "/gnome-software/featured-maps-bg.png')\n"
				" bottom center / contain no-repeat;\n";

	/* only when installed */
	if (!g_file_test (DATADIR "/gnome-software/featured-maps.png", G_FILE_TEST_EXISTS)) {
		g_test_skip ("not installed");
		return;
	}

	/* test rewrite */
	gs_download_rewrite_resource_async (resource, NULL, async_result_cb, &result);

	while (result == NULL)
		g_main_context_iteration (context, TRUE);

	css = gs_download_rewrite_resource_finish (result, &error);
	g_assert_no_error (error);
	g_assert (css != NULL);
}

static void
gs_plugin_func (void)
{
	GsAppList *list;
	GsAppList *list_dup;
	GsAppList *list_remove;
	GsApp *app;
	g_autoptr(GPtrArray) provides = NULL;

	/* add a couple of duplicate IDs */
	app = gs_app_new ("a");
	list = gs_app_list_new ();
	gs_app_list_add (list, app);
	g_object_unref (app);

	/* test refcounting */
	g_assert_cmpstr (gs_app_get_id (gs_app_list_index (list, 0)), ==, "a");
	list_dup = gs_app_list_copy (list);
	g_object_unref (list);
	g_assert_cmpint (gs_app_list_length (list_dup), ==, 1);
	g_assert_cmpstr (gs_app_get_id (gs_app_list_index (list_dup, 0)), ==, "a");
	g_object_unref (list_dup);

	/* test removing objects */
	app = gs_app_new ("a");
	list_remove = gs_app_list_new ();
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	app = gs_app_new ("b");
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	app = gs_app_new ("c");
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 3);
	gs_app_list_filter (list_remove, gs_app_list_filter_cb, NULL);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 1);
	g_assert_cmpstr (gs_app_get_id (gs_app_list_index (list_remove, 0)), ==, "b");

	/* test removing duplicates at runtime */
	app = gs_app_new ("b");
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	app = gs_app_new ("b");
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 1);
	g_assert_cmpstr (gs_app_get_id (gs_app_list_index (list_remove, 0)), ==, "b");
	g_object_unref (list_remove);

	/* test removing duplicates when lazy-loading */
	list_remove = gs_app_list_new ();
	app = gs_app_new (NULL);
	gs_app_list_add (list_remove, app);
	gs_app_set_id (app, "e");
	g_object_unref (app);
	app = gs_app_new (NULL);
	gs_app_list_add (list_remove, app);
	gs_app_set_id (app, "e");
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 2);
	gs_app_list_filter_duplicates_full (list_remove, GS_APP_LIST_FILTER_FLAG_NONE, NULL);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 1);
	g_object_unref (list_remove);

	/* test removing duplicates when some apps have no app ID */
	list_remove = gs_app_list_new ();
	app = gs_app_new (NULL);
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	app = gs_app_new (NULL);
	gs_app_list_add (list_remove, app);
	g_object_unref (app);
	app = gs_app_new (NULL);
	gs_app_list_add (list_remove, app);
	gs_app_set_id (app, "e");
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 3);
	gs_app_list_filter_duplicates_full (list_remove, GS_APP_LIST_FILTER_FLAG_NONE, NULL);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 3);
	g_object_unref (list_remove);

	/* remove lazy-loaded app */
	list_remove = gs_app_list_new ();
	app = gs_app_new (NULL);
	gs_app_list_add (list_remove, app);
	gs_app_list_remove (list_remove, app);
	g_assert_cmpint (gs_app_list_length (list_remove), ==, 0);
	g_object_unref (app);
	g_object_unref (list_remove);

	/* respect priority when deduplicating */
	list = gs_app_list_new ();
	app = gs_app_new ("e");
	gs_app_set_unique_id (app, "user/foo/*/e/*");
	gs_app_list_add (list, app);
	gs_app_set_priority (app, 0);
	g_object_unref (app);
	app = gs_app_new ("e");
	gs_app_set_unique_id (app, "user/bar/*/e/*");
	gs_app_list_add (list, app);
	gs_app_set_priority (app, 99);
	g_object_unref (app);
	app = gs_app_new ("e");
	gs_app_set_unique_id (app, "user/baz/*/e/*");
	gs_app_list_add (list, app);
	gs_app_set_priority (app, 50);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list), ==, 3);
	gs_app_list_filter_duplicates_full (list, GS_APP_LIST_FILTER_FLAG_KEY_ID, NULL);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_unique_id (gs_app_list_index (list, 0)), ==, "user/bar/*/e/*");
	g_object_unref (list);

	/* respect priority (using name and version) when deduplicating */
	list = gs_app_list_new ();
	app = gs_app_new ("e");
	gs_app_add_source (app, "foo");
	gs_app_set_version (app, "1.2.3");
	gs_app_set_unique_id (app, "user/foo/repo/*/*");
	gs_app_list_add (list, app);
	gs_app_set_priority (app, 0);
	g_object_unref (app);
	app = gs_app_new ("e");
	gs_app_add_source (app, "foo");
	gs_app_set_version (app, "1.2.3");
	gs_app_set_unique_id (app, "user/foo/repo-security/*/*");
	gs_app_list_add (list, app);
	gs_app_set_priority (app, 99);
	g_object_unref (app);
	app = gs_app_new ("e");
	gs_app_add_source (app, "foo");
	gs_app_set_version (app, "1.2.3");
	gs_app_set_unique_id (app, "user/foo/repo-universe/*/*");
	gs_app_list_add (list, app);
	gs_app_set_priority (app, 50);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list), ==, 3);
	gs_app_list_filter_duplicates_full (list, GS_APP_LIST_FILTER_FLAG_KEY_ID |
						  GS_APP_LIST_FILTER_FLAG_KEY_DEFAULT_SOURCE |
						  GS_APP_LIST_FILTER_FLAG_KEY_VERSION, NULL);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_unique_id (gs_app_list_index (list, 0)), ==, "user/foo/repo-security/*/*");
	g_object_unref (list);

	/* prefer installed apps */
	list = gs_app_list_new ();
	app = gs_app_new ("e");
	gs_app_set_state (app, GS_APP_STATE_INSTALLED);
	gs_app_set_unique_id (app, "user/foo/*/e/*");
	gs_app_set_priority (app, 0);
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("e");
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
	gs_app_set_unique_id (app, "user/bar/*/e/*");
	gs_app_set_priority (app, 100);
	gs_app_list_add (list, app);
	g_object_unref (app);
	gs_app_list_filter_duplicates_full (list,
					    GS_APP_LIST_FILTER_FLAG_KEY_ID |
					    GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED,
					    NULL);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_unique_id (gs_app_list_index (list, 0)), ==, "user/foo/*/e/*");
	g_object_unref (list);

	/* use the provides ID to dedupe */
	list = gs_app_list_new ();
	app = gs_app_new ("gimp.desktop");
	gs_app_set_unique_id (app, "user/fedora/*/gimp.desktop/*");
	gs_app_set_priority (app, 0);
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("org.gimp.GIMP");
	provides = g_ptr_array_new ();
	g_ptr_array_add (provides, (gpointer) "gimp.desktop");
	gs_app_add_provided_items (app, AS_PROVIDED_KIND_ID, provides);
	gs_app_set_unique_id (app, "user/flathub/*/org.gimp.GIMP/*");
	gs_app_set_priority (app, 100);
	gs_app_list_add (list, app);
	g_object_unref (app);
	gs_app_list_filter_duplicates_full (list, GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES, NULL);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_unique_id (gs_app_list_index (list, 0)), ==,
			 "user/flathub/*/org.gimp.GIMP/*");
	g_object_unref (list);

	/* use globs when adding */
	list = gs_app_list_new ();
	app = gs_app_new ("b");
	gs_app_set_unique_id (app, "a/b/c/d/e");
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("b");
	gs_app_set_unique_id (app, "a/b/c/*/e");
	gs_app_list_add (list, app);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_id (gs_app_list_index (list, 0)), ==, "b");
	g_object_unref (list);

	/* lookup with a wildcard */
	list = gs_app_list_new ();
	app = gs_app_new ("b");
	gs_app_set_unique_id (app, "a/b/c/d/e");
	gs_app_list_add (list, app);
	g_object_unref (app);
	g_assert (gs_app_list_lookup (list, "a/b/c/d/e") != NULL);
	g_assert (gs_app_list_lookup (list, "a/b/c/d/*") != NULL);
	g_assert (gs_app_list_lookup (list, "*/b/c/d/e") != NULL);
	g_assert (gs_app_list_lookup (list, "x/x/x/x/x") == NULL);
	g_object_unref (list);

	/* allow duplicating a wildcard */
	list = gs_app_list_new ();
	app = gs_app_new ("gimp.desktop");
	gs_app_add_quirk (app, GS_APP_QUIRK_IS_WILDCARD);
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("gimp.desktop");
	gs_app_set_unique_id (app, "system/flatpak/*/gimp.desktop/stable");
	gs_app_list_add (list, app);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list), ==, 2);
	g_object_unref (list);

	/* allow duplicating a wildcard */
	list = gs_app_list_new ();
	app = gs_app_new ("gimp.desktop");
	gs_app_add_quirk (app, GS_APP_QUIRK_IS_WILDCARD);
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("gimp.desktop");
	gs_app_add_quirk (app, GS_APP_QUIRK_IS_WILDCARD);
	gs_app_list_add (list, app);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	g_object_unref (list);

	/* add a list to a list */
	list = gs_app_list_new ();
	list_dup = gs_app_list_new ();
	app = gs_app_new ("a");
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("b");
	gs_app_list_add (list_dup, app);
	g_object_unref (app);
	gs_app_list_add_list (list, list_dup);
	g_assert_cmpint (gs_app_list_length (list), ==, 2);
	g_assert_cmpint (gs_app_list_length (list_dup), ==, 1);
	g_object_unref (list);
	g_object_unref (list_dup);

	/* remove apps from the list */
	list = gs_app_list_new ();
	app = gs_app_new ("a");
	gs_app_list_add (list, app);
	gs_app_list_remove (list, app);
	g_object_unref (app);
	g_assert_cmpint (gs_app_list_length (list), ==, 0);
	g_object_unref (list);

	/* truncate list */
	list = gs_app_list_new ();
	app = gs_app_new ("a");
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("b");
	gs_app_list_add (list, app);
	g_object_unref (app);
	app = gs_app_new ("c");
	gs_app_list_add (list, app);
	g_object_unref (app);
	g_assert (!gs_app_list_has_flag (list, GS_APP_LIST_FLAG_IS_TRUNCATED));
	g_assert_cmpint (gs_app_list_get_size_peak (list), ==, 3);
	gs_app_list_truncate (list, 3);
	g_assert_cmpint (gs_app_list_length (list), ==, 3);
	g_assert (gs_app_list_has_flag (list, GS_APP_LIST_FLAG_IS_TRUNCATED));
	g_assert_cmpint (gs_app_list_get_size_peak (list), ==, 3);
	gs_app_list_truncate (list, 2);
	g_assert_cmpint (gs_app_list_length (list), ==, 2);
	gs_app_list_truncate (list, 1);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
	gs_app_list_truncate (list, 0);
	g_assert_cmpint (gs_app_list_length (list), ==, 0);
	g_assert_cmpint (gs_app_list_get_size_peak (list), ==, 3);
	g_object_unref (list);
}

static gpointer
gs_app_thread_cb (gpointer data)
{
	GsApp *app = GS_APP (data);
	for (guint i = 0; i < 10000; i++) {
		g_assert_cmpstr (gs_app_get_unique_id (app), !=, NULL);
		gs_app_set_branch (app, "master");
		g_assert_cmpstr (gs_app_get_unique_id (app), !=, NULL);
		gs_app_set_branch (app, "stable");
	}
	return NULL;
}

static void
gs_app_thread_func (gconstpointer user_data)
{
	GsDebug *debug = GS_DEBUG ((void *)user_data);
	GThread *thread1;
	GThread *thread2;
	g_autoptr(GsApp) app = gs_app_new ("gimp.desktop");

	/* try really hard to cause a threading problem */
	gs_debug_set_verbose (debug, FALSE);
	thread1 = g_thread_new ("thread1", gs_app_thread_cb, app);
	thread2 = g_thread_new ("thread2", gs_app_thread_cb, app);
	g_thread_join (thread1); /* consumes the reference  */
	g_thread_join (thread2);
	gs_debug_set_verbose (debug, TRUE);
}

static void
gs_app_unique_id_func (void)
{
	g_autoptr(GsApp) app = gs_app_new (NULL);
	g_autofree gchar *data_id = NULL;
	const gchar *unique_id;

	unique_id = "system/flatpak/gnome/org.gnome.Software/master";
	gs_app_set_from_unique_id (app, unique_id, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert (GS_IS_APP (app));
	g_assert_cmpint (gs_app_get_scope (app), ==, AS_COMPONENT_SCOPE_SYSTEM);
	g_assert_cmpint (gs_app_get_bundle_kind (app), ==, AS_BUNDLE_KIND_FLATPAK);
	g_assert_cmpstr (gs_app_get_origin (app), ==, "gnome");
	g_assert_cmpint (gs_app_get_kind (app), ==, AS_COMPONENT_KIND_DESKTOP_APP);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.gnome.Software");
	g_assert_cmpstr (gs_app_get_branch (app), ==, "master");

	/* test conversions from 6-part IDs */
	data_id = gs_utils_unique_id_compat_convert (unique_id);
	g_assert_cmpstr (data_id, ==, unique_id);
	g_clear_pointer (&data_id, g_free);

	data_id = gs_utils_unique_id_compat_convert ("not a unique ID");
	g_assert_null (data_id);

	data_id = gs_utils_unique_id_compat_convert ("system/flatpak/gnome/desktop-app/org.gnome.Software/master");
	g_assert_cmpstr (data_id, ==, unique_id);
	g_clear_pointer (&data_id, g_free);
}

static void
gs_app_addons_func (void)
{
	g_autoptr(GsApp) app = gs_app_new ("test.desktop");
	g_autoptr(GsApp) addon = NULL;
	g_autoptr(GsAppList) addons_list = NULL;

	/* create, add then drop ref, so @app has the only refcount of addon */
	addon = gs_app_new ("test.desktop");
	addons_list = gs_app_list_new ();
	gs_app_list_add (addons_list, addon);

	gs_app_add_addons (app, addons_list);

	gs_app_remove_addon (app, addon);
}

static void
gs_app_func (void)
{
	g_autoptr(GsApp) app = NULL;
	g_autofree gchar *version_ui = NULL;
	g_autofree gchar *update_version_ui = NULL;

	app = gs_app_new ("gnome-software.desktop");
	g_assert (GS_IS_APP (app));
	g_assert_cmpstr (gs_app_get_id (app), ==, "gnome-software.desktop");

	/* check we clean up the version, but not at the expense of having
	 * the same string as the update version */
	gs_app_set_version (app, "2.8.6-3.fc20");
	gs_app_set_update_version (app, "2.8.6-4.fc20");
	g_assert_cmpstr (gs_app_get_version (app), ==, "2.8.6-3.fc20");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, "2.8.6-4.fc20");
	version_ui = gs_app_dup_version_ui (app);
	update_version_ui = gs_app_dup_update_version_ui (app);
	g_assert_cmpstr (version_ui, ==, "2.8.6-3");
	g_assert_cmpstr (update_version_ui, ==, "2.8.6-4");

	/* check the quality stuff works */
	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, "dave");
	g_assert_cmpstr (gs_app_get_name (app), ==, "dave");
	gs_app_set_name (app, GS_APP_QUALITY_LOWEST, "brian");
	g_assert_cmpstr (gs_app_get_name (app), ==, "dave");
	gs_app_set_name (app, GS_APP_QUALITY_HIGHEST, "hugh");
	g_assert_cmpstr (gs_app_get_name (app), ==, "hugh");

	/* check non-transient state saving */
	gs_app_set_state (app, GS_APP_STATE_INSTALLED);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	gs_app_set_state (app, GS_APP_STATE_REMOVING);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_REMOVING);
	gs_app_set_state_recover (app); // simulate an error
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);

	/* try again */
	gs_app_set_state (app, GS_APP_STATE_REMOVING);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_REMOVING);
	gs_app_set_state_recover (app); // simulate an error
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);

	/* correctly parse URL */
	gs_app_set_origin_hostname (app, "https://mirrors.fedoraproject.org/metalink");
	g_assert_cmpstr (gs_app_get_origin_hostname (app), ==, "fedoraproject.org");
	gs_app_set_origin_hostname (app, "file:///home/hughsie");
	g_assert_cmpstr (gs_app_get_origin_hostname (app), ==, "localhost");

	/* check setting the progress */
	gs_app_set_progress (app, 42);
	g_assert_cmpuint (gs_app_get_progress (app), ==, 42);
	gs_app_set_progress (app, 0);
	g_assert_cmpuint (gs_app_get_progress (app), ==, 0);
	gs_app_set_progress (app, GS_APP_PROGRESS_UNKNOWN);
	g_assert_cmpuint (gs_app_get_progress (app), ==, GS_APP_PROGRESS_UNKNOWN);
	g_assert_false ((gint) 0 <= (gint) GS_APP_PROGRESS_UNKNOWN && GS_APP_PROGRESS_UNKNOWN <= 100);
}

static void
gs_app_progress_clamping_func (void)
{
	g_autoptr(GsApp) app = NULL;

	if (g_test_subprocess ()) {
		app = gs_app_new ("gnome-software.desktop");
		gs_app_set_progress (app, 142);
		g_assert_cmpuint (gs_app_get_progress (app), ==, 100);
	} else {
		g_test_trap_subprocess (NULL, 0, 0);
		g_test_trap_assert_failed ();
		g_test_trap_assert_stderr ("*cannot set 142% for *, setting instead: 100%*");
	}
}

typedef struct {
	guint n_reports;
	GsAppState state;
	guint progress;
} RecoverReports;

static void
recover_observer_cb (GsApp      *app,
		     GsAppState  state,
		     guint       progress,
		     gboolean    allow_cancel,
		     gpointer    user_data)
{
	RecoverReports *reports = user_data;

	reports->n_reports++;
	reports->state = state;
	reports->progress = progress;
}

static void
gs_app_state_recover_func (void)
{
	g_autoptr(GsApp) app = gs_app_new ("app");
	RecoverReports reports = { 0, };
	guint observer_id;

	/* nothing saved yet: nothing to recover to */
	gs_app_set_state (app, GS_APP_STATE_INSTALLING);
	gs_app_set_state_recover (app);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLING);

	/* transient states are never saved, and recovering resets progress */
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
	gs_app_set_state (app, GS_APP_STATE_QUEUED_FOR_INSTALL);
	gs_app_set_state (app, GS_APP_STATE_DOWNLOADING);
	gs_app_set_state (app, GS_APP_STATE_INSTALLING);
	gs_app_set_progress (app, 42);
	gs_app_set_state_recover (app);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpuint (gs_app_get_progress (app), ==, GS_APP_PROGRESS_UNKNOWN);

	/* a lasting state is saved, a transient one is not */
	gs_app_set_state (app, GS_APP_STATE_INSTALLED);
	gs_app_set_state (app, GS_APP_STATE_REMOVING);
	gs_app_set_state_recover (app);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);

	/* the operation observer learns of the progress reset while the
	 * operation still runs, and never of the recovered state: that would
	 * report the failed operation as done */
	observer_id = gs_app_add_operation_observer (app, recover_observer_cb, &reports, NULL);
	gs_app_set_state (app, GS_APP_STATE_REMOVING);
	gs_app_set_progress (app, 10);
	g_assert_cmpuint (reports.n_reports, ==, 2);
	gs_app_set_state_recover (app);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpuint (reports.n_reports, ==, 3);
	g_assert_cmpint (reports.state, ==, GS_APP_STATE_REMOVING);
	g_assert_cmpuint (reports.progress, ==, GS_APP_PROGRESS_UNKNOWN);

	/* recovering twice changes nothing */
	gs_app_set_state_recover (app);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_cmpuint (reports.n_reports, ==, 3);

	gs_app_remove_operation_observer (app, observer_id);
}

static void
count_free_cb (gpointer user_data)
{
	guint *n_freed = user_data;

	(*n_freed)++;
}

static gpointer
set_progress_thread_cb (gpointer user_data)
{
	gs_app_set_progress (GS_APP (user_data), 20);
	return NULL;
}

/* Two operation jobs of one app each have their observer, bound to the
 * thread of its own operation; removing one keeps the other */
static void
gs_app_operation_observers_func (void)
{
	g_autoptr(GsApp) app = gs_app_new ("app");
	RecoverReports first = { 0, };
	RecoverReports second = { 0, };
	guint n_freed = 0;
	guint first_id;
	GThread *thread;

	first_id = gs_app_add_operation_observer (app, recover_observer_cb, &first, NULL);
	gs_app_add_operation_observer (app, recover_observer_cb, &second, NULL);
	g_assert_cmpuint (first_id, !=, 0);

	/* the first operation state binds the first observer */
	gs_app_set_state (app, GS_APP_STATE_INSTALLING);
	g_assert_cmpuint (first.n_reports, ==, 1);
	g_assert_cmpuint (second.n_reports, ==, 0);

	/* another thread's operation binds the other one */
	thread = g_thread_new ("operation", set_progress_thread_cb, app);
	g_thread_join (thread);
	g_assert_cmpuint (first.n_reports, ==, 1);
	g_assert_cmpuint (second.n_reports, ==, 1);
	g_assert_cmpuint (second.progress, ==, 20);

	/* removing the first leaves the second, bound to its thread */
	gs_app_remove_operation_observer (app, first_id);
	gs_app_remove_operation_observer (app, first_id);
	gs_app_set_progress (app, 30);
	g_assert_cmpuint (first.n_reports, ==, 1);
	g_assert_cmpuint (second.n_reports, ==, 1);

	/* on one thread, the next job's operation takes over from an ended
	 * one, and one alone resumes its own, as an install after a
	 * download */
	{
		g_autoptr(GsApp) serial = gs_app_new ("serial");
		RecoverReports a = { 0, };
		RecoverReports b = { 0, };

		gs_app_add_operation_observer (serial, recover_observer_cb, &a, NULL);
		gs_app_set_state (serial, GS_APP_STATE_DOWNLOADING);
		gs_app_set_state (serial, GS_APP_STATE_AVAILABLE);
		gs_app_set_state (serial, GS_APP_STATE_INSTALLING);
		g_assert_cmpuint (a.n_reports, ==, 3);
		g_assert_cmpint (a.state, ==, GS_APP_STATE_INSTALLING);
		gs_app_set_state (serial, GS_APP_STATE_INSTALLED);
		g_assert_cmpuint (a.n_reports, ==, 4);

		gs_app_add_operation_observer (serial, recover_observer_cb, &b, NULL);
		gs_app_set_state (serial, GS_APP_STATE_REMOVING);
		g_assert_cmpuint (a.n_reports, ==, 4);
		g_assert_cmpuint (b.n_reports, ==, 1);
		g_assert_cmpint (b.state, ==, GS_APP_STATE_REMOVING);
	}

	/* an observer's data is freed when it is removed, once */
	first_id = gs_app_add_operation_observer (app, recover_observer_cb, &n_freed, count_free_cb);
	gs_app_remove_operation_observer (app, first_id);
	g_assert_cmpuint (n_freed, ==, 1);
	gs_app_remove_operation_observer (app, first_id);
	g_assert_cmpuint (n_freed, ==, 1);
}

static void
gs_app_list_wildcard_dedupe_func (void)
{
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GsApp) app1 = gs_app_new ("app");
	g_autoptr(GsApp) app2 = gs_app_new ("app");

	gs_app_add_quirk (app1, GS_APP_QUIRK_IS_WILDCARD);
	gs_app_list_add (list, app1);
	gs_app_add_quirk (app2, GS_APP_QUIRK_IS_WILDCARD);
	gs_app_list_add (list, app2);
	g_assert_cmpint (gs_app_list_length (list), ==, 1);
}

/* an app has no unique ID as long as it has no ID */
static void
set_unique_id (GsApp *app, const gchar *unique_id, gboolean wildcard)
{
	if (unique_id != NULL) {
		gs_app_set_id (app, "app");
		gs_app_set_unique_id (app, unique_id);
	}
	if (wildcard)
		gs_app_add_quirk (app, GS_APP_QUIRK_IS_WILDCARD);
}

static GsApp *
app_new_with_unique_id (const gchar *unique_id, gboolean wildcard)
{
	GsApp *app = gs_app_new (NULL);
	set_unique_id (app, unique_id, wildcard);
	return app;
}

static void
gs_app_list_add_list_dedupe_func (void)
{
	const struct {
		const gchar *unique_id;
		gboolean wildcard;
	} dest_apps[] = {
		{ "system/flatpak/flathub/org.a/stable", FALSE },
		{ "system/package/fedora/org.b/*", FALSE },
		{ "*/*/*/org.c/*", TRUE },
		{ "user/flatpak/*/*/stable", FALSE },
		{ "system/flatpak/flathub/org.d/stable", TRUE },
		{ NULL, FALSE },
	}, donor_apps[] = {
		/* exactly the same */
		{ "system/flatpak/flathub/org.a/stable", FALSE },
		/* matches a wildcard part in the list */
		{ "system/package/fedora/org.b/1", FALSE },
		/* has a wildcard part matching the list */
		{ "*/flatpak/flathub/org.a/*", FALSE },
		/* different ID part */
		{ "system/flatpak/flathub/org.e/stable", FALSE },
		{ "system/package/fedora/org.f/*", FALSE },
		/* only matches a wildcard, so is not a duplicate */
		{ "system/flatpak/flathub/org.c/stable", FALSE },
		/* matches the list entry without an ID part */
		{ "user/flatpak/flathub/org.g/stable", FALSE },
		/* a wildcard is only a duplicate of the same wildcard */
		{ "*/*/*/org.c/*", TRUE },
		{ "*/*/*/org.a/*", TRUE },
		{ "system/flatpak/flathub/org.d/stable", FALSE },
		{ "system/flatpak/flathub/org.d/stable", TRUE },
		/* an empty ID part */
		{ "system/flatpak/flathub//stable", FALSE },
		{ "*/*/flathub//stable", FALSE },
		/* no unique ID */
		{ NULL, FALSE },
		/* duplicates within the added list */
		{ "system/flatpak/flathub/org.i/stable", FALSE },
		{ "system/flatpak/flathub/org.i/stable", FALSE },
		{ "*/*/*/org.i/*", FALSE },
		{ "*/*/*/org.j/*", TRUE },
		{ "*/*/*/org.j/*", TRUE },
	};
	g_autoptr(GsAppList) list_one_by_one = gs_app_list_new ();
	g_autoptr(GsAppList) list_at_once = gs_app_list_new ();
	g_autoptr(GsAppList) donor = gs_app_list_new ();

	for (gsize i = 0; i < G_N_ELEMENTS (dest_apps); i++) {
		g_autoptr(GsApp) app = app_new_with_unique_id (dest_apps[i].unique_id, dest_apps[i].wildcard);
		gs_app_list_add (list_one_by_one, app);
		gs_app_list_add (list_at_once, app);
	}
	g_assert_cmpuint (gs_app_list_length (list_one_by_one), ==, G_N_ELEMENTS (dest_apps));

	/* the donor list is filled before setting the unique IDs, so it
	 * contains duplicates, like a list of lazy-loaded apps */
	for (gsize i = 0; i < G_N_ELEMENTS (donor_apps); i++) {
		g_autoptr(GsApp) app = gs_app_new (NULL);
		gs_app_list_add (donor, app);
	}
	for (gsize i = 0; i < G_N_ELEMENTS (donor_apps); i++) {
		set_unique_id (gs_app_list_index (donor, i),
			       donor_apps[i].unique_id, donor_apps[i].wildcard);
	}
	g_assert_cmpuint (gs_app_list_length (donor), ==, G_N_ELEMENTS (donor_apps));

	/* an app instance which is already in the list */
	gs_app_list_add (donor, gs_app_list_index (list_at_once, 0));

	for (guint i = 0; i < gs_app_list_length (donor); i++)
		gs_app_list_add (list_one_by_one, gs_app_list_index (donor, i));
	gs_app_list_add_list (list_at_once, donor);

	g_assert_cmpuint (gs_app_list_length (list_at_once), ==, gs_app_list_length (list_one_by_one));
	for (guint i = 0; i < gs_app_list_length (list_at_once); i++)
		g_assert_true (gs_app_list_index (list_at_once, i) == gs_app_list_index (list_one_by_one, i));
	g_assert_cmpuint (gs_app_list_length (list_at_once), ==, G_N_ELEMENTS (dest_apps) + 9);
}

/* Apps added one by one without reading the list are checked for duplicates
 * against each other and against the apps the list held */
static void
gs_app_list_pending_dedupe_func (void)
{
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GsApp) a = app_new_with_unique_id ("system/flatpak/flathub/org.a/stable", FALSE);
	g_autoptr(GsApp) a2 = app_new_with_unique_id ("system/flatpak/flathub/org.a/stable", FALSE);
	g_autoptr(GsApp) b = app_new_with_unique_id ("system/flatpak/flathub/org.b/stable", FALSE);
	g_autoptr(GsApp) b2 = app_new_with_unique_id ("*/*/*/org.b/*", FALSE);
	g_autoptr(GsApp) w = app_new_with_unique_id ("*/*/*/org.c/*", TRUE);
	g_autoptr(GsApp) w2 = app_new_with_unique_id ("*/*/*/org.c/*", TRUE);

	gs_app_list_add (list, a);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);

	/* against the list, within the batch, the same instance, wildcards */
	gs_app_list_add (list, a2);
	gs_app_list_add (list, b);
	gs_app_list_add (list, b2);
	gs_app_list_add (list, b);
	gs_app_list_add (list, w);
	gs_app_list_add (list, w2);
	g_assert_cmpuint (gs_app_list_length (list), ==, 3);
	g_assert_true (gs_app_list_index (list, 0) == a);
	g_assert_true (gs_app_list_index (list, 1) == b);
	g_assert_true (gs_app_list_index (list, 2) == w);
	g_assert_cmpuint (gs_app_list_get_size_peak (list), ==, 3);

	/* many apps add in linear time: this took seconds one by one */
	for (guint i = 0; i < 20000; i++) {
		g_autofree gchar *id = g_strdup_printf ("system/flatpak/flathub/org.n%u/stable", i);
		g_autoptr(GsApp) app = app_new_with_unique_id (id, FALSE);

		gs_app_list_add (list, app);
		gs_app_list_add (list, app);
	}
	g_assert_cmpuint (gs_app_list_length (list), ==, 20003);
}

static void
gs_app_list_performance_func (void)
{
	g_autoptr(GPtrArray) apps = g_ptr_array_new_with_free_func ((GDestroyNotify) g_object_unref);
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GTimer) timer = NULL;
	double elapsed_time_ms;

	/* create a few apps */
	for (guint i = 0; i < 500; i++) {
		g_autofree gchar *id = g_strdup_printf ("%03u.desktop", i);
		g_ptr_array_add (apps, gs_app_new (id));
	}

	/* add them to the list */
	timer = g_timer_new ();
	for (guint i = 0; i < apps->len; i++) {
		GsApp *app = g_ptr_array_index (apps, i);
		gs_app_list_add (list, app);
	}
	elapsed_time_ms = g_timer_elapsed (timer, NULL) * 1000;

	g_test_minimized_result (elapsed_time_ms, "Adding apps to list took %.2fms", elapsed_time_ms);
}

static void
gs_app_provided_items_func (void)
{
	g_autoptr(GsApp) app = gs_app_new ("test.desktop");
	g_autoptr(GPtrArray) first = g_ptr_array_new ();
	g_autoptr(GPtrArray) items = g_ptr_array_new ();
	AsProvided *prov;
	GPtrArray *result;

	g_ptr_array_add (first, (gpointer) "text/plain");
	gs_app_add_provided_items (app, AS_PROVIDED_KIND_MEDIATYPE, first);

	g_ptr_array_add (items, (gpointer) "image/png");
	g_ptr_array_add (items, (gpointer) "text/plain");
	g_ptr_array_add (items, (gpointer) "image/jpeg");
	g_ptr_array_add (items, (gpointer) "image/png");
	gs_app_add_provided_items (app, AS_PROVIDED_KIND_MEDIATYPE, items);

	prov = gs_app_get_provided_for_kind (app, AS_PROVIDED_KIND_MEDIATYPE);
	g_assert_nonnull (prov);
	result = as_provided_get_items (prov);
	g_assert_cmpuint (result->len, ==, 3);
	g_assert_cmpstr (g_ptr_array_index (result, 0), ==, "text/plain");
	g_assert_cmpstr (g_ptr_array_index (result, 1), ==, "image/png");
	g_assert_cmpstr (g_ptr_array_index (result, 2), ==, "image/jpeg");

	g_assert_null (gs_app_get_provided_for_kind (app, AS_PROVIDED_KIND_BINARY));
}

static void
count_notify_cb (GObject    *object,
		 GParamSpec *pspec,
		 gpointer    user_data)
{
	GPtrArray *names = user_data;

	g_ptr_array_add (names, (gpointer) g_param_spec_get_name (pspec));
}

static void
drain_default_context (void)
{
	while (g_main_context_iteration (NULL, FALSE));
}

/* The setters notify nothing: the views read the store's handles
 * (ARCHITECTURE.md, 9.3) */
static void
gs_app_no_notify_func (void)
{
	g_autoptr(GsApp) app = gs_app_new ("a.desktop");
	g_autoptr(GPtrArray) names = g_ptr_array_new ();
	gulong id;

	drain_default_context ();

	id = g_signal_connect (app, "notify", G_CALLBACK (count_notify_cb), names);
	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, "A");
	gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, "Summary");
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
	gs_app_set_progress (app, 50);
	gs_app_add_quirk (app, GS_APP_QUIRK_PROVENANCE);
	gs_app_set_url (app, AS_URL_KIND_HOMEPAGE, "https://example.org");
	g_assert_false (g_main_context_pending (NULL));
	drain_default_context ();
	g_assert_cmpuint (names->len, ==, 0);
	g_signal_handler_disconnect (app, id);
}

static gchar *
get_schema_default (const gchar *dir,
		    const gchar *key)
{
	g_autoptr(GSettingsSchemaSource) source = NULL;
	g_autoptr(GSettingsSchema) schema = NULL;
	g_autoptr(GSettingsSchemaKey) schema_key = NULL;
	g_autoptr(GVariant) value = NULL;
	g_autoptr(GError) error = NULL;

	source = g_settings_schema_source_new_from_directory (dir, NULL, FALSE, &error);
	g_assert_no_error (error);
	schema = g_settings_schema_source_lookup (source, "org.gnome.software", FALSE);
	g_assert_nonnull (schema);
	schema_key = g_settings_schema_get_key (schema, key);
	value = g_settings_schema_key_get_default_value (schema_key);
	return g_variant_print (value, FALSE);
}

static void
write_file (const gchar *dir,
	    const gchar *name,
	    const gchar *contents)
{
	g_autofree gchar *filename = g_build_filename (dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents (filename, contents, -1, &error);
	g_assert_no_error (error);
}

/* In the Flatpak, the defaults the distribution sets for org.gnome.software
 * in its overrides are compiled with the schema of the build, in their
 * order, and the overrides of other schemas and of unknown keys are left
 * out. */
static void
gs_utils_host_schema_overrides_func (void)
{
	g_autofree gchar *tmp = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *cache = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *value = NULL;
	g_autofree gchar *compiled = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf before, after;
	const gchar *schema_file = TESTDATADIR "/org.gnome.software.gschema.xml";

	tmp = g_dir_make_tmp ("gs-host-schemas-XXXXXX", &error);
	g_assert_no_error (error);
	host = g_build_filename (tmp, "host", NULL);
	cache = g_build_filename (tmp, "cache", "schemas", NULL);
	g_assert_cmpint (g_mkdir_with_parents (host, 0755), ==, 0);

	/* nothing for Software on the host: the schema is left as it is */
	write_file (host, "org.gnome.shell.gschema.override", "[org.gnome.shell]\nfavorite-apps=['a.desktop']\n");
	dir = gs_utils_compile_host_schema_overrides (host, schema_file, cache, &error);
	g_assert_no_error (error);
	g_assert_null (dir);
	g_assert_false (g_file_test (cache, G_FILE_TEST_EXISTS));

	write_file (host, "org.gnome.software-distro.gschema.override",
		    "[org.gnome.software]\n"
		    "official-repos=['distro', 'updates']\n"
		    "required-repos=['distro']\n"
		    "no-such-key=true\n"
		    "[org.gnome.shell]\n"
		    "favorite-apps=['b.desktop']\n");
	/* a later file wins, as on the host */
	write_file (host, "zz-local.gschema.override",
		    "[org.gnome.software]\nrequired-repos=['distro', 'updates']\n");
	dir = gs_utils_compile_host_schema_overrides (host, schema_file, cache, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (dir, ==, cache);
	value = get_schema_default (dir, "official-repos");
	g_assert_cmpstr (value, ==, "['distro', 'updates']");
	g_clear_pointer (&value, g_free);
	value = get_schema_default (dir, "required-repos");
	g_assert_cmpstr (value, ==, "['distro', 'updates']");
	g_clear_pointer (&value, g_free);
	/* the copies are named after the files of the host, in their order */
	{
		g_autofree gchar *first = g_build_filename (cache, "000-org.gnome.software-distro.gschema.override", NULL);
		g_autofree gchar *second = g_build_filename (cache, "001-zz-local.gschema.override", NULL);
		g_assert_true (g_file_test (first, G_FILE_TEST_EXISTS));
		g_assert_true (g_file_test (second, G_FILE_TEST_EXISTS));
	}
	value = get_schema_default (dir, "free-repos");
	g_assert_cmpstr (value, ==, "[]");
	g_clear_pointer (&value, g_free);

	/* unchanged: not compiled again */
	compiled = g_build_filename (cache, "gschemas.compiled", NULL);
	g_assert_cmpint (g_stat (compiled, &before), ==, 0);
	g_clear_pointer (&dir, g_free);
	dir = gs_utils_compile_host_schema_overrides (host, schema_file, cache, &error);
	g_assert_no_error (error);
	g_assert_cmpstr (dir, ==, cache);
	g_assert_cmpint (g_stat (compiled, &after), ==, 0);
	g_assert_cmpint (before.st_ino, ==, after.st_ino);

	/* an override goes away: compiled again without it */
	{
		g_autofree gchar *filename = g_build_filename (host, "zz-local.gschema.override", NULL);
		g_assert_cmpint (g_unlink (filename), ==, 0);
	}
	g_clear_pointer (&dir, g_free);
	dir = gs_utils_compile_host_schema_overrides (host, schema_file, cache, &error);
	g_assert_no_error (error);
	value = get_schema_default (dir, "required-repos");
	g_assert_cmpstr (value, ==, "['distro']");

	gs_utils_rmtree (tmp, &error);
	g_assert_no_error (error);
}

int
main (int argc, char **argv)
{
	g_autoptr(GsDebug) debug = gs_debug_new (NULL, TRUE, FALSE);

	gs_test_init (&argc, &argv);

	/* tests go here */
	g_test_add_func ("/gnome-software/lib/utils{url}", gs_utils_url_func);
	g_test_add_func ("/gnome-software/lib/utils/estimate-average-rating-score", test_estimate_average_rating_score);
	g_test_add_func ("/gnome-software/lib/utils{error}", gs_utils_error_func);
	g_test_add_func ("/gnome-software/lib/utils{cache}", gs_utils_cache_func);
	g_test_add_func ("/gnome-software/lib/utils{append-kv}", gs_utils_append_kv_func);
	g_test_add_func ("/gnome-software/lib/utils{host-schema-overrides}", gs_utils_host_schema_overrides_func);
	g_test_add_func ("/gnome-software/lib/os-release", gs_os_release_func);
	g_test_add_func ("/gnome-software/lib/app", gs_app_func);
	g_test_add_func ("/gnome-software/lib/app/progress-clamping", gs_app_progress_clamping_func);
	g_test_add_func ("/gnome-software/lib/app/state-recover", gs_app_state_recover_func);
	g_test_add_func ("/gnome-software/lib/app/operation-observers", gs_app_operation_observers_func);
	g_test_add_func ("/gnome-software/lib/app/no-notify", gs_app_no_notify_func);
	g_test_add_func ("/gnome-software/lib/app{addons}", gs_app_addons_func);
	g_test_add_func ("/gnome-software/lib/app{unique-id}", gs_app_unique_id_func);
	g_test_add_func ("/gnome-software/lib/app/list{pending-dedupe}", gs_app_list_pending_dedupe_func);
	g_test_add_func ("/gnome-software/lib/app{provided-items}", gs_app_provided_items_func);
	g_test_add_data_func ("/gnome-software/lib/app{thread}", debug, gs_app_thread_func);
	g_test_add_func ("/gnome-software/lib/app{list-wildcard-dedupe}", gs_app_list_wildcard_dedupe_func);
	g_test_add_func ("/gnome-software/lib/app{list-add-list-dedupe}", gs_app_list_add_list_dedupe_func);
	g_test_add_func ("/gnome-software/lib/app{list-performance}", gs_app_list_performance_func);
	g_test_add_func ("/gnome-software/lib/plugin", gs_plugin_func);
	g_test_add_func ("/gnome-software/lib/plugin{download-rewrite}", gs_plugin_download_rewrite_func);

	return g_test_run ();
}
