/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * The Software of the system starts with every login, from the user unit
 * gnome-software.service of gnome-session-services.target, to look for
 * updates and to answer gnome-shell's searches as org.gnome.Software.
 *
 * Software installed as a Flatpak takes its place with a unit of the same
 * name in the user's ~/.config/systemd/user, which systemd prefers to the
 * one of the system. The target, D-Bus activation through SystemdService=
 * and the restart rules then all apply to the Flatpak. Removing the unit
 * gives the place back; nothing of the system is changed.
 */

#include "config.h"

#include <errno.h>
#include <glib/gstdio.h>

#include <glib/gi18n.h>

#include "gnome-software-private.h"
#include "gs-background-service.h"
#include "gs-common.h"

#define UNIT_NAME	"gnome-software.service"
#define UNIT_MARKER	"# Created by Software installed as a Flatpak"

/* how long to wait for the new service to own org.gnome.Software */
#define HANDOVER_TIMEOUT_SECONDS 30

static const gchar unit_contents[] =
	UNIT_MARKER "\n"
	"# Remove this file and run 'systemctl --user daemon-reload' to use the\n"
	"# Software of the system again.\n"
	"\n"
	"[Unit]\n"
	"Description=GNOME Software (Flatpak)\n"
	"PartOf=graphical-session.target\n"
	"After=graphical-session.target\n"
	"StartLimitIntervalSec=3m\n"
	"StartLimitBurst=3\n"
	"\n"
	"[Service]\n"
	"Type=dbus\n"
	"BusName=" APPLICATION_ID "\n"
	"ExecStart=/usr/bin/flatpak run --command=gnome-software " APPLICATION_ID " --gapplication-service\n"
	"Restart=on-failure\n"
	"RestartForceExitStatus=42\n"
	"Slice=app.slice\n";

/* The user configuration directory of the host: in the sandbox,
 * $XDG_CONFIG_HOME is the one of the app. */
static gchar *
get_unit_path (void)
{
	const gchar *config_dir = g_getenv ("HOST_XDG_CONFIG_HOME");

	if (config_dir != NULL && *config_dir != '\0')
		return g_build_filename (config_dir, "systemd", "user", UNIT_NAME, NULL);
	return g_build_filename (g_get_home_dir (), ".config", "systemd", "user", UNIT_NAME, NULL);
}

/**
 * gs_background_service_is_supported:
 *
 * Returns: %TRUE if Software can run in the background in place of the
 *    Software of the system, which is when it is installed as a Flatpak
 */
gboolean
gs_background_service_is_supported (void)
{
	return gs_utils_is_sandboxed ();
}

/**
 * gs_background_service_is_installed:
 *
 * Returns: %TRUE if the user unit that starts this Software in the
 *    background is installed
 */
gboolean
gs_background_service_is_installed (void)
{
	g_autofree gchar *path = get_unit_path ();
	g_autofree gchar *contents = NULL;

	if (!g_file_get_contents (path, &contents, NULL, NULL))
		return FALSE;
	return g_str_has_prefix (contents, UNIT_MARKER);
}

static gboolean
call_systemd (GDBusConnection  *connection,
	      const gchar      *method,
	      GVariant         *parameters,
	      GError          **error)
{
	g_autoptr(GVariant) reply = NULL;

	reply = g_dbus_connection_call_sync (connection,
					     "org.freedesktop.systemd1",
					     "/org/freedesktop/systemd1",
					     "org.freedesktop.systemd1.Manager",
					     method, parameters, NULL,
					     G_DBUS_CALL_FLAGS_NONE, 10000,
					     NULL, error);
	return reply != NULL;
}

/* Restarts gnome-software.service with whichever unit is now in place, which
 * also stops the instance that runs. Without a unit of the system, after
 * our unit was removed, there is nothing to start, only to stop. */
