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
#include "gs-query-view.h"
#include "gs-result-model.h"
#include "gs-section-keys.h"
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
 * facts its section and its place are computed from, memoised per record,
 * and its one row, which moves between the sections. The row follows the
 * key's object itself. */
typedef struct {
	GRefString		*key;		/* (owned) */
	GsAppRecord		*record;	/* (owned) (nullable) */
	gchar			*sort_key;	/* (owned) (nullable), of @record */
	gboolean		 shown;		/* whether the page shows the app at all */
	GsInstalledPageSection	 section;	/* where it is */
	guint			 rank;		/* its operation, within the section */
	GtkWidget		*row;		/* (owned) (nullable) */
} Entry;

struct _GsInstalledPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GsStore			*store;
	gulong			 committed_id;
	GsQueryView		*view;		/* (owned) (nullable) until setup, the installed
						 * apps: watched at BACKGROUND since setup, and at
						 * FOCUS while the page is shown (ARCHITECTURE.md,
						 * 9.5); its key is always GS_QUERY_INSTALLED */
	gboolean		 result_loading;	/* for the load-start trace edge */
	GtkSizeGroup		*sizegroup_name;
	GtkSizeGroup		*sizegroup_button_label;
	GtkSizeGroup		*sizegroup_button_image;
	GsShell			*shell;
	GSettings		*settings;
	gboolean		 is_narrow;

	GHashTable		*entries;	/* (owned) GRefString key → (owned) Entry */
	GsSortKeys		*sort_keys;	/* (owned), of the keys of @entries */
	GsSectionKeys		*section_keys;	/* (owned), the keys shown, in the order of
						 * the sections, and the leaving ones (9.6) */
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
gs_installed_page_get_app_section (const GsAppRecord *record)
{
	AsComponentKind kind = record->kind;

	if (kind == AS_COMPONENT_KIND_DESKTOP_APP) {
		if (gs_app_record_has_quirk (record, GS_APP_QUIRK_COMPULSORY))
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
	gs_shell_show_key (self->shell, gs_app_row_get_key (GS_APP_ROW (row)));
}

static void
gs_installed_page_app_remove_cb (GsAppRow *app_row,
                                 GsInstalledPage *self)
{
	GsApp *app;

	app = gs_app_row_get_app (app_row);
	gs_page_remove_app (GS_PAGE (self), app, NULL);
}

static gboolean
should_show_installed_size (GsInstalledPage *self)
{
	return g_settings_get_boolean (self->settings,
				       "installed-page-show-size");
}

static gboolean
gs_installed_page_is_actual_app (const GsAppRecord *record)
{
	switch (record->kind) {
	case AS_COMPONENT_KIND_OPERATING_SYSTEM:
	case AS_COMPONENT_KIND_CODEC:
	case AS_COMPONENT_KIND_FONT:
		/* an OS upgrade is scheduled and cancelled in GsUpgradeBanner */
		return FALSE;
	default:
		break;
	}

	if (record->meta->description != NULL)
		return TRUE;

	/* special snowflake */
	if (g_strcmp0 (record->meta->id, "google-chrome.desktop") == 0)
		return TRUE;

	/* web apps sometimes don't have descriptions */
	if (record->kind == AS_COMPONENT_KIND_WEB_APP)
		return TRUE;

	g_debug ("%s is not an actual app", record->key);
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
 * The page makes it once per record (ARCHITECTURE.md, 6.5), and collates
 * the name again only when it changed.
 **/
static gchar *
gs_installed_page_get_app_sort_key (GsInstalledPage   *self,
				    const GsAppRecord *record)
{
	const gchar *sort_name = gs_sort_keys_lookup (self->sort_keys, record);

	/* sort apps by kind, then normal before compulsory, then by name */
	return g_strdup_printf ("%d:%d:%s",
				gs_app_record_kind_rank (record),
				gs_app_record_has_quirk (record, GS_APP_QUIRK_COMPULSORY) ? 2 : 1,
				(sort_name != NULL) ? sort_name : "");
}

static gint
entry_compare (gconstpointer a,
	       gconstpointer b)
{
	const Entry *e1 = *(const Entry **) a;
	const Entry *e2 = *(const Entry **) b;

	if (e1->section != e2->section)
		return (e1->section < e2->section) ? -1 : 1;
	if (e1->rank != e2->rank)
		return (e1->rank < e2->rank) ? -1 : 1;
	return g_strcmp0 (e1->sort_key, e2->sort_key);
}

/* Takes the row of @entry out of its section and forgets it, so an app
 * shown again gets a new row, not the one which slid shut */
static void
entry_drop_row (GsInstalledPage *self,
		Entry           *entry)
{
	GsResultModel *model = self->models[entry->section];
	g_autoptr(GPtrArray) without = g_ptr_array_new ();

	for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (model)); i++) {
		GRefString *k = gs_result_model_get_key (model, i);

		if (k != entry->key)
			g_ptr_array_add (without, k);
	}
	gs_result_model_set_keys (model, (GRefString **) without->pdata, without->len);
	g_clear_object (&entry->row);
}

