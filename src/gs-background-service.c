/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * The Software of the system starts with every login to look for updates
 * and to answer gnome-shell's searches as org.gnome.Software: since GNOME 49
 * from the user unit gnome-software.service of gnome-session-services.target,
 * before that from /etc/xdg/autostart/org.gnome.Software.desktop.
 *
 * Software installed as a Flatpak takes its place with a unit of the same
 * name in the user's ~/.config/systemd/user, which systemd prefers to the
 * one of the system, so the target, the restart rules and units asking for
 * it all apply to the Flatpak. Before GNOME 49, an autostart file of the same
 * name in ~/.config/autostart, which takes the place of the one of the
 * system, starts that unit. Removing the files gives the place back; nothing
 * of the system is changed. Files left behind when the Flatpak is
 * uninstalled start the Software of the system instead.
 */

#include "config.h"

#include <errno.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>

#include "gnome-software-private.h"
#include "gs-background-service.h"
#include "gs-common.h"

#define UNIT_NAME	"gnome-software.service"
#define UNIT_MARKER	"# Created by Software installed as a Flatpak"
#define AUTOSTART_NAME	APPLICATION_ID ".desktop"

/* how long to wait for the Software of the system to quit, and for the new
 * service to own the name */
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
	/* once the Flatpak is uninstalled, a file left behind starts the
	 * Software of the system, as its own unit would */
	"ExecStart=/bin/sh -c 'if /usr/bin/flatpak info " APPLICATION_ID " >/dev/null 2>&1; "
		"then exec /usr/bin/flatpak run --command=gnome-software " APPLICATION_ID " --gapplication-service; "
		"else exec /usr/bin/gnome-software --gapplication-service; fi'\n"
	/* flatpak run moves the app into a scope of its own, which stopping
	 * the unit leaves running */
	"ExecStop=-/usr/bin/flatpak kill " APPLICATION_ID "\n"
	"Restart=on-failure\n"
	"RestartForceExitStatus=42\n"
	"Slice=app.slice\n";

static const gchar autostart_contents[] =
	"[Desktop Entry]\n"
	"Type=Application\n"
	"Name=GNOME Software\n"
	"Comment=" UNIT_MARKER "\n"
	"Exec=/usr/bin/systemctl --user start " UNIT_NAME "\n"
	"OnlyShowIn=GNOME;Unity;\n"
	"NoDisplay=true\n";

/* The user configuration directory of the host: in the sandbox,
 * $XDG_CONFIG_HOME is the one of the app. */
static gchar *
get_host_config_path (const gchar *first_element,
		      const gchar *second_element)
{
	const gchar *config_dir = g_getenv ("HOST_XDG_CONFIG_HOME");

	if (config_dir != NULL && *config_dir != '\0')
		return g_build_filename (config_dir, first_element, second_element, NULL);
	return g_build_filename (g_get_home_dir (), ".config", first_element, second_element, NULL);
}

static gchar *
get_unit_path (void)
{
	return get_host_config_path ("systemd/user", UNIT_NAME);
}

static gchar *
get_autostart_path (void)
{
	return get_host_config_path ("autostart", AUTOSTART_NAME);
}

/* Before GNOME 49, gnome-session starts services from autostart files. */
static gboolean
host_uses_autostart (void)
{
	g_autofree gchar *target = g_build_filename (gs_utils_is_sandboxed () ? "/run/host" : "/",
						     "usr/lib/systemd/user/gnome-session-services.target", NULL);
	return !g_file_test (target, G_FILE_TEST_EXISTS);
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
write_file (const gchar  *path,
	    const gchar  *contents,
	    GError      **error)
{
	g_autofree gchar *dir = g_path_get_dirname (path);

	if (g_mkdir_with_parents (dir, 0755) != 0) {
		g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
			     "Failed to create %s: %s", dir, g_strerror (errno));
		return FALSE;
	}
	return g_file_set_contents (path, contents, -1, error);
}

static gboolean
remove_file (const gchar  *path,
	     GError      **error)
{
	if (g_unlink (path) != 0 && errno != ENOENT) {
		g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
			     "Failed to remove %s: %s", path, g_strerror (errno));
		return FALSE;
	}
	return TRUE;
}

