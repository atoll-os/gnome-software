/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-category-buckets.h"

#define RECENT_SECS	(30 * 24 * 60 * 60)
#define WEEK_SECS	(7 * 24 * 60 * 60)

/* The order of the apps in a section: by name, then by key, so that apps
 * with the same name keep an order */
static gint
compare_by_name (gconstpointer a,
		 gconstpointer b)
{
	const GsCategoryEntry *entry1 = *(const GsCategoryEntry * const *) a;
	const GsCategoryEntry *entry2 = *(const GsCategoryEntry * const *) b;
	gint rc = g_strcmp0 (entry1->sort_key, entry2->sort_key);

	return (rc != 0) ? rc : g_strcmp0 (entry1->key, entry2->key);
}

/* The newest release first */
static gint
compare_by_release_date (gconstpointer a,
			 gconstpointer b)
{
	const GsCategoryEntry *entry1 = *(const GsCategoryEntry * const *) a;
	const GsCategoryEntry *entry2 = *(const GsCategoryEntry * const *) b;

	if (entry1->release_date != entry2->release_date)
		return (entry1->release_date < entry2->release_date) ? 1 : -1;
	return compare_by_name (a, b);
}

/* The carousel shows 3 or 5 of the featured apps with an icon for it,
 * chosen at random, changed once a week; none if the category is small or
 * has too few of them. */
static void
choose_carousel (const GsCategoryEntry *entries,
		 guint                  n_entries,
		 guint64                now,
		 GPtrArray             *carousel)
{
	g_autoptr(GPtrArray) candidates = g_ptr_array_new ();
	g_autoptr(GRand) random = NULL;
	guint n_carousel;

	if (n_entries < 20)
		return;
	n_carousel = (n_entries < 40) ? 3 : 5;

	for (guint i = 0; i < n_entries; i++) {
		if (entries[i].featured && entries[i].hi_res)
			g_ptr_array_add (candidates, (gpointer) &entries[i]);
	}
	if (candidates->len < n_carousel)
		return;

	random = g_rand_new_with_seed ((guint32) (now / WEEK_SECS));
	for (guint i = 0; i < n_carousel; i++) {
		guint chosen = g_rand_int_range (random, 0, candidates->len);

		g_ptr_array_add (carousel, g_ptr_array_index (candidates, chosen));
		g_ptr_array_remove_index_fast (candidates, chosen);
	}
}

/* Moves the apps of @from to @to, if @from has some but fewer than @min */
static void
merge_if_small (GPtrArray *from,
		GPtrArray *to,
		guint      min)
{
	if (from->len == 0 || from->len >= min)
		return;
	g_ptr_array_extend (to, from, NULL, NULL);
	g_ptr_array_set_size (from, 0);
}

/**
 * gs_category_buckets:
 * @entries: (array length=n_entries): the apps of the category
 * @n_entries: the number of @entries
 * @now: the current time, in seconds since the epoch
 * @buckets: (out caller-allocates): an empty array per #GsCategoryBucket,
 *   which gets pointers into @entries
 *
 * Splits the apps of a category into the sections of its page, in the
 * order each section shows them: every app goes into exactly one. The
 * carousel is in the order it was chosen in, the recently updated apps
 * are the newest first, the others by name. Sections which would show too
 * few apps are merged into the other apps.
 */
void
gs_category_buckets (const GsCategoryEntry *entries,
		     guint                  n_entries,
		     guint64                now,
		     GPtrArray             *buckets[GS_CATEGORY_BUCKET_LAST])
{
	GPtrArray *carousel = buckets[GS_CATEGORY_BUCKET_CAROUSEL];
	GPtrArray *featured = buckets[GS_CATEGORY_BUCKET_FEATURED];
	GPtrArray *recent = buckets[GS_CATEGORY_BUCKET_RECENT];
	GPtrArray *web = buckets[GS_CATEGORY_BUCKET_WEB];
	GPtrArray *other = buckets[GS_CATEGORY_BUCKET_OTHER];
	g_autoptr(GHashTable) in_carousel = g_hash_table_new (g_direct_hash, g_direct_equal);
	guint64 recent_cutoff = (now > RECENT_SECS) ? now - RECENT_SECS : 0;

	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		g_return_if_fail (buckets[i] != NULL && buckets[i]->len == 0);

	choose_carousel (entries, n_entries, now, carousel);
	for (guint i = 0; i < carousel->len; i++)
		g_hash_table_add (in_carousel, g_ptr_array_index (carousel, i));

	for (guint i = 0; i < n_entries; i++) {
		const GsCategoryEntry *entry = &entries[i];

		if (g_hash_table_contains (in_carousel, entry))
			continue;
		if (entry->featured)
			g_ptr_array_add (featured, (gpointer) entry);
		else if (entry->release_date > recent_cutoff)
			g_ptr_array_add (recent, (gpointer) entry);
		else if (entry->web_app)
			g_ptr_array_add (web, (gpointer) entry);
		else
			g_ptr_array_add (other, (gpointer) entry);
	}

	merge_if_small (featured, other, GS_CATEGORY_MIN_SECTION_APPS);
	merge_if_small (web, other, GS_CATEGORY_MIN_SECTION_APPS);

	/* the recently updated section needs many, and shows the newest */
	merge_if_small (recent, other, GS_CATEGORY_MIN_RECENT_APPS);
	g_ptr_array_sort (recent, compare_by_release_date);
	for (guint i = GS_CATEGORY_MAX_RECENT_APPS; i < recent->len; i++)
		g_ptr_array_add (other, g_ptr_array_index (recent, i));
	if (recent->len > GS_CATEGORY_MAX_RECENT_APPS)
		g_ptr_array_set_size (recent, GS_CATEGORY_MAX_RECENT_APPS);

	g_ptr_array_sort (featured, compare_by_name);
	g_ptr_array_sort (web, compare_by_name);
	g_ptr_array_sort (other, compare_by_name);
}
