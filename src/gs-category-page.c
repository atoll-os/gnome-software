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

#include "gs-category-buckets.h"
#include "gs-common.h"
#include "gs-featured-carousel.h"
#include "gs-header-scrollable.h"
#include "gs-key-diff.h"
#include "gs-result-model.h"
#include "gs-store.h"
#include "gs-summary-tile.h"
#include "gs-category-page.h"
#include "gs-ui-trace.h"
#include "gs-utils.h"

/* The sections shown as flow boxes or as the grid, each a view of the keys
 * category_buckets() puts in it */
typedef enum {
	SECTION_FEATURED,
	SECTION_RECENT,
	SECTION_WEB,
	SECTION_OTHER,
	SECTION_LAST
} Section;

struct _GsCategoryPage
{
	GsPage		 parent_instance;

	GsPluginLoader	*plugin_loader;
	GsStore		*store;  /* (owned) (nullable) until setup */
	GsShell		*shell;  /* (unowned) (nullable), owns the page */
	GSettings	*settings;  /* (owned) (nullable) until setup */
	GsCategory	*category;
	GsCategory	*subcategory;

	/* The result sets of the shown category (ARCHITECTURE.md, 9.5): its
	 * apps, and its featured subcategory's, which may not exist */
	GsAppQuery	*main_query;  /* (owned) (nullable) */
	GsAppQuery	*featured_query;  /* (owned) (nullable) */
	gchar		*main_key;  /* (owned) (nullable) */
	gchar		*featured_key;  /* (owned) (nullable) */
	gboolean	 watching;

	/* What the sections show: placeholders until content_valid, then the
	 * models, changed by keyed diffs */
	gboolean	 content_valid;
	GsResultModel	*models[SECTION_LAST];  /* (owned) */
	GPtrArray	*shown_main_keys;  /* (owned) (nullable), the result's keys shown */
	GPtrArray	*shown_featured_keys;  /* (owned) (nullable) */
	GPtrArray	*carousel_keys;  /* (owned) (element-type GRefString) */
	GsSortKeys	*sort_keys;  /* (owned), of the keys of the main result shown */

	guint		 apply_id;
	gulong		 transition_id;
	guint		 watch_id;
	gulong		 committed_id;

	GtkWidget	*top_carousel;
	GtkWidget	*other_heading;
	GtkWidget	*other_apps_grid;
	GListStore	*other_apps_store;  /* (element-type GObject), the grid's placeholders */
	GtkWidget	*scrolledwindow_category;
	GtkWidget	*featured_flow_box;
	GtkWidget	*recently_updated_flow_box;
	GtkWidget	*web_apps_flow_box;
};

G_DEFINE_TYPE (GsCategoryPage, gs_category_page, GS_TYPE_PAGE)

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

static GObject *
model_item_cb (GRefString *key,
	       gpointer    user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (user_data);

	return G_OBJECT (gs_store_get_handle (self->store, key));
}

