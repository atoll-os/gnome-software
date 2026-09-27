/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <string.h>
#include <glib/gi18n.h>

#include "gs-shell.h"
#include "gs-installed-page.h"
#include "gs-common.h"
#include "gs-app-row.h"
#include "gs-derive.h"
#include "gs-result-model.h"
#include "gs-store.h"
#include "gs-utils.h"
#include "gs-ui-trace.h"

typedef enum {
	GS_UPDATE_LIST_SECTION_INSTALLING_AND_REMOVING,
	GS_UPDATE_LIST_SECTION_REMOVABLE_APPS,
	GS_UPDATE_LIST_SECTION_SYSTEM_APPS,
	GS_UPDATE_LIST_SECTION_ADDONS,
	GS_UPDATE_LIST_SECTION_WEB_APPS,
	GS_UPDATE_LIST_SECTION_LAST
} GsInstalledPageSection;

/* What the page keeps of an app it shows (ARCHITECTURE.md, 9.1): the
 * facts its section and its place are computed from, memoised per record
 * and object, and its one row, which moves between the sections. */
typedef struct {
	GRefString		*key;		/* (owned) */
	GsAppRecord		*record;	/* (owned) (nullable) */
	GsApp			*app;		/* (owned) (nullable), the object the row shows */
	gchar			*sort_key;	/* (owned), of @record and @app */
	gboolean		 shown;		/* whether the page shows the app at all */
	GsInstalledPageSection	 section;	/* where it is */
	guint			 rank;		/* its operation, within the section */
	GtkWidget		*row;		/* (owned) (nullable) */
	gboolean		 leaving;	/* its row is being unrevealed */
	gboolean		 gone;		/* its row was unrevealed */
	gboolean		 placed;	/* in a section after the last refresh */
} Entry;

struct _GsInstalledPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GsStore			*store;
	gulong			 committed_id;
	GCancellable		*cancellable;
	GsAppQuery		*query;		/* (owned), the installed apps: watched at
						 * BACKGROUND since setup, and at FOCUS
						 * while the page is shown (ARCHITECTURE.md, 9.5) */
	gchar			*query_key;	/* (owned) */
	gboolean		 watching_focus;
	gboolean		 result_loading;	/* for the load-start trace edge */
	GtkSizeGroup		*sizegroup_name;
	GtkSizeGroup		*sizegroup_button_label;
	GtkSizeGroup		*sizegroup_button_image;
	GsShell			*shell;
	GSettings		*settings;
	gboolean		 is_narrow;

	GHashTable		*entries;	/* (owned) GRefString key → (owned) Entry */
	GsResultModel		*models[GS_UPDATE_LIST_SECTION_LAST];

	GtkWidget		*group_install_in_progress;
	GtkWidget		*group_install_apps;
	GtkWidget		*group_install_system_apps;
	GtkWidget		*group_install_addons;
	GtkWidget		*group_install_web_apps;

	GtkWidget		*list_box_install_in_progress;
	GtkWidget		*list_box_install_apps;
	GtkWidget		*list_box_install_system_apps;
	GtkWidget		*list_box_install_addons;
	GtkWidget		*list_box_install_web_apps;
	GtkWidget		*scrolledwindow_install;
	GtkWidget		*stack_install;
};

G_DEFINE_TYPE (GsInstalledPage, gs_installed_page, GS_TYPE_PAGE)

typedef enum {
	PROP_IS_NARROW = 1,
	/* Overrides: */
	PROP_VADJUSTMENT,
	PROP_TITLE,
} GsInstalledPageProperty;

static GParamSpec *obj_props[PROP_IS_NARROW + 1] = { NULL, };

static void gs_installed_page_refresh (GsInstalledPage *self);

static void
entry_free (Entry *entry)
{
	g_ref_string_release (entry->key);
	g_clear_pointer (&entry->record, gs_app_record_unref);
	g_clear_object (&entry->app);
	g_free (entry->sort_key);
	g_clear_object (&entry->row);
	g_free (entry);
}

