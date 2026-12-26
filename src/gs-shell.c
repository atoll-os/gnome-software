/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2014-2020 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <adwaita.h>
#include <string.h>
#include <glib/gi18n.h>
#ifdef HAVE_PRIEL
#include <priel.h>
#endif

#ifdef HAVE_MOGWAI
#include <libmogwai-schedule-client/scheduler.h>
#endif

#include "gs-common.h"
#include "gs-shell.h"
#include "gs-store.h"
#include "gs-basic-auth-dialog.h"
#include "gs-details-page.h"
#include "gs-installed-page.h"
#include "gs-installed-updates-dialog.h"
#include "gs-loading-page.h"
#include "gs-search-page.h"
#include "gs-overview-page.h"
#include "gs-updates-page.h"
#include "gs-updates-paused-banner.h"
#include "gs-category-page.h"
#include "gs-extras-page.h"
#include "gs-repos-dialog.h"
#include "gs-prefs-dialog.h"
#include "gs-screenshot-viewer.h"
#include "gs-toast.h"
#include "gs-ui-trace.h"
#include "gs-update-monitor.h"
#include "gs-utils.h"

#define NARROW_WIDTH_THRESHOLD 800
#define WINDOW_STATE_FILE_NAME "window-state"

static const gchar *page_name[] = {
	"unknown",
	"overview",
	"installed",
	"search",
	"updates",
	"details",
	"category",
	"extras",
	"loading",
};

typedef struct {
	GsShellMode	 mode;
	GtkWidget	*focus;
	GsCategory	*category;
	gchar		*search;
	GsApp		*app;
	gdouble		 vscroll_position;
} BackEntry;

struct _GsShell
{
	AdwApplicationWindow	 parent_object;

	GSettings		*settings;
	guint			 store_tick_id;
	gulong			 settings_changed_download_updates_id;
	gulong			 settings_changed_query_filters_free_id;
	gulong			 settings_changed_query_filters_verified_id;

	GCancellable		*cancellable;

	GsPluginLoader		*plugin_loader;
	gulong			 plugin_loader_notify_events_id;
	gulong			 plugin_loader_notify_network_metered_id;
	gulong			 plugin_loader_basic_auth_start_id;
	gulong			 plugin_loader_ask_untrusted_id;

	GtkWidget		*header_start_widget;
	GtkWidget		*header_end_widget;
	GtkWidget		*sub_header_end_widget;
	GQueue			*back_entry_stack;
	AdwLeaflet		*main_leaflet;
	AdwLeaflet		*details_leaflet;
	AdwViewStack		*stack_loading;
	GtkOverlay		*overlay_viewer;
	GListModel		*dialogs;  /* (owned): those which are open */
	GtkWidget		*screenshot_viewer;  /* (nullable) (unowned), in overlay_viewer */
	AdwViewStack		*stack_main;
	AdwViewStack		*stack_sub;
	GsPage			*page;

	GBinding		*sub_page_header_title_binding;

#ifdef HAVE_MOGWAI
	MwscScheduler		*scheduler;
	gboolean		 scheduler_held;
	gulong			 scheduler_invalidated_handler;
#endif  /* HAVE_MOGWAI */

	GtkWidget		*main_header;
	GtkWidget		*details_header;
	GtkWidget		*updates_paused_banner;
	GtkMenuButton		*menu_button;
	AdwViewSwitcherBar	*sidebar_switcher;
	AdwViewStackPage	*updates_stack_page;
	gchar			*updates_title;  /* (owned) */
	GtkWidget		*search_button;
	GtkWidget		*entry_search;
	GtkWidget		*search_bar;
	GtkWidget		*button_back;
	GtkWidget		*button_back2;
	GtkWidget		*toast_overlay;
	GMenuModel		*primary_menu;
	GtkWidget		*sub_header;
	GtkWidget		*sub_page_header_title;
	GtkWidget		*window_title;

	gboolean		 activate_after_setup;
	gboolean		 is_narrow;
	gint			 allocation_width;
	gboolean		 changing_mode;
	gboolean		 page_switch_pending;
	guint			 allocation_changed_cb_id;
	guint			 save_window_state_id;

	GsPage			*pages[GS_SHELL_MODE_LAST];
	gulong			 overview_page_refreshed_id;

	GsInstalledUpdatesDialog *installed_updates_dialog;  /* (nullable) (not owned) */
	GsReposDialog		*repos_dialog;  /* (nullable) (not owned) */
	GsPrefsDialog		*prefs_dialog;  /* (nullable) (not owned) */
};

G_DEFINE_TYPE (GsShell, gs_shell, ADW_TYPE_APPLICATION_WINDOW)

typedef enum {
	PROP_IS_NARROW = 1,
	PROP_ALLOCATION_WIDTH,
	PROP_TRANSITION_RUNNING,
} GsShellProperty;

enum {
	SIGNAL_LOADED,
	SIGNAL_QUERY_FILTERS_CHANGED,
	SIGNAL_LAST
};

static GParamSpec *obj_props[PROP_TRANSITION_RUNNING + 1] = { NULL, };

static guint signals [SIGNAL_LAST] = { 0 };

static gchar *
gs_shell_get_window_state_file (void)
{
	const gchar *state_dir;

	state_dir = g_get_user_state_dir ();

	return g_build_filename (state_dir, "gnome-software", WINDOW_STATE_FILE_NAME, NULL);
}

static GKeyFile *
gs_shell_load_state_key_file (void)
{
	g_autofree gchar *state_file = NULL;
	GKeyFile *key_file;

	state_file = gs_shell_get_window_state_file ();
	key_file = g_key_file_new ();
	g_key_file_load_from_file (key_file, state_file, G_KEY_FILE_NONE, NULL);

	return key_file;
}

static gboolean
gs_shell_save_state_key_file (GKeyFile *key_file, GError **error)
{
	g_autofree gchar *state_file = NULL;
	g_autofree gchar *state_file_dir = NULL;

	state_file = gs_shell_get_window_state_file ();
	state_file_dir = g_path_get_dirname (state_file);
	g_mkdir_with_parents (state_file_dir, 0700);

	if (!g_key_file_save_to_file (key_file, state_file, error)) {
		return FALSE;
	}

	return TRUE;
}

static void
gs_shell_save_window_state (GsShell *shell)
{
	g_autoptr(GKeyFile) key_file = NULL;
	g_autoptr(GError) error = NULL;
	gint width, height;
	gboolean maximized;

	width = gtk_widget_get_width (GTK_WIDGET (shell));
	height = gtk_widget_get_height (GTK_WIDGET (shell));
	maximized = gtk_window_is_maximized (GTK_WINDOW (shell));

	key_file = gs_shell_load_state_key_file ();
	g_key_file_set_integer (key_file, "WindowState", "width", width);
	g_key_file_set_integer (key_file, "WindowState", "height", height);
	g_key_file_set_boolean (key_file, "WindowState", "maximized", maximized);

	if (!gs_shell_save_state_key_file (key_file, &error))
		g_warning ("Failed to save window state: %s", error->message);
}

// returns true if the file was loaded and the window state restored, 
// false otherwise (if there was no file, or an error loading it)
static gboolean
gs_shell_restore_window_state (GsShell *shell)
{
	g_autofree gchar *state_file = NULL;
	g_autoptr(GKeyFile) key_file = NULL;
	g_autoptr(GError) error = NULL;
	gint width, height;
	gboolean maximized;

	state_file = gs_shell_get_window_state_file ();

	key_file = g_key_file_new ();
	if (!g_key_file_load_from_file (key_file, state_file, G_KEY_FILE_NONE, &error)) {
		if (!g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			g_debug ("Failed to load window state: %s", error->message);
		return FALSE;
	}

	width = g_key_file_get_integer (key_file, "WindowState", "width", &error);
	if (error != NULL) {
		g_debug ("Invalid or missing width in window state: %s", error->message);
		return FALSE;
	}

	height = g_key_file_get_integer (key_file, "WindowState", "height", &error);
	if (error != NULL) {
		g_debug ("Invalid or missing height in window state: %s", error->message);
		return FALSE;
	}

	// unset the default dimentions if the file is corrupted
	if (width < -1 || height < -1) {
		width = height = -1;
	}

	maximized = g_key_file_get_boolean (key_file, "WindowState", "maximized", &error);
	if (error != NULL) {
		maximized = FALSE;
	}

	gtk_window_set_default_size (GTK_WINDOW (shell), width, height);
	if (maximized)
		gtk_window_maximize (GTK_WINDOW (shell));

	return TRUE;
}

/**
 * gs_shell_set_restore_after_restart:
 * @shell: the shell
 * @restore: true if the window should be made visible after restarting, false otherwise
 *
 * Sets whether to restore the window so it’s visible after gnome-software is restarted.
 *
 * Since: 50
 */
void
gs_shell_set_restore_after_restart (GsShell *shell, gboolean restore)
{
	g_autoptr(GKeyFile) key_file = NULL;
	g_autoptr(GError) error = NULL;

	key_file = gs_shell_load_state_key_file ();
	g_key_file_set_boolean (key_file, "WindowState", "restore-window", restore);
	if (!gs_shell_save_state_key_file (key_file, &error))
		g_warning ("Failed to save window state: %s", error->message);
}

/**
 * gs_shell_get_and_clear_restore_after_restart:
 * @shell: the shell
 *
 * Gets whether the application window should be made visible after restart,
 * and clears the flag if it was set.
 *
 * Returns: true if the window should be restored, false otherwise
 *
 * Since: 50
 **/
gboolean
gs_shell_get_and_clear_restore_after_restart (GsShell *shell)
{
	g_autoptr(GKeyFile) key_file = NULL;
	g_autoptr(GError) error = NULL;
	gboolean restore;

	key_file = gs_shell_load_state_key_file ();

	restore = g_key_file_get_boolean (key_file, "WindowState", "restore-window", NULL);
	if (restore) {
		g_key_file_set_boolean (key_file, "WindowState", "restore-window", FALSE);
		if (!gs_shell_save_state_key_file (key_file, &error))
			g_warning ("Failed to save window state: %s", error->message);
	}

	return restore;
}

void
gs_shell_activate (GsShell *shell)
{
	/* Waiting for plugin loader to setup first */
	if (shell->plugin_loader == NULL) {
		shell->activate_after_setup = TRUE;
		return;
	}

	gtk_widget_set_visible (GTK_WIDGET (shell), TRUE);
	gtk_window_present (GTK_WINDOW (shell));
}

static void
gs_shell_set_header_start_widget (GsShell *shell, GtkWidget *widget)
{
	GtkWidget *old_widget;

	old_widget = shell->header_start_widget;

	if (shell->header_start_widget == widget)
		return;

	if (widget != NULL) {
		g_object_ref (widget);
		adw_header_bar_pack_start (ADW_HEADER_BAR (shell->main_header), widget);
	}

	shell->header_start_widget = widget;

	if (old_widget != NULL) {
		adw_header_bar_remove (ADW_HEADER_BAR (shell->main_header), old_widget);
		g_object_unref (old_widget);
	}
}

static void
gs_shell_set_header_end_widget (GsShell *shell, GtkWidget *widget)
{
	GtkWidget *old_widget;

	old_widget = shell->header_end_widget;

	if (shell->header_end_widget == widget)
		return;

	if (widget != NULL) {
		g_object_ref (widget);
		adw_header_bar_pack_end (ADW_HEADER_BAR (shell->main_header), widget);
	}

	shell->header_end_widget = widget;

	if (old_widget != NULL) {
		adw_header_bar_remove (ADW_HEADER_BAR (shell->main_header), old_widget);
		g_object_unref (old_widget);
	}
}

static void
gs_shell_set_sub_header_end_widget (GsShell *shell, GtkWidget *widget)
{
	GtkWidget *old_widget;

	old_widget = shell->sub_header_end_widget;

	if (shell->sub_header_end_widget == widget)
		return;

	if (widget != NULL) {
		g_object_ref (widget);
		adw_header_bar_pack_end (ADW_HEADER_BAR (shell->sub_header), widget);
	}

	shell->sub_header_end_widget = widget;

	if (old_widget != NULL) {
		adw_header_bar_remove (ADW_HEADER_BAR (shell->sub_header), old_widget);
		g_object_unref (old_widget);
	}
}

static void
gs_shell_refresh_auto_updates_ui (GsShell *shell)
{
	gboolean automatic_updates_enabled;
	GsUpdatesPausedBannerFlags flags = GS_UPDATES_PAUSED_BANNER_FLAGS_NONE;

	automatic_updates_enabled = g_settings_get_boolean (shell->settings, "download-updates");
	if (!automatic_updates_enabled || gs_shell_get_mode (shell) == GS_SHELL_MODE_LOADING)
		return;

#ifdef HAVE_MOGWAI
	if (shell->scheduler == NULL || !mwsc_scheduler_get_allow_downloads (shell->scheduler))
		flags |= GS_UPDATES_PAUSED_BANNER_FLAGS_NO_LARGE_DOWNLOADS;
#else
	if (gs_plugin_loader_get_network_metered (shell->plugin_loader))
		flags |= GS_UPDATES_PAUSED_BANNER_FLAGS_METERED;
#endif
	if (gs_plugin_loader_get_power_saver (shell->plugin_loader))
		flags |= GS_UPDATES_PAUSED_BANNER_FLAGS_POWER_SAVER;
	if (gs_plugin_loader_get_game_mode (shell->plugin_loader))
		flags |= GS_UPDATES_PAUSED_BANNER_FLAGS_GAME_MODE;

	gs_updates_paused_banner_set_flags (GS_UPDATES_PAUSED_BANNER (shell->updates_paused_banner),
					    flags);
}

static void
gs_shell_download_updates_changed_cb (GSettings   *settings,
				      const gchar *key,
				      gpointer     user_data)
{
	GsShell *shell = user_data;

	gs_shell_refresh_auto_updates_ui (shell);
}

/* Notifies every page, through the "query-filters-changed" signal, that
 * 'show-only-free-apps' or 'show-only-verified-apps' changed. */
static void
gs_shell_query_filters_changed_cb (GSettings   *settings,
				   const gchar *key,
				   gpointer     user_data)
{
	GsShell *shell = user_data;

	g_signal_emit (shell, signals[SIGNAL_QUERY_FILTERS_CHANGED], 0);
}

static void
gs_shell_network_metered_notify_cb (GsPluginLoader *plugin_loader,
				    GParamSpec     *pspec,
				    gpointer        user_data)
{
#ifndef HAVE_MOGWAI
	GsShell *shell = user_data;

	/* @automatic_updates_paused only depends on network-metered if we’re
	 * compiled without Mogwai. */
	gs_shell_refresh_auto_updates_ui (shell);
#endif
}

#ifdef HAVE_MOGWAI
static void
scheduler_invalidated_cb (GsShell *shell)
{
	/* The scheduler shouldn’t normally be invalidated, since we Hold() it
	 * until we’re done with it. However, if the scheduler is stopped by
	 * systemd (`systemctl stop mogwai-scheduled`) this signal will be
	 * emitted. It may also be invalidated while our main window is hidden,
	 * as we release our Hold() then. */
	g_signal_handler_disconnect (shell->scheduler,
				     shell->scheduler_invalidated_handler);
	shell->scheduler_invalidated_handler = 0;
	shell->scheduler_held = FALSE;

	g_clear_object (&shell->scheduler);
}

static void
scheduler_allow_downloads_changed_cb (GsShell *shell)
{
	gs_shell_refresh_auto_updates_ui (shell);
}

static void
scheduler_hold_cb (GObject *source_object,
		   GAsyncResult *result,
		   gpointer data)
{
	g_autoptr(GError) error_local = NULL;
	MwscScheduler *scheduler = (MwscScheduler *) source_object;
	g_autoptr(GsShell) shell = data;  /* reference added when starting the async operation */

	if (mwsc_scheduler_hold_finish (scheduler, result, &error_local)) {
		shell->scheduler_held = TRUE;
	} else if (!g_error_matches (error_local, G_DBUS_ERROR, G_DBUS_ERROR_FAILED)) {
		g_warning ("Couldn't hold the Mogwai Scheduler daemon: %s",
			   error_local->message);
	}

	g_clear_error (&error_local);

	shell->scheduler_invalidated_handler =
		g_signal_connect_swapped (scheduler, "invalidated",
					  (GCallback) scheduler_invalidated_cb,
					  shell);

	g_signal_connect_object (scheduler, "notify::allow-downloads",
				 (GCallback) scheduler_allow_downloads_changed_cb,
				 shell,
				 G_CONNECT_SWAPPED);

	g_assert (shell->scheduler == NULL);
	shell->scheduler = scheduler;

	/* Update the UI accordingly. */
	gs_shell_refresh_auto_updates_ui (shell);
}

static void
scheduler_release_cb (GObject *source_object,
		      GAsyncResult *result,
		      gpointer data)
{
	MwscScheduler *scheduler = (MwscScheduler *) source_object;
	g_autoptr(GsShell) shell = data;  /* reference added when starting the async operation */
	g_autoptr(GError) error_local = NULL;

	if (!mwsc_scheduler_release_finish (scheduler, result, &error_local))
		g_warning ("Couldn't release the Mogwai Scheduler daemon: %s",
			   error_local->message);

	shell->scheduler_held = FALSE;
	g_clear_object (&shell->scheduler);
}

static void
scheduler_ready_cb (GObject *source_object,
		    GAsyncResult *result,
		    gpointer data)
{
	MwscScheduler *scheduler;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GsShell) shell = data;  /* reference added when starting the async operation */

	scheduler = mwsc_scheduler_new_finish (result, &error_local);

	if (scheduler == NULL) {
		g_warning ("%s: Error getting Mogwai Scheduler: %s", G_STRFUNC,
			   error_local->message);
		return;
	}

	mwsc_scheduler_hold_async (scheduler,
				   "monitoring allow-downloads property",
				   NULL,
				   scheduler_hold_cb,
				   g_object_ref (shell));
}
#endif  /* HAVE_MOGWAI */