/* The object to show for the key of a handle, or of a placeholder */
static GsApp *
dup_app_for_item (GsCategoryPage *self,
		  GObject        *item)
{
	if (!GS_IS_APP_HANDLE (item))
		return NULL;
	return gs_store_dup_object (self->store, gs_app_handle_get_key (GS_APP_HANDLE (item)));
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
create_placeholder_cb (gpointer item,
		       gpointer user_data)
{
	return gs_summary_tile_new (NULL);
}

/* A tile of a flow box; a flow box is bound to a model, so its tiles stay
 * while their keys stay */
static GtkWidget *
new_tile (GsCategoryPage *self,
	  gpointer        item,
	  gboolean        release_date_tooltip)
{
	GtkWidget *tile = gs_summary_tile_new_for_handle (self->store, GS_APP_HANDLE (item),
							  release_date_tooltip);
	GsApp *app = gs_app_tile_get_app (GS_APP_TILE (tile));

	if (app != NULL)
		queue_icon_download (self, app);
	return tile;
}

static GtkWidget *
create_tile_cb (gpointer item,
		gpointer user_data)
{
	return new_tile (GS_CATEGORY_PAGE (user_data), item, FALSE);
}

/* Shows the latest release date of the app on hover */
static GtkWidget *
create_recent_tile_cb (gpointer item,
		       gpointer user_data)
{
	return new_tile (GS_CATEGORY_PAGE (user_data), item, TRUE);
}

/* Shows @n_placeholders loading tiles in @flow_box */
static void
bind_placeholders (GtkWidget *flow_box,
		   guint      n_placeholders)
{
	g_autoptr(GListStore) placeholders = g_list_store_new (G_TYPE_OBJECT);

	for (guint i = 0; i < n_placeholders; i++) {
		g_autoptr(GObject) placeholder = g_object_new (G_TYPE_OBJECT, NULL);

		g_list_store_append (placeholders, placeholder);
	}
	gtk_flow_box_bind_model (GTK_FLOW_BOX (flow_box), G_LIST_MODEL (placeholders),
				 create_placeholder_cb, NULL, NULL);
}

static GtkNoSelection *
get_grid_selection (GsCategoryPage *self)
{
	return GTK_NO_SELECTION (gtk_grid_view_get_model (GTK_GRID_VIEW (self->other_apps_grid)));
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

	gs_app_tile_set_store (GS_APP_TILE (tile), self->store);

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
	g_autoptr(GsApp) app = dup_app_for_item (self, gtk_list_item_get_item (item));
	GsAppTile *tile = GS_APP_TILE (gtk_list_item_get_child (item));

	/* Placeholders have no app, and show a loading tile */
	gtk_list_item_set_activatable (item, app != NULL);
	if (app == NULL) {
		gs_app_tile_set_app (tile, NULL);
		return;
	}

	queue_icon_download (self, app);
	gs_app_tile_set_app (tile, app);
}

static void
other_apps_activate_cb (GtkGridView    *grid,
                        guint           position,
                        GsCategoryPage *self)
{
	g_autoptr(GObject) item = g_list_model_get_item (G_LIST_MODEL (get_grid_selection (self)), position);
	g_autoptr(GsApp) app = dup_app_for_item (self, item);

	if (app == NULL)
		return;

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0, app);
}

/* Shows loading tiles where the apps of the category will be: a category
 * with featured apps likely has the featured and recent sections, others
 * only the grid */
static void
show_placeholders (GsCategoryPage *self)
{
	GsCategory *featured_subcat = gs_category_find_child (self->category, "featured");

	self->content_valid = FALSE;
	g_clear_pointer (&self->shown_main_keys, g_ptr_array_unref);
	g_clear_pointer (&self->shown_featured_keys, g_ptr_array_unref);
	g_ptr_array_set_size (self->carousel_keys, 0);

	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->top_carousel), NULL);
	gtk_widget_set_visible (self->web_apps_flow_box, FALSE);
	gtk_widget_set_visible (self->other_heading, FALSE);
	gtk_flow_box_bind_model (GTK_FLOW_BOX (self->web_apps_flow_box), NULL, NULL, NULL, NULL);
	g_list_store_remove_all (self->other_apps_store);
	gtk_no_selection_set_model (get_grid_selection (self), G_LIST_MODEL (self->other_apps_store));

	if (featured_subcat != NULL) {
		bind_placeholders (self->recently_updated_flow_box, GS_CATEGORY_MAX_RECENT_APPS);

		/* set up the placeholders as having the featured category is a good
		 * indicator that there will be featured apps */
		bind_placeholders (self->featured_flow_box, 6);
		gtk_widget_set_visible (self->top_carousel, TRUE);
		gtk_widget_set_visible (self->featured_flow_box, TRUE);
		gtk_widget_set_visible (self->recently_updated_flow_box, TRUE);
		gtk_widget_set_visible (self->other_apps_grid, FALSE);
	} else {
		for (guint i = 0; i < MIN (30, gs_category_get_size (self->subcategory)); i++) {
			g_autoptr(GObject) placeholder = g_object_new (G_TYPE_OBJECT, NULL);

			g_list_store_append (self->other_apps_store, placeholder);
		}
		gtk_flow_box_bind_model (GTK_FLOW_BOX (self->featured_flow_box), NULL, NULL, NULL, NULL);
		gtk_flow_box_bind_model (GTK_FLOW_BOX (self->recently_updated_flow_box), NULL, NULL, NULL, NULL);
		gtk_widget_set_visible (self->top_carousel, FALSE);
		gtk_widget_set_visible (self->featured_flow_box, FALSE);
		gtk_widget_set_visible (self->recently_updated_flow_box, FALSE);
		gtk_widget_set_visible (self->other_apps_grid, TRUE);
	}

	/* the models are not bound, so emptying them costs nothing */
	for (guint i = 0; i < SECTION_LAST; i++)
		gs_result_model_set_keys (self->models[i], NULL, 0);
}

