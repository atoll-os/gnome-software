/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2014-2019 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <locale.h>
#include <string.h>
#include <glib/gi18n.h>

#include "lib/gs-appstream.h"

#include "gs-common.h"
#include "gs-utils.h"

#include "gs-details-page.h"
#include "gs-app-handle.h"
#include "gs-app-key.h"
#include "gs-derive.h"
#include "gs-store.h"
#include "gs-query-view.h"
#include "gs-result-model.h"
#include "gs-app-addon-row.h"
#include "gs-app-context-bar.h"
#include "gs-app-reviews-dialog.h"
#include "gs-app-translation-dialog.h"
#include "gs-app-version-history-row.h"
#include "gs-app-version-history-dialog.h"
#include "gs-description-box.h"
#include "gs-license-tile.h"
#include "gs-origin-popover-row.h"
#include "gs-progress-button.h"
#include "gs-screenshot-carousel.h"
#include "gs-screenshot-viewer.h"
#include "gs-star-widget.h"
#include "gs-summary-tile.h"
#include "gs-review-histogram.h"
#include "gs-review-dialog.h"
#include "gs-review-row.h"
#include "gs-toast.h"
#include "gs-ui-trace.h"

#ifdef ENABLE_DKMS
#include "gs-dkms-private.h"
#include "gs-dkms-dialog.h"
#endif

/* How many other developer apps can be shown; should be divisible by 3 and 2,
   to catch full width and smaller width without bottom gap */
#define N_DEVELOPER_APPS 18

#define GS_DETAILS_PAGE_REFINE_REQUIRE_FLAGS	GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_CATEGORIES | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_DEVELOPER_NAME | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_HISTORY | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_KUDOS | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN_HOSTNAME | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_PROJECT_GROUP | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_PROVENANCE | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_RELATED | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_SCREENSHOTS | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE_DATA | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_URL | \
						GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION

/* These take long to refine, for example as the metadata of the app or the
 * size of its data have to be read, so the page is shown before they are
 * known and updated when they are */
#define GS_DETAILS_PAGE_SLOW_REFINE_REQUIRE_FLAGS	(GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS | \
							GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS | \
							GS_PLUGIN_REFINE_REQUIRE_FLAGS_RELATED | \
							GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME | \
							GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION | \
							GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE | \
							GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE_DATA)
#define GS_DETAILS_PAGE_FAST_REFINE_REQUIRE_FLAGS	((GS_DETAILS_PAGE_REFINE_REQUIRE_FLAGS) & ~GS_DETAILS_PAGE_SLOW_REFINE_REQUIRE_FLAGS)

/* What the page needs of its app (ARCHITECTURE.md, 6.6): the fast fields
 * show the page; the slow ones, with the ratings and the reviews, fill it
 * in once it is shown, in one refine */
#define GS_DETAILS_PAGE_FAST_NEED	GS_DETAILS_PAGE_FAST_REFINE_REQUIRE_FLAGS
#define GS_DETAILS_PAGE_SLOW_NEED	(GS_DETAILS_PAGE_SLOW_REFINE_REQUIRE_FLAGS | \
					 GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING | \
					 GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEW_RATINGS | \
					 GS_PLUGIN_REFINE_REQUIRE_FLAGS_REVIEWS)

static void gs_details_page_refresh_addons (GsDetailsPage *self);
static void gs_details_page_refresh_all (GsDetailsPage *self);
static void gs_details_page_refresh_progress (GsDetailsPage *self);
static void gs_details_page_refresh_buttons (GsDetailsPage *self);
static void gs_details_page_refresh_action_bar (GsDetailsPage *self);
static void gs_details_page_update_handle (GsDetailsPage *self);
static void gs_details_page_update_needs (GsDetailsPage *self);
static void gs_details_page_need_changed (GsDetailsPage *self);
static gboolean gs_details_page_app_is_busy (GsDetailsPage *self);

typedef enum {
	GS_DETAILS_PAGE_STATE_LOADING,
	GS_DETAILS_PAGE_STATE_READY,
	GS_DETAILS_PAGE_STATE_FAILED
} GsDetailsPageState;

struct _GsDetailsPage
{
	GsPage			 parent_instance;

	GsPluginLoader		*plugin_loader;
	GCancellable		*cancellable;
	GCancellable		*app_cancellable;
	GsApp			*app;
	GsApp			*app_local_file;
	GsShell			*shell;
	GSettings		*settings;
	GsOdrsProvider		*odrs_provider;  /* (nullable) (owned), NULL if reviews are disabled */
	GAppInfoMonitor		*app_info_monitor; /* (owned) */
	gchar		       **packaging_format_preference; /* (owned) */
	GtkWidget		*app_reviews_dialog;
	GtkWidget		*review_dialog;
	GtkCssProvider		*origin_css_provider; /* (nullable) (owned) */
	GtkCssProvider		*developer_verified_image_css_provider; /* (nullable) (owned) */
	GtkCssProvider		*developer_verified_label_css_provider; /* (nullable) (owned) */
	gboolean		 origin_by_packaging_format; /* when TRUE, change the 'app' to the most preferred
								packaging format when the alternatives are found */
	gboolean		 is_narrow;
	gboolean		 title_visible;

	/* the store's view of self->app: its state, progress and actions
	 * (ARCHITECTURE.md, 8.4 and 9.3) */
	GsAppHandle		*handle;  /* (owned) (nullable) */
	gulong			 handle_notify_id;

	/* the page asks the store for the fields of its app, which is the
	 * store's object of the handle's key (ARCHITECTURE.md, 6.6); not for
	 * a metainfo file, which the store does not know */
	gboolean		 needs_app;
	/* the key whose needs the page watches while it is shown, and
	 * whether it watches the slow fields too, which it wants once the
	 * fast ones arrived */
	GRefString		*watched_key;  /* (owned) (nullable) */
	gboolean		 slow_watched;
	gboolean		 slow_wanted;
	/* the page was given another app to show, whose object the store
	 * refines for the needs once the page watches them */
	gboolean		 subject_changed;
	/* the status of the needs when the page last looked, to tell what
	 * arrived since */
	GsNeedStatus		 fast_status;
	GsNeedStatus		 slow_status;

	/* the alternates and the other apps of the developer, as queries the
	 * store keeps loaded while the page shows them (ARCHITECTURE.md, 9.1) */
	GsStore			*store;  /* (owned) */
	GsQueryView		*alternates_view;  /* (owned) (nullable) until setup */
	GsQueryView		*developer_apps_view;  /* (owned) (nullable) until setup */
	/* the alternates were shown for this load; until then, the page
	 * may take the instance of the app the alternates have */
	gboolean		 alternates_shown;
	GPtrArray		*alternates_keys;  /* (owned) (nullable), the keys shown */
	GsResultModel		*developer_apps_model;  /* (owned) */
	/* (owned) (nullable), the keys of the developer's apps result the
	 * model was last made from, for the app and handle it had then */
	GPtrArray		*developer_apps_keys;

	GtkWidget		*application_details_icon;
	GtkWidget		*application_details_summary;
	GtkWidget		*application_details_title;
	GtkWidget		*box_addons;
	GtkWidget		*box_details;
	GtkWidget		*box_details_description;
	GtkWidget		*box_details_header;
	GtkWidget		*box_details_header_not_icon;
	GtkWidget		*label_webapp_warning;
	GtkWidget		*star;
	GtkWidget		*label_review_count;
	GtkWidget		*screenshot_carousel;
	GtkWidget		*button_details_launch;
	GtkStack		*links_stack;
	GtkWidget		*label_no_metadata_info;
	AdwActionRow		*project_website_row;
	AdwActionRow		*donate_row;
	AdwActionRow		*translate_row;
	AdwActionRow		*report_an_issue_row;
	AdwActionRow		*help_row;
	AdwActionRow		*contact_row;
	GtkWidget		*button_install;
	GtkWidget		*button_update;
	GtkWidget		*button_remove;
	GsProgressButton	*button_cancel;
	GtkWidget		*infobar_details_eol;
	GtkWidget		*label_eol;
	GtkWidget		*infobar_details_problems_label;
	GtkWidget		*infobar_details_app_norepo;
	GtkWidget		*infobar_details_app_repo;
	GtkWidget		*infobar_details_package_baseos;
	GtkWidget		*label_package_baseos;
	GtkWidget		*infobar_details_repo;
	GtkWidget		*infobar_app_data;
	GtkWidget		*infobar_app_data_label;
	GtkWidget		*label_progress_percentage;
	GtkWidget		*label_progress_status;
	GsAppContextBar		*context_bar;
	GtkLabel		*developer_name_label;
	GtkWidget		*developer_verified_image;
	GtkWidget		*developer_verified_label;
	AdwStatusPage           *page_failed;
	GtkWidget		*list_box_addons;
	GtkWidget		*list_box_featured_review;
	GtkWidget		*list_box_reviews_summary;
	GtkWidget		*list_box_version_history;
	GtkWidget		*row_latest_version;
	GtkWidget		*version_history_button_row;
	GtkWidget		*box_reviews;
	GtkWidget		*box_reviews_internal;
	GtkWidget		*histogram;
	GtkWidget		*histogram_row;
	GtkWidget		*write_review_button_row;
	GtkWidget		*scrolledwindow_details;
	GtkWidget		*box_install_remove;
	GtkWidget		*action_bar_revealer;
	GsProgressButton	*button_bar;
	GtkWidget		*stack_details;
	GtkWidget		*box_with_source;
	GtkWidget		*origin_popover;
	GtkWidget		*origin_popover_list_box;
	GtkWidget		*origin_box;
	GtkWidget		*origin_packaging_image;
	GtkWidget		*origin_packaging_label;
	GtkWidget		*box_license;
	GsLicenseTile		*license_tile;
	AdwBanner               *translation_banner;
	GtkWidget		*developer_apps_heading;
	GtkWidget		*box_developer_apps;
	gchar			*last_developer_name;
};

G_DEFINE_TYPE (GsDetailsPage, gs_details_page, GS_TYPE_PAGE)

enum {
	SIGNAL_METAINFO_LOADED,
	SIGNAL_APP_CLICKED,
	SIGNAL_LAST
};

typedef enum {
	PROP_ODRS_PROVIDER = 1,
	PROP_IS_NARROW,
	/* Override properties: */
	PROP_TITLE,
} GsDetailsPageProperty;

static GParamSpec *obj_props[PROP_IS_NARROW + 1] = { NULL, };
static guint signals[SIGNAL_LAST] = { 0 };

/* The result of @view to show while the page is shown: one the store has
 * loaded, when no load of it runs or is due, as it is current or the last
 * load failed; else %NULL. The views watch their queries while the page is
 * shown, and a new query before the old one (ARCHITECTURE.md, 3.2). */
static const GsResultSet *
get_ready_result (GsDetailsPage *self,
		  GsQueryView   *view)
{
	const GsState *state = gs_store_get_state (self->store);
	const GsResultSet *result;
	GsResultStatus status;

	if (!gs_query_view_get_active (view))
		return NULL;
	result = gs_query_view_get_result (view);
	if (result == NULL || !result->loaded)
		return NULL;
	status = gs_result_set_get_status (result);
	if (status == GS_RESULT_STATUS_FAILED)
		return result;
	if (status != GS_RESULT_STATUS_READY || gs_result_set_is_stale (result, state))
		return NULL;
	return result;
}

static void
gs_details_page_cancel_cb (GCancellable *cancellable,
			   GsDetailsPage *self)
{
	if (self->app_reviews_dialog)
		adw_dialog_force_close (ADW_DIALOG (self->app_reviews_dialog));
	if (self->review_dialog)
		adw_dialog_force_close (ADW_DIALOG (self->review_dialog));
}

static GsDetailsPageState
gs_details_page_get_state (GsDetailsPage *self)
{
	const gchar *visible_child_name = gtk_stack_get_visible_child_name (GTK_STACK (self->stack_details));

	if (g_str_equal (visible_child_name, "spinner"))
		return GS_DETAILS_PAGE_STATE_LOADING;
	else if (g_str_equal (visible_child_name, "ready"))
		return GS_DETAILS_PAGE_STATE_READY;
	else if (g_str_equal (visible_child_name, "failed"))
		return GS_DETAILS_PAGE_STATE_FAILED;
	else
		g_assert_not_reached ();
}

static void
gs_details_page_set_state (GsDetailsPage *self,
                           GsDetailsPageState state)
{
	if (state == gs_details_page_get_state (self))
		return;

	/* stack */
	switch (state) {
	case GS_DETAILS_PAGE_STATE_LOADING:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_details), "spinner");
		break;
	case GS_DETAILS_PAGE_STATE_READY:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_details), "ready");
		break;
	case GS_DETAILS_PAGE_STATE_FAILED:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack_details), "failed");
		break;
	default:
		g_assert_not_reached ();
	}

	/* the page title will have changed */
	g_object_notify (G_OBJECT (self), "title");
}

/* The state the header shows: derived by the store (ARCHITECTURE.md, 8.4) */
static GsAppState
gs_details_page_get_app_state (GsDetailsPage *self)
{
	return gs_app_handle_state_to_show (self->handle, self->app);
}

/* The record's kind and quirks once the store has them (ARCHITECTURE.md,
 * 9.4), the object's until then */
static AsComponentKind
gs_details_page_get_kind (GsDetailsPage *self)
{
	return gs_app_handle_get_kind_or_app (self->handle, self->app);
}

static gboolean
gs_details_page_has_quirk (GsDetailsPage *self,
			   GsAppQuirk     quirk)
{
	return gs_app_handle_has_quirk_or_app (self->handle, self->app, quirk);
}

static GsAppActions
gs_details_page_get_actions (GsDetailsPage *self)
{
	if (self->handle == NULL)
		return GS_APP_ACTIONS_NONE;
	return gs_app_handle_get_actions (self->handle);
}

/* The action the page shows as pending, with Cancel standing for it */
typedef enum {
	PENDING_ACTION_NONE,
	PENDING_ACTION_INSTALL,
	PENDING_ACTION_UNINSTALL,
	PENDING_ACTION_UPDATE,
	PENDING_ACTION_QUEUED,	/* waits for the network */
} PendingAction;

/* An operation which waits, for another one or for the network, is what
 * the page shows as pending: the store's derived actions say so, whatever
 * other jobs of the app, such as refines, run. */
static PendingAction
gs_details_page_get_pending_action (GsDetailsPage *self)
{
	const GsAppRecord *record;

	if (!(gs_details_page_get_actions (self) & GS_APP_ACTIONS_PENDING))
		return PENDING_ACTION_NONE;

	switch (gs_details_page_get_app_state (self)) {
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
		return PENDING_ACTION_QUEUED;
	case GS_APP_STATE_REMOVING:
		return PENDING_ACTION_UNINSTALL;
	default:
		break;
	}

	record = gs_app_handle_get_record (self->handle);
	if (record != NULL && record->install != NULL &&
	    (record->install->presence == GS_APP_STATE_UPDATABLE ||
	     record->install->presence == GS_APP_STATE_UPDATABLE_LIVE))
		return PENDING_ACTION_UPDATE;
	return PENDING_ACTION_INSTALL;
}

static gboolean
gs_details_page_app_has_pending_action (GsDetailsPage *self)
{
	return gs_details_page_get_pending_action (self) != PENDING_ACTION_NONE;
}

typedef enum {
	LAUNCH_NONE,
	LAUNCH_PENDING,	/* installed, but GLib's index does not know its desktop file yet */
	LAUNCH_READY,
} LaunchState;

/* Whether the app can be launched. An app which was just installed has its
 * desktop file exported, but GLib's index of the desktop files only learns
 * about it from a file monitor, a little later: until then Open shows but
 * is insensitive, so the buttons do not change their layout (R13). */
static LaunchState
gs_details_page_get_launch_state (GsDetailsPage *self)
{
	const gchar *desktop_id;
	GDesktopAppInfo *desktop_appinfo;
	g_autoptr(GAppInfo) appinfo = NULL;

	if (!self->app)
		return LAUNCH_NONE;

	switch (gs_details_page_get_app_state (self)) {
	case GS_APP_STATE_INSTALLED:
	case GS_APP_STATE_UPDATABLE:
	case GS_APP_STATE_UPDATABLE_LIVE:
		break;
	default:
		return LAUNCH_NONE;
	}

	if (gs_details_page_has_quirk (self, GS_APP_QUIRK_NOT_LAUNCHABLE) ||
	    gs_details_page_has_quirk (self, GS_APP_QUIRK_PARENTAL_NOT_LAUNCHABLE))
		return LAUNCH_NONE;

	/* don't show the launch button if the app doesn't have a desktop ID */
	if (gs_app_get_id (self->app) == NULL)
		return LAUNCH_NONE;

	desktop_id = gs_app_get_launchable (self->app, AS_LAUNCHABLE_KIND_DESKTOP_ID);
	if (!desktop_id)
		desktop_id = gs_app_get_id (self->app);
	if (!desktop_id)
		return LAUNCH_NONE;

	desktop_appinfo = gs_utils_get_desktop_app_info (desktop_id);
	if (!desktop_appinfo)
		return gs_app_get_launchable (self->app, AS_LAUNCHABLE_KIND_DESKTOP_ID) != NULL ?
		       LAUNCH_PENDING : LAUNCH_NONE;

	appinfo = G_APP_INFO (desktop_appinfo);

	return g_app_info_should_show (appinfo) ? LAUNCH_READY : LAUNCH_NONE;
}

/* Hides the origin button; @why names the reason in the UI trace */
static void
gs_details_page_hide_origin_button (GsDetailsPage *self,
				    const gchar   *why)
{
	if (!gtk_widget_get_visible (self->origin_box))
		return;
	GS_UI_TRACE_EVENT ("origin-hidden", why);
	gtk_widget_set_visible (self->origin_box, FALSE);
}

static void
gs_details_page_update_origin_button (GsDetailsPage *self,
				      gboolean sensitive)
{
	const gchar *packaging_icon;
	const gchar *packaging_base_css_color;
	g_autofree gchar *css = NULL;
	g_autofree gchar *origin_ui = NULL;

	if (self->app == NULL ||
	    gs_shell_get_mode (self->shell) != GS_SHELL_MODE_DETAILS) {
		gs_details_page_hide_origin_button (self, "not-shown");
		return;
	}

	origin_ui = gs_app_dup_origin_ui (self->app, FALSE);
	gtk_label_set_text (GTK_LABEL (self->origin_packaging_label), origin_ui != NULL ? origin_ui : "");

	gtk_widget_set_sensitive (self->origin_box, sensitive);
	gtk_widget_set_visible (self->origin_box, TRUE);

	packaging_icon = gs_app_get_metadata_item (self->app, "GnomeSoftware::PackagingIcon");
	if (packaging_icon == NULL)
		packaging_icon = "package-generic-symbolic";

	packaging_base_css_color = gs_app_get_metadata_item (self->app, "GnomeSoftware::PackagingBaseCssColor");

	gtk_image_set_from_icon_name (GTK_IMAGE (self->origin_packaging_image), packaging_icon);

	if (packaging_base_css_color != NULL)
		css = g_strdup_printf ("color: @%s;\n", packaging_base_css_color);

	gs_utils_widget_set_css (self->origin_packaging_image, &self->origin_css_provider, css);
	gs_utils_widget_set_css (self->developer_verified_image, &self->developer_verified_image_css_provider, css);
	gs_utils_widget_set_css (self->developer_verified_label, &self->developer_verified_label_css_provider, css);
}

