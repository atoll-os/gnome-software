/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2013-2018 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-application.h"

#include <stdlib.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <malloc.h>

#include "gs-dbus-helper.h"

#include "gs-background-service.h"
#include "gs-build-ident.h"
#include "gs-common.h"
#include "gs-debug.h"
#include "gs-ioprio.h"
#include "gs-shell.h"
#include "gs-update-monitor.h"
#include "gs-shell-search-provider.h"
#include "gs-software-offline-updates-provider.h"
#include "gs-store.h"
#include "gs-ui-trace.h"

/* How long the store has to go without a commit, and without a job, before
 * the heap is trimmed. The memory freed after startup, a page load or an
 * operation is otherwise kept by glibc: about half of what the app holds. */
#define IDLE_TRIM_DELAY_SECONDS 5

#define CODE_COPYRIGHT_YEAR 2026

#define ENABLE_REPOS_DIALOG_CONF_KEY "enable-repos-dialog"

#define EXIT_STATUS_RESTART_REQUIRED 42

struct _GsApplication {
	AdwApplication	 parent;
	GCancellable	*cancellable;
	GsPluginLoader	*plugin_loader;
	GtkWindow	*main_window;
	GsShell		*shell;
	GsUpdateMonitor *update_monitor;
	GsDbusHelper	*dbus_helper;
	GsShellSearchProvider *search_provider;  /* (nullable) (owned) */
	GsSoftwareOfflineUpdatesProvider *offline_updates_provider;  /* (nullable) (owned) */
	GSettings       *settings;
	GSimpleActionGroup	*action_map;
	gulong		 shell_loaded_handler_id;
	gulong		 shell_notify_visible_handler_id;
	gulong		 plugin_loader_notify_system_bus_connection_handler_id;
	gulong		 store_committed_handler_id;
	guint		 idle_trim_id;	/* trims the heap once the store is idle */
	GsDebug		*debug;  /* (owned) (not nullable) */
	gboolean	 restart_requested;

	/* Created/freed on demand */
	GHashTable *withdraw_notifications; /* gchar *notification_id ~> GUINT_TO_POINTER (timeout_id) */
};

G_DEFINE_TYPE (GsApplication, gs_application, ADW_TYPE_APPLICATION);

typedef enum {
	PROP_DEBUG = 1,
} GsApplicationProperty;

static GParamSpec *obj_props[PROP_DEBUG + 1] = { NULL, };

enum {
	INSTALL_RESOURCES_DONE,
	LAST_SIGNAL
};

static guint signals[LAST_SIGNAL];

static const char *
get_version (void)
{
	if (g_strcmp0 (BUILD_TYPE, "custom") == 0 ||
	    g_strcmp0 (BUILD_TYPE, "debug") == 0 ||
	    g_strcmp0 (BUILD_TYPE, "debugoptimized") == 0)
		return GS_BUILD_IDENTIFIER;
	else
		return VERSION;
}

typedef struct {
	GsApplication *app;
	GSimpleAction *action;
	GVariant *action_param;  /* (nullable) */
} GsActivationHelper;

static GsActivationHelper *
gs_activation_helper_new (GsApplication *app,
			  GSimpleAction *action,
			  GVariant *parameter)
{
	GsActivationHelper *helper = g_slice_new0 (GsActivationHelper);
	helper->app = app;
	helper->action = G_SIMPLE_ACTION (action);
	helper->action_param = (parameter != NULL) ? g_variant_ref_sink (parameter) : NULL;

	return helper;
}

static void
gs_activation_helper_free (GsActivationHelper *helper)
{
	g_clear_pointer (&helper->action_param, g_variant_unref);
	g_slice_free (GsActivationHelper, helper);
}

gboolean
gs_application_has_active_window (GsApplication *application)
{
	GList *windows;

	windows = gtk_application_get_windows (GTK_APPLICATION (application));
	for (GList *l = windows; l != NULL; l = l->next) {
		if (gtk_window_is_active (GTK_WINDOW (l->data)))
			return TRUE;
	}
	return FALSE;
}

static void
gs_application_init (GsApplication *application)
{
	const GOptionEntry options[] = {
		{ "mode", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  /* TRANSLATORS: this is a command line option */
		  _("Start up mode: either ‘updates’, ‘updated’, ‘installed’ or ‘overview’"), _("MODE") },
		{ "search", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  _("Search for applications"), _("SEARCH") },
		{ "details", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  _("Show application details (using application ID)"), _("ID") },
		{ "details-pkg", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  _("Show application details (using package name)"), _("PKGNAME") },
		{ "install", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  _("Install the application (using application ID)"), _("ID") },
		{ "uninstall", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  _("Uninstall the application (using application ID)"), _("ID") },
		{ "local-filename", '\0', 0, G_OPTION_ARG_FILENAME, NULL,
		  _("Open a local package file"), _("FILENAME") },
		{ "interaction", '\0', 0, G_OPTION_ARG_STRING, NULL,
		  _("The kind of interaction expected for this action: either "
		    "‘none’, ‘notify’, or ‘full’"), _("INTERACTION") },
		{ "show-metainfo", '\0', 0, G_OPTION_ARG_FILENAME, NULL,
		  _("Show a local metainfo or appdata file"), _("FILENAME") },
		{ "verbose", '\0', 0, G_OPTION_ARG_NONE, NULL,
		  _("Enable verbose debugging output (from the running instance, if already running)"), NULL },
		{ "autoupdate", 0, 0, G_OPTION_ARG_NONE, NULL,
		  _("Installs any pending updates in the background"), NULL },
		{ "refresh-updates", 0, 0, G_OPTION_ARG_NONE, NULL,
		  _("Show the updates page and start checking for available updates"), NULL },
		{ "prefs", 0, 0, G_OPTION_ARG_NONE, NULL,
		  _("Show preferences"), NULL },
		{ "quit", 0, 0, G_OPTION_ARG_NONE, NULL,
		  _("Quit the running instance"), NULL },
		{ "prefer-local", '\0', 0, G_OPTION_ARG_NONE, NULL,
		  _("Prefer local file sources to AppStream"), NULL },
		{ "version", 0, 0, G_OPTION_ARG_NONE, NULL,
		  _("Show version number"), NULL },
		{ NULL }
	};

	g_application_add_main_option_entries (G_APPLICATION (application), options);
}

static gboolean
gs_application_dbus_register (GApplication    *application,
                              GDBusConnection *connection,
                              const gchar     *object_path,
                              GError         **error)
{
	GsApplication *app = GS_APPLICATION (application);
	app->search_provider = gs_shell_search_provider_new ();
	app->offline_updates_provider = gs_software_offline_updates_provider_new ();
	return gs_shell_search_provider_register (app->search_provider, connection, error) &&
	       gs_software_offline_updates_provider_register (app->offline_updates_provider, connection, error);
}

static void
gs_application_dbus_unregister (GApplication    *application,
                                GDBusConnection *connection,
                                const gchar     *object_path)
{
	GsApplication *app = GS_APPLICATION (application);

	if (app->search_provider != NULL)
		gs_shell_search_provider_unregister (app->search_provider);
	if (app->offline_updates_provider != NULL)
		gs_software_offline_updates_provider_unregister (app->offline_updates_provider);
}

static void
gs_application_shutdown (GApplication *application)
{
	GsApplication *app = GS_APPLICATION (application);

	g_cancellable_cancel (app->cancellable);
	g_clear_object (&app->cancellable);

	g_clear_signal_handler (&app->shell_notify_visible_handler_id, app->shell);
	g_clear_object (&app->shell);

	/* Other objects may still hold the plugin loader when the process
	 * exits, so its threads are stopped here and not when it is freed:
	 * one still downloading (say, an icon) while the exit handlers run
	 * crashes in the libraries it uses. */
	if (app->plugin_loader != NULL)
		gs_plugin_loader_shutdown (app->plugin_loader, NULL);

	G_APPLICATION_CLASS (gs_application_parent_class)->shutdown (application);
}

static void
background_service_response_cb (AdwAlertDialog *dialog,
				const gchar    *response,
				GsApplication  *app)
{
	g_settings_set_boolean (app->settings, "background-service-asked", TRUE);
	if (g_strcmp0 (response, "background") == 0)
		gs_background_service_take_over (GTK_WIDGET (app->shell));
}

/* Ask once whether Software installed as a Flatpak should run in the
 * background in place of the Software of the system. */