static GtkWidget *
gs_installed_page_get_group (GsInstalledPage        *self,
			     GsInstalledPageSection  section)
{
	switch (section) {
	case GS_UPDATE_LIST_SECTION_INSTALLING_AND_REMOVING:
		return self->group_install_in_progress;
	case GS_UPDATE_LIST_SECTION_REMOVABLE_APPS:
		return self->group_install_apps;
	case GS_UPDATE_LIST_SECTION_SYSTEM_APPS:
		return self->group_install_system_apps;
	case GS_UPDATE_LIST_SECTION_ADDONS:
		return self->group_install_addons;
	case GS_UPDATE_LIST_SECTION_WEB_APPS:
		return self->group_install_web_apps;
	case GS_UPDATE_LIST_SECTION_LAST:
	default:
		break;
	}
	g_return_val_if_reached (NULL);
}

static GtkWidget *
gs_installed_page_get_list_box (GsInstalledPage        *self,
				GsInstalledPageSection  section)
{
	switch (section) {
	case GS_UPDATE_LIST_SECTION_INSTALLING_AND_REMOVING:
		return self->list_box_install_in_progress;
	case GS_UPDATE_LIST_SECTION_REMOVABLE_APPS:
		return self->list_box_install_apps;
	case GS_UPDATE_LIST_SECTION_SYSTEM_APPS:
		return self->list_box_install_system_apps;
	case GS_UPDATE_LIST_SECTION_ADDONS:
		return self->list_box_install_addons;
	case GS_UPDATE_LIST_SECTION_WEB_APPS:
		return self->list_box_install_web_apps;
	case GS_UPDATE_LIST_SECTION_LAST:
	default:
		break;
	}
	g_return_val_if_reached (NULL);
}

/* The section of an app by its stable facts; an app with an operation is
 * in the "in progress" section instead (ARCHITECTURE.md, 9.1). */
static GsInstalledPageSection
gs_installed_page_get_app_section (GsApp *app)
{
	AsComponentKind kind = gs_app_get_kind (app);

	if (kind == AS_COMPONENT_KIND_DESKTOP_APP) {
		if (gs_app_has_quirk (app, GS_APP_QUIRK_COMPULSORY))
			return GS_UPDATE_LIST_SECTION_SYSTEM_APPS;
		return GS_UPDATE_LIST_SECTION_REMOVABLE_APPS;
	}

	if (kind == AS_COMPONENT_KIND_WEB_APP)
		return GS_UPDATE_LIST_SECTION_WEB_APPS;

	return GS_UPDATE_LIST_SECTION_ADDONS;
}

/* The place of an app with an operation in the "in progress" section, or 0
 * if it has none: downloading, installing, queued, removing, pending. */
static guint
gs_installed_page_get_state_rank (GsAppState state)
{
	switch (state) {
	case GS_APP_STATE_DOWNLOADING:
		return 1;
	case GS_APP_STATE_INSTALLING:
		return 2;
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
		return 3;
	case GS_APP_STATE_REMOVING:
		return 4;
	case GS_APP_STATE_PENDING_INSTALL:
	case GS_APP_STATE_PENDING_REMOVE:
		return 5;
	default:
		return 0;
	}
}

static void
gs_installed_page_app_row_activated_cb (GtkListBox *list_box,
                                        GtkListBoxRow *row,
                                        GsInstalledPage *self)
{
	GsApp *app;
	app = gs_app_row_get_app (GS_APP_ROW (row));
	gs_shell_show_app (self->shell, app);
}

static void
gs_installed_page_app_remove_cb (GsAppRow *app_row,
                                 GsInstalledPage *self)
{
	GsApp *app;

	app = gs_app_row_get_app (app_row);
	gs_page_remove_app (GS_PAGE (self), app, self->cancellable);
}

static gboolean
should_show_installed_size (GsInstalledPage *self)
{
	return g_settings_get_boolean (self->settings,
				       "installed-page-show-size");
}

