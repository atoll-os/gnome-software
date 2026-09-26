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
#include "gs-app-row.h"
#include "gs-ui-trace.h"

#define GS_SEARCH_PAGE_MAX_RESULTS	50

struct _GsSearchPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GCancellable		*cancellable;
	GCancellable		*search_cancellable;
	GtkSizeGroup		*sizegroup_name;
	GtkSizeGroup		*sizegroup_button_label;
	GtkSizeGroup		*sizegroup_button_image;
	GsShell			*shell;
	gchar			*appid_to_show;
	gchar			*value;
	guint			 waiting_id;
	guint			 max_results;
	guint			 stamp;
	gboolean		 changed;
	gboolean		 stale;  /* the plugins were reloaded since the search */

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

typedef struct {
	GsSearchPage *self;
	guint stamp;
	gboolean quiet;
} GetSearchData;

static void
gs_search_page_get_search_cb (GObject *source_object,
                              GAsyncResult *res,
                              gpointer user_data)
{
	guint i;
	g_autofree GetSearchData *search_data = user_data;
	GsApp *app;
	GsSearchPage *self = search_data->self;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	GtkWidget *app_row;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJobListApps) list_apps_job = NULL;
	GsAppList *list;

	/* different stamps means another search had been started before this one finished */
	if (search_data->stamp != self->stamp)
		return;

	/* don't do the delayed spinner */
	gs_search_page_waiting_cancel (self);

	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &list_apps_job, &error)) {
		if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		    g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			g_debug ("search cancelled");
			return;
		}
		g_warning ("failed to get search apps: %s", error->message);
		/* keep showing the results from before */
		if (search_data->quiet &&
		    g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->stack_search)), "results") == 0)
			return;
		if (self->value && self->value[0])
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-results");
		else
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-search");
		return;
	}

	list = gs_plugin_job_list_apps_get_result_list (list_apps_job);
	self->stale = FALSE;

	/* no results */
	if (gs_app_list_length (list) == 0) {
		g_debug ("no search results to show");
		if (self->value && self->value[0])
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-results");
		else
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "no-search");
		return;
	}

	/* remove old entries */
	gs_widget_remove_all (self->list_box_search, (GsRemoveFunc) gtk_list_box_remove);

	gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "results");
	for (i = 0; i < gs_app_list_length (list); i++) {
		app = gs_app_list_index (list, i);
		app_row = gs_app_row_new (app);
		gs_app_row_set_store (GS_APP_ROW (app_row), gs_plugin_loader_get_store (self->plugin_loader));
		gs_app_row_set_show_rating (GS_APP_ROW (app_row), TRUE);
		g_signal_connect (app_row, "button-clicked",
				  G_CALLBACK (gs_search_page_app_row_clicked_cb),
				  self);
		gtk_list_box_append (GTK_LIST_BOX (self->list_box_search), app_row);
		gs_app_row_set_size_groups (GS_APP_ROW (app_row),
					    self->sizegroup_name,
					    self->sizegroup_button_label,
					    self->sizegroup_button_image);
		gtk_widget_set_visible (app_row, TRUE);
	}

	/* too many results */
	if (gs_app_list_has_flag (list, GS_APP_LIST_FLAG_IS_TRUNCATED)) {
		GtkWidget *w = gtk_label_new (NULL);
		g_autofree gchar *str = NULL;

		/* TRANSLATORS: this is when there are too many search results
		 * to show in in the search page */
		str = g_strdup_printf (ngettext("%u more match",
		                                "%u more matches",
		                                gs_app_list_get_size_peak (list) - gs_app_list_length (list)),
		                       gs_app_list_get_size_peak (list) - gs_app_list_length (list));
		gtk_label_set_label (GTK_LABEL (w), str);
		gtk_widget_set_margin_bottom (w, 20);
		gtk_widget_set_margin_top (w, 20);
		gtk_widget_set_margin_start (w, 20);
		gtk_widget_set_margin_end (w, 20);
		gtk_widget_add_css_class (w, "dim-label");
		gtk_list_box_append (GTK_LIST_BOX (self->list_box_search), w);
		gtk_widget_set_visible (w, TRUE);
	} else {
		/* reset to default */
		self->max_results = GS_SEARCH_PAGE_MAX_RESULTS;
	}

	if (self->appid_to_show != NULL) {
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

/* When @quiet is set, the search is done again for the shown results, and they
 * are kept as they are until the new ones are ready. */
static void
gs_search_page_load (GsSearchPage *self,
                     gboolean      quiet)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };
	g_autofree GetSearchData *search_data = NULL;

	self->changed = FALSE;
	GS_UI_TRACE_EVENT ("load-start", "search");

	/* cancel any pending searches */
	g_cancellable_cancel (self->search_cancellable);
	g_clear_object (&self->search_cancellable);
	self->search_cancellable = g_cancellable_new ();
	self->stamp++;

	/* Show the spinner if this is a new search from scratch. But don’t
	 * immediately show it if we’re already showing some search results, as
	 * that could result in very briefly flashing the spinner before
	 * switching to the new results, which is jarring. */
	if (!quiet) {
		gs_search_page_waiting_cancel (self);
		if (g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->stack_search)), "no-search") == 0)
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_search), "spinner");
		else
			self->waiting_id = g_timeout_add (250, gs_search_page_waiting_show_cb, self);
	}

	/* search for apps */
	search_data = g_new0 (GetSearchData, 1);
	search_data->self = self;
	search_data->stamp = self->stamp;
	search_data->quiet = quiet;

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
	 * them for short search terms */
	plugin_job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE |
						  GS_PLUGIN_LIST_APPS_FLAGS_REFINE_AS_NEEDED);
	gs_plugin_job_list_apps_set_presort_func (GS_PLUGIN_JOB_LIST_APPS (plugin_job),
						  gs_search_page_presort_cb, self);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->search_cancellable,
					    gs_search_page_get_search_cb,
					    g_steal_pointer (&search_data));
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
		gs_search_page_load (self, FALSE);
		return;
	}

	app = gs_app_row_get_app (GS_APP_ROW (row));
	gs_shell_show_app (self->shell, app);
}

