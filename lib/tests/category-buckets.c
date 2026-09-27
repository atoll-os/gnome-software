/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* The sections of a category page: which app goes where, and in which
 * order (ARCHITECTURE.md, 9.5). */

#include "config.h"

#include <glib.h>

#include "gs-category-buckets.h"

#define NOW		((guint64) 1790000000)
#define DAY		((guint64) 24 * 60 * 60)

typedef struct {
	GArray		*entries;	/* (element-type GsCategoryEntry) */
	GPtrArray	*strings;	/* (element-type utf8), what the entries point to */
	GPtrArray	*buckets[GS_CATEGORY_BUCKET_LAST];
} Fixture;

static void
fixture_set_up (Fixture *fx, gconstpointer data)
{
	fx->entries = g_array_new (FALSE, TRUE, sizeof (GsCategoryEntry));
	fx->strings = g_ptr_array_new_with_free_func (g_free);
	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		fx->buckets[i] = g_ptr_array_new ();
}

static void
fixture_tear_down (Fixture *fx, gconstpointer data)
{
	for (guint i = 0; i < fx->entries->len; i++)
		g_ref_string_release (g_array_index (fx->entries, GsCategoryEntry, i).key);
	g_array_unref (fx->entries);
	g_ptr_array_unref (fx->strings);
	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		g_ptr_array_unref (fx->buckets[i]);
}

/* Adds @n apps named @prefix + number, released @age days ago */
static void
add (Fixture     *fx,
     const gchar *prefix,
     guint        n,
     guint64      age,
     gboolean     featured,
     gboolean     web_app)
{
	for (guint i = 0; i < n; i++) {
		GsCategoryEntry entry = { 0 };
		gchar *name = g_strdup_printf ("%s%03u", prefix, i);

		g_ptr_array_add (fx->strings, name);
		entry.key = g_ref_string_new_intern (name);
		entry.sort_key = name;
		entry.release_date = NOW - age * DAY;
		entry.featured = featured;
		entry.hi_res = featured;
		entry.web_app = web_app;
		g_array_append_val (fx->entries, entry);
	}
}

static void
split (Fixture *fx)
{
	guint total = 0;
	g_autoptr(GHashTable) seen = g_hash_table_new (g_direct_hash, g_direct_equal);

	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		g_ptr_array_set_size (fx->buckets[i], 0);
	gs_category_buckets ((const GsCategoryEntry *) (gpointer) fx->entries->data,
			     fx->entries->len, NOW, fx->buckets);

	/* every app is in exactly one section */
	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++) {
		total += fx->buckets[i]->len;
		for (guint j = 0; j < fx->buckets[i]->len; j++)
			g_assert_true (g_hash_table_add (seen, g_ptr_array_index (fx->buckets[i], j)));
	}
	g_assert_cmpuint (total, ==, fx->entries->len);
}

static const gchar *
name_at (Fixture          *fx,
	 GsCategoryBucket  bucket,
	 guint             i)
{
	return ((const GsCategoryEntry *) g_ptr_array_index (fx->buckets[bucket], i))->sort_key;
}

static guint
len (Fixture          *fx,
     GsCategoryBucket  bucket)
{
	return fx->buckets[bucket]->len;
}

/* A small category shows only the others, by name */
static void
test_small (Fixture *fx, gconstpointer data)
{
	add (fx, "zeta", 3, 100, FALSE, FALSE);
	add (fx, "alpha", 3, 100, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_OTHER), ==, 6);
	g_assert_cmpstr (name_at (fx, GS_CATEGORY_BUCKET_OTHER, 0), ==, "alpha000");
	g_assert_cmpstr (name_at (fx, GS_CATEGORY_BUCKET_OTHER, 5), ==, "zeta002");
}

