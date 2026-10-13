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
#include "gs-query-view.h"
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
	GsCategory	*category;
	GsCategory	*subcategory;

	/* The result sets of the shown category (ARCHITECTURE.md, 9.5): its
	 * apps, and its featured subcategory's, which may not exist; watched
	 * while the page is shown */
	GsQueryView	*main_view;  /* (owned) (nullable) until setup */
	GsQueryView	*featured_view;  /* (owned) (nullable) until setup */

	/* What the sections show: the keys category_buckets() put in each
	 * section and in the carousel, once content_valid. Opening a category
	 * shows placeholders, and the fill replaces them section by section
	 * while the page slides in, adding a few rows of tiles a frame to each model
	 * (fill_id); once filled, the models change by keyed diffs at once. */
	gboolean	 content_valid;
	gboolean	 filled;
	GsResultModel	*models[SECTION_LAST];  /* (owned) */
	GPtrArray	*target_keys[SECTION_LAST];  /* (owned) (element-type GRefString) */
	GPtrArray	*target_carousel;  /* (owned) (element-type GRefString) */
	guint		 bound_sections;  /* bit per Section, showing its model */
	gboolean	 carousel_bound;
	GPtrArray	*shown_main_keys;  /* (owned) (nullable), the result's keys shown */
	GPtrArray	*shown_featured_keys;  /* (owned) (nullable) */
	GPtrArray	*carousel_keys;  /* (owned) (element-type GRefString) */
	GsSortKeys	*sort_keys;  /* (owned), of the keys of the main result shown */

	/* The fill's tick callback, and what it learns of the cost of a tile:
	 * a flow box makes its tiles as its model grows, the grid makes them
	 * when it is laid out, for the keys it shows */
	guint		 fill_id;
	gint64		 tile_usec;
	guint		 grid_added;  /* keys added to the grid by the last fill */
	guint		 grid_binds;  /* tiles the grid bound since then */
	gint64		 grid_usec;  /* the time making and binding them took */

	/* The fill shows the tiles of a section in groups of whole rows, so
	 * that they appear together rather than one after another: the tiles
	 * a row of each section had when it was last laid out, whether the
	 * current frame added tiles already, and the group waiting for the
	 * icons of its apps, and since when */
	guint		 columns[SECTION_LAST];
	gboolean	 frame_used;
	Section		 icon_wait_section;
	guint		 icon_wait_start;
	guint		 icon_wait_end;
	gint64		 icon_wait_usec;  /* 0 if no group waits */

	guint		 watch_id;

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

/* The time the fill spends adding tiles in a frame, and what a tile is
 * taken to cost until one was measured */
#define FILL_BUDGET_USEC	4000
#define FILL_TILE_USEC		250

/* The rows of tiles the fill shows at a time, the tiles in a row until a
 * row was laid out (the clamp leaves room for three), and how long a group
 * waits for the icons of its apps before it is shown without them */
#define FILL_GROUP_ROWS		2
#define FILL_COLUMNS		3
#define FILL_ICON_WAIT_USEC	(150 * 1000)

typedef enum {
	PROP_CATEGORY = 1,
	/* Override properties: */
	PROP_TITLE,
	PROP_VADJUSTMENT,
} GsCategoryPageProperty;

static GParamSpec *obj_props[PROP_CATEGORY + 1] = { NULL, };

typedef enum {
	SIGNAL_APP_CLICKED,
} GsCategoryPageSignal;

static guint obj_signals[SIGNAL_APP_CLICKED + 1] = { 0, };

static void
app_activated_cb (GsCategoryPage *self, GsAppTile *tile)
{
	GRefString *key = gs_app_tile_get_key (tile);

	if (key == NULL)
		return;

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0, key);
}

static void
top_carousel_app_clicked_cb (GsFeaturedCarousel *carousel,
                             const gchar        *key,
                             gpointer            user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (user_data);

	if (key == NULL)
		return;

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0, key);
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

