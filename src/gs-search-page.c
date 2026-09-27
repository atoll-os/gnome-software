/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2016 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <string.h>
#include <glib/gi18n.h>

#include "gs-search-page.h"
#include "gs-shell.h"
#include "gs-common.h"
#include "gs-app-key.h"
#include "gs-app-row.h"
#include "gs-result-model.h"
#include "gs-store.h"
#include "gs-ui-trace.h"

#define GS_SEARCH_PAGE_MAX_RESULTS	50

struct _GsSearchPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GsStore			*store;
	GCancellable		*cancellable;
	GtkSizeGroup		*sizegroup_name;
	GtkSizeGroup		*sizegroup_button_label;
	GtkSizeGroup		*sizegroup_button_image;
	GsShell			*shell;
	gchar			*appid_to_show;
	gchar			*value;
	guint			 waiting_id;
	guint			 max_results;
	gboolean		 changed;
	gchar			*shown;		/* (nullable), the key of the result set shown */
	gboolean		 watching;	/* whether @shown is watched */
	gulong			 committed_id;
	GSettings		*settings;	/* (owned) (nullable) until setup */

	GsResultModel		*model;		/* the keys of @shown */
	GPtrArray		*walked_keys;	/* (owned) (nullable), the keys whose rows were
						 * last given the store's objects */
	GListStore		*more;		/* (element-type GtkStringObject), the "more matches" row, if any */

	GtkWidget		*list_box_search;
	GtkWidget		*scrolledwindow_search;
	GtkWidget		*stack_search;
};

G_DEFINE_TYPE (GsSearchPage, gs_search_page, GS_TYPE_PAGE)

typedef enum {
	PROP_VADJUSTMENT = 1,
} GsSearchPageProperty;

static void
gs_search_page_app_row_clicked_cb (GsAppRow *app_row,
                                   GsSearchPage *self)
{
	GsApp *app = gs_app_row_get_app (app_row);
	/* act on what the row shows */
	GsAppState state = gs_app_row_get_state (app_row);

	if (state == GS_APP_STATE_AVAILABLE)
		gs_page_install_app (GS_PAGE (self), app, GS_SHELL_INTERACTION_FULL,
				     self->cancellable);
	else if (state == GS_APP_STATE_INSTALLED)
		gs_page_remove_app (GS_PAGE (self), app, self->cancellable);
	else if (state == GS_APP_STATE_UNAVAILABLE) {
		if (gs_app_get_url_missing (app) == NULL) {
			gs_page_install_app (GS_PAGE (self), app,
					     GS_SHELL_INTERACTION_FULL,
					     self->cancellable);
			return;
		}
		gs_shell_show_uri (self->shell,
		                   gs_app_get_url_missing (app));
	}
}

static void
gs_search_page_waiting_cancel (GsSearchPage *self)
{
	if (self->waiting_id > 0)
		g_source_remove (self->waiting_id);
	self->waiting_id = 0;
}

static void
gs_search_page_app_to_show_created_cb (GObject *source_object,
				       GAsyncResult *result,
				       gpointer user_data)
{
	GsSearchPage *self = user_data;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GError) error = NULL;

	app = gs_plugin_loader_app_create_finish (GS_PLUGIN_LOADER (source_object), result, &error);
	if (app != NULL) {
		g_return_if_fail (GS_IS_SEARCH_PAGE (self));

		gs_shell_show_app (self->shell, app);
	}
}

/* Shows the row saying how many more apps matched than are shown, or
 * none; the row is kept while its text stays the same */
static void
gs_search_page_set_more (GsSearchPage *self,
                         guint         n_more)
{
	g_autofree gchar *str = NULL;
	g_autoptr(GtkStringObject) old = NULL;

	if (n_more > 0) {
		/* TRANSLATORS: this is when there are too many search results
		 * to show in in the search page */
		str = g_strdup_printf (ngettext ("%u more match",
		                                 "%u more matches",
		                                 n_more),
		                       n_more);
	}

	old = g_list_model_get_item (G_LIST_MODEL (self->more), 0);
	if (old != NULL && g_strcmp0 (gtk_string_object_get_string (old), str) == 0)
		return;
	if (old == NULL && str == NULL)
		return;

	if (str == NULL) {
		g_list_store_remove_all (self->more);
	} else {
		g_autoptr(GtkStringObject) item = gtk_string_object_new (str);

		g_list_store_splice (self->more, 0, (old != NULL) ? 1 : 0, (gpointer *) &item, 1);
	}
}