static void
gs_application_ask_background_service (GsApplication *app)
{
	AdwDialog *dialog;

	if (!gs_background_service_is_supported () ||
	    gs_background_service_is_installed () ||
	    g_settings_get_boolean (app->settings, "background-service-asked") ||
	    !gtk_widget_get_visible (GTK_WIDGET (app->shell)))
		return;

	/* TRANSLATORS: Heading of a dialog shown once by Software installed as a Flatpak */
	dialog = adw_alert_dialog_new (_("Run Software in the Background?"),
				       _("The Software of the system starts with every login to check for updates and to "
					 "find apps in searches. This Software can do that in its place. Nothing of the "
					 "system is removed, and you can change this in Preferences."));
	adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
					/* TRANSLATORS: button to keep the Software of the system in the background */
					"not-now", _("_Not Now"),
					/* TRANSLATORS: button to run this Software in the background */
					"background", _("_Run in Background"),
					NULL);
	adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "background",
						  ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "background");
	g_signal_connect (dialog, "response",
			  G_CALLBACK (background_service_response_cb), app);
	adw_dialog_present (dialog, GTK_WIDGET (app->shell));
}

static void
gs_application_shell_loaded_cb (GsShell *shell, GsApplication *app)
{
	g_signal_handler_disconnect (app->shell, app->shell_loaded_handler_id);
	app->shell_loaded_handler_id = 0;

	/* Check if we need to restore the window after a restart */
	if (gs_shell_get_and_clear_restore_after_restart (app->shell))
		g_application_activate (G_APPLICATION (app));

	gs_application_ask_background_service (app);
}

static gboolean
gs_application_is_shell_loaded (GsApplication *app)
{
	return (app->shell_loaded_handler_id == 0);
}

/* Update the nice() and I/O priority (ioprio) of the application, depending on
 * whether it has any open windows. If no windows are open, lower the priority
 * so the app consumes fewer resources in the background. If windows are open,
 * raise the priority to normal.
 *
 * In particular, this means that gnome-software will start in the background
 * with a low priority and not consume lots of CPU when starting up, contending
 * with other desktop processes at startup.
 */
static void
gs_application_update_priority (GsApplication *self)
{
	gboolean has_visible_windows = FALSE;
	gboolean is_service, shell_is_loaded, should_be_low_priority;
	GList *windows;  /* (element-type GtkWindow) */
	static size_t original_niceness_set = 0;
	static int original_niceness;
	GDBusConnection *connection;  /* (unowned) */
	g_autoptr(GError) local_error = NULL;

	windows = gtk_application_get_windows (GTK_APPLICATION (self));
	for (GList *l = windows; l != NULL; l = l->next) {
		GtkWindow *window = GTK_WINDOW (l->data);

		if (gtk_widget_is_visible (GTK_WIDGET (window))) {
			has_visible_windows = TRUE;
			break;
		}
	}

	is_service = (g_application_get_flags (G_APPLICATION (self)) & G_APPLICATION_IS_SERVICE);
	shell_is_loaded = gs_application_is_shell_loaded (self);
	should_be_low_priority = ((is_service || shell_is_loaded) && !has_visible_windows);

	g_debug ("gnome-software has %s visible windows, %s a --gapplication-service, and shell %s loaded; %s",
	         has_visible_windows ? "some" : "no",
	         is_service ? "is" : "is not",
	         shell_is_loaded ? "is" : "is not",
	         should_be_low_priority ? "lowering CPU and I/O priorities" : "setting CPU and I/O priorities to default");

	/* I/O */
	gs_ioprio_set (should_be_low_priority ? G_PRIORITY_LOW : G_PRIORITY_DEFAULT);

	/* CPU */
	if (g_once_init_enter (&original_niceness_set)) {
		errno = 0;
		original_niceness = nice (0);
		if (original_niceness == -1 && errno != 0) {
			int errsv = errno;
			g_debug ("Failed to get niceness: %s", g_strerror (errsv));
			original_niceness = 0;  /* arbitrary default */
		}

		g_once_init_leave (&original_niceness_set, TRUE);
	}

	connection = gs_plugin_loader_get_system_bus_connection (self->plugin_loader);
	if (connection != NULL)
		gs_set_thread_cpu_niceness (connection, gettid (), should_be_low_priority ? 15 : original_niceness);

	gs_plugin_loader_set_cpu_priority (self->plugin_loader, should_be_low_priority ? G_PRIORITY_LOW : G_PRIORITY_DEFAULT);

	/* Trim heap usage if we’re lowering priority. This is a GNU extension
	 * in malloc.h, and it doesn’t actually free any memory or defragment
	 * things, it just drops heap pages which glibc was caching for faster
	 * reuse, so it lowers apparent heap usage, but at the cost of slower
	 * allocations in the immediate future. */
#ifdef __GLIBC__
	if (should_be_low_priority)
		malloc_trim (0);
#endif
}

static void
gs_application_window_added (GtkApplication *application,
                             GtkWindow      *window)
{
	GTK_APPLICATION_CLASS (gs_application_parent_class)->window_added (application, window);

	gs_application_update_priority (GS_APPLICATION (application));
}

static void
gs_application_window_removed (GtkApplication *application,
                               GtkWindow      *window)
{
	GTK_APPLICATION_CLASS (gs_application_parent_class)->window_removed (application, window);

	gs_application_update_priority (GS_APPLICATION (application));
}

static void
gs_application_shell_notify_visible_cb (GObject    *object,
                                        GParamSpec *pspec,
                                        void       *user_data)
{
	GsApplication *self = GS_APPLICATION (user_data);
	GsStore *store = gs_plugin_loader_get_store (self->plugin_loader);

	/* a hidden window frees what only it would show; the commit puts off
	 * the idle trim (gs_application_store_committed_cb()), which returns
	 * it to the system */
	gs_store_post (store, gs_msg_new_shown (gtk_widget_get_visible (GTK_WIDGET (object))));

	/* and the plugins' objects of every app they listed, which the store
	 * keeps of the apps it still names; not while an operation runs on
	 * one of them */
	if (!gtk_widget_get_visible (GTK_WIDGET (object)) &&
	    gs_state_get_n_jobs (gs_store_get_state (store)) == 0)
		gs_plugin_loader_clear_caches (self->plugin_loader);

	gs_application_update_priority (self);
}

static void
gs_application_plugin_loader_notify_system_bus_connection_cb (GObject    *object,
                                                              GParamSpec *pspec,
                                                              void       *user_data)
{
	GsApplication *self = GS_APPLICATION (user_data);

	gs_application_update_priority (self);
}

static void
gs_application_present_window (GsApplication *app, const gchar *startup_id)
{
	GList *windows;
	GtkWindow *window;

	windows = gtk_application_get_windows (GTK_APPLICATION (app));
	if (windows) {
		window = windows->data;

		if (startup_id != NULL)
			gtk_window_set_startup_id (window, startup_id);
		gtk_window_present (window);
	}
}

static void
sources_activated (GSimpleAction *action,
		   GVariant      *parameter,
		   gpointer       app)
{
	gs_shell_show_repositories (GS_APPLICATION (app)->shell);
}

static void
prefs_activated (GSimpleAction *action, GVariant *parameter, gpointer app)
{
	gs_shell_show_prefs (GS_APPLICATION (app)->shell);
}

static void
about_activated (GSimpleAction *action,
		 GVariant      *parameter,
		 gpointer       user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);
	const gchar *developers[] = {
		"Richard Hughes",
		"Matthias Clasen",
		"Kalev Lember",
		"Allan Day",
		"Ryan Lerch",
		"William Jon McCann",
		"Milan Crha",
		"Joaquim Rocha",
		"Robert Ancell",
		"Philip Withnall",
		NULL
	};

	const gchar *designers[] = {
		"Allan Day",
		"Jakub Steiner",
		"William Jon McCann",
		"Tobias Bernard",
		NULL
	};

	const gchar *fork_developers[] = {
		"Jake White",
		"Eren Seymen",
		NULL
	};

	g_autofree gchar *copyright_text = g_strdup_printf (_("Copyright \xc2\xa9 2016–%d GNOME Software contributors"), CODE_COPYRIGHT_YEAR);
	AdwAboutDialog *dialog = ADW_ABOUT_DIALOG (adw_about_dialog_new ());

	/* The desktop calls the app "Software", like the Software it takes
	 * the place of; this dialog is where people see which one they run.
	 * No developer name, as the fork is not made by the GNOME project. */
	g_object_set (dialog,
		      "application-name", "Software Next",
		      "application-icon", APPLICATION_ID,
		      "version", get_version(),
		      "comments", "Software Next is an unofficial and experimental fork of GNOME Software. "
		                  "Please report problems to this project, not to the GNOME Software developers.",
		      "website", "https://gitlab.gnome.org/user_c1a5830a/gnome-software-next",
		      "issue-url", "https://gitlab.gnome.org/user_c1a5830a/gnome-software-next/-/issues",
		      "developers", developers,
		      "designers", designers,
		      "copyright", copyright_text,
		      "license-type", GTK_LICENSE_GPL_2_0,
		      "translator-credits", _("translator-credits"),
		      NULL);
	adw_about_dialog_add_credit_section (dialog, "Software Next", fork_developers);
	adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (app->main_window));
}

