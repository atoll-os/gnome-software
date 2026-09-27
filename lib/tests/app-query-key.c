/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"
#include "gs-desktop-data.h"
#include "gs-state.h"

static gint
sort_cb (GsApp *app1, GsApp *app2, gpointer user_data)
{
	return 0;
}

static gboolean
filter_cb (GsApp *app, gpointer user_data)
{
	return TRUE;
}

static gchar *
key_at (GsAppQuery *query)
{
	g_autoptr(GDateTime) now = g_date_time_new_utc (2026, 9, 26, 12, 0, 0);

	return gs_app_query_dup_key_at (query, now);
}

static void
assert_key (GsAppQuery  *query,
	    const gchar *expected)
{
	g_autofree gchar *key = key_at (query);

	g_assert_cmpstr (key, ==, expected);
}

/* The keys of the queries the pages ask, one per row. */
static void
test_table (void)
{
	const gchar *keywords[] = { "gimp", NULL };
	const gchar *two_keywords[] = { "photo", "a;b=c,d", NULL };
	const gchar *deployment[] = { "Endless", NULL };
	const gchar *developers[] = { "GNOME", "KDE", NULL };
	const gchar *files[] = { "/usr/bin/gimp", NULL };
	const AsComponentKind kinds[] = { AS_COMPONENT_KIND_DESKTOP_APP, AS_COMPONENT_KIND_ADDON, 0 };
	g_autoptr(GsCategory) parent = gs_category_new_for_desktop_data (&gs_desktop_get_data ()[0]);
	GsCategory *featured = gs_category_find_child (parent, "featured");
	g_autoptr(GDateTime) month_ago = g_date_time_new_utc (2026, 8, 27, 11, 59, 30);
	struct {
		GsAppQuery *query;
		const gchar *key;
	} table[] = {
		{ gs_app_query_new ("keywords", keywords, NULL), "keywords=gimp" },
		{ gs_app_query_new ("keywords", two_keywords, NULL), "keywords=photo,a%3Bb%3Dc%2Cd" },
		{ gs_app_query_new ("keywords", keywords,
				    "max-results", 20,
				    "license-type", GS_APP_QUERY_LICENSE_FOSS,
				    "developer-verified-type", GS_APP_QUERY_DEVELOPER_VERIFIED_ONLY,
				    NULL),
		  "keywords=gimp;license-type=1;developer-verified-type=1;max-results=20" },
		{ gs_app_query_new ("category", featured, NULL), "category=create/featured" },
		{ gs_app_query_new ("category", parent, NULL), "category=/create" },
		{ gs_app_query_new ("is-featured", GS_APP_QUERY_TRISTATE_TRUE,
				    "max-results", 5, NULL),
		  "is-featured=1;max-results=5" },
		{ gs_app_query_new ("is-curated", GS_APP_QUERY_TRISTATE_FALSE, NULL), "is-curated=0" },
		{ gs_app_query_new ("is-historical-update", GS_APP_QUERY_TRISTATE_TRUE, NULL),
		  "is-historical-update=1" },
		{ gs_app_query_new ("released-since", month_ago, NULL), "released-since=30" },
		{ gs_app_query_new ("deployment-featured", deployment, NULL), "deployment-featured=Endless" },
		{ gs_app_query_new ("developers", developers, NULL), "developers=GNOME,KDE" },
		{ gs_app_query_new ("provides-tag", "mp3",
				    "provides-type", GS_APP_QUERY_PROVIDES_GSTREAMER, NULL),
		  "provides=2:mp3" },
		{ gs_app_query_new ("provides-files", files, NULL), "provides-files=%2Fusr%2Fbin%2Fgimp" },
		{ gs_app_query_new ("component-kinds", kinds, NULL), "component-kinds=desktop-application,addon" },
		{ gs_app_query_new ("is-langpack-for-locale", "de_DE", NULL), "is-langpack-for-locale=de_DE" },
	};

	for (gsize i = 0; i < G_N_ELEMENTS (table); i++) {
		assert_key (table[i].query, table[i].key);
		g_object_unref (table[i].query);
	}
}

/* The Installed page's and the updates list's queries give the keys of the
 * live results; what refines, sorts or filters is not part of a key. */
static void
test_live_queries (void)
{
	g_autoptr(GsAppQuery) installed = NULL;
	g_autoptr(GsAppQuery) for_update = NULL;
	g_autoptr(GsAppQuery) plain = NULL;

	installed = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE,
				      "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				      "filter-func", filter_cb,
				      "sort-func", sort_cb,
				      "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				      NULL);
	for_update = gs_app_query_new ("is-for-update", GS_APP_QUERY_TRISTATE_TRUE,
				       "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE,
				       NULL);
	plain = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE, NULL);

	assert_key (installed, GS_QUERY_INSTALLED);
	assert_key (plain, GS_QUERY_INSTALLED);
	assert_key (for_update, GS_QUERY_FOR_UPDATE);
}