static void
gs_shell_basic_auth_start_cb (GsPluginLoader *plugin_loader,
                              const gchar *remote,
                              const gchar *realm,
                              GsBasicAuthCallback callback,
                              gpointer callback_data,
                              GsShell *shell)
{
	GtkWidget *dialog;

	dialog = gs_basic_auth_dialog_new (remote, realm, callback, callback_data);
	adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (shell));
}

static gboolean
gs_shell_ask_untrusted_cb (GsPluginLoader *plugin_loader,
			   const gchar *title,
			   const gchar *msg,
			   const gchar *details,
			   const gchar *accept_label,
			   GsShell *shell)
{
	return gs_utils_ask_user_accepts (GTK_WIDGET (shell), title, msg, details, accept_label);
}

static void
free_back_entry (BackEntry *entry)
{
	if (entry->focus != NULL)
		g_object_remove_weak_pointer (G_OBJECT (entry->focus),
		                              (gpointer *) &entry->focus);
	g_clear_object (&entry->category);
	g_clear_object (&entry->app);
	g_free (entry->search);
	g_free (entry);
}

static void
gs_shell_clean_back_entry_stack (GsShell *shell)
{
	BackEntry *entry;

	while ((entry = g_queue_pop_head (shell->back_entry_stack)) != NULL) {
		free_back_entry (entry);
	}
}

static gboolean
gs_shell_get_mode_is_main (GsShellMode mode)
{
	switch (mode) {
	case GS_SHELL_MODE_OVERVIEW:
	case GS_SHELL_MODE_INSTALLED:
	case GS_SHELL_MODE_SEARCH:
	case GS_SHELL_MODE_UPDATES:
	case GS_SHELL_MODE_LOADING:
		return TRUE;
	case GS_SHELL_MODE_DETAILS:
	case GS_SHELL_MODE_CATEGORY:
	case GS_SHELL_MODE_EXTRAS:
		return FALSE;
	default:
		return TRUE;
	}
}

static void search_bar_search_mode_enabled_changed_cb (GtkSearchBar *search_bar,
                                                       GParamSpec   *pspec,
                                                       GsShell      *shell);
static void gs_overview_page_button_cb (GtkWidget *widget, GsShell *shell);

static void
update_header_widgets (GsShell *shell)
{
	GsShellMode mode = gs_shell_get_mode (shell);

	/* only show the search button in overview and search pages */
	g_signal_handlers_block_by_func (shell->search_bar, search_bar_search_mode_enabled_changed_cb, shell);

	/* hide unless we're going to search */
	gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (shell->search_bar),
					mode == GS_SHELL_MODE_SEARCH);

	g_signal_handlers_unblock_by_func (shell->search_bar, search_bar_search_mode_enabled_changed_cb, shell);
}

static void
gs_shell_switch_page (GsShell *shell)
{
	GsPage *page;
	GtkWidget *widget;
	GsShellMode mode = gs_shell_get_mode (shell);

	update_header_widgets (shell);

	/* do action for mode */
	page = shell->pages[mode];

	if (mode == GS_SHELL_MODE_OVERVIEW ||
	    mode == GS_SHELL_MODE_INSTALLED ||
	    mode == GS_SHELL_MODE_UPDATES)
		gs_shell_clean_back_entry_stack (shell);

	if (shell->page != NULL)
		gs_page_switch_from (shell->page);
	g_set_object (&shell->page, page);
	gs_page_switch_to (page);

	/* update header bar widgets */
	switch (mode) {
	case GS_SHELL_MODE_OVERVIEW:
	case GS_SHELL_MODE_INSTALLED:
	case GS_SHELL_MODE_SEARCH:
		gtk_widget_set_visible (shell->search_button, TRUE);
		break;
	case GS_SHELL_MODE_UPDATES:
		gtk_widget_set_visible (shell->search_button, FALSE);
		break;
	default:
		/* We don't care about changing the visibility of the search
		 * button in modes appearing in sub-pages.  */
		break;
	}

	widget = gs_page_get_header_start_widget (page);
	switch (mode) {
	case GS_SHELL_MODE_OVERVIEW:
	case GS_SHELL_MODE_INSTALLED:
	case GS_SHELL_MODE_UPDATES:
	case GS_SHELL_MODE_SEARCH:
		gs_shell_set_header_start_widget (shell, widget);
		break;
	default:
		g_assert (widget == NULL);
		break;
	}

	widget = gs_page_get_header_end_widget (page);
	switch (mode) {
	case GS_SHELL_MODE_OVERVIEW:
	case GS_SHELL_MODE_INSTALLED:
	case GS_SHELL_MODE_UPDATES:
	case GS_SHELL_MODE_SEARCH:
		gs_shell_set_header_end_widget (shell, widget);
		break;
	case GS_SHELL_MODE_EXTRAS:
		gs_shell_set_sub_header_end_widget (shell, widget);
		break;
	default:
		g_assert (widget == NULL);
		break;
	}

	g_clear_object (&shell->sub_page_header_title_binding);
	shell->sub_page_header_title_binding = g_object_bind_property (adw_view_stack_get_visible_child (shell->stack_sub), "title",
								       shell->sub_page_header_title, "label",
								       G_BINDING_SYNC_CREATE);

	/* refresh the updates bar when moving out of the loading mode, but only
	 * if the Mogwai scheduler state is already known, to avoid spuriously
	 * showing the updates bar */
#ifdef HAVE_MOGWAI
	if (shell->scheduler != NULL)
#else
	if (TRUE)
#endif
		gs_shell_refresh_auto_updates_ui (shell);
}

static void
stack_notify_visible_child_cb (GObject    *object,
                               GParamSpec *pspec,
                               gpointer    user_data)
{
	GsShell *shell = GS_SHELL (user_data);
	gboolean swiping;

	/* A leaflet shows the previous page as soon as a swipe back starts,
	 * and shows the page again when the swipe is cancelled, which happens
	 * whenever a drag turns out to scroll the page instead. Only switch
	 * pages once the swipe finished, so a cancelled swipe does not switch
	 * away from the page and back, which scrolls it to the top. */
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	swiping = ADW_IS_LEAFLET (object) && !shell->changing_mode &&
		  adw_leaflet_get_child_transition_running (ADW_LEAFLET (object));
G_GNUC_END_IGNORE_DEPRECATIONS
	if (swiping) {
		shell->page_switch_pending = TRUE;
		return;
	}

	gs_shell_switch_page (shell);
}

/* A tab was pressed, rather than the mode changed. The one of the search
 * starts a new search, as the search bar is empty when it comes up. */
static void
stack_main_notify_visible_child_cb (GObject    *object,
                                    GParamSpec *pspec,
                                    gpointer    user_data)
{
	GsShell *shell = GS_SHELL (user_data);

	if (shell->changing_mode || gs_shell_get_mode (shell) != GS_SHELL_MODE_SEARCH)
		return;

	gs_search_page_clear (GS_SEARCH_PAGE (shell->pages[GS_SHELL_MODE_SEARCH]));
	gtk_editable_set_text (GTK_EDITABLE (shell->entry_search), "");
	gtk_widget_grab_focus (shell->entry_search);
}

void
gs_shell_change_mode (GsShell *shell,
		      GsShellMode mode,
		      gpointer data,
		      gboolean scroll_up)
{
	GsApp *app;
	GsPage *page;
	gboolean mode_is_main = gs_shell_get_mode_is_main (mode);

	if (gs_shell_get_mode (shell) == mode &&
	    (mode != GS_SHELL_MODE_DETAILS ||
	     data == gs_details_page_get_app (GS_DETAILS_PAGE (shell->pages[mode])))) {
		return;
	}

	/* another page or app is shown, from a notification for example */
	if (shell->screenshot_viewer != NULL)
		gs_screenshot_viewer_close (GS_SCREENSHOT_VIEWER (shell->screenshot_viewer));

	/* switch page */
	if (mode == GS_SHELL_MODE_LOADING) {
		adw_view_stack_set_visible_child_name (shell->stack_loading, "loading");
		return;
	}

	adw_view_stack_set_visible_child_name (shell->stack_loading, "main");
	shell->changing_mode = TRUE;
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	if (mode == GS_SHELL_MODE_DETAILS) {
		adw_leaflet_set_visible_child_name (shell->details_leaflet, "details");
	} else {
		adw_leaflet_set_visible_child_name (shell->details_leaflet, "main");
		/* We only change the main leaflet when not reaching the details
		 * page to preserve the navigation history in the UI's state.
		 * First change the page, then the leaflet, to avoid load of
		 * the previously shown page, which will be changed shortly after. */
		adw_view_stack_set_visible_child_name (mode_is_main ? shell->stack_main : shell->stack_sub, page_name[mode]);
		adw_leaflet_set_visible_child_name (shell->main_leaflet, mode_is_main ? "main" : "sub");
	}
G_GNUC_END_IGNORE_DEPRECATIONS
	shell->changing_mode = FALSE;

	/* do any mode-specific actions */
	page = shell->pages[mode];

	if (mode == GS_SHELL_MODE_SEARCH) {
		/* Use scroll_up as a hint that the mode change is not meant to preserve context */
		if (scroll_up)
			gs_search_page_clear (GS_SEARCH_PAGE (page));

		gs_search_page_set_text (GS_SEARCH_PAGE (page), data);
		gtk_editable_set_text (GTK_EDITABLE (shell->entry_search), data);
		gtk_editable_set_position (GTK_EDITABLE (shell->entry_search), -1);
	} else if (mode == GS_SHELL_MODE_DETAILS) {
		app = GS_APP (data);
		if (gs_app_get_metadata_item (app, "GnomeSoftware::show-metainfo") != NULL) {
			gs_details_page_set_metainfo (GS_DETAILS_PAGE (page),
						      gs_app_get_local_file (app));
		} else if (gs_app_get_local_file (app) != NULL) {
			gs_details_page_set_local_file (GS_DETAILS_PAGE (page),
			                                gs_app_get_local_file (app));
		} else if (gs_app_get_metadata_item (app, "GnomeSoftware::from-url") != NULL) {
			gs_details_page_set_url (GS_DETAILS_PAGE (page),
			                         gs_app_get_metadata_item (app, "GnomeSoftware::from-url"));
		} else {
			gs_details_page_set_app (GS_DETAILS_PAGE (page), data);
		}
	} else if (mode == GS_SHELL_MODE_CATEGORY) {
		gs_category_page_set_category (GS_CATEGORY_PAGE (page),
		                               GS_CATEGORY (data));
	}

	if (scroll_up)
		gs_page_scroll_up (page);
}

static void
gs_overview_page_button_cb (GtkWidget *widget, GsShell *shell)
{
	GsShellMode mode;
	mode = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (widget),
						   "gnome-software::overview-mode"));
	gs_shell_change_mode (shell, mode, NULL, TRUE);
}

static void
save_back_entry (GsShell *shell)
{
	BackEntry *entry;

	entry = g_new0 (BackEntry, 1);
	entry->mode = gs_shell_get_mode (shell);

	entry->focus = gtk_window_get_focus (GTK_WINDOW (shell));
	if (entry->focus != NULL)
		g_object_add_weak_pointer (G_OBJECT (entry->focus),
					   (gpointer *) &entry->focus);

	switch (entry->mode) {
	case GS_SHELL_MODE_CATEGORY:
		entry->category = gs_category_page_get_category (GS_CATEGORY_PAGE (shell->pages[GS_SHELL_MODE_CATEGORY]));
		g_object_ref (entry->category);
		g_debug ("pushing back entry for %s with %s",
			 page_name[entry->mode],
			 gs_category_get_id (entry->category));
		break;
	case GS_SHELL_MODE_SEARCH:
		entry->search = g_strdup (gs_search_page_get_text (GS_SEARCH_PAGE (shell->pages[GS_SHELL_MODE_SEARCH])));
		g_debug ("pushing back entry for %s with %s",
			 page_name[entry->mode], entry->search);
		break;
	case GS_SHELL_MODE_DETAILS:
		entry->app = g_object_ref (gs_details_page_get_app (GS_DETAILS_PAGE (shell->pages[GS_SHELL_MODE_DETAILS])));
		entry->vscroll_position = gs_details_page_get_vscroll_position (GS_DETAILS_PAGE (shell->pages[GS_SHELL_MODE_DETAILS]));
		break;
	default:
		g_debug ("pushing back entry for %s", page_name[entry->mode]);
		break;
	}

	g_queue_push_head (shell->back_entry_stack, entry);
}

static void
gs_shell_plugin_events_no_space_cb (GsShell *shell)
{
	g_autoptr(GError) error = NULL;
	if (!g_spawn_command_line_async ("baobab", &error))
		g_warning ("failed to exec baobab: %s", error->message);
}

static void
gs_shell_plugin_events_details_text_cb (GsShell *shell,
					AdwToast *toast)
{
	const gchar *details_message;
	const gchar *details_text;

	details_message = gs_toast_get_details_message (toast);
	details_text = gs_toast_get_details_text (toast);

	if (details_message == NULL || *details_message == '\0')
		details_message = adw_toast_get_title (toast);

	gs_utils_show_error_dialog_simple (GTK_WIDGET (shell),
					   details_message,
					   details_text);
}

static void
gs_shell_plugin_events_details_uri_cb (GsShell *shell,
				       AdwToast *toast)
{
	/* in this case the details text contains a URI to be opened */
	const gchar *uri = gs_toast_get_details_text (toast);
	g_autoptr(GError) error = NULL;

	g_return_if_fail (uri != NULL);

	if (!g_app_info_launch_default_for_uri (uri, NULL, &error)) {
		g_warning ("failed to launch URI %s: %s",
			   uri, error->message);
	}
}

static void
gs_shell_plugin_events_restart_required_cb (GsShell *shell)
{
	GApplication *app = g_application_get_default ();
	
	g_action_group_activate_action (G_ACTION_GROUP (app), "restart", NULL);
}

static void gs_shell_rescan_events (GsShell *shell);

