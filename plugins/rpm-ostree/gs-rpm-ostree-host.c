/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* Reading the package databases of the host with its own rpm and rpm-ostree,
 * for a build of the plugin without librpm and librpm-ostree, as the one in
 * the Flatpak of gnome-software. Like ptyxis-agent, the work that needs the
 * host is done on the host: copies of the libraries in the Flatpak would
 * have to match the versions of the databases on every host, and building
 * rpm-ostree needs its whole Rust toolchain. */

#include <config.h>

#include <errno.h>
#include <gnome-software.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gs-rpm-ostree-host.h"

void
gs_rpm_ostree_host_package_free (GsRpmOstreeHostPackage *package)
{
	g_free (package->name);
	g_free (package->evr);
	g_free (package->nevra);
	g_free (package);
}

void
gs_rpm_ostree_host_rpm_file_free (GsRpmOstreeHostRpmFile *rpm_file)
{
	g_free (rpm_file->name);
	g_free (rpm_file->summary);
	g_free (rpm_file->description);
	g_free (rpm_file->nevra);
	g_free (rpm_file->evr);
	g_free (rpm_file->license);
	g_free (rpm_file);
}

/* Splits name-[epoch:]version-release.arch, as rpm-ostree prints packages.
 * Returns %NULL if @nevra has not that form. */
GsRpmOstreeHostPackage *
gs_rpm_ostree_host_package_new_from_nevra (const gchar *nevra)
{
	g_autoptr(GsRpmOstreeHostPackage) package = NULL;
	const gchar *arch;
	const gchar *release;
	const gchar *version;

	arch = strrchr (nevra, '.');
	if (arch == NULL || arch == nevra)
		return NULL;

	/* the release and the version are the last two parts before the
	 * architecture split by '-'; the name may contain '-' too */
	release = g_strrstr_len (nevra, arch - nevra, "-");
	if (release == NULL || release == nevra)
		return NULL;
	version = g_strrstr_len (nevra, release - nevra, "-");
	if (version == NULL || version == nevra)
		return NULL;

	package = g_new0 (GsRpmOstreeHostPackage, 1);
	package->name = g_strndup (nevra, version - nevra);
	package->evr = g_strndup (version + 1, arch - version - 1);
	package->nevra = g_strdup (nevra);

	return g_steal_pointer (&package);
}

/* Parses the output of `rpm-ostree db list`: a line with the commit, then
 * one package per line, indented by a space. */
GPtrArray *
gs_rpm_ostree_host_parse_package_list (const gchar *output)
{
	g_autoptr(GPtrArray) packages = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_rpm_ostree_host_package_free);
	g_auto(GStrv) lines = g_strsplit (output, "\n", -1);

	for (gsize i = 0; lines[i] != NULL; i++) {
		GsRpmOstreeHostPackage *package;

		if (lines[i][0] != ' ')
			continue;
		package = gs_rpm_ostree_host_package_new_from_nevra (g_strstrip (lines[i]));
		if (package != NULL)
			g_ptr_array_add (packages, package);
		else
			g_debug ("Ignoring package '%s' of rpm-ostree db list", lines[i]);
	}

	return g_steal_pointer (&packages);
}

/* Parses lines of the file, its package name and NEVRA, split by tabs, with
 * empty fields for a file no package owns. */
GHashTable *
gs_rpm_ostree_host_parse_file_owners (const gchar *output)
{
	g_autoptr(GHashTable) owners = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
							       (GDestroyNotify) gs_rpm_ostree_host_package_free);
	g_auto(GStrv) lines = g_strsplit (output, "\n", -1);

	for (gsize i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) fields = g_strsplit (lines[i], "\t", 3);
		GsRpmOstreeHostPackage *package;

		if (g_strv_length (fields) != 3 || *fields[1] == '\0' || *fields[2] == '\0')
			continue;

		package = g_new0 (GsRpmOstreeHostPackage, 1);
		package->name = g_strdup (fields[1]);
		package->nevra = g_strdup (fields[2]);
		g_hash_table_replace (owners, g_strdup (fields[0]), package);
	}

	return g_steal_pointer (&owners);
}

/* The query format of gs_rpm_ostree_host_read_rpm_file(): one field per
 * line, the description, which can have several lines, last */