static void
gs_details_page_switch_to (GsPage *page)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (page);
	GtkAdjustment *adj;

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_DETAILS) {
		g_warning ("Called switch_to(details) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	/* the alternates and other developer apps are loaded again if they are
	 * not current, and so is the app; what arrived while the page was
	 * hidden is shown */
	gs_query_view_set_active (self->alternates_view, TRUE);
	gs_query_view_set_active (self->developer_apps_view, TRUE);
	gs_details_page_update_needs (self);
	gs_details_page_need_changed (self);

	/* not set, perhaps file-to-app */
	if (self->app == NULL) {
		/* hide the alternates */
		gs_details_page_hide_origin_button (self, "no-app");
		return;
	}

	adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_details));
	gtk_adjustment_set_value (adj, gtk_adjustment_get_lower (adj));

	gs_grab_focus_when_mapped (self->scrolledwindow_details);
}

static void
gs_details_page_switch_from (GsPage *page)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (page);

	/* a hidden page does not keep its queries loaded, nor the app */
	gs_query_view_set_active (self->alternates_view, FALSE);
	gs_query_view_set_active (self->developer_apps_view, FALSE);
	gs_details_page_update_needs (self);
}

/* Hides the developer's apps; they are shown again from the next result */
static void
gs_details_page_clear_developer_apps (GsDetailsPage *self)
{
	g_clear_pointer (&self->developer_apps_keys, g_ptr_array_unref);
	gs_result_model_set_keys (self->developer_apps_model, NULL, 0);
	gtk_widget_set_visible (self->box_developer_apps, FALSE);
}

/* Stops showing the alternates and the developer's apps of the app shown
 * so far, as another one is loaded */
static void
gs_details_page_drop_queries (GsDetailsPage *self)
{
	gs_query_view_set_query (self->alternates_view, NULL, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	gs_query_view_set_query (self->developer_apps_view, NULL, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	g_clear_pointer (&self->alternates_keys, g_ptr_array_unref);
	g_clear_pointer (&self->last_developer_name, g_free);
	gs_details_page_clear_developer_apps (self);
}

static void
gs_details_page_refresh_progress (GsDetailsPage *self)
{
	guint percentage;
	GsAppState state;
	GsAppActions actions = gs_details_page_get_actions (self);
	gboolean store_runs_it = (actions & GS_APP_ACTIONS_CANCEL) != 0;

	/* cancel button: the store says whether an operation runs or waits,
	 * and whether it can still be cancelled; the plugin, through the
	 * operation's progress, whether it went too far to cancel */
	state = gs_details_page_get_app_state (self);
	if (store_runs_it) {
		gtk_widget_set_visible (GTK_WIDGET (self->button_cancel), TRUE);
		gtk_widget_set_sensitive (GTK_WIDGET (self->button_cancel),
					  (actions & GS_APP_ACTIONS_CANCEL_SENSITIVE) != 0);
	} else {
		switch (state) {
		case GS_APP_STATE_INSTALLING:
		case GS_APP_STATE_REMOVING:
		case GS_APP_STATE_DOWNLOADING:
			gtk_widget_set_visible (GTK_WIDGET (self->button_cancel), TRUE);
			/* If the app is installing, the user can only cancel it if
			 * 1) They haven't already, and
			 * 2) the plugin hasn't said that they can't, for example if a
			 *    package manager has already gone 'too far'
			 */
			gtk_widget_set_sensitive (GTK_WIDGET (self->button_cancel),
						  !g_cancellable_is_cancelled (self->app_cancellable) &&
						   gs_app_get_allow_cancel (self->app));
			break;
		default:
			gtk_widget_set_visible (GTK_WIDGET (self->button_cancel), FALSE);
			break;
		}
	}

	/* progress status label */
	switch (state) {
	case GS_APP_STATE_REMOVING:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		gtk_label_set_label (GTK_LABEL (self->label_progress_status),
				     _("Removing…"));
		break;
	case GS_APP_STATE_INSTALLING:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		gtk_label_set_label (GTK_LABEL (self->label_progress_status),
				     _("Installing"));
		break;
	case GS_APP_STATE_DOWNLOADING:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		gtk_label_set_label (GTK_LABEL (self->label_progress_status),
				     _("Downloading"));
		break;
	case GS_APP_STATE_PENDING_INSTALL:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		if (gs_details_page_has_quirk (self, GS_APP_QUIRK_NEEDS_REBOOT))
			gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Requires restart to finish install"));
		else
			gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Pending install"));
		break;
	case GS_APP_STATE_PENDING_REMOVE:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		if (gs_details_page_has_quirk (self, GS_APP_QUIRK_NEEDS_REBOOT))
			gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Requires restart to finish remove"));
		else
			gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Pending remove"));
		break;

	default:
		gtk_widget_set_visible (self->label_progress_status, FALSE);
		break;
	}
	switch (gs_details_page_get_pending_action (self)) {
	case PENDING_ACTION_UNINSTALL:
		/* an uninstall can wait for the end of the install */
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		/* Translators: This string is shown when uninstalling an app. */
		gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Uninstalling…"));
		break;
	case PENDING_ACTION_INSTALL:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		gtk_label_set_label (GTK_LABEL (self->label_progress_status),
				     /* TRANSLATORS: This is a label on top of the app's progress
				      * bar to inform the user that the app should be installed soon */
				     _("Pending installation…"));
		break;
	case PENDING_ACTION_UPDATE:
		gtk_widget_set_visible (self->label_progress_status, TRUE);
		gtk_label_set_label (GTK_LABEL (self->label_progress_status),
				     /* TRANSLATORS: This is a label on top of the app's progress
				      * bar to inform the user that the app should be updated soon */
				     _("Pending update…"));
		break;
	case PENDING_ACTION_QUEUED:
		gtk_widget_set_visible (self->label_progress_status, FALSE);
		break;
	case PENDING_ACTION_NONE:
	default:
		break;
	}

	/* percentage bar; a pending operation has none yet, and keeps its
	 * pending label */
	if (gs_details_page_app_has_pending_action (self)) {
		gtk_widget_set_visible (self->label_progress_percentage, FALSE);
		gs_progress_button_set_progress (self->button_cancel, 0);
		gs_progress_button_set_progress (self->button_bar, 0);
		gs_progress_button_set_show_progress (self->button_cancel, TRUE);
		gs_details_page_refresh_action_bar (self);
		return;
	}

	switch (state) {
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_REMOVING:
	case GS_APP_STATE_DOWNLOADING:
		if (store_runs_it) {
			guint progress = gs_app_handle_get_progress (self->handle);

			percentage = (progress == GS_OP_PROGRESS_UNKNOWN) ? GS_APP_PROGRESS_UNKNOWN : progress;
		} else {
			percentage = gs_app_get_progress (self->app);
		}
		if (percentage == GS_APP_PROGRESS_UNKNOWN) {
			if (state == GS_APP_STATE_DOWNLOADING) {
				/* Translators: This string is shown when downloading an app before install. */
				gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Downloading…"));
			} else if (state == GS_APP_STATE_INSTALLING) {
				/* Translators: This string is shown when preparing to download and install an app. */
				gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Preparing…"));
			} else {
				/* Translators: This string is shown when uninstalling an app. */
				gtk_label_set_label (GTK_LABEL (self->label_progress_status), _("Uninstalling…"));
			}

			gtk_widget_set_visible (self->label_progress_status, TRUE);
			gtk_widget_set_visible (self->label_progress_percentage, FALSE);
			gs_progress_button_set_progress (self->button_cancel, percentage);
			gs_progress_button_set_progress (self->button_bar, percentage);
			gs_progress_button_set_show_progress (self->button_cancel, TRUE);
			break;
		} else if (percentage <= 100) {
			g_autofree gchar *str = g_strdup_printf ("%u%%", percentage);
			gtk_label_set_label (GTK_LABEL (self->label_progress_percentage), str);
			gtk_widget_set_visible (self->label_progress_percentage, TRUE);
			gs_progress_button_set_progress (self->button_cancel, percentage);
			gs_progress_button_set_progress (self->button_bar, percentage);
			gs_progress_button_set_show_progress (self->button_cancel, TRUE);
			break;
		}
		/* FALLTHROUGH */
	default:
		gtk_widget_set_visible (self->label_progress_percentage, FALSE);
		gs_progress_button_set_show_progress (self->button_cancel, FALSE);
		gs_progress_button_set_progress (self->button_cancel, 0);
		gs_progress_button_set_progress (self->button_bar, 0);
		break;
	}

	gs_details_page_refresh_action_bar (self);
}

static gboolean
gs_details_page_refresh_idle (gpointer user_data)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);

	if (gs_shell_get_mode (self->shell) == GS_SHELL_MODE_DETAILS) {
		/* update widgets */
		gs_details_page_refresh_all (self);
	}

	g_object_unref (self);
	return G_SOURCE_REMOVE;
}

static void
gs_details_page_refresh_app_data_info (GsDetailsPage *self)
{
	g_autofree gchar *dir = NULL;
	gboolean visible = TRUE;
	AsBundleKind bundle_kind;

	if (self->app == NULL || gs_app_handle_is_installed_or_app (self->handle, self->app)) {
		gtk_widget_set_visible (self->infobar_app_data, FALSE);
		return;
	}

	gs_utils_get_app_data_dir (self->app, &dir);
	if (dir == NULL) {
		gtk_widget_set_visible (self->infobar_app_data, FALSE);
		return;
	}

	bundle_kind = gs_app_get_bundle_kind (self->app);

	/* Multiple remotes can provide the app, thus check whether
	   any alternative is a flatpak and is installed. */
	for (GtkWidget *child = gtk_widget_get_first_child (self->origin_popover_list_box);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsApp *alternative_app;

		g_assert (GS_IS_ORIGIN_POPOVER_ROW (child));

		alternative_app = gs_origin_popover_row_get_app (GS_ORIGIN_POPOVER_ROW (child));
		if (gs_app_get_bundle_kind (alternative_app) == bundle_kind &&
		    gs_app_is_installed (alternative_app)) {
			visible = FALSE;
			break;
		}
	}

	if (visible) {
		g_autofree gchar *tmp = NULL;
		/* Translators: the "%s" is replaced with an app name */
		tmp = g_strdup_printf (_("%s is not installed, but it still has data present."), gs_app_handle_get_name_or_app (self->handle, self->app));
		gtk_label_set_label (GTK_LABEL (self->infobar_app_data_label), tmp);
	}

	gtk_widget_set_visible (self->infobar_app_data, visible);
}

static void
gs_details_page_app_data_clear_button_cb (GtkWidget *widget, GsDetailsPage *self)
{
	if (gs_utils_remove_app_data_dir (self->app, self->plugin_loader))
		gs_details_page_refresh_app_data_info (self);
}

/* Sets the app icon. Falls back to 96px and 64px if 128px isn’t available,
 * which sometimes happens at 2× scale factor (hi-DPI), and to the generic
 * icon if the app has none yet; a remote icon is downloaded in the
 * background and announced by the app handle’s "icons" notification. */
static void
gs_details_page_refresh_icon (GsDetailsPage *self)
{
	const struct {
		guint icon_size;
		const gchar *fallback_icon_name;  /* (nullable) */
	} icon_fallbacks[] = {
		{ 128, NULL },
		{ 96, NULL },
		{ 64, NULL },
		{ 128, "org.gnome.Software.Generic" },
	};
	g_autoptr(GIcon) icon = NULL;

	for (gsize i = 0; i < G_N_ELEMENTS (icon_fallbacks) && icon == NULL; i++) {
		icon = gs_app_get_icon_for_size (self->app,
						 icon_fallbacks[i].icon_size,
						 gtk_widget_get_scale_factor (self->application_details_icon),
						 icon_fallbacks[i].fallback_icon_name);
	}

	gtk_image_set_from_gicon (GTK_IMAGE (self->application_details_icon), icon);
}

static void
handle_notify_cb (GObject    *object,
		  GParamSpec *pspec,
		  gpointer    user_data)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);

	/* fields the page needs arrived, or are being refreshed */
	if (g_strcmp0 (pspec->name, "need") == 0) {
		gs_details_page_need_changed (self);
		return;
	}

	/* the icon was downloaded: only the icon changes */
	if (g_strcmp0 (pspec->name, "icons") == 0) {
		if (self->app != NULL)
			gs_details_page_refresh_icon (self);
		return;
	}

	/* the store committed a change of the app's state, progress or
	 * actions: the header shows it in the same frame */
	gs_details_page_refresh_progress (self);
	gs_details_page_refresh_buttons (self);

	/* a change of the state or the quirks shows beyond the header */
	if (g_strcmp0 (pspec->name, "state") == 0 ||
	    g_strcmp0 (pspec->name, "quirk") == 0)
		g_idle_add (gs_details_page_refresh_idle, g_object_ref (self));
}

/* Takes the store's handle for the key of self->app. */
static void
gs_details_page_update_handle (GsDetailsPage *self)
{
	/* the developer's apps are shown without the app's own key */
	if (gs_store_bind_handle (gs_plugin_loader_get_store (self->plugin_loader), self->app,
				  &self->handle, &self->handle_notify_id,
				  G_CALLBACK (handle_notify_cb), self))
		g_clear_pointer (&self->developer_apps_keys, g_ptr_array_unref);

	/* the page needs the fields of the key it shows */
	gs_details_page_update_needs (self);
}

static void
gs_details_page_link_row_activated_cb (AdwActionRow *row, GsDetailsPage *self)
{
	gs_shell_show_uri (self->shell, adw_action_row_get_subtitle (row));
}

static void
gs_details_page_license_tile_get_involved_activated_cb (GsLicenseTile *license_tile,
							GsDetailsPage *self)
{
	g_autofree gchar *license_url = NULL;
	const gchar *uri = NULL;

	if (gs_app_handle_get_license_is_free_or_app (self->handle, self->app)) {
#if AS_CHECK_VERSION(0, 15, 3)
		uri = gs_app_get_url (self->app, AS_URL_KIND_CONTRIBUTE);
#endif
		if (uri == NULL)
			uri = gs_app_get_url (self->app, AS_URL_KIND_HOMEPAGE);
	} else {
		if (gs_app_handle_get_license_or_app (self->handle, self->app) == NULL) {
			uri = "help:gnome-software/software-metadata#license";
		} else {
			license_url = as_get_license_url (gs_app_handle_get_license_or_app (self->handle, self->app));

			if (license_url != NULL && *license_url != '\0') {
				uri = license_url;
			} else {
				/* Page to explain the differences between FOSS and proprietary
				 * software. This is a page on the gnome-software wiki for now,
				 * so that we can update the content independently of the release
				 * cycle. Likely, we will link to a more authoritative source
				 * to explain the differences.
				 * Ultimately, we could ship a user manual page to explain the
				 * differences (so that it’s available offline), but that’s too
				 * much work for right now. */
				uri = "help:gnome-software/software-licensing";
			}
		}
	}

	gs_shell_show_uri (self->shell, uri);
}

static void
gs_details_page_translation_banner_clicked_cb (GsDetailsPage *self)
{
	AdwDialog *dialog;

	dialog = ADW_DIALOG (gs_app_translation_dialog_new (self->app));
	gs_app_translation_dialog_set_store (GS_APP_TRANSLATION_DIALOG (dialog),
					     gs_plugin_loader_get_store (self->plugin_loader));
	adw_dialog_present (dialog, GTK_WIDGET (self));
}

static void
gs_details_page_set_description (GsDetailsPage *self, const gchar *tmp)
{
	gs_description_box_set_text (GS_DESCRIPTION_BOX (self->box_details_description), tmp);
	gs_description_box_set_collapsed (GS_DESCRIPTION_BOX (self->box_details_description), TRUE);
	gtk_widget_set_visible (self->label_webapp_warning, gs_details_page_get_kind (self) == AS_COMPONENT_KIND_WEB_APP);
}

static gboolean
app_origin_equal (GsApp *a,
                  GsApp *b)
{
	g_autofree gchar *a_origin_ui = NULL, *b_origin_ui = NULL;
	GFile *a_local_file, *b_local_file;

	if (a == b)
		return TRUE;

	a_origin_ui = gs_app_dup_origin_ui (a, TRUE);
	b_origin_ui = gs_app_dup_origin_ui (b, TRUE);

	a_local_file = gs_app_get_local_file (a);
	b_local_file = gs_app_get_local_file (b);

	/* Compare all the fields used in GsOriginPopoverRow. */
	if (g_strcmp0 (a_origin_ui, b_origin_ui) != 0)
		return FALSE;

	if (!((a_local_file == NULL && b_local_file == NULL) ||
	      (a_local_file != NULL && b_local_file != NULL &&
	       g_file_equal (a_local_file, b_local_file))))
		return FALSE;

	if (g_strcmp0 (gs_app_get_origin_hostname (a),
		       gs_app_get_origin_hostname (b)) != 0)
		return FALSE;

	if (gs_app_get_bundle_kind (a) != gs_app_get_bundle_kind (b))
		return FALSE;

	if (gs_app_get_scope (a) != gs_app_get_scope (b))
		return FALSE;

	if (g_strcmp0 (gs_app_get_branch (a), gs_app_get_branch (b)) != 0)
		return FALSE;

	if (g_strcmp0 (gs_app_get_version (a), gs_app_get_version (b)) != 0)
		return FALSE;

	return TRUE;
}

static gint
gs_details_page_get_app_packaging_format_preference_index (GsDetailsPage *self,
							   GsApp *app)
{
	const gchar *packaging_format;
	guint packaging_format_len;

	/* Index 0 means unspecified packaging format in the preference array */
	if (self->packaging_format_preference == NULL)
		return 0;

	packaging_format = gs_app_get_packaging_format_raw (app);
	if (packaging_format == NULL)
		return 0;

	packaging_format_len = strlen (packaging_format);

	/* The preference can be defined either as the packaging format
	   on its own, like "rpm", or with an origin name, like "flatpak:flathub".
	   The packaging format can be empty too, then is prefered the origin,
	   like: ":system" prefers any "system" origin.*/
	for (guint i = 0; self->packaging_format_preference[i]; i++) {
		const gchar *preference = self->packaging_format_preference[i];
		if (preference[0] == ':') {
			const gchar *origin = gs_app_get_origin (app);
			if (origin != NULL &&
			    g_ascii_strcasecmp (origin, preference + 1) == 0)
				return (gint) i + 1;
		} else if (g_ascii_strncasecmp (preference, packaging_format, packaging_format_len) == 0) {
			if (preference[packaging_format_len] == '\0')
				return (gint) i + 1;
			if (preference[packaging_format_len] == ':') {
				const gchar *origin = gs_app_get_origin (app);
				if (origin != NULL &&
				    g_ascii_strcasecmp (origin, preference + packaging_format_len + 1) == 0)
					return (gint) i + 1;
			}
		}
	}

	return 0;
}

static gint
sort_by_packaging_format_preference (GsApp *app1,
				     GsApp *app2,
				     gpointer user_data)
{
	GsDetailsPage *self = user_data;
	gint index1, index2;

	index1 = gs_details_page_get_app_packaging_format_preference_index (self, app1);
	index2 = gs_details_page_get_app_packaging_format_preference_index (self, app2);

	if (index1 == index2) {
		gboolean app1_verified = gs_app_has_quirk (app1, GS_APP_QUIRK_DEVELOPER_VERIFIED);
		gboolean app2_verified = gs_app_has_quirk (app2, GS_APP_QUIRK_DEVELOPER_VERIFIED);
		g_autofree gchar *a1_origin = NULL;
		g_autofree gchar *a2_origin = NULL;

		/* Prefer verified before unverified formats */
		if (app1_verified != app2_verified)
			return app1_verified ? -1 : 1;

		a1_origin = gs_app_dup_origin_ui (app1, TRUE);
		a2_origin = gs_app_dup_origin_ui (app2, TRUE);

		return gs_utils_sort_strcmp (a1_origin, a2_origin);
	}

	/* Index 0 means unspecified packaging format in the preference array,
	   thus move these at the end. */
	if (index1 == 0 || index2 == 0)
		return index1 == 0 ? 1 : -1;

	return index1 - index2;
}