static gboolean
restart_service (GDBusConnection  *connection,
		 GError          **error)
{
	g_autoptr(GError) error_local = NULL;

	if (!call_systemd (connection, "Reload", NULL, error))
		return FALSE;
	if (call_systemd (connection, "RestartUnit",
			  g_variant_new ("(ss)", UNIT_NAME, "replace"), &error_local))
		return TRUE;

	g_debug ("Failed to restart %s, stopping it: %s", UNIT_NAME, error_local->message);
	return call_systemd (connection, "StopUnit",
			     g_variant_new ("(ss)", UNIT_NAME, "replace"), error);
}

typedef struct {
	GDBusConnection *connection;  /* (owned) */
	gchar *activation_token;  /* (owned) (nullable) */
	gchar *old_owner;  /* (owned) (nullable) */
	guint watch_id;
	guint timeout_id;
} InstallData;

static void
install_data_free (InstallData *data)
{
	g_clear_handle_id (&data->watch_id, g_bus_unwatch_name);
	g_clear_handle_id (&data->timeout_id, g_source_remove);
	g_clear_object (&data->connection);
	g_free (data->activation_token);
	g_free (data->old_owner);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (InstallData, install_data_free)

static void
name_appeared_cb (GDBusConnection *connection,
		  const gchar     *name,
		  const gchar     *name_owner,
		  gpointer         user_data)
{
	GTask *task = G_TASK (user_data);
	InstallData *data = g_task_get_task_data (task);
	GVariantBuilder platform_data;

	/* the Software of the system, still to be stopped */
	if (g_strcmp0 (name_owner, data->old_owner) == 0)
		return;

	g_clear_handle_id (&data->watch_id, g_bus_unwatch_name);
	g_clear_handle_id (&data->timeout_id, g_source_remove);

	/* show the window of the new service */
	g_variant_builder_init (&platform_data, G_VARIANT_TYPE_VARDICT);
	if (data->activation_token != NULL) {
		g_variant_builder_add (&platform_data, "{sv}", "activation-token",
				       g_variant_new_string (data->activation_token));
		g_variant_builder_add (&platform_data, "{sv}", "desktop-startup-id",
				       g_variant_new_string (data->activation_token));
	}
	g_dbus_connection_call (connection, name_owner,
				"/org/gnome/Software",
				"org.freedesktop.Application", "Activate",
				g_variant_new ("(a{sv})", &platform_data),
				NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);

	g_task_return_boolean (task, TRUE);
	g_object_unref (task);
}

static gboolean
handover_timeout_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);
	InstallData *data = g_task_get_task_data (task);

	data->timeout_id = 0;
	g_clear_handle_id (&data->watch_id, g_bus_unwatch_name);

	g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
				 "Software did not start in the background within %u seconds",
				 (guint) HANDOVER_TIMEOUT_SECONDS);
	g_object_unref (task);

	return G_SOURCE_REMOVE;
}

/**
 * gs_background_service_install_async:
 * @connection: the session bus
 * @activation_token: (nullable): an XDG activation token for the window of
 *    the new service, or %NULL
 * @cancellable: a #GCancellable, or %NULL
 * @callback: called when the new service runs and was asked to show its
 *    window, after which this process can quit
 * @user_data: data for @callback
 *
 * Installs the user unit that starts this Software in the background in
 * place of the Software of the system, and restarts the service with it.
 */
