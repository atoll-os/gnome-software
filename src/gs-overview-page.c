/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <math.h>

#include "gs-shell.h"
#include "gs-overview-page.h"
#include "gs-app-list-private.h"
#include "gs-plugin-job-private.h"
#include "gs-featured-carousel.h"
#include "gs-category-tile.h"
#include "gs-common.h"
#include "gs-result-model.h"
#include "gs-store.h"
#include "gs-summary-tile.h"
#include "gs-feature-tile.h"
#include "gs-ui-trace.h"

/* Chosen as it has 2 and 3 as factors, so will form an even 2-column and
 * 3-column layout. */
#define N_TILES 12

/* Even when asking for N_TILES apps, the curated apps can be less than N_TILES */
#define MIN_CURATED_APPS 6

/* Show all apps in the overview page when there are less than these apps */
#define MIN_CATEGORIES_APPS 100

/* The sections which show the result of a query */
typedef enum {
	SECTION_FEATURED,
	SECTION_DEPLOYMENT_FEATURED,
	SECTION_CURATED,
	SECTION_RECENT,
	SECTION_LAST
} Section;

struct _GsOverviewPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GsStore			*store;
	GCancellable		*cancellable;
	GsShell			*shell;
	gchar			*keys[SECTION_LAST];	/* (nullable), the queries shown */
	gboolean		 watching;	/* whether @keys are watched: while shown, and for the first load */
	GsResultModel		*models[SECTION_LAST];	/* the keys each section shows */
	GPtrArray		*shown_keys[SECTION_LAST];	/* (nullable), the keys of the result shown last */
	gboolean		 settled;	/* no section and no category waits for a first load */
	gboolean		 loading_categories;
	gboolean		 load_categories_again;
	guint32			 categories_meta;	/* the metadata generation the categories were loaded at */
	gboolean		 shows_categories;
	gboolean		 shows_all_apps;
	gboolean		 featured_overwritten;
	GSettings		*settings;	/* (owned) (nullable) until setup */
	GHashTable		*category_hash;		/* id : GsCategory */
	GsFedoraThirdParty	*third_party;
	gboolean		 third_party_needs_question;
	gchar		       **deployment_featured;

	AdwDialog		*dialog_third_party;
	GtkWidget		*featured_carousel;
	GtkWidget		*box_curated;
	GtkWidget		*box_recent;
	GtkWidget		*box_deployment_featured;
	GtkWidget		*box_all_apps;
	GtkWidget		*heading_all_apps;
	GtkWidget		*flowbox_categories;
	GtkWidget		*flowbox_iconless_categories;
	GtkWidget		*iconless_categories_heading;
	GtkWidget		*curated_heading;
	GtkWidget		*recent_heading;
	GtkWidget		*deployment_featured_heading;
	GtkWidget		*scrolledwindow_overview;
	GtkWidget		*stack_overview;
};

G_DEFINE_TYPE (GsOverviewPage, gs_overview_page, GS_TYPE_PAGE)

typedef enum {
	PROP_VADJUSTMENT = 1,
	PROP_TITLE,
} GsOverviewPageProperty;

enum {
	SIGNAL_REFRESHED,
	SIGNAL_LAST
};

static guint signals [SIGNAL_LAST] = { 0 };

static void
third_party_response_cb (AdwAlertDialog *dialog,
			 const gchar *response,
			 GsOverviewPage *self);
static void gs_overview_page_load_categories (GsOverviewPage *self);

static void
app_activated_cb (GsOverviewPage *self, GsAppTile *tile)
{
	GsApp *app;

	app = gs_app_tile_get_app (tile);

	if (!app)
		return;

	gs_shell_show_app (self->shell, app);
}

static void
featured_carousel_app_clicked_cb (GsFeaturedCarousel *carousel,
                                  GsApp              *app,
                                  gpointer            user_data)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (user_data);

	gs_shell_show_app (self->shell, app);
}

static gint
gs_overview_page_sort_recent_cb (GsApp *app1,
				 GsApp *app2,
				 gpointer user_data)
{
	if (gs_app_get_release_date (app1) < gs_app_get_release_date (app2))
		return 1;
	if (gs_app_get_release_date (app1) == gs_app_get_release_date (app2))
		return g_strcmp0 (gs_app_get_name (app1), gs_app_get_name (app2));
	return -1;
}

static gboolean
gs_overview_page_filter_recent_cb (GsApp    *app,
                                   gpointer  user_data)
{
	return (!gs_app_has_quirk (app, GS_APP_QUIRK_COMPULSORY) &&
		gs_app_get_kind (app) == AS_COMPONENT_KIND_DESKTOP_APP);
}

static gboolean
filter_hi_res_icon (GsApp *app, gpointer user_data)
{
	g_autoptr(GIcon) icon = NULL;
	GtkWidget *overview_page = GTK_WIDGET (user_data);

	/* This is the minimum icon size needed by `GsFeatureTile`. */
	icon = gs_app_get_icon_for_size (app,
					 128,
					 gtk_widget_get_scale_factor (overview_page),
					 NULL);

	/* Returning TRUE means to keep the app in the list */
	return (icon != NULL);
}

/* The query of @section, or %NULL if the page does not show it */
static GsAppQuery *
gs_overview_page_new_query (GsOverviewPage *self,
			    Section         section)
{
	GsAppQueryLicenseType license_type = gs_page_get_query_license_type (GS_PAGE (self));
	GsAppQueryDeveloperVerifiedType verified_type = gs_page_get_query_developer_verified_type (GS_PAGE (self));
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) released_since = NULL;

	switch (section) {
	case SECTION_FEATURED:
		return gs_app_query_new ("is-featured", GS_APP_QUERY_TRISTATE_TRUE,
					 "max-results", 5,
					 "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
					 "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
							 GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
					 "filter-func", filter_hi_res_icon,
					 "filter-user-data", self,
					 "license-type", license_type,
					 "developer-verified-type", verified_type,
					 NULL);
	case SECTION_DEPLOYMENT_FEATURED:
		if (self->deployment_featured == NULL)
			return NULL;
		return gs_app_query_new ("deployment-featured", self->deployment_featured,
					 "max-results", N_TILES,
					 "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_CATEGORIES |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
					 "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
							 GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
					 "license-type", license_type,
					 "developer-verified-type", verified_type,
					 NULL);
	case SECTION_CURATED:
		return gs_app_query_new ("is-curated", GS_APP_QUERY_TRISTATE_TRUE,
					 "max-results", N_TILES,
					 "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_CATEGORIES |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
					 "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
							 GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
					 "license-type", license_type,
					 "developer-verified-type", verified_type,
					 NULL);
	case SECTION_RECENT:
		now = g_date_time_new_now_local ();
		released_since = g_date_time_add_seconds (now, -(60 * 60 * 24 * 30));
		return gs_app_query_new ("released-since", released_since,
					 "max-results", N_TILES,
					 "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING |
								 GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
					 "dedupe-flags", GS_APP_LIST_FILTER_FLAG_KEY_ID |
							 GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
							 GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
					 "sort-func", gs_overview_page_sort_recent_cb,
					 "filter-func", gs_overview_page_filter_recent_cb,
					 "license-type", license_type,
					 "developer-verified-type", verified_type,
					 NULL);
	case SECTION_LAST:
	default:
		g_assert_not_reached ();
	}
}