/* Too few featured or web apps join the others; enough make a section */
static void
test_small_sections_merged (Fixture *fx, gconstpointer data)
{
	add (fx, "feat", 2, 100, TRUE, FALSE);
	add (fx, "web", 2, 100, FALSE, TRUE);
	add (fx, "other", 5, 100, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_FEATURED), ==, 0);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_WEB), ==, 0);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_OTHER), ==, 9);

	add (fx, "feat-more", 1, 100, TRUE, FALSE);
	add (fx, "web-more", 1, 100, FALSE, TRUE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_FEATURED), ==, 3);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_WEB), ==, 3);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_OTHER), ==, 5);
}

/* The recently updated section needs 50 apps released in the last 30 days,
 * shows the 12 newest, and leaves the rest to the others */
static void
test_recent (Fixture *fx, gconstpointer data)
{
	add (fx, "old", 10, 31, FALSE, FALSE);
	add (fx, "new", 49, 5, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_RECENT), ==, 0);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_OTHER), ==, 59);

	add (fx, "newest", 1, 1, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_RECENT), ==, GS_CATEGORY_MAX_RECENT_APPS);
	g_assert_cmpstr (name_at (fx, GS_CATEGORY_BUCKET_RECENT, 0), ==, "newest000");
	/* the same date: by name */
	g_assert_cmpstr (name_at (fx, GS_CATEGORY_BUCKET_RECENT, 1), ==, "new000");
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_OTHER), ==, 60 - GS_CATEGORY_MAX_RECENT_APPS);
	g_assert_cmpstr (name_at (fx, GS_CATEGORY_BUCKET_OTHER, 0), ==, "new011");
}

/* A featured app is featured even when it is recent */
static void
test_featured_first (Fixture *fx, gconstpointer data)
{
	add (fx, "feat", 3, 1, TRUE, TRUE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_FEATURED), ==, 3);
}

/* The carousel takes 3 of the featured apps with a big icon in a category
 * of 20 to 39 apps, 5 from 40 on, and is the same all week */
static void
test_carousel (Fixture *fx, gconstpointer data)
{
	g_autoptr(GPtrArray) first = NULL;

	add (fx, "feat", 6, 100, TRUE, FALSE);
	add (fx, "other", 13, 100, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_CAROUSEL), ==, 0);

	add (fx, "more", 1, 100, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_CAROUSEL), ==, 3);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_FEATURED), ==, 3);
	for (guint i = 0; i < 3; i++)
		g_assert_true (((const GsCategoryEntry *) g_ptr_array_index (fx->buckets[GS_CATEGORY_BUCKET_CAROUSEL], i))->featured);

	first = g_ptr_array_copy (fx->buckets[GS_CATEGORY_BUCKET_CAROUSEL], NULL, NULL);
	split (fx);
	for (guint i = 0; i < 3; i++)
		g_assert_true (g_ptr_array_index (first, i) == g_ptr_array_index (fx->buckets[GS_CATEGORY_BUCKET_CAROUSEL], i));

	add (fx, "big", 20, 100, FALSE, FALSE);
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_CAROUSEL), ==, 5);
	/* the one featured app left is merged into the others */
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_FEATURED), ==, 0);
}

/* Without enough featured apps with a big icon there is no carousel */
static void
test_carousel_needs_icons (Fixture *fx, gconstpointer data)
{
	add (fx, "feat", 6, 100, TRUE, FALSE);
	add (fx, "other", 40, 100, FALSE, FALSE);
	for (guint i = 0; i < 2; i++)
		g_array_index (fx->entries, GsCategoryEntry, i).hi_res = FALSE;
	split (fx);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_CAROUSEL), ==, 0);
	g_assert_cmpuint (len (fx, GS_CATEGORY_BUCKET_FEATURED), ==, 6);
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add ("/category-buckets/" path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)
	ADD ("small", test_small);
	ADD ("small-sections-merged", test_small_sections_merged);
	ADD ("recent", test_recent);
	ADD ("featured-first", test_featured_first);
	ADD ("carousel", test_carousel);
	ADD ("carousel-needs-icons", test_carousel_needs_icons);
#undef ADD

	return g_test_run ();
}