static gboolean
gs_installed_page_is_actual_app (GsApp *app)
{
	switch (gs_app_get_kind (app)) {
	case AS_COMPONENT_KIND_OPERATING_SYSTEM:
	case AS_COMPONENT_KIND_CODEC:
	case AS_COMPONENT_KIND_FONT:
		/* an OS upgrade is scheduled and cancelled in GsUpgradeBanner */
		return FALSE;
	default:
		break;
	}

	if (gs_app_get_description (app) != NULL)
		return TRUE;

	/* special snowflake */
	if (g_strcmp0 (gs_app_get_id (app), "google-chrome.desktop") == 0)
		return TRUE;

	/* web apps sometimes don't have descriptions */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_WEB_APP)
		return TRUE;

	g_debug ("%s is not an actual app", gs_app_get_unique_id (app));
	return FALSE;
}

/**
 * gs_installed_page_get_app_sort_key:
 *
 * Get a sort key to achive this:
 *
 * 1. kind:normal apps
 * 2. kind:system apps
 *
 * Within each of these groups, they are sorted by name. The operation of
 * an app is compared before the key, see gs_installed_page_get_state_rank().
 **/
static gchar *
gs_installed_page_get_app_sort_key (GsApp *app)
{
	GString *key;
	g_autofree gchar *sort_name = NULL;

	key = g_string_sized_new (64);

	/* sort apps by kind */
	switch (gs_app_get_kind (app)) {
	case AS_COMPONENT_KIND_DESKTOP_APP:
		g_string_append (key, "2:");
		break;
	case AS_COMPONENT_KIND_WEB_APP:
		g_string_append (key, "3:");
		break;
	case AS_COMPONENT_KIND_RUNTIME:
		g_string_append (key, "4:");
		break;
	case AS_COMPONENT_KIND_ADDON:
		g_string_append (key, "5:");
		break;
	case AS_COMPONENT_KIND_CODEC:
		g_string_append (key, "6:");
		break;
	case AS_COMPONENT_KIND_FONT:
		g_string_append (key, "6:");
		break;
	case AS_COMPONENT_KIND_INPUT_METHOD:
		g_string_append (key, "7:");
		break;
	default:
		if (gs_app_get_special_kind (app) == GS_APP_SPECIAL_KIND_OS_UPDATE)
			g_string_append (key, "1:");
		else
			g_string_append (key, "8:");
		break;
	}

	/* sort normal, compulsory */
	if (!gs_app_has_quirk (app, GS_APP_QUIRK_COMPULSORY))
		g_string_append (key, "1:");
	else
		g_string_append (key, "2:");

	/* finally, sort by short name */
	if (gs_app_get_name (app) != NULL) {
		sort_name = gs_utils_sort_key (gs_app_get_name (app));
		g_string_append (key, sort_name);
	}

	return g_string_free (key, FALSE);
}

static gint
entry_compare (gconstpointer a,
	       gconstpointer b)
{
	const Entry *e1 = *(const Entry **) a;
	const Entry *e2 = *(const Entry **) b;

	if (e1->rank != e2->rank)
		return (e1->rank < e2->rank) ? -1 : 1;
	return g_strcmp0 (e1->sort_key, e2->sort_key);
}

static void
row_unrevealed_cb (GsAppRow        *row,
		   GsInstalledPage *self)
{
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		Entry *entry = value;

		if (entry->row != GTK_WIDGET (row))
			continue;
		entry->leaving = FALSE;
		entry->gone = TRUE;
		break;
	}
	gs_installed_page_refresh (self);
}

/* Makes the row of the key of @item, or hands back the row it had in
 * another section (called by the list boxes for keys entering them) */
