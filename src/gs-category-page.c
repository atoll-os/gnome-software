/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <string.h>
#include <glib/gi18n.h>

#include "gs-app-list-private.h"
#include "gs-plugin-job-private.h"
#include "gs-common.h"
#include "gs-featured-carousel.h"
#include "gs-header-scrollable.h"
#include "gs-summary-tile.h"
#include "gs-category-page.h"
#include "gs-ui-trace.h"
#include "gs-utils.h"

struct _GsCategoryPage
{
	GsPage		 parent_instance;

	GsPluginLoader	*plugin_loader;
	GsShell		*shell;  /* (unowned) (nullable), owns the page */
	GCancellable	*cancellable;
	GsCategory	*category;
	GsCategory	*subcategory;
	gboolean	 content_valid;
	GHashTable	*cache;  /* (owned) (element-type utf8 CachedCategory) */
	GPtrArray	*prefetch_queue;  /* (owned) (nullable) (element-type GsCategory) */
	GCancellable	*prefetch_cancellable;  /* (owned) (nullable) */

	GtkWidget	*top_carousel;
	GtkWidget	*other_heading;
	GtkWidget	*other_apps_grid;
	GListStore	*other_apps_store;  /* (element-type GObject), a GsApp or a placeholder */
	GtkWidget	*scrolledwindow_category;
	GtkWidget	*featured_flow_box;
	GtkWidget	*recently_updated_flow_box;
	GtkWidget	*web_apps_flow_box;
};

G_DEFINE_TYPE (GsCategoryPage, gs_category_page, GS_TYPE_PAGE)

/* See https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2053
 * for the rationale behind the numbers */
#define MAX_RECENT_APPS_TO_DISPLAY 12
#define MIN_RECENT_APPS_REQUIRED 50
#define MIN_SECTION_APPS 3

#define validate_app_buckets() \
	n_total_apps = n_carousel_apps + n_featured_apps + n_recently_updated_apps + n_web_apps + n_other_apps; \
	print_app_bucket_stats (self, n_carousel_apps, n_featured_apps, n_recently_updated_apps, n_web_apps, n_other_apps, n_category_apps); \
	\
	g_assert (n_total_apps == n_category_apps); \
	g_assert (n_featured_apps == 0 || n_featured_apps == featured_apps->len); \
	g_assert (n_recently_updated_apps == 0 || n_recently_updated_apps == recently_updated_apps->len); \
	g_assert (n_web_apps == 0 || n_web_apps == web_apps->len); \
	g_assert (n_other_apps == 0 || n_other_apps == other_apps->len); \

typedef enum {
	PROP_CATEGORY = 1,
	/* Override properties: */
	PROP_TITLE,
} GsCategoryPageProperty;

static GParamSpec *obj_props[PROP_CATEGORY + 1] = { NULL, };

typedef enum {
	SIGNAL_APP_CLICKED,
} GsCategoryPageSignal;

static guint obj_signals[SIGNAL_APP_CLICKED + 1] = { 0, };

static void
app_activated_cb (GsCategoryPage *self, GsAppTile *tile)
{
	GsApp *app;

	app = gs_app_tile_get_app (tile);

	if (!app)
		return;

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0, app);
}

static void
top_carousel_app_clicked_cb (GsFeaturedCarousel *carousel,
                             GsApp              *app,
                             gpointer            user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (user_data);

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0, app);
}

static void
gs_category_page_add_placeholders (GsCategoryPage *self,
                                   GtkFlowBox     *flow_box,
                                   guint           n_placeholders)
{
	gs_widget_remove_all (GTK_WIDGET (flow_box), (GsRemoveFunc) gtk_flow_box_remove);

	for (guint i = 0; i < n_placeholders; ++i) {
		GtkWidget *tile = gs_summary_tile_new (NULL);
		gtk_flow_box_insert (flow_box, tile, -1);
	}

	gtk_widget_set_visible (GTK_WIDGET (flow_box), TRUE);
}

/* The results of the queries for a subcategory, so that showing it again does
 * not need to query the plugins again. The apps are updated by the plugins, so
 * the results only need to be queried again when the plugins are reloaded.
 * They are then marked as stale, and queried again when shown. */
typedef struct {
	GsAppList *apps;  /* (owned) */
	GHashTable *featured_app_ids;  /* (owned) (nullable) (element-type utf8 utf8) */
	GsAppQueryLicenseType license_type;
	GsAppQueryDeveloperVerifiedType developer_verified_type;
	gboolean stale;
} CachedCategory;

static void
cached_category_free (CachedCategory *cached)
{
	g_clear_object (&cached->apps);
	g_clear_pointer (&cached->featured_app_ids, g_hash_table_unref);
	g_free (cached);
}

/* The same category can be represented by different #GsCategory instances, so
 * use its ID and the ID of its parent to look it up. */
static gchar *
get_cache_key (GsCategory *subcategory)
{
	GsCategory *parent = gs_category_get_parent (subcategory);

	return g_strdup_printf ("%s/%s",
				(parent != NULL) ? gs_category_get_id (parent) : "",
				gs_category_get_id (subcategory));
}

typedef enum {
	QUERY_MODE_SHOW,
	QUERY_MODE_REFRESH,
	QUERY_MODE_PREFETCH,
} QueryMode;

typedef struct {
	GsCategoryPage *page;  /* (owned) */
	GsCategory *subcategory;  /* (owned) */
	GCancellable *prefetch_cancellable;  /* (owned) (nullable), set when prefetching */
	gboolean from_cache;
	gboolean from_stale_cache;
	gboolean refresh;  /* the page shows the apps already */
	GHashTable *featured_app_ids;  /* (owned) (nullable) (element-type utf8 utf8) */
	gboolean get_featured_apps_finished;
	GsAppList *apps;  /* (owned) (nullable) */
	gboolean get_main_apps_finished;
	gboolean cancelled;
	GCancellable *cancellable;  /* (owned) (nullable), set when shown from the cache */
} LoadCategoryData;

static void
load_category_data_free (LoadCategoryData *data)
{
	g_clear_object (&data->page);
	g_clear_object (&data->subcategory);
	g_clear_object (&data->prefetch_cancellable);
	g_clear_object (&data->cancellable);
	g_clear_pointer (&data->featured_app_ids, g_hash_table_unref);
	g_clear_object (&data->apps);
	g_free (data);
}

static void load_category_finish (LoadCategoryData *data);
static void prefetch_next_category (GsCategoryPage *self);
static void gs_category_page_refresh_category (GsCategoryPage *self);

static void
gs_category_page_get_featured_apps_cb (GObject *source_object,
				       GAsyncResult *res,
				       gpointer user_data)
{
	LoadCategoryData *data = user_data;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) local_error = NULL;
	g_autoptr(GsPluginJobListApps) list_apps_job = NULL;
	GsAppList *list;
	g_autoptr(GHashTable) featured_app_ids = NULL;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &list_apps_job, &local_error)) {
		if (!g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning ("failed to get featured apps for category apps: %s", local_error->message);
		else
			data->cancelled = TRUE;
		data->get_featured_apps_finished = TRUE;
		load_category_finish (data);
		return;
	}

	list = gs_plugin_job_list_apps_get_result_list (list_apps_job);
	featured_app_ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);

		g_hash_table_add (featured_app_ids, g_strdup (gs_app_get_id (app)));
	}

	data->featured_app_ids = g_steal_pointer (&featured_app_ids);
	data->get_featured_apps_finished = TRUE;
	load_category_finish (data);
}