/* A row slid shut: its key leaves the page, or is shown again by a new
 * row if its app came back meanwhile (9.6) */
static void
row_unrevealed_cb (GsAppRow        *row,
		   GsInstalledPage *self)
{
	GHashTableIter iter;
	gpointer value;

	if (self->section_keys == NULL)
		return;

	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		Entry *entry = value;

		if (entry->row != GTK_WIDGET (row))
			continue;
		gs_section_keys_row_gone (self->section_keys, entry->key, NULL);
		entry_drop_row (self, entry);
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
	g_autoptr(GsApp) app = NULL;
	GtkWidget *app_row;

	g_assert (entry != NULL && entry->record != NULL);
	if (entry->row != NULL)
		return g_object_ref (entry->row);

	GS_UI_TRACE_EVENT ("row-created", "installed");

	/* the row takes the key's object now, and follows it (9.4) */
	app = gs_store_dup_object (self->store, entry->key);
	app_row = g_object_new (GS_TYPE_APP_ROW,
				"app", app,
				"show-buttons", TRUE,
				"show-installed-size", !gs_app_record_has_quirk (entry->record, GS_APP_QUIRK_COMPULSORY) &&
						       should_show_installed_size (self),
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

/* Brings the facts of @entry up to date; they are read from its record,
 * and computed again only when the record changed (ARCHITECTURE.md, 6.5) */
static void
entry_update (GsInstalledPage *self,
	      Entry           *entry,
	      const GsState   *state)
{
	const GsAppRecord *record = gs_state_lookup_record (state, entry->key);
	const GsJobRecord *job;
	const GsOpState *op = NULL;

	/* a key keeps the record it had until the store has a new one */
	if (record == NULL)
		record = entry->record;
	if (record == NULL) {
		entry->shown = FALSE;
		return;
	}

	if (record != entry->record) {
		g_clear_pointer (&entry->record, gs_app_record_unref);
		entry->record = gs_app_record_ref ((GsAppRecord *) record);
		g_free (entry->sort_key);
		entry->sort_key = gs_installed_page_get_app_sort_key (self, record);
		entry->shown = gs_installed_page_is_actual_app (record);
		if (entry->row != NULL)
			gs_app_row_set_show_installed_size (GS_APP_ROW (entry->row),
							    !gs_app_record_has_quirk (record, GS_APP_QUIRK_COMPULSORY) &&
							    should_show_installed_size (self));
	}

	/* a leaving row keeps its place until it is gone */
	if (gs_section_keys_is_leaving (self->section_keys, entry->key))
		return;

	job = gs_state_lookup_job_for_key (state, entry->key, &op);
	entry->rank = gs_installed_page_get_state_rank (gs_compute_state (record, job, op));
	entry->section = (entry->rank > 0) ? GS_UPDATE_LIST_SECTION_INSTALLING_AND_REMOVING
					   : gs_installed_page_get_app_section (record);
}

/* Shows the installed apps of the store (ARCHITECTURE.md, 9.5): the
 * sections are computed from the result set and the job table, and each
 * section's model changes by keyed diffs, so rows stay while their app
 * stays, and move with it between the sections. */
static void
gs_installed_page_refresh (GsInstalledPage *self)
{
	const GsState *state = gs_store_get_state (self->store);
	const GsResultSet *result = gs_query_view_get_result (self->view);
	g_autoptr(GHashTable) wanted = g_hash_table_new (g_direct_hash, g_direct_equal);
	g_autoptr(GPtrArray) current = g_ptr_array_new ();
	g_autoptr(GPtrArray) current_keys = g_ptr_array_new ();
	g_autoptr(GPtrArray) leaving = g_ptr_array_new ();
	GPtrArray *sections[GS_UPDATE_LIST_SECTION_LAST];
	GRefString **shown;
	guint n_shown;
	GHashTableIter iter;
	gpointer key;
	gboolean is_loading;
	GsResultStatus status = gs_query_view_get_status (self->view);

	/* the store loads the query itself, whenever it is watched and out
	 * of date (9.5); this is the same edge the page's own load used to
	 * trace when it dispatched the job itself */
	is_loading = status == GS_RESULT_STATUS_LOADING || status == GS_RESULT_STATUS_REFRESHING;
	if (is_loading && !self->result_loading)
		GS_UI_TRACE_EVENT ("load-start", "installed");
	self->result_loading = is_loading;

	for (guint i = 0; result != NULL && i < result->keys->len; i++)
		g_hash_table_add (wanted, g_ptr_array_index (result->keys, i));
	/* apps being installed or removed are shown, installed or not */
	gs_state_collect_job_keys (state, (1u << GS_JOB_KIND_INSTALL) | (1u << GS_JOB_KIND_UNINSTALL), wanted);

	g_hash_table_iter_init (&iter, wanted);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		Entry *entry = g_hash_table_lookup (self->entries, key);

		if (entry == NULL) {
			entry = g_new0 (Entry, 1);
			entry->key = g_ref_string_acquire (key);
			g_hash_table_insert (self->entries, entry->key, entry);
		}
		entry_update (self, entry, state);
		if (entry->shown)
			g_ptr_array_add (current, entry);
	}

	/* the apps shown, sorted by section; the rows of the apps which left
	 * slide shut, and keep their sections and places until they are gone */
	g_ptr_array_sort (current, entry_compare);
	for (guint i = 0; i < current->len; i++)
		g_ptr_array_add (current_keys, ((Entry *) g_ptr_array_index (current, i))->key);
	gs_section_keys_set (self->section_keys, (GRefString **) current_keys->pdata, current_keys->len, leaving);
	for (guint i = 0; i < leaving->len; i++) {
		Entry *entry = g_hash_table_lookup (self->entries, g_ptr_array_index (leaving, i));

		if (entry->row != NULL && gtk_widget_get_parent (entry->row) != NULL) {
			gs_app_row_unreveal (GS_APP_ROW (entry->row));
		} else {
			gs_section_keys_row_gone (self->section_keys, entry->key, NULL);
			g_clear_object (&entry->row);
		}
	}

	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++)
		sections[i] = g_ptr_array_new ();
	shown = gs_section_keys_get_shown (self->section_keys, &n_shown);
	for (guint i = 0; i < n_shown; i++) {
		Entry *entry = g_hash_table_lookup (self->entries, shown[i]);

		g_ptr_array_add (sections[entry->section], entry->key);
	}

	/* a spinner only until the first load returned (9.5); a load which
	 * failed says nothing about what is installed */
	if (status == GS_RESULT_STATUS_LOADING)
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_install), "spinner");
	else if (n_shown == 0 && result != NULL && status != GS_RESULT_STATUS_FAILED)
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_install), "empty");
	else
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_install), "view");

	/* keys leave their old sections before they enter new ones, so a
	 * moved row is free to be put into its new list box */
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++) {
		GsResultModel *model = self->models[i];
		g_autoptr(GPtrArray) kept = g_ptr_array_new ();

		for (guint j = 0; j < g_list_model_get_n_items (G_LIST_MODEL (model)); j++) {
			GRefString *k = gs_result_model_get_key (model, j);
			Entry *entry = g_hash_table_lookup (self->entries, k);

			if (entry != NULL && entry->section == i &&
			    gs_section_keys_is_shown (self->section_keys, k))
				g_ptr_array_add (kept, k);
		}
		gs_result_model_set_keys (model, (GRefString **) kept->pdata, kept->len);
	}

	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		if (!g_hash_table_contains (wanted, key) &&
		    !gs_section_keys_is_shown (self->section_keys, key))
			g_hash_table_iter_remove (&iter);
	}
	gs_sort_keys_prune (self->sort_keys, self->entries);

	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++) {
		gs_result_model_set_keys (self->models[i], (GRefString **) sections[i]->pdata, sections[i]->len);
		gtk_widget_set_visible (gs_installed_page_get_group (self, i), sections[i]->len > 0);
		g_ptr_array_unref (sections[i]);
	}