static void
cancel_trigger_failed_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);
	g_autoptr(GError) error = NULL;
	if (!gs_plugin_loader_job_process_finish (app->plugin_loader, res, NULL, &error)) {
		g_warning ("failed to cancel trigger: %s", error->message);
		return;
	}
}

static void
reboot_failed_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;

	/* get result */
	if (gs_utils_invoke_reboot_finish (source, res, &error))
		return;

	if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug ("Calling reboot had been cancelled");
	else if (error != NULL)
		g_warning ("Calling reboot failed: %s", error->message);

	/* cancel trigger */
	plugin_job = gs_plugin_job_cancel_offline_update_new (GS_PLUGIN_CANCEL_OFFLINE_UPDATE_FLAGS_NONE);
	gs_plugin_loader_job_process_async (app->plugin_loader, plugin_job,
					    app->cancellable,
					    cancel_trigger_failed_cb,
					    app);
}

static void
reboot_activated (GSimpleAction *action,
		   GVariant      *parameter,
		   gpointer       data)
{
	gs_utils_invoke_reboot_async (NULL, NULL, NULL);
}

static void
plugin_jobs_idle_cb (GObject *source_object,
		     GAsyncResult *result,
		     gpointer user_data)
{
	g_autoptr(GsApplication) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!gs_plugin_loader_wait_until_idle_finish (GS_PLUGIN_LOADER (source_object), result, &error))
		g_warning ("Failed to shutdown jobs: %s", error->message);
	else
		g_debug ("Plugin jobs finished, going to quit the application.");

	if (self->restart_requested) {
		exit (EXIT_STATUS_RESTART_REQUIRED);
	}

	g_application_quit (G_APPLICATION (self));
}

static void
shutdown_activated (GSimpleAction *action,
		    GVariant      *parameter,
		    gpointer       data)
{
	GsApplication *self = GS_APPLICATION (data);

	g_debug ("Initiating shutdown of the plugin jobs from %s()", G_STRFUNC);
	gs_plugin_loader_wait_until_idle_async (self->plugin_loader, NULL, plugin_jobs_idle_cb, g_object_ref (self));
}

static void
restart_activated (GSimpleAction *action,
		   GVariant      *parameter,
		   gpointer       data)
{
	GsApplication *self = GS_APPLICATION (data);
	gboolean window_visible = gtk_widget_get_visible (GTK_WIDGET (self->main_window));
	
	gs_shell_set_restore_after_restart (GS_SHELL (self->main_window), window_visible);
	self->restart_requested = TRUE;

	shutdown_activated (action, parameter, data);
}

static void offline_update_get_app_cb (GObject      *source_object,
                                       GAsyncResult *result,
                                       gpointer      user_data);
static void offline_update_cb (GsPluginLoader *plugin_loader,
                               GAsyncResult   *res,
                               GsApplication  *app);

static void
reboot_and_install (GSimpleAction *action,
		    GVariant      *parameter,
		    gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);

	gs_plugin_loader_get_system_app_async (app->plugin_loader, app->cancellable,
					       offline_update_get_app_cb, app);
}

static void
offline_update_get_app_cb (GObject      *source_object,
                           GAsyncResult *result,
                           gpointer      user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);
	g_autoptr(GsApp) system_app = NULL;
	g_autoptr(GsAppList) list = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GError) local_error = NULL;

	system_app = gs_plugin_loader_get_system_app_finish (app->plugin_loader,
							     result,
							     &local_error);

	if (system_app == NULL) {
		g_warning ("Failed to trigger offline update: %s", local_error->message);
		return;
	}

	list = gs_app_list_new ();
	gs_app_list_add (list, system_app);

	plugin_job = gs_plugin_job_update_apps_new (list, GS_PLUGIN_UPDATE_APPS_FLAGS_NO_DOWNLOAD);
	gs_plugin_loader_job_process_async (app->plugin_loader, plugin_job,
					    app->cancellable,
					    (GAsyncReadyCallback) offline_update_cb,
					    app);
}

static void
offline_update_cb (GsPluginLoader *plugin_loader,
		   GAsyncResult *res,
		   GsApplication *app)
{
	g_autoptr(GError) error = NULL;
	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, NULL, &error)) {
		g_warning ("Failed to trigger offline update: %s", error->message);
		return;
	}

	gs_utils_invoke_reboot_async (NULL, reboot_failed_cb, app);
}

static void
quit_activated (GSimpleAction *action,
		GVariant      *parameter,
		gpointer       user_data)
{
	GsApplication *self = GS_APPLICATION (user_data);
	GApplicationFlags flags;
	GList *windows;
	GtkWidget *window;

	flags = g_application_get_flags (G_APPLICATION (self));

	if (flags & G_APPLICATION_IS_SERVICE) {
		windows = gtk_application_get_windows (GTK_APPLICATION (self));
		if (windows) {
			window = windows->data;
			gtk_widget_set_visible (window, FALSE);
		}

		return;
	}

	g_debug ("Initiating shutdown of the plugin jobs from %s()", G_STRFUNC);
	gs_plugin_loader_wait_until_idle_async (self->plugin_loader, NULL, plugin_jobs_idle_cb, g_object_ref (self));
}

static void
activate_on_shell_loaded_cb (GsActivationHelper *helper)
{
	GsApplication *app = helper->app;

	g_action_activate (G_ACTION (helper->action), helper->action_param);

	g_signal_handlers_disconnect_by_data (app->shell, helper);
	gs_activation_helper_free (helper);
}

static void
set_mode_activated (GSimpleAction *action,
		    GVariant      *parameter,
		    gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *mode;

	gs_application_present_window (app, NULL);

	gs_shell_reset_state (app->shell);

	mode = g_variant_get_string (parameter, NULL);
	if (g_strcmp0 (mode, "updates") == 0) {
		gs_shell_set_mode (app->shell, GS_SHELL_MODE_UPDATES);
	} else if (g_strcmp0 (mode, "installed") == 0) {
		gs_shell_set_mode (app->shell, GS_SHELL_MODE_INSTALLED);
	} else if (g_strcmp0 (mode, "overview") == 0) {
		gs_shell_set_mode (app->shell, GS_SHELL_MODE_OVERVIEW);
	} else if (g_strcmp0 (mode, "updated") == 0) {
		gs_shell_set_mode (app->shell, GS_SHELL_MODE_UPDATES);
		gs_shell_show_installed_updates (app->shell);
	} else {
		g_warning ("Mode '%s' not recognised", mode);
	}
}

static void
refresh_updates_activated (GSimpleAction *action,
                           GVariant      *parameter,
                           void          *user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);

	gs_application_present_window (app, NULL);
	gs_shell_refresh_updates (app->shell);
}

static void
search_activated (GSimpleAction *action,
		  GVariant      *parameter,
		  gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *search;

	gs_application_present_window (app, NULL);

	search = g_variant_get_string (parameter, NULL);
	gs_shell_reset_state (app->shell);
	gs_shell_show_search (app->shell, search);
}

/* GNOME Shell asks for the details of an app by the desktop ID of the
 * launcher it was opened from. The AppStream data of an app often lists only
 * its main launcher: LibreOffice does not list those of Writer or Calc, so
 * nothing is found for them. Flatpak names the app of every launcher it
 * exports in X-Flatpak, which is looked up instead. */
typedef struct {
	GsApplication	*app;
	gchar		*desktop_id;  /* (nullable), unset once its Flatpak app was looked for */
} LaunchableDetailsHelper;

static void
launchable_details_helper_free (LaunchableDetailsHelper *helper)
{
	g_free (helper->desktop_id);
	g_free (helper);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (LaunchableDetailsHelper, launchable_details_helper_free)

static void find_launchable_details (GsApplication *app,
				     const gchar   *keyword,
				     const gchar   *desktop_id);

static void
show_no_details (GsApplication *app)
{
	gs_shell_set_mode (app->shell, GS_SHELL_MODE_OVERVIEW);
	gs_shell_show_notification (app->shell,
				    /* TRANSLATORS: we tried to show an app that did not exist */
				    _("Sorry! There are no details for that application."));
}

static void
get_flatpak_app_id_thread_cb (GTask        *task,
			      gpointer      source_object,
			      gpointer      task_data,
			      GCancellable *cancellable)
{
	const gchar *desktop_id = task_data;
	g_autoptr(GDesktopAppInfo) app_info = gs_utils_get_desktop_app_info (desktop_id);

	g_task_return_pointer (task,
			       app_info != NULL ? g_desktop_app_info_get_string (app_info, "X-Flatpak") : NULL,
			       g_free);
}

static void
_flatpak_app_id_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	GsApplication *app = GS_APPLICATION (source);
	g_autofree gchar *flatpak_id = NULL;
	g_autoptr(GError) error = NULL;

	flatpak_id = g_task_propagate_pointer (G_TASK (res), &error);
	if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (flatpak_id == NULL) {
		show_no_details (app);
		return;
	}

	g_debug ("no details for launcher, trying its Flatpak app %s", flatpak_id);
	find_launchable_details (app, flatpak_id, NULL);
}