static void
gs_category_page_get_apps_cb (GObject *source_object,
                              GAsyncResult *res,
                              gpointer user_data)
{
	LoadCategoryData *data = user_data;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) local_error = NULL;
	g_autoptr(GsPluginJobListApps) list_apps_job = NULL;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &list_apps_job, &local_error)) {
		if (!g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning ("failed to get apps for category apps: %s", local_error->message);
		else
			data->cancelled = TRUE;
		data->get_main_apps_finished = TRUE;
		load_category_finish (data);
		return;
	}

	data->apps = g_object_ref (gs_plugin_job_list_apps_get_result_list (list_apps_job));
	data->get_main_apps_finished = TRUE;
	load_category_finish (data);
}

static gboolean
app_has_hi_res_icon (GsCategoryPage *self,
		     GsApp *app)
{
	g_autoptr(GIcon) icon = NULL;

	/* This is the minimum icon size needed by `GsFeatureTile`. */
	icon = gs_app_get_icon_for_size (app,
					 128,
					 gtk_widget_get_scale_factor (GTK_WIDGET (self)),
					 NULL);

	/* Returning TRUE means to keep the app in the list */
	return (icon != NULL);
}

static GsAppList *
choose_top_carousel_apps (LoadCategoryData *data,
                          guint64           recently_updated_cutoff_secs)
{
	guint n_top_carousel_apps;
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func (NULL);
	g_autoptr(GsAppList) top_carousel_apps = gs_app_list_new ();
	guint top_carousel_seed;
	g_autoptr(GRand) top_carousel_rand = NULL;

	if (data->apps == NULL ||
	    gs_app_list_length (data->apps) < 20) {
		g_debug ("%u is not enough category apps, hiding top carousel", data->apps == NULL ? 0 : gs_app_list_length (data->apps));
		return g_steal_pointer (&top_carousel_apps);
	}

	/* See https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2053 for design rationale */
	if (gs_app_list_length (data->apps) < 40)
		n_top_carousel_apps = 3;
	else
		n_top_carousel_apps = 5;

	/* The top carousel should contain @n_top_carousel_apps, taken from the
	 * set of featured apps which have hi-res icons.
	 *
	 * The apps in the top carousel should be changed on a fixed schedule,
	 * once a week.
	 */
	top_carousel_seed = (g_get_real_time () / G_USEC_PER_SEC) / (7 * 24 * 60 * 60);
	top_carousel_rand = g_rand_new_with_seed (top_carousel_seed);
	g_debug ("Top carousel seed: %u", top_carousel_seed);

	for (guint i = 0; i < gs_app_list_length (data->apps); i++) {
		GsApp *app = gs_app_list_index (data->apps, i);
		gboolean is_featured, is_hi_res;

		is_featured = (data->featured_app_ids != NULL &&
			       g_hash_table_contains (data->featured_app_ids, gs_app_get_id (app)));

		/* looking for the icon checks files, so only do it when needed */
		is_hi_res = is_featured && app_has_hi_res_icon (data->page, app);

		if (is_featured && is_hi_res)
			g_ptr_array_add (candidates, app);
	}

	/* If there aren’t enough candidate apps to populate the top carousel,
	 * return an empty app list. */
	if (candidates->len < n_top_carousel_apps) {
		g_debug ("Only %u candidate apps for top carousel, needed at least %u; returning empty", candidates->len, n_top_carousel_apps);
		goto out;
	}

	/* Select @n_top_carousel_apps from @candidates uniformly randomly
	 * without replacement. */
	for (guint i = 0; i < n_top_carousel_apps; i++) {
		guint random_index = g_rand_int_range (top_carousel_rand, 0, candidates->len);
		GsApp *app = g_ptr_array_index (candidates, random_index);

		gs_app_list_add (top_carousel_apps, app);
		g_ptr_array_remove_index_fast (candidates, random_index);
	}

 out:
	g_assert (gs_app_list_length (top_carousel_apps) == 0 ||
		  gs_app_list_length (top_carousel_apps) == n_top_carousel_apps);

	return g_steal_pointer (&top_carousel_apps);
}

static gint
app_name_flowbox_sort_func (GtkFlowBoxChild *child1,
			    GtkFlowBoxChild *child2,
			    gpointer         user_data)
{
	GsAppTile *tile1 = GS_APP_TILE (child1);
	GsAppTile *tile2 = GS_APP_TILE (child2);
	GsApp *app1 = gs_app_tile_get_app (tile1);
	GsApp *app2 = gs_app_tile_get_app (tile2);

	/* Placeholder tiles have no app. */
	if (app1 == NULL && app2 == NULL)
		return 0;
	if (app1 == NULL)
		return 1;
	if (app2 == NULL)
		return -1;

	return gs_utils_app_sort_name (app1, app2, NULL);
}

static gint
release_date_sort_func (GsApp *app1,
			GsApp *app2)
{
	guint64 release_date1, release_date2;

	/* Placeholder tiles have no app. */
	if (app1 == NULL && app2 == NULL)
		return 0;
	if (app1 == NULL)
		return 1;
	if (app2 == NULL)
		return -1;

	release_date1 = gs_app_get_release_date (app1);
	release_date2 = gs_app_get_release_date (app2);

	if (release_date1 == release_date2)
		return gs_utils_app_sort_name (app1, app2, NULL);

	return release_date1 < release_date2 ? 1 : -1;
}

static gint
release_date_gptrarray_sort_func (gconstpointer app1,
				  gconstpointer app2)
{
	return release_date_sort_func (*(GsApp **) app1, *(GsApp **) app2);
}

typedef struct {
	gchar *key;  /* (owned) (nullable) */
	GsApp *app;  /* (unowned) */
} SortEntry;

static gint
sort_entry_cmp (gconstpointer a,
                gconstpointer b)
{
	return g_strcmp0 (((const SortEntry *) a)->key, ((const SortEntry *) b)->key);
}

/* Same order as gs_utils_app_sort_name(), but computes the sort key of each
 * app once rather than twice per comparison. */
static void
sort_apps_by_name (GPtrArray *apps)
{
	g_autoptr(GArray) entries = g_array_sized_new (FALSE, FALSE, sizeof (SortEntry), apps->len);

	for (guint i = 0; i < apps->len; i++) {
		SortEntry entry;
		const gchar *name;

		entry.app = g_ptr_array_index (apps, i);
		name = gs_app_get_name (entry.app);
		entry.key = (name != NULL) ? gs_utils_sort_key (name) : NULL;
		g_array_append_val (entries, entry);
	}

	g_array_sort (entries, sort_entry_cmp);

	for (guint i = 0; i < entries->len; i++) {
		SortEntry *entry = &g_array_index (entries, SortEntry, i);

		apps->pdata[i] = entry->app;
		g_free (entry->key);
	}
}

static gint
release_date_flowbox_sort_func (GtkFlowBoxChild *child1,
				GtkFlowBoxChild *child2,
				gpointer         user_data)
{
	GsApp *app1 = gs_app_tile_get_app (GS_APP_TILE (child1));
	GsApp *app2 = gs_app_tile_get_app (GS_APP_TILE (child2));

	return release_date_sort_func (app1, app2);
}


