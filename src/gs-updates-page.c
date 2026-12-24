/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gi18n.h>
#ifdef HAVE_PRIEL
#include <priel.h>
#endif
#include <gio/gio.h>

#include "gs-shell.h"
#include "gs-updates-page.h"
#include "gs-common.h"
#include "gs-app-key.h"
#include "gs-app-row.h"
#include "gs-plugin-private.h"
#include "gs-query-view.h"
#include "gs-removal-dialog.h"
#include "gs-store.h"
#include "gs-update-monitor.h"
#include "gs-updates-section.h"
#include "gs-upgrade-banner.h"
#include "gs-application.h"
#include "gs-ui-trace.h"
#include "gtk/gtk.h"
#include "gtk/gtkshortcut.h"

typedef enum {
	GS_UPDATES_PAGE_FLAG_NONE		= 0,
	GS_UPDATES_PAGE_FLAG_HAS_UPDATES	= 1 << 0,
	GS_UPDATES_PAGE_FLAG_HAS_UPGRADES	= 1 << 1,
} GsUpdatesPageFlags;

typedef enum {
	GS_UPDATES_PAGE_STATE_STARTUP,
	GS_UPDATES_PAGE_STATE_ACTION_REFRESH,
	GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES,
	GS_UPDATES_PAGE_STATE_MANAGED,
	GS_UPDATES_PAGE_STATE_IDLE,
	GS_UPDATES_PAGE_STATE_FAILED,
	GS_UPDATES_PAGE_STATE_LAST,
} GsUpdatesPageState;

struct _GsUpdatesPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GsStore			*store;
	GsQueryView		*view;		/* (owned) (nullable) until setup, the updates:
						 * watched at BACKGROUND since setup, at FOCUS
						 * while shown (ARCHITECTURE.md, 9.5); its key
						 * is always GS_QUERY_FOR_UPDATE */
	gboolean		 result_loading;	/* for the load-start trace edge */
	guint			 system_pending;	/* the parts of the load of the system
							 * app and the upgrades which run */
	GCancellable		*cancellable;
	GCancellable		*cancellable_refresh;
	GSettings		*settings;
	gulong			 settings_changed_id;
	gulong			 committed_id;
	GSettings		*desktop_settings;
	gboolean		 load_after_check;  /* the spinner stays until the load after a check ends */
	GsShell			*shell;
	GsUpdatesPageState	 state;
	GsUpdatesPageFlags	 result_flags;
	GtkWidget		*button_refresh;
	GtkWidget		*refresh_view;  /* (nullable) */
	GtkWidget		*button_stop;
	GtkWidget		*header_spinner_start;
	GtkWidget		*header_start_box;
	gboolean		 has_agreed_to_mobile_data;
	guint			 updates_counter;
	gboolean		 is_narrow;

	GtkWidget		*updates_box;
	GtkWidget		*button_updates_mobile;
	GtkWidget		*button_updates_offline;
	GtkWidget		*updates_failed_page;
	GtkLabel		*uptodate_description;
	GtkLabel		*label_last_checked;
	GtkWidget		*scrolledwindow_updates;
	GtkWidget		*stack_updates;
	GtkWidget		*upgrade_banner;
	GtkWidget		*banner_end_of_life;
	GtkWidget		*up_to_date_image;

	GtkSizeGroup		*sizegroup_name;
	GtkSizeGroup		*sizegroup_button_label;
	GtkSizeGroup		*sizegroup_button_image;
	GtkSizeGroup		*sizegroup_header;
	GsUpdatesSection	*sections[GS_UPDATES_SECTION_KIND_LAST];
	GHashTable		*sections_by_key;	/* (owned) (nullable) GRefString → GsUpdatesSectionKind */
	GHashTable		*placed;		/* (owned) GRefString → GsUpdatesSectionKind, by the
							 * update records seen, kept for the page's life */
	GsSortKeys		*sort_keys;		/* (owned), of the keys of @sections_by_key */

	guint			 refresh_last_checked_id;
};

G_DEFINE_TYPE (GsUpdatesPage, gs_updates_page, GS_TYPE_PAGE)

typedef enum {
	PROP_IS_NARROW = 1,
	/* Overrides: */
	PROP_VADJUSTMENT,
	PROP_TITLE,
	PROP_COUNTER,
} GsUpdatesPageProperty;

static GParamSpec *obj_props[PROP_IS_NARROW + 1] = { NULL, };

static void
gs_updates_page_set_flag (GsUpdatesPage *self, GsUpdatesPageFlags flag)
{
	self->result_flags |= flag;
}

static void
gs_updates_page_clear_flag (GsUpdatesPage *self, GsUpdatesPageFlags flag)
{
	self->result_flags &= ~flag;
}

static const gchar *
gs_updates_page_state_to_string (GsUpdatesPageState state)
{
	if (state == GS_UPDATES_PAGE_STATE_STARTUP)
		return "startup";
	if (state == GS_UPDATES_PAGE_STATE_ACTION_REFRESH)
		return "action-refresh";
	if (state == GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES)
		return "action-get-updates";
	if (state == GS_UPDATES_PAGE_STATE_MANAGED)
		return "managed";
	if (state == GS_UPDATES_PAGE_STATE_IDLE)
		return "idle";
	if (state == GS_UPDATES_PAGE_STATE_FAILED)
		return "failed";
	return NULL;
}

static gboolean
record_is_update (const GsAppRecord *record)
{
	return record != NULL && record->install != NULL &&
	       (record->install->presence == GS_APP_STATE_UPDATABLE ||
		record->install->presence == GS_APP_STATE_UPDATABLE_LIVE);
}

/* The section of an update of @kind, which needs a reboot or not, in
 * @app_state */
static GsUpdatesSectionKind
section_for_update (AsComponentKind kind,
		    gboolean        needs_reboot,
		    GsAppState      app_state)
{
	if (kind == AS_COMPONENT_KIND_OPERATING_SYSTEM && needs_reboot)
		return GS_UPDATES_SECTION_KIND_OFFLINE;

	if (!needs_reboot &&
	    (app_state == GS_APP_STATE_UPDATABLE_LIVE ||
	     app_state == GS_APP_STATE_INSTALLING ||
	     app_state == GS_APP_STATE_DOWNLOADING)) {
		if (kind == AS_COMPONENT_KIND_FIRMWARE)
			return GS_UPDATES_SECTION_KIND_ONLINE_FIRMWARE;
		return GS_UPDATES_SECTION_KIND_ONLINE;
	}
	if (kind == AS_COMPONENT_KIND_FIRMWARE)
		return GS_UPDATES_SECTION_KIND_OFFLINE_FIRMWARE;
	return GS_UPDATES_SECTION_KIND_OFFLINE;
}

/* The section of an update by stable facts (ARCHITECTURE.md, 9.1): its
 * kind, and whether it is live or offline as its record said when it last
 * was an update. The record is no update for a while during an operation,
 * or when a lookup found the update downloaded (a LOOKUP presence beats
 * the update list's CARRIED one): the update keeps the section it was
 * placed in, also if it left the list meanwhile, as it did while a
 * background download ran, so it never falls into Requires Restart for a
 * state it only passes through.
 *
 * An update never placed yet is placed by the state its running update job
 * gives it, or by the object the result listed, as upstream does: a result
 * can list keys before the store has their records. A key which is no
 * update by any of these is not shown: GS_UPDATES_SECTION_KIND_LAST. */
static GsUpdatesSectionKind
_get_app_section (GsUpdatesPage     *self,
		  const GsState     *state,
		  GRefString        *key,
		  const GsAppRecord *record,
		  GsApp             *app)
{
	const GsOpState *op = NULL;
	const GsJobRecord *job = NULL;
	GsAppState app_state;
	gpointer placed;

	if (record_is_update (record)) {
		GsUpdatesSectionKind section = section_for_update (record->kind,
								   gs_app_record_has_quirk (record, GS_APP_QUIRK_NEEDS_REBOOT),
								   record->install->presence);

		g_hash_table_replace (self->placed, g_ref_string_acquire (key), GUINT_TO_POINTER (section));
		return section;
	}
	if (g_hash_table_lookup_extended (self->placed, key, NULL, &placed))
		return GPOINTER_TO_UINT (placed);

	job = gs_state_lookup_job_for_key (state, key, &op);
	app_state = gs_compute_state (record, job, op);
	if (app_state == GS_APP_STATE_INSTALLING || app_state == GS_APP_STATE_DOWNLOADING)
		return section_for_update ((record != NULL) ? record->kind : gs_app_get_kind (app),
					   (record != NULL) ? gs_app_record_has_quirk (record, GS_APP_QUIRK_NEEDS_REBOOT)
							    : gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT),
					   app_state);
	if (record == NULL || record->install == NULL) {
		app_state = gs_app_get_state (app);
		if (gs_app_state_is_updatable (app_state) ||
		    app_state == GS_APP_STATE_INSTALLING ||
		    app_state == GS_APP_STATE_DOWNLOADING)
			return section_for_update (gs_app_get_kind (app),
						   gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT),
						   app_state);
	}
	return GS_UPDATES_SECTION_KIND_LAST;
}