/* Shows the models in place of the placeholders */
static void
bind_models (GsCategoryPage *self)
{
	GS_UI_TRACE_EVENT ("tiles-replaced", "category");

	gtk_flow_box_bind_model (GTK_FLOW_BOX (self->featured_flow_box),
				 G_LIST_MODEL (self->models[SECTION_FEATURED]),
				 create_tile_cb, self, NULL);
	gtk_flow_box_bind_model (GTK_FLOW_BOX (self->recently_updated_flow_box),
				 G_LIST_MODEL (self->models[SECTION_RECENT]),
				 create_recent_tile_cb, self, NULL);
	gtk_flow_box_bind_model (GTK_FLOW_BOX (self->web_apps_flow_box),
				 G_LIST_MODEL (self->models[SECTION_WEB]),
				 create_tile_cb, self, NULL);
	gtk_no_selection_set_model (get_grid_selection (self), G_LIST_MODEL (self->models[SECTION_OTHER]));
	g_list_store_remove_all (self->other_apps_store);
	self->content_valid = TRUE;
}

/* Whether one of @icons is at least @size wide at @scale, as
 * gs_app_get_icon_for_size() looks for one: a cached file must exist, and
 * a themed icon of no width must be in the theme */
static gboolean
icons_have_size (GPtrArray    *icons,
		 GtkIconTheme *theme,
		 guint         size,
		 guint         scale)
{
	for (guint i = 0; icons != NULL && i < icons->len; i++) {
		GIcon *icon = g_ptr_array_index (icons, i);
		guint width = gs_icon_get_width (icon);

		if (width == 0 || width * gs_icon_get_scale (icon) < size * scale)
			continue;
		if (G_IS_FILE_ICON (icon) && !g_file_query_exists (g_file_icon_get_file (G_FILE_ICON (icon)), NULL))
			continue;
		return TRUE;
	}

	for (guint i = 0; icons != NULL && i < icons->len; i++) {
		GIcon *icon = g_ptr_array_index (icons, i);

		if (gs_icon_get_width (icon) == 0 && G_IS_THEMED_ICON (icon) &&
		    gtk_icon_theme_has_gicon (theme, icon))
			return TRUE;
	}

	return FALSE;
}

/* Whether the record has an icon for the carousel; read from the record's
 * icons, as the featured sections are chosen from records */
static gboolean
record_has_hi_res_icon (GsCategoryPage    *self,
			const GsAppRecord *record)
{
	GtkIconTheme *theme = gtk_icon_theme_get_for_display (gtk_widget_get_display (GTK_WIDGET (self)));
	guint scale = gtk_widget_get_scale_factor (GTK_WIDGET (self));

	/* This is the minimum icon size needed by `GsFeatureTile`; a smaller
	 * scale is tried as gs_app_get_icon_for_size() does. */
	if (icons_have_size (record->meta->icons, theme, 128, scale))
		return TRUE;
	return scale > 1 && icons_have_size (record->meta->icons, theme, 128, 1);
}

/* Whether @result has keys to show, or will have none: the view waits
 * while it loads for the first time */
static gboolean
result_is_settled (const GsResultSet *result)
{
	return result != NULL &&
	       (result->loaded || gs_result_set_get_status (result) == GS_RESULT_STATUS_FAILED);
}

/* The keys of @entries (element-type GsCategoryEntry), unowned */
static GPtrArray *
entry_keys (GPtrArray *entries)
{
	GPtrArray *keys = g_ptr_array_sized_new (entries->len);

	for (guint i = 0; i < entries->len; i++)
		g_ptr_array_add (keys, ((const GsCategoryEntry *) g_ptr_array_index (entries, i))->key);
	return keys;
}