/* Sort all flow boxes in this page, if 'enable' is TRUE, else disable
   sorting on all flow boxes. Sorting should always be enabled, except
   for cases when doing bulk additions, where sorting once after the
   bulk addition will offer better performance. */
static void
gs_category_page_set_sort (GsCategoryPage *self, gboolean enable)
{
	GtkFlowBoxSortFunc name_sort_func = NULL;
	GtkFlowBoxSortFunc recent_sort_func = NULL;

	if (enable) {
		name_sort_func = app_name_flowbox_sort_func;
		recent_sort_func = release_date_flowbox_sort_func;
	}

	/* Sort the featured apps flowbox by app name, when sorting is
	   enabled. */
	gtk_flow_box_set_sort_func (GTK_FLOW_BOX (self->featured_flow_box),
				    name_sort_func,
				    NULL,
				    NULL);

	/* Sort the recent apps flowbox by release date, when sorting
	   is enabled. Note that recent apps flowbox is already
	   sorted. This call is there to account for the case
	   (possibly in future), where app tiles are added to the
	   flowbox after the initial population in 'populate_flow_boxes ()'. */
	gtk_flow_box_set_sort_func (GTK_FLOW_BOX (self->recently_updated_flow_box),
				    recent_sort_func,
				    NULL,
				    NULL);

	/* Sort the web apps flowbox by app name, when sorting is enabled. */
	gtk_flow_box_set_sort_func (GTK_FLOW_BOX (self->web_apps_flow_box),
				    name_sort_func,
				    NULL,
				    NULL);

	/* The other apps grid is not sorted, its apps are added in order. */
}

/* The icon of @app may still be waiting to be downloaded behind the icons of
 * the categories loaded in the background, so ask for it with a higher
 * priority when its tile is shown. */
static void
queue_icon_download (GsCategoryPage *self,
                     GsApp          *app)
{
	GsIconDownloader *icon_downloader = NULL;

	if (gs_app_get_icons_state (app) == GS_APP_ICONS_STATE_AVAILABLE ||
	    self->plugin_loader == NULL)
		return;

	/* The downloader only exists once the plugin loader finished its setup */
	icon_downloader = gs_plugin_loader_get_icon_downloader (self->plugin_loader);
	if (icon_downloader != NULL)
		gs_icon_downloader_queue_app (icon_downloader, app, TRUE);
}

static GtkWidget *
gs_category_page_new_tile (GsCategoryPage *self,
                           GsApp          *app)
{
	GtkWidget *tile;

	queue_icon_download (self, app);

	tile = gs_summary_tile_new (app);
	gs_app_tile_set_store (GS_APP_TILE (tile), gs_plugin_loader_get_store (self->plugin_loader));
	return tile;
}

/* The grid of the other apps creates tiles only for the apps it shows, and
 * reuses them for other apps while it is scrolled. */
static void
other_apps_setup_cb (GtkSignalListItemFactory *factory,
                     GObject                  *object,
                     GsCategoryPage           *self)
{
	GtkListItem *item = GTK_LIST_ITEM (object);
	GtkWidget *tile = gs_summary_tile_new (NULL);

	gs_app_tile_set_store (GS_APP_TILE (tile), gs_plugin_loader_get_store (self->plugin_loader));

	/* The grid cell takes the focus and activates the tile. The tile is a
	 * GtkFlowBoxChild, which can take the focus only in a flow box. */
	gtk_widget_set_focusable (tile, FALSE);
	gtk_list_item_set_selectable (item, FALSE);
	gtk_list_item_set_child (item, tile);
}

/* A tile which scrolls out of view is bound to the app scrolling into view
 * straight away. It is not unbound to no app in between, as a tile without an
 * app shows as loading, and switching it to loading and back restyles all of
 * it. A tile which is not reused is disposed, which unsets its app. */
static void
other_apps_bind_cb (GtkSignalListItemFactory *factory,
                    GObject                  *object,
                    GsCategoryPage           *self)
{
	GtkListItem *item = GTK_LIST_ITEM (object);
	GObject *app = gtk_list_item_get_item (item);
	GsAppTile *tile = GS_APP_TILE (gtk_list_item_get_child (item));

	/* Placeholders have no app, and show a loading tile */
	gtk_list_item_set_activatable (item, GS_IS_APP (app));
	if (!GS_IS_APP (app)) {
		gs_app_tile_set_app (tile, NULL);
		return;
	}

	queue_icon_download (self, GS_APP (app));
	gs_app_tile_set_app (tile, GS_APP (app));
}

static void
other_apps_activate_cb (GtkGridView    *grid,
                        guint           position,
                        GsCategoryPage *self)
{
	g_autoptr(GObject) app = g_list_model_get_item (G_LIST_MODEL (self->other_apps_store), position);

	if (!GS_IS_APP (app))
		return;

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0, app);
}

static void
gs_category_page_add_other_placeholders (GsCategoryPage *self,
                                         guint           n_placeholders)
{
	g_autoptr(GPtrArray) placeholders = g_ptr_array_new_with_free_func (g_object_unref);

	for (guint i = 0; i < n_placeholders; i++)
		g_ptr_array_add (placeholders, g_object_new (G_TYPE_OBJECT, NULL));

	g_list_store_splice (self->other_apps_store, 0,
			     g_list_model_get_n_items (G_LIST_MODEL (self->other_apps_store)),
			     placeholders->pdata, placeholders->len);
}

static void
populate_flow_boxes (GsCategoryPage *self,
		     GPtrArray *featured_apps,
		     GPtrArray *recently_updated_apps,
		     GPtrArray *web_apps,
		     GPtrArray *other_apps)
{
	guint i;
	GtkWidget *tile;

	/* Disable sorting on all flowboxes so we don't sort on each
	   flowbox insertion which is not good for performance. */
	gs_category_page_set_sort (self, FALSE);

	/* Populate featured flowbox */
	if (featured_apps) {
		for (i = 0; i < featured_apps->len; i++) {
			tile = gs_category_page_new_tile (self, g_ptr_array_index (featured_apps, i));
			gtk_flow_box_insert (GTK_FLOW_BOX (self->featured_flow_box), tile, -1);
		}
	}

	/* Populate recently updated flowbox */
	if (recently_updated_apps) {
		for (i = 0; i < recently_updated_apps->len; i++) {
			GsApp *app = g_ptr_array_index (recently_updated_apps, i);
			g_autofree gchar *release_date_tooltip = NULL;

			tile = gs_category_page_new_tile (self, app);

			/* Shows the latest release date of the app in
			   relative format (e.g. "10 days ago") on hover. */
			release_date_tooltip = gs_utils_time_to_datestring (gs_app_get_release_date (app));
			gtk_widget_set_tooltip_text (tile, release_date_tooltip);

			gtk_flow_box_insert (GTK_FLOW_BOX (self->recently_updated_flow_box), tile, -1);
		}
	}

	/* Populate web apps flowbox */
	if (web_apps) {
		for (i = 0; i < web_apps->len; i++) {
			tile = gs_category_page_new_tile (self, g_ptr_array_index (web_apps, i));
			gtk_flow_box_insert (GTK_FLOW_BOX (self->web_apps_flow_box), tile, -1);
		}
	}

	/* Re-enable sorting on all flowboxes now that they are fully
	   populated */
	gs_category_page_set_sort (self, TRUE);

	/* Populate the other apps grid, which creates tiles only for the
	 * apps it shows */
	if (other_apps) {
		sort_apps_by_name (other_apps);
		g_list_store_splice (self->other_apps_store, 0,
				     g_list_model_get_n_items (G_LIST_MODEL (self->other_apps_store)),
				     other_apps->pdata, other_apps->len);
	}
}