static gchar *
gs_updates_page_last_checked_time_string (GsUpdatesPage *self,
					  gint *out_hours_ago,
					  gint *out_days_ago)
{
	gint64 last_checked;
	gchar *res;

	g_settings_get (self->settings, "check-timestamp", "x", &last_checked);
	res = gs_utils_time_to_timestring (last_checked);
	if (res) {
		g_assert (gs_utils_split_time_difference (last_checked, NULL, out_hours_ago, out_days_ago, NULL, NULL, NULL));
	}

	return res;
}

static void
refresh_headerbar_updates_counter (GsUpdatesPage *self)
{
	guint new_updates_counter = 0;

	if (gs_plugin_loader_get_allow_updates (self->plugin_loader) &&
	    self->state != GS_UPDATES_PAGE_STATE_FAILED) {
		for (size_t i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
			new_updates_counter += gs_updates_section_get_counter (self->sections[i]);
		}
	}

	if (new_updates_counter == self->updates_counter)
		return;

	self->updates_counter = new_updates_counter;
	g_object_notify (G_OBJECT (self), "counter");
}

static void gs_updates_page_update_ui_state (GsUpdatesPage *self);

static guint
gs_updates_page_get_n_rows (GsUpdatesPage *self)
{
	guint n_rows = 0;

	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
		if (self->sections[i] != NULL)
			n_rows += gs_updates_section_get_n_rows (self->sections[i]);
	}
	return n_rows;
}

/* The page shows its list while it has rows, also rows of updates which
 * left and are being unrevealed; it is up to date once the last is gone.
 * Returns whether that changed. */
static gboolean
gs_updates_page_update_has_updates (GsUpdatesPage *self)
{
	GsUpdatesPageFlags old = self->result_flags;

	if (gs_updates_page_get_n_rows (self) > 0)
		gs_updates_page_set_flag (self, GS_UPDATES_PAGE_FLAG_HAS_UPDATES);
	else
		gs_updates_page_clear_flag (self, GS_UPDATES_PAGE_FLAG_HAS_UPDATES);
	return old != self->result_flags;
}

static void
section_notify_counter_cb (GObject    *obj,
                           GParamSpec *pspec,
                           void       *user_data)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (user_data);

	/* a row which left is gone */
	if (gs_updates_page_update_has_updates (self))
		gs_updates_page_update_ui_state (self);
	refresh_headerbar_updates_counter (self);
}

static void
gs_updates_page_remove_last_checked_timeout (GsUpdatesPage *self)
{
	if (self->refresh_last_checked_id) {
		g_source_remove (self->refresh_last_checked_id);
		self->refresh_last_checked_id = 0;
	}
}

static void
gs_updates_page_refresh_last_checked (GsUpdatesPage *self);

static gboolean
gs_updates_page_refresh_last_checked_cb (gpointer user_data)
{
	GsUpdatesPage *self = user_data;
	gs_updates_page_refresh_last_checked (self);
	return G_SOURCE_REMOVE;
}

static void
gs_updates_page_refresh_last_checked (GsUpdatesPage *self)
{
	g_autofree gchar *checked_str = NULL;
	gint hours_ago, days_ago;
	checked_str = gs_updates_page_last_checked_time_string (self, &hours_ago, &days_ago);
	if (checked_str != NULL) {
		g_autofree gchar *last_checked = NULL;
		guint interval;

		/* TRANSLATORS: This is the time when we last checked for updates */
		last_checked = g_strdup_printf (_("Last checked: %s"), checked_str);

		/* only shown in uptodate view */
		gtk_label_set_label (self->uptodate_description, last_checked);
		gtk_widget_set_visible (GTK_WIDGET (self->uptodate_description), TRUE);

		/* shown when updates are available */
		gtk_label_set_label (self->label_last_checked, last_checked);
		gtk_widget_set_visible (GTK_WIDGET (self->label_last_checked), TRUE);

		if (hours_ago < 1)
			interval = 60;
		else if (days_ago < 7)
			interval = 60 * 60;
		else
			interval = 60 * 60 * 24;

		gs_updates_page_remove_last_checked_timeout (self);

		self->refresh_last_checked_id = g_timeout_add_seconds (interval,
			gs_updates_page_refresh_last_checked_cb, self);
	} else {
		gtk_widget_set_visible (GTK_WIDGET (self->uptodate_description), FALSE);
		gtk_widget_set_visible (GTK_WIDGET (self->label_last_checked), FALSE);
	}
}

static void
settings_changed_check_timestamp_cb (GSettings  *settings,
                                     const char *key,
                                     gpointer    user_data)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (user_data);

	gs_updates_page_refresh_last_checked (self);
}

/* Pulling the page down does the same as the refresh button, when there is one */
static void
gs_updates_page_refresh_pull (GsUpdatesPage *self)
{
#ifdef HAVE_PRIEL
	priel_refresh_view_set_enabled (PRIEL_REFRESH_VIEW (self->refresh_view),
					self->is_narrow &&
					gtk_widget_get_visible (self->button_refresh) &&
					gtk_widget_get_sensitive (self->button_refresh));
#endif
}

static void
gs_updates_page_update_ui_state (GsUpdatesPage *self)
{
	const gchar *visible_child_name;
	gboolean allow_mobile_refresh = TRUE;

	gs_updates_page_remove_last_checked_timeout (self);

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_UPDATES)
		return;

	/* spinners */
	switch (self->state) {
	case GS_UPDATES_PAGE_STATE_STARTUP:
	case GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES:
	default:
		gtk_spinner_stop (GTK_SPINNER (self->header_spinner_start));
		gtk_widget_set_visible (self->header_spinner_start, FALSE);
		break;
	}

	/* headerbar refresh icon */
	switch (self->state) {
	case GS_UPDATES_PAGE_STATE_ACTION_REFRESH:
	case GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES:
		gtk_widget_set_visible (self->button_refresh, FALSE);
		gtk_widget_set_visible (self->button_stop, TRUE);
		break;
	case GS_UPDATES_PAGE_STATE_STARTUP:
	case GS_UPDATES_PAGE_STATE_MANAGED:
		gtk_widget_set_visible (self->button_refresh, FALSE);
		gtk_widget_set_visible (self->button_stop, FALSE);
		break;
	case GS_UPDATES_PAGE_STATE_IDLE:
		if (self->result_flags != GS_UPDATES_PAGE_FLAG_NONE) {
			gtk_widget_set_visible (self->button_refresh, TRUE);
		} else {
			if (gs_plugin_loader_get_network_metered (self->plugin_loader) &&
			    !self->has_agreed_to_mobile_data)
				allow_mobile_refresh = FALSE;
			gtk_widget_set_visible (self->button_refresh, allow_mobile_refresh);
		}
		gtk_widget_set_visible (self->button_stop, FALSE);
		break;
	case GS_UPDATES_PAGE_STATE_FAILED:
		gtk_widget_set_visible (self->button_refresh, TRUE);
		gtk_widget_set_visible (self->button_stop, FALSE);
		break;
	default:
		g_assert_not_reached ();
		break;
	}
	gtk_widget_set_sensitive (self->button_refresh,
				  gs_plugin_loader_get_network_available (self->plugin_loader));
	gs_updates_page_refresh_pull (self);

	/* stack */
	switch (self->state) {
	case GS_UPDATES_PAGE_STATE_MANAGED:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "managed");
		break;
	case GS_UPDATES_PAGE_STATE_FAILED:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "failed");
		break;
	case GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES:
	case GS_UPDATES_PAGE_STATE_ACTION_REFRESH:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "spinner");
		break;
	case GS_UPDATES_PAGE_STATE_STARTUP:
	case GS_UPDATES_PAGE_STATE_IDLE:

		/* if have updates, just show the view, otherwise show network */
		if (self->result_flags != GS_UPDATES_PAGE_FLAG_NONE) {
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "view");
			break;
		}

		/* check we have a "free" network connection */
		if (gs_plugin_loader_get_network_available (self->plugin_loader) &&
		    !gs_plugin_loader_get_network_metered (self->plugin_loader)) {
			gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "uptodate");
			break;
		}

		/* expensive network connection */
		if (gs_plugin_loader_get_network_metered (self->plugin_loader)) {
			if (self->has_agreed_to_mobile_data) {
				gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "uptodate");
			} else {
				gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "mobile");
			}
			break;
		}

		/* no network connection */
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_updates), "offline");
		break;
	default:
		g_assert_not_reached ();
		break;
	}

	/* any updates? */
	gtk_widget_set_visible (self->updates_box,
				self->result_flags & GS_UPDATES_PAGE_FLAG_HAS_UPDATES);

	/* last checked label */
	visible_child_name = gtk_stack_get_visible_child_name (GTK_STACK (self->stack_updates));
	if (g_strcmp0 (visible_child_name, "uptodate") == 0 ||
	    g_strcmp0 (visible_child_name, "view") == 0)
		gs_updates_page_refresh_last_checked (self);

	/* update the counter in headerbar */
	refresh_headerbar_updates_counter (self);
}