static GtkWidget *
gs_installed_page_create_row_cb (gpointer item,
				 gpointer user_data)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (user_data);
	Entry *entry = g_hash_table_lookup (self->entries, gs_app_handle_get_key (GS_APP_HANDLE (item)));
	GtkWidget *app_row;

	g_assert (entry != NULL);
	if (entry->row != NULL)
		return g_object_ref (entry->row);

	GS_UI_TRACE_EVENT ("row-created", "installed");

	app_row = g_object_new (GS_TYPE_APP_ROW,
				"app", entry->app,
				"show-buttons", TRUE,
				"show-installed-size", !gs_app_has_quirk (entry->app, GS_APP_QUIRK_COMPULSORY) && should_show_installed_size (self),
				NULL);
	gs_app_row_set_store (GS_APP_ROW (app_row), self->store);

	g_signal_connect (app_row, "button-clicked",
			  G_CALLBACK (gs_installed_page_app_remove_cb), self);
	g_signal_connect_object (app_row, "unrevealed",
				 G_CALLBACK (row_unrevealed_cb), self, 0);

	gs_app_row_set_size_groups (GS_APP_ROW (app_row),
				    self->sizegroup_name,
				    self->sizegroup_button_label,
				    self->sizegroup_button_image);

	gs_app_row_set_show_description (GS_APP_ROW (app_row), FALSE);
	gs_app_row_set_show_origin (GS_APP_ROW (app_row), FALSE);
	g_object_bind_property (self, "is-narrow", app_row, "is-narrow", G_BINDING_SYNC_CREATE);

	entry->row = g_object_ref_sink (app_row);
	return g_object_ref (app_row);
}

static GObject *
gs_installed_page_model_item_cb (GRefString *key,
				 gpointer    user_data)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (user_data);

	return G_OBJECT (gs_store_get_handle (self->store, key));
}

/* Brings the facts of @entry up to date; they are computed again only
 * when its record or its object changed */
static void
entry_update (GsInstalledPage *self,
	      Entry           *entry,
	      const GsState   *state)
{
	const GsAppRecord *record = gs_state_lookup_record (state, entry->key);
	g_autoptr(GsApp) app = gs_store_dup_object (self->store, entry->key);
	const GsJobRecord *job;
	const GsOpState *op = NULL;

	if (app == NULL && entry->app != NULL)
		app = g_object_ref (entry->app);
	if (app == NULL) {
		entry->shown = FALSE;
		return;
	}

	if (record != entry->record || app != entry->app || entry->sort_key == NULL) {
		g_clear_pointer (&entry->record, gs_app_record_unref);
		if (record != NULL)
			entry->record = gs_app_record_ref ((GsAppRecord *) record);
		g_set_object (&entry->app, app);
		g_free (entry->sort_key);
		entry->sort_key = gs_installed_page_get_app_sort_key (app);
		entry->shown = gs_installed_page_is_actual_app (app);
		if (entry->row != NULL) {
			gs_app_row_set_app (GS_APP_ROW (entry->row), app);
			gs_app_row_set_show_installed_size (GS_APP_ROW (entry->row),
							    !gs_app_has_quirk (app, GS_APP_QUIRK_COMPULSORY) &&
							    should_show_installed_size (self));
		}
	}

	/* a leaving row keeps its place until it is gone */
	if (entry->leaving)
		return;

	job = gs_state_lookup_job_for_key (state, entry->key, &op);
	entry->rank = gs_installed_page_get_state_rank (gs_compute_state (record, job, op));
	entry->section = (entry->rank > 0) ? GS_UPDATE_LIST_SECTION_INSTALLING_AND_REMOVING
					   : gs_installed_page_get_app_section (app);
}

typedef struct {
	const GsState	*state;
	GHashTable	*wanted;	/* (element-type GRefString) */
} CollectJobsData;

/* The apps being installed or removed are shown, installed or not */
static void
collect_job_keys_cb (gpointer key,
		     gpointer value,
		     gpointer user_data)
{
	const GsJobRecord *job = value;
	CollectJobsData *data = user_data;

	if (job->kind != GS_JOB_KIND_INSTALL && job->kind != GS_JOB_KIND_UNINSTALL)
		return;
	for (guint i = 0; i < job->keys->len; i++) {
		GRefString *k = g_ptr_array_index (job->keys, i);

		if (gs_state_lookup_job_for_key (data->state, k, NULL) != NULL)
			g_hash_table_add (data->wanted, k);
	}
}

/* Shows the installed apps of the store (ARCHITECTURE.md, 9.5): the
 * sections are computed from the result set and the job table, and each
 * section's model changes by keyed diffs, so rows stay while their app
 * stays, and move with it between the sections. */