static void
print_app_bucket_stats (GsCategoryPage *self,
			guint64 n_carousel_apps,
			guint64 n_featured_apps,
			guint64 n_recently_updated_apps,
			guint64 n_web_apps,
			guint64 n_other_apps,
			guint64 n_total_apps)
{
	g_debug ("[%s] Carousel apps: %" G_GUINT64_FORMAT ", Featured apps: %" G_GUINT64_FORMAT ", Recent apps: %" G_GUINT64_FORMAT ", "
                 "Web apps: %" G_GUINT64_FORMAT ", Other apps: %" G_GUINT64_FORMAT ", Total apps: %" G_GUINT64_FORMAT,
                 gs_category_get_name (self->category),
                 n_carousel_apps, n_featured_apps, n_recently_updated_apps,
                 n_web_apps, n_other_apps, n_total_apps);
}

/* Whether @apps shows the same as @shown_apps: the same apps in the same
 * states. The plugins may have created new #GsApp instances for them. */
static gboolean
same_apps (GsAppList *shown_apps,
           GsAppList *apps)
{
	g_autoptr(GHashTable) states = NULL;

	if (gs_app_list_length (shown_apps) != gs_app_list_length (apps))
		return FALSE;

	states = g_hash_table_new (g_str_hash, g_str_equal);
	for (guint i = 0; i < gs_app_list_length (shown_apps); i++) {
		GsApp *app = gs_app_list_index (shown_apps, i);

		if (gs_app_get_unique_id (app) == NULL)
			return FALSE;
		g_hash_table_insert (states, (gpointer) gs_app_get_unique_id (app),
				     GUINT_TO_POINTER (gs_app_get_state (app)));
	}

	for (guint i = 0; i < gs_app_list_length (apps); i++) {
		GsApp *app = gs_app_list_index (apps, i);
		gpointer state;

		if (gs_app_get_unique_id (app) == NULL ||
		    !g_hash_table_lookup_extended (states, gs_app_get_unique_id (app), NULL, &state) ||
		    GPOINTER_TO_UINT (state) != gs_app_get_state (app))
			return FALSE;
	}

	return TRUE;
}

static gboolean
same_app_ids (GHashTable *shown_ids,
              GHashTable *ids)
{
	GHashTableIter iter;
	gpointer id;

	if (shown_ids == NULL || ids == NULL)
		return shown_ids == ids;
	if (g_hash_table_size (shown_ids) != g_hash_table_size (ids))
		return FALSE;

	g_hash_table_iter_init (&iter, ids);
	while (g_hash_table_iter_next (&iter, &id, NULL)) {
		if (!g_hash_table_contains (shown_ids, id))
			return FALSE;
	}

	return TRUE;
}