static void
gs_updates_page_set_state (GsUpdatesPage *self, GsUpdatesPageState state)
{
	g_debug ("setting state from %s to %s (has-update:%i, has-upgrade:%i)",
		 gs_updates_page_state_to_string (self->state),
		 gs_updates_page_state_to_string (state),
		 (self->result_flags & GS_UPDATES_PAGE_FLAG_HAS_UPDATES) > 0,
		 (self->result_flags & GS_UPDATES_PAGE_FLAG_HAS_UPGRADES) > 0);
	self->state = state;
	gs_updates_page_update_ui_state (self);
}

/* The system state (for the end-of-life banner) and the distro upgrades
 * are not list-apps queries: they are the page's watched load, which the
 * store asks for while the page is shown and a source changed since it
 * was loaded (ARCHITECTURE.md, 9.5) */
#define SYSTEM_LOAD "updates-system"

typedef struct {
	GRefString		*key;
	GsApp			*app;		/* (owned), for the section's plugin calls */
	const GsAppRecord	*record;	/* (nullable), what the section is sorted by */
} SectionItem;

/* By kind, then by name, as gs_utils_app_sort_kind() sorts apps; the names'
 * collation keys are made once per name (ARCHITECTURE.md, 6.5) */
static gint
section_item_compare (gconstpointer a,
		      gconstpointer b,
		      gpointer      user_data)
{
	const SectionItem *i1 = a;
	const SectionItem *i2 = b;
	GsUpdatesPage *self = user_data;

	if (i1->record == NULL || i2->record == NULL)
		return (i1->record != NULL) ? -1 : (i2->record != NULL) ? 1 : 0;
	return gs_sort_keys_compare_kind (self->sort_keys, i1->record, i2->record);
}

/* What the page shows while a load of the updates runs, runs again, failed
 * or ended (ARCHITECTURE.md, 9.5): the spinner for a first load, and for
 * the load after a check for updates, which the user waits for; any other
 * load keeps the updates shown. */
static GsUpdatesPageState
gs_updates_page_next_state (GsUpdatesPage     *self,
			    const GsResultSet *result)
{
	GsResultStatus status;

	if (result == NULL)
		return self->state;

	switch (self->state) {
	case GS_UPDATES_PAGE_STATE_STARTUP:
	case GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES:
	case GS_UPDATES_PAGE_STATE_IDLE:
	case GS_UPDATES_PAGE_STATE_FAILED:
		break;
	case GS_UPDATES_PAGE_STATE_ACTION_REFRESH:
	case GS_UPDATES_PAGE_STATE_MANAGED:
	case GS_UPDATES_PAGE_STATE_LAST:
	default:
		return self->state;
	}

	status = gs_result_set_get_status (result);
	switch (status) {
	case GS_RESULT_STATUS_LOADING:
		return GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES;
	case GS_RESULT_STATUS_REFRESHING:
		if (self->load_after_check || self->state == GS_UPDATES_PAGE_STATE_FAILED)
			return GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES;
		if (self->state == GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES)
			return GS_UPDATES_PAGE_STATE_IDLE;
		return self->state;
	case GS_RESULT_STATUS_FAILED:
		self->load_after_check = FALSE;
		return GS_UPDATES_PAGE_STATE_FAILED;
	case GS_RESULT_STATUS_READY:
	default:
		self->load_after_check = FALSE;
		return GS_UPDATES_PAGE_STATE_IDLE;
	}
}

/* Shows the store's updates (ARCHITECTURE.md, 9.5): the sections are
 * computed from the result set, and each section's model changes by a
 * keyed diff, so the rows of the updates which stay are kept. An update
 * leaves the page when its operation is done, and the page shows that the
 * system is up to date in the same frame as the last row goes. */
static void
gs_updates_page_refresh (GsUpdatesPage *self)
{
	const GsState *state = gs_store_get_state (self->store);
	const GsResultSet *result = gs_query_view_get_result (self->view);
	GArray *sections[GS_UPDATES_SECTION_KIND_LAST];
	GsUpdatesPageState next_state;
	g_autoptr(GHashTable) wanted = g_hash_table_new (g_direct_hash, g_direct_equal);
	GHashTableIter iter;
	gpointer key;
	gboolean is_loading;
	GsResultStatus status = gs_query_view_get_status (self->view);

	/* the store loads the query itself, whenever it is watched and out
	 * of date (9.5); this is the same edge the page's own load used to
	 * trace when it dispatched the job itself */
	is_loading = status == GS_RESULT_STATUS_LOADING || status == GS_RESULT_STATUS_REFRESHING;
	if (is_loading && !self->result_loading)
		GS_UI_TRACE_EVENT ("load-start", "updates");
	self->result_loading = is_loading;

	g_clear_pointer (&self->sections_by_key, g_hash_table_unref);
	self->sections_by_key = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						       (GDestroyNotify) g_ref_string_release, NULL);
	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++)
		sections[i] = g_array_new (FALSE, FALSE, sizeof (SectionItem));

	for (guint i = 0; result != NULL && i < result->keys->len; i++)
		g_hash_table_add (wanted, g_ptr_array_index (result->keys, i));
	/* a running update stays shown even if it fell out of the query
	 * (6.5): a plugin's own list used to force this with a cache lookup
	 * by transient state, which only Flatpak did and only for its own
	 * objects. The job table is what actually knows a job is running,
	 * for every plugin. */
	gs_state_collect_job_keys (state, 1u << GS_JOB_KIND_UPDATE, wanted);

	g_hash_table_iter_init (&iter, wanted);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		GRefString *rkey = key;
		const GsAppRecord *record = gs_state_lookup_record (state, rkey);
		SectionItem item = { rkey, gs_store_dup_object (self->store, rkey), record };
		GsUpdatesSectionKind section;

		if (item.app == NULL)
			continue;

		section = _get_app_section (self, state, rkey, record, item.app);
		if (section == GS_UPDATES_SECTION_KIND_LAST) {
			g_object_unref (item.app);
			continue;
		}
		g_hash_table_insert (self->sections_by_key, g_ref_string_acquire (rkey), GUINT_TO_POINTER (section));
		g_array_append_val (sections[section], item);
	}
	gs_sort_keys_prune (self->sort_keys, self->sections_by_key);

	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
		GArray *items = sections[i];
		g_autoptr(GPtrArray) keys = g_ptr_array_sized_new (items->len);
		g_autoptr(GPtrArray) apps = g_ptr_array_new_full (items->len, g_object_unref);

		g_array_sort_with_data (items, section_item_compare, self);
		for (guint j = 0; j < items->len; j++) {
			SectionItem *item = &g_array_index (items, SectionItem, j);

			g_ptr_array_add (keys, item->key);
			g_ptr_array_add (apps, item->app);
		}
		gs_updates_section_set_keys (self->sections[i], (GRefString **) keys->pdata,
					     (GsApp **) apps->pdata, items->len);
		g_array_unref (items);
	}

	gs_updates_page_update_has_updates (self);

	next_state = gs_updates_page_next_state (self, result);
	if (next_state != self->state)
		gs_updates_page_set_state (self, next_state);
	else
		gs_updates_page_update_ui_state (self);
	refresh_headerbar_updates_counter (self);
}