static void
gs_shell_plugin_event_dismissed_cb (GsShell *shell)
{
	guint i;
	g_autoptr(GPtrArray) events = NULL;

	/* If a toast is showing when the GsShell is disposed, libadwaita will
	 * explicitly dismiss the toast. Unfortunately this happens after
	 * chaining up from GsShell.dispose(), so the plugin loader has already
	 * been cleared. */
	if (shell->plugin_loader == NULL)
		return;

	/* mark any events currently showing as invalid */
	events = gs_plugin_loader_get_events (shell->plugin_loader);
	for (i = 0; i < events->len; i++) {
		GsPluginEvent *event = g_ptr_array_index (events, i);
		if (gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_VISIBLE)) {
			gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INVALID);
			gs_plugin_event_remove_flag (event, GS_PLUGIN_EVENT_FLAG_VISIBLE);
		}
	}

	/* show the next event */
	gs_shell_rescan_events (shell);
}

static void
gs_shell_go_back (GsShell *shell)
{
	BackEntry *entry;

	/* going back from the screenshot viewer closes it */
	if (shell->screenshot_viewer != NULL) {
		gs_screenshot_viewer_close (GS_SCREENSHOT_VIEWER (shell->screenshot_viewer));
		return;
	}

	/* nothing to do */
	if (g_queue_is_empty (shell->back_entry_stack)) {
		g_debug ("no back stack, showing overview");
		gs_shell_change_mode (shell, GS_SHELL_MODE_OVERVIEW, NULL, FALSE);
		return;
	}

	entry = g_queue_pop_head (shell->back_entry_stack);

	switch (entry->mode) {
	case GS_SHELL_MODE_UNKNOWN:
	case GS_SHELL_MODE_LOADING:
		/* happens when using --search, --details, --install, etc. options */
		g_debug ("popping back entry for %s", page_name[entry->mode]);
		gs_shell_change_mode (shell, GS_SHELL_MODE_OVERVIEW, NULL, FALSE);
		break;
	case GS_SHELL_MODE_CATEGORY:
		g_debug ("popping back entry for %s with %s",
			 page_name[entry->mode],
			 gs_category_get_id (entry->category));
		gs_shell_change_mode (shell, entry->mode, entry->category, FALSE);
		break;
	case GS_SHELL_MODE_SEARCH:
		g_debug ("popping back entry for %s with %s",
			 page_name[entry->mode], entry->search);

		/* set the mode directly */
		gs_shell_change_mode (shell, entry->mode,
				      (gpointer) entry->search, FALSE);
		break;
	case GS_SHELL_MODE_DETAILS:
		g_debug ("popping back entry for %s with app %s and vscroll position %f",
			 page_name[entry->mode],
			 gs_app_get_unique_id (entry->app),
			 entry->vscroll_position);
		gs_shell_change_mode (shell, entry->mode, entry->app, FALSE);
		gs_details_page_set_vscroll_position (GS_DETAILS_PAGE (shell->pages[GS_SHELL_MODE_DETAILS]), entry->vscroll_position);
		break;
	default:
		g_debug ("popping back entry for %s", page_name[entry->mode]);
		gs_shell_change_mode (shell, entry->mode, NULL, FALSE);
		break;
	}

	if (entry->focus != NULL)
		gtk_widget_grab_focus (entry->focus);

	free_back_entry (entry);
}

static void
gs_shell_details_back_button_cb (GtkWidget *widget, GsShell *shell)
{
	gs_shell_go_back (shell);
}

static void
gs_shell_back_button_cb (GtkWidget *widget, GsShell *shell)
{
	gs_shell_go_back (shell);
}

static void
gs_shell_details_page_metainfo_loaded_cb (GtkWidget *details_page,
					  GsApp *app,
					  GsShell *self)
{
	g_return_if_fail (GS_IS_APP (app));
	g_return_if_fail (GS_IS_SHELL (self));

	/* If the user has manually loaded some metainfo to
	 * preview, override the featured carousel with it too,
	 * so they can see how it looks in the carousel. */
	gs_overview_page_override_featured (GS_OVERVIEW_PAGE (self->pages[GS_SHELL_MODE_OVERVIEW]), app);
}

static gboolean
change_mode_idle (gpointer user_data)
{
	GsShell *shell = user_data;

	/* The overview is shown, so load the categories for when they are
	 * opened. The overview already prefetched the main query of each
	 * category it counts; this adds the featured ones and the rest. */
	gs_category_page_prefetch (GS_CATEGORY_PAGE (shell->pages[GS_SHELL_MODE_CATEGORY]));

	/* Switch only when still on the loading page, otherwise the page
	   could be changed from the command line or such, which would mean
	   hiding the chosen page. */
	if (gs_shell_get_mode (shell) == GS_SHELL_MODE_LOADING)
		gs_shell_change_mode (shell, GS_SHELL_MODE_OVERVIEW, NULL, TRUE);

	return G_SOURCE_REMOVE;
}

static void
overview_page_refresh_done (GsOverviewPage *overview_page, gpointer data)
{
	GsShell *shell = data;

	g_clear_signal_handler (&shell->overview_page_refreshed_id, overview_page);

	/* schedule to change the mode in an idle callback, since it can take a
	 * while and this callback handler is typically called at the end of a
	 * long main context iteration already */
	g_idle_add (change_mode_idle, shell);
}

static void
initial_refresh_done (GsLoadingPage *loading_page, gpointer data)
{
	GsShell *shell = data;
	gboolean been_overview;

	g_signal_handlers_disconnect_by_func (loading_page, initial_refresh_done, data);

	been_overview = gs_shell_get_mode (shell) == GS_SHELL_MODE_OVERVIEW;

	g_signal_emit (shell, signals[SIGNAL_LOADED], 0);

	/* if the "loaded" signal handler didn't change the mode, kick off async
	 * overview page refresh, and switch to the page once done */
	if (gs_shell_get_mode (shell) == GS_SHELL_MODE_LOADING || been_overview) {
		shell->overview_page_refreshed_id =
			g_signal_connect (shell->pages[GS_SHELL_MODE_OVERVIEW], "refreshed",
				          G_CALLBACK (overview_page_refresh_done), shell);
		gs_overview_page_load (GS_OVERVIEW_PAGE (shell->pages[GS_SHELL_MODE_OVERVIEW]));
	}
}

static gboolean
window_keypress_handler (GtkEventControllerKey *key_controller,
                         guint                  keyval,
                         guint                  keycode,
                         GdkModifierType        state,
                         GsShell               *shell)
{
	GdkModifierType modifiers = state & GDK_MODIFIER_MASK;

	/* the screenshot viewer is over the search bar */
	if (shell->screenshot_viewer != NULL)
		return GDK_EVENT_PROPAGATE;

	/* handle ctrl+f shortcut */
	if ((modifiers == GDK_CONTROL_MASK && keyval == GDK_KEY_f) ||
	    (modifiers == (GDK_CONTROL_MASK | GDK_LOCK_MASK) && keyval == GDK_KEY_F)) {
		if (!gtk_search_bar_get_search_mode (GTK_SEARCH_BAR (shell->search_bar))) {
			GsShellMode mode = gs_shell_get_mode (shell);

			gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (shell->search_bar), TRUE);
			gtk_widget_grab_focus (shell->entry_search);

			/* If the mode doesn't have a search button,
			 * switch to the search page right away,
			 * otherwise we would show the search bar
			 * without a button to toggle it. */
			switch (mode) {
			case GS_SHELL_MODE_OVERVIEW:
			case GS_SHELL_MODE_INSTALLED:
			case GS_SHELL_MODE_SEARCH:
				break;
			default:
				gs_shell_show_search (shell, "");
				break;
			}
		} else {
			gtk_widget_grab_focus (shell->entry_search);
		}
		return GDK_EVENT_STOP;
	}

	return GDK_EVENT_PROPAGATE;
}

static void
search_changed_handler (GObject *entry, GsShell *shell)
{
	g_autofree gchar *text = NULL;

	text = g_strdup (gtk_editable_get_text (GTK_EDITABLE (entry)));
	if (strlen (text) >= 2) {
		if (gs_shell_get_mode (shell) != GS_SHELL_MODE_SEARCH) {
			save_back_entry (shell);
			gs_shell_change_mode (shell, GS_SHELL_MODE_SEARCH,
					      (gpointer) text, TRUE);
		} else {
			gs_search_page_set_text (GS_SEARCH_PAGE (shell->pages[GS_SHELL_MODE_SEARCH]), text);
			gs_page_switch_to (shell->pages[GS_SHELL_MODE_SEARCH]);
		}
	}
}

static void
search_bar_search_mode_enabled_changed_cb (GtkSearchBar *search_bar,
					   GParamSpec *pspec,
					   GsShell *shell)
{
	/* go back when exiting the search view */
	if (gs_shell_get_mode (shell) == GS_SHELL_MODE_SEARCH &&
	    !gtk_search_bar_get_search_mode (search_bar))
		gs_shell_go_back (shell);
}

static void
go_back (GsShell *shell)
{
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	if (adw_leaflet_get_adjacent_child (shell->details_leaflet,
					    ADW_NAVIGATION_DIRECTION_BACK)) {
		gtk_widget_activate (shell->button_back2);
	} else {
		gtk_widget_activate (shell->button_back);
	}
G_GNUC_END_IGNORE_DEPRECATIONS
}

static gboolean
window_key_pressed_cb (GtkEventControllerKey *key_controller,
                       guint                  keyval,
                       guint                  keycode,
                       GdkModifierType        state,
                       GsShell               *shell)
{
	gboolean is_rtl = gtk_widget_get_direction (shell->button_back) == GTK_TEXT_DIR_RTL;
	gboolean is_alt = (state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_ALT_MASK)) == GDK_ALT_MASK;

	if ((!is_rtl && is_alt && keyval == GDK_KEY_Left) ||
	    (is_rtl && is_alt && keyval == GDK_KEY_Right) ||
	    keyval == GDK_KEY_Back) {
		go_back (shell);
		return GDK_EVENT_STOP;
	}

	return GDK_EVENT_PROPAGATE;
}

static void
window_button_pressed_cb (GtkGestureClick *click_gesture,
                          gint             n_press,
                          gdouble          x,
                          gdouble          y,
                          GsShell         *shell)
{
	go_back (shell);

	gtk_gesture_set_state (GTK_GESTURE (click_gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static gboolean
main_window_closed_cb (GtkWidget *dialog, gpointer user_data)
{
	GsShell *shell = user_data;

	// cancel any pending window state save, and save the state immediately
	g_clear_handle_id (&shell->save_window_state_id, g_source_remove);
	gs_shell_save_window_state (shell);

	/* hide any notifications */
	g_application_withdraw_notification (g_application_get_default (),
					     "installed");
	g_application_withdraw_notification (g_application_get_default (),
					     "install-resources");

	/* release our hold on the download scheduler */
#ifdef HAVE_MOGWAI
	if (shell->scheduler != NULL) {
		if (shell->scheduler_invalidated_handler > 0)
			g_signal_handler_disconnect (shell->scheduler,
						     shell->scheduler_invalidated_handler);
		shell->scheduler_invalidated_handler = 0;

		if (shell->scheduler_held)
			mwsc_scheduler_release_async (shell->scheduler,
						      NULL,
						      scheduler_release_cb,
						      g_object_ref (shell));
		else
			g_clear_object (&shell->scheduler);
	}
#endif  /* HAVE_MOGWAI */

	gs_shell_clean_back_entry_stack (shell);
	gtk_widget_set_visible (dialog, FALSE);

	return TRUE;
}

static void
gs_shell_main_window_mapped_cb (GtkWidget *widget, GsShell *shell)
{
	gs_plugin_loader_set_scale (shell->plugin_loader,
				    (guint) gtk_widget_get_scale_factor (widget));

	/* the store dropped the prefetched categories when the window was
	 * closed (GS_MSG_SHOWN); the first map prefetches from
	 * change_mode_idle() instead, once the categories are loaded */
	if (gs_shell_get_mode (shell) != GS_SHELL_MODE_LOADING)
		gs_category_page_prefetch (GS_CATEGORY_PAGE (shell->pages[GS_SHELL_MODE_CATEGORY]));

	/* Set up the updates bar. Do this here rather than in gs_shell_setup()
	 * since we only want to hold the scheduler open while the gnome-software
	 * main window is visible, and not while we’re running in the background. */
#ifdef HAVE_MOGWAI
	if (shell->scheduler == NULL)
		mwsc_scheduler_new_async (shell->cancellable,
					  (GAsyncReadyCallback) scheduler_ready_cb,
					  g_object_ref (shell));
#else
	gs_shell_refresh_auto_updates_ui (shell);
#endif  /* HAVE_MOGWAI */
}

/* Whether the compositor suspended the window: one the user cannot see,
 * as on another workspace or minimized, gets no frames, so its frame clock
 * stops and a tick callback does not run until it is shown again. */
static gboolean
gs_shell_is_suspended (GsShell *shell)
{
	GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (shell));

	return surface != NULL && GDK_IS_TOPLEVEL (surface) &&
	       (gdk_toplevel_get_state (GDK_TOPLEVEL (surface)) & GDK_TOPLEVEL_STATE_SUSPENDED) != 0;
}

/* A tick the store asked for before the window was suspended would only
 * run once it is shown again: flush now instead (gs_shell_store_schedule_cb()). */
static void
gs_shell_toplevel_state_notify_cb (GdkSurface *surface,
				   GParamSpec *pspec,
				   GsShell    *shell)
{
	if (shell->store_tick_id == 0 || !gs_shell_is_suspended (shell))
		return;

	gtk_widget_remove_tick_callback (GTK_WIDGET (shell), shell->store_tick_id);
	shell->store_tick_id = 0;
	gs_store_flush (gs_plugin_loader_get_store (shell->plugin_loader));
}

static void
gs_shell_main_window_realized_cb (GtkWidget *widget, GsShell *shell)
{
	GdkRectangle geometry;
	GdkSurface *surface;
	GdkDisplay *display;
	GdkMonitor *monitor;
	gboolean state_restored;

	state_restored = gs_shell_restore_window_state (shell);

	display = gtk_widget_get_display (GTK_WIDGET (shell));
	surface = gtk_native_get_surface (GTK_NATIVE (shell));

	if (GDK_IS_TOPLEVEL (surface))
		g_signal_connect_object (surface, "notify::state",
					 G_CALLBACK (gs_shell_toplevel_state_notify_cb),
					 shell, G_CONNECT_DEFAULT);
	monitor = gdk_display_get_monitor_at_surface (display, surface);

	/* adapt the window for low and medium resolution screens */
	if (!state_restored && monitor != NULL) {
		gdk_monitor_get_geometry (monitor, &geometry);
		if (geometry.width < 800 || geometry.height < 600) {
		} else if (geometry.width < 1366 || geometry.height < 768) {
			gtk_window_set_default_size (GTK_WINDOW (shell), 1050, 600);
		}
	}
}

static gboolean
gs_shell_has_disk_examination_app (void)
{
	g_autofree gchar *baobab = g_find_program_in_path ("baobab");
	return (baobab != NULL);
}

static void
gs_shell_show_event_app_notify (GsShell *shell,
				const gchar *title,
				GsToastButton button,
				const gchar *details_text,
				const gchar *details_message)
{
	g_autoptr(AdwToast) toast = NULL;

	GS_UI_TRACE_EVENT ("toast", title);
	toast = gs_toast_new (title, button, details_message, details_text);

	if (details_text != NULL)
		button = GS_TOAST_BUTTON_NONE;

	g_signal_connect_object (toast, "dismissed",
				 G_CALLBACK (gs_shell_plugin_event_dismissed_cb), shell, G_CONNECT_SWAPPED);

	switch (button) {
	case GS_TOAST_BUTTON_NO_SPACE:
		if (gs_shell_has_disk_examination_app ()) {
			g_signal_connect_object (toast, "button-clicked",
						 G_CALLBACK (gs_shell_plugin_events_no_space_cb), shell, G_CONNECT_SWAPPED);
		}
		break;
	case GS_TOAST_BUTTON_RESTART_REQUIRED:
		g_signal_connect_object (toast, "button-clicked",
					 G_CALLBACK (gs_shell_plugin_events_restart_required_cb), shell, G_CONNECT_SWAPPED);
		break;
	case GS_TOAST_BUTTON_DETAILS_URI:
		g_signal_connect_object (toast, "button-clicked",
					 G_CALLBACK (gs_shell_plugin_events_details_uri_cb), shell, G_CONNECT_SWAPPED);
		break;
	default:
		g_warn_if_reached ();
	/* fall-through */
	case GS_TOAST_BUTTON_NONE:
	case GS_TOAST_BUTTON_LAST:
		if (details_text != NULL) {
			g_signal_connect_object (toast, "button-clicked",
						 G_CALLBACK (gs_shell_plugin_events_details_text_cb), shell, G_CONNECT_SWAPPED);
		}
		break;
	}

	adw_toast_overlay_add_toast (ADW_TOAST_OVERLAY (shell->toast_overlay), g_steal_pointer (&toast));
}

void
gs_shell_show_notification (GsShell *shell, const gchar *title)
{
	gs_shell_show_event_app_notify (shell, title, GS_TOAST_BUTTON_NONE, NULL, NULL);
}

void
gs_shell_show_toast (GsShell *shell, AdwToast *toast)
{
	adw_toast_overlay_add_toast (ADW_TOAST_OVERLAY (shell->toast_overlay), toast);
}

static gchar *
gs_shell_get_title_from_origin (GsApp *app)
{
	/* get a title, falling back */
	if (gs_app_get_origin_hostname (app) != NULL) {
		/* TRANSLATORS: this is part of the in-app notification,
		 * where the %s is the truncated hostname, e.g.
		 * 'alt.fedoraproject.org' */
		return g_strdup_printf (_("“%s”"), gs_app_get_origin_hostname (app));
	}
	if (gs_app_get_origin (app) != NULL) {
		/* TRANSLATORS: this is part of the in-app notification,
		 * where the %s is the origin id, e.g. 'fedora' */
		return g_strdup_printf (_("“%s”"), gs_app_get_origin (app));
	}
	return g_strdup_printf ("“%s”", gs_app_get_id (app));
}

/* return a name for the app, using quotes if the name is more than one word */
static gchar *
gs_shell_get_title_from_app (GsApp *app)
{
	const gchar *tmp = gs_app_get_name (app);
	if (tmp != NULL) {
		if (g_strstr_len (tmp, -1, " ") != NULL) {
			/* TRANSLATORS: this is part of the in-app notification,
			 * where the %s is a multi-word localised app name
			 * e.g. 'Getting things GNOME!" */
			return g_strdup_printf (_("“%s”"), tmp);
		}
		return g_strdup (tmp);
	}
	return g_strdup_printf (_("“%s”"), gs_app_get_id (app));
}

/* returns whether the `out_details_text` is a URI */
static gboolean
gs_shell_handle_events_more_info (GsShell *self,
				  GsApp *origin,
				  const gchar *suggested_details_text,
				  const gchar *suggested_details_message,
				  const gchar **out_details_text,
				  const gchar **out_details_message)
{
	const gchar *uri;

	/* Prefer detailed error message against origin's help URL */
	if (suggested_details_text != NULL && *suggested_details_text != '\0') {
		if (out_details_message != NULL)
			*out_details_message = suggested_details_message;
		*out_details_text = suggested_details_text;
		return FALSE;
	}

	if (origin == NULL)
		return FALSE;

	uri = gs_app_get_url (origin, AS_URL_KIND_HELP);
	if (uri != NULL) {
		*out_details_text = uri;
		return TRUE;
	}

	return FALSE;
}

static gboolean
gs_shell_show_event_refresh (GsShell *shell, GsPluginEvent *event)
{
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *details_text = NULL;
	const gchar *details_message = NULL;
	const gchar *suggested_details_text = NULL;
	g_autofree gchar *suggested_details_message = NULL;
	g_autofree gchar *str_origin = NULL;
	GsPluginJob *job = gs_plugin_event_get_job (event);

	/* ignore any errors from background downloads */
	if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
		return TRUE;

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_DOWNLOAD_FAILED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to download updates");
		if (origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			if (gs_app_get_bundle_kind (origin) == AS_BUNDLE_KIND_CABINET) {
				/* TRANSLATORS: failure text for the in-app notification */
				toast_text = _("Unable to download firmware updates");
				/* TRANSLATORS: failure text for the in-app notification,
				 * where the %s is the source (e.g. "alt.fedoraproject.org") */
				suggested_details_message = g_strdup_printf (_("Unable to download firmware updates from %s"),
									     str_origin);
			} else {
				/* TRANSLATORS: failure text for the in-app notification,
				 * where the %s is the source (e.g. "alt.fedoraproject.org") */
				suggested_details_message = g_strdup_printf (_("Unable to download updates from %s"),
									     str_origin);
			}
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_NETWORK)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: internet access required");
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: not enough disk space");
		if (origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the source (e.g. "alt.fedoraproject.org") */
			suggested_details_message = g_strdup_printf (_("Unable to download updates from %s: not enough disk space"),
								     str_origin);
		}
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: authentication required");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_INVALID)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: invalid authentication");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: permission required");
		suggested_details_message = g_strdup (_("Unable to download updates: you do not have permission to install software"));
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		if (GS_IS_PLUGIN_JOB_UPDATE_APPS (job) &&
		    !(gs_plugin_job_update_apps_get_flags (GS_PLUGIN_JOB_UPDATE_APPS (job)) & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_DOWNLOAD)) {
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Unable to download updates");
		} else {
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Unable to get list of updates");
		}
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, suggested_details_message, &details_text, &details_message))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, details_message);
	return TRUE;
}