static GObject *
model_item_cb (GRefString *key,
	       gpointer    user_data)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (user_data);

	return G_OBJECT (gs_store_get_handle (self->store, key));
}

static GtkWidget *
create_tile_cb (gpointer item,
		gpointer user_data)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (user_data);
	g_autoptr(GsApp) app = gs_store_dup_object (self->store, gs_app_handle_get_key (GS_APP_HANDLE (item)));
	GtkWidget *tile = gs_summary_tile_new (app);

	gs_app_tile_set_store (GS_APP_TILE (tile), self->store);
	return tile;
}

static GtkWidget *
create_recent_tile_cb (gpointer item,
		       gpointer user_data)
{
	GtkWidget *tile = create_tile_cb (item, user_data);
	GsApp *app = gs_app_tile_get_app (GS_APP_TILE (tile));
	g_autofree gchar *release_date_tooltip = NULL;

	/* Shows the latest release date of the app in
	   relative format (e.g. "10 days ago") on hover. */
	if (app != NULL)
		release_date_tooltip = gs_utils_time_to_datestring (gs_app_get_release_date (app));
	gtk_widget_set_tooltip_text (tile, release_date_tooltip);
	return tile;
}

/* The keys of @keys (element-type GRefString) in the order @model shows
 * them: those it shows keep their order, and the others follow in their
 * own. The featured and curated queries have no sort function, and their
 * lists are shuffled each day, so a load after a change must not move the
 * tiles which stay. */
static GPtrArray *
keep_shown_order (GsResultModel *model,
		  GPtrArray     *keys)
{
	guint n_shown = g_list_model_get_n_items (G_LIST_MODEL (model));
	g_autoptr(GHashTable) wanted = g_hash_table_new (g_direct_hash, g_direct_equal);
	g_autoptr(GHashTable) placed = g_hash_table_new (g_direct_hash, g_direct_equal);
	GPtrArray *ordered = g_ptr_array_sized_new (keys->len);

	for (guint i = 0; i < keys->len; i++)
		g_hash_table_add (wanted, g_ptr_array_index (keys, i));
	for (guint i = 0; i < n_shown; i++) {
		GRefString *key = gs_result_model_get_key (model, i);

		if (!g_hash_table_contains (wanted, key))
			continue;
		g_ptr_array_add (ordered, key);
		g_hash_table_add (placed, key);
	}
	for (guint i = 0; i < keys->len; i++) {
		GRefString *key = g_ptr_array_index (keys, i);

		if (!g_hash_table_contains (placed, key))
			g_ptr_array_add (ordered, key);
	}
	return ordered;
}

static gboolean
model_has_keys (GsResultModel *model,
		GPtrArray     *keys)
{
	if (g_list_model_get_n_items (G_LIST_MODEL (model)) != keys->len)
		return FALSE;
	for (guint i = 0; i < keys->len; i++) {
		if (gs_result_model_get_key (model, i) != g_ptr_array_index (keys, i))
			return FALSE;
	}
	return TRUE;
}

static void
show_featured (GsOverviewPage *self,
	       GPtrArray      *keys)
{
	g_autoptr(GsAppList) list = NULL;

	if (self->featured_overwritten) {
		g_debug ("Skipping set of featured apps, because being overwritten");
		return;
	}

	gtk_widget_set_visible (self->featured_carousel, keys->len > 0);
	if (keys->len == 0)
		g_warning ("failed to get featured apps: no apps to show");

	/* the carousel is made again only when its apps change */
	if (model_has_keys (self->models[SECTION_FEATURED], keys))
		return;
	gs_result_model_set_keys (self->models[SECTION_FEATURED], (GRefString **) keys->pdata, keys->len);

	list = gs_app_list_new ();
	for (guint i = 0; i < keys->len; i++) {
		g_autoptr(GsApp) app = gs_store_dup_object (self->store, g_ptr_array_index (keys, i));

		if (app != NULL)
			gs_app_list_add (list, app);
	}
	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->featured_carousel), list);
}

/* Shows the tiles of a section, a view of its model, so tiles stay while
 * their app does; until the first load the section shows placeholders */
static void
show_tiles (GsOverviewPage *self,
	    Section         section,
	    GPtrArray      *keys,
	    guint           min_tiles)
{
	GtkWidget *box, *heading;
	GtkFlowBoxCreateWidgetFunc create_func = create_tile_cb;
	const gchar *name;

	switch (section) {
	case SECTION_DEPLOYMENT_FEATURED:
		box = self->box_deployment_featured;
		heading = self->deployment_featured_heading;
		name = "deployment-featured";
		break;
	case SECTION_CURATED:
		box = self->box_curated;
		heading = self->curated_heading;
		name = "curated";
		break;
	case SECTION_RECENT:
		box = self->box_recent;
		heading = self->recent_heading;
		create_func = create_recent_tile_cb;
		name = "recent";
		break;
	case SECTION_FEATURED:
	case SECTION_LAST:
	default:
		g_assert_not_reached ();
	}

	/* not enough to show */
	if (keys->len < min_tiles) {
		g_warning ("Only %u apps for %s list, hiding", keys->len, name);
		g_ptr_array_set_size (keys, 0);
	}

	if (g_object_get_data (G_OBJECT (box), "gs-overview-bound") == NULL) {
		gtk_flow_box_bind_model (GTK_FLOW_BOX (box), G_LIST_MODEL (self->models[section]),
					 create_func, self, NULL);
		g_object_set_data (G_OBJECT (box), "gs-overview-bound", GINT_TO_POINTER (TRUE));
	}
	gs_result_model_set_keys (self->models[section], (GRefString **) keys->pdata, keys->len);
	gtk_widget_set_visible (box, keys->len > 0);
	gtk_widget_set_visible (heading, keys->len > 0);
}

/* Shows the last keys of @section's query; while its first load runs, the
 * section stays as it is */