static void
remove_files (void)
{
	g_autofree gchar *unit_path = get_unit_path ();
	g_autofree gchar *autostart_path = get_autostart_path ();

	remove_file (unit_path, NULL);
	remove_file (autostart_path, NULL);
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

typedef struct {
	GDBusConnection *connection;  /* (owned) */
	gchar *activation_token;  /* (owned) (nullable) */
	gchar *old_owner;  /* (owned) (nullable) */
	guint32 old_pid;  /* 0 if unknown */
	gboolean started;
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

/* Finishes the task, and drops the reference the watch and the timeout
 * shared. */
static void
install_return (GTask  *task,
		GError *error)
{
	InstallData *data = g_task_get_task_data (task);

	g_clear_handle_id (&data->watch_id, g_bus_unwatch_name);
	g_clear_handle_id (&data->timeout_id, g_source_remove);

	if (error != NULL) {
		remove_files ();
		call_systemd (data->connection, "Reload", NULL, NULL);

		/* bring back the Software of the system, which was asked to
		 * quit: from its unit, or before GNOME 49, by itself */
		if (data->old_owner != NULL &&
		    !call_systemd (data->connection, "StartUnit",
				   g_variant_new ("(ss)", UNIT_NAME, "replace"), NULL)) {
			const gchar *argv[] = { "gnome-software", "--gapplication-service", NULL };
			gs_utils_spawn_on_host (argv, NULL, NULL);
		}

		g_task_return_error (task, error);
	} else {
		/* Software 48 and older, started from autostart, gives up its
		 * name on the shutdown action but keeps running, looking for
		 * updates beside the new service until the session ends. If
		 * it still runs a while later, end it; the check of its
		 * command line keeps a reused PID safe. */
		if (data->old_pid != 0) {
			g_autofree gchar *pid = g_strdup_printf ("%" G_GUINT32_FORMAT, data->old_pid);
			const gchar *argv[] = {
				"sh", "-c",
				"sleep 10; grep -qa gnome-software \"/proc/$0/cmdline\" && kill \"$0\"",
				pid, NULL
			};
			gs_utils_spawn_on_host (argv, NULL, NULL);
		}
		g_task_return_boolean (task, TRUE);
	}
	g_object_unref (task);
}

static void
activate_new_service (InstallData *data,
		      const gchar *name_owner)
{
	GVariantBuilder platform_data;

	g_variant_builder_init (&platform_data, G_VARIANT_TYPE_VARDICT);
	if (data->activation_token != NULL) {
		g_variant_builder_add (&platform_data, "{sv}", "activation-token",
				       g_variant_new_string (data->activation_token));
		g_variant_builder_add (&platform_data, "{sv}", "desktop-startup-id",
				       g_variant_new_string (data->activation_token));
	}
	g_dbus_connection_call (data->connection, name_owner,
				"/org/gnome/Software",
				"org.freedesktop.Application", "Activate",
				g_variant_new ("(a{sv})", &platform_data),
				NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void
name_appeared_cb (GDBusConnection *connection,
		  const gchar     *name,
		  const gchar     *name_owner,
		  gpointer         user_data)
{
	GTask *task = G_TASK (user_data);
	InstallData *data = g_task_get_task_data (task);

	/* the Software of the system, still to quit */
	if (!data->started)
		return;

	activate_new_service (data, name_owner);
	install_return (task, NULL);
}

static void
name_vanished_cb (GDBusConnection *connection,
		  const gchar     *name,
		  gpointer         user_data)
{
	GTask *task = G_TASK (user_data);
	InstallData *data = g_task_get_task_data (task);
	GError *error = NULL;
	g_autofree gchar *unit_path = get_unit_path ();
	g_autofree gchar *autostart_path = get_autostart_path ();

	if (data->started)
		return;

	/* the name is free: install the files and start the new service,
	 * whose name then appears */
	data->started = TRUE;
	if (!write_file (unit_path, unit_contents, &error) ||
	    (host_uses_autostart () && !write_file (autostart_path, autostart_contents, &error)) ||
	    !call_systemd (connection, "Reload", NULL, &error) ||
	    !call_systemd (connection, "StartUnit",
			   g_variant_new ("(ss)", UNIT_NAME, "replace"), &error))
		install_return (task, error);
}

static gboolean
handover_timeout_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);
	InstallData *data = g_task_get_task_data (task);

	data->timeout_id = 0;
	install_return (task, g_error_new (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
					   data->started ?
					   "Software did not start in the background within %u seconds" :
					   "The Software of the system did not quit within %u seconds",
					   (guint) HANDOVER_TIMEOUT_SECONDS));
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
 * Installs the files that start this Software in the background in place of
 * the Software of the system, asks that one to quit and starts the new
 * service.
 */
void
gs_background_service_install_async (GDBusConnection     *connection,
				     const gchar         *activation_token,
				     GCancellable        *cancellable,
				     GAsyncReadyCallback  callback,
				     gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;
	InstallData *data;
	g_autoptr(GVariant) owner = NULL;

	task = g_task_new (NULL, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_background_service_install_async);

	data = g_new0 (InstallData, 1);
	data->connection = g_object_ref (connection);
	data->activation_token = g_strdup (activation_token);
	g_task_set_task_data (task, data, (GDestroyNotify) install_data_free);

	/* The Software of the system, if it runs, quits first, and the files
	 * are installed only then: the unit it runs from would otherwise
	 * already be ours, and stopping it would kill this Software. */
	owner = g_dbus_connection_call_sync (connection,
					     "org.freedesktop.DBus", "/org/freedesktop/DBus",
					     "org.freedesktop.DBus", "GetNameOwner",
					     g_variant_new ("(s)", APPLICATION_ID),
					     G_VARIANT_TYPE ("(s)"), G_DBUS_CALL_FLAGS_NONE,
					     -1, NULL, NULL);
	if (owner != NULL) {
		g_autoptr(GVariant) pid = NULL;

		g_variant_get (owner, "(s)", &data->old_owner);
		pid = g_dbus_connection_call_sync (connection,
						   "org.freedesktop.DBus", "/org/freedesktop/DBus",
						   "org.freedesktop.DBus", "GetConnectionUnixProcessID",
						   g_variant_new ("(s)", data->old_owner),
						   G_VARIANT_TYPE ("(u)"), G_DBUS_CALL_FLAGS_NONE,
						   -1, NULL, NULL);
		if (pid != NULL)
			g_variant_get (pid, "(u)", &data->old_pid);

		g_dbus_connection_call (connection, data->old_owner,
					"/org/gnome/Software",
					"org.gtk.Actions", "Activate",
					g_variant_new ("(sava{sv})", "shutdown", NULL, NULL),
					NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
	}

	/* the reference of the task is dropped by whichever of the two
	 * finishes first, which removes the other; the watch first reports
	 * the name as vanished if nobody owns it */
	data->timeout_id = g_timeout_add_seconds (HANDOVER_TIMEOUT_SECONDS, handover_timeout_cb, task);
	data->watch_id = g_bus_watch_name_on_connection (connection, APPLICATION_ID,
							 G_BUS_NAME_WATCHER_FLAGS_NONE,
							 name_appeared_cb, name_vanished_cb,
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
 * Installs the files and quits once the new service shows its window.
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

/* Rewrites the files an earlier version of this Software installed when
 * they differ from the current ones, which the next start of the unit
 * then uses. */
static void
update_installed_files (GDBusConnection *connection)
{
	g_autofree gchar *unit_path = get_unit_path ();
	g_autofree gchar *autostart_path = get_autostart_path ();
	g_autofree gchar *unit = NULL;
	g_autofree gchar *autostart = NULL;
	gboolean changed = FALSE;
	g_autoptr(GError) local_error = NULL;

	if (g_file_get_contents (unit_path, &unit, NULL, NULL) &&
	    g_strcmp0 (unit, unit_contents) != 0) {
		if (!write_file (unit_path, unit_contents, &local_error)) {
			g_warning ("Failed to update %s: %s", unit_path, local_error->message);
			return;
		}
		changed = TRUE;
	}
	if (g_file_get_contents (autostart_path, &autostart, NULL, NULL) &&
	    g_strcmp0 (autostart, autostart_contents) != 0 &&
	    write_file (autostart_path, autostart_contents, NULL))
		changed = TRUE;

	if (changed && !call_systemd (connection, "Reload", NULL, &local_error))
		g_warning ("Failed to reload the units: %s", local_error->message);
}

static void
redirect_name_appeared_cb (GDBusConnection *connection,
			   const gchar     *name,
			   const gchar     *name_owner,
			   gpointer         user_data)
{
	g_main_loop_quit (user_data);
}

static gboolean
redirect_timeout_cb (gpointer user_data)
{
	g_main_loop_quit (user_data);
	return G_SOURCE_REMOVE;
}

/**
 * gs_background_service_redirect_activation:
 *
 * Exported by Flatpak, the D-Bus service file of the app loses
 * SystemdService=, so D-Bus activation starts the service by itself, beside
 * the user unit. It then owns the name, and the unit fails to start until
 * it quits. When the unit is installed and this service was not started by
 * systemd, start the unit instead and wait until its service owns the name,
 * which also answers the activation.
 *
 * Files installed by an earlier version are brought up to date first.
 *
 * Returns: %TRUE if the unit was started and this process should exit
 */
gboolean
gs_background_service_redirect_activation (void)
{
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	g_autoptr(GError) local_error = NULL;
	guint watch_id, timeout_id;

	if (!gs_background_service_is_supported () ||
	    !gs_background_service_is_installed ())
		return FALSE;

	connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &local_error);
	if (connection == NULL) {
		g_debug ("Running without the unit: %s", local_error->message);
		return FALSE;
	}

	update_installed_files (connection);
	if (g_getenv ("INVOCATION_ID") != NULL)
		return FALSE;

	if (!call_systemd (connection, "StartUnit",
			   g_variant_new ("(ss)", UNIT_NAME, "replace"), &local_error)) {
		g_debug ("Running without the unit: %s", local_error->message);
		return FALSE;
	}

	loop = g_main_loop_new (NULL, FALSE);
	timeout_id = g_timeout_add_seconds (HANDOVER_TIMEOUT_SECONDS, redirect_timeout_cb, loop);
	watch_id = g_bus_watch_name_on_connection (connection, APPLICATION_ID,
						   G_BUS_NAME_WATCHER_FLAGS_NONE,
						   redirect_name_appeared_cb, NULL,
						   loop, NULL);
	g_main_loop_run (loop);
	g_bus_unwatch_name (watch_id);
	g_clear_handle_id (&timeout_id, g_source_remove);

	return TRUE;
}

/**
 * gs_background_service_uninstall:
 * @connection: the session bus
 * @error: a #GError, or %NULL
 *
 * Removes the files, so the Software of the system runs in the background
 * again, and restarts the service with the unit of the system. If this
 * process is the service, systemd stops it. Before GNOME 49 there is no such
 * unit, and the Software of the system starts with the next login.
 *
 * Returns: %TRUE on success
 */
gboolean
gs_background_service_uninstall (GDBusConnection  *connection,
				 GError          **error)
{
	g_autofree gchar *unit_path = get_unit_path ();
	g_autofree gchar *autostart_path = get_autostart_path ();
	g_autoptr(GError) error_local = NULL;

	if (!gs_background_service_is_installed ())
		return TRUE;
	if (!remove_file (autostart_path, error) ||
	    !remove_file (unit_path, error) ||
	    !call_systemd (connection, "Reload", NULL, error))
		return FALSE;

	if (call_systemd (connection, "RestartUnit",
			  g_variant_new ("(ss)", UNIT_NAME, "replace"), &error_local))
		return TRUE;

	g_debug ("Failed to restart %s, stopping it: %s", UNIT_NAME, error_local->message);
	return call_systemd (connection, "StopUnit",
			     g_variant_new ("(ss)", UNIT_NAME, "replace"), error);
}