static void
gs_search_page_reload (GsPage *page)
{
	GsSearchPage *self = GS_SEARCH_PAGE (page);

	if (self->value == NULL)
		return;

	/* search again only when the results are shown */
	self->stale = TRUE;
	if (gs_page_is_active (page))
		gs_search_page_load (self, TRUE);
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
		gs_search_page_load (self, FALSE);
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
 * results. It cancels any ongoing searches.
 *
 * Since: 48
 */
void
gs_search_page_clear (GsSearchPage *self)
{
	g_return_if_fail (GS_IS_SEARCH_PAGE (self));

	g_cancellable_cancel (self->search_cancellable);
	g_clear_object (&self->search_cancellable);
	g_clear_pointer (&self->value, g_free);

	/* Reset the UI so we don’t show a glimpse of old search results when
	 * next switching to the search page. */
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

	if (self->value && self->changed)
		gs_search_page_load (self, FALSE);
	else if (self->value && self->stale)
		gs_search_page_load (self, TRUE);
}

static void
gs_search_page_switch_from (GsPage *page)
{
	GsSearchPage *self = GS_SEARCH_PAGE (page);

	g_cancellable_cancel (self->search_cancellable);
	g_clear_object (&self->search_cancellable);
}

static void
gs_search_page_cancel_cb (GCancellable *cancellable,
                          GsSearchPage *self)
{
	g_cancellable_cancel (self->search_cancellable);
}

static void
gs_search_page_app_installed (GsPage *page, GsApp *app)
{
	gs_search_page_reload (page);
}

static void
gs_search_page_app_removed (GsPage *page, GsApp *app)
{
	gs_search_page_reload (page);
}

static gboolean
gs_search_page_setup (GsPage *page,
                      GsShell *shell,
                      GsPluginLoader *plugin_loader,
                      GCancellable *cancellable,
                      GError **error)
{
	GsSearchPage *self = GS_SEARCH_PAGE (page);

	g_return_val_if_fail (GS_IS_SEARCH_PAGE (self), TRUE);

	self->plugin_loader = g_object_ref (plugin_loader);
	self->cancellable = g_object_ref (cancellable);
	self->shell = shell;

	/* connect the cancellables */
	g_cancellable_connect (self->cancellable,
			       G_CALLBACK (gs_search_page_cancel_cb),
			       self, NULL);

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

	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->cancellable);
	g_clear_object (&self->search_cancellable);

	G_OBJECT_CLASS (gs_search_page_parent_class)->dispose (object);
}

static void
gs_search_page_finalize (GObject *object)
{
	GsSearchPage *self = GS_SEARCH_PAGE (object);

	g_free (self->appid_to_show);
	g_free (self->value);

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

	page_class->app_installed = gs_search_page_app_installed;
	page_class->app_removed = gs_search_page_app_removed;
	page_class->switch_to = gs_search_page_switch_to;
	page_class->switch_from = gs_search_page_switch_from;
	page_class->reload = gs_search_page_reload;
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