static void
_search_launchable_details_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	GsApp *a;
	g_autoptr(LaunchableDetailsHelper) helper = user_data;
	GsApplication *app = helper->app;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJobListApps) list_apps_job = NULL;
	GsAppList *list;

	if (!gs_plugin_loader_job_process_finish (app->plugin_loader, res, (GsPluginJob **) &list_apps_job, &error)) {
		g_warning ("failed to find application: %s", error->message);
		return;
	}

	list = gs_plugin_job_list_apps_get_result_list (list_apps_job);

	if (gs_app_list_length (list) == 0) {
		g_autoptr(GTask) task = NULL;

		if (helper->desktop_id == NULL) {
			show_no_details (app);
			return;
		}

		/* reading the launcher is file I/O */
		task = g_task_new (app, app->cancellable, _flatpak_app_id_cb, NULL);
		g_task_set_source_tag (task, _search_launchable_details_cb);
		g_task_set_task_data (task, g_steal_pointer (&helper->desktop_id), g_free);
		g_task_run_in_thread (task, get_flatpak_app_id_thread_cb);
		return;
	}
	a = gs_app_list_index (list, 0);
	gs_shell_reset_state (app->shell);
	gs_shell_show_app (app->shell, a);
}

/* Shows the app found for @keyword, or else, with a @desktop_id, the
 * Flatpak app of that launcher */
static void
find_launchable_details (GsApplication *app,
			 const gchar   *keyword,
			 const gchar   *desktop_id)
{
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[] = { keyword, NULL };
	LaunchableDetailsHelper *helper;

	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  "dedupe-flags", GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED |
						  GS_APP_LIST_FILTER_FLAG_KEY_ID_PROVIDES,
				  "sort-func", gs_utils_app_sort_match_value,
				  "license-type", gs_shell_get_query_license_type (app->shell),
				  "developer-verified-type", gs_shell_get_query_developer_verified_type (app->shell),
				  NULL);
	plugin_job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);

	helper = g_new0 (LaunchableDetailsHelper, 1);
	helper->app = app;
	helper->desktop_id = g_strdup (desktop_id);
	gs_plugin_loader_job_process_async (app->plugin_loader, plugin_job,
					    app->cancellable,
					    _search_launchable_details_cb,
					    helper);
}

static void
gs_application_app_to_show_created_cb (GObject *source_object,
				       GAsyncResult *result,
				       gpointer user_data)
{
	GsApplication *gs_app = user_data;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GError) error = NULL;

	app = gs_plugin_loader_app_create_finish (GS_PLUGIN_LOADER (source_object), result, &error);
	if (app == NULL) {
		if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
		    !g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED))
			g_warning ("Failed to create application: %s", error->message);
	} else {
		g_return_if_fail (GS_IS_APPLICATION (gs_app));

		gs_shell_reset_state (gs_app->shell);
		gs_shell_show_app (gs_app->shell, app);
	}
}

static void
details_activated (GSimpleAction *action,
		   GVariant      *parameter,
		   gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *id;
	const gchar *search;

	gs_application_present_window (app, NULL);

	g_variant_get (parameter, "(&s&s)", &id, &search);
	g_debug ("trying to activate %s:%s for details", id, search);
	if (search != NULL && search[0] != '\0') {
		gs_shell_reset_state (app->shell);
		gs_shell_show_search_result (app->shell, id, search);
	} else {
		g_autofree gchar *data_id = NULL;

		data_id = gs_utils_unique_id_compat_convert (id);
		if (data_id != NULL) {
			gs_plugin_loader_app_create_async (app->plugin_loader, data_id, app->cancellable,
				gs_application_app_to_show_created_cb, app);
			return;
		}

		/* find by launchable */
		find_launchable_details (app, id, id);
	}
}

static void
details_pkg_activated (GSimpleAction *action,
		       GVariant      *parameter,
		       gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *name;
	const gchar *plugin_name;
	g_autoptr (GsApp) a = NULL;

	gs_application_present_window (app, NULL);

	g_variant_get (parameter, "(&s&s)", &name, &plugin_name);
	a = gs_app_new (NULL);
	gs_app_add_source (a, name);
	if (strcmp (plugin_name, "") != 0) {
		GsPlugin *plugin = gs_plugin_loader_find_plugin (app->plugin_loader, plugin_name);
		gs_app_set_management_plugin (a, plugin);
	}

	gs_shell_reset_state (app->shell);
	gs_shell_show_app (app->shell, a);
}

static void
details_url_activated (GSimpleAction *action,
		       GVariant      *parameter,
		       gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *url;
	g_autoptr (GsApp) a = NULL;

	gs_application_present_window (app, NULL);

	g_variant_get (parameter, "(&s)", &url);

	/* this is only used as a wrapper to transport the URL to
	 * the gs_shell_change_mode() function -- not in the GsAppList */
	a = gs_app_new (NULL);
	gs_app_set_metadata (a, "GnomeSoftware::from-url", url);
	gs_shell_reset_state (app->shell);
	gs_shell_show_app (app->shell, a);
}

typedef struct {
	GWeakRef gs_app_weakref;
	gchar *data_id;
	GsShellInteraction interaction;
} InstallActivatedHelper;

static void
gs_application_app_to_install_created_cb (GObject *source_object,
					  GAsyncResult *result,
					  gpointer user_data)
{
	InstallActivatedHelper *helper = user_data;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GError) error = NULL;

	app = gs_plugin_loader_app_create_finish (GS_PLUGIN_LOADER (source_object), result, &error);
	if (app == NULL) {
		if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
		    !g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED))
			g_warning ("Failed to create application '%s': %s", helper->data_id, error->message);
	} else {
		g_autoptr(GsApplication) gs_app = NULL;

		gs_app = g_weak_ref_get (&helper->gs_app_weakref);
		if (gs_app != NULL) {
			gs_shell_reset_state (gs_app->shell);
			gs_shell_install (gs_app->shell, app, helper->interaction);
		}
	}

	g_weak_ref_clear (&helper->gs_app_weakref);
	g_free (helper->data_id);
	g_slice_free (InstallActivatedHelper, helper);
}

static void
install_activated (GSimpleAction *action,
		   GVariant      *parameter,
		   gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *id;
	GsShellInteraction interaction;
	InstallActivatedHelper *helper;
	g_autofree gchar *data_id = NULL;

	g_variant_get (parameter, "(&su)", &id, &interaction);
	data_id = gs_utils_unique_id_compat_convert (id);
	if (data_id == NULL) {
		g_warning ("Need to use a valid unique-id: %s", id);
		return;
	}

	if (interaction == GS_SHELL_INTERACTION_FULL)
		gs_application_present_window (app, NULL);

	helper = g_slice_new0 (InstallActivatedHelper);
	g_weak_ref_init (&helper->gs_app_weakref, app);
	helper->data_id = g_strdup (data_id);
	helper->interaction = interaction;

	gs_plugin_loader_app_create_async (app->plugin_loader, data_id, app->cancellable,
		gs_application_app_to_install_created_cb, helper);
}

typedef struct {
	GWeakRef gs_application_weakref;
	gchar *data_id;
} UninstallActivatedHelper;

static void
gs_application_app_to_uninstall_created_cb (GObject *source_object,
					    GAsyncResult *result,
					    gpointer user_data)
{
	UninstallActivatedHelper *helper = user_data;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr (GsApplication) self = g_weak_ref_get (&helper->gs_application_weakref);

	app = gs_plugin_loader_app_create_finish (GS_PLUGIN_LOADER (source_object), result, &error);

	if (app == NULL) {
		if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
		    !g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED)) {
			g_warning ("Failed to create application '%s': %s", helper->data_id, error->message);
		}
	} else {
		if (self != NULL) {
			gs_shell_reset_state (self->shell);
			gs_shell_uninstall (self->shell, app);
		}
	}

	g_weak_ref_clear (&helper->gs_application_weakref);
	g_free (helper->data_id);
}