static void
set_section_keys (GsCategoryPage *self,
		  Section         section,
		  GPtrArray      *entries)
{
	g_autoptr(GPtrArray) keys = entry_keys (entries);

	gs_result_model_set_keys (self->models[section], (GRefString **) keys->pdata, keys->len);
}

/* The carousel takes a list of objects: it is set again only when its keys
 * changed, and takes the keys' objects then. */
static void
set_carousel (GsCategoryPage *self,
	      GPtrArray      *entries)
{
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GPtrArray) keys = entry_keys (entries);

	if (self->content_valid &&
	    gs_keys_equal ((GRefString **) keys->pdata, keys->len,
			   (GRefString **) self->carousel_keys->pdata, self->carousel_keys->len))
		return;

	g_ptr_array_set_size (self->carousel_keys, 0);
	for (guint i = 0; i < entries->len; i++) {
		const GsCategoryEntry *entry = g_ptr_array_index (entries, i);
		g_autoptr(GsApp) app = gs_store_dup_object (self->store, entry->key);

		g_ptr_array_add (self->carousel_keys, g_ref_string_acquire (entry->key));
		if (app != NULL)
			gs_app_list_add (list, app);
	}
	gtk_widget_set_visible (self->top_carousel, entries->len > 0);
	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->top_carousel), list);
}

/* Whether @keys are @shown, in the same order; keys are interned */
static gboolean
same_keys (GPtrArray *shown,
	   GPtrArray *keys)
{
	if (shown == NULL || keys == NULL)
		return shown == keys;
	return gs_keys_equal ((GRefString **) shown->pdata, shown->len,
			      (GRefString **) keys->pdata, keys->len);
}

static void
replace_keys (GPtrArray **shown,
	      GPtrArray  *keys)
{
	g_clear_pointer (shown, g_ptr_array_unref);
	if (keys != NULL)
		*shown = g_ptr_array_ref (keys);
}

/* Shows the result sets of the category (ARCHITECTURE.md, 9.5): once both
 * have keys, the apps are split into the sections by category_buckets(),
 * and each section's model changes by a keyed diff, so the tiles of the
 * apps which stay are kept, with the scroll position. Placeholders are
 * shown until then; a load which returns the same keys changes nothing. */