static gboolean
gs_shell_show_event_install (GsShell *shell, GsPluginEvent *event)
{
	GsApp *app = gs_plugin_event_get_app (event);
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *details_text = NULL;
	const gchar *details_message = NULL;
	const gchar *suggested_details_text = NULL;
	g_autofree gchar *suggested_details_message = NULL;
	g_autofree gchar *tmp_toast_text = NULL;
	g_autofree gchar *str_app = NULL;
	g_autofree gchar *str_origin = NULL;

	str_app = gs_shell_get_title_from_app (app);

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_DOWNLOAD_FAILED)) {
		toast_text = _("Unable to install: download failed");
		if (origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the first %s is the app name (e.g. "GIMP") and
			 * the second %s is the origin, e.g. "Fedora Project [fedoraproject.org]"  */
			suggested_details_message = g_strdup_printf (_("Unable to install %s: failed download from %s"),
								     str_app, str_origin);
		} else {
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to install %s: download failed"),
								     str_app);
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
		if (origin != NULL) {
			toast_text = _("Unable to install: missing runtime");
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the first %s is the app name (e.g. "GIMP")
			 * and the second %s is the name of the runtime, e.g.
			 * "GNOME SDK [flatpak.gnome.org]" */
			suggested_details_message = g_strdup_printf (_("Unable to install %s: runtime %s unavailable"),
								     str_app, str_origin);
		} else {
			tmp_toast_text = g_strdup_printf (_("Unable to install %s"), str_app);
			toast_text = tmp_toast_text;
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_NETWORK)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text  = _("Unable to install: internet access required");
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to install: invalid app format");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		toast_text = _("Unable to install: not enough disk space");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to install %s: not enough disk space"),
							     str_app);
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_REQUIRED)) {
		toast_text = _("Unable to install: authentication required");
		/* TRANSLATORS: failure text for the in-app notification */
		suggested_details_message = g_strdup_printf (_("Unable to install %s: authentication required"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_INVALID)) {
		toast_text = _("Unable to install: invalid authentication");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to install %s: invalid authentication"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		toast_text = _("Unable to install: permission required");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to install %s: permission required"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AC_POWER_REQUIRED)) {
		toast_text = _("Unable to install: device must be plugged in");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "Dell XPS 13") */
		suggested_details_message = g_strdup_printf (_("Unable to install %s: device must be plugged in"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_BATTERY_LEVEL_TOO_LOW)) {
		toast_text = _("Unable to install: low battery");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "Dell XPS 13") */
		suggested_details_message = g_strdup_printf (_("Unable to install %s: low battery"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		tmp_toast_text = g_strdup_printf (_("Unable to install %s"), str_app);
		toast_text = tmp_toast_text;
		suggested_details_message = g_strdup_printf (_("Unable to install %s"), str_app);
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, suggested_details_message, &details_text, &details_message))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, details_message);
	return TRUE;
}

static gboolean
gs_shell_show_event_update (GsShell *shell, GsPluginEvent *event)
{
	GsApp *app = gs_plugin_event_get_app (event);
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *details_text = NULL;
	const gchar *details_message = NULL;
	const gchar *suggested_details_text = NULL;
	g_autofree gchar *suggested_details_message = NULL;
	g_autofree gchar *tmp_toast_text = NULL;
	g_autofree gchar *str_app = NULL;
	g_autofree gchar *str_origin = NULL;

	/* ignore any errors from background downloads */
	if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
		return TRUE;

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_DOWNLOAD_FAILED)) {
		if (app != NULL && origin != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the first %s is the app name (e.g. "GIMP") and
			 * the second %s is the origin, e.g. "Fedora" or
			 * "Fedora Project [fedoraproject.org]" */
			suggested_details_message = g_strdup_printf (_("Unable to update %s from %s: download failed"),
								     str_app, str_origin);
		} else if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: download failed"),
								     str_app);
		} else if (origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the origin, e.g. "Fedora" or
			 * "Fedora Project [fedoraproject.org]" */
			suggested_details_message = g_strdup_printf (_("Unable to install updates from %s: download failed"),
								     str_origin);
		}
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: download failed");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_NETWORK)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: internet access required");
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: not enough disk space");
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: not enough disk space"),
								     str_app);
		}
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: authentication required");
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: authentication required"),
								     str_app);
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_INVALID)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: invalid authentication");
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: invalid authentication"),
								     str_app);
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: permission required");
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: permission required"),
								     str_app);
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AC_POWER_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: device must be plugged in");
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "Dell XPS 13") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: device must be plugged in"),
								     str_app);
		}
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_BATTERY_LEVEL_TOO_LOW)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to update: low battery");
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "Dell XPS 13") */
			suggested_details_message = g_strdup_printf (_("Unable to update %s: low battery"),
								     str_app);
		}
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		if (app != NULL) {
			str_app = gs_shell_get_title_from_app (app);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			tmp_toast_text = g_strdup_printf (_("Unable to update %s"), str_app);
			toast_text = tmp_toast_text;
		} else {
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Unable to update");
		}
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, suggested_details_message, &details_text, &details_message))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, details_message);
	return TRUE;
}

static gboolean
gs_shell_show_event_upgrade (GsShell *shell, GsPluginEvent *event)
{
	GsApp *app = gs_plugin_event_get_app (event);
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *details_text = NULL;
	const gchar *details_message = NULL;
	const gchar *suggested_details_text = NULL;
	g_autofree gchar *suggested_details_message = NULL;
	g_autofree gchar *str_app = NULL;
	g_autofree gchar *str_origin = NULL;

	str_app = g_strdup_printf ("%s %s", gs_app_get_name (app), gs_app_get_version (app));

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_DOWNLOAD_FAILED)) {
		if (origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Unable to upgrade");
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the first %s is the distro name (e.g. "Fedora 25") and
			 * the second %s is the origin, e.g. "Fedora Project [fedoraproject.org]" */
			suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s from %s"),
								     str_app, str_origin);
		} else {
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Unable to upgrade: download failed");
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the %s is the app name (e.g. "GIMP") */
			suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: download failed"),
								     str_app);
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_NETWORK)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: internet access required");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: internet access required"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: not enough disk space");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: not enough disk space"),
							     str_app);
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: authentication required");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: authentication required"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_INVALID)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: invalid authentication");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: invalid authentication"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: permission required");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: permission required"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AC_POWER_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: device must be plugged in");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: device must be plugged in"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_BATTERY_LEVEL_TOO_LOW)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade: low battery");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s: low battery"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to upgrade");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the distro name (e.g. "Fedora 25") */
		suggested_details_message = g_strdup_printf (_("Unable to upgrade to %s"), str_app);
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, suggested_details_message, &details_text, &details_message))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, details_message);
	return TRUE;
}

static gboolean
gs_shell_show_event_remove (GsShell *shell, GsPluginEvent *event)
{
	GsApp *app = gs_plugin_event_get_app (event);
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *details_text = NULL;
	const gchar *details_message = NULL;
	const gchar *suggested_details_text = NULL;
	g_autofree gchar *suggested_details_message = NULL;
	g_autofree gchar *tmp_toast_text = NULL;
	g_autofree gchar *str_app = NULL;

	str_app = gs_shell_get_title_from_app (app);

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to uninstall: authentication required");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to uninstall %s: authentication required"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AUTH_INVALID)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to uninstall: invalid authentication");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to uninstall %s: invalid authentication"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to uninstall: permission required");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to uninstall %s: permission required"),
							     str_app);
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AC_POWER_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to uninstall: device must be plugged in");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to uninstall %s: device must be plugged in"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_BATTERY_LEVEL_TOO_LOW)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to uninstall: low battery");
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		suggested_details_message = g_strdup_printf (_("Unable to uninstall %s: low battery"),
							     str_app);
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* non-interactive generic */
		if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
			return TRUE;
		/* TRANSLATORS: failure text for the in-app notification,
		 * where the %s is the app name (e.g. "GIMP") */
		tmp_toast_text = g_strdup_printf (_("Unable to uninstall %s"), str_app);
		toast_text = tmp_toast_text;
		suggested_details_message = g_strdup (toast_text);
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, suggested_details_message, &details_text, &details_message))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, details_message);
	return TRUE;
}

static gboolean
gs_shell_show_event_launch (GsShell *shell, GsPluginEvent *event)
{
	GsApp *app = gs_plugin_event_get_app (event);
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *details_text = NULL;
	const gchar *details_message = NULL;
	const gchar *suggested_details_text = NULL;
	g_autofree gchar *suggested_details_message = NULL;
	g_autofree gchar *tmp_toast_text = NULL;
	g_autofree gchar *str_app = NULL;
	g_autofree gchar *str_origin = NULL;

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
		if (app != NULL)
			str_app = gs_shell_get_title_from_app (app);
		if (str_app != NULL) {
			/* TRANSLATORS: failure text for the in-app notification, where the '%s' is
			   replaced with the app name (e.g. "GIMP") */
			tmp_toast_text = g_strdup_printf (_("Unable to launch %s"),
							  str_app);
			toast_text = tmp_toast_text;
		} else {
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Sorry, something went wrong");
		}
		if (str_app != NULL && origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * where the first %s is the app name (e.g. "GIMP")
			 * and the second %s is the name of the runtime, e.g.
			 * "GNOME SDK [flatpak.gnome.org]" */
			suggested_details_message = g_strdup_printf (_("Unable to launch %s: %s is not installed"),
								     str_app, str_origin);
		} else {
			/* non-interactive generic */
			if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
				return FALSE;
		}
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Not enough disk space for operation");
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* non-interactive generic */
		if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
			return TRUE;
		/* TRANSLATORS: we failed to get a proper error code */
		toast_text = _("Sorry, something went wrong");
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, suggested_details_message, &details_text, &details_message))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, details_message);
	return TRUE;
}

static gboolean
gs_shell_show_event_file_to_app (GsShell *shell, GsPluginEvent *event)
{
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *suggested_details_text = NULL;
	const gchar *details_text = NULL;

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to install: file type not supported");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to install: authentication failed");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Not enough disk space for operation");
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* non-interactive generic */
		if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
			return TRUE;
		/* TRANSLATORS: we failed to get a proper error code */
		toast_text = _("Sorry, something went wrong");
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, NULL, suggested_details_text, NULL, &details_text, NULL))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, NULL);
	return TRUE;
}