static void
gs_installed_page_refresh (GsInstalledPage *self)
{
	const GsState *state = gs_store_get_state (self->store);
	const GsResultSet *result = gs_state_lookup_result (state, GS_QUERY_INSTALLED);
	g_autoptr(GHashTable) wanted = g_hash_table_new (g_direct_hash, g_direct_equal);
	GPtrArray *sections[GS_UPDATE_LIST_SECTION_LAST];
	CollectJobsData data = { state, wanted };
	GHashTableIter iter;
	gpointer key, value;
	gboolean is_loading;
	GsResultStatus status = (result != NULL) ? gs_result_set_get_status (result) : GS_RESULT_STATUS_LOADING;

	/* the store loads the query itself, whenever it is watched and out
	 * of date (9.5); this is the same edge the page's own load used to
	 * trace when it dispatched the job itself */
	is_loading = status == GS_RESULT_STATUS_LOADING || status == GS_RESULT_STATUS_REFRESHING;
	if (is_loading && !self->result_loading)
		GS_UI_TRACE_EVENT ("load-start", "installed");
	self->result_loading = is_loading;

	/* a spinner only until the first load returned (9.5) */
	if (result == NULL || gs_result_set_get_status (result) == GS_RESULT_STATUS_LOADING)
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_install), "spinner");
	else
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_install), "view");

	for (guint i = 0; result != NULL && i < result->keys->len; i++)
		g_hash_table_add (wanted, g_ptr_array_index (result->keys, i));
	gs_state_foreach_job (state, collect_job_keys_cb, &data);

	/* apps which left: their rows are unrevealed first */
	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		Entry *entry = value;

		if (g_hash_table_contains (wanted, key) || entry->leaving || entry->gone)
			continue;
		if (entry->placed && entry->row != NULL && gtk_widget_get_parent (entry->row) != NULL) {
			entry->leaving = TRUE;
			gs_app_row_unreveal (GS_APP_ROW (entry->row));
		} else {
			entry->gone = TRUE;
		}
	}

	g_hash_table_iter_init (&iter, wanted);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		Entry *entry = g_hash_table_lookup (self->entries, key);

		if (entry == NULL) {
			entry = g_new0 (Entry, 1);
			entry->key = g_ref_string_acquire (key);
			g_hash_table_insert (self->entries, entry->key, entry);
		}
		entry_update (self, entry, state);
	}

	/* the sections, sorted */
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++)
		sections[i] = g_ptr_array_new ();
	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		Entry *entry = value;

		entry->placed = entry->leaving || (!entry->gone && entry->shown);
		if (entry->placed)
			g_ptr_array_add (sections[entry->section], entry);
	}

	/* keys leave their old sections before they enter new ones, so a
	 * moved row is free to be put into its new list box; a gone row is
	 * taken out, and a new one made if its app came back */
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++) {
		GsResultModel *model = self->models[i];
		g_autoptr(GPtrArray) kept = g_ptr_array_new ();

		for (guint j = 0; j < g_list_model_get_n_items (G_LIST_MODEL (model)); j++) {
			GRefString *k = gs_result_model_get_key (model, j);
			Entry *entry = g_hash_table_lookup (self->entries, k);

			if (entry != NULL && entry->placed && entry->section == i)
				g_ptr_array_add (kept, k);
		}
		gs_result_model_set_keys (model, (GRefString **) kept->pdata, kept->len);
	}

	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		Entry *entry = value;

		if (!entry->gone)
			continue;
		if (g_hash_table_contains (wanted, key)) {
			/* back after its row went: it gets a new one */
			entry->gone = FALSE;
			g_clear_object (&entry->row);
			entry->placed = entry->shown;
			if (entry->placed)
				g_ptr_array_add (sections[entry->section], entry);
			continue;
		}
		g_hash_table_iter_remove (&iter);
	}

	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++) {
		g_autoptr(GPtrArray) keys = g_ptr_array_sized_new (sections[i]->len);

		g_ptr_array_sort (sections[i], entry_compare);
		for (guint j = 0; j < sections[i]->len; j++)
			g_ptr_array_add (keys, ((Entry *) g_ptr_array_index (sections[i], j))->key);
		gs_result_model_set_keys (self->models[i], (GRefString **) keys->pdata, keys->len);
		gtk_widget_set_visible (gs_installed_page_get_group (self, i), keys->len > 0);
		g_ptr_array_unref (sections[i]);
	}
}