static void
uninstall_activated (GSimpleAction *action,
		     GVariant	   *parameter,
		     gpointer	   data)
{
	GsApplication *self = GS_APPLICATION (data);
	const gchar *id;
	g_autofree gchar *data_id = NULL;
	UninstallActivatedHelper *helper;

	g_variant_get (parameter, "&s", &id);

	data_id = gs_utils_unique_id_compat_convert (id);
	if (data_id == NULL) {
		g_warning ("Need to use a valid unique-id: %s", id);
		return;
	}

	gs_application_present_window (self, NULL);

	helper = g_slice_new0 (UninstallActivatedHelper);
	g_weak_ref_init (&helper->gs_application_weakref, self);
	helper->data_id = g_strdup (data_id);

	gs_plugin_loader_app_create_async (self->plugin_loader, data_id, self->cancellable,
		gs_application_app_to_uninstall_created_cb, helper);
}

static GFile *
_copy_file_to_cache (GFile *file_src, GError **error)
{
	g_autoptr(GFile) file_dest = NULL;
	g_autofree gchar *cache_dir = NULL;
	g_autofree gchar *cache_fn = NULL;
	g_autofree gchar *basename = NULL;

	/* get destination location */
	cache_dir = g_dir_make_tmp ("gnome-software-XXXXXX", error);
	if (cache_dir == NULL)
		return NULL;
	basename = g_file_get_basename (file_src);
	cache_fn = g_build_filename (cache_dir, basename, NULL);

	/* copy file to cache */
	file_dest = g_file_new_for_path (cache_fn);
	if (!g_file_copy (file_src, file_dest,
			  G_FILE_COPY_OVERWRITE,
			  NULL, /* cancellable */
			  NULL, NULL, /* progress */
			  error)) {
		return NULL;
	}
	return g_steal_pointer (&file_dest);
}

static void
filename_activated (GSimpleAction *action,
		    GVariant      *parameter,
		    gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *filename;
	g_autoptr(GFile) file = NULL;

	g_variant_get (parameter, "(&s)", &filename);

	/* this could go away at any moment, so make a local copy */
	if (g_str_has_prefix (filename, "/tmp") ||
	    g_str_has_prefix (filename, "/var/tmp")) {
		g_autoptr(GError) error = NULL;
		g_autoptr(GFile) file_src = g_file_new_for_path (filename);
		file = _copy_file_to_cache (file_src, &error);
		if (file == NULL) {
			g_warning ("failed to copy file, falling back to %s: %s",
				   filename, error->message);
			file = g_file_new_for_path (filename);
		}
	} else {
		file = g_file_new_for_path (filename);
	}
	gs_shell_reset_state (app->shell);
	gs_shell_show_local_file (app->shell, file);
}

static void
show_metainfo_activated (GSimpleAction *action,
			 GVariant      *parameter,
			 gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *filename;
	g_autoptr(GFile) file = NULL;

	g_variant_get (parameter, "(^&ay)", &filename);

	file = g_file_new_for_path (filename);

	gs_shell_reset_state (app->shell);
	gs_shell_show_metainfo (app->shell, file);
}

static void
launch_activated (GSimpleAction *action,
		  GVariant      *parameter,
		  gpointer       data)
{
	GsApplication *self = GS_APPLICATION (data);
	GsApp *app = NULL;
	const gchar *id, *management_plugin_name;
	GsAppList *list;
	g_autoptr(GsPluginJob) search_job = NULL;
	g_autoptr(GsPluginJob) launch_job = NULL;
	g_autoptr(GError) error = NULL;
	guint ii, len;
	GsPlugin *management_plugin;
	g_autoptr(GsAppQuery) query = NULL;
	const gchar *keywords[2] = { NULL, };

	g_variant_get (parameter, "(&s&s)", &id, &management_plugin_name);

	keywords[0] = id;
	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS |
							  GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME,
				  "dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
				  "sort-func", gs_utils_app_sort_match_value,
				  "license-type", gs_shell_get_query_license_type (self->shell),
				  "developer-verified-type", gs_shell_get_query_developer_verified_type (self->shell),
				  NULL);
	search_job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	gs_plugin_loader_job_process (self->plugin_loader, search_job, self->cancellable, &error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (search_job));
	if (!list) {
		g_warning ("Failed to search for application '%s' (from '%s'): %s", id, management_plugin_name, error ? error->message : "Unknown error");
		return;
	}

	management_plugin = gs_plugin_loader_find_plugin (self->plugin_loader, management_plugin_name);

	len = gs_app_list_length (list);
	for (ii = 0; ii < len && !app; ii++) {
		GsApp *list_app = gs_app_list_index (list, ii);

		if (gs_app_is_installed (list_app) &&
		    gs_app_has_management_plugin (list_app, management_plugin))
			app = list_app;
	}

	if (!app) {
		g_warning ("Did not find application '%s' from '%s'", id, management_plugin_name);
		return;
	}

	launch_job = gs_plugin_job_launch_new (app, GS_PLUGIN_LAUNCH_FLAGS_NONE);
	if (!gs_plugin_loader_job_process (self->plugin_loader, launch_job, self->cancellable, &error)) {
		g_warning ("Failed to launch app: %s", error->message);
		return;
	}
}

static void
show_offline_updates_error (GSimpleAction *action,
			    GVariant      *parameter,
			    gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);

	gs_application_present_window (app, NULL);

	gs_shell_reset_state (app->shell);
	gs_shell_set_mode (app->shell, GS_SHELL_MODE_UPDATES);
	gs_update_monitor_show_error (app->update_monitor, app->main_window);
}

static void
autoupdate_activated (GSimpleAction *action, GVariant *parameter, gpointer data)
{
	GsApplication *app = GS_APPLICATION (data);
	gs_shell_reset_state (app->shell);
	gs_shell_set_mode (app->shell, GS_SHELL_MODE_UPDATES);
	gs_update_monitor_autoupdate (app->update_monitor);
}

static void
install_resources_activated (GSimpleAction *action,
                             GVariant      *parameter,
                             gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *mode;
	const gchar *startup_id;
	const gchar *desktop_id;
	const gchar *ident;
	g_autofree gchar **resources = NULL;

	g_variant_get (parameter, "(&s^a&s&s&s&s)", &mode, &resources, &startup_id, &desktop_id, &ident);

	gs_application_present_window (app, startup_id);

	gs_shell_reset_state (app->shell);
	gs_shell_show_extras_search (app->shell, mode, resources, desktop_id, ident);
}

static void
verbose_activated (GSimpleAction *action,
		   GVariant      *parameter,
		   gpointer       data)
{
	GsApplication *app = GS_APPLICATION (data);
	gs_debug_set_verbose (app->debug, TRUE);
}

static GActionEntry actions[] = {
	{ "about", about_activated, NULL, NULL, NULL },
	{ "quit", quit_activated, NULL, NULL, NULL },
	{ "verbose", verbose_activated, NULL, NULL, NULL },
	{ "nop", NULL, NULL, NULL }
};

static GActionEntry actions_after_loading[] = {
	{ "reboot-and-install", reboot_and_install, NULL, NULL, NULL },
	{ "reboot", reboot_activated, NULL, NULL, NULL },
	{ "restart", restart_activated, NULL, NULL, NULL },
	{ "shutdown", shutdown_activated, NULL, NULL, NULL },
	{ "launch", launch_activated, "(ss)", NULL, NULL },
	{ "show-offline-update-error", show_offline_updates_error, NULL, NULL, NULL },
	{ "autoupdate", autoupdate_activated, NULL, NULL, NULL },
	{ "sources", sources_activated, NULL, NULL, NULL },
	{ "prefs", prefs_activated, NULL, NULL, NULL },
	{ "set-mode", set_mode_activated, "s", NULL, NULL },
	{ "search", search_activated, "s", NULL, NULL },
	{ "details", details_activated, "(ss)", NULL, NULL },
	{ "details-pkg", details_pkg_activated, "(ss)", NULL, NULL },
	{ "details-url", details_url_activated, "(s)", NULL, NULL },
	{ "install", install_activated, "(su)", NULL, NULL },
	{ "uninstall", uninstall_activated, "s", NULL, NULL },
	{ "filename", filename_activated, "(s)", NULL, NULL },
	{ "install-resources", install_resources_activated, "(sassss)", NULL, NULL },
	{ "show-metainfo", show_metainfo_activated, "(ay)", NULL, NULL },
	{ "refresh-updates", refresh_updates_activated, NULL, NULL, NULL },
	{ "nop", NULL, NULL, NULL }
};

static void
gs_application_update_software_sources_presence (GApplication *self)
{
	GsApplication *app = GS_APPLICATION (self);
	GSimpleAction *action;
	gboolean enable_sources;

	action = G_SIMPLE_ACTION (g_action_map_lookup_action (G_ACTION_MAP (self),
							      "sources"));
	enable_sources = g_settings_get_boolean (app->settings,
						 ENABLE_REPOS_DIALOG_CONF_KEY);
	g_simple_action_set_enabled (action, enable_sources);
}