static void
load_category_finish (LoadCategoryData *data)
{
	GsCategoryPage *self = data->page;
	guint64 recently_updated_cutoff_secs;
	guint64 n_recently_updated_apps = 0;
	guint64 n_featured_apps = 0;
	guint64 n_web_apps = 0;
	guint64 n_carousel_apps = 0;
	guint64 n_other_apps = 0;
	guint64 n_category_apps = 0;
	guint64 n_total_apps;
	g_autoptr(GPtrArray) featured_apps = g_ptr_array_new ();
	g_autoptr(GPtrArray) recently_updated_apps = g_ptr_array_new ();
	g_autoptr(GPtrArray) web_apps = g_ptr_array_new ();
	g_autoptr(GPtrArray) other_apps = NULL;
	g_autoptr(GsAppList) top_carousel_apps = NULL;
	gboolean unchanged = FALSE;

	if (!data->get_featured_apps_finished ||
	    !data->get_main_apps_finished)
		return;

	/* keep showing the apps when they cannot be queried again */
	if (data->cancelled || (data->refresh && data->apps == NULL)) {
		load_category_data_free (data);
		return;
	}

	/* the page may have been disposed already */
	if (data->apps != NULL && !data->from_cache && self->cache != NULL) {
		CachedCategory *cached;
		g_autofree gchar *cache_key = get_cache_key (data->subcategory);

		if (data->refresh) {
			CachedCategory *shown = g_hash_table_lookup (self->cache, cache_key);

			unchanged = (shown != NULL &&
				     shown->license_type == gs_page_get_query_license_type (GS_PAGE (self)) &&
				     shown->developer_verified_type == gs_page_get_query_developer_verified_type (GS_PAGE (self)) &&
				     same_apps (shown->apps, data->apps) &&
				     same_app_ids (shown->featured_app_ids, data->featured_app_ids));
			if (unchanged)
				g_debug ("apps of %s did not change", cache_key);
		}

		cached = g_new0 (CachedCategory, 1);

		cached->apps = g_object_ref (data->apps);
		if (data->featured_app_ids != NULL)
			cached->featured_app_ids = g_hash_table_ref (data->featured_app_ids);
		cached->license_type = gs_page_get_query_license_type (GS_PAGE (self));
		cached->developer_verified_type = gs_page_get_query_developer_verified_type (GS_PAGE (self));
		g_hash_table_replace (self->cache, g_steal_pointer (&cache_key), cached);
	}

	/* the shown tiles are still right, so keep them rather than making the
	 * page flicker and lose its scroll position */
	if (unchanged) {
		load_category_data_free (data);
		return;
	}

	if (data->prefetch_cancellable != NULL) {
		/* a newer prefetch may have replaced this one */
		if (data->prefetch_cancellable == self->prefetch_cancellable)
			prefetch_next_category (self);
		load_category_data_free (data);
		return;
	}

	GS_UI_TRACE_EVENT ("tiles-replaced", "category");

	/* Remove the loading tiles. */
	gs_widget_remove_all (self->featured_flow_box, (GsRemoveFunc) gtk_flow_box_remove);
	gs_widget_remove_all (self->recently_updated_flow_box, (GsRemoveFunc) gtk_flow_box_remove);
	gs_widget_remove_all (self->web_apps_flow_box, (GsRemoveFunc) gtk_flow_box_remove);
	g_list_store_remove_all (self->other_apps_store);

	/* Last 30 days */
	recently_updated_cutoff_secs = g_get_real_time () / G_USEC_PER_SEC - 30 * 24 * 60 * 60;

	if (data->apps)
		n_category_apps = gs_app_list_length (data->apps);

	/* High probability that all apps could land here */
	other_apps = g_ptr_array_sized_new (n_category_apps);

	/* Apps to go in the top carousel */
	top_carousel_apps = choose_top_carousel_apps (data, recently_updated_cutoff_secs);

	for (guint i = 0; data->apps != NULL && i < gs_app_list_length (data->apps); i++) {
		GsApp *app = gs_app_list_index (data->apps, i);
		gboolean is_featured, is_recently_updated;
		guint64 release_date;

		/* To be listed in the top carousel? */
		if (gs_app_list_lookup (top_carousel_apps, gs_app_get_unique_id (app)) != NULL) {
			n_carousel_apps++;
			continue;
		}

		release_date = gs_app_get_release_date (app);
		is_featured = (data->featured_app_ids != NULL &&
			       g_hash_table_contains (data->featured_app_ids, gs_app_get_id (app)));
		is_recently_updated = (release_date > recently_updated_cutoff_secs);

		if (is_featured) {
			n_featured_apps++;
			g_ptr_array_add (featured_apps, app);
		} else if (is_recently_updated) {
			n_recently_updated_apps++;
			g_ptr_array_add (recently_updated_apps, app);
		} else if (gs_app_get_kind (app) == AS_COMPONENT_KIND_WEB_APP) {
			n_web_apps++;
			g_ptr_array_add (web_apps, app);
		} else {
			n_other_apps++;
			g_ptr_array_add (other_apps, app);
		}
	}

	validate_app_buckets ();

	/* If these sections end up being too empty (which looks odd), merge them into the main section.
	 * See https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2053 */
	if (n_featured_apps > 0 && n_featured_apps < MIN_SECTION_APPS) {
		g_debug ("\tOnly %" G_GUINT64_FORMAT " featured apps, needed at least %d; moving apps to others",
			 n_featured_apps, MIN_SECTION_APPS);
		g_ptr_array_extend_and_steal (other_apps, g_steal_pointer (&featured_apps));
		n_other_apps += n_featured_apps;
		n_featured_apps = 0;
	}


	if (n_web_apps > 0 && n_web_apps < MIN_SECTION_APPS) {
		g_debug ("\tOnly %" G_GUINT64_FORMAT " web apps, needed at least %d; moving apps to others",
			 n_web_apps, MIN_SECTION_APPS);
		g_ptr_array_extend_and_steal (other_apps, g_steal_pointer (&web_apps));
		n_other_apps += n_web_apps;
		n_web_apps = 0;
	}

	/* Show 'New & Updated' section only if there had been enough of them recognized.
	 * See https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2053 */
	if (n_recently_updated_apps > 0) {
		if (n_recently_updated_apps < MIN_RECENT_APPS_REQUIRED) {
			g_debug ("\tOnly %" G_GUINT64_FORMAT " recent apps, needed at least %d; moving apps to others",
				 n_recently_updated_apps, MIN_RECENT_APPS_REQUIRED);
			g_ptr_array_extend_and_steal (other_apps, g_steal_pointer (&recently_updated_apps));
			n_other_apps += n_recently_updated_apps;
			n_recently_updated_apps = 0;
		} else {
			guint n_apps_to_move;

			/* Defer sorting till we're sure that sorted
			   data will be actually useful */
			g_ptr_array_sort (recently_updated_apps, release_date_gptrarray_sort_func);

			g_assert (n_recently_updated_apps >= MAX_RECENT_APPS_TO_DISPLAY);
			n_apps_to_move = n_recently_updated_apps - MAX_RECENT_APPS_TO_DISPLAY;

			if (n_apps_to_move > 0) {
				g_debug ("\tAlready %" G_GUINT64_FORMAT " recent apps, needed at most %d; moving %u apps to others",
					 n_recently_updated_apps, MAX_RECENT_APPS_TO_DISPLAY, n_apps_to_move);

				for (guint j = 0; j < n_apps_to_move; j++) {
					/* keep removing at the same index */
					g_ptr_array_add (other_apps,
							 g_ptr_array_steal_index_fast (recently_updated_apps, MAX_RECENT_APPS_TO_DISPLAY));
				}

				n_recently_updated_apps -= n_apps_to_move;
				n_other_apps += n_apps_to_move;
			}
		}
	}

	validate_app_buckets ();

	/* Populate all flowboxes. */
	populate_flow_boxes (self, featured_apps, recently_updated_apps, web_apps, other_apps);

	/* Show carousel only if it has apps */
	gtk_widget_set_visible (self->top_carousel, gs_app_list_length (top_carousel_apps) > 0);
	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->top_carousel), top_carousel_apps);

	/* Show each of the flow boxes only if they have apps. */
	gtk_widget_set_visible (self->featured_flow_box, n_featured_apps > 0);
	gtk_widget_set_visible (self->recently_updated_flow_box, n_recently_updated_apps > 0);
	gtk_widget_set_visible (self->web_apps_flow_box, n_web_apps > 0);
	gtk_widget_set_visible (self->other_apps_grid, n_other_apps > 0);

	/* Don't show "Other Software" heading if it's the only heading  */
	gtk_widget_set_visible (self->other_heading, gtk_widget_get_visible (self->other_apps_grid) && (
				gtk_widget_get_visible (self->featured_flow_box) ||
				gtk_widget_get_visible (self->recently_updated_flow_box) ||
				gtk_widget_get_visible (self->web_apps_flow_box)));

	self->content_valid = data->apps != NULL;

	/* the plugins were reloaded since the apps were cached */
	if (data->from_stale_cache)
		gs_category_page_refresh_category (self);

	load_category_data_free (data);
}

/* Queries the apps of @subcategory, and the featured apps of @category, and
 * calls load_category_finish() once both are done. */
static void
query_category (GsCategoryPage *self,
                GsCategory     *category,
                GsCategory     *subcategory,
                QueryMode       mode,
                GCancellable   *cancellable)
{
	GsCategory *featured_subcat = gs_category_find_child (category, "featured");
	GsPluginListAppsFlags flags = (mode == QUERY_MODE_SHOW) ? GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE : GS_PLUGIN_LIST_APPS_FLAGS_NONE;
	g_autoptr(GsPluginJob) featured_plugin_job = NULL;
	g_autoptr(GsAppQuery) main_query = NULL;
	g_autoptr(GsPluginJob) main_plugin_job = NULL;
	LoadCategoryData *load_data;

	load_data = g_new0 (LoadCategoryData, 1);
	load_data->page = g_object_ref (self);
	load_data->subcategory = g_object_ref (subcategory);
	if (mode == QUERY_MODE_PREFETCH)
		load_data->prefetch_cancellable = g_object_ref (cancellable);
	load_data->refresh = (mode == QUERY_MODE_REFRESH);

	/* Load the list of apps in the category, and also the list of all
	 * featured apps, in parallel.
	 *
	 * The list of featured apps has to be loaded separately (we can’t just
	 * query each app for its featured status) since it’s provided by a
	 * separate appstream file (org.gnome.Software.Featured.xml) and hence
	 * produces separate `GsApp` instances with stub data. In particular,
	 * they don’t have enough category data to match the main category
	 * query.
	 *
	 * Once both queries have returned, turn the list of featured apps into
	 * a filter, and split the main list in four:
	 *  - Featured apps
	 *  - Recently updated apps
	 *  - Web apps
	 *  - Everything else
	 * Then populate the UI.
	 *
	 * The `featured_subcat` can be `NULL` when loading the special ‘addons’
	 * category.
	 */
	if (featured_subcat != NULL) {
		g_autoptr(GsAppQuery) featured_query = NULL;

		featured_query = gs_app_query_new ("category", featured_subcat,
						   "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_KUDOS,
						   "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
						   "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
						   NULL);
		featured_plugin_job = gs_plugin_job_list_apps_new (featured_query, flags);
		gs_plugin_job_set_skip_store (featured_plugin_job, mode == QUERY_MODE_PREFETCH);
		gs_plugin_loader_job_process_async (self->plugin_loader,
						    featured_plugin_job,
						    cancellable,
						    gs_category_page_get_featured_apps_cb,
						    load_data);
	} else {
		/* Skip it */
		load_data->get_featured_apps_finished = TRUE;
	}

	main_query = gs_app_query_new ("category", subcategory,
				       "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
							       GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING |
							       GS_PLUGIN_REFINE_REQUIRE_FLAGS_KUDOS,
				       "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
						       GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
				       "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
				       "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
				       NULL);
	main_plugin_job = gs_plugin_job_list_apps_new (main_query, flags);
	/* the page keeps the apps in its cache; a record of each app of every
	 * category would cost the store about 1 MB (ARCHITECTURE.md, 11.1) */
	gs_plugin_job_set_skip_store (main_plugin_job, mode == QUERY_MODE_PREFETCH);
	gs_plugin_loader_job_process_async (self->plugin_loader,
					    main_plugin_job,
					    cancellable,
					    gs_category_page_get_apps_cb,
					    load_data);
}