static void
gs_installed_page_store_committed_cb (GsStore         *store,
				      GsCommit        *commit,
				      GsInstalledPage *self)
{
	gboolean relevant = commit->changes->job_kinds != 0;

	for (guint i = 0; !relevant && i < commit->changes->queries->len; i++)
		relevant = g_str_equal (g_ptr_array_index (commit->changes->queries, i), GS_QUERY_INSTALLED);
	for (guint i = 0; !relevant && i < commit->changes->keys->len; i++)
		relevant = g_hash_table_contains (self->entries, g_ptr_array_index (commit->changes->keys, i));
	if (relevant)
		gs_installed_page_refresh (self);
}

static gboolean
filter_app_kinds_cb (GsApp    *app,
                     gpointer  user_data)
{
	/* Remove invalid apps. */
	if (!gs_plugin_loader_app_is_valid (app, GS_PLUGIN_REFINE_FLAGS_NONE))
		return FALSE;

	switch (gs_app_get_kind (app)) {
	case AS_COMPONENT_KIND_OPERATING_SYSTEM:
	case AS_COMPONENT_KIND_CODEC:
	case AS_COMPONENT_KIND_FONT:
		g_debug ("app invalid as %s: %s",
			 as_component_kind_to_string (gs_app_get_kind (app)),
			 gs_app_get_unique_id (app));
		return FALSE;
	default:
		return TRUE;
	}
}

static GsPluginRefineRequireFlags
gs_installed_page_get_refine_require_flags (GsInstalledPage *self)
{
	GsPluginRefineRequireFlags flags;

	flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_HISTORY |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN_HOSTNAME |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_PROVENANCE |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_CATEGORIES |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING;

	if (should_show_installed_size (self))
		flags |= GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE;

	return flags;
}

static void
gs_installed_page_switch_to (GsPage *page)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (page);
	g_autofree gchar *key = NULL;

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_INSTALLED) {
		g_warning ("Called switch_to(installed) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	gs_grab_focus_when_mapped (self->scrolledwindow_install);

	/* the reducer loads the query when it is out of date and not being
	 * loaded again (ARCHITECTURE.md, 9.5); it is watched at BACKGROUND
	 * since setup, so this only raises the priority while shown */
	key = gs_store_watch_query (self->store, self->query, GS_PLUGIN_LIST_APPS_FLAGS_NONE,
				    NULL, NULL, GS_QUERY_PRIORITY_FOCUS);
	self->watching_focus = TRUE;
}

static void
gs_installed_page_switch_from (GsPage *page)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (page);

	if (!self->watching_focus)
		return;
	gs_store_unwatch_query (self->store, self->query_key, GS_QUERY_PRIORITY_FOCUS);
	self->watching_focus = FALSE;
}

static gboolean
gs_installed_page_setup (GsPage *page,
                         GsShell *shell,
                         GsPluginLoader *plugin_loader,
                         GCancellable *cancellable,
                         GError **error)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (page);

	g_return_val_if_fail (GS_IS_INSTALLED_PAGE (self), TRUE);

	self->shell = shell;
	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	self->cancellable = g_object_ref (cancellable);

	/* one model per section, over the keys of the installed apps */
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++) {
		self->models[i] = gs_result_model_new (GS_TYPE_APP_HANDLE,
						       gs_installed_page_model_item_cb,
						       self, NULL);
		gtk_list_box_bind_model (GTK_LIST_BOX (gs_installed_page_get_list_box (self, i)),
					 G_LIST_MODEL (self->models[i]),
					 gs_installed_page_create_row_cb,
					 self, NULL);
	}

	self->committed_id = g_signal_connect (self->store, "committed",
					       G_CALLBACK (gs_installed_page_store_committed_cb),
					       self);

	/* watched for the page's whole lifetime, at BACKGROUND priority: the
	 * reducer loads it once and keeps it live (ARCHITECTURE.md, 9.5),
	 * which is also what used to run at startup (gs-shell.c's
	 * change_mode_idle()); switch_to() raises it to FOCUS while shown */
	self->query = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE,
					"refine-require-flags", gs_installed_page_get_refine_require_flags (self),
					"filter-func", filter_app_kinds_cb,
					NULL);
	self->query_key = gs_store_watch_query (self->store, self->query, GS_PLUGIN_LIST_APPS_FLAGS_NONE,
						NULL, NULL, GS_QUERY_PRIORITY_BACKGROUND);

	gs_installed_page_refresh (self);
	return TRUE;
}