/* Gives each row the object a plugin returned last for its key */
static void
gs_search_page_update_row_apps (GsSearchPage *self)
{
	for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_search);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row)) {
		g_autoptr(GRefString) key = NULL;
		g_autoptr(GsApp) app = NULL;

		if (!GS_IS_APP_ROW (row))
			continue;
		key = gs_app_key_for_app (gs_app_row_get_app (GS_APP_ROW (row)));
		app = (key != NULL) ? gs_store_dup_object (self->store, key) : NULL;
		if (app != NULL && app != gs_app_row_get_app (GS_APP_ROW (row)))
			gs_app_row_set_app (GS_APP_ROW (row), app);
	}
}

/* Shows the result set of the search (ARCHITECTURE.md, 9.5): its keys
 * change the model by a keyed diff, so the rows of the apps which stay are
 * kept, and a result being loaded again keeps the keys it had. */
static void
gs_search_page_refresh (GsSearchPage *self)
{
	const GsState *state = gs_store_get_state (self->store);
	const GsResultSet *result;
	GsResultStatus status;

	if (self->shown == NULL)
		return;

	/* the rows of the term before stay until those of this one are
	 * there, and the spinner comes after a delay */
	status = gs_state_get_result_status (state, self->shown);
	if (status == GS_RESULT_STATUS_LOADING)
		return;
	result = gs_state_lookup_result (state, self->shown);
	gs_search_page_waiting_cancel (self);

	if (result->keys->len == 0) {
		if (status == GS_RESULT_STATUS_FAILED)
			g_debug ("failed to get search apps for %s", self->shown);
		else
			g_debug ("no search results to show");
		gs_result_model_set_keys (self->model, NULL, 0);
		gs_search_page_set_more (self, 0);
		if (self->value && self->value[0])
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-results");
		else
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-search");
		return;
	}

	gs_result_model_set_keys (self->model, (GRefString **) result->keys->pdata, result->keys->len);
	gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "results");

	/* the rows show the object a plugin returned last for their key; a
	 * result replaced without new keys, as a watch changed it, keeps the
	 * rows of the last walk */
	if (result->keys != self->walked_keys) {
		g_clear_pointer (&self->walked_keys, g_ptr_array_unref);
		self->walked_keys = g_ptr_array_ref (result->keys);
		gs_search_page_update_row_apps (self);
	}

	/* too many results */
	if (result->truncated) {
		gs_search_page_set_more (self, result->size_peak - result->keys->len);
	} else {
		gs_search_page_set_more (self, 0);
		/* reset to default */
		self->max_results = GS_SEARCH_PAGE_MAX_RESULTS;
	}

	if (self->appid_to_show != NULL && status != GS_RESULT_STATUS_REFRESHING) {
		g_autoptr (GsApp) a = NULL;
		if (as_utils_data_id_valid (self->appid_to_show)) {
			gs_plugin_loader_app_create_async (self->plugin_loader, self->appid_to_show, self->cancellable,
				gs_search_page_app_to_show_created_cb, self);
		} else {
			a = gs_app_new (self->appid_to_show);
		}

		if (a)
			gs_shell_show_app (self->shell, a);

		g_clear_pointer (&self->appid_to_show, g_free);
	}
}

static void
gs_search_page_store_committed_cb (GsStore      *store,
                                   GsCommit     *commit,
                                   GsSearchPage *self)
{
	if (gs_changeset_has_query (commit->changes, self->shown))
		gs_search_page_refresh (self);
}

static gboolean
gs_search_page_waiting_show_cb (gpointer user_data)
{
	GsSearchPage *self = GS_SEARCH_PAGE (user_data);

	/* show spinner */
	gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "spinner");
	gs_search_page_waiting_cancel (self);
	return FALSE;
}