static void
refresh_section (GsOverviewPage *self,
		 const GsState  *state,
		 Section         section)
{
	const GsResultSet *result;
	g_autoptr(GPtrArray) keys = NULL;

	if (self->keys[section] == NULL)
		return;
	result = gs_state_lookup_result (state, self->keys[section]);
	if (result == NULL || gs_result_set_get_status (result) == GS_RESULT_STATUS_LOADING)
		return;
	/* a result's keys are never modified: the same array, the same keys */
	if (result->keys == self->shown_keys[section])
		return;
	g_clear_pointer (&self->shown_keys[section], g_ptr_array_unref);
	self->shown_keys[section] = g_ptr_array_ref (result->keys);

	if (section == SECTION_RECENT)
		keys = g_ptr_array_copy (result->keys, NULL, NULL);
	else
		keys = keep_shown_order (self->models[section], result->keys);

	switch (section) {
	case SECTION_FEATURED:
		show_featured (self, keys);
		break;
	case SECTION_DEPLOYMENT_FEATURED:
		show_tiles (self, section, keys, N_TILES);
		break;
	case SECTION_CURATED:
		/* Ensure as it has 2 and 3 as factors, so it will form an even
		 * 2-column and 3-column layout. */
		while (keys->len > 0 && (keys->len % 3 != 0 || keys->len % 2 != 0))
			g_ptr_array_set_size (keys, keys->len - 1);
		show_tiles (self, section, keys, MIN_CURATED_APPS);
		break;
	case SECTION_RECENT:
		show_tiles (self, section, keys, N_TILES);
		break;
	case SECTION_LAST:
	default:
		g_assert_not_reached ();
	}
}

/* Whether a section or the categories wait for their first load */
static gboolean
gs_overview_page_is_loading (GsOverviewPage *self,
			     const GsState  *state)
{
	if (self->loading_categories)
		return TRUE;
	for (guint i = 0; i < SECTION_LAST; i++) {
		const GsResultSet *result;

		if (self->keys[i] == NULL)
			continue;
		result = gs_state_lookup_result (state, self->keys[i]);
		if (result == NULL || gs_result_set_get_status (result) == GS_RESULT_STATUS_LOADING)
			return TRUE;
	}
	return FALSE;
}

static gboolean
gs_overview_page_shows_apps (GsOverviewPage *self)
{
	if (self->shows_categories || self->shows_all_apps)
		return TRUE;
	for (guint i = 0; i < SECTION_LAST; i++) {
		if (g_list_model_get_n_items (G_LIST_MODEL (self->models[i])) > 0)
			return TRUE;
	}
	return FALSE;
}

/* Stops watching the sections' queries: the store keeps their results, and
 * loads them again, if a source changed meanwhile, once the page watches
 * them again */
static void
gs_overview_page_unwatch (GsOverviewPage *self)
{
	if (!self->watching)
		return;
	for (guint i = 0; i < SECTION_LAST; i++) {
		if (self->keys[i] != NULL)
			gs_store_unwatch_query (self->store, self->keys[i], GS_QUERY_PRIORITY_VISIBLE);
	}
	self->watching = FALSE;
}

/* Shows what the store has for the page (ARCHITECTURE.md, 9.5). Once
 * nothing waits for a first load the page is refreshed: it shows its
 * sections, or says there is nothing to show. */
static void
gs_overview_page_refresh (GsOverviewPage *self)
{
	const GsState *state = gs_store_get_state (self->store);
	gboolean empty;

	for (guint i = 0; i < SECTION_LAST; i++)
		refresh_section (self, state, i);

	if (gs_overview_page_is_loading (self, state)) {
		self->settled = FALSE;
		return;
	}

	empty = !gs_overview_page_shows_apps (self);
	g_debug ("Overview refresh finished: setting UI to %s", empty ? "empty" : "show results");
	gtk_stack_set_visible_child_name (GTK_STACK (self->stack_overview), empty ? "no-results" : "overview");

	if (self->settled)
		return;
	self->settled = TRUE;
	g_signal_emit (self, signals[SIGNAL_REFRESHED], 0);

	/* loaded before being shown, at startup: the page is watched again
	 * when it is shown */
	if (!gs_page_is_active (GS_PAGE (self)))
		gs_overview_page_unwatch (self);
}

static guint32
gs_overview_page_get_meta_gen (GsOverviewPage *self)
{
	g_autoptr(GArray) gens = gs_store_dup_gens (self->store);

	return gs_gens_array_sum_meta (gens);
}

/* The categories are not a result set: they are loaded again when the
 * metadata changed since they were loaded (ARCHITECTURE.md, 9.5) */
static void
gs_overview_page_update_categories (GsOverviewPage *self)
{
	if (gs_overview_page_get_meta_gen (self) <= self->categories_meta)
		return;
	if (self->loading_categories)
		self->load_categories_again = TRUE;
	else
		gs_overview_page_load_categories (self);
}

static void
gs_overview_page_store_committed_cb (GsStore        *store,
				     GsCommit       *commit,
				     GsOverviewPage *self)
{
	gboolean relevant = FALSE;

	/* while hidden, the page loads them when it is shown again */
	if (commit->changes->sources->len > 0 && self->watching)
		gs_overview_page_update_categories (self);

	for (guint i = 0; !relevant && i < commit->changes->queries->len; i++) {
		const gchar *query = g_ptr_array_index (commit->changes->queries, i);

		for (guint j = 0; !relevant && j < SECTION_LAST; j++)
			relevant = g_strcmp0 (query, self->keys[j]) == 0;
	}
	if (relevant)
		gs_overview_page_refresh (self);
}

/* Watches the query of each section. The store loads them, and loads them
 * again when their sources change while the page watches them; what
 * changes the queries themselves is the filters, which give them other
 * keys. */
static void
gs_overview_page_watch (GsOverviewPage *self)
{
	const GsState *state;
	gboolean changed = FALSE;
	gboolean placeholders = FALSE;

	for (guint i = 0; i < SECTION_LAST; i++) {
		g_autoptr(GsAppQuery) query = gs_overview_page_new_query (self, i);
		g_autofree gchar *key = (query != NULL) ? gs_app_query_dup_key (query) : NULL;
		gchar *new_key = NULL;
		gboolean same = g_strcmp0 (key, self->keys[i]) == 0;

		if (same && self->watching)
			continue;
		/* the new key is watched before the old one is unwatched, so a
		 * result watched again keeps a watcher */
		if (query != NULL)
			new_key = gs_store_watch_query (self->store, query,
							GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED,
							NULL, NULL,
							GS_QUERY_PRIORITY_VISIBLE);
		if (self->watching && self->keys[i] != NULL)
			gs_store_unwatch_query (self->store, self->keys[i], GS_QUERY_PRIORITY_VISIBLE);
		g_free (self->keys[i]);
		self->keys[i] = new_key;
		if (!same)
			changed = TRUE;
	}
	self->watching = TRUE;

	if (changed) {
		state = gs_store_get_state (self->store);
		for (guint i = 0; i < SECTION_LAST; i++) {
			const GsResultSet *result;

			if (self->keys[i] == NULL)
				continue;
			result = gs_state_lookup_result (state, self->keys[i]);
			if (result == NULL || !result->loaded)
				placeholders = TRUE;
		}
		if (placeholders)
			GS_UI_TRACE_EVENT ("load-start", "overview");

		/* the category sizes depend on the filters too */
		if (self->loading_categories)
			self->load_categories_again = TRUE;
		else
			gs_overview_page_load_categories (self);
	}

	gs_overview_page_refresh (self);
}