static void
gs_category_page_refresh (GsCategoryPage *self)
{
	const GsState *state;
	const GsResultSet *main_result;
	const GsResultSet *featured_result = NULL;
	GPtrArray *featured_keys = NULL;
	g_autoptr(GHashTable) featured_ids = NULL;
	g_autoptr(GArray) entries = NULL;
	g_autoptr(GHashTable) main_keys = NULL;
	GPtrArray *buckets[GS_CATEGORY_BUCKET_LAST];
	const GsCategoryEntry *all_entries;

	/* the first tiles wait until the page has slid in */
	if (self->main_key == NULL || self->apply_id != 0 || self->transition_id != 0)
		return;

	state = gs_store_get_state (self->store);
	main_result = gs_state_lookup_result (state, self->main_key);
	if (!result_is_settled (main_result))
		return;
	if (self->featured_key != NULL) {
		featured_result = gs_state_lookup_result (state, self->featured_key);
		if (!result_is_settled (featured_result))
			return;
		featured_keys = featured_result->keys;
	}
	if (self->content_valid &&
	    same_keys (self->shown_main_keys, main_result->keys) &&
	    same_keys (self->shown_featured_keys, featured_keys))
		return;
	replace_keys (&self->shown_main_keys, main_result->keys);
	replace_keys (&self->shown_featured_keys, featured_keys);

	/* The featured apps are matched by ID: the featured subcategory
	 * lists them from a separate AppStream file
	 * (org.gnome.Software.Featured.xml), whose apps need not have the
	 * keys of the category's */
	featured_ids = g_hash_table_new (g_direct_hash, g_direct_equal);
	for (guint i = 0; featured_keys != NULL && i < featured_keys->len; i++) {
		const GsAppRecord *record = gs_state_lookup_record (state, g_ptr_array_index (featured_keys, i));

		/* the IDs are interned */
		if (record != NULL && record->meta->id != NULL)
			g_hash_table_add (featured_ids, record->meta->id);
	}

	/* the sections are chosen from the records (ARCHITECTURE.md, 7.1);
	 * the names are collated once per name (6.5) */
	main_keys = g_hash_table_new (g_direct_hash, g_direct_equal);
	entries = g_array_sized_new (FALSE, TRUE, sizeof (GsCategoryEntry), main_result->keys->len);
	for (guint i = 0; i < main_result->keys->len; i++) {
		GRefString *key = g_ptr_array_index (main_result->keys, i);
		const GsAppRecord *record = gs_state_lookup_record (state, key);
		GsCategoryEntry entry = { 0 };

		if (record == NULL)
			continue;
		g_hash_table_add (main_keys, key);
		entry.key = key;
		entry.sort_key = gs_sort_keys_lookup (self->sort_keys, record);
		entry.release_date = record->meta->release_date;
		entry.web_app = record->kind == AS_COMPONENT_KIND_WEB_APP;
		entry.featured = record->meta->id != NULL &&
				 g_hash_table_contains (featured_ids, record->meta->id);
		/* looking for the icon checks files, so only do it when needed */
		entry.hi_res = entry.featured && record_has_hi_res_icon (self, record);
		g_array_append_val (entries, entry);
	}
	gs_sort_keys_prune (self->sort_keys, main_keys);

	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		buckets[i] = g_ptr_array_new ();
	all_entries = (const GsCategoryEntry *) (gpointer) entries->data;
	gs_category_buckets (all_entries, entries->len,
			     g_get_real_time () / G_USEC_PER_SEC, buckets);
	g_debug ("[%s] Carousel apps: %u, Featured apps: %u, Recent apps: %u, "
		 "Web apps: %u, Other apps: %u, Total apps: %u",
		 gs_category_get_name (self->category),
		 buckets[GS_CATEGORY_BUCKET_CAROUSEL]->len, buckets[GS_CATEGORY_BUCKET_FEATURED]->len,
		 buckets[GS_CATEGORY_BUCKET_RECENT]->len, buckets[GS_CATEGORY_BUCKET_WEB]->len,
		 buckets[GS_CATEGORY_BUCKET_OTHER]->len, entries->len);

	set_section_keys (self, SECTION_FEATURED, buckets[GS_CATEGORY_BUCKET_FEATURED]);
	set_section_keys (self, SECTION_RECENT, buckets[GS_CATEGORY_BUCKET_RECENT]);
	set_section_keys (self, SECTION_WEB, buckets[GS_CATEGORY_BUCKET_WEB]);
	set_section_keys (self, SECTION_OTHER, buckets[GS_CATEGORY_BUCKET_OTHER]);
	set_carousel (self, buckets[GS_CATEGORY_BUCKET_CAROUSEL]);
	if (!self->content_valid)
		bind_models (self);

	/* Show each of the sections only if they have apps. */
	gtk_widget_set_visible (self->featured_flow_box, buckets[GS_CATEGORY_BUCKET_FEATURED]->len > 0);
	gtk_widget_set_visible (self->recently_updated_flow_box, buckets[GS_CATEGORY_BUCKET_RECENT]->len > 0);
	gtk_widget_set_visible (self->web_apps_flow_box, buckets[GS_CATEGORY_BUCKET_WEB]->len > 0);
	gtk_widget_set_visible (self->other_apps_grid, buckets[GS_CATEGORY_BUCKET_OTHER]->len > 0);

	/* Don't show "Other Software" heading if it's the only heading  */
	gtk_widget_set_visible (self->other_heading, gtk_widget_get_visible (self->other_apps_grid) && (
				gtk_widget_get_visible (self->featured_flow_box) ||
				gtk_widget_get_visible (self->recently_updated_flow_box) ||
				gtk_widget_get_visible (self->web_apps_flow_box)));

	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		g_ptr_array_unref (buckets[i]);
}

static void
transition_running_cb (GObject    *shell,
		       GParamSpec *pspec,
		       gpointer    user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (user_data);

	if (gs_shell_get_transition_running (GS_SHELL (shell)))
		return;

	g_clear_signal_handler (&self->transition_id, shell);
	gs_category_page_refresh (self);
}