/* Sorts by the data known before the apps are refined, in the same order as
 * gs_search_page_sort_cb() */
static gint
gs_search_page_presort_cb (GsApp *app1, GsApp *app2, gpointer user_data)
{
	gboolean is_desktop_app1, is_desktop_app2;
	gboolean is_unavailable1, is_unavailable2;

	/* sort apps before runtimes and extensions */
	is_desktop_app1 = (gs_app_get_kind (app1) == AS_COMPONENT_KIND_DESKTOP_APP);
	is_desktop_app2 = (gs_app_get_kind (app2) == AS_COMPONENT_KIND_DESKTOP_APP);
	if (is_desktop_app1 != is_desktop_app2)
		return is_desktop_app1 ? -1 : 1;

	/* sort missing codecs before apps */
	is_unavailable1 = (gs_app_get_state (app1) == GS_APP_STATE_UNAVAILABLE);
	is_unavailable2 = (gs_app_get_state (app2) == GS_APP_STATE_UNAVAILABLE);
	if (is_unavailable1 != is_unavailable2)
		return is_unavailable1 ? -1 : 1;

	/* sort by the search key */
	return gs_utils_app_sort_match_value (app1, app2, user_data);
}

static gint
gs_search_page_sort_cb (GsApp *app1, GsApp *app2, gpointer user_data)
{
	gint rating1, rating2;
	guint kudos1, kudos2;
	gint rc;

	rc = gs_search_page_presort_cb (app1, app2, user_data);
	if (rc != 0)
		return rc;

	/* sort by rating */
	rating1 = gs_app_get_rating (app1);
	rating2 = gs_app_get_rating (app2);
	if (rating1 != rating2)
		return rating1 > rating2 ? -1 : 1;

	/* sort by kudos */
	kudos1 = gs_app_get_kudos_percentage (app1);
	kudos2 = gs_app_get_kudos_percentage (app2);
	if (kudos1 != kudos2)
		return kudos1 > kudos2 ? -1 : 1;

	return 0;
}

/* Stops watching the result set shown; it stays shown, and is what the page
 * shows at once when it watches it again */
static void
gs_search_page_unwatch (GsSearchPage *self)
{
	if (!self->watching)
		return;
	gs_store_unwatch_query (self->store, self->shown, GS_QUERY_PRIORITY_FOCUS);
	self->watching = FALSE;
}

/* Watches the result set of the search for the current term: the store
 * loads it if it has none, or one read before a change, and again whenever
 * a source changes while the page watches it. */
static void
gs_search_page_load (GsSearchPage *self)
{
	g_autoptr(GsAppQuery) query = NULL;
	g_autofree gchar *key = NULL;
	const gchar *keywords[2] = { NULL, };
	const GsResultSet *result;

	self->changed = FALSE;

	keywords[0] = self->value;
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEW_RATINGS |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING,
				  "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
						  GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
				  "max-results", self->max_results,
				  "sort-func", gs_search_page_sort_cb,
				  "sort-user-data", self,
				  "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
				  "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
				  NULL);

	/* only refine the apps which are shown, as there can be hundreds of
	 * them for short search terms; the new key is watched before the old
	 * one is unwatched, so a result watched again keeps a watcher */
	key = gs_store_watch_query (self->store, query, GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED,
				    gs_search_page_presort_cb, self, GS_QUERY_PRIORITY_FOCUS);
	gs_search_page_unwatch (self);
	self->watching = TRUE;
	if (g_strcmp0 (key, self->shown) != 0) {
		GS_UI_TRACE_EVENT ("load-start", "search");
		g_free (self->shown);
		self->shown = g_steal_pointer (&key);
	}

	/* A result loaded before is shown at once, and keeps its keys while
	 * it is loaded again. Otherwise show the spinner if this is a new
	 * search from scratch. But don’t immediately show it if we’re already
	 * showing some search results, as that could result in very briefly
	 * flashing the spinner before switching to the new results, which is
	 * jarring. */
	result = gs_state_lookup_result (gs_store_get_state (self->store), self->shown);
	if (result != NULL && result->loaded) {
		gs_search_page_refresh (self);
		return;
	}
	gs_search_page_waiting_cancel (self);
	if (g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->stack_search)), "no-search") == 0)
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "spinner");
	else
		self->waiting_id = g_timeout_add (250, gs_search_page_waiting_show_cb, self);
}