static void
load_category_from_cache (LoadCategoryData *data)
{
	/* another category may have been opened in the meantime */
	if (g_cancellable_is_cancelled (data->cancellable))
		data->cancelled = TRUE;

	load_category_finish (data);
}

static void
load_category_transition_running_cb (GObject    *shell,
                                     GParamSpec *pspec,
                                     gpointer    user_data)
{
	LoadCategoryData *data = user_data;

	if (gs_shell_get_transition_running (GS_SHELL (shell)))
		return;

	g_signal_handlers_disconnect_by_func (shell, load_category_transition_running_cb, data);
	load_category_from_cache (data);
}

static gboolean
load_category_from_cache_cb (gpointer user_data)
{
	LoadCategoryData *data = user_data;
	GsShell *shell = data->page->shell;

	/* adding the tiles takes a moment, so wait until the page has slid in
	 * rather than making the animation stutter */
	if (shell == NULL || !gs_shell_get_transition_running (shell)) {
		load_category_from_cache (data);
		return G_SOURCE_REMOVE;
	}

	g_signal_connect (shell, "notify::transition-running",
			  G_CALLBACK (load_category_transition_running_cb), data);

	return G_SOURCE_REMOVE;
}

static void
gs_category_page_load_category (GsCategoryPage *self,
                                gboolean        use_cache)
{
	GsCategory *featured_subcat = NULL;
	CachedCategory *cached = NULL;

	g_assert (self->subcategory != NULL);

	if (!gs_page_is_active (GS_PAGE (self)))
		return;

	featured_subcat = gs_category_find_child (self->category, "featured");

	g_cancellable_cancel (self->cancellable);
	g_clear_object (&self->cancellable);
	self->cancellable = g_cancellable_new ();

	g_debug ("search using %s/%s",
	         gs_category_get_id (self->category),
	         gs_category_get_id (self->subcategory));
	GS_UI_TRACE_EVENT ("load-start", "category");

	/* Add placeholders only when the content is not valid */
	if (!self->content_valid) {
		gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->top_carousel), NULL);
		gtk_widget_set_visible (self->web_apps_flow_box, FALSE);
		gtk_widget_set_visible (self->other_heading, FALSE);

		if (featured_subcat != NULL) {
			gs_category_page_add_placeholders (self, GTK_FLOW_BOX (self->recently_updated_flow_box), MAX_RECENT_APPS_TO_DISPLAY);

			/* set up the placeholders as having the featured category is a good
			 * indicator that there will be featured apps */
			gs_category_page_add_placeholders (self, GTK_FLOW_BOX (self->featured_flow_box), 6);
			gtk_widget_set_visible (self->top_carousel, TRUE);
			gtk_widget_set_visible (self->featured_flow_box, TRUE);
			gtk_widget_set_visible (self->recently_updated_flow_box, TRUE);
			gtk_widget_set_visible (self->other_apps_grid, FALSE);
		} else {
			gs_category_page_add_other_placeholders (self, MIN (30, gs_category_get_size (self->subcategory)));
			gs_widget_remove_all (self->featured_flow_box, (GsRemoveFunc) gtk_flow_box_remove);
			gtk_widget_set_visible (self->top_carousel, FALSE);
			gtk_widget_set_visible (self->featured_flow_box, FALSE);
			gtk_widget_set_visible (self->recently_updated_flow_box, FALSE);
			gtk_widget_set_visible (self->other_apps_grid, TRUE);
		}
	}

	if (use_cache) {
		g_autofree gchar *cache_key = get_cache_key (self->subcategory);
		cached = g_hash_table_lookup (self->cache, cache_key);
	}
	if (cached != NULL &&
	    cached->license_type == gs_page_get_query_license_type (GS_PAGE (self)) &&
	    cached->developer_verified_type == gs_page_get_query_developer_verified_type (GS_PAGE (self))) {
		LoadCategoryData *load_data;

		g_debug ("using cached apps for %s/%s",
			 gs_category_get_id (self->category),
			 gs_category_get_id (self->subcategory));

		load_data = g_new0 (LoadCategoryData, 1);
		load_data->page = g_object_ref (self);
		load_data->subcategory = g_object_ref (self->subcategory);
		load_data->from_cache = TRUE;
		load_data->from_stale_cache = cached->stale;
		load_data->apps = g_object_ref (cached->apps);
		if (cached->featured_app_ids != NULL)
			load_data->featured_app_ids = g_hash_table_ref (cached->featured_app_ids);
		load_data->get_featured_apps_finished = TRUE;
		load_data->get_main_apps_finished = TRUE;
		load_data->cancellable = g_object_ref (self->cancellable);

		/* Show the page with the placeholders first, and add the
		 * tiles once it is shown, so opening it responds straight
		 * away. */
		g_idle_add (load_category_from_cache_cb, load_data);
		return;
	}

	query_category (self, self->category, self->subcategory, QUERY_MODE_SHOW, self->cancellable);
}

/* Queries the shown category again in the background, and shows the new apps
 * only if they differ from the shown ones. */
static void
gs_category_page_refresh_category (GsCategoryPage *self)
{
	if (!gs_page_is_active (GS_PAGE (self)))
		return;

	g_debug ("refreshing %s/%s",
		 gs_category_get_id (self->category),
		 gs_category_get_id (self->subcategory));
	GS_UI_TRACE_EVENT ("refresh-start", "category");

	g_cancellable_cancel (self->cancellable);
	g_clear_object (&self->cancellable);
	self->cancellable = g_cancellable_new ();

	query_category (self, self->category, self->subcategory, QUERY_MODE_REFRESH, self->cancellable);
}

static gboolean
is_shown_category_stale (GsCategoryPage *self)
{
	g_autofree gchar *cache_key = get_cache_key (self->subcategory);
	CachedCategory *cached = g_hash_table_lookup (self->cache, cache_key);

	return cached != NULL && cached->stale;
}

/* Starts the query for the next category in the prefetch queue. The queries
 * run one after another, so they don't compete with the page's own query. */
static void
prefetch_next_category (GsCategoryPage *self)
{
	while (self->prefetch_queue != NULL && self->prefetch_queue->len > 0) {
		g_autoptr(GsCategory) category = g_ptr_array_steal_index (self->prefetch_queue, 0);
		GsCategory *subcategory = gs_category_find_child (category, "all");

		/* loaded by the page itself */
		if (self->subcategory != NULL && gs_page_is_active (GS_PAGE (self))) {
			g_autofree gchar *cache_key = get_cache_key (subcategory);
			g_autofree gchar *current_key = get_cache_key (self->subcategory);

			if (g_str_equal (cache_key, current_key))
				continue;
		}

		query_category (self, category, subcategory, QUERY_MODE_PREFETCH, self->prefetch_cancellable);
		return;
	}

	g_clear_pointer (&self->prefetch_queue, g_ptr_array_unref);
}