/* The filters are part of the queries: the sections show the results of
 * the new ones, and keep their tiles until those have keys. A hidden page
 * watches the new queries when it is shown again. */
static void
gs_overview_page_filters_changed_cb (GSettings      *settings,
				     const gchar    *key,
				     GsOverviewPage *self)
{
	if (!self->watching)
		return;
	gs_overview_page_watch (self);
}

/* The categories are shown; when the metadata or the filters changed
 * while they loaded, they are loaded again */
static void
gs_overview_page_categories_done (GsOverviewPage *self)
{
	self->loading_categories = FALSE;
	if (self->load_categories_again) {
		self->load_categories_again = FALSE;
		gs_overview_page_load_categories (self);
		return;
	}
	gs_overview_page_refresh (self);
}

typedef struct {
	GsOverviewPage *self; /* (owned) */
	GsAppList *list; /* (owned) */
	gint n_pending;
} GatherAppsData;

static void
decrement_gather_apps (GatherAppsData *data)
{
	if (!g_atomic_int_dec_and_test (&data->n_pending))
		return;

	g_debug ("%s: gathered %u apps", G_STRFUNC, gs_app_list_length (data->list));

	gtk_widget_set_visible (data->self->heading_all_apps, gs_app_list_length (data->list) > 0);
	gtk_widget_set_visible (data->self->box_all_apps, gs_app_list_length (data->list) > 0);

	gs_app_list_sort (data->list, gs_utils_app_sort_name, NULL);

	for (guint i = 0; i < gs_app_list_length (data->list); i++) {
		GsApp *app = gs_app_list_index (data->list, i);
		GtkWidget *tile;

		tile = gs_summary_tile_new (app);
		gs_app_tile_set_store (GS_APP_TILE (tile), gs_plugin_loader_get_store (data->self->plugin_loader));
		gtk_flow_box_insert (GTK_FLOW_BOX (data->self->box_all_apps), tile, -1);
	}

	data->self->shows_all_apps = gs_app_list_length (data->list) > 0;

	gs_overview_page_categories_done (data->self);

	g_clear_object (&data->self);
	g_clear_object (&data->list);
	g_free (data);
}

static void
gs_overview_page_gather_apps_cb (GObject *source_object,
				 GAsyncResult *res,
				 gpointer user_data)
{
	GatherAppsData *data = user_data;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJobListApps) list_apps_job = NULL;
	GsAppList *list;

	gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &list_apps_job, &error);
	list = gs_plugin_job_list_apps_get_result_list (list_apps_job);
	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
	    g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* ignore errors */
	} else if (list != NULL) {
		gs_app_list_add_list (data->list, list);
	}

	decrement_gather_apps (data);
}

static void
category_activated_cb (GsOverviewPage *self, GsCategoryTile *tile)
{
	GsCategory *category;

	category = gs_category_tile_get_category (tile);
	gs_shell_show_category (self->shell, category);
}

typedef struct {
	GsOverviewPage *page;  /* (unowned) */
	GsPluginJobListCategories *job;  /* (owned) */
	guint n_pending_ops;
} GetCategoriesData;

static void
get_categories_data_free (GetCategoriesData *data)
{
	g_clear_object (&data->job);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GetCategoriesData, get_categories_data_free)

static guint
update_categories_sections (GsOverviewPage *self,
			    GPtrArray *list) /* (element-type GsCategory) */
{
	GsCategory *cat;
	GtkFlowBox *flowbox;
	GtkWidget *tile;
	guint added_cnt = 0;
	guint found_apps_cnt = 0;

	if (g_cancellable_is_cancelled (self->cancellable))
		return found_apps_cnt;

	gs_widget_remove_all (self->flowbox_categories, (GsRemoveFunc) gtk_flow_box_remove);
	gs_widget_remove_all (self->flowbox_iconless_categories, (GsRemoveFunc) gtk_flow_box_remove);

	gtk_widget_set_visible (self->heading_all_apps, FALSE);
	gtk_widget_set_visible (self->box_all_apps, FALSE);
	self->shows_all_apps = FALSE;
	gs_widget_remove_all (self->box_all_apps, (GsRemoveFunc) gtk_flow_box_remove);

	/* Add categories to the flowboxes. Categories with icons are deemed to
	 * be visually important, and are listed near the top of the page.
	 * Categories without icons are listed in a separate flowbox at the
	 * bottom of the page. Typically they are addons. */
	for (guint i = 0; list != NULL && i < list->len; i++) {
		cat = GS_CATEGORY (g_ptr_array_index (list, i));
		if (gs_category_get_size (cat) == 0)
			continue;
		tile = gs_category_tile_new (cat);

		if (gs_category_get_icon_name (cat) != NULL) {
			found_apps_cnt += gs_category_get_size (cat);
			g_debug ("overview page found category '%s' which claims %u apps", gs_category_get_name (cat), gs_category_get_size (cat));
			flowbox = GTK_FLOW_BOX (self->flowbox_categories);
		} else
			flowbox = GTK_FLOW_BOX (self->flowbox_iconless_categories);

		gtk_flow_box_insert (flowbox, tile, -1);
		added_cnt++;

		/* we save these for the 'More...' buttons */
		g_hash_table_insert (self->category_hash,
				     g_strdup (gs_category_get_id (cat)),
				     g_object_ref (cat));
	}

	/* Show the heading for the iconless categories iff there are any. */
	gtk_widget_set_visible (self->iconless_categories_heading,
				gtk_flow_box_get_child_at_index (GTK_FLOW_BOX (self->flowbox_iconless_categories), 0) != NULL);

	self->shows_categories = added_cnt > 0;

	/* If there are too few apps available, show them all on the overview
	 * page rather than showing the category buttons. Effectively, this
	 * hides the category pages entirely, as with too few apps these pages
	 * will be too empty to look nice.
	 * See https://gitlab.gnome.org/GNOME/gnome-software/-/issues/2053 */
	gtk_widget_set_visible (self->flowbox_categories, found_apps_cnt >= MIN_CATEGORIES_APPS);

	return found_apps_cnt;
}