static void
gs_search_page_app_row_activated_cb (GtkListBox *list_box,
                                     GtkListBoxRow *row,
                                     GsSearchPage *self)
{
	GsApp *app;

	/* increase the maximum allowed, and re-request the search */
	if (!GS_IS_APP_ROW (row)) {
		self->max_results *= 4;
		gs_search_page_load (self);
		return;
	}

	app = gs_app_row_get_app (GS_APP_ROW (row));
	gs_shell_show_app (self->shell, app);
}

/**
 * gs_search_page_set_appid_to_show:
 *
 * Switch to the specified app id after loading the search results.
 **/
void
gs_search_page_set_appid_to_show (GsSearchPage *self, const gchar *appid)
{
	if (appid == self->appid_to_show ||
	    g_strcmp0 (appid, self->appid_to_show) == 0)
		return;

	g_free (self->appid_to_show);
	self->appid_to_show = g_strdup (appid);

	self->changed = TRUE;
}

const gchar *
gs_search_page_get_text (GsSearchPage *self)
{
	return self->value;
}

void
gs_search_page_set_text (GsSearchPage *self, const gchar *value)
{
	if (value == self->value ||
	    g_strcmp0 (value, self->value) == 0)
		return;

	g_free (self->value);
	self->value = g_strdup (value);

	/* Load immediately, when the page is active */
	if (self->value && gs_page_is_active (GS_PAGE (self)))
		gs_search_page_load (self);
	else
		self->changed = TRUE;
}

/**
 * gs_search_page_clear:
 * @self: a #GsSearchPage
 *
 * Clear the search page.
 *
 * This changes the view back to the initial one, clearing any existing search
 * results. It stops watching the results of the search.
 *
 * Since: 48
 */
void
gs_search_page_clear (GsSearchPage *self)
{
	g_return_if_fail (GS_IS_SEARCH_PAGE (self));

	gs_search_page_unwatch (self);
	gs_search_page_waiting_cancel (self);
	g_clear_pointer (&self->shown, g_free);
	g_clear_pointer (&self->value, g_free);
	g_clear_pointer (&self->walked_keys, g_ptr_array_unref);

	/* Reset the UI so we don’t show a glimpse of old search results when
	 * next switching to the search page. */
	gs_result_model_set_keys (self->model, NULL, 0);
	gs_search_page_set_more (self, 0);
	gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-search");
}