/* Queries the apps of all categories which are not cached yet in the
 * background, so they can be shown straight away. */
static void
prefetch_categories (GsCategoryPage *self)
{
	GsCategoryManager *manager;
	GsCategory * const *categories;
	gsize n_categories;

	if (self->plugin_loader == NULL)
		return;

	g_cancellable_cancel (self->prefetch_cancellable);
	g_clear_object (&self->prefetch_cancellable);
	self->prefetch_cancellable = g_cancellable_new ();
	g_clear_pointer (&self->prefetch_queue, g_ptr_array_unref);
	self->prefetch_queue = g_ptr_array_new_with_free_func (g_object_unref);

	manager = gs_plugin_loader_get_category_manager (self->plugin_loader);
	categories = gs_category_manager_get_categories (manager, &n_categories);

	for (gsize i = 0; i < n_categories; i++) {
		GsCategory *subcategory = gs_category_find_child (categories[i], "all");
		g_autofree gchar *cache_key = NULL;

		if (subcategory == NULL)
			continue;

		cache_key = get_cache_key (subcategory);
		if (g_hash_table_contains (self->cache, cache_key))
			continue;

		g_ptr_array_add (self->prefetch_queue, g_object_ref (categories[i]));
	}

	prefetch_next_category (self);
}

/**
 * gs_category_page_prefetch:
 * @self: a #GsCategoryPage
 *
 * Load the apps of all categories in the background, so that they can be shown
 * without waiting for them.
 */
void
gs_category_page_prefetch (GsCategoryPage *self)
{
	g_return_if_fail (GS_IS_CATEGORY_PAGE (self));

	prefetch_categories (self);
}

static void
gs_category_page_reload (GsPage *page)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (page);
	GHashTableIter iter;
	CachedCategory *cached;

	/* The plugins may return different apps now. This happens after every
	 * install and removal, so rather than querying all the categories
	 * again, query each one again only when it is shown. The cached apps
	 * are shown until then. */
	g_hash_table_iter_init (&iter, self->cache);
	while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &cached))
		cached->stale = TRUE;

	/* A prefetch which still runs may get the apps from before the reload,
	 * so start it again. It skips the categories cached already. */
	prefetch_categories (self);

	if (self->subcategory == NULL)
		return;

	if (!self->content_valid) {
		gs_category_page_load_category (self, FALSE);
		return;
	}

	gs_category_page_refresh_category (self);
}

void
gs_category_page_set_category (GsCategoryPage *self, GsCategory *category)
{
	GsCategory *all_subcat = NULL;

	/* this means we've come from the app-view -> back */
	if (self->category == category) {
		if (self->subcategory != NULL && self->content_valid &&
		    is_shown_category_stale (self))
			gs_category_page_refresh_category (self);
		return;
	}

	/* set the category */
	all_subcat = gs_category_find_child (category, "all");

	g_set_object (&self->category, category);
	g_set_object (&self->subcategory, all_subcat);

	/* load the apps from it */
	if (all_subcat != NULL) {
		GtkAdjustment *adj = NULL;

		/* scroll the list of apps to the beginning, otherwise it will show
		 * with the previous scroll value, for the previous category */
		adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_category));
		gtk_adjustment_set_value (adj, gtk_adjustment_get_lower (adj));

		self->content_valid = FALSE;

		gs_category_page_load_category (self, TRUE);
	}

	/* notify of the updates — the category’s title will have changed too */
	g_object_notify (G_OBJECT (self), "category");
	g_object_notify (G_OBJECT (self), "title");
}

GsCategory *
gs_category_page_get_category (GsCategoryPage *self)
{
	return self->category;
}

static void
gs_category_page_init (GsCategoryPage *self)
{
	g_type_ensure (GS_TYPE_FEATURED_CAROUSEL);
	g_type_ensure (GS_TYPE_HEADER_SCROLLABLE);

	gtk_widget_init_template (GTK_WIDGET (self));

	self->cache = g_hash_table_new_full (g_str_hash, g_str_equal,
					     g_free, (GDestroyNotify) cached_category_free);

	/* Enable sorting on all flowboxes by default. */
	gs_category_page_set_sort (self, TRUE);

	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->top_carousel), NULL);
}

static void
gs_category_page_get_property (GObject    *object,
                               guint       prop_id,
                               GValue     *value,
                               GParamSpec *pspec)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (object);

	switch ((GsCategoryPageProperty) prop_id) {
	case PROP_TITLE:
		if (self->category != NULL)
			g_value_set_string (value, gs_category_get_name (self->category));
		else
			g_value_set_string (value, NULL);
		break;
	case PROP_CATEGORY:
		g_value_set_object (value, self->category);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_category_page_set_property (GObject      *object,
                               guint         prop_id,
                               const GValue *value,
                               GParamSpec   *pspec)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (object);

	switch ((GsCategoryPageProperty) prop_id) {
	case PROP_TITLE:
		/* Read only */
		g_assert_not_reached ();
		break;
	case PROP_CATEGORY:
		gs_category_page_set_category (self, g_value_get_object (value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_category_page_dispose (GObject *object)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (object);

	g_cancellable_cancel (self->cancellable);
	g_clear_object (&self->cancellable);
	g_cancellable_cancel (self->prefetch_cancellable);
	g_clear_object (&self->prefetch_cancellable);
	g_clear_pointer (&self->prefetch_queue, g_ptr_array_unref);

	g_clear_object (&self->category);
	g_clear_object (&self->subcategory);
	g_clear_object (&self->plugin_loader);
	g_clear_pointer (&self->cache, g_hash_table_unref);

	G_OBJECT_CLASS (gs_category_page_parent_class)->dispose (object);
}

static gboolean
gs_category_page_setup (GsPage *page,
                        GsShell *shell,
                        GsPluginLoader *plugin_loader,
                        GCancellable *cancellable,
                        GError **error)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (page);

	self->plugin_loader = g_object_ref (plugin_loader);
	self->shell = shell;

	return TRUE;
}

static void
gs_category_page_class_init (GsCategoryPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_category_page_get_property;
	object_class->set_property = gs_category_page_set_property;
	object_class->dispose = gs_category_page_dispose;

	page_class->reload = gs_category_page_reload;
	page_class->setup = gs_category_page_setup;

	/**
	 * GsCategoryPage:category: (nullable)
	 *
	 * The category to display the apps from.
	 *
	 * This may be %NULL if no category is selected. If so, the behaviour
	 * of the widget will be safe, but undefined.
	 *
	 * Since: 41
	 */
	obj_props[PROP_CATEGORY] =
		g_param_spec_object ("category", NULL, NULL,
				     GS_TYPE_CATEGORY,
				     G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	g_object_class_override_property (object_class, PROP_TITLE, "title");

	/**
	 * GsCategoryPage::app-clicked:
	 * @app: the #GsApp which was clicked on
	 *
	 * Emitted when one of the app tiles is clicked. Typically the caller
	 * should display the details of the given app in the callback.
	 *
	 * Since: 41
	 */
	obj_signals[SIGNAL_APP_CLICKED] =
		g_signal_new ("app-clicked",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__OBJECT,
			      G_TYPE_NONE, 1, GS_TYPE_APP);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-category-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, top_carousel);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, other_heading);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, other_apps_grid);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, other_apps_store);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, scrolledwindow_category);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, featured_flow_box);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, recently_updated_flow_box);
	gtk_widget_class_bind_template_child (widget_class, GsCategoryPage, web_apps_flow_box);

	gtk_widget_class_bind_template_callback (widget_class, top_carousel_app_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, app_activated_cb);
	gtk_widget_class_bind_template_callback (widget_class, other_apps_setup_cb);
	gtk_widget_class_bind_template_callback (widget_class, other_apps_bind_cb);
	gtk_widget_class_bind_template_callback (widget_class, other_apps_activate_cb);
}