static void
gs_details_page_refresh_screenshots (GsDetailsPage *self)
{
	if (self->app != NULL) {
		gboolean is_online = gs_plugin_loader_get_network_available (self->plugin_loader);
		gboolean has_screenshots;

		gs_screenshot_carousel_load_screenshots (GS_SCREENSHOT_CAROUSEL (self->screenshot_carousel),
							 gs_app_get_screenshots (self->app),
							 gs_app_get_kind (self->app),
							 is_online, NULL);
		has_screenshots = gs_screenshot_carousel_get_has_screenshots (GS_SCREENSHOT_CAROUSEL (self->screenshot_carousel));
		gtk_widget_set_visible (self->screenshot_carousel, has_screenshots);
	} else {
		gtk_widget_set_visible (self->screenshot_carousel, FALSE);
	}
}

static void _set_app (GsDetailsPage *self, GsApp *app);
static void gs_details_page_switch_source (GsDetailsPage *self, GsApp *app);

/* Whether the app is installed from a source, or on its way to or from
 * being installed from it */
static gboolean
app_state_is_in_use (GsAppState state)
{
	switch (state) {
	case GS_APP_STATE_INSTALLED:
	case GS_APP_STATE_UPDATABLE:
	case GS_APP_STATE_UPDATABLE_LIVE:
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_DOWNLOADING:
	case GS_APP_STATE_REMOVING:
	case GS_APP_STATE_PENDING_INSTALL:
	case GS_APP_STATE_PENDING_REMOVE:
		return TRUE;
	default:
		return FALSE;
	}
}

/* The state the page shows for @app, the app or one of its alternates: the
 * one the store derived for its key, as for the app (ARCHITECTURE.md, 8.4) */
static GsAppState
gs_details_page_get_source_state (GsDetailsPage *self,
				  GsApp         *app)
{
	GsStore *store = gs_plugin_loader_get_store (self->plugin_loader);
	g_autoptr(GRefString) key = NULL;
	g_autoptr(GsAppHandle) handle = NULL;

	if (app == self->app)
		return gs_details_page_get_app_state (self);

	if (store != NULL)
		key = gs_app_key_for_app (app);
	if (key == NULL)
		return gs_app_get_state (app);
	handle = gs_store_get_handle (store, key);
	return gs_app_handle_state_to_show (handle, app);
}

/* Shows @list, the alternates of the app, in the origin popover. Until they
 * were shown for this load, the page may switch to the source of the
 * packaging format preferred; a later result, loaded again as a source
 * changed, only selects the app's row. The page keeps the store's object
 * of the key it shows, whatever object of it the list made.
 *
 * When the page picks the source itself, as it was given an app rather than
 * a source picked in the popover, a source the app is in use from comes
 * before the packaging format preferred: a list made before the app was
 * installed from one source, or while it is, gives the page the object of
 * another source. */
static void
gs_details_page_show_alternates (GsDetailsPage *self,
				 GsAppList     *list)
{
	gboolean instance_changed = FALSE;
	gboolean may_switch = !self->alternates_shown && !gs_details_page_app_is_busy (self);
	gboolean origin_by_packaging_format = self->origin_by_packaging_format && may_switch;
	GtkWidget *first_row = NULL;
	GtkWidget *select_row = NULL;
	GtkWidget *origin_row_by_packaging_format = NULL;
	gint origin_row_by_packaging_format_index = 0;
	GsApp *app_in_use = NULL;
	GtkWidget *row_in_use = NULL;
	guint n_rows = 0;
	/* a package file shown is only ever its own row; an app loaded from
	 * a link is also kept in app_local_file, but is a source like any other,
	 * and matches its row in the list */
	gboolean shows_local_file = self->app_local_file != NULL &&
				    self->app == self->app_local_file &&
				    gs_app_get_local_file (self->app_local_file) != NULL;

	self->alternates_shown = TRUE;
	self->origin_by_packaging_format = FALSE;
	gs_widget_remove_all (self->origin_popover_list_box, (GsRemoveFunc) gtk_list_box_remove);

	/* deduplicate the list; duplicates can get in the list if
	 * get_alternates() returns the old/new version of a renamed app, which
	 * happens to come from the same origin; see
	 * https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1192
	 *
	 * This nested loop is OK as the origin list is normally only 2 or 3
	 * items long. */
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *i_app = gs_app_list_index (list, i);
		gboolean did_remove = FALSE;

		for (guint j = i + 1; j < gs_app_list_length (list);) {
			GsApp *j_app = gs_app_list_index (list, j);

			if (app_origin_equal (i_app, j_app)) {
				gs_app_list_remove (list, j_app);
				did_remove = TRUE;
			} else {
				j++;
			}
		}

		/* Needed to catch cases when the same pointer is in the array multiple times,
		   interleaving with another pointer. The removal can skip the first occurrence
		   due to the g_ptr_array_remove() removing the first instance in the array,
		   which shifts the array content. */
		if (did_remove)
			i--;
	}

	/* add the local file to the list so that we can carry it over when
	 * switching between alternates */
	if (self->app_local_file != NULL) {
		if (gs_app_get_state (self->app_local_file) != GS_APP_STATE_INSTALLED &&
		    gs_app_get_local_file (self->app_local_file) != NULL) {
			gboolean already_in_list = FALSE;
			/* The app itself can be returned as an alternative too, thus check for it */
			for (guint i = 0; i < gs_app_list_length (list); i++) {
				GsApp *i_app = gs_app_list_index (list, i);
				if (app_origin_equal (i_app, self->app_local_file)) {
					already_in_list = TRUE;
					break;
				}
			}
			if (!already_in_list) {
				GtkWidget *row = gs_origin_popover_row_new (self->app_local_file);
				gtk_widget_set_visible (row, TRUE);
				gtk_list_box_append (GTK_LIST_BOX (self->origin_popover_list_box), row);
				first_row = row;
				select_row = row;
				n_rows++;
			}
		}

		/* Do not allow change of the app by the packaging format when it's a local file */
		origin_by_packaging_format = FALSE;
	}

	/* Do not allow change of the app by the packaging format when it's in use */
	if (self->app != NULL) {
		origin_by_packaging_format = origin_by_packaging_format &&
			!app_state_is_in_use (gs_details_page_get_app_state (self));
	} else {
		origin_by_packaging_format = FALSE;
	}

	/* Sort the alternates by the user's packaging preferences and by origin name */
	gs_app_list_sort (list, sort_by_packaging_format_preference, self);

	/* Nor when the app is in use from another source: that one is shown,
	 * the preferred one of them if there are several */
	if (origin_by_packaging_format) {
		for (guint i = 0; i < gs_app_list_length (list); i++) {
			GsApp *app = gs_app_list_index (list, i);

			if (app_state_is_in_use (gs_details_page_get_source_state (self, app))) {
				app_in_use = app;
				origin_by_packaging_format = FALSE;
				break;
			}
		}
	}

	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);
		GtkWidget *row = gs_origin_popover_row_new (app);
		gtk_widget_set_visible (row, TRUE);
		n_rows++;
		if (first_row == NULL)
			first_row = row;
		/* the app, or another object of it, as the list made its own */
		if (app == self->app || (
		    (gs_app_get_bundle_kind (app) == AS_BUNDLE_KIND_UNKNOWN ||
		    gs_app_get_bundle_kind (app) == gs_app_get_bundle_kind (self->app)) &&
		    (gs_app_get_scope (app) == AS_COMPONENT_SCOPE_UNKNOWN ||
		    gs_app_get_scope (app) == gs_app_get_scope (self->app)) &&
		    g_strcmp0 (gs_app_get_origin (app), gs_app_get_origin (self->app)) == 0 &&
		    g_strcmp0 (gs_app_get_branch (app), gs_app_get_branch (self->app)) == 0 &&
		    g_strcmp0 (gs_app_get_version (app), gs_app_get_version (self->app)) == 0 &&
		    !shows_local_file))
			select_row = row;
		if (app == app_in_use)
			row_in_use = row;
		gtk_list_box_append (GTK_LIST_BOX (self->origin_popover_list_box), row);

		if (origin_by_packaging_format) {
			gint index = gs_details_page_get_app_packaging_format_preference_index (self, app);
			if (index > 0 && (index < origin_row_by_packaging_format_index || origin_row_by_packaging_format_index == 0)) {
				origin_row_by_packaging_format_index = index;
				origin_row_by_packaging_format = row;
			}
		}
	}

	if (row_in_use != NULL) {
		select_row = row_in_use;
		if (app_in_use != self->app) {
			gs_details_page_switch_source (self, app_in_use);
			instance_changed = TRUE;
		}
	}

	if (origin_row_by_packaging_format) {
		GsOriginPopoverRow *row = GS_ORIGIN_POPOVER_ROW (origin_row_by_packaging_format);
		GsApp *app = gs_origin_popover_row_get_app (row);
		select_row = origin_row_by_packaging_format;
		if (app != self->app) {
			gs_details_page_switch_source (self, app);
			instance_changed = TRUE;
		}
	}

	/* Without a row of the app shown, the first one is shown instead;
	 * but never in place of an app that is installed or in use, which
	 * the user then could not find here (an installed snap whose channel
	 * the store does not list, for one) */
	if (select_row == NULL && first_row != NULL && may_switch &&
	    self->app != NULL &&
	    app_state_is_in_use (gs_details_page_get_app_state (self))) {
		g_debug ("no alternate matches %s, which is in use: keeping it",
			 gs_app_get_unique_id (self->app));
	} else if (select_row == NULL && first_row != NULL && may_switch) {
		GsOriginPopoverRow *row = GS_ORIGIN_POPOVER_ROW (first_row);
		GsApp *app = gs_origin_popover_row_get_app (row);
		select_row = first_row;
		if (app != self->app) {
			gs_details_page_switch_source (self, app);
			instance_changed = TRUE;
		}
	}

	/* Do not show the "selected" check when there's only one app in the list */
	if (select_row && n_rows > 1)
		gs_origin_popover_row_set_selected (GS_ORIGIN_POPOVER_ROW (select_row), TRUE);
	else if (select_row)
		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (select_row), FALSE);

	if (n_rows > 0)
		gs_details_page_update_origin_button (self, TRUE);
	else
		gs_details_page_hide_origin_button (self, "no-alternates");

	if (instance_changed) {
		/* The page needs the fields of the source it switched to, the
		 * reviews and such too: the alternates are only refined with
		 * what is quick to get. Meanwhile it shows what they have.
		 *
		 * To refresh also developer apps, to not have shown the same instance
		   of the app in the flowbox, because it won't change the Details page
		   when it is clicked. */
		g_clear_pointer (&self->last_developer_name, g_free);

		gs_details_page_refresh_screenshots (self);
		gs_details_page_refresh_all (self);
	} else {
		gs_details_page_refresh_app_data_info (self);
	}
}

/* Shows the alternates the store loaded; while a load of them runs, what
 * is shown stays, and so it does when a load of them again failed or
 * gave keys the store has no object for (yet) */
static void
gs_details_page_refresh_alternates (GsDetailsPage *self)
{
	const GsResultSet *result = get_ready_result (self, self->alternates_view);
	g_autoptr(GsAppList) list = NULL;

	if (result == NULL) {
		const GsResultSet *failed = NULL;

		/* a first load failed: there is nothing to show */
		if (gs_query_view_get_active (self->alternates_view))
			failed = gs_query_view_get_result (self->alternates_view);
		if (failed != NULL && !failed->loaded &&
		    gs_result_set_get_status (failed) == GS_RESULT_STATUS_FAILED)
			gs_details_page_hide_origin_button (self, "failed");
		return;
	}

	/* the result was replaced without new keys, as a watch changed it */
	if (self->alternates_shown && result->keys == self->alternates_keys)
		return;

	/* a load again failed: the alternates shown are still the best known */
	if (self->alternates_shown &&
	    gs_result_set_get_status (result) == GS_RESULT_STATUS_FAILED)
		return;

	list = gs_app_list_new ();
	for (guint i = 0; i < result->keys->len; i++) {
		GRefString *key = g_ptr_array_index (result->keys, i);
		g_autoptr(GsApp) app = gs_store_dup_object (self->store, key);

		if (app != NULL)
			gs_app_list_add (list, app);
	}

	/* keys without an object give no row: rather than an empty list,
	 * which hides the button until the next result, keep what is shown */
	if (self->alternates_shown && result->keys->len > 0 &&
	    gs_app_list_length (list) == 0)
		return;

	g_clear_pointer (&self->alternates_keys, g_ptr_array_unref);
	self->alternates_keys = g_ptr_array_ref (result->keys);
	gs_details_page_show_alternates (self, list);
}

/* The button of the header the action bar stands for: what the header offers
 * first, or %NULL. Uninstalling is left to the header. */
static GtkWidget *
gs_details_page_get_main_button (GsDetailsPage *self)
{
	GtkWidget *buttons_in_order[] = {
		GTK_WIDGET (self->button_cancel),
		self->button_details_launch,
		self->button_install,
		self->button_update,
	};

	for (gsize i = 0; i < G_N_ELEMENTS (buttons_in_order); i++) {
		if (gtk_widget_get_visible (buttons_in_order[i]))
			return buttons_in_order[i];
	}
	return NULL;
}

/* The action bar does what the button of the header does, which is the only
 * one to know how */
static void
gs_details_page_bar_button_cb (GsDetailsPage *self)
{
	GtkWidget *button = gs_details_page_get_main_button (self);

	if (button != NULL && gtk_widget_get_sensitive (button))
		g_signal_emit_by_name (button, "clicked");
}

/* Shows the main action of the header at the bottom of a narrow window while
 * its button is scrolled away */
static void
gs_details_page_refresh_action_bar (GsDetailsPage *self)
{
	GtkWidget *button = gs_details_page_get_main_button (self);
	graphene_rect_t bounds;
	gboolean scrolled_away;

	/* in the page rather than in the window, which is only up to date once
	 * the page is moved by what was scrolled */
	scrolled_away = gs_details_page_get_vscroll_position (self) > 0 &&
			gtk_widget_compute_bounds (self->box_install_remove, self->box_details, &bounds) &&
			bounds.origin.y + bounds.size.height <= gs_details_page_get_vscroll_position (self);

	if (button != NULL) {
		gboolean is_cancel = button == GTK_WIDGET (self->button_cancel);

		gs_progress_button_set_label (self->button_bar,
					      is_cancel ? gs_progress_button_get_label (self->button_cancel) :
							  gtk_button_get_label (GTK_BUTTON (button)));
		gtk_widget_set_sensitive (GTK_WIDGET (self->button_bar), gtk_widget_get_sensitive (button));
		if (is_cancel)
			gtk_widget_remove_css_class (GTK_WIDGET (self->button_bar), "suggested-action");
		else
			gtk_widget_add_css_class (GTK_WIDGET (self->button_bar), "suggested-action");
		gs_progress_button_set_show_progress (self->button_bar,
						      is_cancel && gtk_widget_has_css_class (button, "install-progress"));
	}

	gtk_revealer_set_reveal_child (GTK_REVEALER (self->action_bar_revealer),
				       self->is_narrow && button != NULL && scrolled_away);
}

static void
gs_details_page_refresh_buttons (GsDetailsPage *self)
{
	GsAppState state;
	GtkWidget *buttons_in_order[] = {
		self->button_details_launch,
		self->button_install,
		self->button_update,
		self->button_remove,
	};
	GtkWidget *highlighted_button = NULL;
	gboolean remove_is_destructive = TRUE;
	gboolean is_mok_key_related = FALSE;
	LaunchState launch_state;

	state = gs_details_page_get_app_state (self);

	/* install button */
	switch (state) {
	case GS_APP_STATE_AVAILABLE:
	case GS_APP_STATE_AVAILABLE_LOCAL:
		gtk_widget_set_visible (self->button_install, TRUE);
		/* TRANSLATORS: button text in the header when an app
		 * can be installed */
		gtk_button_set_label (GTK_BUTTON (self->button_install), _("_Install"));
		break;
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_DOWNLOADING:
		gtk_widget_set_visible (self->button_install, FALSE);
		break;
	case GS_APP_STATE_UNKNOWN:
	case GS_APP_STATE_INSTALLED:
	case GS_APP_STATE_REMOVING:
	case GS_APP_STATE_UPDATABLE:
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
		gtk_widget_set_visible (self->button_install, FALSE);
		break;
	case GS_APP_STATE_PENDING_INSTALL:
	case GS_APP_STATE_PENDING_REMOVE:
		if (gs_details_page_has_quirk (self, GS_APP_QUIRK_NEEDS_REBOOT)) {
			gtk_widget_set_visible (self->button_install, TRUE);
			gtk_button_set_label (GTK_BUTTON (self->button_install), _("_Restart"));
			#ifdef ENABLE_DKMS
			if (g_strcmp0 (gs_app_get_metadata_item (self->app, "GnomeSoftware::requires-akmods-key"), "True") == 0 ||
			    g_strcmp0 (gs_app_get_metadata_item (self->app, "GnomeSoftware::requires-dkms-key"), "True") == 0) {
				is_mok_key_related = TRUE;
				if (!gs_app_get_mok_key_pending (self->app))
					gtk_button_set_label (GTK_BUTTON (self->button_install), _("_Enable…"));
			}
			#endif
		} else {
			gtk_widget_set_visible (self->button_install, FALSE);
		}
		break;
	case GS_APP_STATE_UPDATABLE_LIVE:
		if (gs_details_page_get_kind (self) == AS_COMPONENT_KIND_FIRMWARE) {
			gtk_widget_set_visible (self->button_install, TRUE);
			/* TRANSLATORS: button text in the header when firmware
			 * can be live-installed */
			gtk_button_set_label (GTK_BUTTON (self->button_install), _("_Install"));
		} else {
			gtk_widget_set_visible (self->button_install, FALSE);
		}
		break;
	case GS_APP_STATE_UNAVAILABLE:
		if (gs_app_get_url_missing (self->app) != NULL) {
			gtk_widget_set_visible (self->button_install, FALSE);
		} else {
			gtk_widget_set_visible (self->button_install, TRUE);
			/* TRANSLATORS: this is a button that allows the apps to
			 * be installed.
			 * The ellipsis indicates that further steps are required,
			 * e.g. enabling software repositories or the like */
			gtk_button_set_label (GTK_BUTTON (self->button_install), _("_Install…"));
		}
		break;
	default:
		g_warning ("App unexpectedly in state %s",
			   gs_app_state_to_string (state));
		g_assert_not_reached ();
	}

	/* update button */
	switch (state) {
	case GS_APP_STATE_UPDATABLE_LIVE:
		if (gs_details_page_get_kind (self) == AS_COMPONENT_KIND_FIRMWARE) {
			gtk_widget_set_visible (self->button_update, FALSE);
		} else {
			gtk_widget_set_visible (self->button_update, TRUE);
		}
		break;
	default:
		gtk_widget_set_visible (self->button_update, FALSE);
		break;
	}

	/* launch button, insensitive until the desktop file is known */
	launch_state = gs_details_page_get_launch_state (self);
	gtk_widget_set_visible (self->button_details_launch, launch_state != LAUNCH_NONE);
	gtk_widget_set_sensitive (self->button_details_launch, launch_state == LAUNCH_READY);

	/* remove button */
	if (gs_details_page_has_quirk (self, GS_APP_QUIRK_COMPULSORY) ||
	    gs_details_page_get_kind (self) == AS_COMPONENT_KIND_FIRMWARE) {
		gtk_widget_set_visible (self->button_remove, FALSE);
	} else {
		switch (state) {
		case GS_APP_STATE_INSTALLED:
		case GS_APP_STATE_UPDATABLE:
		case GS_APP_STATE_UPDATABLE_LIVE:
			gtk_widget_set_visible (self->button_remove, TRUE);
			gtk_widget_set_sensitive (self->button_remove, TRUE);
			break;
		case GS_APP_STATE_PENDING_INSTALL:
			gtk_widget_set_visible (self->button_remove, is_mok_key_related);
			gtk_widget_set_sensitive (self->button_remove, is_mok_key_related);
			break;
		case GS_APP_STATE_AVAILABLE_LOCAL:
		case GS_APP_STATE_AVAILABLE:
		case GS_APP_STATE_INSTALLING:
		case GS_APP_STATE_REMOVING:
		case GS_APP_STATE_DOWNLOADING:
		case GS_APP_STATE_UNAVAILABLE:
		case GS_APP_STATE_UNKNOWN:
		case GS_APP_STATE_QUEUED_FOR_INSTALL:
		case GS_APP_STATE_PENDING_REMOVE:
			gtk_widget_set_visible (self->button_remove, FALSE);
			break;
		default:
			g_warning ("App unexpectedly in state %s",
				   gs_app_state_to_string (state));
			g_assert_not_reached ();
		}
	}

	if (gs_details_page_app_has_pending_action (self)) {
		gtk_widget_set_visible (self->button_install, FALSE);
		gtk_widget_set_visible (self->button_update, FALSE);
		gtk_widget_set_visible (self->button_details_launch, FALSE);
		gtk_widget_set_visible (self->button_remove, FALSE);
	}

	if (!gtk_widget_get_visible (self->button_details_launch) &&
	    !gtk_widget_get_visible (self->button_install) &&
	    !gtk_widget_get_visible (self->button_update)) {
		remove_is_destructive = FALSE;
		gtk_button_set_label (GTK_BUTTON (self->button_remove), _("_Uninstall…"));
	} else {
		gtk_button_set_icon_name (GTK_BUTTON (self->button_remove), "user-trash-symbolic");
	}

	/* Update the styles so that the first visible button gets
	 * `suggested-action` or `destructive-action` and the rest are
	 * unstyled. This draws the user’s attention to the most likely
	 * action to perform. */
	for (gsize i = 0; i < G_N_ELEMENTS (buttons_in_order); i++) {
		if (highlighted_button != NULL) {
			gtk_widget_remove_css_class (buttons_in_order[i], "suggested-action");
			gtk_widget_remove_css_class (buttons_in_order[i], "destructive-action");
		} else if (gtk_widget_get_visible (buttons_in_order[i])) {
			highlighted_button = buttons_in_order[i];

			if (buttons_in_order[i] == self->button_remove) {
				if (remove_is_destructive)
					gtk_widget_add_css_class (buttons_in_order[i], "destructive-action");
				else
					gtk_widget_remove_css_class (buttons_in_order[i], "destructive-action");
			} else
					gtk_widget_add_css_class (buttons_in_order[i], "suggested-action");
		}
	}

	gs_details_page_refresh_action_bar (self);
}