static void
gs_search_page_switch_to (GsPage *page)
{
	GsSearchPage *self = GS_SEARCH_PAGE (page);

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_SEARCH) {
		g_warning ("Called switch_to(search) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	/* watching the results shown again loads them only if a source
	 * changed while the page was hidden */
	if (self->value && (self->changed || !self->watching))
		gs_search_page_load (self);
}

static void
gs_search_page_switch_from (GsPage *page)
{
	GsSearchPage *self = GS_SEARCH_PAGE (page);

	gs_search_page_unwatch (self);
}

static GtkWidget *
gs_search_page_create_row_cb (gpointer item,
                              gpointer user_data)
{
	GsSearchPage *self = GS_SEARCH_PAGE (user_data);
	g_autoptr(GsApp) app = NULL;
	GtkWidget *app_row;

	/* the row saying how many more apps matched */
	if (GTK_IS_STRING_OBJECT (item)) {
		GtkWidget *w = gtk_label_new (gtk_string_object_get_string (item));

		gtk_widget_set_margin_bottom (w, 20);
		gtk_widget_set_margin_top (w, 20);
		gtk_widget_set_margin_start (w, 20);
		gtk_widget_set_margin_end (w, 20);
		gtk_widget_add_css_class (w, "dim-label");
		return w;
	}

	app = gs_store_dup_object (self->store, gs_app_handle_get_key (GS_APP_HANDLE (item)));
	if (app == NULL) {
		/* not reached: the store keeps the object of every key it
		 * was sent */
		GtkWidget *row = gtk_list_box_row_new ();

		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
		gtk_widget_set_visible (row, FALSE);
		return row;
	}

	app_row = gs_app_row_new (app);
	gs_app_row_set_store (GS_APP_ROW (app_row), self->store);
	gs_app_row_set_show_rating (GS_APP_ROW (app_row), TRUE);
	g_signal_connect (app_row, "button-clicked",
			  G_CALLBACK (gs_search_page_app_row_clicked_cb),
			  self);
	gs_app_row_set_size_groups (GS_APP_ROW (app_row),
				    self->sizegroup_name,
				    self->sizegroup_button_label,
				    self->sizegroup_button_image);
	return app_row;
}

/* The filters are part of the query: the page shows the results of the
 * new one. A hidden page watches the query of the new filters when it is
 * shown again (gs_search_page_switch_to()). */
static void
gs_search_page_filters_changed_cb (GSettings    *settings,
				   const gchar  *key,
				   GsSearchPage *self)
{
	if (self->value != NULL && self->watching)
		gs_search_page_load (self);
}

static gboolean
gs_search_page_setup (GsPage *page,
                      GsShell *shell,
                      GsPluginLoader *plugin_loader,
                      GCancellable *cancellable,
                      GError **error)
{
	GsSearchPage *self = GS_SEARCH_PAGE (page);
	g_autoptr(GListStore) models = NULL;
	g_autoptr(GtkFlattenListModel) rows = NULL;

	g_return_val_if_fail (GS_IS_SEARCH_PAGE (self), TRUE);

	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	self->cancellable = g_object_ref (cancellable);
	self->shell = shell;

	/* the rows of the result set, then the row saying how many more
	 * apps matched */
	self->model = gs_result_model_new (GS_TYPE_APP_HANDLE,
					   gs_store_handle_item_func,
					   g_object_ref (self->store), g_object_unref);
	self->more = g_list_store_new (GTK_TYPE_STRING_OBJECT);
	models = g_list_store_new (G_TYPE_LIST_MODEL);
	g_list_store_append (models, self->model);
	g_list_store_append (models, self->more);
	rows = gtk_flatten_list_model_new (G_LIST_MODEL (g_steal_pointer (&models)));
	gtk_list_box_bind_model (GTK_LIST_BOX (self->list_box_search), G_LIST_MODEL (rows),
				 gs_search_page_create_row_cb, self, NULL);

	self->committed_id = g_signal_connect (self->store, "committed",
					       G_CALLBACK (gs_search_page_store_committed_cb),
					       self);
	self->settings = g_settings_new ("org.gnome.software");
	g_signal_connect_object (self->settings, "changed::show-only-free-apps",
				 G_CALLBACK (gs_search_page_filters_changed_cb), self, 0);
	g_signal_connect_object (self->settings, "changed::show-only-verified-apps",
				 G_CALLBACK (gs_search_page_filters_changed_cb), self, 0);

	/* setup search */
	g_signal_connect (self->list_box_search, "row-activated",
			  G_CALLBACK (gs_search_page_app_row_activated_cb), self);
	return TRUE;
}

static void
gs_search_page_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
	GsSearchPage *self = GS_SEARCH_PAGE (object);

	switch ((GsSearchPageProperty) prop_id) {
	case PROP_VADJUSTMENT:
		g_value_set_object (value, gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_search)));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_search_page_set_property (GObject      *object,
                             guint         prop_id,
                             const GValue *value,
                             GParamSpec   *pspec)
{
	switch ((GsSearchPageProperty) prop_id) {
	case PROP_VADJUSTMENT:
		/* Not supported yet */
		g_assert_not_reached ();
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_search_page_dispose (GObject *object)
{
	GsSearchPage *self = GS_SEARCH_PAGE (object);

	g_clear_object (&self->sizegroup_name);
	g_clear_object (&self->sizegroup_button_label);
	g_clear_object (&self->sizegroup_button_image);

	gs_search_page_waiting_cancel (self);
	if (self->store != NULL) {
		gs_search_page_unwatch (self);
		g_clear_signal_handler (&self->committed_id, self->store);
	}
	g_clear_object (&self->model);
	g_clear_pointer (&self->walked_keys, g_ptr_array_unref);
	g_clear_object (&self->more);
	g_clear_object (&self->settings);
	g_clear_object (&self->store);
	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->cancellable);

	G_OBJECT_CLASS (gs_search_page_parent_class)->dispose (object);
}

static void
gs_search_page_finalize (GObject *object)
{
	GsSearchPage *self = GS_SEARCH_PAGE (object);

	g_free (self->appid_to_show);
	g_free (self->value);
	g_free (self->shown);

	G_OBJECT_CLASS (gs_search_page_parent_class)->finalize (object);
}

static void
gs_search_page_class_init (GsSearchPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_search_page_get_property;
	object_class->set_property = gs_search_page_set_property;
	object_class->dispose = gs_search_page_dispose;
	object_class->finalize = gs_search_page_finalize;

	page_class->switch_to = gs_search_page_switch_to;
	page_class->switch_from = gs_search_page_switch_from;
	page_class->setup = gs_search_page_setup;

	g_object_class_override_property (object_class, PROP_VADJUSTMENT, "vadjustment");

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-search-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsSearchPage, list_box_search);
	gtk_widget_class_bind_template_child (widget_class, GsSearchPage, scrolledwindow_search);
	gtk_widget_class_bind_template_child (widget_class, GsSearchPage, stack_search);
}