static void
gs_installed_page_get_property (GObject    *object,
                                guint       prop_id,
                                GValue     *value,
                                GParamSpec *pspec)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (object);

	switch ((GsInstalledPageProperty) prop_id) {
	case PROP_IS_NARROW:
		g_value_set_boolean (value, gs_installed_page_get_is_narrow (self));
		break;
	case PROP_VADJUSTMENT:
		g_value_set_object (value, gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_install)));
		break;
	case PROP_TITLE:
		/* Translators: This is in the context of a list of apps which are installed on the system. */
		g_value_set_string (value, C_("List of installed apps", "Installed"));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_installed_page_set_property (GObject      *object,
                                guint         prop_id,
                                const GValue *value,
                                GParamSpec   *pspec)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (object);

	switch ((GsInstalledPageProperty) prop_id) {
	case PROP_IS_NARROW:
		gs_installed_page_set_is_narrow (self, g_value_get_boolean (value));
		break;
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
gs_installed_page_dispose (GObject *object)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (object);

	g_clear_object (&self->sizegroup_name);
	g_clear_object (&self->sizegroup_button_label);
	g_clear_object (&self->sizegroup_button_image);

	if (self->store != NULL && self->query_key != NULL) {
		if (self->watching_focus) {
			gs_store_unwatch_query (self->store, self->query_key, GS_QUERY_PRIORITY_FOCUS);
			self->watching_focus = FALSE;
		}
		gs_store_unwatch_query (self->store, self->query_key, GS_QUERY_PRIORITY_BACKGROUND);
	}
	g_clear_pointer (&self->query_key, g_free);
	g_clear_object (&self->query);

	if (self->store != NULL)
		g_clear_signal_handler (&self->committed_id, self->store);
	g_clear_object (&self->store);
	g_clear_pointer (&self->entries, g_hash_table_unref);
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++)
		g_clear_object (&self->models[i]);

	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->cancellable);
	g_clear_object (&self->settings);

	G_OBJECT_CLASS (gs_installed_page_parent_class)->dispose (object);
}

static void
gs_installed_page_class_init (GsInstalledPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_installed_page_get_property;
	object_class->set_property = gs_installed_page_set_property;
	object_class->dispose = gs_installed_page_dispose;

	page_class->switch_to = gs_installed_page_switch_to;
	page_class->switch_from = gs_installed_page_switch_from;
	page_class->setup = gs_installed_page_setup;

	/**
	 * GsInstalledPage:is-narrow:
	 *
	 * Whether the page is in narrow mode.
	 *
	 * In narrow mode, the page will take up less horizontal space, doing so
	 * by e.g. using icons rather than labels in buttons. This is needed to
	 * keep the UI useable on small form-factors like smartphones.
	 *
	 * Since: 41
	 */
	obj_props[PROP_IS_NARROW] =
		g_param_spec_boolean ("is-narrow", NULL, NULL,
				      FALSE,
				      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	g_object_class_override_property (object_class, PROP_VADJUSTMENT, "vadjustment");
	g_object_class_override_property (object_class, PROP_TITLE, "title");

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-installed-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, group_install_in_progress);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, group_install_apps);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, group_install_system_apps);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, group_install_addons);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, group_install_web_apps);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, list_box_install_in_progress);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, list_box_install_apps);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, list_box_install_system_apps);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, list_box_install_addons);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, list_box_install_web_apps);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, scrolledwindow_install);
	gtk_widget_class_bind_template_child (widget_class, GsInstalledPage, stack_install);

	gtk_widget_class_bind_template_callback (widget_class, gs_installed_page_app_row_activated_cb);
}