/* The store replaced the updates' result set */
static void
gs_updates_page_view_changed_cb (GsQueryView   *view,
				 GsUpdatesPage *self)
{
	gs_updates_page_refresh (self);
}

static void gs_updates_page_upgrade_download_ended (GsUpdatesPage  *self,
						    const GsJobEnd *end);
static void gs_updates_page_upgrade_trigger_ended (GsUpdatesPage  *self,
						   const GsJobEnd *end);

/* The jobs on the upgrade which ended in a commit; only the page asks for
 * them */
static void
gs_updates_page_jobs_ended (GsUpdatesPage *self,
			    GPtrArray     *ended)
{
	for (guint i = 0; ended != NULL && i < ended->len; i++) {
		const GsJobEnd *end = g_ptr_array_index (ended, i);

		if (end->kind == GS_JOB_KIND_UPGRADE_DOWNLOAD)
			gs_updates_page_upgrade_download_ended (self, end);
		else if (end->kind == GS_JOB_KIND_UPGRADE_TRIGGER)
			gs_updates_page_upgrade_trigger_ended (self, end);
	}
}

/* An update job started or ended: the page shows a running update even
 * if it fell out of the query (gs_updates_page_refresh()), and must drop
 * it once the job ends, which need not replace the result set. A commit
 * which replaced it reaches the page through the view's ::changed. */
static void
gs_updates_page_store_committed_cb (GsStore       *store,
				    GsCommit      *commit,
				    GsUpdatesPage *self)
{
	gs_updates_page_jobs_ended (self, commit->changes->ended);
	if ((commit->changes->job_kinds & (1u << GS_JOB_KIND_UPDATE)) == 0)
		return;
	if (self->view == NULL ||
	    gs_changeset_has_query (commit->changes, gs_query_view_get_key (self->view)))
		return;
	gs_updates_page_refresh (self);
}

static void
gs_updates_page_network_available_or_metered_notify_cb (GsPluginLoader *plugin_loader,
                                                        GParamSpec     *pspec,
                                                        GsUpdatesPage  *self)
{
	gs_updates_page_update_ui_state (self);
}

/* A part of the load of the system app and the upgrades ended; the store
 * loads them again once the last one did, if a source changed meanwhile */
static void
gs_updates_page_system_part_done (GsUpdatesPage *self)
{
	if (self->system_pending == 0 || --self->system_pending > 0)
		return;
	if (self->store == NULL)
		return;
	gs_store_end_load (self->store, SYSTEM_LOAD, TRUE);
}

static void
gs_updates_page_get_upgrades_cb (GObject *source_object,
                                 GAsyncResult *res,
                                 gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	GsUpdatesPage *self = GS_UPDATES_PAGE (user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJobListDistroUpgrades) list_distro_upgrades_job = NULL;
	GsAppList *list;

	/* get the results */
	gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &list_distro_upgrades_job, &error);
	list = gs_plugin_job_list_distro_upgrades_get_result_list (list_distro_upgrades_job);

	if (error != NULL) {
		gs_updates_page_clear_flag (self, GS_UPDATES_PAGE_FLAG_HAS_UPGRADES);
		if (!g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			g_warning ("updates-shell: failed to get upgrades: %s",
				   error->message);
		}
	} else if (gs_app_list_length (list) == 0) {
		g_debug ("updates-shell: no upgrades to show");
		gs_updates_page_clear_flag (self, GS_UPDATES_PAGE_FLAG_HAS_UPGRADES);
		gtk_widget_set_visible (self->upgrade_banner, FALSE);
	} else {
		/* rely on the app list already being sorted with the
		 * chronologically newest release last */
		GsApp *app = gs_app_list_index (list, gs_app_list_length (list) - 1);
		g_debug ("got upgrade %s", gs_app_get_id (app));
		gs_upgrade_banner_set_app (GS_UPGRADE_BANNER (self->upgrade_banner), app);
		gs_updates_page_set_flag (self, GS_UPDATES_PAGE_FLAG_HAS_UPGRADES);
		gtk_widget_set_visible (self->upgrade_banner, TRUE);
	}

	gs_updates_page_update_ui_state (self);
	gs_updates_page_system_part_done (self);
}

typedef struct {
	GsApp		*app; /* (owned) */
	GsUpdatesPage	*self; /* (owned) */
	GsPluginJob	*job; /* (owned) */
} GsPageHelper;

static GsPageHelper *
gs_page_helper_new (GsUpdatesPage *self,
		    GsApp	  *app,
		    GsPluginJob   *job)
{
	GsPageHelper *helper;
	helper = g_slice_new0 (GsPageHelper);
	helper->self = g_object_ref (self);
	helper->app = g_object_ref (app);
	helper->job = g_object_ref (job);
	return helper;
}

static void
gs_page_helper_free (GsPageHelper *helper)
{
	g_clear_object (&helper->app);
	g_clear_object (&helper->job);
	g_clear_object (&helper->self);
	g_slice_free (GsPageHelper, helper);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(GsPageHelper, gs_page_helper_free);

/* Shows or hides the end of life notification for the system @app */
static void
gs_updates_page_show_end_of_life (GsUpdatesPage *self,
				  GsApp         *app)
{
	g_autofree char *str = NULL;

	/* show or hide the end of life notification */
	if (gs_app_get_state (app) != GS_APP_STATE_UNAVAILABLE) {
		adw_banner_set_revealed (ADW_BANNER (self->banner_end_of_life), FALSE);
		return;
	}

	/* construct a sufficiently scary message */
	if (gs_app_get_name (app) != NULL) {
		/* TRANSLATORS:  the first %s is the distro name, e.g. 'Fedora'
		 * and the second %s is the distro version, e.g. '25' */
		str = g_strdup_printf (_("%s %s has stopped receiving critical software updates"),
				       gs_app_get_name (app),
				       gs_app_get_version (app));
	} else {
		/* TRANSLATORS: This message is meant to tell users that they need to upgrade
		* or else their distro will not get important updates. */
		str = _("Your operating system has stopped receiving critical software updates");
	}

	adw_banner_set_title (ADW_BANNER (self->banner_end_of_life), str);
	adw_banner_set_revealed (ADW_BANNER (self->banner_end_of_life), TRUE);
}

static void
gs_updates_page_refine_system_finished_cb (GObject *source_object,
					   GAsyncResult *res,
					   gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GsPageHelper) helper = user_data;
	g_autoptr(GError) error = NULL;

	/* get result */
	if (gs_plugin_loader_job_process_finish (plugin_loader, res, NULL, &error))
		gs_updates_page_show_end_of_life (helper->self, helper->app);
	else if (!g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		 !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_warning ("Failed to refine system: %s", error->message);

	gs_updates_page_system_part_done (helper->self);
}

static void
gs_updates_page_get_system_finished_cb (GObject *source_object,
					GAsyncResult *res,
					gpointer user_data)
{
	guint64 require_flags;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	GsUpdatesPage *self = user_data;
	GsPageHelper *helper;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GError) error = NULL;

	app = gs_plugin_loader_get_system_app_finish (plugin_loader, res, &error);
	if (app == NULL) {
		if (!g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning ("Failed to get system: %s", error->message);
		gs_updates_page_system_part_done (self);
		return;
	}

	g_return_if_fail (GS_IS_UPDATES_PAGE (self));

	require_flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
		        GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE |
		        GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPDATE_SEVERITY |
		        GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION;

	plugin_job = gs_plugin_job_refine_new_for_app (app, GS_PLUGIN_REFINE_FLAGS_INTERACTIVE, require_flags);
	helper = gs_page_helper_new (self, app, plugin_job);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable,
					    gs_updates_page_refine_system_finished_cb,
					    helper);
}