static void
finish_verify_category_op (GetCategoriesData *op_data)
{
	g_autoptr(GetCategoriesData) data = g_steal_pointer (&op_data);
	GsOverviewPage *self = GS_OVERVIEW_PAGE (data->page);
	guint i, found_apps_cnt;
	GPtrArray *list; /* (element-type GsCategory) */

	data->n_pending_ops--;
	if (data->n_pending_ops > 0) {
		/* to not be freed */
		g_steal_pointer (&data);
		return;
	}

	list = gs_plugin_job_list_categories_get_result_list (data->job);
	found_apps_cnt = update_categories_sections (self, list);

	g_debug ("overview page found %u category apps", found_apps_cnt);
	if (found_apps_cnt < MIN_CATEGORIES_APPS && found_apps_cnt > 0) {
		GsPluginListAppsFlags flags = GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE;
		GatherAppsData *gather_apps_data = g_new0 (GatherAppsData, 1);

		gather_apps_data->n_pending = 1;
		gather_apps_data->self = g_object_ref (self);
		gather_apps_data->list = gs_app_list_new ();

		for (i = 0; list != NULL && i < list->len; i++) {
			g_autoptr(GsPluginJob) plugin_job = NULL;
			g_autoptr(GsAppQuery) query = NULL;
			GsCategory *cat, *subcat;

			cat = GS_CATEGORY (g_ptr_array_index (list, i));
			if (gs_category_get_size (cat) == 0 ||
			    gs_category_get_icon_name (cat) == NULL)
				continue;

			subcat = gs_category_find_child (cat, "all");
			if (subcat == NULL)
				continue;

			query = gs_app_query_new ("category", subcat,
						  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING |
									  GS_PLUGIN_REFINE_REQUIRE_FLAGS_CATEGORIES |
									  GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
						  "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
								  GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
						  "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
						  "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
						  NULL);

			plugin_job = gs_plugin_job_list_apps_new (query, flags);

			g_atomic_int_inc (&gather_apps_data->n_pending);

			gs_plugin_loader_job_process_async (self->plugin_loader,
							    plugin_job,
							    self->cancellable,
							    gs_overview_page_gather_apps_cb,
							    gather_apps_data);
		}

		decrement_gather_apps (gather_apps_data);

		/* the gathered apps end the load */
		return;
	}

	gs_overview_page_categories_done (self);
}

typedef struct {
	GsOverviewPage *page;  /* (unowned) */
	GetCategoriesData *op_data; /* (unowned) */
	GsCategory *category;  /* (owned) */
} VerifyCategoryData;

static void
verify_category_data_free (VerifyCategoryData *data)
{
	g_clear_object (&data->category);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (VerifyCategoryData, verify_category_data_free)

static void
gs_overview_page_verify_category_cb (GObject *source_object,
                                     GAsyncResult *res,
                                     gpointer user_data)
{
	g_autoptr(VerifyCategoryData) data = user_data;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) local_error = NULL;
	g_autoptr(GsPluginJobListApps) list_apps_job = NULL;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &list_apps_job, &local_error)) {
		if (!g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning ("failed to get apps for category: %s", local_error->message);
		g_debug ("Failed to get category content '%s' for overview page: %s", gs_category_get_id (data->category), local_error->message);
	} else {
		GsCategory *all_subcat = gs_category_find_child (data->category, "all");
		GsAppList *list = gs_plugin_job_list_apps_get_result_list (list_apps_job);
		guint size = gs_app_list_length (list);
		g_debug ("overview page verify category '%s' size:%u~>%u subcat:'%s' size:%u~>%u",
			gs_category_get_id (data->category), gs_category_get_size (data->category), size,
			gs_category_get_id (all_subcat), gs_category_get_size (all_subcat), size);
		gs_category_set_size (data->category, size);
		gs_category_set_size (all_subcat, size);
	}

	finish_verify_category_op (data->op_data);
}

static void
gs_overview_page_get_categories_list_cb (GObject *source_object,
					 GAsyncResult *res,
					 gpointer user_data)
{
	g_autoptr(GetCategoriesData) data = g_steal_pointer (&user_data);
	GsOverviewPage *self = GS_OVERVIEW_PAGE (data->page);
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) error = NULL;

	g_assert (data->n_pending_ops == 0);

	data->n_pending_ops++;

	/* The apps can be mentioned in the appstream data, but no plugin may provide actual app,
	   thus try to get the content as the Categories page and fine tune the numbers appropriately. */
	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, NULL, &error)) {
		if (!g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning ("failed to get categories: %s", error->message);
	} else {
		g_autoptr(GPtrArray) verify_categories = NULL; /* (element-type GsCategory) */
		GPtrArray *list = NULL; /* (element-type GsCategory) */
		guint found_apps_cnt;

		list = gs_plugin_job_list_categories_get_result_list (data->job);
		found_apps_cnt = update_categories_sections (self, list);

		if (found_apps_cnt >= MIN_CATEGORIES_APPS) {
			verify_categories = g_ptr_array_new_full (list != NULL ? list->len : 0, g_object_unref);
			for (guint i = 0; list != NULL && i < list->len; i++) {
				GsCategory *category = g_ptr_array_index (list, i);
				if (gs_category_get_size (category) > 0 &&
				    gs_category_find_child (category, "all") != NULL) {
					g_ptr_array_add (verify_categories, g_object_ref (category));
				}
			}
		}

		if (verify_categories != NULL && verify_categories->len > 0 && !g_cancellable_is_cancelled (self->cancellable)) {
			for (guint i = 0; i < verify_categories->len; i++) {
				GsCategory *category = g_ptr_array_index (verify_categories, i);
				GsCategory *all_subcat = gs_category_find_child (category, "all");
				g_autoptr(GsAppQuery) query = NULL;
				g_autoptr(GsPluginJob) plugin_job = NULL;
				VerifyCategoryData *ver_data;

				g_assert (all_subcat != NULL);

				data->n_pending_ops++;

				ver_data = g_new0 (VerifyCategoryData, 1);
				ver_data->page = self;
				ver_data->op_data = data;
				ver_data->category = g_object_ref (category);

				query = gs_app_query_new ("category", all_subcat,
							  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID,
							  "dedupe-flags", GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
							  "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
							  "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
							  NULL);
				plugin_job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
				/* only counted: the store keeps no record of each app
				 * of every category (ARCHITECTURE.md, 11.1) */
				gs_plugin_job_set_skip_store (plugin_job, TRUE);
				gs_plugin_loader_job_process_async (plugin_loader,
								    plugin_job,
								    self->cancellable,
								    gs_overview_page_verify_category_cb,
								    ver_data);
			}

			finish_verify_category_op (g_steal_pointer (&data));
			return;
		}
	}

	finish_verify_category_op (g_steal_pointer (&data));
}

static void
third_party_destroy_cb (GtkWindow *window,
			GsOverviewPage *self)
{
	self->dialog_third_party = NULL;
}