static void
gs_application_settings_changed_cb (GApplication *self,
				    const gchar *key,
				    gpointer data)
{
	if (g_strcmp0 (key, ENABLE_REPOS_DIALOG_CONF_KEY) == 0) {
		gs_application_update_software_sources_presence (self);
	}
}

static void
wrapper_action_activated_cb (GSimpleAction *action,
			     GVariant	   *parameter,
			     gpointer	    data)
{
	GsApplication *app = GS_APPLICATION (data);
	const gchar *action_name = g_action_get_name (G_ACTION (action));
	GAction *real_action = g_action_map_lookup_action (G_ACTION_MAP (app->action_map),
							   action_name);

	if (!gs_application_is_shell_loaded (app)) {
		GsActivationHelper *helper = gs_activation_helper_new (app,
								       G_SIMPLE_ACTION (real_action),
								       parameter);

		g_signal_connect_swapped (app->shell, "loaded",
					  G_CALLBACK (activate_on_shell_loaded_cb), helper);
		return;
	}

	g_action_activate (real_action, parameter);
}

static void
gs_application_add_wrapper_actions (GApplication *application)
{
	GsApplication *app = GS_APPLICATION (application);
	GActionMap *map = NULL;

	app->action_map = g_simple_action_group_new ();
	map = G_ACTION_MAP (app->action_map);

	/* add the real actions to a different map and add wrapper actions to the
	 * application instead; the wrapper actions will call the real ones but
	 * after the "loading state" has finished */

	g_action_map_add_action_entries (G_ACTION_MAP (map), actions_after_loading,
					 G_N_ELEMENTS (actions_after_loading),
					 application);

	for (guint i = 0; i < G_N_ELEMENTS (actions_after_loading); ++i) {
		const GActionEntry *entry = &actions_after_loading[i];
		GAction *action = g_action_map_lookup_action (map, entry->name);
		g_autoptr (GSimpleAction) simple_action = NULL;

		simple_action = g_simple_action_new (g_action_get_name (action),
						     g_action_get_parameter_type (action));
		g_signal_connect (simple_action, "activate",
				  G_CALLBACK (wrapper_action_activated_cb),
				  application);
		g_object_bind_property (simple_action, "enabled", action,
					"enabled", G_BINDING_DEFAULT);
		g_action_map_add_action (G_ACTION_MAP (application),
					 G_ACTION (simple_action));
	}
}

#ifdef __GLIBC__
static void
idle_trim_thread_cb (GTask        *task,
		     gpointer      source_object,
		     gpointer      task_data,
		     GCancellable *cancellable)
{
	gint64 start = g_get_monotonic_time ();
	gboolean released = malloc_trim (0);

	g_debug ("idle heap trim %s memory in %" G_GINT64_FORMAT " µs",
		 released ? "released" : "released no", g_get_monotonic_time () - start);
	g_task_return_boolean (task, TRUE);
}

/* The store has been idle for IDLE_TRIM_DELAY_SECONDS: trims the heap on a
 * worker thread, as a trim takes a few milliseconds */
static gboolean
gs_application_idle_trim_cb (gpointer user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);
	GsStore *store = gs_plugin_loader_get_store (app->plugin_loader);
	g_autoptr(GTask) task = NULL;

	app->idle_trim_id = 0;

	/* the commit of the job's end schedules the trim again */
	if (gs_state_get_n_jobs (gs_store_get_state (store)) > 0)
		return G_SOURCE_REMOVE;

	task = g_task_new (NULL, NULL, NULL, NULL);
	g_task_set_source_tag (task, gs_application_idle_trim_cb);
	g_task_run_in_thread (task, idle_trim_thread_cb);

	return G_SOURCE_REMOVE;
}

/* Every commit puts the trim off: it runs once the store stops changing,
 * and not again until something changed */
static void
gs_application_store_committed_cb (GsStore  *store,
				   gpointer  commit,
				   gpointer  user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);

	g_clear_handle_id (&app->idle_trim_id, g_source_remove);
	app->idle_trim_id = g_timeout_add_seconds (IDLE_TRIM_DELAY_SECONDS,
						   gs_application_idle_trim_cb, app);
}
#endif

static void startup_cb (GObject      *source_object,
                        GAsyncResult *result,
                        gpointer      user_data);

/* As a Flatpak, Software starts with an empty cache of its own, and would
 * download every icon again which the Software of the system has already
 * downloaded. Copy those once, beside the downloads of the first start;
 * icons which are already there are kept. */
static void
seed_icon_cache_thread_cb (GTask        *task,
			   gpointer      source_object,
			   gpointer      task_data,
			   GCancellable *cancellable)
{
	const gchar *host_cache_dir = g_getenv ("HOST_XDG_CACHE_HOME");
	g_autofree gchar *host_icons_dir = NULL;
	g_autofree gchar *icons_dir = g_build_filename (g_get_user_cache_dir (), "gnome-software", "icons", NULL);
	g_autofree gchar *stamp = g_build_filename (g_get_user_cache_dir (), "gnome-software", "icons-seeded", NULL);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	guint n_copied = 0;

	if (g_file_test (stamp, G_FILE_TEST_EXISTS))
		return;

	if (host_cache_dir != NULL && *host_cache_dir != '\0')
		host_icons_dir = g_build_filename (host_cache_dir, "gnome-software", "icons", NULL);
	else
		host_icons_dir = g_build_filename (g_get_home_dir (), ".cache", "gnome-software", "icons", NULL);

	dir = g_dir_open (host_icons_dir, 0, NULL);
	if (dir != NULL && g_mkdir_with_parents (icons_dir, 0755) == 0) {
		while ((name = g_dir_read_name (dir)) != NULL) {
			g_autofree gchar *source_path = g_build_filename (host_icons_dir, name, NULL);
			g_autofree gchar *dest_path = g_build_filename (icons_dir, name, NULL);
			g_autoptr(GFile) source = g_file_new_for_path (source_path);
			g_autoptr(GFile) dest = g_file_new_for_path (dest_path);

			if (g_cancellable_is_cancelled (cancellable))
				return;
			/* without G_FILE_COPY_OVERWRITE, downloaded icons stay */
			if (g_file_copy (source, dest, G_FILE_COPY_ALL_METADATA, cancellable, NULL, NULL, NULL))
				n_copied++;
		}
	}

	g_debug ("Copied %u icons from %s", n_copied, host_icons_dir);
	g_file_set_contents (stamp, "", 0, NULL);
}

static void
gs_application_seed_icon_cache (GsApplication *app)
{
	g_autoptr(GTask) task = NULL;

	if (!gs_utils_is_sandboxed ())
		return;

	task = g_task_new (app, app->cancellable, NULL, NULL);
	g_task_set_source_tag (task, gs_application_seed_icon_cache);
	g_task_set_priority (task, G_PRIORITY_LOW);
	g_task_run_in_thread (task, seed_icon_cache_thread_cb);
}