#define RPM_FILE_QUERY_FORMAT \
	"%{NAME}\\n%{SUMMARY}\\n%{NEVRA}\\n%|EPOCH?{%{EPOCH}:}:{}|%{VERSION}-%{RELEASE}\\n%{SIZE}\\n%{LICENSE}\\n%{DESCRIPTION}"

GsRpmOstreeHostRpmFile *
gs_rpm_ostree_host_parse_rpm_file (const gchar *output)
{
	g_autoptr(GsRpmOstreeHostRpmFile) rpm_file = NULL;
	g_auto(GStrv) fields = g_strsplit (output, "\n", 7);

	if (g_strv_length (fields) != 7 || *fields[0] == '\0')
		return NULL;

	rpm_file = g_new0 (GsRpmOstreeHostRpmFile, 1);
	rpm_file->name = g_strdup (fields[0]);
	rpm_file->summary = g_strdup (fields[1]);
	rpm_file->nevra = g_strdup (fields[2]);
	rpm_file->evr = g_strdup (fields[3]);
	rpm_file->size = g_ascii_strtoull (fields[4], NULL, 10);
	rpm_file->license = g_strdup (fields[5]);
	rpm_file->description = g_strdup (fields[6]);

	return g_steal_pointer (&rpm_file);
}

/* The packages of the deployment with the ostree commit @checksum.
 * Returns: (element-type GsRpmOstreeHostPackage) */
GPtrArray *
gs_rpm_ostree_host_list_packages (const gchar   *checksum,
				  GCancellable  *cancellable,
				  GError       **error)
{
	const gchar *argv[] = { "rpm-ostree", "db", "list", checksum, NULL };
	g_autofree gchar *output = NULL;

	output = gs_utils_run_on_host_sync (argv, cancellable, error);
	if (output == NULL)
		return NULL;

	return gs_rpm_ostree_host_parse_package_list (output);
}

/* The packages owning @filenames, paths of the host, from the rpm database of
 * the booted deployment, all in one call: starting a process on the host
 * through flatpak-spawn costs more than the query. A file several packages
 * own gets the first of them, as librpm's iterator gives it.
 * Returns: (element-type utf8 GsRpmOstreeHostPackage): only the files with
 *    an owner */
GHashTable *
gs_rpm_ostree_host_find_file_owners (GPtrArray     *filenames,
				     GCancellable  *cancellable,
				     GError       **error)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new ();
	g_autofree gchar *output = NULL;

	g_ptr_array_add (argv, (gpointer) "sh");
	g_ptr_array_add (argv, (gpointer) "-c");
	g_ptr_array_add (argv, (gpointer)
			 "for f; do "
			 "o=$(rpm -qf --qf '%{NAME}\\t%{NEVRA}\\n' -- \"$f\" 2>/dev/null | head -n 1); "
			 "printf '%s\\t%s\\n' \"$f\" \"$o\"; "
			 "done");
	g_ptr_array_add (argv, (gpointer) "sh");
	for (guint i = 0; i < filenames->len; i++)
		g_ptr_array_add (argv, g_ptr_array_index (filenames, i));
	g_ptr_array_add (argv, NULL);

	output = gs_utils_run_on_host_sync ((const gchar * const *) argv->pdata, cancellable, error);
	if (output == NULL)
		return NULL;

	return gs_rpm_ostree_host_parse_file_owners (output);
}

/* The header of the .rpm file at @filename, a path of the host, without
 * checking its signature, as the library build does. */
GsRpmOstreeHostRpmFile *
gs_rpm_ostree_host_read_rpm_file (const gchar   *filename,
				  GCancellable  *cancellable,
				  GError       **error)
{
	const gchar *argv[] = { "rpm", "-qp", "--nosignature", "--qf", RPM_FILE_QUERY_FORMAT, "--", filename, NULL };
	g_autofree gchar *output = NULL;
	GsRpmOstreeHostRpmFile *rpm_file;

	output = gs_utils_run_on_host_sync (argv, cancellable, error);
	if (output == NULL)
		return NULL;

	rpm_file = gs_rpm_ostree_host_parse_rpm_file (output);
	if (rpm_file == NULL)
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED,
			     "Reading %s failed", filename);

	return rpm_file;
}

/* The files of this app as the host sees them, where flatpak-spawn --host
 * can run them, from the app-path of /.flatpak-info. */