GsCategoryPage *
gs_category_page_new (void)
{
	return g_object_new (GS_TYPE_CATEGORY_PAGE, NULL);
}

#ifdef ENABLE_UI_TRACE
typedef struct {
	guint		 n_tiles;
	guint		 n_placeholders;
	GHashTable	*ids;  /* (element-type utf8 utf8) */
} TileCount;

static void
count_app (TileCount *count,
           GsApp     *app)
{
	if (app == NULL) {
		count->n_placeholders++;
		return;
	}

	count->n_tiles++;
	g_hash_table_add (count->ids, (gpointer) gs_app_get_id (app));
}

static void
count_flow_box (TileCount *count,
                GtkWidget *flow_box)
{
	if (!gtk_widget_get_visible (flow_box))
		return;

	for (GtkWidget *child = gtk_widget_get_first_child (flow_box);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		if (GS_IS_APP_TILE (child))
			count_app (count, gs_app_tile_get_app (GS_APP_TILE (child)));
	}
}

/* Adds a row for each tile with an app in @widget, the tiles the grid has
 * bound or those of a flow box. A row is identified by the app it shows,
 * not by its tile: the grid binds its tiles to other apps as it scrolls. */
static void
add_tile_rows (JsonBuilder *builder,
               const gchar *section,
               GtkWidget   *widget)
{
	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsApp *app;
		g_autofree gchar *ptr = NULL;

		if (!GS_IS_APP_TILE (child)) {
			/* a cell of the grid holds the tile */
			add_tile_rows (builder, section, child);
			continue;
		}
		app = gs_app_tile_get_app (GS_APP_TILE (child));
		if (app == NULL)
			continue;

		ptr = g_strdup_printf ("%p", (void *) app);
		json_builder_begin_object (builder);
		json_builder_set_member_name (builder, "row");
		json_builder_add_string_value (builder, ptr);
		json_builder_set_member_name (builder, "section");
		json_builder_add_string_value (builder, section);
		gs_ui_trace_add_app (builder, "app", app);
		json_builder_end_object (builder);
	}
}

/* Adds what the page shows to the object being built, for the UI trace of
 * the flow tests: the number of tiles with an app and of loading tiles, the
 * number of distinct apps among them, the first app of the grid, the
 * scroll position, and a row for each tile on screen */
void
gs_category_page_describe_ui (GsCategoryPage *self,
                              JsonBuilder    *builder)
{
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_category));
	g_autoptr(GHashTable) ids = g_hash_table_new (g_str_hash, g_str_equal);
	TileCount count = { 0, 0, ids };
	GListModel *model = G_LIST_MODEL (self->other_apps_store);
	g_autoptr(GObject) first = NULL;
	const gchar *state = "empty";
	gdouble end = gtk_adjustment_get_upper (adjustment) - gtk_adjustment_get_page_size (adjustment);

	if (gtk_widget_get_visible (self->top_carousel)) {
		GsAppList *apps = gs_featured_carousel_get_apps (GS_FEATURED_CAROUSEL (self->top_carousel));
		for (guint i = 0; apps != NULL && i < gs_app_list_length (apps); i++)
			count_app (&count, gs_app_list_index (apps, i));
	}
	count_flow_box (&count, self->featured_flow_box);
	count_flow_box (&count, self->recently_updated_flow_box);
	count_flow_box (&count, self->web_apps_flow_box);
	if (gtk_widget_get_visible (self->other_apps_grid)) {
		for (guint i = 0; i < g_list_model_get_n_items (model); i++) {
			g_autoptr(GObject) item = g_list_model_get_item (model, i);
			count_app (&count, GS_IS_APP (item) ? GS_APP (item) : NULL);
		}
		if (g_list_model_get_n_items (model) > 0)
			first = g_list_model_get_item (model, 0);
	}

	if (count.n_tiles > 0)
		state = "ready";
	else if (count.n_placeholders > 0)
		state = "loading";

	json_builder_set_member_name (builder, "id");
	json_builder_add_string_value (builder, (self->category != NULL) ? gs_category_get_id (self->category) : NULL);
	json_builder_set_member_name (builder, "state");
	json_builder_add_string_value (builder, state);
	json_builder_set_member_name (builder, "tiles");
	json_builder_add_int_value (builder, count.n_tiles);
	json_builder_set_member_name (builder, "placeholders");
	json_builder_add_int_value (builder, count.n_placeholders);
	json_builder_set_member_name (builder, "distinct");
	json_builder_add_int_value (builder, g_hash_table_size (ids));
	json_builder_set_member_name (builder, "duplicates");
	json_builder_add_int_value (builder, count.n_tiles - g_hash_table_size (ids));
	json_builder_set_member_name (builder, "first");
	json_builder_add_string_value (builder, GS_IS_APP (first) ? gs_app_get_id (GS_APP (first)) : NULL);
	json_builder_set_member_name (builder, "scroll");
	json_builder_add_int_value (builder, (gint64) gtk_adjustment_get_value (adjustment));
	json_builder_set_member_name (builder, "at_end");
	json_builder_add_boolean_value (builder, end > 0 && gtk_adjustment_get_value (adjustment) >= end - 1);

	json_builder_set_member_name (builder, "rows");
	json_builder_begin_array (builder);
	if (gtk_widget_get_visible (self->featured_flow_box))
		add_tile_rows (builder, "featured", self->featured_flow_box);
	if (gtk_widget_get_visible (self->recently_updated_flow_box))
		add_tile_rows (builder, "recent", self->recently_updated_flow_box);
	if (gtk_widget_get_visible (self->web_apps_flow_box))
		add_tile_rows (builder, "web", self->web_apps_flow_box);
	if (gtk_widget_get_visible (self->other_apps_grid))
		add_tile_rows (builder, "other", self->other_apps_grid);
	json_builder_end_array (builder);
}

/* Scrolls the page; the value is clamped to the end */
void
gs_category_page_scroll_ui (GsCategoryPage *self,
                            gdouble         value)
{
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_category));

	gtk_adjustment_set_value (adjustment, value);
}

/* Returns the app of the grid tile for @id, which a click on the tile
 * shows */
GsApp *
gs_category_page_find_app_ui (GsCategoryPage *self,
                              const gchar    *id)
{
	GListModel *model = G_LIST_MODEL (self->other_apps_store);

	for (guint i = 0; i < g_list_model_get_n_items (model); i++) {
		g_autoptr(GObject) item = g_list_model_get_item (model, i);

		if (GS_IS_APP (item) && g_strcmp0 (gs_app_get_id (GS_APP (item)), id) == 0)
			return GS_APP (item);
	}

	return NULL;
}
#endif  /* ENABLE_UI_TRACE */