/* Asks for the icon of @app when its tile is shown; the page's query only
 * asks for the icons' metadata (gs_category_page_new_main_query()), so the
 * icons downloaded are the ones on screen, and they come first. */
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
	gint64 start = g_get_monotonic_time ();
	GtkWidget *tile = gs_summary_tile_new (NULL);

	gs_app_tile_set_store (GS_APP_TILE (tile), self->store);

	/* The grid cell takes the focus and activates the tile. The tile is a
	 * GtkFlowBoxChild, which can take the focus only in a flow box. */
	gtk_widget_set_focusable (tile, FALSE);
	gtk_list_item_set_selectable (item, FALSE);
	gtk_list_item_set_child (item, tile);

	if (self->fill_id != 0)
		self->grid_usec += g_get_monotonic_time () - start;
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
	gint64 start = g_get_monotonic_time ();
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

	if (self->fill_id != 0) {
		self->grid_binds++;
		self->grid_usec += g_get_monotonic_time () - start;
	}
}

static void
other_apps_activate_cb (GtkGridView    *grid,
                        guint           position,
                        GsCategoryPage *self)
{
	g_autoptr(GObject) item = g_list_model_get_item (G_LIST_MODEL (get_grid_selection (self)), position);

	/* a placeholder has no key */
	if (!GS_IS_APP_HANDLE (item))
		return;

	g_signal_emit (self, obj_signals[SIGNAL_APP_CLICKED], 0,
		       gs_app_handle_get_key (GS_APP_HANDLE (item)));
}

static void
stop_fill (GsCategoryPage *self)
{
	self->icon_wait_usec = 0;
	if (self->fill_id == 0)
		return;
	gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->fill_id);
	self->fill_id = 0;
}

/* Shows loading tiles where the apps of the category will be: a category
 * with featured apps likely has the featured and recent sections, others
 * only the grid */