static gint
other_sort_cb (GsApp *app1, GsApp *app2, gpointer user_data)
{
	return 1;
}

/* Outside the live results, queries which filter, sort or deduplicate
 * differently list different apps, so they have different keys */
static void
test_funcs (void)
{
	const gchar *keywords[] = { "gimp", NULL };
	g_autoptr(GsAppQuery) plain = gs_app_query_new ("keywords", keywords, "max-results", 3, NULL);
	g_autoptr(GsAppQuery) sorted = gs_app_query_new ("keywords", keywords, "max-results", 3,
							 "sort-func", sort_cb, NULL);
	g_autoptr(GsAppQuery) sorted_again = gs_app_query_new ("keywords", keywords, "max-results", 3,
							       "sort-func", sort_cb, NULL);
	g_autoptr(GsAppQuery) sorted_other = gs_app_query_new ("keywords", keywords, "max-results", 3,
							       "sort-func", other_sort_cb, NULL);
	g_autoptr(GsAppQuery) filtered = gs_app_query_new ("keywords", keywords, "max-results", 3,
							   "filter-func", filter_cb, NULL);
	g_autoptr(GsAppQuery) deduped = gs_app_query_new ("keywords", keywords, "max-results", 3,
							  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT, NULL);
	g_autoptr(GsAppQuery) refined = gs_app_query_new ("keywords", keywords, "max-results", 3,
							  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON, NULL);
	g_autofree gchar *key_plain = key_at (plain);
	g_autofree gchar *key_sorted = key_at (sorted);
	g_autofree gchar *key_sorted_again = key_at (sorted_again);
	g_autofree gchar *key_sorted_other = key_at (sorted_other);
	g_autofree gchar *key_filtered = key_at (filtered);
	g_autofree gchar *key_deduped = key_at (deduped);
	g_autofree gchar *key_refined = key_at (refined);

	g_assert_cmpstr (key_sorted, ==, key_sorted_again);
	g_assert_cmpstr (key_sorted, !=, key_plain);
	g_assert_cmpstr (key_sorted, !=, key_sorted_other);
	g_assert_cmpstr (key_filtered, !=, key_plain);
	g_assert_cmpstr (key_deduped, !=, key_plain);
	g_assert_cmpstr (key_refined, ==, key_plain);
}

/* The properties are in a fixed order, whatever order they were set in */
static void
test_order (void)
{
	const gchar *keywords[] = { "gimp", NULL };
	g_autoptr(GsAppQuery) a = gs_app_query_new ("keywords", keywords,
						    "is-installed", GS_APP_QUERY_TRISTATE_TRUE,
						    "max-results", 3, NULL);
	g_autoptr(GsAppQuery) b = gs_app_query_new ("max-results", 3,
						    "is-installed", GS_APP_QUERY_TRISTATE_TRUE,
						    "keywords", keywords, NULL);
	g_autofree gchar *key_a = key_at (a);
	g_autofree gchar *key_b = key_at (b);

	g_assert_cmpstr (key_a, ==, "keywords=gimp;is-installed=1;max-results=3");
	g_assert_cmpstr (key_a, ==, key_b);
}

/* released-since counts whole days, so the key stays the same through a day */
static void
test_released_since_days (void)
{
	g_autoptr(GDateTime) since = g_date_time_new_utc (2026, 9, 1, 0, 0, 0);
	g_autoptr(GsAppQuery) query = gs_app_query_new ("released-since", since, NULL);
	g_autoptr(GDateTime) morning = g_date_time_new_utc (2026, 9, 26, 1, 0, 0);
	g_autoptr(GDateTime) noon = g_date_time_new_utc (2026, 9, 26, 11, 0, 0);
	g_autoptr(GDateTime) before = g_date_time_new_utc (2026, 8, 31, 0, 0, 0);
	g_autofree gchar *key_morning = gs_app_query_dup_key_at (query, morning);
	g_autofree gchar *key_noon = gs_app_query_dup_key_at (query, noon);
	g_autofree gchar *key_before = gs_app_query_dup_key_at (query, before);

	g_assert_cmpstr (key_morning, ==, "released-since=25");
	g_assert_cmpstr (key_noon, ==, key_morning);
	g_assert_cmpstr (key_before, ==, "released-since=0");
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func ("/app-query-key/table", test_table);
	g_test_add_func ("/app-query-key/live-queries", test_live_queries);
	g_test_add_func ("/app-query-key/funcs", test_funcs);
	g_test_add_func ("/app-query-key/order", test_order);
	g_test_add_func ("/app-query-key/released-since-days", test_released_since_days);

	return g_test_run ();
}