static gboolean
update_action_row_from_link (AdwActionRow *row,
                             GsApp        *app,
                             AsUrlKind     url_kind)
{
	const gchar *url = gs_app_get_url (app, url_kind);

	adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
	adw_action_row_set_subtitle_selectable (row, TRUE);

	if (url != NULL)
		adw_action_row_set_subtitle (row, url);

	gtk_widget_set_visible (GTK_WIDGET (row), url != NULL);

	return (url != NULL);
}

static void
app_activated_cb (GsDetailsPage *self, GsAppTile *tile)
{
	GRefString *key = gs_app_tile_get_key (tile);

	if (key == NULL)
		return;

	g_signal_emit (self, signals[SIGNAL_APP_CLICKED], 0, key);
}

/* Consider app IDs with and without the ".desktop" suffix being the same app */
static gboolean
gs_details_page_app_id_equal (GsApp *app1,
			      GsApp *app2)
{
	const gchar *id1, *id2;

	id1 = gs_app_get_id (app1);
	id2 = gs_app_get_id (app2);
	if (g_strcmp0 (id1, id2) == 0)
		return TRUE;

	if (id1 == NULL || id2 == NULL)
		return FALSE;

	if (g_str_has_suffix (id1, ".desktop")) {
		return !g_str_has_suffix (id2, ".desktop") &&
			strlen (id1) == strlen (id2) + 8 /* strlen (".desktop") */ &&
			g_str_has_prefix (id1, id2);
	}

	return g_str_has_suffix (id2, ".desktop") &&
		!g_str_has_suffix (id1, ".desktop") &&
		strlen (id2) == strlen (id1) + 8 /* strlen (".desktop") */ &&
		g_str_has_prefix (id2, id1);
}

/* Shows the other apps of the developer the store loaded, without the app
 * itself; while a load of them runs, what is shown stays. The model changes
 * by a keyed diff, so the tiles of apps which stay are kept. */
static void
gs_details_page_refresh_developer_apps (GsDetailsPage *self)
{
	const GsResultSet *result = get_ready_result (self, self->developer_apps_view);
	g_autoptr(GPtrArray) keys = NULL;
	GRefString *own_key;

	if (result == NULL || self->app == NULL)
		return;

	/* the result was replaced without new keys, as a watch changed it */
	if (result->keys == self->developer_apps_keys)
		return;
	g_clear_pointer (&self->developer_apps_keys, g_ptr_array_unref);
	self->developer_apps_keys = g_ptr_array_ref (result->keys);

	own_key = (self->handle != NULL) ? gs_app_handle_get_key (self->handle) : NULL;
	keys = g_ptr_array_new ();
	for (guint i = 0; i < result->keys->len && keys->len < N_DEVELOPER_APPS; i++) {
		GRefString *key = g_ptr_array_index (result->keys, i);
		g_autoptr(GsApp) app = NULL;

		if (key == own_key || g_ptr_array_find (keys, key, NULL))
			continue;
		app = gs_store_dup_object (self->store, key);
		if (app == NULL || app == self->app || gs_details_page_app_id_equal (app, self->app))
			continue;
		g_ptr_array_add (keys, key);
	}

	gs_result_model_set_keys (self->developer_apps_model, (GRefString **) keys->pdata, keys->len);
	gtk_widget_set_visible (self->box_developer_apps, keys->len > 0);
}

static GtkWidget *
gs_details_page_developer_apps_create_tile_cb (gpointer item,
					       gpointer user_data)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);

	/* the keys shown are the watched result's, whose objects the store
	 * keeps; without one the tile is a placeholder until it has one */
	return gs_summary_tile_new_for_handle (self->store, GS_APP_HANDLE (item), FALSE);
}

/* Set up the button of the translation infobar. Assume that translations can
 * be contributed to if an app is FOSS and it has provided a link for
 * contributing translations. In a narrow window the button is below the text
 * and as wide as the window, which takes the room of the app itself; there it
 * is left to the row with the same link further down. */
static void
gs_details_page_refresh_translation_button (GsDetailsPage *self)
{
	if (self->app != NULL && !self->is_narrow &&
	    gs_app_translation_dialog_app_has_url (self->app) &&
	    gs_app_handle_get_license_is_free_or_app (self->handle, self->app))
		adw_banner_set_button_label (self->translation_banner, _("Help _Translate"));
	else
		adw_banner_set_button_label (self->translation_banner, NULL);
}

static void
gs_details_page_refresh_all (GsDetailsPage *self)
{
	const gchar *tmp;
	g_autoptr(GPtrArray) version_history = NULL;
	gboolean link_rows_visible;

	/* change widgets */
	tmp = gs_app_handle_get_name_or_app (self->handle, self->app);
	if (tmp != NULL && tmp[0] != '\0') {
		g_autofree gchar *title = NULL;
		gtk_label_set_label (GTK_LABEL (self->application_details_title), tmp);
		gtk_widget_set_visible (self->application_details_title, TRUE);
		/* Translators: %s is the user-visible app name */
		title = g_strdup_printf (_("%s will appear in US English"), tmp);
		adw_banner_set_title (self->translation_banner, title);
	} else {
		gtk_widget_set_visible (self->application_details_title, FALSE);
	}
	tmp = gs_app_handle_get_summary_or_app (self->handle, self->app);
	if (tmp != NULL && tmp[0] != '\0') {
		if (gs_app_handle_is_application_or_app (self->handle, self->app))
			adw_banner_set_title (self->translation_banner, _("This app will appear in US English"));
		else
			adw_banner_set_title (self->translation_banner, _("This software will appear in US English"));
		gtk_label_set_label (GTK_LABEL (self->application_details_summary), tmp);
		gtk_widget_set_visible (self->application_details_summary, TRUE);
	} else {
		gtk_widget_set_visible (self->application_details_summary, FALSE);
	}

	tmp = gs_app_get_metadata_item (self->app, "GnomeSoftware::problems");
	if (tmp == NULL || *tmp == '\0') {
		/* Show runtime problems on the apps which use them, unless they have their own problems */
		GsApp *runtime = gs_app_get_runtime (self->app);
		if (runtime != NULL)
			tmp = gs_app_get_metadata_item (runtime, "GnomeSoftware::problems");
	}
	gtk_label_set_text (GTK_LABEL (self->infobar_details_problems_label), (tmp != NULL && *tmp != '\0') ? tmp : "");
	gtk_widget_set_visible (self->infobar_details_problems_label, tmp != NULL && *tmp != '\0');

	tmp = gs_app_get_metadata_item (self->app, "GnomeSoftware::EolReason");
	if (tmp == NULL || *tmp == '\0') {
		/* Show runtime EOL on the apps which use them, unless they have their own EOL */
		GsApp *runtime = gs_app_get_runtime (self->app);
		if (runtime != NULL)
			tmp = gs_app_get_metadata_item (runtime, "GnomeSoftware::EolReason");
	}
	/* ignore the provided EOL reason, which might not be localized */
	gtk_widget_set_visible (self->infobar_details_eol, tmp != NULL && *tmp != '\0');

	/* refresh buttons */
	gs_details_page_refresh_buttons (self);

	gs_details_page_refresh_translation_button (self);
	adw_banner_set_revealed (self->translation_banner,
				 gs_app_get_has_translations (self->app) &&
				 !gs_app_has_kudo (self->app, GS_APP_KUDO_MY_LANGUAGE));

	/* set the description */
	tmp = gs_app_handle_get_description_or_app (self->handle, self->app);
	gs_details_page_set_description (self, tmp);

	/* set the icon */
	gs_details_page_refresh_icon (self);

	/* Set various external links. If none are visible, show a fallback
	 * message instead. */
	link_rows_visible = FALSE;
	link_rows_visible = update_action_row_from_link (self->project_website_row, self->app, AS_URL_KIND_HOMEPAGE) || link_rows_visible;
	link_rows_visible = update_action_row_from_link (self->donate_row, self->app, AS_URL_KIND_DONATION) || link_rows_visible;
	link_rows_visible = update_action_row_from_link (self->translate_row, self->app, AS_URL_KIND_TRANSLATE) || link_rows_visible;
	link_rows_visible = update_action_row_from_link (self->report_an_issue_row, self->app, AS_URL_KIND_BUGTRACKER) || link_rows_visible;
	link_rows_visible = update_action_row_from_link (self->help_row, self->app, AS_URL_KIND_HELP) || link_rows_visible;
	link_rows_visible = update_action_row_from_link (self->contact_row, self->app, AS_URL_KIND_CONTACT) || link_rows_visible;

	gtk_stack_set_visible_child_name (self->links_stack, link_rows_visible ? "links" : "empty");

	tmp = gs_app_handle_get_developer_or_app (self->handle, self->app);
	if (tmp != NULL) {
		gtk_label_set_label (GTK_LABEL (self->developer_name_label), tmp);

		if (g_strcmp0 (tmp, self->last_developer_name) != 0) {
			g_autoptr(GsAppQuery) query = NULL;
			g_autofree gchar *heading = NULL;
			g_autofree gchar *key = NULL;
			const gchar *names[2] = { NULL, NULL };

			g_clear_pointer (&self->last_developer_name, g_free);
			self->last_developer_name = g_strdup (tmp);

			/* Translators: the '%s' is replaced with a developer name or a project group */
			heading = g_strdup_printf (_("Other Apps by %s"), self->last_developer_name);
			gtk_label_set_label (GTK_LABEL (self->developer_apps_heading), heading);

			names[0] = self->last_developer_name;
			query = gs_app_query_new ("developers", names,
						  "max-results", N_DEVELOPER_APPS * 3, /* Ask for more, some can be skipped */
						  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
						  "dedupe-flags", GS_APP_LIST_FILTER_FLAG_KEY_ID,
						  "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
						  "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
						  NULL);

			/* another developer's apps: the section is shown again
			 * only if any other app had been found */
			key = gs_app_query_dup_key (query);
			if (g_strcmp0 (key, gs_query_view_get_key (self->developer_apps_view)) != 0)
				gs_details_page_clear_developer_apps (self);

			g_debug ("searching other apps for: '%s'", names[0]);
			gs_query_view_set_query (self->developer_apps_view, query,
						 GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
			gs_details_page_refresh_developer_apps (self);
		}
	} else if (tmp == NULL) {
		g_clear_pointer (&self->last_developer_name, g_free);
		gs_query_view_set_query (self->developer_apps_view, NULL,
					 GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
		gs_details_page_clear_developer_apps (self);
	}

	gtk_widget_set_visible (GTK_WIDGET (self->developer_name_label), tmp != NULL);
	gtk_widget_set_visible (self->developer_verified_image, gs_details_page_has_quirk (self, GS_APP_QUIRK_DEVELOPER_VERIFIED));

	if (gs_details_page_has_quirk (self, GS_APP_QUIRK_DEVELOPER_VERIFIED)) {
		g_autofree gchar *tooltip = NULL;

		if (tmp != NULL)
			/* Translators: the first %s is replaced with the developer name, the second %s is replaced with the app id */
			tooltip = g_strdup_printf (_("Developer %s has proven the ownership of %s"), tmp, gs_app_get_id (self->app));
		else
			/* Translators: the %s is replaced with the app id */
			tooltip = g_strdup_printf (_("Developer has proven the ownership of %s"), gs_app_get_id (self->app));

		gtk_widget_set_tooltip_text (self->developer_verified_image, tooltip);
	}

	/* set version history */
	version_history = gs_app_get_version_history (self->app);
	if (version_history == NULL || version_history->len == 0) {
		g_autofree gchar *version = gs_app_dup_version_ui (self->app);
		if (version == NULL || *version == '\0')
			gtk_widget_set_visible (self->list_box_version_history, FALSE);
		else {
			gs_app_version_history_row_set_info (GS_APP_VERSION_HISTORY_ROW (self->row_latest_version),
							     version, gs_app_get_release_date (self->app), NULL, FALSE);
			gtk_widget_set_visible (self->list_box_version_history, TRUE);
		}
	} else {
		AsRelease *latest_version = g_ptr_array_index (version_history, 0);
		g_autofree gchar *version = gs_app_dup_version_ui (self->app);
		if (version == NULL || *version == '\0') {
			gs_app_version_history_row_set_info (GS_APP_VERSION_HISTORY_ROW (self->row_latest_version),
							     as_release_get_version (latest_version),
							     as_release_get_timestamp (latest_version),
							     as_release_get_description (latest_version),
							     FALSE);
		} else {
			gboolean same_version = g_strcmp0 (version, as_release_get_version (latest_version)) == 0;
			/* Inherit the description from the release history, when the versions match */
			gs_app_version_history_row_set_info (GS_APP_VERSION_HISTORY_ROW (self->row_latest_version),
							     version, gs_app_get_release_date (self->app),
							     same_version ? as_release_get_description (latest_version) : NULL,
							     FALSE);
		}
		gtk_widget_set_visible (self->list_box_version_history, TRUE);
	}

	gtk_widget_set_visible (self->version_history_button_row, version_history != NULL && version_history->len > 1);

	/* are we trying to replace something in the baseos */
	gtk_widget_set_visible (self->infobar_details_package_baseos,
				gs_details_page_has_quirk (self, GS_APP_QUIRK_COMPULSORY) &&
				gs_details_page_get_app_state (self) == GS_APP_STATE_AVAILABLE_LOCAL);

	switch (gs_details_page_get_kind (self)) {
	case AS_COMPONENT_KIND_DESKTOP_APP:
		/* installing an app with a repo file */
		gtk_widget_set_visible (GTK_WIDGET (self->context_bar), TRUE);
		gtk_widget_set_visible (GTK_WIDGET (self->license_tile), TRUE);
		gtk_widget_set_visible (self->infobar_details_app_repo,
					gs_details_page_has_quirk (self,
							  GS_APP_QUIRK_LOCAL_HAS_REPOSITORY) &&
					gs_details_page_get_app_state (self) == GS_APP_STATE_AVAILABLE_LOCAL);
		gtk_widget_set_visible (self->infobar_details_repo, FALSE);
		break;
	case AS_COMPONENT_KIND_GENERIC:
		/* installing a repo-release package */
		gtk_widget_set_visible (GTK_WIDGET (self->context_bar), TRUE);
		gtk_widget_set_visible (GTK_WIDGET (self->license_tile), TRUE);
		gtk_widget_set_visible (self->infobar_details_app_repo, FALSE);
		gtk_widget_set_visible (self->infobar_details_repo,
					gs_details_page_has_quirk (self,
							  GS_APP_QUIRK_LOCAL_HAS_REPOSITORY) &&
					gs_details_page_get_app_state (self) == GS_APP_STATE_AVAILABLE_LOCAL);
		break;
	case AS_COMPONENT_KIND_WEB_APP:
		gtk_widget_set_visible (GTK_WIDGET (self->context_bar), TRUE);
		gtk_widget_set_visible (GTK_WIDGET (self->license_tile), TRUE);
		gtk_widget_set_visible (self->infobar_details_app_repo, FALSE);
		gtk_widget_set_visible (self->infobar_details_repo, FALSE);
		break;
	default:
		gtk_widget_set_visible (GTK_WIDGET (self->context_bar), FALSE);
		gtk_widget_set_visible (GTK_WIDGET (self->license_tile), FALSE);
		gtk_widget_set_visible (self->infobar_details_app_repo, FALSE);
		gtk_widget_set_visible (self->infobar_details_repo, FALSE);
		break;
	}

	/* installing a app without a repo file */
	switch (gs_details_page_get_kind (self)) {
	case AS_COMPONENT_KIND_DESKTOP_APP:
		if (gs_details_page_get_kind (self) == AS_COMPONENT_KIND_FIRMWARE) {
			gtk_widget_set_visible (self->infobar_details_app_norepo, FALSE);
		} else {
			gtk_widget_set_visible (self->infobar_details_app_norepo,
						!gs_details_page_has_quirk (self,
							  GS_APP_QUIRK_LOCAL_HAS_REPOSITORY) &&
						gs_details_page_get_app_state (self) == GS_APP_STATE_AVAILABLE_LOCAL);
		}
		break;
	default:
		gtk_widget_set_visible (self->infobar_details_app_norepo, FALSE);
		break;
	}

	/* update progress */
	gs_details_page_refresh_progress (self);

	gs_details_page_refresh_addons (self);
	gs_details_page_refresh_app_data_info (self);
}

static gint
list_sort_func (GtkListBoxRow *a,
		GtkListBoxRow *b,
		gpointer user_data)
{
	GsApp *a1 = gs_app_addon_row_get_addon (GS_APP_ADDON_ROW (a));
	GsApp *a2 = gs_app_addon_row_get_addon (GS_APP_ADDON_ROW (b));

	return gs_utils_sort_strcmp (gs_app_get_name (a1),
				     gs_app_get_name (a2));
}

static void
addons_list_row_activated_cb (GtkListBox *list_box,
			      GtkListBoxRow *row,
			      GsDetailsPage *self)
{
	g_return_if_fail (GS_IS_APP_ADDON_ROW (row));

	gs_app_addon_row_activate (GS_APP_ADDON_ROW (row));
}

static void
version_history_list_row_activated_cb (GtkListBox *list_box,
				       GtkListBoxRow *row,
				       GsDetailsPage *self)
{
	GtkWidget *dialog;

	/* Only the row with the arrow is clickable */
	if (GS_IS_APP_VERSION_HISTORY_ROW (row))
		return;

	dialog = gs_app_version_history_dialog_new (self->app);
	adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self));
}