/* The store asks for a load of the system state and the distro upgrades
 * (SYSTEM_LOAD); it ends once each part did. The updates list itself
 * reaches the page, and the update monitor's list of the same query, as
 * the store's result set, however many loads run. */
static void
gs_updates_page_load_system_cb (GsStore     *store,
				const gchar *key,
				gpointer     user_data)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (user_data);
	guint64 require_flags;
	gboolean interactive;
	g_autoptr(GsPluginJob) plugin_job = NULL;

	self->system_pending = 1;

	/* the page is also loaded in the background, for example at startup
	 * to show the updates counter; don't let that get ahead of what the
	 * user is doing on another page */
	interactive = gs_shell_get_mode (self->shell) == GS_SHELL_MODE_UPDATES;

	/* get the system state */
	gs_plugin_loader_get_system_app_async (self->plugin_loader, self->cancellable,
		gs_updates_page_get_system_finished_cb, self);

	/* don't refresh every each time */
	if ((self->result_flags & GS_UPDATES_PAGE_FLAG_HAS_UPGRADES) == 0) {
		require_flags = GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPDATE_SEVERITY |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
				GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPGRADE_REMOVED;
		self->system_pending++;
		plugin_job = gs_plugin_job_list_distro_upgrades_new (interactive ? GS_PLUGIN_LIST_DISTRO_UPGRADES_FLAGS_INTERACTIVE :
										   GS_PLUGIN_LIST_DISTRO_UPGRADES_FLAGS_NONE,
								     require_flags);
		gs_plugin_loader_job_process_async (self->plugin_loader,
						    plugin_job,
						    self->cancellable,
						    gs_updates_page_get_upgrades_cb,
						    self);
	}
}

static void
gs_updates_page_switch_to (GsPage *page)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (page);

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_UPDATES) {
		g_warning ("Called switch_to(updates) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	/* the reducer loads the updates list when it is out of date
	 * (ARCHITECTURE.md, 9.5); once the overview was shown it is watched
	 * at BACKGROUND, so this raises the priority while shown */
	gs_query_view_set_priority (self->view, GS_QUERY_PRIORITY_FOCUS);
	gs_query_view_set_active (self->view, TRUE);

	/* the store loads the system app and the distro upgrades while the
	 * page is shown, when a source changed since they were loaded */
	gs_store_watch_load (self->store, SYSTEM_LOAD, NULL);

	gs_updates_page_update_ui_state (self);
}

static void
gs_updates_page_switch_from (GsPage *page)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (page);

	gs_query_view_set_priority (self->view, GS_QUERY_PRIORITY_BACKGROUND);
	gs_store_unwatch_load (self->store, SYSTEM_LOAD);
	gs_updates_page_remove_last_checked_timeout (self);
}

static void
gs_updates_page_refresh_cb (GsPluginLoader *plugin_loader,
                            GAsyncResult *res,
                            GsUpdatesPage *self)
{
	gboolean ret;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GError) error = NULL;

	g_clear_object (&self->cancellable_refresh);

	/* get the results */
	ret = gs_plugin_loader_job_process_finish (plugin_loader, res, NULL, &error);

	/* a newer check replaced this one, and shows its own state */
	if (self->cancellable_refresh != NULL &&
	    g_task_get_cancellable (G_TASK (res)) != self->cancellable_refresh)
		return;

	/* the check is done, so the refresh button can start another one */
	g_clear_object (&self->cancellable_refresh);

	if (!ret) {
		g_autofree gchar *escaped_text = NULL;
		/* user cancel */
		if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		    g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			gs_updates_page_set_state (self, GS_UPDATES_PAGE_STATE_IDLE);
			return;
		}
		g_warning ("failed to refresh: %s", error->message);
		escaped_text = g_markup_escape_text (error->message, -1);
		adw_status_page_set_description (ADW_STATUS_PAGE (self->updates_failed_page), escaped_text);
		gs_updates_page_set_state (self, GS_UPDATES_PAGE_STATE_FAILED);
		return;
	}

	/* update the last checked timestamp */
	now = g_date_time_new_now_local ();
	g_settings_set (self->settings, "check-timestamp", "x",
			g_date_time_to_unix (now));

	/* the updates list itself reloads through the store, whatever page is
	 * shown meanwhile (it stayed watched at BACKGROUND since setup), so
	 * the page does not stay in the checking state; the spinner stays
	 * until it is there. The system app and the distro upgrades are the
	 * page's watched load: loaded again now, whatever page is shown. */
	self->load_after_check = TRUE;
	gs_store_invalidate_load (self->store, SYSTEM_LOAD, TRUE);
	gs_updates_page_set_state (self, GS_UPDATES_PAGE_STATE_ACTION_GET_UPDATES);
	gs_page_scroll_up (GS_PAGE (self));

	/* A check which changed no source reloads nothing, and the reload of
	 * one which did can have ended before now: either way no ::changed
	 * of the view would end the spinner. Commit what the check posted,
	 * so a reload it caused is running, then resolve the state from the
	 * result set as it is: the spinner stays only while it reloads. */
	gs_store_flush (self->store);
	gs_updates_page_refresh (self);
}

static void
gs_updates_page_get_new_updates (GsUpdatesPage *self)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;

	/* force a check for updates and download */
	gs_updates_page_set_state (self, GS_UPDATES_PAGE_STATE_ACTION_REFRESH);

	g_assert (self->cancellable_refresh == NULL);
	self->cancellable_refresh = g_cancellable_new ();

	plugin_job = gs_plugin_job_refresh_metadata_new (1,
							 GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable_refresh,
					    (GAsyncReadyCallback) gs_updates_page_refresh_cb,
					    self);
}

static void
gs_updates_page_show_network_settings (GsUpdatesPage *self)
{
	g_autoptr(GError) error = NULL;
	if (!g_spawn_command_line_async ("gnome-control-center wifi", &error))
		g_warning ("Failed to open the control center: %s", error->message);
}

static void
gs_updates_page_refresh_check_cb (AdwAlertDialog *dialog,
                                  const gchar *response,
                                  GsUpdatesPage *self)
{
	if (g_strcmp0 (response, "check") == 0) {
		self->has_agreed_to_mobile_data = TRUE;
		gs_updates_page_get_new_updates (self);
	}
}

static void
gs_updates_page_button_network_settings_cb (GtkWidget *widget,
                                            GsUpdatesPage *self)
{
	gs_updates_page_show_network_settings (self);
}

static void
gs_updates_page_button_mobile_refresh_cb (GtkWidget *widget,
                                          GsUpdatesPage *self)
{
	self->has_agreed_to_mobile_data = TRUE;
	gs_updates_page_get_new_updates (self);
}

/**
 * gs_updates_page_refresh_updates:
 * @self: an updates page
 *
 * Start refreshing the update metadata.
 *
 * As if the user had pressed the ‘refresh’ button. If the user needs to be
 * asked about mobile data usage, a dialogue will be shown for that.
 *
 * If a refresh operation is already in progress, or if `allow-updates` is
 * disabled, this is a no-op.
 *
 * Since: 51
 */
void
gs_updates_page_refresh_updates (GsUpdatesPage *self)
{
	AdwDialog *dialog;

	/* If we’re already checking for updates, or are not allowed, do nothing */
	if (self->cancellable_refresh != NULL ||
	    !gs_plugin_loader_get_allow_updates (self->plugin_loader))
		return;

	/* check we have a "free" network connection */
	if (gs_plugin_loader_get_network_available (self->plugin_loader) &&
	    !gs_plugin_loader_get_network_metered (self->plugin_loader)) {
		gs_updates_page_get_new_updates (self);

	/* expensive network connection */
	} else if (gs_plugin_loader_get_network_available (self->plugin_loader) &&
	           gs_plugin_loader_get_network_metered (self->plugin_loader)) {
		if (self->has_agreed_to_mobile_data) {
			gs_updates_page_get_new_updates (self);
			return;
		}
		/* TRANSLATORS: this is to explain that downloading updates may cost money */
		dialog = adw_alert_dialog_new (_("Charges May Apply"),
					       /* TRANSLATORS: we need network to do the updates check */
					       _("Checking for updates while using mobile broadband could cause you to incur charges."));
		adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
						"cancel",  _("_Cancel"),
					  	/* TRANSLATORS: this is a link to the control-center network panel */
					  	"check",  _("Check _Anyway"),
					  	NULL);
		g_signal_connect (dialog, "response",
				  G_CALLBACK (gs_updates_page_refresh_check_cb),
				  self);
		adw_dialog_present (dialog, GTK_WIDGET (self));
	}
}