#ifdef ENABLE_UI_TRACE
	{
		g_autofree gchar *problem = NULL;

		if (!gs_section_keys_check (self->section_keys, &problem))
			g_critical ("Installed page keys: %s", problem);
	}
#endif
}

static void
gs_installed_page_store_committed_cb (GsStore         *store,
				      GsCommit        *commit,
				      GsInstalledPage *self)
{
	/* one refresh for the result set, the jobs and the records together,
	 * so the page does not follow the view's ::changed */
	gboolean relevant = commit->changes->job_kinds != 0 ||
			    gs_changeset_has_query (commit->changes, gs_query_view_get_key (self->view));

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

	/* the row's own remove button acts on this object directly, with no
	 * further refine, so SETUP_ACTION stays: PackageKit/Flatpak need it
	 * (among the other flags requested here) to resolve the source id or
	 * ref the operation is built from. HISTORY (PackageKit history),
	 * ORIGIN_HOSTNAME (the row never shows its origin here), PROVENANCE
	 * (only affects repository apps and the compulsory quirk of desktop
	 * apps, which appstream sets unconditionally), CATEGORIES and RATING
	 * (ODRS) are read by no code on this page's rows: the details page
	 * refines those itself when it needs them. */
	flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION |
		GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE;

	if (should_show_installed_size (self))
		flags |= GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE;

	return flags;
}