static void
gs_application_startup (GApplication *application)
{
	GSettings *settings;
	GsApplication *app = GS_APPLICATION (application);
	g_auto(GStrv) plugin_blocklist = NULL;
	g_auto(GStrv) plugin_allowlist = NULL;
	const gchar *tmp;

	G_APPLICATION_CLASS (gs_application_parent_class)->startup (application);

	gs_application_add_wrapper_actions (application);

	/* in a Flatpak, the icons of the apps of the host, which are looked
	 * up by name, are only in the host's /usr */
	if (gs_utils_is_sandboxed ()) {
		GtkIconTheme *theme = gtk_icon_theme_get_for_display (gdk_display_get_default ());
		g_autofree gchar *icons = g_build_filename (gs_utils_get_host_datadir (), "icons", NULL);
		g_autofree gchar *pixmaps = g_build_filename (gs_utils_get_host_datadir (), "pixmaps", NULL);

		gtk_icon_theme_add_search_path (theme, icons);
		gtk_icon_theme_add_search_path (theme, pixmaps);
	}

	g_action_map_add_action_entries (G_ACTION_MAP (application),
					 actions, G_N_ELEMENTS (actions),
					 application);

	/* allow for debugging */
	tmp = g_getenv ("GNOME_SOFTWARE_PLUGINS_BLOCKLIST");
	if (tmp != NULL)
		plugin_blocklist = g_strsplit (tmp, ",", -1);
	tmp = g_getenv ("GNOME_SOFTWARE_PLUGINS_ALLOWLIST");
	if (tmp != NULL)
		plugin_allowlist = g_strsplit (tmp, ",", -1);

#ifdef ENABLE_UI_TRACE
	gs_ui_trace_early_init ();
#endif

	app->plugin_loader = gs_plugin_loader_new (g_application_get_dbus_connection (application), NULL);
	if (g_file_test (LOCALPLUGINDIR, G_FILE_TEST_EXISTS))
		gs_plugin_loader_add_location (app->plugin_loader, LOCALPLUGINDIR);
#ifdef __GLIBC__
	app->store_committed_handler_id = g_signal_connect (gs_plugin_loader_get_store (app->plugin_loader),
							    "committed",
							    G_CALLBACK (gs_application_store_committed_cb),
							    app);
#endif

	/* The providers are created in dbus_register(), which is not run
	 * when there is no session bus */
	if (app->search_provider != NULL)
		gs_shell_search_provider_setup (app->search_provider, app->plugin_loader);
	if (app->offline_updates_provider != NULL)
		gs_software_offline_updates_provider_setup (app->offline_updates_provider, app->plugin_loader);

	app->dbus_helper = gs_dbus_helper_new (g_application_get_dbus_connection (application));

	settings = g_settings_new ("org.gnome.software");
	app->settings = settings;
	g_signal_connect_swapped (settings, "changed",
				  G_CALLBACK (gs_application_settings_changed_cb),
				  application);

	/* setup UI */
	app->shell = gs_shell_new ();
	app->cancellable = g_cancellable_new ();

	gs_application_seed_icon_cache (app);

	app->shell_loaded_handler_id = g_signal_connect (app->shell, "loaded",
							 G_CALLBACK (gs_application_shell_loaded_cb),
							 app);
	app->shell_notify_visible_handler_id = g_signal_connect (app->shell, "notify::visible",
								 G_CALLBACK (gs_application_shell_notify_visible_cb),
								 app);
	app->plugin_loader_notify_system_bus_connection_handler_id =
		g_signal_connect (app->plugin_loader, "notify::system-bus-connection",
				  G_CALLBACK (gs_application_plugin_loader_notify_system_bus_connection_cb),
				  app);

	app->main_window = GTK_WINDOW (app->shell);
	gtk_application_add_window (GTK_APPLICATION (app), app->main_window);

	gs_application_update_software_sources_presence (application);

	/* Remove possibly obsolete notifications */
	g_application_withdraw_notification (application, "installed");
	g_application_withdraw_notification (application, "restart-required");
	g_application_withdraw_notification (application, "updates-available");
	g_application_withdraw_notification (application, "updates-downloaded");
	g_application_withdraw_notification (application, "updates-installed");
	g_application_withdraw_notification (application, "upgrades-available");
	g_application_withdraw_notification (application, "upgrades-downloaded");
	g_application_withdraw_notification (application, "offline-updates");
	g_application_withdraw_notification (application, "eol");
	#ifdef ENABLE_DKMS
	g_application_withdraw_notification (application, "dkms-key-pending");
	#endif

	/* Set up the plugins. */
	gs_plugin_loader_setup_async (app->plugin_loader,
				      (const gchar * const *) plugin_allowlist,
				      (const gchar * const *) plugin_blocklist,
				      NULL,
				      startup_cb,
				      app);
}

static void
startup_cb (GObject      *source_object,
            GAsyncResult *result,
            gpointer      user_data)
{
	GsApplication *app = GS_APPLICATION (user_data);
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) local_error = NULL;

	if (!gs_plugin_loader_setup_finish (plugin_loader,
					    result,
					    &local_error)) {
		g_warning ("Failed to setup plugins: %s", local_error->message);
		exit (1);
	}

	/* show the priority of each plugin */
	gs_plugin_loader_dump_state (plugin_loader);

	app->update_monitor = gs_update_monitor_new (app, app->plugin_loader);

	/* Setup the shell only after the plugin loader finished its setup,
	   thus all plugins are loaded and ready for the jobs. */
	gs_shell_setup (app->shell, app->plugin_loader, app->cancellable);

#ifdef ENABLE_UI_TRACE
	gs_ui_trace_start (app->shell, app->plugin_loader);
#endif
}

static void
gs_application_activate (GApplication *application)
{
	GsApplication *app = GS_APPLICATION (application);

	if (gs_application_is_shell_loaded (app))
		gs_shell_set_mode (app->shell, GS_SHELL_MODE_OVERVIEW);

	gs_shell_activate (GS_APPLICATION (application)->shell);
}

static void
gs_application_constructed (GObject *object)
{
	GsApplication *self = GS_APPLICATION (object);

	G_OBJECT_CLASS (gs_application_parent_class)->constructed (object);

	/* This is needed when the the application's ID isn't
	 * org.gnome.Software, e.g. for the development profile (when
	 * `BUILD_PROFILE` is defined). Without this, icon resources can't
	 * be loaded appropriately. */
	g_application_set_resource_base_path (G_APPLICATION (self),
					      "/org/gnome/Software");

	/* Check on our construct-only properties */
	g_assert (self->debug != NULL);
}

static void
gs_application_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
	GsApplication *self = GS_APPLICATION (object);

	switch ((GsApplicationProperty) prop_id) {
	case PROP_DEBUG:
		g_value_set_object (value, self->debug);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_application_set_property (GObject      *object,
                             guint         prop_id,
                             const GValue *value,
                             GParamSpec   *pspec)
{
	GsApplication *self = GS_APPLICATION (object);

	switch ((GsApplicationProperty) prop_id) {
	case PROP_DEBUG:
		/* Construct only */
		g_assert (self->debug == NULL);
		self->debug = g_value_dup_object (value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_application_dispose (GObject *object)
{
	GsApplication *app = GS_APPLICATION (object);

	g_clear_object (&app->search_provider);
	g_clear_object (&app->offline_updates_provider);

	g_clear_signal_handler (&app->plugin_loader_notify_system_bus_connection_handler_id, app->plugin_loader);
	if (app->plugin_loader != NULL)
		g_clear_signal_handler (&app->store_committed_handler_id, gs_plugin_loader_get_store (app->plugin_loader));
	g_clear_handle_id (&app->idle_trim_id, g_source_remove);
	g_clear_object (&app->plugin_loader);

	g_clear_object (&app->update_monitor);
	g_clear_object (&app->dbus_helper);
	g_clear_object (&app->settings);
	g_clear_object (&app->action_map);
	g_clear_object (&app->debug);
	g_clear_pointer (&app->withdraw_notifications, g_hash_table_unref);

	G_OBJECT_CLASS (gs_application_parent_class)->dispose (object);
}

static GsShellInteraction
get_page_interaction_from_string (const gchar *interaction)
{
	if (g_strcmp0 (interaction, "notify") == 0)
		return GS_SHELL_INTERACTION_NOTIFY;
	else if (g_strcmp0 (interaction, "none") == 0)
		return GS_SHELL_INTERACTION_NONE;
	return GS_SHELL_INTERACTION_FULL;
}

static int
gs_application_handle_local_options (GApplication *app, GVariantDict *options)
{
	const gchar *id;
	const gchar *pkgname;
	const gchar *local_filename;
	const gchar *mode;
	const gchar *search;
	gint rc = -1;
	g_autoptr(GError) error = NULL;

	/* prefer local sources */
	if (g_variant_dict_contains (options, "prefer-local"))
		g_setenv ("GNOME_SOFTWARE_PREFER_LOCAL", "true", TRUE);

	if (g_variant_dict_contains (options, "version")) {
		g_print ("gnome-software %s\n", get_version());
		return 0;
	}

	/* As a Flatpak started by D-Bus activation, let the user unit run the
	 * service, so that it does not fail on a name owned outside it. */
	if ((g_application_get_flags (app) & G_APPLICATION_IS_SERVICE) &&
	    gs_background_service_redirect_activation ())
		return 0;

	/* As a Flatpak, until it runs in the background in place of the
	 * Software of the system, that one owns the name: run beside it,
	 * instead of only asking it to show its window. */
	if (gs_background_service_is_supported () &&
	    !(g_application_get_flags (app) & G_APPLICATION_IS_SERVICE) &&
	    !gs_background_service_is_installed ())
		g_application_set_flags (app, g_application_get_flags (app) | G_APPLICATION_NON_UNIQUE);

	if (!g_application_register (app, NULL, &error)) {
		g_printerr ("%s\n", error->message);
		return 1;
	}

	if (g_variant_dict_contains (options, "verbose")) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"verbose",
						NULL);
	}

	if (g_variant_dict_contains (options, "autoupdate")) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"autoupdate",
						NULL);
	}
	if (g_variant_dict_contains (options, "refresh-updates")) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"refresh-updates",
						NULL);
	}
	if (g_variant_dict_contains (options, "prefs")) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"prefs",
						NULL);
	}
	if (g_variant_dict_contains (options, "quit")) {
		GsApplication *self = GS_APPLICATION (app);
		if (!g_application_get_is_remote (app) && (self->shell == NULL || !gs_shell_is_running (self->shell))) {
			g_application_quit (app);
			g_debug ("Early exit due to --quit option");
			/* early exit, to not continue with setup, plugin initialization and so on */
			return 0;
		}
		/* The 'quit' command-line option shuts down everything,
		 * including the backend service */
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"shutdown",
						NULL);
		return 0;
	}

	if (g_variant_dict_lookup (options, "mode", "&s", &mode)) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"set-mode",
						g_variant_new_string (mode));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "search", "&s", &search)) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"search",
						g_variant_new_string (search));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "details", "&s", &id)) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"details",
						g_variant_new ("(ss)", id, ""));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "details-pkg", "&s", &pkgname)) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"details-pkg",
						g_variant_new ("(ss)", pkgname, ""));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "install", "&s", &id)) {
		GsShellInteraction interaction = GS_SHELL_INTERACTION_FULL;
		const gchar *str_interaction = NULL;

		if (g_variant_dict_lookup (options, "interaction", "&s",
					   &str_interaction))
			interaction = get_page_interaction_from_string (str_interaction);

		g_action_group_activate_action (G_ACTION_GROUP (app),
						"install",
						g_variant_new ("(su)", id,
							       interaction));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "uninstall", "&s", &id)) {
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"uninstall",
						g_variant_new_string (id));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "local-filename", "^&ay", &local_filename)) {
		g_autoptr(GFile) file = NULL;
		g_autofree gchar *absolute_filename = NULL;

		file = g_file_new_for_path (local_filename);
		absolute_filename = g_file_get_path (file);
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"filename",
						g_variant_new ("(s)", absolute_filename));
		rc = 0;
	} else if (g_variant_dict_lookup (options, "show-metainfo", "^&ay", &local_filename)) {
		g_autoptr(GFile) file = NULL;
		g_autofree gchar *absolute_filename = NULL;

		file = g_file_new_for_path (local_filename);
		absolute_filename = g_file_get_path (file);
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"show-metainfo",
						g_variant_new ("(^ay)", absolute_filename));
		rc = 0;
	}

	return rc;
}