static gboolean
apply_cb (gpointer user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (user_data);

	self->apply_id = 0;

	/* adding the tiles takes a moment, so wait until the page has slid in
	 * rather than making the animation stutter */
	if (self->shell != NULL && gs_shell_get_transition_running (self->shell)) {
		self->transition_id = g_signal_connect (self->shell, "notify::transition-running",
							G_CALLBACK (transition_running_cb), self);
		return G_SOURCE_REMOVE;
	}

	gs_category_page_refresh (self);
	return G_SOURCE_REMOVE;
}

/* Builds the queries of @subcategory of @category: its apps, and the
 * featured apps of @category.
 *
 * The list of featured apps has to be loaded separately (we can’t just
 * query each app for its featured status) since it’s provided by a
 * separate appstream file (org.gnome.Software.Featured.xml) and hence
 * produces separate `GsApp` instances with stub data. In particular, they
 * don’t have enough category data to match the main category query.
 *
 * The featured subcategory does not exist for the special ‘addons’
 * category; @out_featured is then %NULL. */
static void
build_queries (GsCategoryPage  *self,
	       GsCategory      *category,
	       GsCategory      *subcategory,
	       GsAppQuery     **out_main,
	       GsAppQuery     **out_featured)
{
	GsCategory *featured_subcat = gs_category_find_child (category, "featured");

	*out_featured = NULL;
	if (featured_subcat != NULL)
		*out_featured = gs_app_query_new ("category", featured_subcat,
						  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_KUDOS,
						  "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
						  "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
						  NULL);

	*out_main = gs_app_query_new ("category", subcategory,
				      "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
							      GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING |
							      GS_PLUGIN_REFINE_REQUIRE_FLAGS_KUDOS,
				      "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
						      GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
				      "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
				      "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
				      NULL);
}

/* The page watches the queries of its category while it is shown, so the
 * store loads them when they are out of date (ARCHITECTURE.md, 9.5); while
 * another page is shown, their keys stay and nothing loads them. */
static void
watch_queries (GsCategoryPage *self)
{
	g_clear_handle_id (&self->watch_id, g_source_remove);

	if (self->watching || self->main_query == NULL || !gs_page_is_active (GS_PAGE (self)))
		return;

	g_free (gs_store_watch_query (self->store, self->main_query, GS_PLUGIN_LIST_APPS_FLAGS_NONE,
				      NULL, NULL, GS_QUERY_PRIORITY_FOCUS));
	if (self->featured_query != NULL)
		g_free (gs_store_watch_query (self->store, self->featured_query, GS_PLUGIN_LIST_APPS_FLAGS_NONE,
					      NULL, NULL, GS_QUERY_PRIORITY_FOCUS));
	self->watching = TRUE;
}

static void
unwatch_queries (GsCategoryPage *self)
{
	if (!self->watching)
		return;

	gs_store_unwatch_query (self->store, self->main_key, GS_QUERY_PRIORITY_FOCUS);
	if (self->featured_key != NULL)
		gs_store_unwatch_query (self->store, self->featured_key, GS_QUERY_PRIORITY_FOCUS);
	self->watching = FALSE;
}

/* Points the page at the result sets of its category under the current
 * filters. Returns whether they changed. */
static gboolean
update_queries (GsCategoryPage *self)
{
	g_autoptr(GsAppQuery) main_query = NULL;
	g_autoptr(GsAppQuery) featured_query = NULL;
	g_autofree gchar *main_key = NULL;
	g_autofree gchar *featured_key = NULL;
	gboolean was_watching = self->watching;

	if (self->subcategory != NULL) {
		build_queries (self, self->category, self->subcategory, &main_query, &featured_query);
		main_key = gs_app_query_dup_key (main_query);
		if (featured_query != NULL)
			featured_key = gs_app_query_dup_key (featured_query);
	}
	if (g_strcmp0 (main_key, self->main_key) == 0 &&
	    g_strcmp0 (featured_key, self->featured_key) == 0)
		return FALSE;

	unwatch_queries (self);
	g_set_object (&self->main_query, main_query);
	g_set_object (&self->featured_query, featured_query);
	g_free (self->main_key);
	self->main_key = g_steal_pointer (&main_key);
	g_free (self->featured_key);
	self->featured_key = g_steal_pointer (&featured_key);
	if (was_watching)
		watch_queries (self);
	return TRUE;
}