static gboolean
gs_shell_show_event_url_to_app (GsShell *shell, GsPluginEvent *event)
{
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *suggested_details_text = NULL;
	const gchar *details_text = NULL;

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to install");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Unable to install: authentication failed");
		suggested_details_text = error->message;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Not enough disk space for operation");
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* non-interactive generic */
		if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
			return TRUE;
		/* TRANSLATORS: we failed to get a proper error code */
		toast_text = _("Sorry, something went wrong");
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, NULL, suggested_details_text, NULL, &details_text, NULL))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, NULL);
	return TRUE;
}

static gboolean
gs_shell_show_event_fallback (GsShell *shell, GsPluginEvent *event)
{
	GsApp *origin = gs_plugin_event_get_origin (event);
	GsToastButton button = GS_TOAST_BUTTON_NONE;
	const GError *error = gs_plugin_event_get_error (event);
	const gchar *toast_text = NULL;
	const gchar *suggested_details_text = NULL;
	const gchar *details_text = NULL;
	g_autofree gchar *tmp_toast_text = NULL;
	g_autofree gchar *str_origin = NULL;

	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_DOWNLOAD_FAILED)) {
		if (origin != NULL) {
			str_origin = gs_shell_get_title_from_origin (origin);
			/* TRANSLATORS: failure text for the in-app notification,
			 * the %s is the origin, e.g. "Fedora" or
			 * "Fedora Project [fedoraproject.org]" */
			tmp_toast_text = g_strdup_printf (_("Unable to contact %s"),
							  str_origin);
			toast_text = tmp_toast_text;
			suggested_details_text = error->message;
		} else {
			/* TRANSLATORS: failure text for the in-app notification */
			toast_text = _("Download failed");
			suggested_details_text = error->message;
		}
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SPACE)) {
		/* TRANSLATORS: failure text for the in-app notification */
		toast_text = _("Not enough disk space for operation");
		button = GS_TOAST_BUTTON_NO_SPACE;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_RESTART_REQUIRED)) {
		/* TRANSLATORS: failure text for the in-app notification, where the 'Software' means this app, aka 'GNOME Software'. */
		toast_text = _("Restart Software to use new plugins");
		button = GS_TOAST_BUTTON_RESTART_REQUIRED;
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_AC_POWER_REQUIRED)) {
		/* TRANSLATORS: need to be connected to the AC power */
		toast_text = _("Device needs to be plugged in");
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_BATTERY_LEVEL_TOO_LOW)) {
		/* TRANSLATORS: not enough juice to do this safely */
		toast_text = _("Battery level is too low");
	} else if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		   g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		/* Do nothing. */
	} else {
		/* non-interactive generic */
		if (!gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE))
			return TRUE;
		/* TRANSLATORS: we failed to get a proper error code */
		toast_text = _("Sorry, something went wrong");
		suggested_details_text = error->message;
	}

	if (toast_text == NULL)
		return FALSE;

	if (gs_shell_handle_events_more_info (shell, origin, suggested_details_text, NULL, &details_text, NULL))
		button = GS_TOAST_BUTTON_DETAILS_URI;

	/* show in-app notification */
	gs_shell_show_event_app_notify (shell, toast_text, button, details_text, NULL);
	return TRUE;
}

static gboolean
gs_shell_show_event (GsShell *shell, GsPluginEvent *event)
{
	const GError *error;
	GsPluginJob *job;

	/* get error */
	error = gs_plugin_event_get_error (event);

	/* name and shame the plugin */
	if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_TIMED_OUT)) {
		gs_shell_show_event_app_notify (shell, error->message,
						GS_TOAST_BUTTON_NONE, NULL, NULL);
		return TRUE;
	}

	job = gs_plugin_event_get_job (event);
	if (GS_IS_PLUGIN_JOB_REFRESH_METADATA (job))
		return gs_shell_show_event_refresh (shell, event);
	else if (GS_IS_PLUGIN_JOB_UPDATE_APPS (job) &&
		 !(gs_plugin_job_update_apps_get_flags (GS_PLUGIN_JOB_UPDATE_APPS (job)) & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_DOWNLOAD))
		return gs_shell_show_event_refresh (shell, event);
	else if (GS_IS_PLUGIN_JOB_UPDATE_APPS (job) &&
		 !(gs_plugin_job_update_apps_get_flags (GS_PLUGIN_JOB_UPDATE_APPS (job)) & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_APPLY))
		return gs_shell_show_event_update (shell, event);
	else if (GS_IS_PLUGIN_JOB_INSTALL_APPS (job))
		return gs_shell_show_event_install (shell, event);
	else if (GS_IS_PLUGIN_JOB_UNINSTALL_APPS (job))
		return gs_shell_show_event_remove (shell, event);
	else if (GS_IS_PLUGIN_JOB_DOWNLOAD_UPGRADE (job))
		return gs_shell_show_event_upgrade (shell, event);
	else if (GS_IS_PLUGIN_JOB_MANAGE_REPOSITORY (job)) {
		GsPluginManageRepositoryFlags repo_flags = gs_plugin_job_manage_repository_get_flags (GS_PLUGIN_JOB_MANAGE_REPOSITORY (job));

		if (repo_flags & (GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_INSTALL |
				  GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_ENABLE))
			return gs_shell_show_event_install (shell, event);
		else if (repo_flags & (GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_REMOVE |
				       GS_PLUGIN_MANAGE_REPOSITORY_FLAGS_DISABLE))
			return gs_shell_show_event_remove (shell, event);
	} else if (GS_IS_PLUGIN_JOB_LAUNCH (job))
		return gs_shell_show_event_launch (shell, event);
	else if (GS_IS_PLUGIN_JOB_FILE_TO_APP (job))
		return gs_shell_show_event_file_to_app (shell, event);
	else if (GS_IS_PLUGIN_JOB_URL_TO_APP (job))
		return gs_shell_show_event_url_to_app (shell, event);

	/* capture some warnings every time */
	return gs_shell_show_event_fallback (shell, event);
}

static void
gs_shell_rescan_events (GsShell *shell)
{
	g_autoptr(GsPluginEvent) event = NULL;

	/* find the first active event and show it */
	event = gs_plugin_loader_get_event_default (shell->plugin_loader);
	if (event != NULL) {
		GsPluginJob *job = gs_plugin_event_get_job (event);
		const GError *error = gs_plugin_event_get_error (event);

		if (!g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) &&
		    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			if (error->domain == GS_PLUGIN_ERROR) {
				g_debug ("%sinteractive job '%s' failed with error '%s': %s",
					 gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE) ? "" : "non-",
					 (job != NULL) ? G_OBJECT_TYPE_NAME (job) : "(unknown)",
					 gs_plugin_error_to_string (error->code),
					 error->message);
			} else {
				g_debug ("%sinteractive job '%s' failed with error '%s::%d': %s",
					 gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE) ? "" : "non-",
					 (job != NULL) ? G_OBJECT_TYPE_NAME (job) : "(unknown)",
					 g_quark_to_string (error->domain),
					 error->code,
					 error->message);
			}
		}
		if (!gs_shell_show_event (shell, event)) {
			if (!g_error_matches (error,
					      GS_PLUGIN_ERROR,
					      GS_PLUGIN_ERROR_CANCELLED) &&
			    !g_error_matches (error,
					      G_IO_ERROR,
					      G_IO_ERROR_CANCELLED)) {
				g_autofree gchar *msg = NULL;
				g_autofree gchar *error_ident = NULL;
				if (error->domain == GS_PLUGIN_ERROR) {
					error_ident = g_strdup (gs_plugin_error_to_string (error->code));
				} else {
					error_ident = g_strdup_printf ("%s::%d",
									g_quark_to_string (error->domain),
									error->code);
				}
				msg = g_strdup_printf ("not handling %sinteractive error '%s' for job '%s': %s",
						       gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE) ? "" : "non-",
						       error_ident,
						       (job != NULL) ? G_OBJECT_TYPE_NAME (job) : "(unknown)",
						       error->message);
				if (g_strcmp0 (BUILD_TYPE, "debug") == 0)
					g_warning ("%s", msg);
				else
					g_debug ("%s", msg);
			}
			gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INVALID);
			return;
		}
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_VISIBLE);
		return;
	}
}

static void
gs_shell_events_notify_cb (GsPluginLoader *plugin_loader,
			   GParamSpec *pspec,
			   GsShell *shell)
{
	gs_shell_rescan_events (shell);
}

static void
gs_shell_setup_pages (GsShell *shell)
{
	for (gsize i = 0; i < G_N_ELEMENTS (shell->pages); i++) {
		g_autoptr(GError) error = NULL;
		GsPage *page = shell->pages[i];
		if (page != NULL &&
		    !gs_page_setup (page, shell,
				    shell->plugin_loader,
				    shell->cancellable,
				    &error)) {
			g_warning ("Failed to setup panel: %s", error->message);
		}
	}
}

static void
updates_page_notify_counter_cb (GObject    *obj,
                                GParamSpec *pspec,
                                gpointer    user_data)
{
	GsPage *page = GS_PAGE (obj);
	GsShell *shell = GS_SHELL (user_data);
	AdwViewStackPage *stack_page;
	gboolean needs_attention;

	/* Update the needs-attention child property of the page in the
	 * AdwViewStack. There’s no need to account for whether it’s the currently
	 * visible page, as the CSS rules do that for us. This can’t be a simple
	 * property binding, though, as it’s a binding between an object
	 * property and a child property. */
	needs_attention = (gs_page_get_counter (page) > 0);

	stack_page = adw_view_stack_get_page (shell->stack_main, GTK_WIDGET (page));
	adw_view_stack_page_set_needs_attention (stack_page, needs_attention);
}

static void
category_page_app_clicked_cb (GsCategoryPage *page,
                              const gchar    *key,
                              gpointer        user_data)
{
	GsShell *shell = GS_SHELL (user_data);

	gs_shell_show_key (shell, key);
}

static void
details_page_app_clicked_cb (GsDetailsPage *page,
			     const gchar   *key,
			     gpointer       user_data)
{
	GsShell *shell = GS_SHELL (user_data);

	gs_shell_show_key (shell, key);
}

/**
 * gs_shell_is_running:
 * @self: a #GsShell
 *
 * Check whether the @self has been already set up, which roughly means
 * the gs_shell_setup() has been called.
 *
 * Returns: whether the @self has been already set up
 *
 * Since: 48
 **/
gboolean
gs_shell_is_running (GsShell *self)
{
	return self->plugin_loader != NULL;
}

/* The store's commits are tied to the frame clock (ARCHITECTURE.md, 6.4):
 * the tick runs in the update phase, before layout and paint, so everything
 * reduced in a frame is drawn in it. Without a mapped window, or while the
 * loading page is shown, on which nothing reads the store, the store
 * flushes at once: at startup the loads a commit asks for so start without
 * waiting for a frame each. So does it while the compositor suspends the
 * window, which then gets no frames: the store has to go on, as the loads,
 * the queued operations and the notifications wait for its commits. */
static gboolean
gs_shell_store_tick_cb (GtkWidget     *widget,
			GdkFrameClock *frame_clock,
			gpointer       user_data)
{
	GsShell *shell = GS_SHELL (widget);

	shell->store_tick_id = 0;
	gs_store_flush (gs_plugin_loader_get_store (shell->plugin_loader));
	return G_SOURCE_REMOVE;
}

static void
gs_shell_store_schedule_cb (GsStore  *store,
			    gpointer  user_data)
{
	GsShell *shell = GS_SHELL (user_data);

	if (!gtk_widget_get_mapped (GTK_WIDGET (shell)) ||
	    gs_shell_get_mode (shell) == GS_SHELL_MODE_LOADING ||
	    gs_shell_is_suspended (shell)) {
		gs_store_flush (store);
		return;
	}
	if (shell->store_tick_id != 0)
		return;
	shell->store_tick_id = gtk_widget_add_tick_callback (GTK_WIDGET (shell), gs_shell_store_tick_cb, NULL, NULL);
}

void
gs_shell_setup (GsShell *shell, GsPluginLoader *plugin_loader, GCancellable *cancellable)
{
	GsOdrsProvider *odrs_provider;

	g_return_if_fail (GS_IS_SHELL (shell));

	shell->plugin_loader = g_object_ref (plugin_loader);
	gs_store_set_scheduler (gs_plugin_loader_get_store (plugin_loader),
				gs_shell_store_schedule_cb, shell, NULL);
	g_signal_connect_object (shell->plugin_loader, "notify::events",
				 G_CALLBACK (gs_shell_events_notify_cb),
				 shell, 0);
	g_signal_connect_object (shell->plugin_loader, "notify::network-metered",
				 G_CALLBACK (gs_shell_network_metered_notify_cb),
				 shell, 0);
	g_signal_connect_object (shell->plugin_loader, "basic-auth-start",
				 G_CALLBACK (gs_shell_basic_auth_start_cb),
				 shell, 0);
	g_signal_connect_object (shell->plugin_loader, "ask-untrusted",
				 G_CALLBACK (gs_shell_ask_untrusted_cb),
				 shell, 0);

	g_object_bind_property (shell->plugin_loader, "allow-updates",
				shell->pages[GS_SHELL_MODE_UPDATES], "visible",
				G_BINDING_SYNC_CREATE);

	shell->cancellable = g_object_ref (cancellable);

	shell->settings = g_settings_new ("org.gnome.software");

	/* set up pages */
	gs_shell_setup_pages (shell);

	/* set up the metered data info bar and mogwai */
	shell->settings_changed_download_updates_id =
		g_signal_connect (shell->settings, "changed::download-updates",
				  (GCallback) gs_shell_download_updates_changed_cb, shell);
	shell->settings_changed_query_filters_free_id =
		g_signal_connect (shell->settings, "changed::show-only-free-apps",
				  (GCallback) gs_shell_query_filters_changed_cb, shell);
	shell->settings_changed_query_filters_verified_id =
		g_signal_connect (shell->settings, "changed::show-only-verified-apps",
				  (GCallback) gs_shell_query_filters_changed_cb, shell);

	odrs_provider = gs_plugin_loader_get_odrs_provider (shell->plugin_loader);
	gs_details_page_set_odrs_provider (GS_DETAILS_PAGE (shell->pages[GS_SHELL_MODE_DETAILS]), odrs_provider);

	/* coldplug */
	gs_shell_rescan_events (shell);

	if (g_settings_get_boolean (shell->settings, "download-updates")) {
		/* show loading page, which triggers the initial refresh */
		gs_shell_change_mode (shell, GS_SHELL_MODE_LOADING, NULL, TRUE);
	} else {
		g_debug ("Skipped refresh of the repositories due to 'download-updates' disabled");
		initial_refresh_done (GS_LOADING_PAGE (shell->pages[GS_SHELL_MODE_LOADING]), shell);

		if (g_settings_get_boolean (shell->settings, "first-run"))
			g_settings_set_boolean (shell->settings, "first-run", FALSE);
	}

	if (shell->activate_after_setup) {
		shell->activate_after_setup = FALSE;
		gs_shell_activate (shell);
	}
}

void
gs_shell_reset_state (GsShell *shell)
{
	/* reset to overview, unless we're in the loading state which advances
	 * to overview on its own */
	if (gs_shell_get_mode (shell) != GS_SHELL_MODE_LOADING)
		gs_shell_change_mode (shell, GS_SHELL_MODE_OVERVIEW, NULL, TRUE);

	gs_shell_clean_back_entry_stack (shell);
}

void
gs_shell_set_mode (GsShell *shell, GsShellMode mode)
{
	gs_shell_change_mode (shell, mode, NULL, TRUE);
}