static void
refresh_third_party_repo (GsOverviewPage *self)
{
	if (!gtk_widget_get_mapped (GTK_WIDGET (self)))
		return;

	if (self->third_party_needs_question && !self->dialog_third_party) {
		AdwDialog *dialog;
		g_autofree gchar *link = NULL;
		g_autofree gchar *body = NULL;

		link = g_strdup_printf ("<a href=\"%s\">%s</a>",
					"https://docs.fedoraproject.org/en-US/workstation-working-group/third-party-repos/",
					/* Translators: This is a clickable link on the third party repositories message dialog. It's
					   part of a constructed sentence: "Provides access to additional software from [selected external sources].
					   Some proprietary software is included." */
					_("selected external sources"));
		/* Translators: This is the third party repositories message dialog.
		   The %s is replaced with "selected external sources" link.
		   Repositories Preferences is an item from Software's main menu. */
		body = g_strdup_printf (_("Provides access to additional software from %s. Some proprietary software is included.\n\nYou can enable those repositories later in Software Repositories preferences."),
					link);

		/* TRANSLATORS: Heading asking whether to turn third party software repositories on of off. */
		dialog = adw_alert_dialog_new (_("Enable Third Party Software Repositories?"),
					       body);
		adw_alert_dialog_set_body_use_markup (ADW_ALERT_DIALOG (dialog), TRUE);
		adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
						/* TRANSLATORS: button to keep the third party software repositories off */
						"ignore", _("_Ignore"),
						/* TRANSLATORS: button to turn on third party software repositories */
						"enable", _("_Enable"),
						NULL);
		g_signal_connect (dialog, "response",
				  G_CALLBACK (third_party_response_cb), self);
		adw_dialog_present (dialog, GTK_WIDGET (self->shell));
		g_signal_connect (dialog, "destroy",
				  G_CALLBACK (third_party_destroy_cb), self);

		self->dialog_third_party = dialog;
	} else if (!self->third_party_needs_question && self->dialog_third_party) {
		adw_dialog_force_close (self->dialog_third_party);
	}
}

static gboolean
is_fedora (void)
{
	const gchar *id = NULL;
	g_autoptr(GsOsRelease) os_release = NULL;

	os_release = gs_os_release_new (NULL);
	if (os_release == NULL)
		return FALSE;

	id = gs_os_release_get_id (os_release);
	if (g_strcmp0 (id, "fedora") == 0)
		return TRUE;

	return FALSE;
}

static void
fedora_third_party_query_done_cb (GObject *source_object,
				  GAsyncResult *result,
				  gpointer user_data)
{
	GsFedoraThirdPartyState state = GS_FEDORA_THIRD_PARTY_STATE_UNKNOWN;
	g_autoptr(GsOverviewPage) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!gs_fedora_third_party_query_finish (GS_FEDORA_THIRD_PARTY (source_object), result, &state, &error)) {
		if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		g_warning ("Failed to query 'fedora-third-party': %s", error->message);
	} else {
		self->third_party_needs_question = state == GS_FEDORA_THIRD_PARTY_STATE_ASK;
	}

	refresh_third_party_repo (self);
}

static void
reload_third_party_repo (GsOverviewPage *self)
{
	/* Fedora-specific functionality */
	if (!is_fedora ())
		return;

	if (!gs_fedora_third_party_is_available (self->third_party))
		return;

	gs_fedora_third_party_query (self->third_party, self->cancellable, fedora_third_party_query_done_cb, g_object_ref (self));
}

static void
fedora_third_party_enable_done_cb (GObject *source_object,
				   GAsyncResult *result,
				   gpointer user_data)
{
	g_autoptr(GsOverviewPage) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!gs_fedora_third_party_switch_finish (GS_FEDORA_THIRD_PARTY (source_object), result, &error)) {
		if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		g_warning ("Failed to enable 'fedora-third-party': %s", error->message);
	}

	refresh_third_party_repo (self);
}

static void
fedora_third_party_enable (GsOverviewPage *self)
{
	gs_fedora_third_party_switch (self->third_party, TRUE, FALSE, self->cancellable, fedora_third_party_enable_done_cb, g_object_ref (self));
}

static void
fedora_third_party_disable_done_cb (GObject *source_object,
				    GAsyncResult *result,
				    gpointer user_data)
{
	g_autoptr(GsOverviewPage) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!gs_fedora_third_party_opt_out_finish (GS_FEDORA_THIRD_PARTY (source_object), result, &error)) {
		if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		g_warning ("Failed to disable 'fedora-third-party': %s", error->message);
	}

	refresh_third_party_repo (self);
}

static void
fedora_third_party_disable (GsOverviewPage *self)
{
	gs_fedora_third_party_opt_out (self->third_party, self->cancellable, fedora_third_party_disable_done_cb, g_object_ref (self));
}

static gchar *
gs_overview_page_dup_deployment_featured_filename (void)
{
	g_autofree gchar *filename = NULL;
	const gchar * const *sys_dirs;

	#define FILENAME "deployment-featured.ini"

	filename = g_build_filename (SYSCONFDIR, "gnome-software", FILENAME, NULL);
	if (g_file_test (filename, G_FILE_TEST_IS_REGULAR)) {
		g_debug ("Found '%s'", filename);
		return g_steal_pointer (&filename);
	}
	g_debug ("File '%s' does not exist, trying next", filename);
	g_clear_pointer (&filename, g_free);

	sys_dirs = g_get_system_config_dirs ();

	for (guint i = 0; sys_dirs != NULL && sys_dirs[i]; i++) {
		g_autofree gchar *tmp = g_build_filename (sys_dirs[i], "gnome-software", FILENAME, NULL);
		if (g_file_test (tmp, G_FILE_TEST_IS_REGULAR)) {
			g_debug ("Found '%s'", tmp);
			return g_steal_pointer (&tmp);
		}
		g_debug ("File '%s' does not exist, trying next", tmp);
	}

	sys_dirs = g_get_system_data_dirs ();

	for (guint i = 0; sys_dirs != NULL && sys_dirs[i]; i++) {
		g_autofree gchar *tmp = g_build_filename (sys_dirs[i], "gnome-software", FILENAME, NULL);
		if (g_file_test (tmp, G_FILE_TEST_IS_REGULAR)) {
			g_debug ("Found '%s'", tmp);
			return g_steal_pointer (&tmp);
		}
		g_debug ("File '%s' does not exist, %s", tmp, sys_dirs[i + 1] ? "trying next" : "no more files to try");
	}

	#undef FILENAME

	return NULL;
}

static gboolean
gs_overview_page_read_deployment_featured_keys (gchar **out_label,
						gchar ***out_deployment_featured)
{
	g_autoptr(GKeyFile) key_file = NULL;
	g_autoptr(GPtrArray) array = NULL;
	g_auto(GStrv) selector = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filename = NULL;

	filename = gs_overview_page_dup_deployment_featured_filename ();

	if (filename == NULL)
		return FALSE;

	key_file = g_key_file_new ();
	if (!g_key_file_load_from_file (key_file, filename, G_KEY_FILE_NONE, &error)) {
		g_debug ("Failed to read '%s': %s", filename, error->message);
		return FALSE;
	}

	selector = g_key_file_get_string_list (key_file, "Deployment Featured Apps", "Selector", NULL, NULL);

	/* Sanitize the content */
	if (selector == NULL)
		return FALSE;

	array = g_ptr_array_sized_new (g_strv_length (selector) + 1);

	for (guint i = 0; selector[i] != NULL; i++) {
		const gchar *value = g_strstrip (selector[i]);
		if (*value != '\0')
			g_ptr_array_add (array, g_strdup (value));
	}

	if (array->len == 0)
		return FALSE;

	g_ptr_array_add (array, NULL);

	*out_deployment_featured = (gchar **) g_ptr_array_free (g_steal_pointer (&array), FALSE);
	*out_label = g_key_file_get_locale_string (key_file, "Deployment Featured Apps", "Title", NULL, NULL);

	if (*out_label == NULL || **out_label == '\0') {
		g_autoptr(GsOsRelease) os_release = gs_os_release_new (NULL);
		const gchar *name = NULL;
		if (os_release != NULL)
			name = gs_os_release_get_name (os_release);
		g_free (*out_label);
		if (name == NULL) {
			*out_label = g_strdup (_("Available for your operating system"));
		} else {
			/* Translators: the '%s' is replaced with the distribution name, constructing
			   for example: "Available for Fedora Linux" */
			*out_label = g_strdup_printf (_("Available for %s"), name);
		}
	}

	return TRUE;
}