static void
gs_updates_page_button_refresh_cb (GtkWidget *widget,
                                   GsUpdatesPage *self)
{
	gs_updates_page_refresh_updates (self);
}

#ifdef HAVE_PRIEL
/* The page itself shows the refresh and how to stop it, or asks about mobile
 * data first, so the indicator of the pull is done with this. */
static void
gs_updates_page_refresh_requested_cb (PrielRefreshView *refresh_view,
                                      GsUpdatesPage    *self)
{
	gs_updates_page_refresh_updates (self);
	priel_refresh_view_set_refreshing (refresh_view, FALSE);
}

/* The template does not name the widget, as a build may be without it */
static void
gs_updates_page_add_refresh_view (GsUpdatesPage *self)
{
	GtkWidget *box = gtk_widget_get_parent (self->stack_updates);

	self->refresh_view = priel_refresh_view_new ();
	/* it does not take this over from its child, whose page for a system
	 * that is up to date is centered in the room there is */
	gtk_widget_set_vexpand (self->refresh_view, TRUE);
	gtk_box_insert_child_after (GTK_BOX (box), self->refresh_view, self->stack_updates);
	g_object_ref (self->stack_updates);
	gtk_box_remove (GTK_BOX (box), self->stack_updates);
	priel_refresh_view_set_child (PRIEL_REFRESH_VIEW (self->refresh_view), self->stack_updates);
	g_object_unref (self->stack_updates);
	g_signal_connect (self->refresh_view, "refresh-requested",
			  G_CALLBACK (gs_updates_page_refresh_requested_cb), self);
	gs_updates_page_refresh_pull (self);
}
#endif  /* HAVE_PRIEL */

static void
gs_updates_page_button_stop_cb (GtkWidget     *widget,
                                GsUpdatesPage *self)
{
	/* cancel existing action? */
	g_cancellable_cancel (self->cancellable_refresh);
	g_clear_object (&self->cancellable_refresh);
}

/* The download of an upgrade is a job of the store (ARCHITECTURE.md, 8.1),
 * whose commit says how it ended: an error is the page's to show, and a
 * download done while the user looks elsewhere gets a notification. */
static void
gs_updates_page_upgrade_download_ended (GsUpdatesPage  *self,
					const GsJobEnd *end)
{
	GsPluginJob *plugin_job = (end->plugin_job != NULL) ? GS_PLUGIN_JOB (end->plugin_job) : NULL;

	if (end->outcome == GS_JOB_OUTCOME_CANCELLED)
		return;
	if (end->outcome == GS_JOB_OUTCOME_FAILED) {
		if (end->error == NULL || plugin_job == NULL)
			return;
		gs_plugin_loader_claim_job_error (self->plugin_loader, plugin_job,
						  gs_plugin_job_download_upgrade_get_app (GS_PLUGIN_JOB_DOWNLOAD_UPGRADE (plugin_job)),
						  end->error);
	} else if (!gs_page_is_active_and_focused (GS_PAGE (self))) {
		g_autoptr(GNotification) notif = NULL;

		notif = g_notification_new (_("Software Upgrades Downloaded"));
		g_notification_set_body (notif, _("Upgrades are ready to be installed"));
		g_notification_set_default_action_and_target (notif, "app.set-mode", "s", "updates");
		/* last the notification for an hour */
		gs_application_send_notification (GS_APPLICATION (g_application_get_default ()), "upgrades-downloaded", notif, 60);
	}
}

/* Posts @kind for the upgrade the banner shows: the store runs the job on
 * the banner's object (ARCHITECTURE.md, 8.1) */
static void
gs_updates_page_post_upgrade_intent (GsUpdatesPage *self,
				     GsIntentKind   kind)
{
	GsApp *app = gs_upgrade_banner_get_app (GS_UPGRADE_BANNER (self->upgrade_banner));

	if (app == NULL) {
		g_warning ("no upgrade available");
		return;
	}
	if (gs_store_post_intent_for_apps (self->store, kind, &app, 1) == 0)
		g_warning ("cannot operate on %s, it has no unique ID", gs_app_get_id (app));
}

static void
gs_updates_page_upgrade_download_cb (GsUpgradeBanner *upgrade_banner,
                                     GsUpdatesPage *self)
{
	g_application_withdraw_notification (g_application_get_default (), "upgrades-downloaded");
	gs_updates_page_post_upgrade_intent (self, GS_INTENT_DOWNLOAD_UPGRADE);
}

static void
_cancel_trigger_failed_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (user_data);
	g_autoptr(GError) error = NULL;
	if (!gs_plugin_loader_job_process_finish (self->plugin_loader, res, NULL, &error)) {
		g_warning ("failed to cancel trigger: %s", error->message);
		return;
	}
}

static void
upgrade_reboot_failed_cb (GObject *source,
                          GAsyncResult *res,
                          gpointer user_data)
{
	GsUpdatesPage *self = (GsUpdatesPage *) user_data;
	GsApp *app;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;

	/* get result */
	if (gs_utils_invoke_reboot_finish (source, res, &error))
		return;

	if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug ("Calling reboot had been cancelled");
	else if (error != NULL)
		g_warning ("Calling reboot failed: %s", error->message);

	app = gs_upgrade_banner_get_app (GS_UPGRADE_BANNER (self->upgrade_banner));
	if (app == NULL) {
		g_warning ("no upgrade to cancel");
		return;
	}

	/* cancel trigger */
	plugin_job = gs_plugin_job_cancel_offline_update_new (GS_PLUGIN_CANCEL_OFFLINE_UPDATE_FLAGS_INTERACTIVE);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable,
					    _cancel_trigger_failed_cb,
					    self);
}

/* The preparation of the upgrade's install ended: the reboot installs it */
static void
gs_updates_page_upgrade_trigger_ended (GsUpdatesPage  *self,
				       const GsJobEnd *end)
{
	if (end->outcome == GS_JOB_OUTCOME_CANCELLED) {
		g_debug ("Triggering the upgrade was cancelled");
		return;
	}
	if (end->outcome == GS_JOB_OUTCOME_FAILED) {
		g_warning ("Failed to trigger offline update: %s",
			   (end->error != NULL) ? end->error->message : "nothing to run it on");
		return;
	}

	/* trigger reboot */
	gs_utils_invoke_reboot_async (NULL, upgrade_reboot_failed_cb, self);
}

/* Prepares the install of the downloaded upgrade; the banner shows it as
 * pending while the store's job runs */
static void
trigger_upgrade (GsUpdatesPage *self)
{
	gs_updates_page_post_upgrade_intent (self, GS_INTENT_TRIGGER_UPGRADE);
}

static void
gs_updates_page_upgrade_confirm_cb (GtkDialog *dialog,
                                    GtkResponseType response_type,
                                    GsUpdatesPage *self)
{
	/* unmap the dialog */
	adw_dialog_force_close (ADW_DIALOG (dialog));

	switch (response_type) {
	case GTK_RESPONSE_ACCEPT:
		g_debug ("agreed to upgrade removing apps");
		trigger_upgrade (self);
		break;
	case GTK_RESPONSE_CANCEL:
		g_debug ("cancelled removal dialog");
		break;
	case GTK_RESPONSE_DELETE_EVENT:
		break;
	default:
		g_assert_not_reached ();
	}
}

static void
gs_updates_page_upgrade_install_cb (GsUpgradeBanner *upgrade_banner,
                                    GsUpdatesPage *self)
{
	GsAppList *removals;
	GsApp *upgrade;
	GtkWidget *dialog;
	guint cnt = 0;
	guint i;

	upgrade = gs_upgrade_banner_get_app (GS_UPGRADE_BANNER (self->upgrade_banner));
	if (upgrade == NULL) {
		g_warning ("no upgrade available to install");
		return;
	}

	/* count the removals */
	removals = gs_app_get_related (upgrade);
	for (i = 0; i < gs_app_list_length (removals); i++) {
		GsApp *app = gs_app_list_index (removals, i);
		if (gs_app_get_state (app) != GS_APP_STATE_UNAVAILABLE)
			continue;
		cnt++;
	}

	if (cnt == 0) {
		/* no need for a removal confirmation dialog */
		trigger_upgrade (self);
		return;
	}

	dialog = gs_removal_dialog_new ();
	g_signal_connect (dialog, "response",
	                  G_CALLBACK (gs_updates_page_upgrade_confirm_cb),
	                  self);
	gs_removal_dialog_show_upgrade_removals (GS_REMOVAL_DIALOG (dialog),
	                                         upgrade);
	adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self));
}