static void gs_details_page_refresh_reviews (GsDetailsPage *self);

static void
app_reviews_dialog_destroy_cb (GsDetailsPage *self)
{
	self->app_reviews_dialog = NULL;
}

static void
show_app_reviews (GsDetailsPage *self)
{
	if (self->app_reviews_dialog == NULL) {
		self->app_reviews_dialog =
			gs_app_reviews_dialog_new (self->app,
						   self->odrs_provider, self->plugin_loader);
		g_object_bind_property (self, "odrs-provider",
					self->app_reviews_dialog, "odrs-provider", 0);
		g_signal_connect_swapped (self->app_reviews_dialog, "reviews-updated",
					  G_CALLBACK (gs_details_page_refresh_reviews), self);
		g_signal_connect_swapped (self->app_reviews_dialog, "destroy",
					  G_CALLBACK (app_reviews_dialog_destroy_cb), self);
	}

	adw_dialog_present (ADW_DIALOG (self->app_reviews_dialog), GTK_WIDGET (self));
}

static void
featured_review_list_row_activated_cb (GtkListBox *list_box,
				       GtkListBoxRow *row,
				       GsDetailsPage *self)
{
	/* Only the row with the arrow is clickable */
	if (GS_IS_REVIEW_ROW (row))
		return;

	g_assert (GS_IS_ODRS_PROVIDER (self->odrs_provider));

	show_app_reviews (self);
}

static void gs_details_page_addon_install_cb (GsAppAddonRow *row, gpointer user_data);
static void gs_details_page_addon_remove_cb (GsAppAddonRow *row, gpointer user_data);

static void
gs_details_page_refresh_addons (GsDetailsPage *self)
{
	g_autoptr(GsAppList) addons = NULL;
	GsAppState state = gs_details_page_get_app_state (self);
	gboolean sensitive;
	guint i, rows = 0;

	gs_widget_remove_all (self->list_box_addons, (GsRemoveFunc) gtk_list_box_remove);

	/* Make addons installable only if the app itself is installed, as
	 * the store says: self->app may be an instance whose state no plugin
	 * updated */
	sensitive = state == GS_APP_STATE_INSTALLED ||
		    state == GS_APP_STATE_UPDATABLE ||
		    state == GS_APP_STATE_UPDATABLE_LIVE;

	addons = gs_app_dup_addons (self->app);
	for (i = 0; addons != NULL && i < gs_app_list_length (addons); i++) {
		GsApp *addon;
		GtkWidget *row;

		addon = gs_app_list_index (addons, i);
		if (gs_app_get_state (addon) == GS_APP_STATE_UNKNOWN ||
		    gs_app_get_state (addon) == GS_APP_STATE_UNAVAILABLE)
			continue;

		if (gs_app_has_quirk (addon, GS_APP_QUIRK_HIDE_EVERYWHERE))
			continue;

		row = gs_app_addon_row_new (addon, self->store);

		gtk_widget_set_sensitive (row, sensitive);

		g_signal_connect (row, "install-button-clicked",
				  G_CALLBACK (gs_details_page_addon_install_cb),
				  self);
		g_signal_connect (row, "remove-button-clicked",
				  G_CALLBACK (gs_details_page_addon_remove_cb),
				  self);

		gtk_list_box_append (GTK_LIST_BOX (self->list_box_addons), row);

		rows++;
	}

	gtk_widget_set_visible (self->box_addons, rows > 0);
}

static AsReview *
get_featured_review (GPtrArray *reviews)
{
	AsReview *featured;
	g_autoptr(GDateTime) now_utc = NULL;
	g_autoptr(GDateTime) min_date = NULL;
	gint featured_priority;

	g_assert (reviews->len > 0);

	now_utc = g_date_time_new_now_utc ();
	min_date = g_date_time_add_months (now_utc, -6);

	featured = g_ptr_array_index (reviews, 0);
	featured_priority = as_review_get_priority (featured);

	for (gsize i = 1; i < reviews->len; i++) {
		AsReview *new = g_ptr_array_index (reviews, i);
		gint new_priority = as_review_get_priority (new);

		/* Skip reviews older than 6 months for the featured pick */
		if (g_date_time_compare (as_review_get_date (new), min_date) < 0)
			continue;

		if (featured_priority > new_priority ||
		    (featured_priority == new_priority &&
		     g_date_time_compare (as_review_get_date (featured), as_review_get_date (new)) > 0)) {
			featured = new;
			featured_priority = new_priority;
		}
	}

	return featured;
}

static void
gs_details_page_refresh_reviews (GsDetailsPage *self)
{
	const unsigned int *review_ratings = NULL;
	size_t review_ratings_length = 0;
	GPtrArray *reviews;
	gboolean show_review_button = TRUE;
	gboolean show_reviews = FALSE;
	guint n_reviews = 0;
	guint i;
	GtkWidget *child;
	gboolean should_show_average_score = TRUE;

	/* nothing to show */
	if (self->app == NULL)
		return;

	/* show or hide the entire reviews section */
	show_reviews = gs_app_get_show_reviews (self->app) && self->odrs_provider != NULL;

	/* set the star rating */
	if (show_reviews) {
		int average_score = gs_app_get_rating (self->app);
		should_show_average_score = (average_score >= 0);

		gtk_widget_set_sensitive (self->star, should_show_average_score);
		gs_star_widget_set_rating (GS_STAR_WIDGET (self->star), average_score);

		review_ratings = gs_app_get_review_ratings (self->app, &review_ratings_length);
		if (review_ratings != NULL) {
			gs_review_histogram_set_ratings (GS_REVIEW_HISTOGRAM (self->histogram),
							 average_score,
							 should_show_average_score,
						         review_ratings,
							 review_ratings_length);
		}
		if (review_ratings != NULL) {
			for (i = 0; i < review_ratings_length; i++)
				n_reviews += review_ratings[i];
		} else if (gs_app_get_reviews (self->app) != NULL) {
			n_reviews = gs_app_get_reviews (self->app)->len;
		}
	}

	/* enable appropriate widgets */
	gtk_widget_set_visible (self->star, show_reviews && should_show_average_score);
	gtk_widget_set_visible (self->histogram_row, review_ratings != NULL && review_ratings_length > 0);
	gtk_widget_set_visible (self->label_review_count, n_reviews > 0 && should_show_average_score);

	/* update the review label next to the star widget */
	if (n_reviews > 0) {
		g_autofree gchar *text = NULL;
		text = g_strdup_printf ("(%u)", n_reviews);
		gtk_label_set_text (GTK_LABEL (self->label_review_count), text);
	}

	/* no point continuing */
	if (!show_reviews) {
		gtk_widget_set_visible (self->box_reviews, FALSE);
		return;
	}

	/* add all the reviews */
	while ((child = gtk_widget_get_first_child (self->list_box_featured_review)) != NULL) {
		if (GS_IS_REVIEW_ROW (child))
			gtk_list_box_remove (GTK_LIST_BOX (self->list_box_featured_review), child);
		else
			break;
	}

	reviews = gs_app_get_reviews (self->app);
	if (reviews->len > 0) {
		AsReview *review = get_featured_review (reviews);
		GtkWidget *row = gs_review_row_new (review);

		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
		gtk_list_box_prepend (GTK_LIST_BOX (self->list_box_featured_review), row);

		gs_review_row_actions_set_sensitive (GS_REVIEW_ROW (row),
						     gs_plugin_loader_get_network_available (self->plugin_loader));
	}

	/* show the button only if the user never reviewed */
	gtk_widget_set_visible (self->write_review_button_row, show_review_button);
	if (!gs_app_is_installed (self->app)) {
		gtk_widget_set_visible (self->write_review_button_row, FALSE);
		gtk_widget_set_sensitive (self->write_review_button_row, FALSE);
		gtk_widget_set_sensitive (self->star, FALSE);
	} else if (gs_plugin_loader_get_network_available (self->plugin_loader)) {
		gtk_widget_set_sensitive (self->write_review_button_row, TRUE);
		gtk_widget_set_sensitive (self->star, TRUE);
		gtk_widget_set_tooltip_text (self->write_review_button_row, NULL);
	} else {
		gtk_widget_set_sensitive (self->write_review_button_row, FALSE);
		gtk_widget_set_sensitive (self->star, FALSE);
		gtk_widget_set_tooltip_text (self->write_review_button_row,
					     /* TRANSLATORS: we need a remote server to process */
					     _("You need internet access to write a review"));
	}

	gtk_widget_set_visible (self->list_box_featured_review, reviews->len > 0);

	/* Update the overall container. */
	gtk_widget_set_visible (self->list_box_reviews_summary,
				show_reviews &&
				(gtk_widget_get_visible (self->histogram_row) ||
				 gtk_widget_get_visible (self->write_review_button_row)));
	gtk_widget_set_visible (self->box_reviews,
				reviews->len > 0 ||
				gtk_widget_get_visible (self->list_box_reviews_summary));
}

/* The cancellable of the repository and firmware operations the page runs
 * on @app, which still run on a cancellable rather than being cancelled by
 * job id (6.10). It is kept on the app, not the page, so a page showing
 * @app again, after showing another one, can still cancel an operation it
 * started, and knows whether it was cancelled; with @fresh, a cancelled
 * one is replaced, for a new operation. */
static GCancellable *
gs_details_page_get_app_cancellable (GsApp    *app,
				     gboolean  fresh)
{
	GQuark quark = g_quark_from_static_string ("gs-details-page-app-cancellable");
	GCancellable *cancellable = g_object_get_qdata (G_OBJECT (app), quark);

	if (cancellable != NULL && !(fresh && g_cancellable_is_cancelled (cancellable)))
		return cancellable;

	cancellable = g_cancellable_new ();
	g_object_set_qdata_full (G_OBJECT (app), quark, cancellable, g_object_unref);
	return cancellable;
}

/* Points self->app_cancellable at the one of self->app, for a new
 * operation. */
static void
gs_details_page_take_app_cancellable (GsDetailsPage *self)
{
	g_set_object (&self->app_cancellable,
		      gs_details_page_get_app_cancellable (self->app, TRUE));
}

static void
_set_app (GsDetailsPage *self, GsApp *app)
{
	if (self->app == app)
		return;

	/* save app; the developer's apps are shown without it */
	g_set_object (&self->app, app);
	g_clear_pointer (&self->developer_apps_keys, g_ptr_array_unref);
	gs_details_page_update_handle (self);

	gs_app_context_bar_set_app (self->context_bar, app);
	gs_license_tile_set_app (self->license_tile, app);

	/* title/app name will have changed */
	g_object_notify (G_OBJECT (self), "title");

	if (self->app == NULL) {
		g_set_object (&self->app_cancellable, NULL);
		return;
	}

	/* the app's, which an operation started on it before may still run
	 * on (gs_details_page_get_app_cancellable()) */
	g_set_object (&self->app_cancellable,
		      gs_details_page_get_app_cancellable (self->app, FALSE));

	if (gs_app_handle_is_application_or_app (self->handle, self->app)) {
		gtk_label_set_text (GTK_LABEL (self->label_eol), _("This app is no longer receiving updates, including security fixes"));
		gtk_label_set_text (GTK_LABEL (self->label_package_baseos), _("This app is already provided by your distribution and should not be replaced."));
		gtk_label_set_text (GTK_LABEL (self->label_no_metadata_info), _("This app doesn’t provide any links to a website, code repository or issue tracker."));
	} else {
		gtk_label_set_text (GTK_LABEL (self->label_eol), _("This software is no longer receiving updates, including security fixes"));
		gtk_label_set_text (GTK_LABEL (self->label_package_baseos), _("This software is already provided by your distribution and should not be replaced."));
		gtk_label_set_text (GTK_LABEL (self->label_no_metadata_info), _("This software doesn’t provide any links to a website, code repository or issue tracker."));
	}
}

static gboolean
gs_details_page_filter_origin (GsApp *app,
			       gpointer user_data)
{
	/* Keep only local apps or those, which have an origin set */
	return gs_app_get_state (app) == GS_APP_STATE_AVAILABLE_LOCAL ||
	       gs_app_get_local_file (app) != NULL ||
	       gs_app_get_origin (app) != NULL;
}

/* Cancels the jobs which load the app shown so far, a file or a link the
 * page loads, so that their results are not applied to the app shown next */
static void
gs_details_page_cancel_jobs (GsDetailsPage *self)
{
	g_autoptr(GCancellable) cancellable = g_cancellable_new ();

	g_cancellable_cancel (self->cancellable);
	g_set_object (&self->cancellable, cancellable);
	g_cancellable_connect (self->cancellable, G_CALLBACK (gs_details_page_cancel_cb), self, NULL);
}

/* Takes the store's object of the page's key as the app shown: the one the
 * store refined for the page's needs, which may be another object of the
 * same app than the one shown so far, as a list made its own */
static void
gs_details_page_take_object (GsDetailsPage *self)
{
	g_autoptr(GsApp) app = NULL;

	/* an app loaded from a file or a link stays the one shown, as the
	 * source it was loaded from */
	if (self->handle == NULL || self->app == NULL || self->app == self->app_local_file)
		return;
	app = gs_store_dup_object (self->store, gs_app_handle_get_key (self->handle));
	if (app == NULL || app == self->app)
		return;
	_set_app (self, app);
}

/* Switches the page to another source of the app shown, as the alternates
 * pick it: the page keeps what it shows of the app until the fields of the
 * new source arrived */
static void
gs_details_page_switch_source (GsDetailsPage *self,
			       GsApp         *app)
{
	self->subject_changed = TRUE;
	_set_app (self, app);
}

/* Shows the page failed if the app cannot be shown, once its fast fields
 * are settled (gs_compute_details_failed()); returns whether it did */
static gboolean
gs_details_page_show_failed (GsDetailsPage *self)
{
	g_autofree gchar *str = NULL;
	GsAppState state = gs_details_page_get_app_state (self);
	const gchar *id;

	/* a state the store does not know yet is the object's */
	if (state == GS_APP_STATE_UNKNOWN)
		state = gs_app_get_state (self->app);
	if (!gs_compute_details_failed (gs_details_page_get_kind (self), state,
					gs_details_page_has_quirk (self, GS_APP_QUIRK_PARENTAL_FILTER),
					self->fast_status))
		return FALSE;

	id = gs_app_get_id (self->app);
	str = g_strdup_printf (_("Software failed to retrieve information for “%s” and is unable to show the details for this app."),
			       id == NULL ? gs_app_get_default_source (self->app) : id);
	adw_status_page_set_description (ADW_STATUS_PAGE (self->page_failed), str);
	gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_FAILED);
	return TRUE;
}

/* Shows the app: what the page has of it, at once */
static void
gs_details_page_show_ready (GsDetailsPage *self)
{
	g_autofree gchar *tmp = NULL;

	/* print what we've got */
	tmp = gs_app_to_string (self->app);
	g_debug ("%s", tmp);

	GS_UI_TRACE_EVENT ("load-done", "details");

	gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_READY);
	gs_details_page_refresh_screenshots (self);
	gs_details_page_refresh_reviews (self);
	gs_details_page_refresh_all (self);
}

/* Watches the alternates of the app shown, for the origin popover; the
 * page shows them once it shows the app. Returns whether the query is a
 * new one, of another app. */
static gboolean
gs_details_page_watch_alternates (GsDetailsPage *self)
{
	g_autoptr(GsAppQuery) query = NULL;

	query = gs_app_query_new ("alternate-of", self->app,
				  "refine-require-flags", GS_DETAILS_PAGE_FAST_REFINE_REQUIRE_FLAGS,
				  "dedupe-flags", GS_APP_LIST_FILTER_FLAG_NONE,
				  "filter-func", gs_details_page_filter_origin,
				  "sort-func", gs_utils_app_sort_priority,
				  "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
				  "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
				  NULL);
	return gs_query_view_set_query (self->alternates_view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
}

/* The app shown has what the page shows first: its fast fields arrived, or
 * a job loaded it from a file or a link. The page shows it, or that it
 * cannot with @check, and asks for the slow fields and the alternates. */
static void
gs_details_page_settle (GsDetailsPage *self,
			gboolean       check)
{
	if (check && gs_details_page_show_failed (self))
		return;

	gs_details_page_show_ready (self);
	gs_details_page_update_origin_button (self, FALSE);

	/* the page is shown already, fill in what takes long to refine;
	 * if that fails (e.g. because we have no networking) then it's of
	 * no huge importance */
	self->slow_wanted = TRUE;
	gs_details_page_update_needs (self);

	/* the alternates of this app are shown once the store has them
	 * current, at once if it has already, as it does when the page
	 * asked for them with the app's fast fields. Later results, as the
	 * store loads them again after a change, keep the source shown */
	if (gs_details_page_watch_alternates (self))
		self->alternates_shown = FALSE;
	gs_details_page_refresh_alternates (self);
}

/* The fast fields of the app shown arrived again, as they went stale: the
 * page shows them where it is, without the spinner, and the origin button
 * stays as the alternates shown left it, usable or hidden */
static void
gs_details_page_refresh_fast (GsDetailsPage *self)
{
	if (gs_details_page_show_failed (self))
		return;

	gs_details_page_show_ready (self);
	if (self->alternates_shown && gtk_widget_get_visible (self->origin_box))
		gs_details_page_update_origin_button (self, gtk_widget_get_sensitive (self->origin_box));
}

static gboolean
need_status_is_settled (GsNeedStatus status)
{
	return status == GS_NEED_STATUS_READY || status == GS_NEED_STATUS_FAILED;
}

/* The status of the fields the page needs changed (ARCHITECTURE.md, 6.6):
 * a new app shows once its fast fields arrived, and the app shown is
 * refreshed in place as its fields arrive again */
static void
gs_details_page_need_changed (GsDetailsPage *self)
{
	GsNeedStatus fast_before = self->fast_status;
	GsNeedStatus slow_before = self->slow_status;

	if (self->handle == NULL || !self->needs_app)
		return;
	self->fast_status = gs_app_handle_get_need_status (self->handle, GS_DETAILS_PAGE_FAST_NEED);
	self->slow_status = gs_app_handle_get_need_status (self->handle, GS_DETAILS_PAGE_SLOW_NEED);

	switch (gs_details_page_get_state (self)) {
	case GS_DETAILS_PAGE_STATE_LOADING:
		/* the spinner, until the fast fields arrived */
		if (!need_status_is_settled (self->fast_status) &&
		    self->fast_status != GS_NEED_STATUS_REFRESHING)
			return;
		gs_details_page_take_object (self);
		gs_details_page_settle (self, TRUE);
		return;
	case GS_DETAILS_PAGE_STATE_FAILED:
		return;
	case GS_DETAILS_PAGE_STATE_READY:
	default:
		break;
	}

	if (self->fast_status == GS_NEED_STATUS_REFRESHING && fast_before != GS_NEED_STATUS_REFRESHING)
		GS_UI_TRACE_EVENT ("reload", "details");
	if (need_status_is_settled (self->fast_status) && !need_status_is_settled (fast_before)) {
		gs_details_page_take_object (self);
		gs_details_page_refresh_fast (self);
	}
	if (gs_details_page_get_state (self) != GS_DETAILS_PAGE_STATE_READY)
		return;
	if (need_status_is_settled (self->slow_status) && !need_status_is_settled (slow_before)) {
		gs_details_page_take_object (self);
		gs_details_page_refresh_all (self);
		gs_details_page_refresh_reviews (self);
		gs_details_page_refresh_addons (self);
	}
}

/* Watches the needs of the app shown while the page is shown
 * (ARCHITECTURE.md, 6.6): its fast fields, and the slow ones once the fast
 * ones arrived. The store asks for them again whenever they go stale, as
 * new metadata or an operation on the app came, so the page never loads
 * its app itself. The store refines the object the page was given for
 * them, so another object of the same key is watched again; the new
 * watches go before the old ones end, so that a need watched throughout
 * is not dropped in between. */
static void
gs_details_page_update_needs (GsDetailsPage *self)
{
	GRefString *key = NULL;
	gboolean slow;

	if (self->store == NULL)
		return;
	if (self->needs_app && self->handle != NULL && gs_page_is_active (GS_PAGE (self)))
		key = gs_app_handle_get_key (self->handle);
	slow = key != NULL && self->slow_wanted;

	if (key != self->watched_key || (key != NULL && self->subject_changed)) {
		g_autoptr(GRefString) old_key = g_steal_pointer (&self->watched_key);
		gboolean old_slow = self->slow_watched;

		self->slow_watched = FALSE;
		if (key != NULL) {
			self->watched_key = g_ref_string_acquire (key);
			self->subject_changed = FALSE;
			gs_store_watch_need (self->store, key, self->app, GS_DETAILS_PAGE_FAST_NEED);
			if (slow)
				gs_store_watch_need (self->store, key, NULL, GS_DETAILS_PAGE_SLOW_NEED);
			self->slow_watched = slow;
		}
		if (old_key != NULL) {
			gs_store_unwatch_need (self->store, old_key, GS_DETAILS_PAGE_FAST_NEED);
			if (old_slow)
				gs_store_unwatch_need (self->store, old_key, GS_DETAILS_PAGE_SLOW_NEED);
		}
	}

	if (key == NULL || slow == self->slow_watched)
		return;
	if (slow)
		gs_store_watch_need (self->store, key, NULL, GS_DETAILS_PAGE_SLOW_NEED);
	else
		gs_store_unwatch_need (self->store, key, GS_DETAILS_PAGE_SLOW_NEED);
	self->slow_watched = slow;
}

/* The page shows @app, an app the store refines for it, from now on, or
 * @needs no store at all, as an app read from a metainfo file */
static void
gs_details_page_set_subject (GsDetailsPage *self,
			     GsApp         *app,
			     gboolean       needs)
{
	self->needs_app = needs;
	self->slow_wanted = FALSE;
	self->fast_status = GS_NEED_STATUS_NEVER;
	self->slow_status = GS_NEED_STATUS_NEVER;
	if (needs && app != NULL)
		self->subject_changed = TRUE;
	_set_app (self, app);

	/* the same app may have a key only now */
	gs_details_page_update_handle (self);
}

/* A refine gave an app without a key one, as one of a package name: the
 * page needs it like any app; without a key it shows what it has */
static void
gs_details_page_resolve_cb (GObject      *source,
			    GAsyncResult *res,
			    gpointer      user_data)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);
	g_autoptr(GError) error = NULL;

	if (!gs_plugin_loader_job_process_finish (GS_PLUGIN_LOADER (source), res, NULL, &error)) {
		if (gs_utils_error_is_cancelled (error))
			return;
		g_warning ("failed to refine %s: %s", gs_app_get_id (self->app), error->message);
	}

	gs_details_page_set_subject (self, self->app, TRUE);
	if (self->handle != NULL) {
		gs_details_page_need_changed (self);
		return;
	}
	self->fast_status = GS_NEED_STATUS_READY;
	gs_details_page_settle (self, TRUE);
}