static void
show_placeholders (GsCategoryPage *self)
{
	GsCategory *featured_subcat = gs_category_find_child (self->category, "featured");

	stop_fill (self);
	self->content_valid = FALSE;
	self->filled = FALSE;
	self->bound_sections = 0;
	self->carousel_bound = FALSE;
	for (guint i = 0; i < SECTION_LAST; i++)
		g_ptr_array_set_size (self->target_keys[i], 0);
	g_ptr_array_set_size (self->target_carousel, 0);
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

/* Shows each section bound to its model only if it has apps; the others
 * keep their placeholders */
static void
update_visibility (GsCategoryPage *self)
{
	GtkWidget *widgets[SECTION_LAST] = {
		self->featured_flow_box,
		self->recently_updated_flow_box,
		self->web_apps_flow_box,
		self->other_apps_grid,
	};

	for (guint i = 0; i < SECTION_LAST; i++) {
		if (self->bound_sections & (1u << i))
			gtk_widget_set_visible (widgets[i], self->target_keys[i]->len > 0);
	}

	/* Don't show "Other Software" heading if it's the only heading  */
	gtk_widget_set_visible (self->other_heading, gtk_widget_get_visible (self->other_apps_grid) && (
				gtk_widget_get_visible (self->featured_flow_box) ||
				gtk_widget_get_visible (self->recently_updated_flow_box) ||
				gtk_widget_get_visible (self->web_apps_flow_box)));
}

/* Shows the model of @section in place of its placeholders; the
 * placeholders count as replaced when the first section is bound */
static void
bind_section (GsCategoryPage *self,
	      Section         section)
{
	if (self->bound_sections == 0)
		GS_UI_TRACE_EVENT ("tiles-replaced", "category");
	self->bound_sections |= 1u << section;

	switch (section) {
	case SECTION_FEATURED:
		gtk_flow_box_bind_model (GTK_FLOW_BOX (self->featured_flow_box),
					 G_LIST_MODEL (self->models[SECTION_FEATURED]),
					 create_tile_cb, self, NULL);
		break;
	case SECTION_RECENT:
		gtk_flow_box_bind_model (GTK_FLOW_BOX (self->recently_updated_flow_box),
					 G_LIST_MODEL (self->models[SECTION_RECENT]),
					 create_recent_tile_cb, self, NULL);
		break;
	case SECTION_WEB:
		gtk_flow_box_bind_model (GTK_FLOW_BOX (self->web_apps_flow_box),
					 G_LIST_MODEL (self->models[SECTION_WEB]),
					 create_tile_cb, self, NULL);
		break;
	case SECTION_OTHER:
		gtk_no_selection_set_model (get_grid_selection (self), G_LIST_MODEL (self->models[SECTION_OTHER]));
		g_list_store_remove_all (self->other_apps_store);
		self->grid_added = 0;
		self->grid_binds = 0;
		self->grid_usec = 0;
		break;
	case SECTION_LAST:
	default:
		g_assert_not_reached ();
	}

	update_visibility (self);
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
 * while it loads for the first time, as the sections are chosen from
 * records. */
static gboolean
result_is_settled (const GsResultSet *result)
{
	return result != NULL &&
	       (result->loaded ||
		gs_result_set_get_status (result) == GS_RESULT_STATUS_FAILED);
}

/* Sets @target (element-type GRefString) to the keys of @entries
 * (element-type GsCategoryEntry) */
static void
set_target (GPtrArray *target,
	    GPtrArray *entries)
{
	g_ptr_array_set_size (target, 0);
	for (guint i = 0; i < entries->len; i++)
		g_ptr_array_add (target, g_ref_string_acquire (((const GsCategoryEntry *) g_ptr_array_index (entries, i))->key));
}

/* The carousel is set again only when its keys changed; its tiles read the
 * keys' handles. */
static void
set_carousel (GsCategoryPage *self)
{
	GPtrArray *keys = self->target_carousel;

	if (self->carousel_bound &&
	    gs_keys_equal ((GRefString **) keys->pdata, keys->len,
			   (GRefString **) self->carousel_keys->pdata, self->carousel_keys->len))
		return;

	self->carousel_bound = TRUE;
	g_ptr_array_set_size (self->carousel_keys, 0);
	for (guint i = 0; i < keys->len; i++)
		g_ptr_array_add (self->carousel_keys, g_ref_string_acquire (g_ptr_array_index (keys, i)));
	gtk_widget_set_visible (self->top_carousel, keys->len > 0);
	gs_featured_carousel_set_keys (GS_FEATURED_CAROUSEL (self->top_carousel), self->store,
				       (GRefString **) keys->pdata, keys->len);

	/* the carousel shows its apps' icons too */
	for (guint i = 0; i < keys->len; i++) {
		g_autoptr(GsApp) app = gs_store_dup_object (self->store, g_ptr_array_index (keys, i));

		if (app != NULL)
			queue_icon_download (self, app);
	}
}

static GtkWidget *
section_widget (GsCategoryPage *self,
		Section         section)
{
	switch (section) {
	case SECTION_FEATURED:
		return self->featured_flow_box;
	case SECTION_RECENT:
		return self->recently_updated_flow_box;
	case SECTION_WEB:
		return self->web_apps_flow_box;
	case SECTION_OTHER:
		return self->other_apps_grid;
	case SECTION_LAST:
	default:
		g_assert_not_reached ();
	}
}

/* The tiles in the top row of @section as it was last laid out, its
 * placeholders' before its model is bound. All of its tiles may fit in the
 * row, so a row holding all of them only tells that a row has room for at
 * least as many. Returns what the section had last, or a guess until one
 * of its rows was laid out. */
static guint
section_columns (GsCategoryPage *self,
		 Section         section)
{
	GtkWidget *widget = section_widget (self, section);
	gfloat top = G_MAXFLOAT;
	guint n_children = 0;
	guint n_top = 0;

	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		graphene_point_t point;

		if (!gtk_widget_should_layout (child) || gtk_widget_get_width (child) == 0)
			continue;
		if (!gtk_widget_compute_point (child, widget, &GRAPHENE_POINT_INIT (0, 0), &point))
			continue;

		n_children++;
		if (point.y < top - 0.5f) {
			top = point.y;
			n_top = 1;
		} else if (point.y <= top + 0.5f) {
			n_top++;
		}
	}

	if (n_top > 0 && (n_top < n_children || n_top > self->columns[section]))
		self->columns[section] = n_top;
	if (self->columns[section] > 0)
		return self->columns[section];
	return FILL_COLUMNS;
}

/* Whether the apps of the keys @start to @end of @section have their
 * icons, asking for those still missing. The group the fill shows next
 * (@may_wait) waits for them for a short while only, so that a slow
 * download never holds it back; the others are shown with it only if
 * their icons are there. */
static gboolean
group_icons_ready (GsCategoryPage *self,
		   Section         section,
		   guint           start,
		   guint           end,
		   gboolean        may_wait)
{
	GPtrArray *keys = self->target_keys[section];
	gboolean ready = TRUE;
	gint64 now;

	for (guint i = start; i < end; i++) {
		g_autoptr(GsApp) app = gs_store_dup_object (self->store, g_ptr_array_index (keys, i));

		/* the tile of a key without an app shows as loading anyway */
		if (app == NULL)
			continue;
		queue_icon_download (self, app);
		if (gs_app_get_icons_state (app) != GS_APP_ICONS_STATE_AVAILABLE)
			ready = FALSE;
	}

	if (ready)
		return TRUE;
	if (!may_wait)
		return FALSE;

	now = g_get_monotonic_time ();
	if (self->icon_wait_usec == 0 || self->icon_wait_section != section ||
	    self->icon_wait_start != start || self->icon_wait_end != end) {
		self->icon_wait_section = section;
		self->icon_wait_start = start;
		self->icon_wait_end = end;
		self->icon_wait_usec = now;
	}
	return now - self->icon_wait_usec >= FILL_ICON_WAIT_USEC;
}

/* The number of keys of @section to show after @n_shown: whole groups of
 * FILL_GROUP_ROWS rows, each once its icons are there, as many as the
 * rest of the frame's budget pays for, and at least one a frame. A group
 * which follows a row left part full, as the section got wider, fills that
 * row first; only the last group of the section may end in a part row. */
static guint
reveal_end (GsCategoryPage *self,
	    Section         section,
	    guint           n_shown,
	    gint64          deadline)
{
	GPtrArray *keys = self->target_keys[section];
	guint columns = section_columns (self, section);
	guint n = n_shown;

	while (n < keys->len) {
		guint end = MIN (keys->len, (n / columns + FILL_GROUP_ROWS) * columns);
		gboolean first = !self->frame_used && n == n_shown;

		if (!first && g_get_monotonic_time () + (gint64) (end - n_shown) * self->tile_usec > deadline)
			break;
		if (!group_icons_ready (self, section, n, end, n == n_shown))
			break;
		n = end;
	}

	if (n > n_shown)
		self->icon_wait_usec = 0;
	return n;
}

/* Adds the tiles of the flow box of @section in groups of rows until
 * @deadline, timing them; returns whether all its keys are shown */
static gboolean
fill_flow_box (GsCategoryPage *self,
	       Section         section,
	       gint64          deadline)
{
	GsResultModel *model = self->models[section];
	GPtrArray *keys = self->target_keys[section];
	guint n_shown = g_list_model_get_n_items (G_LIST_MODEL (model));
	guint n_new;
	gint64 start;

	if (n_shown >= keys->len)
		return TRUE;

	n_new = reveal_end (self, section, n_shown, deadline);
	if (n_new == n_shown)
		return FALSE;

	start = g_get_monotonic_time ();
	gs_result_model_set_keys (model, (GRefString **) keys->pdata, n_new);
	self->tile_usec = MAX (1, (g_get_monotonic_time () - start) / (n_new - n_shown));
	self->frame_used = TRUE;
	return n_new >= keys->len;
}

/* Adds groups of rows of keys to the grid as the rest of the frame's
 * budget pays for their tiles: the grid makes them when it is laid out,
 * after this. Once it made tiles for only some of the keys added last, it
 * has the tiles it shows, and makes none for the keys past them, so the
 * rest is added at once. Returns whether all its keys are shown. */
static gboolean
fill_grid (GsCategoryPage *self,
	   gint64          deadline)
{
	GsResultModel *model = self->models[SECTION_OTHER];
	GPtrArray *keys = self->target_keys[SECTION_OTHER];
	guint n_shown = g_list_model_get_n_items (G_LIST_MODEL (model));
	guint n_new = keys->len;

	if (n_shown >= keys->len)
		return TRUE;

	if (self->grid_added == 0 || self->grid_binds >= self->grid_added) {
		if (self->grid_added > 0)
			self->tile_usec = MAX (1, self->grid_usec / self->grid_binds);
		n_new = reveal_end (self, SECTION_OTHER, n_shown, deadline);
		if (n_new == n_shown)
			return FALSE;
	}

	self->grid_added = n_new - n_shown;
	self->grid_binds = 0;
	self->grid_usec = 0;
	self->frame_used = TRUE;
	gs_result_model_set_keys (model, (GRefString **) keys->pdata, n_new);
	return n_new >= keys->len;
}

/* One frame of the fill: the carousel in a frame of its own, as its tiles
 * pick their colours from the icons, then the sections in the order they
 * are shown, so the first screenful comes first. A section keeps its
 * placeholders until the fill reaches it. Returns whether more is left. */
static gboolean
fill_step (GsCategoryPage *self,
	   gint64          deadline)
{
	if (!self->carousel_bound) {
		set_carousel (self);
		if (self->carousel_keys->len > 0)
			return TRUE;
	}

	for (guint i = 0; i < SECTION_LAST; i++) {
		gboolean done;

		if (!(self->bound_sections & (1u << i))) {
			/* don't swap placeholders for an empty box */
			if (self->target_keys[i]->len > 0 && g_get_monotonic_time () >= deadline)
				return TRUE;
			/* the placeholders show how many tiles fit in a row */
			section_columns (self, i);
			bind_section (self, i);
		}
		if (i == SECTION_OTHER)
			done = fill_grid (self, deadline);
		else
			done = fill_flow_box (self, i, deadline);
		if (!done)
			return TRUE;
	}

	return FALSE;
}

static gboolean
fill_tick_cb (GtkWidget     *widget,
	      GdkFrameClock *frame_clock,
	      gpointer       user_data)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (widget);

	self->frame_used = FALSE;
	if (fill_step (self, g_get_monotonic_time () + FILL_BUDGET_USEC))
		return G_SOURCE_CONTINUE;

	self->fill_id = 0;
	self->filled = TRUE;
	return G_SOURCE_REMOVE;
}