static void
gs_search_page_init (GsSearchPage *self)
{
	gtk_widget_init_template (GTK_WIDGET (self));

	self->sizegroup_name = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_label = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_image = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);

	self->max_results = GS_SEARCH_PAGE_MAX_RESULTS;
}

GsSearchPage *
gs_search_page_new (void)
{
	GsSearchPage *self;
	self = g_object_new (GS_TYPE_SEARCH_PAGE, NULL);
	return GS_SEARCH_PAGE (self);
}

#ifdef ENABLE_UI_TRACE
/* Adds what the page shows to the object being built, for the UI trace of
 * the flow tests */
void
gs_search_page_describe_ui (GsSearchPage *self,
                            JsonBuilder  *builder)
{
	GtkWidget *last;

	json_builder_set_member_name (builder, "stack");
	json_builder_add_string_value (builder, gtk_stack_get_visible_child_name (GTK_STACK (self->stack_search)));
	json_builder_set_member_name (builder, "rows");
	json_builder_begin_array (builder);
	for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_search);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row))
		gs_ui_trace_add_app_row (builder, row);
	json_builder_end_array (builder);

	/* the scroll position, and whether the row saying how many more
	 * matches there are is shown */
	json_builder_set_member_name (builder, "scroll");
	json_builder_add_int_value (builder, (gint64) gtk_adjustment_get_value (gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_search))));
	json_builder_set_member_name (builder, "more");
	last = gtk_widget_get_last_child (self->list_box_search);
	json_builder_add_boolean_value (builder, last != NULL && !GS_IS_APP_ROW (last));

	/* the IDs of the results shown, for sequences and predicates */
	json_builder_set_member_name (builder, "ids");
	json_builder_begin_array (builder);
	if (g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->stack_search)), "results") == 0) {
		for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_search);
		     row != NULL;
		     row = gtk_widget_get_next_sibling (row)) {
			if (GS_IS_APP_ROW (row))
				json_builder_add_string_value (builder, gs_app_get_id (gs_app_row_get_app (GS_APP_ROW (row))));
		}
	}
	json_builder_end_array (builder);
}

/* Returns the app of the result row for @id, which a click on the row
 * shows */
GsApp *
gs_search_page_find_app_ui (GsSearchPage *self,
                            const gchar  *id)
{
	for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_search);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row)) {
		GsApp *app;

		if (!GS_IS_APP_ROW (row))
			continue;
		app = gs_app_row_get_app (GS_APP_ROW (row));
		if (g_strcmp0 (gs_app_get_id (app), id) == 0)
			return app;
	}

	return NULL;
}
#endif  /* ENABLE_UI_TRACE */