static gchar *
get_host_app_path (GError **error)
{
	g_autoptr(GKeyFile) key_file = g_key_file_new ();

	if (!g_key_file_load_from_file (key_file, "/.flatpak-info", G_KEY_FILE_NONE, error))
		return NULL;
	return g_key_file_get_string (key_file, "Instance", "app-path", error);
}

/* Seconds the relay may take to answer the D-Bus handshake. */
#define RELAY_HANDSHAKE_TIMEOUT_SECS 30

/* The relay as the host sees it: LIBEXECDIR with its /app prefix replaced by
 * @app_path, the host path of the app's files. */
static gchar *
get_host_relay_path (const gchar *app_path)
{
	const gchar *dir = "libexec";

	if (g_str_has_prefix (LIBEXECDIR, "/app/"))
		dir = LIBEXECDIR + strlen ("/app/");

	return g_build_filename (app_path, dir, "gnome-software-host-relay", NULL);
}

/* A D-Bus connection to the transaction rpm-ostreed listens for at
 * @address. In a Flatpak, a socket in /run of the host cannot be reached,
 * so connect through gnome-software-host-relay run on the host, over a
 * socket pair: GDBus authenticates with the daemon only over a Unix socket.
 * The relay quits when the connection closes its end. */
GDBusConnection *
gs_rpm_ostree_host_connect_transaction (const gchar   *address,
					GCancellable  *cancellable,
					GError       **error)
{
	g_autofree gchar *app_path = NULL;
	g_autofree gchar *relay = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) subprocess = NULL;
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GSocketConnection) stream = NULL;
	GDBusConnection *connection;
	int fds[2];

	if (!gs_utils_is_sandboxed () || !g_str_has_prefix (address, "unix:path="))
		return g_dbus_connection_new_for_address_sync (address,
							       G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
							       NULL, cancellable, error);

	/* the address is "unix:path=SOCKET,guid=…"; the guid is not needed */
	path = g_strndup (address + strlen ("unix:path="),
			  strcspn (address + strlen ("unix:path="), ","));

	app_path = get_host_app_path (error);
	if (app_path == NULL)
		return NULL;
	relay = get_host_relay_path (app_path);

	/* An update of the Flatpak removes the files this one runs from once
	 * it is deployed; the relay of the update, through the active link
	 * next to them, speaks the same. */
	if (!g_file_test (relay, G_FILE_TEST_IS_EXECUTABLE)) {
		/* app_path is …/<branch>/<commit>/files */
		g_autofree gchar *commit_path = g_path_get_dirname (app_path);
		g_autofree gchar *branch_path = g_path_get_dirname (commit_path);
		g_autofree gchar *active_path = g_build_filename (branch_path, "active", "files", NULL);

		g_debug ("%s is gone, using the active deployment", relay);
		g_free (relay);
		relay = get_host_relay_path (active_path);
	}

	if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
		g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
			     "Failed to create a socket pair: %s", g_strerror (errno));
		return NULL;
	}
	socket = g_socket_new_from_fd (fds[0], error);
	if (socket == NULL) {
		close (fds[0]);
		close (fds[1]);
		return NULL;
	}

	launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_NONE);
	g_subprocess_launcher_take_fd (launcher, fds[1], 3);
	subprocess = g_subprocess_launcher_spawn (launcher, error,
						  "flatpak-spawn", "--host", "--watch-bus",
						  "--forward-fd=3", relay, path, NULL);
	/* Close this end of fds[1], or the connection never sees the relay quit. */
	g_subprocess_launcher_close (launcher);
	if (subprocess == NULL) {
		g_prefix_error (error, "Failed to run flatpak-spawn: ");
		return NULL;
	}

	/* The handshake blocks on the relay, which may not have started. */
	g_socket_set_timeout (socket, RELAY_HANDSHAKE_TIMEOUT_SECS);
	stream = g_socket_connection_factory_create_connection (socket);
	connection = g_dbus_connection_new_sync (G_IO_STREAM (stream), NULL,
						 G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
						 NULL, cancellable, error);
	if (connection == NULL) {
		g_prefix_error (error, "Failed to connect through %s: ", relay);
		g_subprocess_force_exit (subprocess);
		return NULL;
	}
	g_socket_set_timeout (socket, 0);
	g_object_set_data_full (G_OBJECT (connection), "gs-host-relay",
				g_steal_pointer (&subprocess), g_object_unref);

	return connection;
}