static void
gs_installed_page_init (GsInstalledPage *self)
{
	gtk_widget_init_template (GTK_WIDGET (self));

	self->sizegroup_name = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_label = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_image = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);

	self->settings = g_settings_new ("org.gnome.software");
	self->entries = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       NULL, (GDestroyNotify) entry_free);
}

/**
 * gs_installed_page_get_is_narrow:
 * @self: a #GsInstalledPage
 *
 * Get the value of #GsInstalledPage:is-narrow.
 *
 * Returns: %TRUE if the page is in narrow mode, %FALSE otherwise
 *
 * Since: 41
 */
gboolean
gs_installed_page_get_is_narrow (GsInstalledPage *self)
{
	g_return_val_if_fail (GS_IS_INSTALLED_PAGE (self), FALSE);

	return self->is_narrow;
}

/**
 * gs_installed_page_set_is_narrow:
 * @self: a #GsInstalledPage
 * @is_narrow: %TRUE to set the page in narrow mode, %FALSE otherwise
 *
 * Set the value of #GsInstalledPage:is-narrow.
 *
 * Since: 41
 */
void
gs_installed_page_set_is_narrow (GsInstalledPage *self, gboolean is_narrow)
{
	g_return_if_fail (GS_IS_INSTALLED_PAGE (self));

	is_narrow = !!is_narrow;

	if (self->is_narrow == is_narrow)
		return;

	self->is_narrow = is_narrow;
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_IS_NARROW]);
}

GsInstalledPage *
gs_installed_page_new (void)
{
	GsInstalledPage *self;
	self = g_object_new (GS_TYPE_INSTALLED_PAGE, NULL);
	return GS_INSTALLED_PAGE (self);
}

#ifdef ENABLE_UI_TRACE
static void
gs_installed_page_describe_section_ui (JsonBuilder *builder,
                                       const gchar *name,
                                       GtkWidget   *group,
                                       GtkWidget   *list_box)
{
	json_builder_set_member_name (builder, name);
	json_builder_begin_object (builder);
	json_builder_set_member_name (builder, "visible");
	json_builder_add_boolean_value (builder, gtk_widget_get_visible (group));
	json_builder_set_member_name (builder, "rows");
	json_builder_begin_array (builder);
	for (GtkWidget *row = gtk_widget_get_first_child (list_box);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row))
		gs_ui_trace_add_app_row (builder, row);
	json_builder_end_array (builder);
	json_builder_end_object (builder);
}

/* Adds what the page shows to the object being built, for the UI trace of
 * the flow tests: the stack, the rows of each section and the scroll
 * position */
void
gs_installed_page_describe_ui (GsInstalledPage *self,
                               JsonBuilder     *builder)
{
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_install));

	json_builder_set_member_name (builder, "stack");
	json_builder_add_string_value (builder, gtk_stack_get_visible_child_name (GTK_STACK (self->stack_install)));
	json_builder_set_member_name (builder, "scroll");
	json_builder_add_int_value (builder, (gint64) gtk_adjustment_get_value (adjustment));
	json_builder_set_member_name (builder, "sections");
	json_builder_begin_object (builder);
	gs_installed_page_describe_section_ui (builder, "progress", self->group_install_in_progress, self->list_box_install_in_progress);
	gs_installed_page_describe_section_ui (builder, "apps", self->group_install_apps, self->list_box_install_apps);
	gs_installed_page_describe_section_ui (builder, "system", self->group_install_system_apps, self->list_box_install_system_apps);
	gs_installed_page_describe_section_ui (builder, "addons", self->group_install_addons, self->list_box_install_addons);
	gs_installed_page_describe_section_ui (builder, "web", self->group_install_web_apps, self->list_box_install_web_apps);
	json_builder_end_object (builder);
}
#endif  /* ENABLE_UI_TRACE */