static void
gs_overview_page_load_categories (GsOverviewPage *self)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;
	GsPluginRefineCategoriesFlags flags = GS_PLUGIN_REFINE_CATEGORIES_FLAGS_INTERACTIVE |
	                                      GS_PLUGIN_REFINE_CATEGORIES_FLAGS_SIZE;
	g_autoptr(GetCategoriesData) data = NULL;

	self->loading_categories = TRUE;
	self->categories_meta = gs_overview_page_get_meta_gen (self);
	plugin_job = gs_plugin_job_list_categories_new (flags);

	data = g_new0 (GetCategoriesData, 1);
	data->page = self;
	data->job = g_object_ref (GS_PLUGIN_JOB_LIST_CATEGORIES (plugin_job));

	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable, gs_overview_page_get_categories_list_cb,
					    g_steal_pointer (&data));
}

/**
 * gs_overview_page_load:
 * @self: a #GsOverviewPage
 *
 * Watch the queries of the page's sections, so that the store loads them,
 * before the page is shown. It emits #GsOverviewPage::refreshed once no
 * section and no category waits for its first load, and stops watching
 * them then if it is not shown. The store loads the sections again when
 * their sources change while the page is shown, and the page watches
 * other queries when the filters change; nothing needs to load it again.
 */
void
gs_overview_page_load (GsOverviewPage *self)
{
	g_return_if_fail (GS_IS_OVERVIEW_PAGE (self));

	gs_overview_page_watch (self);
}

static void
gs_overview_page_switch_to (GsPage *page)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (page);
	gboolean first;

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_OVERVIEW) {
		g_warning ("Called switch_to(overview) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	gs_grab_focus_when_mapped (self->scrolledwindow_overview);

	first = self->keys[SECTION_FEATURED] == NULL;
	if (!self->watching) {
		/* the store loads the sections again if a source changed
		 * while the page was hidden, keeping their keys meanwhile;
		 * the page loads the categories again itself */
		gs_overview_page_watch (self);
		if (!first)
			gs_overview_page_update_categories (self);
	}
	if (first)
		reload_third_party_repo (self);
}

/* Only what is shown is loaded again when a source changes: the sections'
 * results stay in the store while the page is hidden */
static void
gs_overview_page_switch_from (GsPage *page)
{
	gs_overview_page_unwatch (GS_OVERVIEW_PAGE (page));
}

static void
gs_overview_page_refresh_cb (GsPluginLoader *plugin_loader,
			     GAsyncResult *result,
			     GsOverviewPage *self)
{
	gboolean success;
	g_autoptr(GError) error = NULL;

	success = gs_plugin_loader_job_process_finish (plugin_loader, result, NULL, &error);
	/* the plugins whose metadata the refresh changed say so themselves,
	 * and the store loads what the page watches again */
	if (!success &&
	    !g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
	    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_warning ("failed to refresh: %s", error->message);
}

static void
third_party_response_cb (AdwAlertDialog *dialog,
                         const gchar *response,
                         GsOverviewPage *self)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;

	if (g_strcmp0 (response, "enable") == 0)
		fedora_third_party_enable (self);
	else  /* "ignore" or "close" */
		fedora_third_party_disable (self);

	self->third_party_needs_question = FALSE;

	plugin_job = gs_plugin_job_refresh_metadata_new (1,
							 GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable,
					    (GAsyncReadyCallback) gs_overview_page_refresh_cb,
					    self);
}

static gboolean
gs_overview_page_setup (GsPage *page,
                        GsShell *shell,
                        GsPluginLoader *plugin_loader,
                        GCancellable *cancellable,
                        GError **error)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (page);
	GtkWidget *tile;
	gint i;

	g_return_val_if_fail (GS_IS_OVERVIEW_PAGE (self), TRUE);

	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	for (i = 0; i < SECTION_LAST; i++)
		self->models[i] = gs_result_model_new (GS_TYPE_APP_HANDLE, model_item_cb, self, NULL);
	g_signal_connect_object (self->store, "committed",
				 G_CALLBACK (gs_overview_page_store_committed_cb), self, 0);
	self->settings = g_settings_new ("org.gnome.software");
	g_signal_connect_object (self->settings, "changed::show-only-free-apps",
				 G_CALLBACK (gs_overview_page_filters_changed_cb), self, 0);
	g_signal_connect_object (self->settings, "changed::show-only-verified-apps",
				 G_CALLBACK (gs_overview_page_filters_changed_cb), self, 0);
	self->third_party = gs_fedora_third_party_new (plugin_loader);
	self->cancellable = g_object_ref (cancellable);
	self->category_hash = g_hash_table_new_full (g_str_hash, g_str_equal,
						     g_free, (GDestroyNotify) g_object_unref);

	/* create message dialog if not already dismissed in initial-setup */
	g_signal_connect (self, "map",
			  G_CALLBACK (refresh_third_party_repo), NULL);
	reload_third_party_repo (self);

	/* avoid a ref cycle */
	self->shell = shell;

	for (i = 0; i < N_TILES; i++) {
		tile = gs_summary_tile_new (NULL);
		gtk_flow_box_insert (GTK_FLOW_BOX (self->box_curated), tile, -1);
	}

	for (i = 0; i < N_TILES; i++) {
		tile = gs_summary_tile_new (NULL);
		gtk_flow_box_insert (GTK_FLOW_BOX (self->box_recent), tile, -1);
	}

	return TRUE;
}

static void
gs_overview_page_init (GsOverviewPage *self)
{
	g_autofree gchar *tmp_label = NULL;

	g_type_ensure (GS_TYPE_FEATURED_CAROUSEL);

	gtk_widget_init_template (GTK_WIDGET (self));

	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->featured_carousel), NULL);

	if (gs_overview_page_read_deployment_featured_keys (&tmp_label, &self->deployment_featured))
		gtk_label_set_text (GTK_LABEL (self->deployment_featured_heading), tmp_label);
}