/* Shows @app, from the store once its fast fields are there: at once if
 * they are already, after the spinner otherwise */
static void
gs_details_page_load (GsDetailsPage *self,
		      GsApp         *app)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;

	GS_UI_TRACE_EVENT ("load-start", "details");

	/* update UI */
	gs_page_switch_to (GS_PAGE (self));
	gs_page_scroll_up (GS_PAGE (self));
	gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_LOADING);

	/* hide the alternates for now until the query is complete */
	gs_details_page_hide_origin_button (self, "load");

	gs_details_page_cancel_jobs (self);
	gs_details_page_set_subject (self, app, TRUE);

	/* update UI with loading page */
	gs_details_page_refresh_all (self);

	if (self->handle != NULL) {
		/* the alternates load with the fast fields, so the origin
		 * button can be pressed soon after the page shows */
		self->alternates_shown = FALSE;
		gs_details_page_watch_alternates (self);
		gs_details_page_need_changed (self);
		return;
	}

	/* an app the store cannot name yet: a refine gives it a key */
	plugin_job = gs_plugin_job_refine_new_for_app (self->app, GS_PLUGIN_REFINE_FLAGS_INTERACTIVE,
						       GS_DETAILS_PAGE_FAST_REFINE_REQUIRE_FLAGS);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable,
					    gs_details_page_resolve_cb,
					    self);
}

/* @app was loaded from a file or a link with every field the page shows:
 * the page shows it at once, and needs its key's fields like any app's,
 * to have them again when they go stale */
static void
gs_details_page_show_loaded (GsDetailsPage *self,
			     GsApp         *app)
{
	g_set_object (&self->app_local_file, app);
	gs_details_page_set_subject (self, app, TRUE);
	gs_details_page_settle (self, FALSE);
	gs_details_page_need_changed (self);
}

static void
gs_details_page_file_to_app_cb (GObject *source,
                                GAsyncResult *res,
                                gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source);
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);
	g_autoptr(GsPluginJobFileToApp) file_to_app_job = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	/* a cancelled load was replaced by a newer one, which this must not
	 * show as failed */
	ok = gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &file_to_app_job, &error);
	if (!ok && (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
		    g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED)))
		return;

	if (!ok) {
		g_autofree gchar *str = NULL;
		const char *file_path = g_file_peek_path (gs_plugin_job_file_to_app_get_file (file_to_app_job));

		g_debug ("failed to convert file ‘%s’ to GsApp: %s", file_path, error->message);

		if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED))
			str = g_strdup_printf (_("Software could not load the file ‘%s’, as it’s not in a format supported by this system."), file_path);
		else
			str = g_strdup_printf (_("Software could not load the file ‘%s’."), file_path);

		adw_status_page_set_description (ADW_STATUS_PAGE (self->page_failed), str);
		gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_FAILED);
		return;
	}

	gs_details_page_show_loaded (self, gs_app_list_index (gs_plugin_job_file_to_app_get_result_list (file_to_app_job), 0));
}

static void
gs_details_page_url_to_app_cb (GObject *source,
                               GAsyncResult *res,
                               gpointer user_data)
{
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source);
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);
	g_autoptr(GsPluginJobUrlToApp) url_to_app_job = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	/* a cancelled load was replaced by a newer one, which this must not
	 * show as failed */
	ok = gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &url_to_app_job, &error);
	if (!ok && (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
		    g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED)))
		return;

	if (!ok) {
		g_autofree gchar *str = NULL;
		const char *url = gs_plugin_job_url_to_app_get_url (url_to_app_job);

		g_debug ("failed to convert URL ‘%s’ to GsApp: %s", url, error->message);

		if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED))
			str = g_strdup_printf (_("Software could not load the URL ‘%s’, as it’s not in a format supported by this system."), url);
		else
			str = g_strdup_printf (_("Software could not load the URL ‘%s’."), url);

		adw_status_page_set_description (ADW_STATUS_PAGE (self->page_failed), str);
		gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_FAILED);
		return;
	}

	gs_details_page_show_loaded (self, gs_app_list_index (gs_plugin_job_url_to_app_get_result_list (url_to_app_job), 0));
}

void
gs_details_page_set_local_file (GsDetailsPage *self, GFile *file)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;
	gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_LOADING);
	gs_details_page_cancel_jobs (self);
	gs_details_page_drop_queries (self);
	g_clear_object (&self->app_local_file);
	gs_details_page_set_subject (self, NULL, FALSE);
	self->origin_by_packaging_format = FALSE;
	plugin_job = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_INTERACTIVE,
						    GS_DETAILS_PAGE_REFINE_REQUIRE_FLAGS);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable,
					    gs_details_page_file_to_app_cb,
					    self);
}

void
gs_details_page_set_url (GsDetailsPage *self, const gchar *url)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;
	gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_LOADING);
	gs_details_page_cancel_jobs (self);
	gs_details_page_drop_queries (self);
	g_clear_object (&self->app_local_file);
	gs_details_page_set_subject (self, NULL, FALSE);
	self->origin_by_packaging_format = FALSE;
	plugin_job = gs_plugin_job_url_to_app_new (url,
						   GS_PLUGIN_URL_TO_APP_FLAGS_INTERACTIVE |
						   GS_PLUGIN_URL_TO_APP_FLAGS_ALLOW_PACKAGES,
						   GS_DETAILS_PAGE_REFINE_REQUIRE_FLAGS);
	gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
					    self->cancellable,
					    gs_details_page_url_to_app_cb,
					    self);
}

/* Whether the app is "doing something", or waits to. The page does not
 * switch to another source of it then (gs_details_page_show_alternates()). */
static gboolean
gs_details_page_app_is_busy (GsDetailsPage *self)
{
	GsAppState state = gs_details_page_get_app_state (self);

	return (gs_details_page_get_actions (self) & GS_APP_ACTIONS_CANCEL) ||
	       state == GS_APP_STATE_INSTALLING ||
	       state == GS_APP_STATE_REMOVING ||
	       state == GS_APP_STATE_DOWNLOADING ||
	       state == GS_APP_STATE_PURCHASING ||
	       state == GS_APP_STATE_QUEUED_FOR_INSTALL ||
	       gs_details_page_app_has_pending_action (self);
}

/* The page shows the alternates and the developer's apps the store loaded */
static void
gs_details_page_alternates_changed_cb (GsQueryView   *view,
				       GsDetailsPage *self)
{
	if (!gs_page_is_active (GS_PAGE (self)) || self->app == NULL)
		return;

	/* they are shown with the app (gs_details_page_settle()) */
	if (gs_details_page_get_state (self) == GS_DETAILS_PAGE_STATE_LOADING)
		return;
	gs_details_page_refresh_alternates (self);
}

static void
gs_details_page_developer_apps_changed_cb (GsQueryView   *view,
					   GsDetailsPage *self)
{
	if (!gs_page_is_active (GS_PAGE (self)) || self->app == NULL)
		return;
	gs_details_page_refresh_developer_apps (self);
}

static void
origin_popover_row_activated_cb (GtkListBox *list_box,
                                 GtkListBoxRow *row,
                                 gpointer user_data)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);
	GsApp *app;

	gtk_popover_popdown (GTK_POPOVER (self->origin_popover));

	app = gs_origin_popover_row_get_app (GS_ORIGIN_POPOVER_ROW (row));
	if (app != self->app)
		gs_details_page_load (self, app);
}

static void
gs_details_page_read_packaging_format_preference (GsDetailsPage *self)
{
	g_auto(GStrv) preference = NULL;

	g_clear_pointer (&self->packaging_format_preference, g_strfreev);

	preference = g_settings_get_strv (self->settings, "packaging-format-preference");
	/* Ignore empty arrays or arrays with a single empty string item */
	if (preference == NULL || preference[0] == NULL ||
	    (preference[0][0] == '\0' && preference[1] == NULL))
		return;

	self->packaging_format_preference = g_steal_pointer (&preference);
}

static void
settings_changed_cb (GsDetailsPage *self, const gchar *key, gpointer data)
{
	if (g_strcmp0 (key, "packaging-format-preference") == 0) {
		gs_details_page_read_packaging_format_preference (self);
		return;
	}

	if (self->app == NULL)
		return;
	if (g_strcmp0 (key, "show-nonfree-ui") == 0) {
		gs_details_page_refresh_all (self);
	}
}

static void
gs_details_page_app_info_changed_cb (GAppInfoMonitor *monitor,
				     gpointer user_data)
{
	GsDetailsPage *self = user_data;

	g_return_if_fail (GS_IS_DETAILS_PAGE (self));

	if (!self->app || !gs_page_is_active (GS_PAGE (self)))
		return;

	/* the Cancel button may have been kept until the app is launchable */
	gs_details_page_refresh_progress (self);
	gs_details_page_refresh_buttons (self);
}

/* this is being called from GsShell */
void
gs_details_page_set_app (GsDetailsPage *self, GsApp *app)
{
	g_return_if_fail (GS_IS_DETAILS_PAGE (self));
	g_return_if_fail (GS_IS_APP (app));

	/* clear old state */
	g_clear_object (&self->app_local_file);
	gs_details_page_drop_queries (self);

	self->origin_by_packaging_format = TRUE;
	gs_details_page_load (self, app);
}

GsApp *
gs_details_page_get_app (GsDetailsPage *self)
{
	return self->app;
}

static void
gs_details_page_remove_app (GsDetailsPage *self)
{
	gs_details_page_take_app_cancellable (self);
	gs_page_remove_app (GS_PAGE (self), self->app, self->app_cancellable);
}

static void
gs_details_page_app_remove_button_cb (GtkWidget *widget, GsDetailsPage *self)
{
	gs_details_page_remove_app (self);
}

static void
gs_details_page_app_cancel_button_cb (GtkWidget *widget, GsDetailsPage *self)
{
	gtk_widget_set_sensitive (widget, FALSE);

	/* an operation the store runs is cancelled by its job, a queued
	 * install taken out of the queue */
	if (gs_page_cancel_app (GS_PAGE (self), self->app))
		return;

	g_cancellable_cancel (self->app_cancellable);

	/* FIXME: We should be able to revert the QUEUED_FOR_INSTALL without
	 * having to pretend to remove the app */
	if (gs_app_get_state (self->app) == GS_APP_STATE_QUEUED_FOR_INSTALL)
		gs_details_page_remove_app (self);
}

static void
gs_details_page_app_install_button_cb (GtkWidget *widget, GsDetailsPage *self)
{
	switch (gs_details_page_get_app_state (self)) {
	case GS_APP_STATE_PENDING_INSTALL:
		#ifdef ENABLE_DKMS
		if (gs_app_has_quirk (self->app, GS_APP_QUIRK_NEEDS_REBOOT) &&
		    !gs_app_get_mok_key_pending (self->app)) {
			if (g_strcmp0 (gs_app_get_metadata_item (self->app, "GnomeSoftware::requires-dkms-key"), "True") == 0) {
				gs_dkms_dialog_run (GTK_WIDGET (self), GS_DKMS_KEY_KIND_DKMS);
				return;
			}
			if (g_strcmp0 (gs_app_get_metadata_item (self->app, "GnomeSoftware::requires-akmods-key"), "True") == 0) {
				gs_dkms_dialog_run (GTK_WIDGET (self), GS_DKMS_KEY_KIND_AKMODS);
				return;
			}
		}
		#endif
	/* falls through */
	case GS_APP_STATE_PENDING_REMOVE:
		g_return_if_fail (gs_app_has_quirk (self->app, GS_APP_QUIRK_NEEDS_REBOOT));
		gs_utils_invoke_reboot_async (NULL, NULL, NULL);
		return;
	default:
		break;
	}

	gs_details_page_take_app_cancellable (self);

	if (gs_details_page_get_app_state (self) == GS_APP_STATE_UPDATABLE_LIVE) {
		gs_page_update_app (GS_PAGE (self), self->app, self->app_cancellable);
		return;
	}

	gs_page_install_app (GS_PAGE (self), self->app, GS_SHELL_INTERACTION_FULL,
			     self->app_cancellable);
}

static void
gs_details_page_app_update_button_cb (GtkWidget *widget, GsDetailsPage *self)
{
	gs_details_page_take_app_cancellable (self);
	gs_page_update_app (GS_PAGE (self), self->app, self->app_cancellable);
}

static void
gs_details_page_addon_install_cb (GsAppAddonRow *row,
				  gpointer user_data)
{
	GsApp *addon;
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);
	g_autoptr(GCancellable) cancellable = g_cancellable_new ();

	addon = gs_app_addon_row_get_addon (row);
	gs_page_install_app (GS_PAGE (self), addon, GS_SHELL_INTERACTION_FULL, cancellable);
}

static void
gs_details_page_addon_remove_cb (GsAppAddonRow *row, gpointer user_data)
{
	GsApp *addon;
	GsDetailsPage *self = GS_DETAILS_PAGE (user_data);
	g_autoptr(GCancellable) cancellable = g_cancellable_new ();

	addon = gs_app_addon_row_get_addon (row);
	gs_page_remove_app (GS_PAGE (self), addon, cancellable);
}

static void
gs_details_page_app_launch_button_cb (GtkWidget *widget, GsDetailsPage *self)
{
	g_autoptr(GCancellable) cancellable = g_cancellable_new ();

	/* hide the notification */
	g_application_withdraw_notification (g_application_get_default (),
					     "installed");

	g_set_object (&self->cancellable, cancellable);
	g_cancellable_connect (cancellable, G_CALLBACK (gs_details_page_cancel_cb), self, NULL);
	gs_page_launch_app (GS_PAGE (self), self->app, self->cancellable);
}

typedef struct {
	GsDetailsPage *details_page;  /* (not nullable) (unowned) */
	GWeakRef dialog_weak; /* (element-type GsReviewDialog) (owned) */
	GsApp *app;  /* (not nullable) (owned) */
} ReviewSubmitData;

static void
submit_review_data_free (ReviewSubmitData *data)
{
	g_clear_object (&data->app);
	g_weak_ref_clear (&data->dialog_weak);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ReviewSubmitData, submit_review_data_free);

static void
review_submitted_toast_cb (GsDetailsPage *self)
{
	show_app_reviews (self);
}

static void
review_submitted_cb (GObject *source_object,
		     GAsyncResult *result,
		     gpointer user_data)
{
	GsOdrsProvider *odrs_provider = GS_ODRS_PROVIDER (source_object);
	g_autoptr(ReviewSubmitData) data = g_steal_pointer (&user_data);
	GsDetailsPage *self = data->details_page;
	g_autoptr(GsReviewDialog) review_dialog = g_weak_ref_get (&data->dialog_weak);
	g_autoptr(GError) local_error = NULL;
	AdwToast *toast;

	/* enable submit action after action completion */
	gs_review_dialog_submit_set_sensitive (review_dialog, TRUE);

	/* if the dialog which triggered this callback is open. */
	if (!gs_odrs_provider_submit_review_finish (odrs_provider, result, &local_error)) {
		g_autofree gchar *tmp = NULL;
		const char *translatable_message;

		/* Print a warning with the full error message, before we simplify
		 * it for display in the UI. */
		g_warning ("Failed to submit review for “%s”: %s",
			   gs_app_get_name (data->app),
			   local_error->message);

		if (g_error_matches (local_error, GS_ODRS_PROVIDER_ERROR,
				     GS_ODRS_PROVIDER_ERROR_PARSING_DATA)) {
			translatable_message = _("Invalid review response received from server");
		} else if (g_error_matches (local_error, GS_ODRS_PROVIDER_ERROR,
					    GS_ODRS_PROVIDER_ERROR_SERVER_ERROR)) {
			translatable_message = _("Could not communicate with ratings server");
		} else {
			/* likely a programming error in gnome-software, so don’t
			 * waste a translatable string on it */
			translatable_message = local_error->message;
		}

		tmp = g_strdup_printf (_("Failed to submit review for “%s”: %s"), gs_app_get_name (data->app), translatable_message);
		if (review_dialog != NULL)
			gs_review_dialog_set_error_text (review_dialog, tmp);

		return;
	}

	gs_details_page_refresh_reviews (self);

	/* ensure the dialog is now closed */
	if (review_dialog != NULL)
		adw_dialog_force_close (ADW_DIALOG (review_dialog));

	/* display a toast to the user */
	toast = gs_toast_new (_("Review submitted successfully"),
			      GS_TOAST_BUTTON_SHOW_APP_REVIEWS,
			      NULL, NULL);

	g_signal_connect_object (toast, "button-clicked",
				 G_CALLBACK (review_submitted_toast_cb), self, G_CONNECT_SWAPPED);

	gs_shell_show_toast (self->shell, toast);
}