void
gs_background_service_install_async (GDBusConnection     *connection,
				     const gchar         *activation_token,
				     GCancellable        *cancellable,
				     GAsyncReadyCallback  callback,
				     gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(InstallData) data = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GVariant) owner = NULL;
	g_autofree gchar *path = get_unit_path ();
	g_autofree gchar *dir = g_path_get_dirname (path);

	task = g_task_new (NULL, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_background_service_install_async);

	if (g_mkdir_with_parents (dir, 0755) != 0) {
		g_task_return_new_error (task, G_IO_ERROR, g_io_error_from_errno (errno),
					 "Failed to create %s: %s", dir, g_strerror (errno));
		return;
	}
	if (!g_file_set_contents (path, unit_contents, -1, &error_local)) {
		g_task_return_error (task, g_steal_pointer (&error_local));
		return;
	}

	data = g_new0 (InstallData, 1);
	data->connection = g_object_ref (connection);
	data->activation_token = g_strdup (activation_token);

	/* the service of the system, if it runs */
	owner = g_dbus_connection_call_sync (connection,
					     "org.freedesktop.DBus", "/org/freedesktop/DBus",
					     "org.freedesktop.DBus", "GetNameOwner",
					     g_variant_new ("(s)", APPLICATION_ID),
					     G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NONE,
					     -1, NULL, NULL);
	if (owner != NULL)
		g_variant_get (owner, "(s)", &data->old_owner);

	if (!restart_service (connection, &error_local)) {
		g_unlink (path);
		g_task_return_error (task, g_steal_pointer (&error_local));
		return;
	}

	g_task_set_task_data (task, g_steal_pointer (&data), (GDestroyNotify) install_data_free);
	data = g_task_get_task_data (task);

	/* the reference of the task is dropped by whichever of the two
	 * finishes first, which removes the other */
	data->timeout_id = g_timeout_add_seconds (HANDOVER_TIMEOUT_SECONDS, handover_timeout_cb, task);
	data->watch_id = g_bus_watch_name_on_connection (connection, APPLICATION_ID,
							 G_BUS_NAME_WATCHER_FLAGS_NONE,
							 name_appeared_cb, NULL,
							 task, NULL);
	g_steal_pointer (&task);
}

gboolean
gs_background_service_install_finish (GAsyncResult  *result,
				      GError       **error)
{
	g_return_val_if_fail (g_task_is_valid (result, NULL), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (result, gs_background_service_install_async), FALSE);

	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
take_over_cb (GObject      *source_object,
	      GAsyncResult *result,
	      gpointer      user_data)
{
	g_autoptr(GtkWidget) parent = user_data;
	g_autoptr(GError) local_error = NULL;

	if (!gs_background_service_install_finish (result, &local_error)) {
		gs_utils_show_error_dialog (parent,
					    _("Software Could Not Run in the Background"),
					    _("The Software of the system keeps running in the background."),
					    local_error->message);
		return;
	}

	/* the new service shows its window */
	g_application_quit (g_application_get_default ());
}

/**
 * gs_background_service_take_over:
 * @parent: the widget to show errors on
 *
 * Installs the user unit and quits once the new service shows its window.
 */
void
gs_background_service_take_over (GtkWidget *parent)
{
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GdkAppLaunchContext) context = NULL;
	g_autofree gchar *token = NULL;
	g_autoptr(GError) local_error = NULL;

	connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &local_error);
	if (connection == NULL) {
		gs_utils_show_error_dialog (parent,
					    _("Software Could Not Run in the Background"),
					    _("The Software of the system keeps running in the background."),
					    local_error->message);
		return;
	}

	context = gdk_display_get_app_launch_context (gtk_widget_get_display (parent));
	token = g_app_launch_context_get_startup_notify_id (G_APP_LAUNCH_CONTEXT (context), NULL, NULL);
	gs_background_service_install_async (connection, token, NULL,
					     take_over_cb, g_object_ref (parent));
}

/**
 * gs_background_service_uninstall:
 * @connection: the session bus
 * @error: a #GError, or %NULL
 *
 * Removes the user unit, so the Software of the system runs in the
 * background again, and restarts the service with it. If this process is
 * the service, systemd stops it.
 *
 * Returns: %TRUE on success
 */
gboolean
gs_background_service_uninstall (GDBusConnection  *connection,
				 GError          **error)
{
	g_autofree gchar *path = get_unit_path ();

	if (!gs_background_service_is_installed ())
		return TRUE;
	if (g_unlink (path) != 0) {
		g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
			     "Failed to remove %s: %s", path, g_strerror (errno));
		return FALSE;
	}

	return restart_service (connection, error);
}