GsShellMode
gs_shell_get_mode (GsShell *shell)
{
	const gchar *name;

	if (g_strcmp0 (adw_view_stack_get_visible_child_name (shell->stack_loading), "loading") == 0)
		return GS_SHELL_MODE_LOADING;

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	if (g_strcmp0 (adw_leaflet_get_visible_child_name (shell->details_leaflet), "details") == 0)
		return GS_SHELL_MODE_DETAILS;

	if (g_strcmp0 (adw_leaflet_get_visible_child_name (shell->main_leaflet), "main") == 0)
		name = adw_view_stack_get_visible_child_name (shell->stack_main);
	else
		name = adw_view_stack_get_visible_child_name (shell->stack_sub);
G_GNUC_END_IGNORE_DEPRECATIONS

	for (gsize i = 0; i < G_N_ELEMENTS (page_name); i++)
		if (g_strcmp0 (page_name[i], name) == 0)
			return i;

	g_assert_not_reached ();
}

const gchar *
gs_shell_get_mode_string (GsShell *shell)
{
	GsShellMode mode = gs_shell_get_mode (shell);
	return page_name[mode];
}

void
gs_shell_install (GsShell *shell, GsApp *app, GsShellInteraction interaction)
{
	save_back_entry (shell);
	gs_shell_change_mode (shell, GS_SHELL_MODE_DETAILS,
			      (gpointer) app, TRUE);
	gs_page_install_app (shell->pages[GS_SHELL_MODE_DETAILS], app, interaction, shell->cancellable);
}

void
gs_shell_uninstall (GsShell *shell, GsApp *app)
{
	save_back_entry (shell);
	gs_shell_change_mode (shell, GS_SHELL_MODE_DETAILS, (gpointer) app, TRUE);
	gs_page_remove_app (shell->pages[GS_SHELL_MODE_DETAILS], app, shell->cancellable);
}

/**
 * gs_shell_refresh_updates:
 * @shell: the shell
 *
 * Switch to the ‘updates’ page and start refreshing the update metadata.
 *
 * This is as if the user had switched to that page and pressed the ‘refresh’
 * button.
 *
 * Since: 51
 */
void
gs_shell_refresh_updates (GsShell *shell)
{
	save_back_entry (shell);
	gs_shell_change_mode (shell, GS_SHELL_MODE_UPDATES, NULL, TRUE);
	gs_updates_page_refresh_updates (GS_UPDATES_PAGE (shell->pages[GS_SHELL_MODE_UPDATES]));
}

static void
dialog_closed_cb (AdwDialog *dialog,
                  void      *user_data)
{
	AdwDialog **dialog_weak_ptr = user_data;

	*dialog_weak_ptr = NULL;
}

void
gs_shell_show_installed_updates (GsShell *shell)
{
	if (shell->installed_updates_dialog == NULL) {
		shell->installed_updates_dialog = gs_installed_updates_dialog_new (shell->plugin_loader);
		g_signal_connect (shell->installed_updates_dialog, "closed", G_CALLBACK (dialog_closed_cb), &shell->installed_updates_dialog);
	}

	adw_dialog_present (ADW_DIALOG (shell->installed_updates_dialog), GTK_WIDGET (shell));
}

void
gs_shell_show_repositories (GsShell *shell)
{
	if (shell->repos_dialog == NULL) {
		shell->repos_dialog = gs_repos_dialog_new (shell->plugin_loader);
		g_signal_connect (shell->repos_dialog, "closed", G_CALLBACK (dialog_closed_cb), &shell->repos_dialog);
	}

	adw_dialog_present (ADW_DIALOG (shell->repos_dialog), GTK_WIDGET (shell));
}

void
gs_shell_show_prefs (GsShell *shell)
{
	if (shell->prefs_dialog == NULL) {
		shell->prefs_dialog = gs_prefs_dialog_new (shell->plugin_loader);
		g_signal_connect (shell->prefs_dialog, "closed", G_CALLBACK (dialog_closed_cb), &shell->prefs_dialog);
	}

	adw_dialog_present (ADW_DIALOG (shell->prefs_dialog), GTK_WIDGET (shell));
}

void
gs_shell_show_app (GsShell *shell, GsApp *app)
{
	save_back_entry (shell);
	gs_shell_change_mode (shell, GS_SHELL_MODE_DETAILS, app, TRUE);
	gs_shell_activate (shell);
}

/**
 * gs_shell_show_key:
 * @shell: a #GsShell
 * @key: (nullable): the key of the app to show, as a view has it
 *
 * Shows the details of the app of @key, which a view shows (ARCHITECTURE.md,
 * 9.3): the views pass keys, and the object the details page loads is the
 * store's for @key, taken here. A key whose object the store no longer
 * holds, as no view or job names it, shows nothing.
 */
void
gs_shell_show_key (GsShell *shell, const gchar *key)
{
	g_autoptr(GRefString) interned = NULL;
	g_autoptr(GsApp) app = NULL;

	g_return_if_fail (GS_IS_SHELL (shell));

	if (key == NULL)
		return;

	/* the store's tables are keyed by interned keys */
	interned = g_ref_string_new_intern (key);
	app = gs_store_dup_object (gs_plugin_loader_get_store (shell->plugin_loader), interned);
	if (app == NULL) {
		g_debug ("no object for %s to show", key);
		return;
	}
	gs_shell_show_app (shell, app);
}

void
gs_shell_show_category (GsShell *shell, GsCategory *category)
{
	save_back_entry (shell);
	gs_shell_change_mode (shell, GS_SHELL_MODE_CATEGORY, category, TRUE);
}

void gs_shell_show_extras_search (GsShell *shell, const gchar *mode, gchar **resources, const gchar *desktop_id, const gchar *ident)
{
	save_back_entry (shell);
	gs_extras_page_search (GS_EXTRAS_PAGE (shell->pages[GS_SHELL_MODE_EXTRAS]), mode, resources, desktop_id, ident);
	gs_shell_change_mode (shell, GS_SHELL_MODE_EXTRAS, NULL, TRUE);
	gs_shell_activate (shell);
}

void
gs_shell_show_search (GsShell *shell, const gchar *search)
{
	save_back_entry (shell);
	gs_shell_change_mode (shell, GS_SHELL_MODE_SEARCH,
			      (gpointer) search, TRUE);
}

void
gs_shell_show_local_file (GsShell *shell, GFile *file)
{
	g_autoptr(GsApp) app = gs_app_new (NULL);
	save_back_entry (shell);
	gs_app_set_local_file (app, file);
	gs_shell_change_mode (shell, GS_SHELL_MODE_DETAILS,
			      (gpointer) app, TRUE);
	gs_shell_activate (shell);
}

/**
 * gs_shell_show_metainfo:
 * @shell: a #GsShell
 * @file: path to a metainfo file to display
 *
 * Open a metainfo file and display it on the details page as if it were
 * published in a repository configured on the system.
 *
 * This is intended for app developers to be able to test their metainfo files
 * locally.
 *
 * Since: 42
 */
void
gs_shell_show_metainfo (GsShell *shell, GFile *file)
{
	g_autoptr(GsApp) app = gs_app_new (NULL);

	g_return_if_fail (GS_IS_SHELL (shell));
	g_return_if_fail (G_IS_FILE (file));
	save_back_entry (shell);
	gs_app_set_metadata (app, "GnomeSoftware::show-metainfo", "1");
	gs_app_set_local_file (app, file);
	gs_shell_change_mode (shell, GS_SHELL_MODE_DETAILS,
			      (gpointer) app, TRUE);
	gs_shell_activate (shell);
}

void
gs_shell_show_search_result (GsShell *shell, const gchar *id, const gchar *search)
{
	save_back_entry (shell);
	gs_search_page_set_appid_to_show (GS_SEARCH_PAGE (shell->pages[GS_SHELL_MODE_SEARCH]), id);
	gs_shell_change_mode (shell, GS_SHELL_MODE_SEARCH,
			      (gpointer) search, TRUE);
}

void
gs_shell_show_uri (GsShell *shell, const gchar *url)
{
	gs_show_uri (GTK_WINDOW (shell), url);
}

/**
 * gs_shell_get_is_narrow:
 * @shell: a #GsShell
 *
 * Get the value of #GsShell:is-narrow.
 *
 * Returns: %TRUE if the window is in narrow mode, %FALSE otherwise
 *
 * Since: 41
 */
gboolean
gs_shell_get_is_narrow (GsShell *shell)
{
	g_return_val_if_fail (GS_IS_SHELL (shell), FALSE);

	return shell->is_narrow;
}

static gint
gs_shell_get_allocation_width (GsShell *self)
{
	return self->allocation_width;
}

/**
 * gs_shell_get_transition_running:
 * @shell: a #GsShell
 *
 * Get whether a page is sliding in or out, so pages can put off expensive
 * work until the animation finished.
 *
 * Returns: %TRUE if a page transition is running
 *
 * Since: 52
 */
gboolean
gs_shell_get_transition_running (GsShell *shell)
{
	gboolean running;

	g_return_val_if_fail (GS_IS_SHELL (shell), FALSE);

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	running = adw_leaflet_get_child_transition_running (shell->main_leaflet) ||
		  adw_leaflet_get_child_transition_running (shell->details_leaflet);
G_GNUC_END_IGNORE_DEPRECATIONS

	return running;
}

static void
gs_shell_leaflet_transition_running_cb (GObject    *leaflet,
                                        GParamSpec *pspec,
                                        gpointer    user_data)
{
	GsShell *shell = GS_SHELL (user_data);
	gboolean details_running;

	/* While the details page slides away, the page revealed under the
	 * pointer does not consume horizontal scrolling, so the rest of the
	 * gesture would start a second back swipe on the main leaflet and
	 * leave the user on the overview. Only one leaflet may swipe at a
	 * time. */
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	details_running = adw_leaflet_get_child_transition_running (shell->details_leaflet);
	adw_leaflet_set_can_navigate_back (shell->main_leaflet, !details_running);
G_GNUC_END_IGNORE_DEPRECATIONS

	g_object_notify_by_pspec (G_OBJECT (shell), obj_props[PROP_TRANSITION_RUNNING]);

	if (!shell->page_switch_pending || gs_shell_get_transition_running (shell))
		return;

	shell->page_switch_pending = FALSE;

	/* the swipe was cancelled */
	if (shell->pages[gs_shell_get_mode (shell)] == shell->page)
		return;

	gs_shell_switch_page (shell);
}