static void
gs_updates_page_allow_updates_notify_cb (GsPluginLoader *plugin_loader,
                                         GParamSpec *pspec,
                                         GsUpdatesPage *self)
{
	if (!gs_plugin_loader_get_allow_updates (plugin_loader)) {
		gs_updates_page_set_state (self, GS_UPDATES_PAGE_STATE_MANAGED);
		return;
	}
	gs_updates_page_set_state (self, GS_UPDATES_PAGE_STATE_IDLE);
}

static void
gs_updates_page_upgrade_cancel_cb (GsUpgradeBanner *upgrade_banner,
                                   GsUpdatesPage *self)
{
	GsApp *app = gs_upgrade_banner_get_app (upgrade_banner);
	g_autoptr(GRefString) key = (app != NULL) ? gs_app_key_for_app (app) : NULL;
	const GsJobRecord *job = NULL;

	/* the download and the preparation of the install are the store's
	 * jobs, cancelled as any other */
	if (key != NULL)
		job = gs_state_lookup_job_for_key (gs_store_get_state (self->store), key, NULL);
	if (job == NULL)
		return;
	g_debug ("Cancelling upgrade job %" G_GUINT64_FORMAT, job->id);
	gs_store_post (self->store, gs_msg_new_intent (GS_INTENT_CANCEL, NULL, job->id));
}

static gboolean
gs_updates_page_setup (GsPage *page,
                       GsShell *shell,
                       GsPluginLoader *plugin_loader,
                       GCancellable *cancellable,
                       GError **error)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (page);
	g_autoptr(GsAppQuery) query = NULL;

	g_return_val_if_fail (GS_IS_UPDATES_PAGE (self), TRUE);

	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
		self->sections[i] = gs_updates_section_new (i, plugin_loader, page);
		gs_updates_section_set_size_groups (self->sections[i],
						    self->sizegroup_name,
						    self->sizegroup_button_label,
						    self->sizegroup_button_image,
						    self->sizegroup_header);
		gtk_widget_set_vexpand (GTK_WIDGET (self->sections[i]), FALSE);
		g_object_bind_property (G_OBJECT (self), "is-narrow",
					self->sections[i], "is-narrow",
					G_BINDING_SYNC_CREATE);
		g_signal_connect (self->sections[i], "notify::counter",
				  G_CALLBACK (section_notify_counter_cb),
				  self);
		gtk_box_append (GTK_BOX (self->updates_box), GTK_WIDGET (self->sections[i]));
	}

	self->shell = shell;

	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	g_signal_connect_object (self->plugin_loader, "notify::allow-updates",
				 G_CALLBACK (gs_updates_page_allow_updates_notify_cb),
				 self, 0);
	g_signal_connect_object (self->plugin_loader, "notify::network-available",
				 G_CALLBACK (gs_updates_page_network_available_or_metered_notify_cb),
				 self, 0);
	g_signal_connect_object (self->plugin_loader, "notify::network-metered",
				 G_CALLBACK (gs_updates_page_network_available_or_metered_notify_cb),
				 self, 0);
	self->cancellable = g_object_ref (cancellable);

	/* setup system upgrades */
	gs_upgrade_banner_set_store (GS_UPGRADE_BANNER (self->upgrade_banner), self->store);
	g_signal_connect (self->upgrade_banner, "download-clicked",
			  G_CALLBACK (gs_updates_page_upgrade_download_cb), self);
	g_signal_connect (self->upgrade_banner, "install-clicked",
			  G_CALLBACK (gs_updates_page_upgrade_install_cb), self);
	g_signal_connect (self->upgrade_banner, "cancel-clicked",
			  G_CALLBACK (gs_updates_page_upgrade_cancel_cb), self);

	gs_page_set_header_start_widget (GS_PAGE (self), self->header_start_box);

	/* setup update details window */
	g_signal_connect (self->button_updates_mobile, "clicked",
			  G_CALLBACK (gs_updates_page_button_mobile_refresh_cb),
			  self);
	g_signal_connect (self->button_updates_offline, "clicked",
			  G_CALLBACK (gs_updates_page_button_network_settings_cb),
			  self);

	/* set initial state */
	if (!gs_plugin_loader_get_allow_updates (self->plugin_loader))
		self->state = GS_UPDATES_PAGE_STATE_MANAGED;

	gs_store_add_load (self->store, SYSTEM_LOAD,
			   GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL,
			   gs_updates_page_load_system_cb, self);

	/* watched for the page's whole lifetime, at BACKGROUND priority: the
	 * reducer loads it once and keeps it live (ARCHITECTURE.md, 9.5). switch_to() raises it to FOCUS while shown. */
	query = gs_common_updates_query_new ();
	self->view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_BACKGROUND);
	g_signal_connect (self->view, "changed",
			  G_CALLBACK (gs_updates_page_view_changed_cb), self);
	gs_query_view_set_query (self->view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	gs_query_view_set_active (self->view, TRUE);
	self->committed_id = g_signal_connect (self->store, "committed",
					       G_CALLBACK (gs_updates_page_store_committed_cb),
					       self);

	gs_updates_page_refresh (self);
	return TRUE;
}

static void
gs_updates_page_get_property (GObject    *object,
                              guint       prop_id,
                              GValue     *value,
                              GParamSpec *pspec)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (object);

	switch ((GsUpdatesPageProperty) prop_id) {
	case PROP_IS_NARROW:
		g_value_set_boolean (value, gs_updates_page_get_is_narrow (self));
		break;
	case PROP_VADJUSTMENT:
		g_value_set_object (value, gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_updates)));
		break;
	case PROP_TITLE:
		g_value_set_string (value, C_("Apps to be updated", "Updates"));
		break;
	case PROP_COUNTER:
		g_value_set_uint (value, self->updates_counter);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_updates_page_set_property (GObject      *object,
                              guint         prop_id,
                              const GValue *value,
                              GParamSpec   *pspec)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (object);

	switch ((GsUpdatesPageProperty) prop_id) {
	case PROP_IS_NARROW:
		gs_updates_page_set_is_narrow (self, g_value_get_boolean (value));
		break;
	case PROP_VADJUSTMENT:
	case PROP_TITLE:
	case PROP_COUNTER:
		/* Read only */
		g_assert_not_reached ();
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_updates_page_dispose (GObject *object)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (object);

	gs_updates_page_remove_last_checked_timeout (self);

	g_cancellable_cancel (self->cancellable_refresh);
	g_clear_object (&self->cancellable_refresh);

	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
		if (self->sections[i] != NULL) {
			g_signal_handlers_disconnect_by_func (self->sections[i],
							      section_notify_counter_cb,
							      self);
			gtk_widget_unparent (GTK_WIDGET (self->sections[i]));
			self->sections[i] = NULL;
		}
	}

	if (self->view != NULL)
		g_signal_handlers_disconnect_by_func (self->view, gs_updates_page_view_changed_cb, self);
	g_clear_object (&self->view);

	if (self->store != NULL) {
		g_clear_signal_handler (&self->committed_id, self->store);
		gs_store_remove_load (self->store, SYSTEM_LOAD);
	}
	g_clear_object (&self->store);
	g_clear_pointer (&self->sections_by_key, g_hash_table_unref);
	g_clear_pointer (&self->placed, g_hash_table_unref);
	g_clear_pointer (&self->sort_keys, gs_sort_keys_free);
	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->cancellable);
	g_clear_signal_handler (&self->settings_changed_id, self->settings);
	g_clear_object (&self->settings);
	g_clear_object (&self->desktop_settings);

	g_clear_object (&self->sizegroup_name);
	g_clear_object (&self->sizegroup_button_label);
	g_clear_object (&self->sizegroup_button_image);
	g_clear_object (&self->sizegroup_header);

	G_OBJECT_CLASS (gs_updates_page_parent_class)->dispose (object);
}