static void
gs_overview_page_get_property (GObject    *object,
                               guint       prop_id,
                               GValue     *value,
                               GParamSpec *pspec)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (object);

	switch ((GsOverviewPageProperty) prop_id) {
	case PROP_VADJUSTMENT:
		g_value_set_object (value, gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_overview)));
		break;
	case PROP_TITLE:
		/* Translators: This is the title of the main page of the UI. */
		g_value_set_string (value, _("Explore"));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_overview_page_set_property (GObject      *object,
                               guint         prop_id,
                               const GValue *value,
                               GParamSpec   *pspec)
{
	switch ((GsOverviewPageProperty) prop_id) {
	case PROP_VADJUSTMENT:
	case PROP_TITLE:
		/* Read only. */
		g_assert_not_reached ();
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_overview_page_dispose (GObject *object)
{
	GsOverviewPage *self = GS_OVERVIEW_PAGE (object);

	gs_overview_page_unwatch (self);
	for (guint i = 0; i < SECTION_LAST; i++) {
		g_clear_pointer (&self->keys[i], g_free);
		g_clear_pointer (&self->shown_keys[i], g_ptr_array_unref);
		g_clear_object (&self->models[i]);
	}
	g_clear_object (&self->store);
	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->cancellable);
	g_clear_object (&self->settings);
	g_clear_object (&self->third_party);
	g_clear_pointer (&self->category_hash, g_hash_table_unref);
	g_clear_pointer (&self->deployment_featured, g_strfreev);
	if (self->dialog_third_party)
		adw_dialog_force_close (self->dialog_third_party);

	G_OBJECT_CLASS (gs_overview_page_parent_class)->dispose (object);
}

static void
gs_overview_page_class_init (GsOverviewPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_overview_page_get_property;
	object_class->set_property = gs_overview_page_set_property;
	object_class->dispose = gs_overview_page_dispose;

	page_class->switch_to = gs_overview_page_switch_to;
	page_class->switch_from = gs_overview_page_switch_from;
	page_class->setup = gs_overview_page_setup;

	g_object_class_override_property (object_class, PROP_VADJUSTMENT, "vadjustment");
	g_object_class_override_property (object_class, PROP_TITLE, "title");

	signals [SIGNAL_REFRESHED] =
		g_signal_new ("refreshed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-overview-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, featured_carousel);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, box_curated);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, box_recent);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, box_deployment_featured);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, box_all_apps);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, heading_all_apps);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, flowbox_categories);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, flowbox_iconless_categories);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, iconless_categories_heading);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, curated_heading);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, recent_heading);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, deployment_featured_heading);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, scrolledwindow_overview);
	gtk_widget_class_bind_template_child (widget_class, GsOverviewPage, stack_overview);
	gtk_widget_class_bind_template_callback (widget_class, featured_carousel_app_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, category_activated_cb);
	gtk_widget_class_bind_template_callback (widget_class, app_activated_cb);
}

GsOverviewPage *
gs_overview_page_new (void)
{
	return GS_OVERVIEW_PAGE (g_object_new (GS_TYPE_OVERVIEW_PAGE, NULL));
}

void
gs_overview_page_override_featured (GsOverviewPage	*self,
				    GsApp		*app)
{
	g_autoptr(GsAppList) list = NULL;

	g_return_if_fail (GS_IS_OVERVIEW_PAGE (self));
	g_return_if_fail (GS_IS_APP (app));

	self->featured_overwritten = TRUE;

	list = gs_app_list_new ();
	gs_app_list_add (list, app);
	gs_featured_carousel_set_apps (GS_FEATURED_CAROUSEL (self->featured_carousel), list);
}

#ifdef ENABLE_UI_TRACE
/* Whether @widget is a tile, of a section or of the carousel, and its app */
static gboolean
widget_get_tile_app (GtkWidget  *widget,
                     GsApp     **app)
{
	if (GS_IS_APP_TILE (widget)) {
		*app = gs_app_tile_get_app (GS_APP_TILE (widget));
		return TRUE;
	}
	if (GS_IS_FEATURE_TILE (widget)) {
		*app = gs_feature_tile_get_app (GS_FEATURE_TILE (widget));
		return TRUE;
	}
	return FALSE;
}

/* Adds the IDs of the apps the tiles in @widget show, and counts them in
 * @n_apps */
static void
add_tile_ids (JsonBuilder *builder,
              GtkWidget   *widget,
              guint       *n_apps)
{
	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsApp *app = NULL;

		if (!widget_get_tile_app (child, &app)) {
			add_tile_ids (builder, child, n_apps);
			continue;
		}
		if (app == NULL)
			continue;
		(*n_apps)++;
		json_builder_add_string_value (builder, gs_app_get_id (app));
	}
}

/* Adds a row for each tile with an app in @widget, identified by the tile,
 * so that a check sees a tile made again for the same app */
static void
add_tile_rows (JsonBuilder *builder,
               const gchar *section,
               GtkWidget   *widget)
{
	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsApp *app = NULL;
		g_autofree gchar *ptr = NULL;

		if (!widget_get_tile_app (child, &app)) {
			add_tile_rows (builder, section, child);
			continue;
		}
		if (app == NULL)
			continue;

		ptr = g_strdup_printf ("%p", (void *) child);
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
 * the flow tests: "stack" is "empty" when the page says there is nothing
 * to show, "loading" while no section shows an app, and "ready" once one
 * does; "featured", "curated" and "recent" are the IDs each section shows
 * (none while it is hidden), "tiles" their number and "rows" one entry per
 * tile with an app. */
void
gs_overview_page_describe_ui (GsOverviewPage *self,
                              JsonBuilder    *builder)
{
	struct {
		const gchar	*name;
		GtkWidget	*widget;
	} sections[] = {
		{ "featured", self->featured_carousel },
		{ "curated", self->box_curated },
		{ "recent", self->box_recent },
	};
	const gchar *stack = "loading";
	guint n_apps = 0;

	for (gsize i = 0; i < G_N_ELEMENTS (sections); i++) {
		json_builder_set_member_name (builder, sections[i].name);
		json_builder_begin_array (builder);
		if (gtk_widget_get_visible (sections[i].widget))
			add_tile_ids (builder, sections[i].widget, &n_apps);
		json_builder_end_array (builder);
	}

	json_builder_set_member_name (builder, "rows");
	json_builder_begin_array (builder);
	for (gsize i = 0; i < G_N_ELEMENTS (sections); i++) {
		if (gtk_widget_get_visible (sections[i].widget))
			add_tile_rows (builder, sections[i].name, sections[i].widget);
	}
	json_builder_end_array (builder);

	if (g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->stack_overview)), "no-results") == 0)
		stack = "empty";
	else if (n_apps > 0)
		stack = "ready";
	json_builder_set_member_name (builder, "stack");
	json_builder_add_string_value (builder, stack);
	json_builder_set_member_name (builder, "tiles");
	json_builder_add_int_value (builder, n_apps);
}
#endif  /* ENABLE_UI_TRACE */