static void
gs_shell_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	GsShell *shell = GS_SHELL (object);

	switch ((GsShellProperty) prop_id) {
	case PROP_IS_NARROW:
		g_value_set_boolean (value, gs_shell_get_is_narrow (shell));
		break;
	case PROP_ALLOCATION_WIDTH:
		g_value_set_int (value, gs_shell_get_allocation_width (shell));
		break;
	case PROP_TRANSITION_RUNNING:
		g_value_set_boolean (value, gs_shell_get_transition_running (shell));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_shell_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	switch ((GsShellProperty) prop_id) {
	case PROP_IS_NARROW:
	case PROP_ALLOCATION_WIDTH:
	case PROP_TRANSITION_RUNNING:
		/* Read only. */
		g_assert_not_reached ();
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_shell_dispose (GObject *object)
{
	GsShell *shell = GS_SHELL (object);

	/* the store outlives the window */
	if (shell->store_tick_id != 0) {
		gtk_widget_remove_tick_callback (GTK_WIDGET (shell), shell->store_tick_id);
		shell->store_tick_id = 0;
	}
	if (shell->plugin_loader != NULL)
		gs_store_set_scheduler (gs_plugin_loader_get_store (shell->plugin_loader), NULL, NULL, NULL);

	/* the open dialogs go with the window */
	if (shell->dialogs != NULL)
		g_signal_handlers_disconnect_by_data (shell->dialogs, shell);
	g_clear_object (&shell->dialogs);

	if (shell->installed_updates_dialog != NULL)
		adw_dialog_force_close (ADW_DIALOG (shell->installed_updates_dialog));
	if (shell->repos_dialog != NULL)
		adw_dialog_force_close (ADW_DIALOG (shell->repos_dialog));
	if (shell->prefs_dialog != NULL)
		adw_dialog_force_close (ADW_DIALOG (shell->prefs_dialog));

	g_clear_signal_handler (&shell->overview_page_refreshed_id, shell->pages[GS_SHELL_MODE_OVERVIEW]);

	g_clear_object (&shell->sub_page_header_title_binding);

	if (shell->back_entry_stack != NULL) {
		g_queue_free_full (shell->back_entry_stack, (GDestroyNotify) free_back_entry);
		shell->back_entry_stack = NULL;
	}
	g_clear_object (&shell->cancellable);

	g_clear_signal_handler (&shell->plugin_loader_notify_events_id, shell->plugin_loader);
	g_clear_signal_handler (&shell->plugin_loader_notify_network_metered_id, shell->plugin_loader);
	g_clear_signal_handler (&shell->plugin_loader_basic_auth_start_id, shell->plugin_loader);
	g_clear_signal_handler (&shell->plugin_loader_ask_untrusted_id, shell->plugin_loader);
	g_clear_object (&shell->plugin_loader);

	g_clear_object (&shell->header_start_widget);
	g_clear_object (&shell->header_end_widget);
	g_clear_object (&shell->sub_header_end_widget);
	g_clear_object (&shell->page);

	g_clear_signal_handler (&shell->settings_changed_download_updates_id, shell->settings);
	g_clear_signal_handler (&shell->settings_changed_query_filters_free_id, shell->settings);
	g_clear_signal_handler (&shell->settings_changed_query_filters_verified_id, shell->settings);
	g_clear_object (&shell->settings);

	g_clear_handle_id (&shell->save_window_state_id, g_source_remove);

#ifdef HAVE_MOGWAI
	if (shell->scheduler != NULL) {
		if (shell->scheduler_invalidated_handler > 0)
			g_signal_handler_disconnect (shell->scheduler,
						     shell->scheduler_invalidated_handler);

		if (shell->scheduler_held)
			mwsc_scheduler_release_async (shell->scheduler,
						      NULL,
						      scheduler_release_cb,
						      g_object_ref (shell));
		else
			g_clear_object (&shell->scheduler);
	}
#endif  /* HAVE_MOGWAI */

	g_clear_pointer (&shell->updates_title, g_free);

	G_OBJECT_CLASS (gs_shell_parent_class)->dispose (object);
}

static gboolean
save_window_state_cb (gpointer user_data)
{
	GsShell *shell = GS_SHELL (user_data);

	if (gtk_widget_get_mapped (GTK_WIDGET (shell)))
		gs_shell_save_window_state (shell);
	shell->save_window_state_id = 0;

	return G_SOURCE_REMOVE;
}

static void
schedule_save_window_state (GsShell *shell)
{
	if (!gtk_widget_get_mapped (GTK_WIDGET (shell)))
		return;

	// cancel older times
	if (shell->save_window_state_id != 0)
		g_source_remove (shell->save_window_state_id);

	// Save after 1s of no resizing 
	shell->save_window_state_id = g_timeout_add_seconds (1, save_window_state_cb, shell);
}

static gboolean
allocation_changed_cb (gpointer user_data)
{
	GsShell *shell = GS_SHELL (user_data);
	gint width;
	gboolean is_narrow;

	width = gtk_widget_get_width (GTK_WIDGET (shell));
	is_narrow = width <= NARROW_WIDTH_THRESHOLD;

	if (shell->is_narrow != is_narrow) {
		shell->is_narrow = is_narrow;
		g_object_notify_by_pspec (G_OBJECT (shell), obj_props[PROP_IS_NARROW]);
	}

	if (shell->allocation_width != width) {
		shell->allocation_width = width;
		g_object_notify_by_pspec (G_OBJECT (shell), obj_props[PROP_ALLOCATION_WIDTH]);
	}

	shell->allocation_changed_cb_id = 0;

	if (is_narrow)
		gtk_widget_add_css_class (GTK_WIDGET (shell), "narrow");
	else
		gtk_widget_remove_css_class (GTK_WIDGET (shell), "narrow");

	return G_SOURCE_REMOVE;
}

static void
gs_shell_size_allocate (GtkWidget *widget,
                        gint       width,
                        gint       height,
                        gint       baseline)
{
	GsShell *shell = GS_SHELL (widget);

	GTK_WIDGET_CLASS (gs_shell_parent_class)->size_allocate (widget,
								 width,
								 height,
								 baseline);

	/* Delay updating is-narrow so children can adapt to it, which isn't
	 * possible during the widget's allocation phase as it would break their
	 * size request.
	 */
	if (shell->allocation_changed_cb_id == 0)
		shell->allocation_changed_cb_id = g_idle_add (allocation_changed_cb, shell);

	schedule_save_window_state (shell);
}

static gboolean
gs_shell_transform_nullable_to_string (GBinding *binding,
				       const GValue *from_value,
				       GValue *to_value,
				       gpointer user_data)
{
	const gchar *value;

	value = g_value_get_string (from_value);
	if (value == NULL)
		value = "";

	g_value_set_string (to_value, value);

	return TRUE;
}

static void
gs_shell_class_init (GsShellClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_shell_get_property;
	object_class->set_property = gs_shell_set_property;
	object_class->dispose = gs_shell_dispose;

	widget_class->size_allocate = gs_shell_size_allocate;

	/**
	 * GsShell:is-narrow:
	 *
	 * Whether the window is in narrow mode.
	 *
	 * Pages can track this property to adapt to the available width.
	 *
	 * Since: 41
	 */
	obj_props[PROP_IS_NARROW] =
		g_param_spec_boolean ("is-narrow", NULL, NULL,
				      FALSE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsShell:allocation-width:
	 *
	 * The last allocation width for the window.
	 *
	 * The pages can track this property, possibly in combination with the #GsShell:is-narrow,
	 * to adapt its content to the available width.
	 *
	 * Since: 43
	 */
	obj_props[PROP_ALLOCATION_WIDTH] =
		g_param_spec_int ("allocation-width", NULL, NULL,
				  G_MININT, G_MAXINT, 0,
				  G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsShell:transition-running:
	 *
	 * Whether a page is sliding in or out.
	 *
	 * Since: 52
	 */
	obj_props[PROP_TRANSITION_RUNNING] =
		g_param_spec_boolean ("transition-running", NULL, NULL,
				      FALSE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	signals [SIGNAL_LOADED] =
		g_signal_new ("loaded",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	/**
	 * GsShell::query-filters-changed:
	 *
	 * Emitted when the 'show-only-free-apps' or 'show-only-verified-apps'
	 * GSettings keys change. Pages listen for this through
	 * #GsPageClass.query_filters_changed rather than watching the keys
	 * themselves.
	 */
	signals [SIGNAL_QUERY_FILTERS_CHANGED] =
		g_signal_new ("query-filters-changed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-shell.ui");

	gtk_widget_class_bind_template_child (widget_class, GsShell, main_header);
	gtk_widget_class_bind_template_child (widget_class, GsShell, main_leaflet);
	gtk_widget_class_bind_template_child (widget_class, GsShell, details_header);
	gtk_widget_class_bind_template_child (widget_class, GsShell, details_leaflet);
	gtk_widget_class_bind_template_child (widget_class, GsShell, stack_loading);
	gtk_widget_class_bind_template_child (widget_class, GsShell, overlay_viewer);
	gtk_widget_class_bind_template_child (widget_class, GsShell, stack_main);
	gtk_widget_class_bind_template_child (widget_class, GsShell, stack_sub);
	gtk_widget_class_bind_template_child (widget_class, GsShell, updates_paused_banner);
	gtk_widget_class_bind_template_child (widget_class, GsShell, menu_button);
	gtk_widget_class_bind_template_child (widget_class, GsShell, sidebar_switcher);
	gtk_widget_class_bind_template_child (widget_class, GsShell, updates_stack_page);
	gtk_widget_class_bind_template_child (widget_class, GsShell, search_button);
	gtk_widget_class_bind_template_child (widget_class, GsShell, entry_search);
	gtk_widget_class_bind_template_child (widget_class, GsShell, search_bar);
	gtk_widget_class_bind_template_child (widget_class, GsShell, button_back);
	gtk_widget_class_bind_template_child (widget_class, GsShell, button_back2);
	gtk_widget_class_bind_template_child (widget_class, GsShell, toast_overlay);
	gtk_widget_class_bind_template_child (widget_class, GsShell, primary_menu);
	gtk_widget_class_bind_template_child (widget_class, GsShell, sub_header);
	gtk_widget_class_bind_template_child (widget_class, GsShell, sub_page_header_title);
	gtk_widget_class_bind_template_child (widget_class, GsShell, window_title);

	gtk_widget_class_bind_template_child_full (widget_class, "overview_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_OVERVIEW]));
	gtk_widget_class_bind_template_child_full (widget_class, "updates_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_UPDATES]));
	gtk_widget_class_bind_template_child_full (widget_class, "installed_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_INSTALLED]));
	gtk_widget_class_bind_template_child_full (widget_class, "loading_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_LOADING]));
	gtk_widget_class_bind_template_child_full (widget_class, "search_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_SEARCH]));
	gtk_widget_class_bind_template_child_full (widget_class, "details_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_DETAILS]));
	gtk_widget_class_bind_template_child_full (widget_class, "category_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_CATEGORY]));
	gtk_widget_class_bind_template_child_full (widget_class, "extras_page", FALSE, G_STRUCT_OFFSET (GsShell, pages[GS_SHELL_MODE_EXTRAS]));

	gtk_widget_class_bind_template_callback (widget_class, gs_shell_main_window_mapped_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_shell_main_window_realized_cb);
	gtk_widget_class_bind_template_callback (widget_class, main_window_closed_cb);
	gtk_widget_class_bind_template_callback (widget_class, window_key_pressed_cb);
	gtk_widget_class_bind_template_callback (widget_class, window_keypress_handler);
	gtk_widget_class_bind_template_callback (widget_class, window_button_pressed_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_shell_details_back_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_shell_back_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_overview_page_button_cb);
	gtk_widget_class_bind_template_callback (widget_class, updates_page_notify_counter_cb);
	gtk_widget_class_bind_template_callback (widget_class, category_page_app_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, search_bar_search_mode_enabled_changed_cb);
	gtk_widget_class_bind_template_callback (widget_class, search_changed_handler);
	gtk_widget_class_bind_template_callback (widget_class, stack_notify_visible_child_cb);
	gtk_widget_class_bind_template_callback (widget_class, stack_main_notify_visible_child_cb);
	gtk_widget_class_bind_template_callback (widget_class, initial_refresh_done);
	gtk_widget_class_bind_template_callback (widget_class, gs_shell_details_page_metainfo_loaded_cb);
	gtk_widget_class_bind_template_callback (widget_class, details_page_app_clicked_cb);

	gtk_widget_class_add_binding_action (widget_class, GDK_KEY_q, GDK_CONTROL_MASK, "window.close", NULL);
}

#ifdef HAVE_PRIEL
static void
menu_sheet_closed_cb (AdwDialog *sheet,
                      GsShell   *shell)
{
	gtk_menu_button_set_active (shell->menu_button, FALSE);
}

/* A copy of the menu without the shortcuts: nobody can press them on a phone */
static GMenuModel *
create_sheet_menu (GMenuModel *model)
{
	GMenu *menu = g_menu_new ();

	for (gint i = 0; i < g_menu_model_get_n_items (model); i++) {
		g_autoptr(GMenuItem) item = g_menu_item_new_from_model (model, i);
		g_autoptr(GMenuModel) section = g_menu_item_get_link (item, G_MENU_LINK_SECTION);
		const gchar *action = NULL;

		if (g_menu_item_get_attribute (item, G_MENU_ATTRIBUTE_ACTION, "&s", &action) &&
		    g_str_equal (action, "app.shortcuts"))
			continue;

		if (section != NULL) {
			g_autoptr(GMenuModel) copy = create_sheet_menu (section);
			g_menu_item_set_section (item, copy);
		}
		g_menu_append_item (menu, item);
	}

	return G_MENU_MODEL (menu);
}

/* Instead of a popover, while the window has the layout of a phone. The button
 * stays active until the sheet is closed, as it does with a popover. */
static void
menu_button_create_sheet_cb (GtkMenuButton *button,
                             gpointer       user_data)
{
	GsShell *shell = GS_SHELL (user_data);
	g_autoptr(GMenuModel) menu = create_sheet_menu (shell->primary_menu);
	AdwDialog *sheet = priel_menu_sheet_new (menu);

	adw_dialog_set_title (sheet, _("Main Menu"));
	g_signal_connect_object (sheet, "closed",
				 G_CALLBACK (menu_sheet_closed_cb), shell, 0);
	adw_dialog_present (sheet, GTK_WIDGET (shell));
}

static void
sidebar_switcher_notify_reveal_menu_cb (GsShell *shell)
{
	if (adw_view_switcher_bar_get_reveal (shell->sidebar_switcher)) {
		gtk_menu_button_set_menu_model (shell->menu_button, NULL);
		gtk_menu_button_set_create_popup_func (shell->menu_button, menu_button_create_sheet_cb, shell, NULL);
	} else {
		gtk_menu_button_set_create_popup_func (shell->menu_button, NULL, NULL, NULL);
		gtk_menu_button_set_menu_model (shell->menu_button, shell->primary_menu);
	}
}
#endif  /* HAVE_PRIEL */

/* A tab is a quarter of the width of a phone, which not every language's title
 * of the page fits into. */
static void
sidebar_switcher_notify_reveal_cb (GsShell *shell)
{
	/* Translators: The tab of the page with the available updates, at the bottom of the
	 * window of a phone. It has room for about ten letters. If the usual word is longer
	 * than that, use a shorter one here. */
	const gchar *msgid = NC_("Tab at the bottom of a phone", "Updates");
	const gchar *title = g_dpgettext2 (NULL, "Tab at the bottom of a phone", msgid);

	/* without a translation, the usual title, which has one in more languages */
	if (!adw_view_switcher_bar_get_reveal (shell->sidebar_switcher) || title == msgid)
		title = shell->updates_title;
	adw_view_stack_page_set_title (shell->updates_stack_page, title);
}

/* Priel's class "priel-touch" makes the buttons in the header bars larger for
 * a finger. The dialogs are not inside of the widget which has it while the
 * window is narrow, so each of them gets it, or loses it, from here. */
static void
update_dialogs_touch (GsShell *shell)
{
	gboolean touch = gtk_widget_has_css_class (GTK_WIDGET (shell->overlay_viewer), "priel-touch");

	for (guint i = 0; i < g_list_model_get_n_items (shell->dialogs); i++) {
		g_autoptr(GtkWidget) dialog = g_list_model_get_item (shell->dialogs, i);

		if (touch)
			gtk_widget_add_css_class (dialog, "priel-touch");
		else
			gtk_widget_remove_css_class (dialog, "priel-touch");
	}
}

static void
gs_shell_init (GsShell *shell)
{
	g_type_ensure (GS_TYPE_CATEGORY_PAGE);
	g_type_ensure (GS_TYPE_DETAILS_PAGE);
	g_type_ensure (GS_TYPE_EXTRAS_PAGE);
	g_type_ensure (GS_TYPE_INSTALLED_PAGE);
	g_type_ensure (GS_TYPE_LOADING_PAGE);
	g_type_ensure (GS_TYPE_OVERVIEW_PAGE);
	g_type_ensure (GS_TYPE_SEARCH_PAGE);
	g_type_ensure (GS_TYPE_UPDATES_PAGE);
	g_type_ensure (GS_TYPE_UPDATES_PAUSED_BANNER);

	gtk_widget_init_template (GTK_WIDGET (shell));

	g_signal_connect_object (shell->main_leaflet, "notify::child-transition-running",
				 G_CALLBACK (gs_shell_leaflet_transition_running_cb), shell, 0);
	g_signal_connect_object (shell->details_leaflet, "notify::child-transition-running",
				 G_CALLBACK (gs_shell_leaflet_transition_running_cb), shell, 0);

	gtk_search_bar_connect_entry (GTK_SEARCH_BAR (shell->search_bar), GTK_EDITABLE (shell->entry_search));

	shell->back_entry_stack = g_queue_new ();

	shell->updates_title = g_strdup (adw_view_stack_page_get_title (shell->updates_stack_page));
	g_signal_connect_object (shell->sidebar_switcher, "notify::reveal",
				 G_CALLBACK (sidebar_switcher_notify_reveal_cb), shell, G_CONNECT_SWAPPED);
	sidebar_switcher_notify_reveal_cb (shell);

#ifdef HAVE_PRIEL
	g_signal_connect_object (shell->sidebar_switcher, "notify::reveal",
				 G_CALLBACK (sidebar_switcher_notify_reveal_menu_cb), shell, G_CONNECT_SWAPPED);
	sidebar_switcher_notify_reveal_menu_cb (shell);
#endif

	shell->dialogs = adw_application_window_get_dialogs (ADW_APPLICATION_WINDOW (shell));
	g_signal_connect_object (shell->dialogs, "items-changed",
				 G_CALLBACK (update_dialogs_touch), shell, G_CONNECT_SWAPPED);
	g_signal_connect_object (shell->overlay_viewer, "notify::css-classes",
				 G_CALLBACK (update_dialogs_touch), shell, G_CONNECT_SWAPPED);

	g_signal_connect_swapped (shell, "notify::maximized",
				  G_CALLBACK (schedule_save_window_state), shell);

	g_object_bind_property_full (shell->pages[GS_SHELL_MODE_DETAILS], "title",
				     shell->window_title, "title",
				     G_BINDING_SYNC_CREATE,
				     gs_shell_transform_nullable_to_string,
				     NULL, NULL, NULL);
}

GsShell *
gs_shell_new (void)
{
	return GS_SHELL (g_object_new (GS_TYPE_SHELL, NULL));
}

GsAppQueryLicenseType
gs_shell_get_query_license_type (GsShell *self)
{
	g_return_val_if_fail (GS_IS_SHELL (self), GS_APP_QUERY_LICENSE_ANY);

	if (g_settings_get_boolean (self->settings, "show-only-free-apps"))
		return GS_APP_QUERY_LICENSE_FOSS;
	return GS_APP_QUERY_LICENSE_ANY;
}

GsAppQueryDeveloperVerifiedType
gs_shell_get_query_developer_verified_type (GsShell *self)
{
	g_return_val_if_fail (GS_IS_SHELL (self), GS_APP_QUERY_DEVELOPER_VERIFIED_ANY);

	if (g_settings_get_boolean (self->settings, "show-only-verified-apps"))
		return GS_APP_QUERY_DEVELOPER_VERIFIED_ONLY;
	return GS_APP_QUERY_DEVELOPER_VERIFIED_ANY;
}

/* The pages below the screenshot viewer take no input while it is shown;
 * typing would search them */
static void
gs_shell_set_pages_sensitive (GsShell  *shell,
			      gboolean  sensitive)
{
	gtk_widget_set_can_focus (GTK_WIDGET (shell->stack_loading), sensitive);
	gtk_widget_set_can_target (GTK_WIDGET (shell->stack_loading), sensitive);
	gtk_search_bar_set_key_capture_widget (GTK_SEARCH_BAR (shell->search_bar),
					       sensitive ? GTK_WIDGET (shell) : NULL);
}

static void
screenshot_viewer_closed_cb (GtkWidget *viewer,
			     GsShell   *shell)
{
	if (viewer != shell->screenshot_viewer)
		return;

	shell->screenshot_viewer = NULL;
	gs_shell_set_pages_sensitive (shell, TRUE);
	gtk_overlay_remove_overlay (shell->overlay_viewer, viewer);
}

/**
 * gs_shell_show_screenshot_viewer:
 * @shell: a #GsShell
 * @viewer: a #GsScreenshotViewer
 *
 * Shows @viewer over the whole window, until it is closed. The pages below
 * take no input meanwhile, and going back closes the viewer.
 */
void
gs_shell_show_screenshot_viewer (GsShell   *shell,
				 GtkWidget *viewer)
{
	g_return_if_fail (GS_IS_SHELL (shell));
	g_return_if_fail (GS_IS_SCREENSHOT_VIEWER (viewer));

	if (shell->screenshot_viewer != NULL)
		screenshot_viewer_closed_cb (shell->screenshot_viewer, shell);

	shell->screenshot_viewer = viewer;
	gtk_overlay_add_overlay (shell->overlay_viewer, viewer);
	g_signal_connect_object (viewer, "closed",
				 G_CALLBACK (screenshot_viewer_closed_cb), shell, 0);
	gs_shell_set_pages_sensitive (shell, FALSE);
}

/**
 * gs_shell_get_screenshot_viewer:
 * @shell: a #GsShell
 *
 * Returns: (transfer none) (nullable): the screenshot viewer shown over the
 *   window, if there is one
 */
GtkWidget *
gs_shell_get_screenshot_viewer (GsShell *shell)
{
	g_return_val_if_fail (GS_IS_SHELL (shell), NULL);

	return shell->screenshot_viewer;
}

#ifdef ENABLE_UI_TRACE
static void
gs_shell_describe_page_ui (GsShell     *self,
                           GsShellMode  mode,
                           JsonBuilder *builder)
{
	GsPage *page = self->pages[mode];

	switch (mode) {
	case GS_SHELL_MODE_DETAILS:
		json_builder_set_member_name (builder, "details");
		json_builder_begin_object (builder);
		gs_details_page_describe_ui (GS_DETAILS_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	case GS_SHELL_MODE_INSTALLED:
		json_builder_set_member_name (builder, "installed");
		json_builder_begin_object (builder);
		gs_installed_page_describe_ui (GS_INSTALLED_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	case GS_SHELL_MODE_UPDATES:
		json_builder_set_member_name (builder, "updates");
		json_builder_begin_object (builder);
		gs_updates_page_describe_ui (GS_UPDATES_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	case GS_SHELL_MODE_SEARCH:
		json_builder_set_member_name (builder, "search");
		json_builder_begin_object (builder);
		gs_search_page_describe_ui (GS_SEARCH_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	case GS_SHELL_MODE_CATEGORY:
		json_builder_set_member_name (builder, "category");
		json_builder_begin_object (builder);
		gs_category_page_describe_ui (GS_CATEGORY_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	case GS_SHELL_MODE_OVERVIEW:
		json_builder_set_member_name (builder, "overview");
		json_builder_begin_object (builder);
		gs_overview_page_describe_ui (GS_OVERVIEW_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	case GS_SHELL_MODE_EXTRAS:
		json_builder_set_member_name (builder, "extras");
		json_builder_begin_object (builder);
		gs_extras_page_describe_ui (GS_EXTRAS_PAGE (page), builder);
		json_builder_end_object (builder);
		return;
	default:
		return;
	}
}

/* How high the widget is for a finger, which can be more than it looks */
static gint
get_target_height (GtkWidget *window,
                   GtkWidget *widget)
{
	graphene_point_t middle;
	gint height = 0;

	if (!gtk_widget_get_mapped (widget) ||
	    !gtk_widget_compute_point (widget, window,
				       &GRAPHENE_POINT_INIT (gtk_widget_get_width (widget) / 2.0f,
							     gtk_widget_get_height (widget) / 2.0f),
				       &middle))
		return 0;

	for (gint side = -1; side <= 1; side += 2) {
		for (gint y = 0; y < 100; y++) {
			GtkWidget *hit = gtk_widget_pick (window, middle.x, middle.y + side * (y + 0.5), GTK_PICK_DEFAULT);

			if (hit == NULL || (hit != widget && !gtk_widget_is_ancestor (hit, widget)))
				break;
			height++;
		}
	}

	return height;
}

/* The same for the first button in the header bar inside of the widget, or 0 */
static gint
get_header_button_height (GtkWidget *window,
                          GtkWidget *widget,
                          gboolean   in_header)
{
	if (!gtk_widget_get_mapped (widget))
		return 0;
	in_header = in_header || ADW_IS_HEADER_BAR (widget);
	if (in_header && GTK_IS_BUTTON (widget))
		return get_target_height (window, widget);
	for (GtkWidget *child = gtk_widget_get_first_child (widget); child != NULL; child = gtk_widget_get_next_sibling (child)) {
		gint height = get_header_button_height (window, child, in_header);

		if (height > 0)
			return height;
	}

	return 0;
}

static void
add_menu_labels (JsonBuilder *builder,
                 GMenuModel  *model)
{
	for (gint i = 0; i < g_menu_model_get_n_items (model); i++) {
		g_autoptr(GMenuModel) section = g_menu_model_get_item_link (model, i, G_MENU_LINK_SECTION);
		g_autofree gchar *label = NULL;

		if (section != NULL)
			add_menu_labels (builder, section);
		else if (g_menu_model_get_item_attribute (model, i, G_MENU_ATTRIBUTE_LABEL, "s", &label))
			json_builder_add_string_value (builder, label);
	}
}

static void
add_ellipsized_labels (JsonBuilder *builder,
                       GtkWidget   *widget)
{
	if (GTK_IS_LABEL (widget) && gtk_widget_get_mapped (widget) &&
	    pango_layout_is_ellipsized (gtk_label_get_layout (GTK_LABEL (widget))))
		json_builder_add_string_value (builder, gtk_label_get_text (GTK_LABEL (widget)));

	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child))
		add_ellipsized_labels (builder, child);
}

static gboolean
is_scrolled_down (GtkWidget *widget)
{
	if (GTK_IS_SCROLLED_WINDOW (widget) && gtk_widget_get_mapped (widget) &&
	    gtk_adjustment_get_value (gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (widget))) > 0)
		return TRUE;

	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		if (is_scrolled_down (child))
			return TRUE;
	}

	return FALSE;
}

/* Adds the mode and what the visible page shows to the object being built,
 * for the UI trace of the flow tests */
void
gs_shell_describe_ui (GsShell     *self,
                      JsonBuilder *builder)
{
	GsShellMode mode = gs_shell_get_mode (self);

	json_builder_set_member_name (builder, "mode");
	json_builder_add_string_value (builder, page_name[mode]);
	json_builder_set_member_name (builder, "dialog");
	json_builder_add_boolean_value (builder, adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)) != NULL);
	/* the texts of the dialog which end in an ellipsis */
	json_builder_set_member_name (builder, "dialog-cut");
	json_builder_begin_array (builder);
	if (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)) != NULL)
		add_ellipsized_labels (builder, GTK_WIDGET (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self))));
	json_builder_end_array (builder);
	/* how high the first button in its header bar is for a finger */
	json_builder_set_member_name (builder, "dialog-target");
	json_builder_add_int_value (builder,
				    adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)) != NULL ?
				    get_header_button_height (GTK_WIDGET (self), GTK_WIDGET (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self))), FALSE) : 0);
	/* whether the dialog is not at its beginning */
	json_builder_set_member_name (builder, "dialog-scrolled");
	json_builder_add_boolean_value (builder,
					adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)) != NULL &&
					is_scrolled_down (GTK_WIDGET (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self)))));
	json_builder_set_member_name (builder, "updates_badge");
	json_builder_add_int_value (builder, gs_page_get_counter (self->pages[GS_SHELL_MODE_UPDATES]));
	/* what the button of the main menu has opened */
	json_builder_set_member_name (builder, "menu");
	json_builder_add_string_value (builder,
				       !gtk_menu_button_get_active (self->menu_button) ? "closed" :
				       gtk_menu_button_get_popover (self->menu_button) != NULL ? "popover" : "sheet");
	json_builder_set_member_name (builder, "menu-items");
	json_builder_begin_array (builder);
	if (gtk_menu_button_get_active (self->menu_button)) {
		GMenuModel *model = gtk_menu_button_get_menu_model (self->menu_button);
#ifdef HAVE_PRIEL
		AdwDialog *sheet = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self));

		if (PRIEL_IS_MENU_SHEET (sheet))
			model = priel_menu_sheet_get_menu_model (PRIEL_MENU_SHEET (sheet));
#endif
		if (model != NULL)
			add_menu_labels (builder, model);
	}
	json_builder_end_array (builder);
	json_builder_set_member_name (builder, "menu-target");
	json_builder_add_int_value (builder, get_target_height (GTK_WIDGET (self), GTK_WIDGET (self->menu_button)));
	/* the tabs at the bottom, and those whose label ends in an ellipsis */
	json_builder_set_member_name (builder, "tabs");
	json_builder_begin_array (builder);
	if (adw_view_switcher_bar_get_reveal (self->sidebar_switcher)) {
		g_autoptr(GtkSelectionModel) pages = adw_view_stack_get_pages (adw_view_switcher_bar_get_stack (self->sidebar_switcher));

		for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (pages)); i++) {
			g_autoptr(AdwViewStackPage) page = g_list_model_get_item (G_LIST_MODEL (pages), i);
			const gchar *title = adw_view_stack_page_get_title (page);

			if (title != NULL && adw_view_stack_page_get_visible (page))
				json_builder_add_string_value (builder, title);
		}
	}
	json_builder_end_array (builder);
	json_builder_set_member_name (builder, "tabs-cut");
	json_builder_begin_array (builder);
	add_ellipsized_labels (builder, GTK_WIDGET (self->sidebar_switcher));
	json_builder_end_array (builder);
	/* whether what is typed goes into the search entry */
	json_builder_set_member_name (builder, "search_focus");
	json_builder_add_boolean_value (builder, gtk_widget_is_visible (self->entry_search) &&
					(gtk_widget_get_state_flags (self->entry_search) & GTK_STATE_FLAG_FOCUS_WITHIN) != 0);
	/* whether the page fits into the width of the window: what does not
	 * is cut off */
	{
		gint minimum;

		gtk_widget_measure (GTK_WIDGET (self->pages[mode]), GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
		json_builder_set_member_name (builder, "fits");
		json_builder_add_boolean_value (builder, minimum <= gtk_widget_get_width (GTK_WIDGET (self)));
	}
	gs_shell_describe_page_ui (self, mode, builder);
}