static void
store_committed_cb (GsStore        *store,
		    GsCommit       *commit,
		    GsCategoryPage *self)
{
	if (gs_changeset_has_query (commit->changes, self->main_key) ||
	    gs_changeset_has_query (commit->changes, self->featured_key))
		gs_category_page_refresh (self);
}

/* The filters are part of the queries: the page shows the result sets of
 * the new ones, and keeps its tiles until they have keys */
static void
settings_changed_cb (GSettings      *settings,
		     const gchar    *key,
		     GsCategoryPage *self)
{
	if (!g_str_equal (key, "show-only-free-apps") &&
	    !g_str_equal (key, "show-only-verified-apps"))
		return;
	if (update_queries (self))
		gs_category_page_refresh (self);
}

static void
prefetch_query (GsCategoryPage *self,
		GsAppQuery     *query)
{
	g_autofree gchar *key = gs_store_watch_query (self->store, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE,
						      NULL, NULL, GS_QUERY_PRIORITY_BACKGROUND);

	gs_store_unwatch_query (self->store, key, GS_QUERY_PRIORITY_BACKGROUND);
}

/**
 * gs_category_page_prefetch:
 * @self: a #GsCategoryPage
 *
 * Load the apps of all categories in the background, so that they can be shown
 * without waiting for them. The store loads them one after another, and keeps
 * only their keys, not a record of every app (ARCHITECTURE.md, 11.1).
 */
void
gs_category_page_prefetch (GsCategoryPage *self)
{
	GsCategoryManager *manager;
	GsCategory * const *categories;
	gsize n_categories;

	g_return_if_fail (GS_IS_CATEGORY_PAGE (self));

	if (self->store == NULL)
		return;

	manager = gs_plugin_loader_get_category_manager (self->plugin_loader);
	categories = gs_category_manager_get_categories (manager, &n_categories);

	for (gsize i = 0; i < n_categories; i++) {
		GsCategory *subcategory = gs_category_find_child (categories[i], "all");
		g_autoptr(GsAppQuery) main_query = NULL;
		g_autoptr(GsAppQuery) featured_query = NULL;

		if (subcategory == NULL)
			continue;

		build_queries (self, categories[i], subcategory, &main_query, &featured_query);
		prefetch_query (self, main_query);
		if (featured_query != NULL)
			prefetch_query (self, featured_query);
	}
}

static gboolean
watch_cb (gpointer user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (user_data);

	self->watch_id = 0;
	watch_queries (self);
	return G_SOURCE_REMOVE;
}

static void
gs_category_page_switch_to (GsPage *page)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (page);

	/* the shell sets the category right after the switch: watch then,
	 * not the queries of the category shown before */
	if (self->watch_id == 0)
		self->watch_id = g_idle_add (watch_cb, self);
}

static void
gs_category_page_switch_from (GsPage *page)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (page);

	g_clear_handle_id (&self->watch_id, g_source_remove);
	unwatch_queries (self);
}