/* Fills the page while it is shown; the fill pauses while another page is
 * shown, and goes on when the page is shown again */
static void
start_fill (GsCategoryPage *self)
{
	if (self->fill_id != 0 || self->filled || !self->content_valid ||
	    !gs_page_is_active (GS_PAGE (self)))
		return;

	self->fill_id = gtk_widget_add_tick_callback (GTK_WIDGET (self), fill_tick_cb, NULL, NULL);
}

/* Shows the sections' keys: at once on a filled page, where each model
 * changes by a keyed diff, so the tiles of the apps which stay are kept,
 * with the scroll position; else the fill adds them. While it fills, each
 * model holds a prefix of its section's keys, of the new keys from now. */
static void
show_sections (GsCategoryPage *self)
{
	for (guint i = 0; i < SECTION_LAST; i++) {
		GPtrArray *keys = self->target_keys[i];
		guint n_keys = keys->len;

		if (!self->filled)
			n_keys = MIN (n_keys, g_list_model_get_n_items (G_LIST_MODEL (self->models[i])));
		gs_result_model_set_keys (self->models[i], (GRefString **) keys->pdata, n_keys);
	}
	if (self->filled || self->carousel_bound)
		set_carousel (self);
	update_visibility (self);
	start_fill (self);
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
 * straight away, also while the page slides in; show_sections() then
 * shows them. Placeholders are shown until then; a load which returns the
 * same keys changes nothing. */
static void
gs_category_page_refresh (GsCategoryPage *self)
{
	const GsState *state = gs_store_get_state (self->store);
	const GsResultSet *main_result;
	const GsResultSet *featured_result = NULL;
	GPtrArray *featured_keys = NULL;
	g_autoptr(GHashTable) featured_ids = NULL;
	g_autoptr(GArray) entries = NULL;
	g_autoptr(GHashTable) main_keys = NULL;
	GPtrArray *buckets[GS_CATEGORY_BUCKET_LAST];
	const GsCategoryEntry *all_entries;

	if (gs_query_view_get_key (self->main_view) == NULL)
		return;

	main_result = gs_query_view_get_result (self->main_view);
	if (!result_is_settled (main_result))
		return;
	if (gs_query_view_get_key (self->featured_view) != NULL) {
		featured_result = gs_query_view_get_result (self->featured_view);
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

	set_target (self->target_keys[SECTION_FEATURED], buckets[GS_CATEGORY_BUCKET_FEATURED]);
	set_target (self->target_keys[SECTION_RECENT], buckets[GS_CATEGORY_BUCKET_RECENT]);
	set_target (self->target_keys[SECTION_WEB], buckets[GS_CATEGORY_BUCKET_WEB]);
	set_target (self->target_keys[SECTION_OTHER], buckets[GS_CATEGORY_BUCKET_OTHER]);
	set_target (self->target_carousel, buckets[GS_CATEGORY_BUCKET_CAROUSEL]);
	self->content_valid = TRUE;
	show_sections (self);

	for (guint i = 0; i < GS_CATEGORY_BUCKET_LAST; i++)
		g_ptr_array_unref (buckets[i]);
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

	*out_main = gs_category_page_new_main_query (GS_PAGE (self), subcategory);
}

/**
 * gs_category_page_new_main_query:
 * @page: a page, whose query filters apply
 * @subcategory: the subcategory shown
 *
 * The query of the apps the category page shows for @subcategory, other
 * than the featured ones. The overview counts a category's apps with the
 * result set of this query, so the category is listed once.
 *
 * Returns: (transfer full): a new #GsAppQuery
 */
GsAppQuery *
gs_category_page_new_main_query (GsPage     *page,
				 GsCategory *subcategory)
{
	g_return_val_if_fail (GS_IS_PAGE (page), NULL);
	g_return_val_if_fail (GS_IS_CATEGORY (subcategory), NULL);

	/* the apps are shown as GsSummaryTile/GsFeatureTile (icon, name,
	 * summary only) or a bare record over a handle, neither of which
	 * reads a rating or a kudos anywhere on this page: RATING (ODRS)
	 * and KUDOS just cost every app in the category a refine for
	 * nothing shown.
	 *
	 * Only the icons' metadata: the page asks for the icons of the apps
	 * it shows, when their tiles are shown (queue_icon_download()).
	 * Asking for all of them here queued the icons of every app of the
	 * category, and of every category loaded in the background, ahead
	 * of the ones on screen. */
	return gs_app_query_new ("category", subcategory,
				 "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_METADATA,
				 "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
						 GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
				 "license-type", gs_page_get_query_license_type (page),
				 "developer-verified-type", gs_page_get_query_developer_verified_type (page),
				 NULL);
}

/* The page watches the queries of its category while it is shown, so the
 * store loads them when they are out of date (ARCHITECTURE.md, 9.5); while
 * another page is shown, their keys stay and nothing loads them. */
static void
watch_queries (GsCategoryPage *self)
{
	g_clear_handle_id (&self->watch_id, g_source_remove);

	if (!gs_page_is_active (GS_PAGE (self)))
		return;

	gs_query_view_set_active (self->main_view, TRUE);
	gs_query_view_set_active (self->featured_view, TRUE);
}

static void
unwatch_queries (GsCategoryPage *self)
{
	gs_query_view_set_active (self->main_view, FALSE);
	gs_query_view_set_active (self->featured_view, FALSE);
}

/* Points the page at the result sets of its category under the current
 * filters; the views watch the new queries before they unwatch the old
 * ones. Returns whether they changed. */
static gboolean
update_queries (GsCategoryPage *self)
{
	g_autoptr(GsAppQuery) main_query = NULL;
	g_autoptr(GsAppQuery) featured_query = NULL;
	gboolean changed;

	if (self->subcategory != NULL)
		build_queries (self, self->category, self->subcategory, &main_query, &featured_query);

	changed = gs_query_view_set_query (self->main_view, main_query,
					   GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	if (gs_query_view_set_query (self->featured_view, featured_query,
				     GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL))
		changed = TRUE;
	return changed;
}

static void
view_changed_cb (GsQueryView    *view,
		 GsCategoryPage *self)
{
	gs_category_page_refresh (self);
}

/* The filters are part of the queries: the page shows the result sets of
 * the new ones, and keeps its tiles until they have keys */
static void
gs_category_page_query_filters_changed (GsPage *page)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (page);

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
 * without waiting for them. The store loads them one after another, and
 * drops them while the window is closed (ARCHITECTURE.md, 11.1); the shell
 * prefetches them again when it is shown.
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

	/* coming back to a page left before it was filled */
	start_fill (self);
}

static void
gs_category_page_switch_from (GsPage *page)
{
	GsCategoryPage *self = GS_CATEGORY_PAGE (page);

	g_clear_handle_id (&self->watch_id, g_source_remove);
	unwatch_queries (self);
	stop_fill (self);
}

void
gs_category_page_set_category (GsCategoryPage *self, GsCategory *category)
{
	GsCategory *all_subcat = NULL;

	/* the same category, back from the details page, or opened again
	 * from the overview, where the shell scrolls the page up */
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

		/* The page slides in with the placeholders, and the fill
		 * replaces them while it does: the sections are chosen now
		 * if the records are there, else once they are posted. */
		gs_category_page_refresh (self);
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
	for (guint i = 0; i < SECTION_LAST; i++)
		self->target_keys[i] = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	self->target_carousel = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	self->tile_usec = FILL_TILE_USEC;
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
	case PROP_VADJUSTMENT:
		g_value_set_object (value, gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_category)));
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
	case PROP_VADJUSTMENT:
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

	stop_fill (self);
	g_clear_handle_id (&self->watch_id, g_source_remove);
	if (self->main_view != NULL) {
		g_signal_handlers_disconnect_by_func (self->main_view, view_changed_cb, self);
		g_signal_handlers_disconnect_by_func (self->featured_view, view_changed_cb, self);
	}
	g_clear_object (&self->main_view);
	g_clear_object (&self->featured_view);

	g_clear_object (&self->category);
	g_clear_object (&self->subcategory);
	g_clear_pointer (&self->shown_main_keys, g_ptr_array_unref);
	g_clear_pointer (&self->shown_featured_keys, g_ptr_array_unref);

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
	for (guint i = 0; i < SECTION_LAST; i++)
		g_ptr_array_unref (self->target_keys[i]);
	g_ptr_array_unref (self->target_carousel);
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
	self->main_view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_FOCUS);
	self->featured_view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_FOCUS);
	g_signal_connect (self->main_view, "changed", G_CALLBACK (view_changed_cb), self);
	g_signal_connect (self->featured_view, "changed", G_CALLBACK (view_changed_cb), self);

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
	page_class->query_filters_changed = gs_category_page_query_filters_changed;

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
	g_object_class_override_property (object_class, PROP_VADJUSTMENT, "vadjustment");

	/**
	 * GsCategoryPage::app-clicked:
	 * @key: the key of the app which was clicked on
	 *
	 * Emitted when one of the app tiles is clicked. Typically the caller
	 * should display the details of the given app in the callback, with
	 * gs_shell_show_key().
	 *
	 * Since: 41
	 */
	obj_signals[SIGNAL_APP_CLICKED] =
		g_signal_new ("app-clicked",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__STRING,
			      G_TYPE_NONE, 1, G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE);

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
	guint n_visible, n_icons_pending;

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

	gs_ui_trace_count_visible_tiles (self->scrolledwindow_category, &n_visible, &n_icons_pending);
	json_builder_set_member_name (builder, "visible");
	json_builder_add_int_value (builder, n_visible);
	json_builder_set_member_name (builder, "icons_pending");
	json_builder_add_int_value (builder, n_icons_pending);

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

/* Moves the focus to the first tile of the grid, as Tab does */
gboolean
gs_category_page_focus_ui (GsCategoryPage *self)
{
	return gtk_widget_child_focus (self->other_apps_grid, GTK_DIR_TAB_FORWARD);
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
