/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * The sections of a category page (ARCHITECTURE.md, 9.5): which of the
 * category's apps go in the top carousel, among the featured ones, the
 * recently updated ones, the web apps and the others, and in which order.
 * See https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2053 for the
 * rationale behind the numbers.
 */

#define GS_CATEGORY_MAX_RECENT_APPS	12
#define GS_CATEGORY_MIN_RECENT_APPS	50
#define GS_CATEGORY_MIN_SECTION_APPS	3

typedef enum {
	GS_CATEGORY_BUCKET_CAROUSEL,
	GS_CATEGORY_BUCKET_FEATURED,
	GS_CATEGORY_BUCKET_RECENT,
	GS_CATEGORY_BUCKET_WEB,
	GS_CATEGORY_BUCKET_OTHER,
	GS_CATEGORY_BUCKET_LAST
} GsCategoryBucket;

/* What the sections need to know of one app of the category */
typedef struct {
	GRefString	*key;
	const gchar	*sort_key;	/* (nullable), the collation key of its name */
	guint64		 release_date;	/* seconds since the epoch, 0 if unknown */
	gboolean	 web_app;
	gboolean	 featured;
	gboolean	 hi_res;	/* has an icon for the carousel; read only if featured */
} GsCategoryEntry;

void	gs_category_buckets	(const GsCategoryEntry	*entries,
				 guint			 n_entries,
				 guint64		 now,
				 GPtrArray		*buckets[GS_CATEGORY_BUCKET_LAST]);

G_END_DECLS