static void
gs_details_page_review_send_cb (GsReviewDialog *dialog,
				GsDetailsPage  *self)
{
	g_autofree gchar *text = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(AsReview) review = NULL;
	g_autoptr(ReviewSubmitData) user_data = NULL;
	GsReviewDialog *rdialog = GS_REVIEW_DIALOG (dialog);

	review = as_review_new ();
	as_review_set_summary (review, gs_review_dialog_get_summary (rdialog));
	text = gs_review_dialog_get_text (rdialog);
	as_review_set_description (review, text);
	as_review_set_rating (review, gs_review_dialog_get_rating (rdialog));
	as_review_set_version (review, gs_app_get_version (self->app));
	now = g_date_time_new_now_local ();
	as_review_set_date (review, now);

	/* call into the plugins to set the new value */
	g_assert (self->odrs_provider != NULL);

	user_data = g_new0 (ReviewSubmitData, 1);
	user_data->details_page = self;
	g_weak_ref_init (&user_data->dialog_weak, rdialog);
	user_data->app = g_object_ref (self->app);

	/* avoid submitting duplicate requests */
	gs_review_dialog_submit_set_sensitive (rdialog, FALSE);
	gs_odrs_provider_submit_review_async (self->odrs_provider, self->app, review,
					      self->cancellable, review_submitted_cb, g_steal_pointer (&user_data));
}

static void
review_dialog_closed_cb (GsDetailsPage *self,
			 GtkWidget *review_dialog)
{
	if (review_dialog == self->review_dialog)
		self->review_dialog = NULL;
}

static void
gs_details_page_write_review (GsDetailsPage *self)
{
	self->review_dialog = gs_review_dialog_new ();
	g_signal_connect (self->review_dialog, "send",
			  G_CALLBACK (gs_details_page_review_send_cb), self);
	g_signal_connect_swapped (self->review_dialog, "closed",
				  G_CALLBACK (review_dialog_closed_cb), self);

	adw_dialog_present (ADW_DIALOG (self->review_dialog), GTK_WIDGET (self));
}

static void
gs_details_page_network_available_notify_cb (GsPluginLoader *plugin_loader,
                                             GParamSpec *pspec,
                                             GsDetailsPage *self)
{
	gs_details_page_refresh_reviews (self);
}

static void
gs_details_page_star_pressed_cb (GtkGestureClick *click,
                                 gint             n_press,
                                 gdouble          x,
                                 gdouble          y,
                                 GsDetailsPage   *self)
{
	gs_details_page_write_review (self);
}

static void
gs_details_page_shell_allocation_width_cb (GObject *shell,
					   GParamSpec *pspec,
					   GsDetailsPage *self)
{
	gint allocation_width = 0;
	GtkOrientation orientation;

	g_object_get (shell, "allocation-width", &allocation_width, NULL);

	if (allocation_width > 0 && allocation_width < 500)
		orientation = GTK_ORIENTATION_VERTICAL;
	else
		orientation = GTK_ORIENTATION_HORIZONTAL;

	if (orientation != gtk_orientable_get_orientation (GTK_ORIENTABLE (self->box_details_header_not_icon)))
		gtk_orientable_set_orientation (GTK_ORIENTABLE (self->box_details_header_not_icon), orientation);
}

static gboolean
gs_details_page_setup (GsPage *page,
                       GsShell *shell,
                       GsPluginLoader *plugin_loader,
                       GCancellable *cancellable,
                       GError **error)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (page);

	g_return_val_if_fail (GS_IS_DETAILS_PAGE (self), FALSE);

	self->shell = shell;

	self->plugin_loader = g_object_ref (plugin_loader);

	/* the context bar hands the store on to the dialogs it opens */
	gs_app_context_bar_set_store (self->context_bar, gs_plugin_loader_get_store (plugin_loader));
	gs_license_tile_set_store (self->license_tile, gs_plugin_loader_get_store (plugin_loader));
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	self->cancellable = g_cancellable_new ();
	g_cancellable_connect (cancellable, G_CALLBACK (gs_details_page_cancel_cb), self, NULL);

	self->developer_apps_model = gs_result_model_new (GS_TYPE_APP_HANDLE,
							  gs_store_handle_item_func,
							  g_object_ref (self->store), g_object_unref);
	gtk_flow_box_bind_model (GTK_FLOW_BOX (self->box_developer_apps),
				 G_LIST_MODEL (self->developer_apps_model),
				 gs_details_page_developer_apps_create_tile_cb,
				 self, NULL);
	/* the developer's apps are filtered, so the page sets the model's
	 * keys itself */
	self->alternates_view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_FOCUS);
	self->developer_apps_view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_VISIBLE);
	g_signal_connect (self->alternates_view, "changed",
			  G_CALLBACK (gs_details_page_alternates_changed_cb), self);
	g_signal_connect (self->developer_apps_view, "changed",
			  G_CALLBACK (gs_details_page_developer_apps_changed_cb), self);

	g_signal_connect_object (self->shell, "notify::allocation-width",
				 G_CALLBACK (gs_details_page_shell_allocation_width_cb),
				 self, 0);

	/* hide some UI when offline */
	g_signal_connect_object (self->plugin_loader, "notify::network-available",
				 G_CALLBACK (gs_details_page_network_available_notify_cb),
				 self, 0);
	return TRUE;
}

static gboolean
gs_details_page_should_show_title (GsDetailsPage *self)
{
	/* only when not scrolled at the very top */
	return ((gint) gs_details_page_get_vscroll_position (self)) >= 1;
}

static void
gs_details_page_get_property (GObject    *object,
                              guint       prop_id,
                              GValue     *value,
                              GParamSpec *pspec)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (object);

	switch ((GsDetailsPageProperty) prop_id) {
	case PROP_TITLE:
		switch (gs_details_page_get_state (self)) {
		case GS_DETAILS_PAGE_STATE_LOADING:
			/* 'Loading' is shown in the page already, no need to repeat it in the title */
			g_value_set_string (value, NULL);
			break;
		case GS_DETAILS_PAGE_STATE_READY:
			self->title_visible = gs_details_page_should_show_title (self);
			if (self->title_visible)
				g_value_set_string (value, gs_app_handle_get_name_or_app (self->handle, self->app));
			else
				g_value_set_string (value, NULL);
			break;
		case GS_DETAILS_PAGE_STATE_FAILED:
			g_value_set_string (value, NULL);
			break;
		default:
			g_assert_not_reached ();
		}
		break;
	case PROP_ODRS_PROVIDER:
		g_value_set_object (value, gs_details_page_get_odrs_provider (self));
		break;
	case PROP_IS_NARROW:
		g_value_set_boolean (value, gs_details_page_get_is_narrow (self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_details_page_set_property (GObject      *object,
                              guint         prop_id,
                              const GValue *value,
                              GParamSpec   *pspec)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (object);

	switch ((GsDetailsPageProperty) prop_id) {
	case PROP_TITLE:
		/* Read only */
		g_assert_not_reached ();
		break;
	case PROP_ODRS_PROVIDER:
		gs_details_page_set_odrs_provider (self, g_value_get_object (value));
		break;
	case PROP_IS_NARROW:
		gs_details_page_set_is_narrow (self, g_value_get_boolean (value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_details_page_dispose (GObject *object)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (object);

	if (self->alternates_view != NULL) {
		g_signal_handlers_disconnect_by_func (self->alternates_view,
						      gs_details_page_alternates_changed_cb, self);
		g_signal_handlers_disconnect_by_func (self->developer_apps_view,
						      gs_details_page_developer_apps_changed_cb, self);
	}
	g_clear_object (&self->alternates_view);
	g_clear_object (&self->developer_apps_view);

	/* the store asks for the app's fields no more */
	self->needs_app = FALSE;
	gs_details_page_update_needs (self);
	if (self->developer_apps_model != NULL)
		gtk_flow_box_bind_model (GTK_FLOW_BOX (self->box_developer_apps), NULL, NULL, NULL, NULL);
	g_clear_object (&self->developer_apps_model);
	g_clear_pointer (&self->alternates_keys, g_ptr_array_unref);
	g_clear_object (&self->store);

	_set_app (self, NULL);
	g_clear_pointer (&self->developer_apps_keys, g_ptr_array_unref);

	g_clear_pointer (&self->packaging_format_preference, g_strfreev);
	g_clear_object (&self->origin_css_provider);
	g_clear_object (&self->developer_verified_image_css_provider);
	g_clear_object (&self->developer_verified_label_css_provider);
	g_clear_object (&self->app_local_file);
	g_clear_object (&self->app_reviews_dialog);
	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->cancellable);
	g_clear_object (&self->app_cancellable);
	g_clear_object (&self->odrs_provider);
	g_clear_object (&self->app_info_monitor);
	g_clear_pointer (&self->last_developer_name, g_free);

	G_OBJECT_CLASS (gs_details_page_parent_class)->dispose (object);
}

static void
gs_details_page_class_init (GsDetailsPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_details_page_get_property;
	object_class->set_property = gs_details_page_set_property;
	object_class->dispose = gs_details_page_dispose;

	page_class->switch_to = gs_details_page_switch_to;
	page_class->switch_from = gs_details_page_switch_from;
	page_class->setup = gs_details_page_setup;

	/**
	 * GsDetailsPage:odrs-provider: (nullable)
	 *
	 * An ODRS provider to give access to ratings and reviews information
	 * for the app being displayed.
	 *
	 * If this is %NULL, ratings and reviews will be disabled.
	 *
	 * Since: 41
	 */
	obj_props[PROP_ODRS_PROVIDER] =
		g_param_spec_object ("odrs-provider", NULL, NULL,
				     GS_TYPE_ODRS_PROVIDER,
				     G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsDetailsPage:is-narrow:
	 *
	 * Whether the page is in narrow mode.
	 *
	 * In narrow mode, the page will take up less horizontal space, doing so
	 * by e.g. turning horizontal boxes into vertical ones. This is needed
	 * to keep the UI useable on small form-factors like smartphones.
	 *
	 * Since: 41
	 */
	obj_props[PROP_IS_NARROW] =
		g_param_spec_boolean ("is-narrow", NULL, NULL,
				      FALSE,
				      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	g_object_class_override_property (object_class, PROP_TITLE, "title");

	/**
	 * GsDetailsPage::metainfo-loaded:
	 * @app: a #GsApp
	 *
	 * Emitted after a custom metainfo @app is loaded in the page, but before
	 * it's fully shown.
	 *
	 * Since: 42
	 */
	signals[SIGNAL_METAINFO_LOADED] =
		g_signal_new ("metainfo-loaded",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__OBJECT,
			      G_TYPE_NONE, 1, GS_TYPE_APP);

	/**
	 * GsDetailsPage::app-clicked:
	 * @key: the key of the app which was clicked on
	 *
	 * Emitted when one of the app tiles is clicked. Typically the caller
	 * should display the details of the given app in the callback, with
	 * gs_shell_show_key().
	 *
	 * Since: 43
	 */
	signals[SIGNAL_APP_CLICKED] =
		g_signal_new ("app-clicked",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__STRING,
			      G_TYPE_NONE, 1, G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-details-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, application_details_icon);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, application_details_summary);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, application_details_title);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_addons);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_details);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_details_description);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_details_header);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_details_header_not_icon);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_webapp_warning);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, star);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_review_count);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, screenshot_carousel);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, button_details_launch);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, links_stack);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_no_metadata_info);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, project_website_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, donate_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, translate_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, report_an_issue_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, help_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, contact_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, button_install);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, button_update);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, button_remove);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, button_cancel);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_details_eol);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_eol);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_details_problems_label);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_details_app_norepo);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_details_app_repo);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_details_package_baseos);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_package_baseos);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_details_repo);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_app_data);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, infobar_app_data_label);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, context_bar);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_progress_percentage);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, label_progress_status);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, developer_name_label);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, developer_verified_image);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, developer_verified_label);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, page_failed);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, list_box_addons);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, list_box_featured_review);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, list_box_reviews_summary);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, list_box_version_history);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, row_latest_version);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, version_history_button_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_reviews);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_reviews_internal);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, histogram);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, histogram_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, write_review_button_row);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, scrolledwindow_details);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_install_remove);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, action_bar_revealer);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, button_bar);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, stack_details);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_with_source);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, origin_popover);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, origin_popover_list_box);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, origin_box);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, origin_packaging_image);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, origin_packaging_label);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_license);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, license_tile);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, translation_banner);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, developer_apps_heading);
	gtk_widget_class_bind_template_child (widget_class, GsDetailsPage, box_developer_apps);

	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_link_row_activated_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_license_tile_get_involved_activated_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_translation_banner_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_bar_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_star_pressed_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_app_install_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_app_update_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_app_remove_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_app_cancel_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_app_launch_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_details_page_app_data_clear_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, origin_popover_row_activated_cb);
	gtk_widget_class_bind_template_callback (widget_class, app_activated_cb);
}

static gboolean
narrow_to_orientation (GBinding *binding, const GValue *from_value, GValue *to_value, gpointer user_data)
{
	if (g_value_get_boolean (from_value))
		g_value_set_enum (to_value, GTK_ORIENTATION_VERTICAL);
	else
		g_value_set_enum (to_value, GTK_ORIENTATION_HORIZONTAL);

	return TRUE;
}

static gboolean
narrow_to_spacing (GBinding *binding, const GValue *from_value, GValue *to_value, gpointer user_data)
{
	if (g_value_get_boolean (from_value))
		g_value_set_int (to_value, 12);
	else
		g_value_set_int (to_value, 24);

	return TRUE;
}

static gboolean
narrow_to_halign (GBinding *binding, const GValue *from_value, GValue *to_value, gpointer user_data)
{
	if (g_value_get_boolean (from_value))
		g_value_set_enum (to_value, GTK_ALIGN_START);
	else
		g_value_set_enum (to_value, GTK_ALIGN_END);

	return TRUE;
}

static void
scrolledwindow_details_value_changed_cb (GtkAdjustment *adjustment,
					 GsDetailsPage *self)
{
	gboolean title_visible = gs_details_page_should_show_title (self);
	if ((!title_visible) != (!self->title_visible))
		g_object_notify (G_OBJECT (self), "title");
	gs_details_page_refresh_action_bar (self);
}

static void
gs_details_page_init (GsDetailsPage *self)
{
	GtkAdjustment *adjustment;

	g_type_ensure (GS_TYPE_APP_CONTEXT_BAR);
	g_type_ensure (GS_TYPE_APP_VERSION_HISTORY_ROW);
	g_type_ensure (GS_TYPE_DESCRIPTION_BOX);
	g_type_ensure (GS_TYPE_LICENSE_TILE);
	g_type_ensure (GS_TYPE_PROGRESS_BUTTON);
	g_type_ensure (GS_TYPE_REVIEW_HISTOGRAM);
	g_type_ensure (GS_TYPE_SCREENSHOT_CAROUSEL);
	g_type_ensure (GS_TYPE_STAR_WIDGET);

	gtk_widget_init_template (GTK_WIDGET (self));

	self->settings = g_settings_new ("org.gnome.software");
	g_signal_connect_swapped (self->settings, "changed",
				  G_CALLBACK (settings_changed_cb),
				  self);
	self->app_info_monitor = g_app_info_monitor_get ();
	g_signal_connect_object (self->app_info_monitor, "changed",
				 G_CALLBACK (gs_details_page_app_info_changed_cb), self, 0);

	gtk_list_box_set_sort_func (GTK_LIST_BOX (self->list_box_addons),
				    list_sort_func,
				    self, NULL);

	g_signal_connect (self->list_box_addons, "row-activated",
			  G_CALLBACK (addons_list_row_activated_cb), self);

	g_signal_connect (self->list_box_version_history, "row-activated",
			  G_CALLBACK (version_history_list_row_activated_cb), self);

	g_signal_connect_swapped (self->list_box_reviews_summary, "row-activated",
				  G_CALLBACK (gs_details_page_write_review), self);

	g_signal_connect (self->list_box_featured_review, "row-activated",
			  G_CALLBACK (featured_review_list_row_activated_cb), self);

	gs_details_page_read_packaging_format_preference (self);

	g_object_bind_property_full (self, "is-narrow", self->box_details_header, "spacing", G_BINDING_SYNC_CREATE,
				     narrow_to_spacing, NULL, NULL, NULL);
	g_object_bind_property_full (self, "is-narrow", self->box_with_source, "halign", G_BINDING_SYNC_CREATE,
				     narrow_to_halign, NULL, NULL, NULL);
	g_object_bind_property_full (self, "is-narrow", self->box_license, "orientation", G_BINDING_SYNC_CREATE,
				     narrow_to_orientation, NULL, NULL, NULL);
	g_object_bind_property_full (self, "is-narrow", self->context_bar, "orientation", G_BINDING_SYNC_CREATE,
				     narrow_to_orientation, NULL, NULL, NULL);
	g_object_bind_property_full (self, "is-narrow", self->box_reviews_internal, "orientation", G_BINDING_SYNC_CREATE,
				     narrow_to_orientation, NULL, NULL, NULL);

	adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_details));
	g_signal_connect_object (adjustment, "value-changed",
				 G_CALLBACK (scrolledwindow_details_value_changed_cb), self, 0);
}

/**
 * gs_details_page_get_odrs_provider:
 * @self: a #GsDetailsPage
 *
 * Get the value of #GsDetailsPage:odrs-provider.
 *
 * Returns: (nullable) (transfer none): a #GsOdrsProvider, or %NULL if unset
 * Since: 41
 */
GsOdrsProvider *
gs_details_page_get_odrs_provider (GsDetailsPage *self)
{
	g_return_val_if_fail (GS_IS_DETAILS_PAGE (self), NULL);

	return self->odrs_provider;
}

/**
 * gs_details_page_set_odrs_provider:
 * @self: a #GsDetailsPage
 * @odrs_provider: (nullable) (transfer none): new #GsOdrsProvider or %NULL
 *
 * Set the value of #GsDetailsPage:odrs-provider.
 *
 * Since: 41
 */
void
gs_details_page_set_odrs_provider (GsDetailsPage  *self,
                                   GsOdrsProvider *odrs_provider)
{
	g_return_if_fail (GS_IS_DETAILS_PAGE (self));
	g_return_if_fail (odrs_provider == NULL || GS_IS_ODRS_PROVIDER (odrs_provider));

	if (g_set_object (&self->odrs_provider, odrs_provider)) {
		gs_details_page_refresh_reviews (self);
		g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_ODRS_PROVIDER]);
	}
}

/**
 * gs_details_page_get_is_narrow:
 * @self: a #GsDetailsPage
 *
 * Get the value of #GsDetailsPage:is-narrow.
 *
 * Returns: %TRUE if the page is in narrow mode, %FALSE otherwise
 *
 * Since: 41
 */
gboolean
gs_details_page_get_is_narrow (GsDetailsPage *self)
{
	g_return_val_if_fail (GS_IS_DETAILS_PAGE (self), FALSE);

	return self->is_narrow;
}

/**
 * gs_details_page_set_is_narrow:
 * @self: a #GsDetailsPage
 * @is_narrow: %TRUE to set the page in narrow mode, %FALSE otherwise
 *
 * Set the value of #GsDetailsPage:is-narrow.
 *
 * Since: 41
 */