/* Adds what every page with apps holds, visible or not */
void
gs_shell_describe_all_ui (GsShell     *self,
                          JsonBuilder *builder)
{
	const GsShellMode modes[] = {
		GS_SHELL_MODE_DETAILS,
		GS_SHELL_MODE_INSTALLED,
		GS_SHELL_MODE_UPDATES,
		GS_SHELL_MODE_SEARCH,
	};

	for (gsize i = 0; i < G_N_ELEMENTS (modes); i++)
		gs_shell_describe_page_ui (self, modes[i], builder);
}

/* Clicks a button of the visible page, as long as a user could */
gboolean
gs_shell_click_ui (GsShell     *self,
                   const gchar *page,
                   const gchar *button)
{
	GsShellMode mode = gs_shell_get_mode (self);

	if (g_strcmp0 (page, "shell") == 0 && g_strcmp0 (button, "menu") == 0) {
		if (!gtk_widget_get_mapped (GTK_WIDGET (self->menu_button)))
			return FALSE;
		gtk_menu_button_popup (self->menu_button);
		return TRUE;
	}
	if (g_strcmp0 (page, "shell") == 0 && g_strcmp0 (button, "close-dialog") == 0) {
		AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (self));

		return dialog != NULL && adw_dialog_close (dialog);
	}

	if (g_strcmp0 (page, page_name[mode]) != 0)
		return FALSE;

	switch (mode) {
	case GS_SHELL_MODE_DETAILS:
		return gs_details_page_click_ui (GS_DETAILS_PAGE (self->pages[mode]), button);
	case GS_SHELL_MODE_UPDATES:
		return gs_updates_page_click_ui (GS_UPDATES_PAGE (self->pages[mode]), button);
	case GS_SHELL_MODE_EXTRAS:
		return gs_extras_page_click_ui (GS_EXTRAS_PAGE (self->pages[mode]), button);
	default:
		return FALSE;
	}
}

gboolean
gs_shell_scroll_ui (GsShell     *self,
                    const gchar *page,
                    gdouble      value)
{
	GsShellMode mode = gs_shell_get_mode (self);
	GtkAdjustment *adjustment;

	if (g_strcmp0 (page, page_name[mode]) != 0)
		return FALSE;

	if (mode == GS_SHELL_MODE_CATEGORY) {
		gs_category_page_scroll_ui (GS_CATEGORY_PAGE (self->pages[mode]), value);
		return TRUE;
	}

	/* it keeps its adjustment to itself */
	if (mode == GS_SHELL_MODE_DETAILS) {
		gs_details_page_set_vscroll_position (GS_DETAILS_PAGE (self->pages[mode]), value);
		return TRUE;
	}

	adjustment = gs_page_get_vadjustment (self->pages[mode]);
	if (adjustment == NULL)
		return FALSE;

	gtk_adjustment_set_value (adjustment, value);
	return TRUE;
}

/* Presses the tab of a page, if it has one */
gboolean
gs_shell_press_tab_ui (GsShell     *self,
                       const gchar *page)
{
	GtkWidget *child = adw_view_stack_get_child_by_name (self->stack_main, page);
	AdwViewStackPage *stack_page = (child != NULL) ? adw_view_stack_get_page (self->stack_main, child) : NULL;

	if (stack_page == NULL ||
	    !adw_view_stack_page_get_visible (stack_page) ||
	    (adw_view_stack_page_get_title (stack_page) == NULL && adw_view_stack_page_get_icon_name (stack_page) == NULL))
		return FALSE;

	adw_view_stack_set_visible_child (self->stack_main, child);
	return TRUE;
}

/* Moves the focus into the list of the visible page, as Tab does */
gboolean
gs_shell_focus_ui (GsShell     *self,
                   const gchar *page)
{
	GsShellMode mode = gs_shell_get_mode (self);

	if (g_strcmp0 (page, page_name[mode]) != 0)
		return FALSE;

	if (mode == GS_SHELL_MODE_CATEGORY)
		return gs_category_page_focus_ui (GS_CATEGORY_PAGE (self->pages[mode]));
	return FALSE;
}

/* Returns the app of a row of the search page or of a tile of the category
 * page, if the visible page shows one for @id */
GsApp *
gs_shell_find_app_ui (GsShell     *self,
                      const gchar *id)
{
	switch (gs_shell_get_mode (self)) {
	case GS_SHELL_MODE_SEARCH:
		return gs_search_page_find_app_ui (GS_SEARCH_PAGE (self->pages[GS_SHELL_MODE_SEARCH]), id);
	case GS_SHELL_MODE_CATEGORY:
		return gs_category_page_find_app_ui (GS_CATEGORY_PAGE (self->pages[GS_SHELL_MODE_CATEGORY]), id);
	default:
		return NULL;
	}
}

/* Opens the category page for the category @id, as the overview does */
gboolean
gs_shell_show_category_ui (GsShell     *self,
                           const gchar *id)
{
	GsCategoryManager *manager = gs_plugin_loader_get_category_manager (self->plugin_loader);
	g_autoptr(GsCategory) category = gs_category_manager_lookup (manager, id);

	if (category == NULL)
		return FALSE;

	gs_shell_show_category (self, category);
	return TRUE;
}

/* Sets the text of the search entry, as typing does; the search starts
 * once the entry's delay has passed */
void
gs_shell_type_search_ui (GsShell     *self,
                         const gchar *text)
{
	gtk_editable_set_text (GTK_EDITABLE (self->entry_search), text);
}

/* Opens the extras page to look for what provides @resources, as a
 * request of another application over D-Bus does */
void
gs_shell_show_extras_ui (GsShell     *self,
                         const gchar *mode,
                         gchar      **resources)
{
	gs_shell_reset_state (self);
	gs_shell_show_extras_search (self, mode, resources, NULL, NULL);
}

/* Goes back to the previous page, as the back button does */
void
gs_shell_back_ui (GsShell *self)
{
	gs_shell_go_back (self);
}
#endif  /* ENABLE_UI_TRACE */