static void
gs_application_open (GApplication  *application,
                     GFile        **files,
                     gint           n_files,
                     const gchar   *hint)
{
	GsApplication *app = GS_APPLICATION (application);
	gint i;

	for (i = 0; i < n_files; i++) {
		g_autofree gchar *str = g_file_get_uri (files[i]);
		g_action_group_activate_action (G_ACTION_GROUP (app),
						"details-url",
						g_variant_new ("(s)", str));
	}
}

static void
gs_application_class_init (GsApplicationClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GApplicationClass *application_class = G_APPLICATION_CLASS (klass);
	GtkApplicationClass *gtk_application_class = GTK_APPLICATION_CLASS (klass);

	object_class->constructed = gs_application_constructed;
	object_class->get_property = gs_application_get_property;
	object_class->set_property = gs_application_set_property;
	object_class->dispose = gs_application_dispose;

	application_class->startup = gs_application_startup;
	application_class->activate = gs_application_activate;
	application_class->handle_local_options = gs_application_handle_local_options;
	application_class->open = gs_application_open;
	application_class->dbus_register = gs_application_dbus_register;
	application_class->dbus_unregister = gs_application_dbus_unregister;
	application_class->shutdown = gs_application_shutdown;

	gtk_application_class->window_added = gs_application_window_added;
	gtk_application_class->window_removed = gs_application_window_removed;

	/**
	 * GsApplication:debug: (nullable)
	 *
	 * A #GsDebug object to control debug and logging output from the
	 * application and everything within it.
	 *
	 * This may be %NULL if you don’t care about log output.
	 *
	 * Since: 40
	 */
	obj_props[PROP_DEBUG] =
		g_param_spec_object ("debug", NULL, NULL,
				     GS_TYPE_DEBUG,
				     G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	/**
	 * GsApplication::install-resources-done:
	 * @ident: Operation identificator, as string
	 * @op_error: (nullable): an install #GError, or %NULL on success
	 *
	 * Emitted after a resource installation operation identified by @ident
	 * had finished. The @op_error can hold eventual error message, when
	 * the installation failed.
	 */
	signals[INSTALL_RESOURCES_DONE] = g_signal_new (
		"install-resources-done",
		G_TYPE_FROM_CLASS (klass),
		G_SIGNAL_RUN_LAST | G_SIGNAL_NO_RECURSE,
		0,
		NULL, NULL,
		NULL,
		G_TYPE_NONE, 2,
		G_TYPE_STRING, G_TYPE_ERROR);
}

/**
 * gs_application_new:
 * @debug: (transfer none) (not nullable): a #GsDebug for the application instance
 *
 * Create a new #GsApplication.
 *
 * Returns: (transfer full): a new #GsApplication
 * Since: 40
 */
GsApplication *
gs_application_new (GsDebug *debug)
{
	return g_object_new (GS_APPLICATION_TYPE,
			     "application-id", APPLICATION_ID,
			     "flags", G_APPLICATION_HANDLES_OPEN,
			     "inactivity-timeout", 12000,
			     "debug", debug,
			     NULL);
}

void
gs_application_emit_install_resources_done (GsApplication *application,
					    const gchar *ident,
					    const GError *op_error)
{
	g_signal_emit (application, signals[INSTALL_RESOURCES_DONE], 0, ident, op_error, NULL);
}

static gboolean
gs_application_withdraw_notification_cb (gpointer user_data)
{
	GApplication *application = g_application_get_default ();
	const gchar *notification_id = user_data;

	gs_application_withdraw_notification (GS_APPLICATION (application), notification_id);

	return G_SOURCE_REMOVE;
}

/**
 * gs_application_send_notification:
 * @self: a #GsApplication
 * @notification_id: the @notification ID
 * @notification: a #GNotification
 * @timeout_minutes: how many minutes to wait, before withdraw the notification; 0 for not withdraw
 *
 * Sends the @notification and schedules withdraw of it after
 * @timeout_minutes. This is used to auto-hide notifications
 * after certain period of time. The @timeout_minutes set to 0
 * means to not auto-withdraw it.
 *
 * Since: 43
 **/
void
gs_application_send_notification (GsApplication *self,
				  const gchar *notification_id,
				  GNotification *notification,
				  guint timeout_minutes)
{
	guint timeout_id;

	g_return_if_fail (GS_IS_APPLICATION (self));
	g_return_if_fail (notification_id != NULL);
	g_return_if_fail (G_IS_NOTIFICATION (notification));
	g_return_if_fail (timeout_minutes < G_MAXUINT / 60);

	GS_UI_TRACE_EVENT ("notification", notification_id);
	g_application_send_notification (G_APPLICATION (self), notification_id, notification);

	if (timeout_minutes > 0) {
		if (self->withdraw_notifications == NULL)
			self->withdraw_notifications = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

		timeout_id = GPOINTER_TO_UINT (g_hash_table_lookup (self->withdraw_notifications, notification_id));
		if (timeout_id)
			g_source_remove (timeout_id);
		timeout_id = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, timeout_minutes * 60,
			gs_application_withdraw_notification_cb, g_strdup (notification_id), g_free);
		g_hash_table_insert (self->withdraw_notifications, g_strdup (notification_id), GUINT_TO_POINTER (timeout_id));
	} else if (self->withdraw_notifications != NULL) {
		timeout_id = GPOINTER_TO_UINT (g_hash_table_lookup (self->withdraw_notifications, notification_id));
		if (timeout_id) {
			g_source_remove (timeout_id);
			g_hash_table_remove (self->withdraw_notifications, notification_id);
		}
	}
}

/**
 * gs_application_withdraw_notification:
 * @self: a #GsApplication
 * @notification_id: a #GNotification ID
 *
 * Immediately withdraws the notification @notification_id and
 * removes any previously scheduled withdraw by gs_application_schedule_withdraw_notification().
 *
 * Since: 43
 **/
void
gs_application_withdraw_notification (GsApplication *self,
				      const gchar *notification_id)
{
	g_return_if_fail (GS_IS_APPLICATION (self));
	g_return_if_fail (notification_id != NULL);

	g_application_withdraw_notification (G_APPLICATION (self), notification_id);

	if (self->withdraw_notifications != NULL) {
		g_hash_table_remove (self->withdraw_notifications, notification_id);
		if (g_hash_table_size (self->withdraw_notifications) == 0)
			g_clear_pointer (&self->withdraw_notifications, g_hash_table_unref);
	}
}