void
gs_details_page_set_is_narrow (GsDetailsPage *self, gboolean is_narrow)
{
	g_return_if_fail (GS_IS_DETAILS_PAGE (self));

	is_narrow = !!is_narrow;

	if (self->is_narrow == is_narrow)
		return;

	self->is_narrow = is_narrow;
	gs_details_page_refresh_action_bar (self);
	gs_details_page_refresh_translation_button (self);
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_IS_NARROW]);
}

static void
gs_details_page_metainfo_ready_cb (GObject *source_object,
				   GAsyncResult *result,
				   gpointer user_data)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (source_object);
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GError) error = NULL;

	app = g_task_propagate_pointer (G_TASK (result), &error);
	if (error) {
		adw_status_page_set_description (ADW_STATUS_PAGE (self->page_failed), error->message);
		gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_FAILED);
		return;
	}

	/* the store does not know the app, which it cannot refine */
	g_set_object (&self->app_local_file, app);
	gs_details_page_set_subject (self, app, FALSE);
	gs_details_page_show_ready (self);
	gs_details_page_update_origin_button (self, FALSE);

	g_signal_emit (self, signals[SIGNAL_METAINFO_LOADED], 0, app);
}

static void
gs_details_page_metainfo_thread (GTask *task,
				 gpointer source_object,
				 gpointer task_data,
				 GCancellable *cancellable)
{
	GsDetailsPage *self = GS_DETAILS_PAGE (g_task_get_source_object (task));
	g_autofree gchar *path = NULL;
	g_autofree gchar *icon_path = NULL;
	g_autoptr(XbBuilder) builder = NULL;
	g_autoptr(XbBuilderSource) builder_source = NULL;
	g_autoptr(XbSilo) silo = NULL;
	g_autoptr(GPtrArray) nodes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GFile) tmp_file = NULL;
	GFile *file = task_data;
	XbNode *component;

	path = g_file_get_path (file);
	if (path && strstr (path, ",icon=")) {
		gchar *pos = strstr (path, ",icon=");

		*pos = '\0';

		tmp_file = g_file_new_for_path (path);
		file = tmp_file;

		pos += 6;
		if (*pos)
			icon_path = g_strdup (pos);
	}
	g_clear_pointer (&path, g_free);

	builder_source = xb_builder_source_new ();
	if (!xb_builder_source_load_file (builder_source, file, XB_BUILDER_SOURCE_FLAG_NONE, cancellable, &error)) {
		g_task_return_error (task, g_steal_pointer (&error));
		return;
	}

	builder = xb_builder_new ();

	gs_appstream_add_current_locales (builder);

	xb_builder_import_source (builder, builder_source);

	silo = xb_builder_compile (builder, XB_BUILDER_COMPILE_FLAG_IGNORE_INVALID | XB_BUILDER_COMPILE_FLAG_SINGLE_LANG, cancellable, &error);
	if (silo == NULL) {
		g_task_return_error (task, g_steal_pointer (&error));
		return;
	}

	nodes = xb_silo_query (silo, "component", 0, NULL);
	if (nodes == NULL)
		nodes = xb_silo_query (silo, "application", 0, NULL);
	if (nodes == NULL) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
			"Passed-in file doesn't have a 'component' (nor 'app') top-level element");
		return;
	}

	if (nodes->len != 1) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
			"Only one top-level element expected, received %u instead", nodes->len);
		return;
	}

	component = g_ptr_array_index (nodes, 0);

	app = gs_appstream_create_app (NULL, silo, component, NULL, AS_COMPONENT_SCOPE_UNKNOWN, &error);
	if (app == NULL) {
		g_task_return_error (task, g_steal_pointer (&error));
		return;
	}

	if (!gs_appstream_refine_app (NULL, app, silo, component, GS_DETAILS_PAGE_REFINE_REQUIRE_FLAGS, NULL, NULL, AS_COMPONENT_SCOPE_UNKNOWN, &error)) {
		g_task_return_error (task, g_steal_pointer (&error));
		return;
	}

	path = g_file_get_path (file);
	gs_app_set_origin (app, path);

	if (icon_path) {
		g_autoptr(GFile) icon_file = g_file_new_for_path (icon_path);
		g_autoptr(GIcon) icon = g_file_icon_new (icon_file);
		gs_icon_set_width (icon, (guint) -1);
		gs_app_add_icon (app, G_ICON (icon));
	} else {
		g_autoptr(SoupSession) soup_session = NULL;
		guint maximum_icon_size, scale;

		/* Currently a 160px icon is needed for #GsFeatureTile, at most.
		 */
		maximum_icon_size = 160;
		scale = gtk_widget_get_scale_factor (GTK_WIDGET (self));

		soup_session = gs_build_soup_session ();
		gs_app_ensure_icons_downloaded (app, soup_session, maximum_icon_size, scale, cancellable);
	}

	gs_app_set_state (app, GS_APP_STATE_UNKNOWN);

	g_task_return_pointer (task, g_steal_pointer (&app), g_object_unref);
}

/**
 * gs_details_page_set_metainfo:
 * @self: a #GsDetailsPage
 * @file: path to a metainfo file to display
 *
 * Load and show the given metainfo @file on the details page.
 *
 * The file must be a single metainfo file, not an appstream file
 * containing multiple components. It will be shown as if it came
 * from a configured repository. This function is intended to be
 * used by application developers wanting to test how their metainfo
 * will appear to users.
 *
 * Since: 42
 */
void
gs_details_page_set_metainfo (GsDetailsPage *self,
			      GFile *file)
{
	g_autoptr(GTask) task = NULL;

	g_return_if_fail (GS_IS_DETAILS_PAGE (self));
	g_return_if_fail (G_IS_FILE (file));
	gs_details_page_set_state (self, GS_DETAILS_PAGE_STATE_LOADING);
	gs_details_page_cancel_jobs (self);
	g_clear_object (&self->app_local_file);
	gs_details_page_drop_queries (self);
	gs_details_page_set_subject (self, NULL, FALSE);
	self->origin_by_packaging_format = FALSE;
	task = g_task_new (self, self->cancellable, gs_details_page_metainfo_ready_cb, NULL);
	g_task_set_source_tag (task, gs_details_page_set_metainfo);
	g_task_set_task_data (task, g_object_ref (file), g_object_unref);
	g_task_run_in_thread (task, gs_details_page_metainfo_thread);
}

gdouble
gs_details_page_get_vscroll_position (GsDetailsPage *self)
{
	GtkAdjustment *adj;

	g_return_val_if_fail (GS_IS_DETAILS_PAGE (self), -1);

	adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_details));
	return gtk_adjustment_get_value (adj);
}

void
gs_details_page_set_vscroll_position (GsDetailsPage *self,
				      gdouble value)
{
	GtkAdjustment *adj;

	g_return_if_fail (GS_IS_DETAILS_PAGE (self));

	adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow_details));
	if (value >= 0.0)
		gtk_adjustment_set_value (adj, value);
}


#ifdef ENABLE_UI_TRACE
static void
gs_details_page_describe_buttons_ui (GsDetailsPage *self,
                                    JsonBuilder   *builder)
{
	const gchar *remove_name;

	if (gs_details_page_get_state (self) != GS_DETAILS_PAGE_STATE_READY)
		return;

	remove_name = (gtk_button_get_icon_name (GTK_BUTTON (self->button_remove)) != NULL) ? "trash" : "uninstall";
	gs_ui_trace_add_button (builder, self->button_details_launch, "open");
	gs_ui_trace_add_button (builder, self->button_install, "install");
	gs_ui_trace_add_button (builder, self->button_update, "update");
	gs_ui_trace_add_button (builder, self->button_remove, remove_name);
	gs_ui_trace_add_button (builder, GTK_WIDGET (self->button_cancel), "cancel");
}

/* The action bar at the bottom: whether it is shown, and the label of its
 * button */
static void
gs_details_page_describe_action_bar_ui (GsDetailsPage *self,
                                        JsonBuilder   *builder)
{
	json_builder_set_member_name (builder, "bar");
	if (gtk_revealer_get_reveal_child (GTK_REVEALER (self->action_bar_revealer)))
		json_builder_add_string_value (builder, gs_progress_button_get_label (self->button_bar));
	else
		json_builder_add_string_value (builder, "hidden");
}

static void
gs_details_page_describe_label_ui (GtkWidget   *label,
                                   const gchar *member,
                                   JsonBuilder *builder)
{
	json_builder_set_member_name (builder, member);
	if (!gtk_widget_get_visible (label)) {
		json_builder_add_null_value (builder);
		return;
	}
	json_builder_add_string_value (builder, gtk_label_get_label (GTK_LABEL (label)));
}

typedef struct {
	GRefString	*key;
	gboolean	 kinds[GS_JOB_KIND_LAST];
} DescribePendingData;

static void
describe_pending_job_cb (gpointer key,
			 gpointer value,
			 gpointer user_data)
{
	const GsJobRecord *job = value;
	DescribePendingData *data = user_data;
	const GsOpState *op = gs_job_record_get_op (job, data->key);

	if (gs_job_record_op_shows (job, op))
		data->kinds[job->kind] = TRUE;
}

/* The store's operations the app shows (gs_job_record_op_shows()):
 * queued, waiting, running, done while its state is being looked up, or an
 * uninstall done while its job runs */
static void
gs_details_page_describe_pending_ui (GsDetailsPage *self,
                                     JsonBuilder   *builder)
{
	GsStore *store = gs_plugin_loader_get_store (self->plugin_loader);
	DescribePendingData data = { NULL, { FALSE, } };

	if (self->app == NULL || self->handle == NULL)
		return;

	data.key = gs_app_handle_get_key (self->handle);
	gs_state_foreach_job (gs_store_get_state (store), describe_pending_job_cb, &data);
	if (data.kinds[GS_JOB_KIND_INSTALL])
		json_builder_add_string_value (builder, "install");
	if (data.kinds[GS_JOB_KIND_UPDATE])
		json_builder_add_string_value (builder, "update");
	if (data.kinds[GS_JOB_KIND_UNINSTALL])
		json_builder_add_string_value (builder, "uninstall");
}

/* The rows of the addons the page shows, in the order they are shown; each
 * describes what it shows */
static void
gs_details_page_describe_addons_ui (GsDetailsPage *self,
                                    JsonBuilder   *builder)
{
	json_builder_set_member_name (builder, "addons");
	json_builder_begin_array (builder);
	for (GtkWidget *child = gtk_widget_get_first_child (self->list_box_addons);
	     child != NULL; child = gtk_widget_get_next_sibling (child)) {
		if (!GS_IS_APP_ADDON_ROW (child))
			continue;
		json_builder_begin_object (builder);
		gs_app_addon_row_describe_ui (GS_APP_ADDON_ROW (child), builder);
		json_builder_end_object (builder);
	}
	json_builder_end_array (builder);
}

/* Presses the button of the row of the addon @id */
static gboolean
gs_details_page_click_addon_ui (GsDetailsPage *self,
                                const gchar   *id)
{
	for (GtkWidget *child = gtk_widget_get_first_child (self->list_box_addons);
	     child != NULL; child = gtk_widget_get_next_sibling (child)) {
		GsAppAddonRow *row;

		if (!GS_IS_APP_ADDON_ROW (child))
			continue;
		row = GS_APP_ADDON_ROW (child);
		if (g_strcmp0 (gs_app_get_id (gs_app_addon_row_get_addon (row)), id) == 0)
			return gs_app_addon_row_click_ui (row);
	}
	return FALSE;
}

/* The screenshot viewer, while it is shown over the window */
static GsScreenshotViewer *
gs_details_page_get_viewer_ui (GsDetailsPage *self)
{
	GtkWidget *viewer = gs_shell_get_screenshot_viewer (self->shell);

	return (viewer != NULL) ? GS_SCREENSHOT_VIEWER (viewer) : NULL;
}

/* Adds what the page shows to the object being built, for the UI trace of
 * the flow tests: the stack, the header buttons in the order they appear,
 * the progress, the jobs pending for the app and the rows of its addons */
void
gs_details_page_describe_ui (GsDetailsPage *self,
                             JsonBuilder   *builder)
{
	GsScreenshotViewer *viewer;

	json_builder_set_member_name (builder, "stack");
	json_builder_add_string_value (builder, gtk_stack_get_visible_child_name (GTK_STACK (self->stack_details)));
	if (self->app != NULL && gs_app_handle_is_known (self->handle)) {
		guint progress = gs_app_handle_get_progress (self->handle);

		gs_ui_trace_add_app_as_shown (builder, "app", self->app,
					      gs_details_page_get_app_state (self),
					      progress == GS_OP_PROGRESS_UNKNOWN ? GS_APP_PROGRESS_UNKNOWN : progress);
	} else {
		gs_ui_trace_add_app (builder, "app", self->app);
	}

	/* the origin button in the header: hidden, or shown, "(off)" while
	 * it cannot be pressed */
	json_builder_set_member_name (builder, "origin");
	if (!gtk_widget_get_visible (self->origin_box))
		json_builder_add_string_value (builder, "hidden");
	else if (!gtk_widget_get_sensitive (self->origin_box))
		json_builder_add_string_value (builder, "shown(off)");
	else
		json_builder_add_string_value (builder, "shown");

	/* the source of the app shown: its origin and scope */
	json_builder_set_member_name (builder, "source");
	if (self->app != NULL) {
		g_autofree gchar *source = g_strdup_printf ("%s:%s", gs_app_get_origin (self->app),
							    as_component_scope_to_string (gs_app_get_scope (self->app)));
		json_builder_add_string_value (builder, source);
	} else {
		json_builder_add_null_value (builder);
	}

	/* the banner saying that the app is not translated: hidden, shown, or
	 * shown with its button */
	json_builder_set_member_name (builder, "translation");
	json_builder_add_string_value (builder,
				       !adw_banner_get_revealed (self->translation_banner) ? "hidden" :
				       g_strcmp0 (adw_banner_get_button_label (self->translation_banner), NULL) != 0 && *adw_banner_get_button_label (self->translation_banner) != '\0' ? "button" : "shown");

	/* the name of the icon in the header */
	{
		GIcon *icon = gtk_image_get_gicon (GTK_IMAGE (self->application_details_icon));
		const gchar * const *names = G_IS_THEMED_ICON (icon) ? g_themed_icon_get_names (G_THEMED_ICON (icon)) : NULL;

		json_builder_set_member_name (builder, "icon");
		json_builder_add_string_value (builder, (names != NULL && names[0] != NULL) ? names[0] : "none");
	}

	/* whether the title holds the focus, which draws a text cursor after
	 * the name */
	json_builder_set_member_name (builder, "title_focus");
	json_builder_add_boolean_value (builder,
					gtk_root_get_focus (gtk_widget_get_root (GTK_WIDGET (self))) ==
					GTK_WIDGET (self->application_details_title));

	/* a screenshot shows its image */
	json_builder_set_member_name (builder, "screenshot");
	json_builder_add_boolean_value (builder, gs_ui_trace_screenshot_shown (self->screenshot_carousel));

	json_builder_set_member_name (builder, "carousel");
	json_builder_begin_object (builder);
	gs_screenshot_carousel_describe_ui (GS_SCREENSHOT_CAROUSEL (self->screenshot_carousel), builder);
	json_builder_end_object (builder);

	/* the screenshot viewer opened from the page, if it is open */
	json_builder_set_member_name (builder, "viewer");
	json_builder_begin_object (builder);
	viewer = gs_details_page_get_viewer_ui (self);
	if (viewer != NULL) {
		gs_screenshot_viewer_describe_ui (viewer, builder);
	} else {
		json_builder_set_member_name (builder, "open");
		json_builder_add_boolean_value (builder, FALSE);
	}
	json_builder_end_object (builder);

	json_builder_set_member_name (builder, "buttons");
	json_builder_begin_array (builder);
	gs_details_page_describe_buttons_ui (self, builder);
	json_builder_end_array (builder);
	gs_details_page_describe_action_bar_ui (self, builder);

	json_builder_set_member_name (builder, "progress");
	json_builder_begin_object (builder);
	gs_details_page_describe_label_ui (self->label_progress_status, "status", builder);
	gs_details_page_describe_label_ui (self->label_progress_percentage, "percent", builder);
	json_builder_end_object (builder);

	json_builder_set_member_name (builder, "pending");
	json_builder_begin_array (builder);
	gs_details_page_describe_pending_ui (self, builder);
	json_builder_end_array (builder);

	gs_details_page_describe_addons_ui (self, builder);
}

gboolean
gs_details_page_click_ui (GsDetailsPage *self,
                          const gchar   *button)
{
	/* addon:ID, the button of the row of that addon */
	if (g_str_has_prefix (button, "addon:"))
		return gs_details_page_click_addon_ui (self, button + strlen ("addon:"));

	if (gs_details_page_get_state (self) != GS_DETAILS_PAGE_STATE_READY)
		return FALSE;

	if (g_strcmp0 (button, "install") == 0)
		return gs_ui_trace_click (self->button_install);
	if (g_strcmp0 (button, "update") == 0)
		return gs_ui_trace_click (self->button_update);
	if (g_strcmp0 (button, "remove") == 0)
		return gs_ui_trace_click (self->button_remove);
	if (g_strcmp0 (button, "cancel") == 0)
		return gs_ui_trace_click (GTK_WIDGET (self->button_cancel));
	if (g_strcmp0 (button, "open") == 0)
		return gs_ui_trace_click (self->button_details_launch);
	/* the button of the action bar, while it is shown */
	if (g_strcmp0 (button, "bar") == 0)
		return gtk_revealer_get_reveal_child (GTK_REVEALER (self->action_bar_revealer)) &&
		       gs_ui_trace_click (GTK_WIDGET (self->button_bar));

	/* screenshot, screenshot-previous, screenshot-next: the screenshot
	 * shown in the carousel, which opens the viewer, and its buttons */
	if (g_strcmp0 (button, "screenshot") == 0)
		return gs_screenshot_carousel_click_ui (GS_SCREENSHOT_CAROUSEL (self->screenshot_carousel), button);
	if (g_str_has_prefix (button, "screenshot-"))
		return gs_screenshot_carousel_click_ui (GS_SCREENSHOT_CAROUSEL (self->screenshot_carousel),
							button + strlen ("screenshot-"));

	/* viewer-previous, viewer-next, viewer-back, viewer-zoom-in,
	 * viewer-zoom-out, viewer-zoom-reset: the buttons of the screenshot
	 * viewer */
	if (g_str_has_prefix (button, "viewer-")) {
		GsScreenshotViewer *viewer = gs_details_page_get_viewer_ui (self);

		return viewer != NULL && gs_screenshot_viewer_click_ui (viewer, button + strlen ("viewer-"));
	}

	/* source:ORIGIN[:SCOPE]: pick that source in the origin popover, as
	 * clicking its row does */
	if (g_str_has_prefix (button, "source:")) {
		g_auto(GStrv) parts = g_strsplit (button + strlen ("source:"), ":", 2);

		if (!gtk_widget_get_visible (self->origin_box) || !gtk_widget_get_sensitive (self->origin_box))
			return FALSE;
		for (GtkWidget *child = gtk_widget_get_first_child (self->origin_popover_list_box);
		     child != NULL; child = gtk_widget_get_next_sibling (child)) {
			GsApp *app;

			if (!GS_IS_ORIGIN_POPOVER_ROW (child))
				continue;
			app = gs_origin_popover_row_get_app (GS_ORIGIN_POPOVER_ROW (child));
			if (g_strcmp0 (gs_app_get_origin (app), parts[0]) != 0 ||
			    (parts[1] != NULL &&
			     g_strcmp0 (as_component_scope_to_string (gs_app_get_scope (app)), parts[1]) != 0))
				continue;
			origin_popover_row_activated_cb (GTK_LIST_BOX (self->origin_popover_list_box),
							 GTK_LIST_BOX_ROW (child), self);
			return TRUE;
		}
		return FALSE;
	}

	return FALSE;
}
#endif  /* ENABLE_UI_TRACE */