void
gs_category_page_set_category (GsCategoryPage *self, GsCategory *category)
{
	GsCategory *all_subcat = NULL;

	/* this means we've come from the app-view -> back */
	if (self->category == category) {
		watch_queries (self);
		return;
	}

	/* set the category */
	all_subcat = gs_category_find_child (category, "all");

	g_set_object (&self->category, category);
	g_set_object (&self->subcategory, all_subcat);
	update_queries (self);

	/* show the apps from it */
	if (all_subcat != NULL) {
		GtkAdjustment *adj = NULL;

		/* scroll the list of apps to the beginning, otherwise it will show
		 * with the previous scroll value, for the previous category */
		adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_category));
		gtk_adjustment_set_value (adj, gtk_adjustment_get_lower (adj));

		g_debug ("showing %s/%s",
			 gs_category_get_id (self->category),
			 gs_category_get_id (self->subcategory));
		GS_UI_TRACE_EVENT ("load-start", "category");

		show_placeholders (self);
		watch_queries (self);

		/* Show the page with the placeholders first, and add the
		 * tiles once it is shown, so opening it responds straight
		 * away. */
		if (self->shell != NULL)
			g_clear_signal_handler (&self->transition_id, self->shell);
		if (self->apply_id == 0)
			self->apply_id = g_idle_add (apply_cb, self);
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

	for (guint i = 0; i < SECTION_LAST; i++)
		self->models[i] = gs_result_model_new (GS_TYPE_APP_HANDLE, model_item_cb, self, NULL);
	self->carousel_keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	self->sort_keys = gs_sort_keys_new ();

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

	g_clear_handle_id (&self->apply_id, g_source_remove);
	g_clear_handle_id (&self->watch_id, g_source_remove);
	if (self->shell != NULL)
		g_clear_signal_handler (&self->transition_id, self->shell);
	if (self->store != NULL) {
		unwatch_queries (self);
		g_clear_signal_handler (&self->committed_id, self->store);
	}
	if (self->settings != NULL)
		g_signal_handlers_disconnect_by_func (self->settings, settings_changed_cb, self);

	g_clear_object (&self->category);
	g_clear_object (&self->subcategory);
	g_clear_object (&self->main_query);
	g_clear_object (&self->featured_query);
	g_clear_pointer (&self->main_key, g_free);
	g_clear_pointer (&self->featured_key, g_free);
	g_clear_pointer (&self->shown_main_keys, g_ptr_array_unref);
	g_clear_pointer (&self->shown_featured_keys, g_ptr_array_unref);
	g_clear_object (&self->settings);

	G_OBJECT_CLASS (gs_category_page_parent_class)->dispose (object);
}

/* The flow boxes and the grid, disposed with the page, may ask the models
 * for items until then */
static void
gs_category_page_finalize (GObject *object)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (object);

	for (guint i = 0; i < SECTION_LAST; i++)
		g_object_unref (self->models[i]);
	g_ptr_array_unref (self->carousel_keys);
	gs_sort_keys_free (self->sort_keys);
	g_clear_object (&self->store);
	g_clear_object (&self->plugin_loader);

	G_OBJECT_CLASS (gs_category_page_parent_class)->finalize (object);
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
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	self->shell = shell;
	self->committed_id = g_signal_connect (self->store, "committed",
					       G_CALLBACK (store_committed_cb), self);
	self->settings = g_settings_new ("org.gnome.software");
	g_signal_connect (self->settings, "changed",
			  G_CALLBACK (settings_changed_cb), self);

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
	object_class->finalize = gs_category_page_finalize;

	page_class->switch_to = gs_category_page_switch_to;
	page_class->switch_from = gs_category_page_switch_from;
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
	GHashTable	*ids;  /* (element-type utf8 utf8) (owned) */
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
	if (gs_app_get_id (app) != NULL)
		g_hash_table_add (count->ids, g_strdup (gs_app_get_id (app)));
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
	g_autoptr(GHashTable) ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	TileCount count = { 0, 0, ids };
	/* the grid shows the model under its selection */
	GListModel *model = gtk_no_selection_get_model (get_grid_selection (self));
	g_autoptr(GsApp) first = NULL;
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
			g_autoptr(GsApp) app = NULL;

			/* no handle is made for the keys the grid does not show */
			if (GS_IS_RESULT_MODEL (model))
				app = gs_store_dup_object (self->store, gs_result_model_get_key (GS_RESULT_MODEL (model), i));
			count_app (&count, app);
			if (i == 0)
				first = g_steal_pointer (&app);
		}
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
	json_builder_add_string_value (builder, (first != NULL) ? gs_app_get_id (first) : NULL);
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
 * shows; the store holds it */
GsApp *
gs_category_page_find_app_ui (GsCategoryPage *self,
                              const gchar    *id)
{
	GsResultModel *model = self->models[SECTION_OTHER];

	for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (model)); i++) {
		g_autoptr(GsApp) app = gs_store_dup_object (self->store, gs_result_model_get_key (model, i));

		if (app != NULL && g_strcmp0 (gs_app_get_id (app), id) == 0)
			return app;
	}

	return NULL;
}
#endif  /* ENABLE_UI_TRACE */