static void
gs_updates_page_unmap (GtkWidget *widget)
{
	GsUpdatesPage *self = GS_UPDATES_PAGE (widget);

	/* Don’t need to update the ‘last checked’ label while the UI isn’t
	 * visible. The timer will be reinstated by update_ui_state() when the
	 * UI is next shown. */
	gs_updates_page_remove_last_checked_timeout (self);

	GTK_WIDGET_CLASS (gs_updates_page_parent_class)->unmap (widget);
}

static void
gs_updates_page_class_init (GsUpdatesPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_updates_page_get_property;
	object_class->set_property = gs_updates_page_set_property;
	object_class->dispose = gs_updates_page_dispose;

	widget_class->unmap = gs_updates_page_unmap;

	page_class->switch_to = gs_updates_page_switch_to;
	page_class->switch_from = gs_updates_page_switch_from;
	page_class->setup = gs_updates_page_setup;

	/**
	 * GsUpdatesPage:is-narrow:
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
	g_object_class_override_property (object_class, PROP_COUNTER, "counter");

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-updates-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, button_refresh);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, button_stop);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, header_spinner_start);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, header_start_box);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, updates_box);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, button_updates_mobile);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, button_updates_offline);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, updates_failed_page);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, uptodate_description);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, label_last_checked);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, scrolledwindow_updates);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, stack_updates);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, upgrade_banner);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, banner_end_of_life);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesPage, up_to_date_image);

	gtk_widget_class_bind_template_callback (widget_class, gs_updates_page_button_refresh_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_updates_page_button_stop_cb);
}

static void
gs_updates_page_init (GsUpdatesPage *self)
{
	g_type_ensure (GS_TYPE_UPGRADE_BANNER);

	gtk_widget_init_template (GTK_WIDGET (self));

#ifdef HAVE_PRIEL
	gs_updates_page_add_refresh_view (self);
#endif

	self->state = GS_UPDATES_PAGE_STATE_STARTUP;
	self->sort_keys = gs_sort_keys_new ();
	self->placed = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					      (GDestroyNotify) g_ref_string_release, NULL);

	self->settings = g_settings_new ("org.gnome.software");
	self->settings_changed_id = g_signal_connect (self->settings, "changed::check-timestamp",
						      G_CALLBACK (settings_changed_check_timestamp_cb),
						      self);

	self->desktop_settings = g_settings_new ("org.gnome.desktop.interface");

	self->sizegroup_name = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_label = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_image = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_header = gtk_size_group_new (GTK_SIZE_GROUP_VERTICAL);

}

/**
 * gs_updates_page_get_is_narrow:
 * @self: a #GsUpdatesPage
 *
 * Get the value of #GsUpdatesPage:is-narrow.
 *
 * Returns: %TRUE if the page is in narrow mode, %FALSE otherwise
 *
 * Since: 41
 */
gboolean
gs_updates_page_get_is_narrow (GsUpdatesPage *self)
{
	g_return_val_if_fail (GS_IS_UPDATES_PAGE (self), FALSE);

	return self->is_narrow;
}

/**
 * gs_updates_page_set_is_narrow:
 * @self: a #GsUpdatesPage
 * @is_narrow: %TRUE to set the page in narrow mode, %FALSE otherwise
 *
 * Set the value of #GsUpdatesPage:is-narrow.
 *
 * Since: 41
 */
void
gs_updates_page_set_is_narrow (GsUpdatesPage *self, gboolean is_narrow)
{
	g_return_if_fail (GS_IS_UPDATES_PAGE (self));

	is_narrow = !!is_narrow;

	if (self->is_narrow == is_narrow)
		return;

	self->is_narrow = is_narrow;
	if (self->is_narrow)
		gtk_image_set_pixel_size (GTK_IMAGE (self->up_to_date_image), 280);
	else
		gtk_image_set_pixel_size (GTK_IMAGE (self->up_to_date_image), 300);
	gs_updates_page_refresh_pull (self);
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_IS_NARROW]);
}

#ifdef ENABLE_UI_TRACE
/* Adds what the page shows to the object being built, for the UI trace of
 * the flow tests: the stack, the header spinner and each visible section */
void
gs_updates_page_describe_ui (GsUpdatesPage *self,
                             JsonBuilder   *builder)
{
	guint n_rows = gs_updates_page_get_n_rows (self);

	json_builder_set_member_name (builder, "stack");
	json_builder_add_string_value (builder, gtk_stack_get_visible_child_name (GTK_STACK (self->stack_updates)));
	/* whether what is shown has the height of the page */
	json_builder_set_member_name (builder, "fills");
	json_builder_add_boolean_value (builder,
					gtk_widget_get_height (self->stack_updates) + gtk_widget_get_height (self->banner_end_of_life) >=
					gtk_widget_get_height (GTK_WIDGET (self)));
	/* whether the page can be pulled down to look for updates */
	json_builder_set_member_name (builder, "pull");
#ifdef HAVE_PRIEL
	json_builder_add_string_value (builder,
				       priel_refresh_view_get_refreshing (PRIEL_REFRESH_VIEW (self->refresh_view)) ? "refreshing" :
				       priel_refresh_view_get_enabled (PRIEL_REFRESH_VIEW (self->refresh_view)) ? "on" : "off");
#else
	json_builder_add_string_value (builder, "off");
#endif
	json_builder_set_member_name (builder, "header_spinner");
	json_builder_add_boolean_value (builder, gtk_widget_get_visible (self->header_spinner_start));
	json_builder_set_member_name (builder, "n_rows");
	json_builder_add_int_value (builder, n_rows);
	json_builder_set_member_name (builder, "upgrade");
	json_builder_begin_object (builder);
	gs_upgrade_banner_describe_ui (GS_UPGRADE_BANNER (self->upgrade_banner), builder);
	json_builder_end_object (builder);
	json_builder_set_member_name (builder, "sections");
	json_builder_begin_array (builder);
	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
		if (self->sections[i] == NULL)
			continue;
		json_builder_begin_object (builder);
		gs_updates_section_describe_ui (self->sections[i], builder);
		json_builder_end_object (builder);
	}
	json_builder_end_array (builder);
}

gboolean
gs_updates_page_click_ui (GsUpdatesPage *self,
                          const gchar   *button)
{
	gboolean cancel;

	if (g_strcmp0 (button, "refresh") == 0)
		return gs_ui_trace_click (self->button_refresh);
#ifdef HAVE_PRIEL
	if (g_strcmp0 (button, "pull") == 0) {
		if (!priel_refresh_view_get_enabled (PRIEL_REFRESH_VIEW (self->refresh_view)))
			return FALSE;
		priel_refresh_view_set_refreshing (PRIEL_REFRESH_VIEW (self->refresh_view), TRUE);
		g_signal_emit_by_name (self->refresh_view, "refresh-requested");
		return TRUE;
	}
#endif
	if (g_strcmp0 (button, "upgrade-download") == 0)
		return gs_upgrade_banner_click_ui (GS_UPGRADE_BANNER (self->upgrade_banner), "download");
	if (g_strcmp0 (button, "upgrade-cancel") == 0)
		return gs_upgrade_banner_click_ui (GS_UPGRADE_BANNER (self->upgrade_banner), "cancel");
	if (g_strcmp0 (button, "download") == 0) {
		for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
			if (self->sections[i] != NULL &&
			    gs_updates_section_click_download_ui (self->sections[i]))
				return TRUE;
		}
		return FALSE;
	}
	if (g_strcmp0 (button, "details") == 0) {
		for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
			if (self->sections[i] != NULL &&
			    gs_updates_section_click_details_ui (self->sections[i]))
				return TRUE;
		}
		return FALSE;
	}
	if (g_strcmp0 (button, "update-all") != 0 &&
	    g_strcmp0 (button, "cancel") != 0)
		return FALSE;

	cancel = g_str_equal (button, "cancel");
	for (guint i = 0; i < GS_UPDATES_SECTION_KIND_LAST; i++) {
		if (self->sections[i] == NULL)
			continue;
		if (cancel && gs_updates_section_click_cancel_ui (self->sections[i]))
			return TRUE;
		if (!cancel && gs_updates_section_click_update_ui (self->sections[i]))
			return TRUE;
	}

	return FALSE;
}
#endif  /* ENABLE_UI_TRACE */