static void
gs_installed_page_switch_to (GsPage *page)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (page);

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_INSTALLED) {
		g_warning ("Called switch_to(installed) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	gs_grab_focus_when_mapped (self->scrolledwindow_install);

	/* the reducer loads the query when it is out of date and not being
	 * loaded again (ARCHITECTURE.md, 9.5); once the overview was shown it
	 * is watched at BACKGROUND, so this raises the priority while shown */
	gs_query_view_set_priority (self->view, GS_QUERY_PRIORITY_FOCUS);
	gs_query_view_set_active (self->view, TRUE);
}

static void
gs_installed_page_switch_from (GsPage *page)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (page);

	gs_query_view_set_priority (self->view, GS_QUERY_PRIORITY_BACKGROUND);
}

static gboolean
gs_installed_page_setup (GsPage *page,
                         GsShell *shell,
                         GsPluginLoader *plugin_loader,
                         GCancellable *cancellable,
                         GError **error)
{
	GsInstalledPage *self = GS_INSTALLED_PAGE (page);
	g_autoptr(GsAppQuery) query = NULL;

	g_return_val_if_fail (GS_IS_INSTALLED_PAGE (self), TRUE);

	self->shell = shell;
	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));

	/* one model per section, over the keys of the installed apps */
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++) {
		self->models[i] = gs_result_model_new (GS_TYPE_APP_HANDLE,
						       gs_store_handle_item_func,
						       g_object_ref (self->store), g_object_unref);
		gtk_list_box_bind_model (GTK_LIST_BOX (gs_installed_page_get_list_box (self, i)),
					 G_LIST_MODEL (self->models[i]),
					 gs_installed_page_create_row_cb,
					 self, NULL);
	}

	self->committed_id = g_signal_connect (self->store, "committed",
					       G_CALLBACK (gs_installed_page_store_committed_cb),
					       self);

	/* watched for the page's whole lifetime, at BACKGROUND priority: the
	 * reducer loads it once and keeps it live (ARCHITECTURE.md, 9.5). switch_to() raises it to FOCUS while shown */
	query = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE,
				  "refine-require-flags", gs_installed_page_get_refine_require_flags (self),
				  "filter-func", filter_app_kinds_cb,
				  NULL);
	self->view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_BACKGROUND);
	gs_query_view_set_query (self->view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	gs_query_view_set_active (self->view, TRUE);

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

	g_clear_object (&self->view);

	if (self->store != NULL)
		g_clear_signal_handler (&self->committed_id, self->store);
	g_clear_object (&self->store);
	g_clear_pointer (&self->entries, g_hash_table_unref);
	g_clear_pointer (&self->sort_keys, gs_sort_keys_free);
	g_clear_pointer (&self->section_keys, gs_section_keys_free);
	for (guint i = 0; i < GS_UPDATE_LIST_SECTION_LAST; i++)
		g_clear_object (&self->models[i]);

	g_clear_object (&self->plugin_loader);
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
	self->sort_keys = gs_sort_keys_new ();
	self->section_keys = gs_section_keys_new ();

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
