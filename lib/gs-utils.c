/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2015-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-utils
 * @title: GsUtils
 * @include: gnome-software.h
 * @stability: Unstable
 * @short_description: Utilities that plugins can use
 *
 * These functions provide useful functionality that makes it easy to
 * add new plugin functions.
 */

#include "config.h"

#include <errno.h>
#include <fnmatch.h>
#include <math.h>
#include <string.h>
#include <glib/gi18n-lib.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#ifdef HAVE_POLKIT
#include <polkit/polkit.h>
#endif

#include "gs-app.h"
#include "gs-app-collation.h"
#include "gs-app-private.h"
#include "gs-utils.h"
#include "gs-plugin.h"

/**
 * gs_mkdir_parent:
 * @path: A full pathname
 * @error: A #GError, or %NULL
 *
 * Creates any required directories, including any parent directories.
 *
 * Returns: %TRUE for success
 **/
gboolean
gs_mkdir_parent (const gchar *path, GError **error)
{
	g_autofree gchar *parent = NULL;

	parent = g_path_get_dirname (path);
	if (g_mkdir_with_parents (parent, 0755) == -1) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_FAILED,
			     "Failed to create '%s': %s",
			     parent, g_strerror (errno));
		return FALSE;
	}
	return TRUE;
}

/**
 * gs_utils_get_file_age:
 * @file: A #GFile
 *
 * Gets a file age.
 *
 * Returns: The time in seconds since the file was modified, or %G_MAXUINT64 for error
 */
guint64
gs_utils_get_file_age (GFile *file)
{
	guint64 now;
	guint64 mtime;
	g_autoptr(GFileInfo) info = NULL;

	info = g_file_query_info (file,
				  G_FILE_ATTRIBUTE_TIME_MODIFIED,
				  G_FILE_QUERY_INFO_NONE,
				  NULL,
				  NULL);
	if (info == NULL)
		return G_MAXUINT64;
	mtime = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
	now = (guint64) g_get_real_time () / G_USEC_PER_SEC;
	if (mtime > now)
		return G_MAXUINT64;
	if (now - mtime > G_MAXUINT64)
		return G_MAXUINT64;
	return (guint) (now - mtime);
}

/**
 * gs_utils_touch_file:
 * @file: A #GFile
 *
 * Sets the modification time of @file to now, so gs_utils_get_file_age()
 * starts again from zero. Use it when a cached file was found to be still
 * valid. Failures are only logged.
 *
 * Since: 52
 */
void
gs_utils_touch_file (GFile *file)
{
	g_autoptr(GError) local_error = NULL;

	if (!g_file_set_attribute_uint64 (file,
					  G_FILE_ATTRIBUTE_TIME_MODIFIED,
					  (guint64) g_get_real_time () / G_USEC_PER_SEC,
					  G_FILE_QUERY_INFO_NONE,
					  NULL,
					  &local_error)) {
		g_autofree gchar *uri = g_file_get_uri (file);
		g_debug ("Failed to update the age of %s: %s", uri, local_error->message);
	}
}

static gchar *
gs_utils_filename_array_return_newest (GPtrArray *array)
{
	const gchar *filename_best = NULL;
	guint age_lowest = G_MAXUINT;
	guint i;
	for (i = 0; i < array->len; i++) {
		const gchar *fn = g_ptr_array_index (array, i);
		g_autoptr(GFile) file = g_file_new_for_path (fn);
		guint64 age_tmp = gs_utils_get_file_age (file);
		if (age_tmp < age_lowest) {
			age_lowest = age_tmp;
			filename_best = fn;
		}
	}
	return g_strdup (filename_best);
}

/**
 * gs_utils_get_cache_filename:
 * @kind: A cache kind, e.g. "fwupd" or "screenshots/123x456"
 * @resource: A resource, e.g. "system.bin" or "http://foo.bar/baz.bin"
 * @flags: Some #GsUtilsCacheFlags, e.g. %GS_UTILS_CACHE_FLAG_WRITEABLE
 * @error: A #GError, or %NULL
 *
 * Returns a filename that points into the cache.
 * This may be per-system or per-user, the latter being more likely
 * when %GS_UTILS_CACHE_FLAG_WRITEABLE is specified in @flags.
 *
 * If %GS_UTILS_CACHE_FLAG_USE_HASH is set in @flags then the returned filename
 * will contain the hashed version of @resource.
 *
 * If there is more than one match, the file that has been modified last is
 * returned.
 *
 * If a plugin requests a file to be saved in the cache it is the plugins
 * responsibility to remove the file when it is no longer valid or is too old
 * -- gnome-software will not ever clean the cache for the plugin.
 * For this reason it is a good idea to use the plugin name as @kind.
 *
 * This function can only fail if %GS_UTILS_CACHE_FLAG_ENSURE_EMPTY or
 * %GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY are passed in @flags.
 *
 * Returns: The full path and filename, which may or may not exist, or %NULL
 **/
gchar *
gs_utils_get_cache_filename (const gchar *kind,
			     const gchar *resource,
			     GsUtilsCacheFlags flags,
			     GError **error)
{
	const gchar *tmp;
	g_autofree gchar *basename = NULL;
	g_autofree gchar *cachedir = NULL;
	g_autoptr(GFile) cachedir_file = NULL;
	g_autoptr(GPtrArray) candidates = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GError) local_error = NULL;

	/* in the tests */
	tmp = g_getenv ("GS_TEST_CACHEDIR");
	if (tmp != NULL) {
		cachedir = g_build_filename (tmp, kind, NULL);
		cachedir_file = g_file_new_for_path (cachedir);

		if ((flags & GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY) &&
		    !g_file_make_directory_with_parents (cachedir_file, NULL, &local_error) &&
		    !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
			g_propagate_error (error, g_steal_pointer (&local_error));
			return NULL;
		}

		return g_build_filename (cachedir, resource, NULL);;
	}

	/* get basename */
	if (flags & GS_UTILS_CACHE_FLAG_USE_HASH) {
		g_autofree gchar *basename_tmp = g_path_get_basename (resource);
		g_autofree gchar *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA1,
									resource, -1);
		basename = g_strdup_printf ("%s-%s", hash, basename_tmp);
	} else {
		basename = g_path_get_basename (resource);
	}

	/* not writable, so try the system cache first */
	if (!(flags & GS_UTILS_CACHE_FLAG_WRITEABLE)) {
		g_autofree gchar *cachefn = NULL;
		cachefn = g_build_filename (LOCALSTATEDIR,
					    "cache",
					    "gnome-software",
		                            kind,
					    basename,
					    NULL);
		if (g_file_test (cachefn, G_FILE_TEST_EXISTS)) {
			g_ptr_array_add (candidates,
					 g_steal_pointer (&cachefn));
		}
	}

	/* create the cachedir in a per-release location, creating
	 * if it does not already exist */
	cachedir = g_build_filename (g_get_user_cache_dir (),
				     "gnome-software",
				     kind,
				     NULL);
	cachedir_file = g_file_new_for_path (cachedir);
	if (g_file_query_exists (cachedir_file, NULL) &&
	    flags & GS_UTILS_CACHE_FLAG_ENSURE_EMPTY) {
		if (!gs_utils_rmtree (cachedir, error))
			return NULL;
	}
	if ((flags & GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY) &&
	    !g_file_query_exists (cachedir_file, NULL) &&
	    !g_file_make_directory_with_parents (cachedir_file, NULL, error))
		return NULL;
	g_ptr_array_add (candidates, g_build_filename (cachedir, basename, NULL));

	/* common case: we only have one option */
	if (candidates->len == 1)
		return g_strdup (g_ptr_array_index (candidates, 0));

	/* return the newest (i.e. one with least age) */
	return gs_utils_filename_array_return_newest (candidates);
}

/**
 * gs_utils_get_user_hash:
 * @error: A #GError, or %NULL
 *
 * This SHA1 hash is composed of the contents of machine-id and your
 * username and is also salted with a hardcoded value.
 *
 * This provides an identifier that can be used to identify a specific
 * user on a machine, allowing them to cast only one vote or perform
 * one review on each app.
 *
 * There is no known way to calculate the machine ID or username from
 * the machine hash and there should be no privacy issue.
 *
 * Returns: The user hash, or %NULL on error
 */
gchar *
gs_utils_get_user_hash (GError **error)
{
	g_autofree gchar *data = NULL;
	g_autofree gchar *salted = NULL;

	if (!g_file_get_contents ("/etc/machine-id", &data, NULL, error))
		return NULL;

	salted = g_strdup_printf ("gnome-software[%s:%s]",
				  g_get_user_name (), data);
	return g_compute_checksum_for_string (G_CHECKSUM_SHA1, salted, -1);
}

#ifdef HAVE_POLKIT
/* polkit identifies a %NULL subject as this process, by its PID. In a
 * sandbox that is the PID in the sandbox's namespace, which polkitd reads as
 * a host process of another user and refuses, so there the subject is our
 * own system bus name, which the bus resolves to the real process. */
static PolkitSubject *
gs_utils_get_permission_subject (GDBusConnection *system_bus)
{
	if (system_bus == NULL)
		return NULL;
	return polkit_system_bus_name_new (g_dbus_connection_get_unique_name (system_bus));
}
#endif

/**
 * gs_utils_get_permission:
 * @id: A PolicyKit ID, e.g. "org.gnome.Desktop"
 * @cancellable: A #GCancellable, or %NULL
 * @error: A #GError, or %NULL
 *
 * Gets a permission object for an ID.
 *
 * Returns: a #GPermission, or %NULL if this if not possible.
 **/
GPermission *
gs_utils_get_permission (const gchar *id, GCancellable *cancellable, GError **error)
{
#ifdef HAVE_POLKIT
	g_autoptr(GDBusConnection) system_bus = NULL;
	g_autoptr(PolkitSubject) subject = NULL;
	g_autoptr(GPermission) permission = NULL;

	if (gs_utils_is_sandboxed ()) {
		system_bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, cancellable, error);
		if (system_bus == NULL) {
			g_prefix_error (error, "failed to create permission %s: ", id);
			gs_utils_error_convert_gio (error);
			return NULL;
		}
	}
	subject = gs_utils_get_permission_subject (system_bus);
	permission = polkit_permission_new_sync (id, subject, cancellable, error);
	if (permission == NULL) {
		g_prefix_error (error, "failed to create permission %s: ", id);
		gs_utils_error_convert_gio (error);
		return NULL;
	}
	return g_steal_pointer (&permission);
#else
	g_set_error (error,
		     GS_PLUGIN_ERROR,
		     GS_PLUGIN_ERROR_NOT_SUPPORTED,
		     "no PolicyKit, so can't return GPermission for %s", id);
	return NULL;
#endif
}

#ifdef HAVE_POLKIT
static void
get_permission_new_cb (GObject      *source_object,
                       GAsyncResult *result,
                       gpointer      user_data)
{
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
	g_autoptr(GError) local_error = NULL;
	GPermission *permission;

	permission = polkit_permission_new_finish (result, &local_error);
	if (permission == NULL)
		g_task_return_error (task, g_steal_pointer (&local_error));
	else
		g_task_return_pointer (task, permission, g_object_unref);
}

static void
get_permission_bus_cb (GObject      *source_object,
                       GAsyncResult *result,
                       gpointer      user_data)
{
	g_autoptr(GTask) task = g_steal_pointer (&user_data);
	g_autoptr(GDBusConnection) system_bus = NULL;
	g_autoptr(PolkitSubject) subject = NULL;
	g_autoptr(GError) local_error = NULL;

	system_bus = g_bus_get_finish (result, &local_error);
	if (system_bus == NULL) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}
	subject = gs_utils_get_permission_subject (system_bus);
	polkit_permission_new (g_task_get_task_data (task), subject,
			       g_task_get_cancellable (task),
			       get_permission_new_cb, g_object_ref (task));
}
#endif

/**
 * gs_utils_get_permission_async:
 * @id: a polkit action ID, for example `org.freedesktop.packagekit.trigger-offline-update`
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: callback for when the asynchronous operation is complete
 * @user_data: data to pass to @callback
 *
 * Asynchronously gets a #GPermission object representing the given polkit
 * action @id.
 *
 * Since: 42
 */
void
gs_utils_get_permission_async (const gchar         *id,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;

	g_return_if_fail (id != NULL);
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (NULL, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_utils_get_permission_async);

#ifdef HAVE_POLKIT
	g_task_set_task_data (task, g_strdup (id), g_free);
	if (gs_utils_is_sandboxed ())
		g_bus_get (G_BUS_TYPE_SYSTEM, cancellable,
			   get_permission_bus_cb, g_steal_pointer (&task));
	else
		polkit_permission_new (id, NULL, cancellable,
				       get_permission_new_cb, g_steal_pointer (&task));
#else
	g_task_return_new_error (task,
				 GS_PLUGIN_ERROR,
				 GS_PLUGIN_ERROR_NOT_SUPPORTED,
				 "no PolicyKit, so can't return GPermission for %s", id);
#endif
}

/**
 * gs_utils_get_permission_finish:
 * @result: result of the asynchronous operation
 * @error: return location for a #GError, or %NULL
 *
 * Finish an asynchronous operation started with gs_utils_get_permission_async().
 *
 * Returns: (transfer full): a #GPermission representing the given action ID
 * Since: 42
 */
GPermission *
gs_utils_get_permission_finish (GAsyncResult  *result,
                                GError       **error)
{
	g_return_val_if_fail (g_task_is_valid (result, NULL), NULL);
	g_return_val_if_fail (g_async_result_is_tagged (result, gs_utils_get_permission_async), NULL);
	g_return_val_if_fail (error == NULL || *error == NULL, NULL);

	return g_task_propagate_pointer (G_TASK (result), error);
}

/**
 * gs_utils_get_content_type:
 * @file: A GFile
 * @cancellable: A #GCancellable, or %NULL
 * @error: A #GError, or %NULL
 *
 * Gets the standard content type for a file.
 *
 * Returns: the content type, or %NULL, e.g. "text/plain"
 */
gchar *
gs_utils_get_content_type (GFile *file,
			   GCancellable *cancellable,
			   GError **error)
{
	const gchar *tmp;
	g_autoptr(GFileInfo) info = NULL;

	/* get content type */
	info = g_file_query_info (file,
				  G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
				  G_FILE_QUERY_INFO_NONE,
				  cancellable,
				  error);
	if (info == NULL)
		return NULL;
	tmp = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
	if (tmp == NULL)
		return NULL;
	return g_strdup (tmp);
}

/**
 * gs_utils_get_content_type_async:
 * @file: a #GFile
 * @cancellable: a #GCancellable, or %NULL
 * @callback: callback for when the asynchronous operation is complete
 * @user_data: data to pass to @callback
 *
 * Asynchronously get the standard content type for the @file.
 * Finish the operation with @gs_utils_get_content_type_finish.
 *
 * Since: 47
 */
void
gs_utils_get_content_type_async (GFile *file,
				 GCancellable *cancellable,
				 GAsyncReadyCallback callback,
				 gpointer user_data)
{
	g_return_if_fail (G_IS_FILE (file));

	g_file_query_info_async (file,
				 G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
				 G_FILE_QUERY_INFO_NONE,
				 G_PRIORITY_DEFAULT,
				 cancellable,
				 callback,
				 user_data);
}

/**
 * gs_utils_get_content_type_finish:
 * @file: a #GFile
 * @result: result of the asynchronous operation
 * @error: return location for a #GError, or %NULL
 *
 * Finish an asynchronous operation started with gs_utils_get_content_type_async().
 *
 * Returns: the content type, or %NULL, e.g. "text/plain"
 *
 * Since: 47
 **/
gchar *
gs_utils_get_content_type_finish (GFile *file,
				  GAsyncResult *result,
				  GError **error)
{
	const gchar *tmp;
	g_autoptr(GFileInfo) info = NULL;

	info = g_file_query_info_finish (file, result, error);
	if (info == NULL)
		return NULL;
	tmp = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
	if (tmp == NULL)
		return NULL;
	return g_strdup (tmp);
}

/**
 * gs_utils_strv_fnmatch:
 * @strv: A NUL-terminated list of strings
 * @str: A string
 *
 * Matches a string against a list of globs.
 *
 * Returns: %TRUE if the list matches
 */
gboolean
gs_utils_strv_fnmatch (gchar **strv, const gchar *str)
{
	guint i;

	/* empty */
	if (strv == NULL)
		return FALSE;

	/* look at each one */
	for (i = 0; strv[i] != NULL; i++) {
		if (fnmatch (strv[i], str, 0) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * gs_utils_sort_key:
 * @str: A string to convert to a sort key
 *
 * Useful to sort strings in a locale-sensitive, presentational way.
 * Case is ignored and utf8 collation is used (e.g. accents are ignored).
 *
 * Returns: a newly allocated string sort key
 */
gchar *
gs_utils_sort_key (const gchar *str)
{
	g_autofree gchar *casefolded = g_utf8_casefold (str, -1);
	return g_utf8_collate_key (casefolded, -1);
}

/**
 * gs_utils_sort_strcmp:
 * @str1: (nullable): A string to compare
 * @str2: (nullable): A string to compare
 *
 * Compares two strings in a locale-sensitive, presentational way.
 * Case is ignored and utf8 collation is used (e.g. accents are ignored). %NULL
 * is sorted before all non-%NULL strings, and %NULLs compare equal.
 *
 * Returns: < 0 if str1 is before str2, 0 if equal, > 0 if str1 is after str2
 */
gint
gs_utils_sort_strcmp (const gchar *str1, const gchar *str2)
{
	g_autofree gchar *key1 = (str1 != NULL) ? gs_utils_sort_key (str1) : NULL;
	g_autofree gchar *key2 = (str2 != NULL) ? gs_utils_sort_key (str2) : NULL;
	return g_strcmp0 (key1, key2);
}

/**
 * gs_utils_desktop_app_info_new_from_filename:
 * @filename: the path of a .desktop file
 *
 * Like g_desktop_app_info_new_from_filename(), but in a Flatpak sandbox it
 * also loads the launchers of the host, which GLib refuses there as their
 * program, /usr/bin/flatpak or an app of the system, is not in the sandbox.
 * Such an app info must not be launched from here: launch the file of
 * gs_utils_desktop_app_info_get_filename() on the host instead.
 *
 * Returns: (transfer full) (nullable): a #GDesktopAppInfo, or %NULL
 *
 * Since: 51
 **/
GDesktopAppInfo *
gs_utils_desktop_app_info_new_from_filename (const gchar *filename)
{
	GDesktopAppInfo *app_info;
	g_autoptr(GKeyFile) key_file = NULL;
	g_autofree gchar *exec = NULL;

	app_info = g_desktop_app_info_new_from_filename (filename);
	if (app_info != NULL || !gs_utils_is_sandboxed ())
		return app_info;

	key_file = g_key_file_new ();
	if (!g_key_file_load_from_file (key_file, filename, G_KEY_FILE_KEEP_TRANSLATIONS, NULL))
		return NULL;
	exec = g_key_file_get_string (key_file, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
	if (exec == NULL)
		return NULL;

	/* The programs of the host, flatpak or the apps of the system, are
	 * not in the sandbox; the app info only stands for the file, which
	 * the host launches, so any program that is here will do. */
	g_key_file_set_string (key_file, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC,
			       g_str_has_prefix (exec, "/usr/bin/flatpak ") ? exec + strlen ("/usr/bin/") : "true");
	g_key_file_remove_key (key_file, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_TRY_EXEC, NULL);
	app_info = g_desktop_app_info_new_from_keyfile (key_file);
	if (app_info != NULL)
		g_object_set_data_full (G_OBJECT (app_info), "gs-filename", g_strdup (filename), g_free);

	return app_info;
}

/**
 * gs_utils_desktop_app_info_get_filename:
 * @app_info: a #GDesktopAppInfo
 *
 * Gets the .desktop file of @app_info, also for one of
 * gs_utils_desktop_app_info_new_from_filename().
 *
 * Returns: (nullable): the path of the file, or %NULL
 *
 * Since: 51
 **/
const gchar *
gs_utils_desktop_app_info_get_filename (GDesktopAppInfo *app_info)
{
	const gchar *filename = g_object_get_data (G_OBJECT (app_info), "gs-filename");

	return filename != NULL ? filename : g_desktop_app_info_get_filename (app_info);
}

/**
 * gs_utils_get_desktop_app_info:
 * @id: A desktop ID, e.g. "gimp.desktop"
 *
 * Gets a a #GDesktopAppInfo taking into account the kde4- prefix.
 * If the given @id doesn not have a ".desktop" suffix, it will add one to it
 * for convenience.
 *
 * Returns: a #GDesktopAppInfo for a specific ID, or %NULL
 */
GDesktopAppInfo *
gs_utils_get_desktop_app_info (const gchar *id)
{
	GDesktopAppInfo *app_info;
	g_autofree gchar *desktop_id = NULL;

	/* for convenience, if the given id doesn't have the required .desktop
	 * suffix, we add it here */
	if (!g_str_has_suffix (id, ".desktop")) {
		desktop_id = g_strconcat (id, ".desktop", NULL);
		id = desktop_id;
	}

	/* try to get the standard app-id */
	app_info = g_desktop_app_info_new (id);

	/* in a Flatpak sandbox, the launchers of Flatpak apps are refused, see
	 * gs_utils_desktop_app_info_new_from_filename(), and the system apps
	 * are the ones of the host */
	if (app_info == NULL && gs_utils_is_sandboxed ()) {
		g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func (g_free);
		const gchar * const *system_dirs = g_get_system_data_dirs ();

		const gchar *flatpak_system_dir = g_getenv ("FLATPAK_SYSTEM_DIR");

		g_ptr_array_add (dirs, g_strdup (g_get_user_data_dir ()));
		for (gsize i = 0; system_dirs[i] != NULL; i++)
			g_ptr_array_add (dirs, g_strdup (system_dirs[i]));
		/* the exports of the Flatpak installations of the host, which
		 * the sandbox does not have under /run/host */
		g_ptr_array_add (dirs, g_build_filename (g_get_home_dir (), ".local", "share", "flatpak", "exports", "share", NULL));
		g_ptr_array_add (dirs, g_build_filename (flatpak_system_dir != NULL ? flatpak_system_dir : "/var/lib/flatpak",
							 "exports", "share", NULL));
		g_ptr_array_add (dirs, g_strdup (gs_utils_get_host_datadir ()));

		for (guint i = 0; i < dirs->len && app_info == NULL; i++) {
			g_autofree gchar *filename = g_build_filename (g_ptr_array_index (dirs, i), "applications", id, NULL);
			if (g_file_test (filename, G_FILE_TEST_EXISTS))
				app_info = gs_utils_desktop_app_info_new_from_filename (filename);
		}
	}

	/* KDE is a special project because it believes /usr/share/applications
	 * isn't KDE enough. For this reason we support falling back to the
	 * "kde4-" prefixed ID to avoid educating various self-righteous
	 * upstreams about the correct ID to use in the AppData file. */
	if (app_info == NULL) {
		g_autofree gchar *kde_id = NULL;
		kde_id = g_strdup_printf ("%s-%s", "kde4", id);
		app_info = g_desktop_app_info_new (kde_id);
	}

	return app_info;
}

static gboolean
gs_utils_rmtree_real (const gchar *directory, GError **error)
{
	const gchar *filename;
	g_autoptr(GDir) dir = NULL;

	/* try to open */
	dir = g_dir_open (directory, 0, error);
	if (dir == NULL)
		return FALSE;

	/* find each */
	while ((filename = g_dir_read_name (dir))) {
		g_autofree gchar *src = NULL;
		src = g_build_filename (directory, filename, NULL);
		if (g_file_test (src, G_FILE_TEST_IS_DIR) &&
		    !g_file_test (src, G_FILE_TEST_IS_SYMLINK)) {
			if (!gs_utils_rmtree_real (src, error))
				return FALSE;
		} else {
			if (g_unlink (src) != 0) {
				gint err = errno;
				g_set_error (error,
					     GS_PLUGIN_ERROR,
					     GS_PLUGIN_ERROR_DELETE_FAILED,
					     _("Failed to delete file “%s”: %s"), src, g_strerror (err));
				return FALSE;
			}
		}
	}

	if (g_rmdir (directory) != 0) {
		gint err = errno;
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_DELETE_FAILED,
			     _("Failed to delete directory “%s”: %s"), directory, g_strerror (err));
		return FALSE;
	}
	return TRUE;
}

/**
 * gs_utils_rmtree:
 * @directory: A full directory pathname to delete
 * @error: A #GError, or %NULL
 *
 * Deletes a directory from disk and all its contents.
 *
 * Returns: %TRUE for success
 **/
gboolean
gs_utils_rmtree (const gchar *directory, GError **error)
{
	g_debug ("recursively removing directory '%s'", directory);
	return gs_utils_rmtree_real (directory, error);
}

static double pnormaldist (double qn) G_GNUC_CONST;

static double
pnormaldist (double qn)
{
	static const double b[11] = {  1.570796288,      0.03706987906,   -0.8364353589e-3,
				      -0.2250947176e-3,  0.6841218299e-5,  0.5824238515e-5,
				      -0.104527497e-5,   0.8360937017e-7, -0.3231081277e-8,
				       0.3657763036e-10, 0.6936233982e-12 };
	gdouble w1, w3;
	guint i;

	if (qn < 0 || qn > 1)
		return 0; // This is an error case
	if (qn == 0.5)
		return 0;

	w1 = qn;
	if (qn > 0.5)
		w1 = 1.0 - w1;
	w3 = -log (4.0 * w1 * (1.0 - w1));
	w1 = b[0];
	for (i = 1; i < 11; i++)
		w1 = w1 + (b[i] * pow (w3, i));

	if (qn > 0.5)
		return sqrt (w1 * w3);
	else
		return -sqrt (w1 * w3);
}

/* An implementation of
 * https://www.evanmiller.org/ranking-items-with-star-ratings.html
 *
 * See the documentation comment below for an overview. */
static double
estimate_average_score (const uint64_t *score_values,  /* this is s_k in the literature */
                        size_t          n_scores,  /* this is K in the literature */
                        const uint64_t *votes,  /* this is n_k in the literature */
                        double          alpha,
                        double         *out_credible_interval)
{
	double expected_average_score = 0;
	double square_sum = 0;
	double credible_interval;
	uint64_t total_votes = 0;  /* this is N in the literature */

	g_assert (n_scores > 0);

	for (size_t k = 0; k < n_scores; k++)
		total_votes += votes[k];

	for (size_t k = 0; k < n_scores; k++) {
		expected_average_score += (double) score_values[k] * (votes[k] + 1.0) / (total_votes + n_scores);
		square_sum += (double) score_values[k] * score_values[k] * (votes[k] + 1.0) / (total_votes + n_scores);
	}

	credible_interval = 2.0 * pnormaldist (1.0 - alpha / 2.0) * sqrt ((square_sum - expected_average_score * expected_average_score) / (total_votes + n_scores + 1));
	*out_credible_interval = credible_interval;
	return expected_average_score - credible_interval / 2.0;
}

/**
 * gs_utils_estimate_average_rating_score:
 * @score_values: (array length=n_scores): array of possible rating scores and
 *   their values; for a 1-5 star scale, this would be `{1, 2, 3, 4, 5}`
 * @n_scores: length of @score_values and @votes
 * @votes: (array length=n_scores): array of number of votes for each score,
 *   indexed the same as @score_values
 * @out_should_show_score: (out) (optional): return location for a boolean
 *   indicating if there have been enough votes to be able to reliably show an
 *   average score
 *
 * Estimates an average rating score for an app, using the given @votes and the
 * star scale of @score_values.
 *
 * This behaves similarly to the simple mean of the votes, but it does some
 * statistics to calculate a confidence interval on the result. This means that
 * the average rating can be hidden if there have not been enough votes to give
 * a confident mean rating. See @out_should_show_score.
 *
 * The properties that we want for the user interface are:
 *  - Users can rate apps on a 1-5 star scale.
 *  - We show an ‘average’ rating for an app, on the same scale, by combining
 *    the votes weighted by their star score value.
 *  - The ‘average’ rating for an app must be recognisable to users as being an
 *    average of the votes histogram.
 *  - Small numbers of votes (a small sample size) must not allow apps to be
 *    disproportionately ranked. For example, an app with 1 vote of 5/5 must not
 *    be ranked more highly than an app with 200 votes of 4/5 and 200 votes
 *    of 5/5.
 *  - The ‘average’ rating shown for an app must be equal to the rating used for
 *    ranking purposes, or apps may appear to be sorted out of order to users.
 *
 * All these properties can be achieved by
 * [this approach proposed by Evan Miller](https://www.evanmiller.org/ranking-items-with-star-ratings.html)
 * which we implement.
 *
 * At a high level:
 *  - Submitted user votes are treated as samples of a larger population of all
 *    users’ opinions of an app.
 *  - Statistics are used to estimate the mean and variance of the population
 *    average.
 *  - The variance is used to give a credible interval on the population average,
 *    and the lower bound of this credible interval is used as the ‘average’
 *    rating.
 *  - If the credible interval is too wide, the ‘average’ rating should not be
 *    shown, because there have not been enough votes to make it meaningful.
 *
 * The acceptable credible interval is currently set at 0.5 (i.e. half a star),
 * as users will not notice/care about that difference between the ‘average’
 * given in the UI and the mean of the votes histogram. The ‘average’ rating is
 * currently shown to a 0.1 star granularity (e.g. ‘4.1 out of 5’), so if we
 * wanted to guarantee the ‘average’ matching the votes histogram we should set
 * `acceptable_credible_interval = 0.1`. However, this would require at least
 * 176 votes for each app (using 90% confidence), assuming all voters voted in
 * consensus. It would need 4344 votes if voting was polarised. Given that most
 * apps receive 10-50 votes (and only a handful of apps receive more), requiring
 * this level of credibility is not practical.
 *
 * Similarly for the confidence interval, we’ve chosen 90% confidence as
 * anything higher would require too many votes.
 *
 * According to https://www.evanmiller.org/ranking-items-with-star-ratings.html#table
 * for w = 0.5 and 90% confidence, a credible interval can be achieved with
 * 81 uniformly distributed votes, 31 consensus votes, or 168 polarised votes.
 *
 * Returns: an ‘average’ measure of the votes, given as a percentage [0, 100];
 *   this measure is only credible if @out_should_show_score returns true
 **/
unsigned int
gs_utils_estimate_average_rating_score (const uint64_t *score_values,
                                        size_t          n_scores,
                                        const uint64_t *votes,
                                        gboolean       *out_should_show_score)
{
	const double confidence = 0.9;
	const double acceptable_credible_interval = 0.5;  /* half a star; this is w in the literature */
	double estimated_average_score, credible_interval;

	estimated_average_score = estimate_average_score (score_values,
							  n_scores,
							  votes,
							  (1.0 - confidence) * 2.0,
							  &credible_interval);

	if (out_should_show_score != NULL)
		*out_should_show_score = (credible_interval < acceptable_credible_interval);

	/* Scale up to a percentage */
	return estimated_average_score * 20;
}

/**
 * gs_utils_error_add_app_id:
 * @error: a #GError
 * @app: a #GsApp
 *
 * Adds app unique ID prefix to the error.
 *
 * Since: 3.30
 **/
void
gs_utils_error_add_app_id (GError **error, GsApp *app)
{
	g_return_if_fail (GS_APP (app));
	if (error == NULL || *error == NULL)
		return;
	g_prefix_error (error, "{%s} ", gs_app_get_unique_id (app));
}

/**
 * gs_utils_error_add_origin_id:
 * @error: a #GError
 * @origin: a #GsApp
 *
 * Adds origin unique ID prefix to the error.
 *
 * Since: 3.30
 **/
void
gs_utils_error_add_origin_id (GError **error, GsApp *origin)
{
	g_return_if_fail (GS_APP (origin));
	if (error == NULL || *error == NULL)
		return;
	g_prefix_error (error, "[%s] ", gs_app_get_unique_id (origin));
}

/**
 * gs_utils_error_strip_app_id:
 * @error: a #GError
 *
 * Removes a possible app ID prefix from the error, and returns the removed
 * app ID.
 *
 * Returns: A newly allocated string with the app ID
 *
 * Since: 3.30
 **/
gchar *
gs_utils_error_strip_app_id (GError *error)
{
	g_autofree gchar *app_id = NULL;
	g_autofree gchar *msg = NULL;

	if (error == NULL || error->message == NULL)
		return FALSE;

	if (g_str_has_prefix (error->message, "{")) {
		const gchar *endp = strstr (error->message + 1, "} ");
		if (endp != NULL) {
			app_id = g_strndup (error->message + 1,
			                    endp - (error->message + 1));
			msg = g_strdup (endp + 2);
		}
	}

	if (msg != NULL) {
		g_free (error->message);
		error->message = g_steal_pointer (&msg);
	}

	return g_steal_pointer (&app_id);
}

/**
 * gs_utils_error_strip_origin_id:
 * @error: a #GError
 *
 * Removes a possible origin ID prefix from the error, and returns the removed
 * origin ID.
 *
 * Returns: A newly allocated string with the origin ID
 *
 * Since: 3.30
 **/
gchar *
gs_utils_error_strip_origin_id (GError *error)
{
	g_autofree gchar *origin_id = NULL;
	g_autofree gchar *msg = NULL;

	if (error == NULL || error->message == NULL)
		return FALSE;

	if (g_str_has_prefix (error->message, "[")) {
		const gchar *endp = strstr (error->message + 1, "] ");
		if (endp != NULL) {
			origin_id = g_strndup (error->message + 1,
			                       endp - (error->message + 1));
			msg = g_strdup (endp + 2);
		}
	}

	if (msg != NULL) {
		g_free (error->message);
		error->message = g_steal_pointer (&msg);
	}

	return g_steal_pointer (&origin_id);
}

/**
 * gs_utils_error_convert_gdbus:
 * @perror: a pointer to a #GError, or %NULL
 *
 * Converts the #GDBusError to an error with a GsPluginError domain.
 *
 * Returns: %TRUE if the error was converted, or already correct
 **/
gboolean
gs_utils_error_convert_gdbus (GError **perror)
{
	GError *error = perror != NULL ? *perror : NULL;

	/* not set */
	if (error == NULL)
		return FALSE;
	if (error->domain == GS_PLUGIN_ERROR)
		return TRUE;
	if (error->domain != G_DBUS_ERROR)
		return FALSE;
	switch (error->code) {
	case G_DBUS_ERROR_FAILED:
	case G_DBUS_ERROR_NO_REPLY:
	case G_DBUS_ERROR_TIMEOUT:
		error->code = GS_PLUGIN_ERROR_FAILED;
		break;
	case G_DBUS_ERROR_IO_ERROR:
	case G_DBUS_ERROR_NAME_HAS_NO_OWNER:
	case G_DBUS_ERROR_NOT_SUPPORTED:
	case G_DBUS_ERROR_SERVICE_UNKNOWN:
	case G_DBUS_ERROR_UNKNOWN_INTERFACE:
	case G_DBUS_ERROR_UNKNOWN_METHOD:
	case G_DBUS_ERROR_UNKNOWN_OBJECT:
	case G_DBUS_ERROR_UNKNOWN_PROPERTY:
		error->code = GS_PLUGIN_ERROR_NOT_SUPPORTED;
		break;
	case G_DBUS_ERROR_NO_MEMORY:
		error->code = GS_PLUGIN_ERROR_NO_SPACE;
		break;
	case G_DBUS_ERROR_ACCESS_DENIED:
	case G_DBUS_ERROR_AUTH_FAILED:
		error->code = GS_PLUGIN_ERROR_NO_SECURITY;
		break;
	case G_DBUS_ERROR_NO_NETWORK:
		error->code = GS_PLUGIN_ERROR_NO_NETWORK;
		break;
	case G_DBUS_ERROR_INVALID_FILE_CONTENT:
		error->code = GS_PLUGIN_ERROR_INVALID_FORMAT;
		break;
	default:
		g_warning ("can't reliably fixup error code %i in domain %s: %s",
			   error->code, g_quark_to_string (error->domain),
			   error->message);
		error->code = GS_PLUGIN_ERROR_FAILED;
		break;
	}
	error->domain = GS_PLUGIN_ERROR;
	return TRUE;
}

/**
 * gs_utils_error_is_cancelled:
 * @error: (nullable): a #GError
 *
 * Checks whether @error says an operation was cancelled, in the #GIOError
 * or the #GsPluginError domain.
 *
 * Returns: %TRUE if @error is a cancellation error
 *
 * Since: 52
 **/
gboolean
gs_utils_error_is_cancelled (const GError *error)
{
	return g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
	       g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED);
}

/**
 * gs_utils_error_convert_gio:
 * @perror: a pointer to a #GError, or %NULL
 *
 * Converts the #GIOError to an error with a GsPluginError domain.
 *
 * Returns: %TRUE if the error was converted, or already correct
 **/
gboolean
gs_utils_error_convert_gio (GError **perror)
{
	GError *error = perror != NULL ? *perror : NULL;

	/* not set */
	if (error == NULL)
		return FALSE;
	if (error->domain == GS_PLUGIN_ERROR)
		return TRUE;
	if (error->domain != G_IO_ERROR)
		return FALSE;
	switch (error->code) {
	case G_IO_ERROR_FAILED:
	case G_IO_ERROR_NOT_FOUND:
	case G_IO_ERROR_EXISTS:
		error->code = GS_PLUGIN_ERROR_FAILED;
		break;
	case G_IO_ERROR_TIMED_OUT:
		error->code = GS_PLUGIN_ERROR_TIMED_OUT;
		break;
	case G_IO_ERROR_NOT_SUPPORTED:
		error->code = GS_PLUGIN_ERROR_NOT_SUPPORTED;
		break;
	case G_IO_ERROR_CANCELLED:
		error->code = GS_PLUGIN_ERROR_CANCELLED;
		break;
	case G_IO_ERROR_NO_SPACE:
		error->code = GS_PLUGIN_ERROR_NO_SPACE;
		break;
	case G_IO_ERROR_PERMISSION_DENIED:
		error->code = GS_PLUGIN_ERROR_NO_SECURITY;
		break;
	case G_IO_ERROR_HOST_NOT_FOUND:
	case G_IO_ERROR_HOST_UNREACHABLE:
	case G_IO_ERROR_CONNECTION_REFUSED:
	case G_IO_ERROR_PROXY_FAILED:
	case G_IO_ERROR_PROXY_AUTH_FAILED:
	case G_IO_ERROR_PROXY_NOT_ALLOWED:
		error->code = GS_PLUGIN_ERROR_DOWNLOAD_FAILED;
		break;
	case G_IO_ERROR_NETWORK_UNREACHABLE:
		error->code = GS_PLUGIN_ERROR_NO_NETWORK;
		break;
	default:
		g_warning ("can't reliably fixup error code %i in domain %s: %s",
			   error->code, g_quark_to_string (error->domain),
			   error->message);
		error->code = GS_PLUGIN_ERROR_FAILED;
		break;
	}
	error->domain = GS_PLUGIN_ERROR;
	return TRUE;
}

/**
 * gs_utils_error_convert_gresolver:
 * @perror: a pointer to a #GError, or %NULL
 *
 * Converts the #GResolverError to an error with a GsPluginError domain.
 *
 * Returns: %TRUE if the error was converted, or already correct
 **/
gboolean
gs_utils_error_convert_gresolver (GError **perror)
{
	GError *error = perror != NULL ? *perror : NULL;

	/* not set */
	if (error == NULL)
		return FALSE;
	if (error->domain == GS_PLUGIN_ERROR)
		return TRUE;
	if (error->domain != G_RESOLVER_ERROR)
		return FALSE;
	switch (error->code) {
	case G_RESOLVER_ERROR_INTERNAL:
		error->code = GS_PLUGIN_ERROR_FAILED;
		break;
	case G_RESOLVER_ERROR_NOT_FOUND:
	case G_RESOLVER_ERROR_TEMPORARY_FAILURE:
		error->code = GS_PLUGIN_ERROR_DOWNLOAD_FAILED;
		break;
	default:
		g_warning ("can't reliably fixup error code %i in domain %s: %s",
			   error->code, g_quark_to_string (error->domain),
			   error->message);
		error->code = GS_PLUGIN_ERROR_FAILED;
		break;
	}
	error->domain = GS_PLUGIN_ERROR;
	return TRUE;
}

/**
 * gs_utils_get_url_scheme:
 * @url: A URL, e.g. "appstream://gimp.desktop"
 *
 * Gets the scheme from the URL string.
 *
 * Returns: the URL scheme, e.g. "appstream"
 */
gchar *
gs_utils_get_url_scheme	(const gchar *url)
{
	g_autoptr(GUri) uri = NULL;

	/* no data */
	if (url == NULL)
		return NULL;

	/* create URI from URL */
	uri = g_uri_parse (url, SOUP_HTTP_URI_FLAGS, NULL);
	if (!uri)
		return NULL;

	/* success */
	return g_strdup (g_uri_get_scheme (uri));
}

/**
 * gs_utils_get_url_path:
 * @url: A URL, e.g. "appstream://gimp.desktop"
 *
 * Gets the path from the URL string, removing any leading slashes.
 *
 * Returns: the URL path, e.g. "gimp.desktop"
 */
gchar *
gs_utils_get_url_path (const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	const gchar *host;
	const gchar *path;

	uri = g_uri_parse (url, SOUP_HTTP_URI_FLAGS, NULL);
	if (!uri)
		return NULL;

	/* foo://bar -> scheme: foo, host: bar, path: / */
	/* foo:bar -> scheme: foo, host: (empty string), path: /bar */
	host = g_uri_get_host (uri);
	path = g_uri_get_path (uri);
	if (host != NULL && *host != '\0')
		path = host;

	/* trim any leading slashes */
	while (*path == '/')
		path++;

	/* success */
	return g_strdup (path);
}

/**
 * gs_user_agent:
 *
 * Gets the user agent to use for remote requests.
 *
 * Returns: the user-agent, e.g. "gnome-software/3.22.1"
 */
const gchar *
gs_user_agent (void)
{
	return PACKAGE_NAME "/" PACKAGE_VERSION;
}

/**
 * gs_utils_append_key_value:
 * @str: A #GString
 * @align_len: The alignment of the @value compared to the @key
 * @key: The text to use as a title
 * @value: The text to use as a value
 *
 * Adds a line to an existing string, padding the key to a set number of spaces.
 *
 * Since: 3.26
 */
void
gs_utils_append_key_value (GString *str, gsize align_len,
			   const gchar *key, const gchar *value)
{
	gsize len = 0;

	g_return_if_fail (str != NULL);
	g_return_if_fail (value != NULL);

	if (key != NULL) {
		len = strlen (key) + 2;
		g_string_append (str, key);
		g_string_append (str, ": ");
	}
	for (gsize i = len; i < align_len + 1; i++)
		g_string_append (str, " ");
	g_string_append (str, value);
	g_string_append (str, "\n");
}

/**
 * gs_utils_unique_id_compat_convert:
 * @data_id: (nullable): A string that may be a unique component ID
 *
 * Converts the unique ID string from its legacy 6-part form into
 * a new-style 5-part AppStream data-id.
 * Does nothing if the string is already valid.
 *
 * See !583 for the history of this conversion.
 *
 * Returns: (nullable): A newly allocated string with the new-style data-id, or %NULL if input was no valid ID.
 *
 * Since: 40
 **/
gchar*
gs_utils_unique_id_compat_convert (const gchar *data_id)
{
	g_auto(GStrv) parts = NULL;
	if (data_id == NULL)
		return NULL;

	/* check for the most common case first: data-id is already valid */
	if (as_utils_data_id_valid (data_id))
		return g_strdup (data_id);

	parts = g_strsplit (data_id, "/", -1);
	if (g_strv_length (parts) != 6)
		return NULL;
	return g_strdup_printf ("%s/%s/%s/%s/%s",
				parts[0],
				parts[1],
				parts[2],
				parts[4],
				parts[5]);
}

static const gchar *
_fix_data_id_part (const gchar *value)
{
	if (!value || !*value)
		return "*";

	return value;
}

/**
 * gs_utils_build_unique_id:
 * @scope: Scope of the metadata as #AsComponentScope e.g. %AS_COMPONENT_SCOPE_SYSTEM
 * @bundle_kind: Bundling system providing this data, e.g. 'package' or 'flatpak'
 * @origin: Origin string, e.g. 'os' or 'gnome-apps-nightly'
 * @cid: AppStream component ID, e.g. 'org.freedesktop.appstream.cli'
 * @branch: Branch, e.g. '3-20' or 'master'
 *
 * Builds an identifier string unique to the individual dataset using the supplied information.
 * It's similar to as_utils_build_data_id(), except it respects the @origin for the packages.
 *
 * Returns: (transfer full): a unique ID, free with g_free(), when no longer needed.
 *
 * Since: 41
 */
gchar *
gs_utils_build_unique_id (AsComponentScope scope,
			  AsBundleKind bundle_kind,
			  const gchar *origin,
			  const gchar *cid,
			  const gchar *branch)
{
	const gchar *scope_str = NULL;
	const gchar *bundle_str = NULL;

	if (scope != AS_COMPONENT_SCOPE_UNKNOWN)
		scope_str = as_component_scope_to_string (scope);
	if (bundle_kind != AS_BUNDLE_KIND_UNKNOWN)
		bundle_str = as_bundle_kind_to_string (bundle_kind);

	return g_strdup_printf ("%s/%s/%s/%s/%s",
				_fix_data_id_part (scope_str),
				_fix_data_id_part (bundle_str),
				_fix_data_id_part (origin),
				_fix_data_id_part (cid),
				_fix_data_id_part (branch));
}

/**
 * gs_utils_get_file_size:
 * @filename: a file name to get the size of; it can be a file or a directory
 * @include_func: (nullable) (scope call): optional callback to limit what files to count
 * @user_data: user data passed to the @include_func
 * @cancellable: (nullable): an optional #GCancellable or %NULL
 *
 * Gets the size of the file or a directory identified by @filename.
 *
 * When the @include_func is not %NULL, it can limit which files are included
 * in the resulting size. When it's %NULL, all files and subdirectories are included.
 *
 * Returns: disk size of the @filename; or 0 when not found
 *
 * Since: 41
 **/
guint64
gs_utils_get_file_size (const gchar *filename,
			GsFileSizeIncludeFunc include_func,
			gpointer user_data,
			GCancellable *cancellable)
{
	guint64 size = 0;

	g_return_val_if_fail (filename != NULL, 0);

	if (g_file_test (filename, G_FILE_TEST_IS_DIR)) {
		GSList *dirs_to_do = NULL;
		gsize base_len = strlen (filename);

		/* The `include_func()` expects a path relative to the `filename`, without
		   a leading dir separator. As the `dirs_to_do` contains the full path,
		   constructed with `g_build_filename()`, the added dir separator needs
		   to be skipped, when it's not part of the `filename` already. */
		if (!g_str_has_suffix (filename, G_DIR_SEPARATOR_S))
			base_len++;

		dirs_to_do = g_slist_prepend (dirs_to_do, g_strdup (filename));
		while (dirs_to_do != NULL && !g_cancellable_is_cancelled (cancellable)) {
			g_autofree gchar *path = NULL;
			g_autoptr(GDir) dir = NULL;

			/* Steal the top `path` out of the `dirs_to_do`. */
			path = dirs_to_do->data;
			dirs_to_do = g_slist_remove (dirs_to_do, path);

			dir = g_dir_open (path, 0, NULL);
			if (dir) {
				const gchar *name;
				while (name = g_dir_read_name (dir), name != NULL && !g_cancellable_is_cancelled (cancellable)) {
					g_autofree gchar *full_path = g_build_filename (path, name, NULL);
					GStatBuf st;

					if (g_stat (full_path, &st) == 0 && (include_func == NULL ||
					    include_func (full_path + base_len,
							  g_file_test (full_path, G_FILE_TEST_IS_SYMLINK) ? G_FILE_TEST_IS_SYMLINK :
							  S_ISDIR (st.st_mode) ? G_FILE_TEST_IS_DIR :
							  G_FILE_TEST_IS_REGULAR,
							  user_data))) {
						if (S_ISDIR (st.st_mode)) {
							/* Skip symlinks, they can point to a shared storage */
							if (!g_file_test (full_path, G_FILE_TEST_IS_SYMLINK))
								dirs_to_do = g_slist_prepend (dirs_to_do, g_steal_pointer (&full_path));
						} else {
							size += st.st_size;
						}
					}
				}
			}
		}
		g_slist_free_full (dirs_to_do, g_free);
	} else {
		GStatBuf st;

		if (g_stat (filename, &st) == 0)
			size = st.st_size;
	}

	return size;
}

#define METADATA_ETAG_ATTRIBUTE "xattr::gnome-software::etag"

/**
 * gs_utils_get_file_etag:
 * @file: a file to get the ETag for
 * @last_modified_date_out: (out callee-allocates) (transfer full) (optional) (nullable):
 *   return location for the last modified date of the file (%NULL to ignore),
 *   or %NULL if unknown
 * @cancellable: (nullable): an optional #GCancellable or %NULL
 *
 * Gets the ETag for the @file, previously stored by
 * gs_utils_set_file_etag().
 *
 * Returns: (nullable) (transfer full): The ETag stored for the @file,
 *    or %NULL, when the file does not exist, no ETag is stored for it
 *    or other error occurs.
 *
 * Since: 43
 **/
gchar *
gs_utils_get_file_etag (GFile         *file,
                        GDateTime    **last_modified_date_out,
                        GCancellable  *cancellable)
{
	g_autoptr(GFileInfo) info = NULL;
	const gchar *attributes;
	g_autoptr(GError) local_error = NULL;

	g_return_val_if_fail (G_IS_FILE (file), NULL);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), NULL);

	if (last_modified_date_out == NULL)
		attributes = METADATA_ETAG_ATTRIBUTE;
	else
		attributes = METADATA_ETAG_ATTRIBUTE "," G_FILE_ATTRIBUTE_TIME_MODIFIED;

	info = g_file_query_info (file, attributes, G_FILE_QUERY_INFO_NONE, cancellable, &local_error);

	if (info == NULL) {
		g_debug ("Error getting attribute ‘%s’ for file ‘%s’: %s",
			 METADATA_ETAG_ATTRIBUTE, g_file_peek_path (file), local_error->message);

		if (last_modified_date_out != NULL)
			*last_modified_date_out = NULL;

		return NULL;
	}

	if (last_modified_date_out != NULL)
		*last_modified_date_out = g_file_info_get_modification_date_time (info);

	return g_strdup (g_file_info_get_attribute_string (info, METADATA_ETAG_ATTRIBUTE));
}

/**
 * gs_utils_set_file_etag:
 * @file: a file to get the ETag for
 * @etag: (nullable): an ETag to set
 * @cancellable: (nullable): an optional #GCancellable or %NULL
 *
 * Sets the ETag for the @file. When the @etag is %NULL or an empty
 * string, then unsets the ETag for the @file. The ETag can be read
 * back with gs_utils_get_file_etag().
 *
 * The @file should exist, otherwise the function fails.
 *
 * Returns: whether succeeded.
 *
 * Since: 42
 **/
gboolean
gs_utils_set_file_etag (GFile        *file,
                        const gchar  *etag,
                        GCancellable *cancellable)
{
	g_autoptr(GError) local_error = NULL;

	g_return_val_if_fail (G_IS_FILE (file), FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);

	if (etag == NULL || *etag == '\0') {
		if (!g_file_set_attribute (file, METADATA_ETAG_ATTRIBUTE, G_FILE_ATTRIBUTE_TYPE_INVALID,
					   NULL, G_FILE_QUERY_INFO_NONE, cancellable, &local_error)) {
			g_debug ("Error clearing attribute ‘%s’ on file ‘%s’: %s",
				 METADATA_ETAG_ATTRIBUTE, g_file_peek_path (file), local_error->message);
			return FALSE;
		}

		return TRUE;
	}

	if (!g_file_set_attribute_string (file, METADATA_ETAG_ATTRIBUTE, etag, G_FILE_QUERY_INFO_NONE, cancellable, &local_error)) {
		g_debug ("Error setting attribute ‘%s’ to ‘%s’ on file ‘%s’: %s",
			 METADATA_ETAG_ATTRIBUTE, etag, g_file_peek_path (file), local_error->message);
		return FALSE;
	}

	return TRUE;
}

/**
 * gs_utils_get_upgrade_background:
 * @version: (nullable): version string of the upgrade (which must be non-empty
 *   if provided), or %NULL if unknown
 *
 * Get the path to a background image to display as the background for a banner
 * advertising an upgrade to the given @version.
 *
 * If a path is returned, it’s guaranteed to exist on the file system.
 *
 * Vendors can drop their customised backgrounds in this directory for them to
 * be used by gnome-software. See `doc/vendor-customisation.md`.
 *
 * Returns: (transfer full) (type filename) (nullable): path to an upgrade
 *   background image to use, or %NULL if a suitable one didn’t exist
 * Since: 42
*/
gchar *
gs_utils_get_upgrade_background (const gchar *version)
{
	g_autofree gchar *filename = NULL;
	g_autofree gchar *os_id = g_get_os_info (G_OS_INFO_KEY_ID);

	g_return_val_if_fail (version == NULL || *version != '\0', NULL);

	if (version != NULL) {
		filename = g_strdup_printf (DATADIR "/gnome-software/backgrounds/%s-%s.png", os_id, version);
		if (g_file_test (filename, G_FILE_TEST_EXISTS))
			return g_steal_pointer (&filename);
		g_clear_pointer (&filename, g_free);
	}

	filename = g_strdup_printf (DATADIR "/gnome-software/backgrounds/%s.png", os_id);
	if (g_file_test (filename, G_FILE_TEST_EXISTS))
		return g_steal_pointer (&filename);
	g_clear_pointer (&filename, g_free);

	return NULL;
}

/**
 * gs_utils_app_sort_name:
 * @app1: a #GsApp
 * @app2: another #GsApp
 * @user_data: data passed to the sort function
 *
 * Comparison function to sort apps in increasing alphabetical order of name.
 *
 * This is suitable for passing to gs_app_list_sort().
 *
 * Returns: a strcmp()-style sort value comparing @app1 to @app2
 * Since: 43
 */
gint
gs_utils_app_sort_name (GsApp    *app1,
                        GsApp    *app2,
                        gpointer  user_data)
{
	return gs_utils_sort_strcmp (gs_app_get_name (app1), gs_app_get_name (app2));
}

/**
 * gs_utils_app_sort_match_value:
 * @app1: a #GsApp
 * @app2: another #GsApp
 * @user_data: data passed to the sort function
 *
 * Comparison function to sort apps in decreasing order of match value
 * (#GsApp:match-value).
 *
 * This is suitable for passing to gs_app_list_sort().
 *
 * Returns: a strcmp()-style sort value comparing @app1 to @app2
 * Since: 43
 */
gint
gs_utils_app_sort_match_value (GsApp    *app1,
                               GsApp    *app2,
                               gpointer  user_data)
{
	return gs_app_get_match_value (app2) - gs_app_get_match_value (app1);
}

/**
 * gs_utils_app_sort_priority:
 * @app1: a #GsApp
 * @app2: another #GsApp
 * @user_data: data passed to the sort function
 *
 * Comparison function to sort apps in increasing order of their priority
 * (#GsApp:priority).
 *
 * This is suitable for passing to gs_app_list_sort().
 *
 * Returns: a strcmp()-style sort value comparing @app1 to @app2
 * Since: 43
 */
gint
gs_utils_app_sort_priority (GsApp    *app1,
                            GsApp    *app2,
                            gpointer  user_data)
{
	return gs_app_compare_priority (app1, app2);
}

/**
 * gs_utils_gstring_replace:
 * @str: a #GString to replace the text in
 * @find: a text to find
 * @replace: a text to replace the found text with
 *
 * Replaces all @find occurrences in @str with @replace.
 *
 * Since: 45
 **/
void
gs_utils_gstring_replace (GString *str,
			  const gchar *find,
			  const gchar *replace)
{
#if AS_CHECK_VERSION(1, 0, 0)
	as_gstring_replace (str, find, replace, 0);
#else
	as_gstring_replace2 (str, find, replace, 0);
#endif
}

static gint
get_app_kind_rank (GsApp *app)
{
	switch (gs_app_get_kind (app)) {
	case AS_COMPONENT_KIND_DESKTOP_APP:
		return 2;
	case AS_COMPONENT_KIND_WEB_APP:
		return 3;
	case AS_COMPONENT_KIND_RUNTIME:
		return 4;
	case AS_COMPONENT_KIND_ADDON:
		return 5;
	case AS_COMPONENT_KIND_CODEC:
	case AS_COMPONENT_KIND_FONT:
		return 6;
	case AS_COMPONENT_KIND_INPUT_METHOD:
		return 7;
	default:
		if (gs_app_get_special_kind (app) == GS_APP_SPECIAL_KIND_OS_UPDATE)
			return 1;
		else
			return 8;
	}
}

/**
 * gs_utils_app_sort_kind:
 * @app1: a #GsApp
 * @app2: another #GsApp
 *
 * Comparison function to sort apps by Appstream kind, then by
 * increasing alphabetical order of name.
 *
 * This is useful for sorting apps with multiple kinds (E.g Updates /
 * Updated pages), as opposed to category pages where all apps are of
 * the same kind.
 *
 * Returns: < 0 if app1 is before app2, 0 if equal, > 0 if app1 is after app2
 *
 * Since: 47
 **/
gint
gs_utils_app_sort_kind (GsApp *app1, GsApp *app2)
{
	gint rank1, rank2;

	rank1 = get_app_kind_rank (app1);
	rank2 = get_app_kind_rank (app2);

	/* sort apps by name if they are of same kind */
	if (rank1 == rank2)
		return gs_utils_app_sort_name (app1, app2, NULL);

	return rank1 < rank2 ? -1 : 1;
}

/**
 * gs_utils_compare_versions:
 * @ver1: the first version string
 * @ver2: the second version string
 *
 * Compares @ver1 and @ver2, return value as `strcmp()`, that is, a number
 * below zero, when the @ver1 is before @ver2 zero, when @ver1 is the same
 * as @ver2, and a number above zero, when @ver1 is lower than @ver2.
 *
 * Returns: a compare result of the two version string comparison
 *
 * Since: 48
 **/
gint
gs_utils_compare_versions (const gchar *ver1,
			   const gchar *ver2)
{
	int rc;

	if (ver1 == NULL || ver2 == NULL)
		return ver1 == ver2 ? 0 : ver1 == NULL ? -1 : 1;

	/* compare with epoch */
	rc = as_vercmp (ver1, ver2, AS_VERCMP_FLAG_NONE);
	if (rc > 0) {
		/* the version can sometimes end with a non-version string, common
		   in both strings, which can confuse the comparison, thus try without
		   the suffix, if such exists and is not a number. For example:
		   "2:2.1-61.fc40" and "2:2.1-61.1.fc40" is reported as a downgrade,
		   but without the common suffix ".fc40" it's correctly reported
		   as an update.

		   FIXME: Eventually this needs to be factored out into a plugin-specific
		   implementation so we can use
		   https://github.com/PackageKit/PackageKit/issues/826. */
		size_t lenv1, lenv2;

		lenv1 = strlen (ver1);
		lenv2 = strlen (ver2);

		for (size_t i = 0; i < lenv1 && i < lenv2; i++) {
			if (ver1[lenv1 - i - 1] != ver2[lenv2 - i - 1] ||
			    ver1[lenv1 - i - 1] == '.' ||
			    ver1[lenv1 - i - 1] == '-') {
				if (i > 0 && !g_ascii_isdigit (ver1[lenv1 - i])) {
					g_autofree gchar *cut_v1 = g_strndup (ver1, lenv1 - i - 1);
					g_autofree gchar *cut_v2 = g_strndup (ver2, lenv2 - i - 1);
					rc = as_vercmp (cut_v1, cut_v2, AS_VERCMP_FLAG_NONE);
				}
				break;
			}
		}
	}

	return rc;
}

/**
 * gs_utils_filter_apps_for_plugin:
 * @list: a list of apps
 * @plugin: a plugin to filter apps for
 *
 * Extracts all apps belonging to the @plugin from the @list,
 * traversing proxy apps as well.
 *
 * The returned list can be empty, but it will never be %NULL.
 *
 * Returns: (transfer full): a new app list with apps owned by the @plugin only
 *
 * Since: 52
 **/
GsAppList *
gs_utils_filter_apps_for_plugin (GsAppList *list,
				 GsPlugin *plugin)
{
	GsAppList *new_list;

	g_return_val_if_fail (GS_IS_APP_LIST (list), NULL);
	g_return_val_if_fail (GS_IS_PLUGIN (plugin), NULL);

	new_list = gs_app_list_new ();

	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);

		if (gs_app_has_management_plugin (app, plugin)) {
			gs_app_list_add (new_list, app);
		} else if (gs_app_has_quirk (app, GS_APP_QUIRK_IS_PROXY)) {
			GsAppList *related = gs_app_get_related (app);

			if (related == NULL)
				continue;

			for (guint j = 0; j < gs_app_list_length (related); j++) {
				GsApp *related_app = gs_app_list_index (related, j);

				if (gs_app_has_management_plugin (related_app, plugin))
					gs_app_list_add (new_list, related_app);
			}
		}
	}

	return new_list;
}

/**
 * gs_utils_is_sandboxed:
 *
 * Gets whether gnome-software runs in a Flatpak sandbox, in which case the
 * system it manages is the host, seen under `/run/host`.
 *
 * Returns: %TRUE if running in a Flatpak sandbox
 *
 * Since: 51
 **/
gboolean
gs_utils_is_sandboxed (void)
{
	static gsize sandboxed = 0;

	if (g_once_init_enter (&sandboxed))
		g_once_init_leave (&sandboxed, g_file_test ("/.flatpak-info", G_FILE_TEST_EXISTS) ? 2 : 1);

	return sandboxed == 2;
}

/**
 * gs_utils_get_host_datadir:
 *
 * Gets the data directory of the system gnome-software manages, which is
 * `/usr/share` of the host also when running in a Flatpak sandbox.
 *
 * Returns: the directory, as it can be opened from here
 *
 * Since: 51
 **/
const gchar *
gs_utils_get_host_datadir (void)
{
	return gs_utils_is_sandboxed () ? "/run/host/usr/share" : "/usr/share";
}

static gint
gs_utils_compare_strings (gconstpointer a,
			  gconstpointer b)
{
	return g_strcmp0 (*(const gchar * const *) a, *(const gchar * const *) b);
}

/**
 * gs_utils_compile_host_schema_overrides:
 * @host_schemas_dir: the schemas directory of the host
 * @schema_file: the `org.gnome.software` schema of this build
 * @cache_dir: the directory to compile the schema into
 * @error: a #GError, or %NULL
 *
 * Compiles @schema_file together with the parts of the overrides in
 * @host_schemas_dir which are for `org.gnome.software` into @cache_dir, so
 * that the defaults of the host, such as the official repositories of the
 * distribution, are the defaults of this build too. The overrides are
 * applied in the order of their file names, as on the host. @cache_dir is
 * only compiled again when the schema or the overrides changed.
 *
 * Returns: (transfer full) (nullable): @cache_dir with the compiled schema,
 *   or %NULL if the host has no overrides for `org.gnome.software` or on
 *   error
 *
 * Since: 51
 **/
gchar *
gs_utils_compile_host_schema_overrides (const gchar  *host_schemas_dir,
					const gchar  *schema_file,
					const gchar  *cache_dir,
					GError      **error)
{
	const gchar *schema_id = "org.gnome.software";
	const gchar *name;
	g_autoptr(GDir) host_dir = NULL;
	g_autoptr(GDir) old_dir = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GPtrArray) overrides = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GPtrArray) override_names = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GChecksum) checksum = g_checksum_new (G_CHECKSUM_SHA256);
	g_autofree gchar *schema = NULL;
	g_autofree gchar *stamp_file = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *compiled_file = NULL;
	g_autofree gchar *compiler_stderr = NULL;
	gint wait_status = 0;
	const gchar *argv[] = { "glib-compile-schemas", cache_dir, NULL };

	g_return_val_if_fail (host_schemas_dir != NULL, NULL);
	g_return_val_if_fail (schema_file != NULL, NULL);
	g_return_val_if_fail (cache_dir != NULL, NULL);

	host_dir = g_dir_open (host_schemas_dir, 0, NULL);
	if (host_dir == NULL)
		return NULL;
	while ((name = g_dir_read_name (host_dir)) != NULL) {
		if (g_str_has_suffix (name, ".gschema.override"))
			g_ptr_array_add (names, g_strdup (name));
	}
	g_ptr_array_sort (names, gs_utils_compare_strings);

	/* Only the group of this schema: the overrides of schemas which
	 * aren't there would only make glib-compile-schemas complain. */
	for (guint i = 0; i < names->len; i++) {
		g_autofree gchar *filename = g_build_filename (host_schemas_dir, g_ptr_array_index (names, i), NULL);
		g_autoptr(GKeyFile) host_file = g_key_file_new ();
		g_autoptr(GKeyFile) file = g_key_file_new ();
		g_auto(GStrv) keys = NULL;
		g_autoptr(GError) local_error = NULL;
		gchar *data;

		if (!g_key_file_load_from_file (host_file, filename, G_KEY_FILE_NONE, &local_error)) {
			g_debug ("Ignoring the override %s: %s", filename, local_error->message);
			continue;
		}
		keys = g_key_file_get_keys (host_file, schema_id, NULL, NULL);
		if (keys == NULL || keys[0] == NULL)
			continue;
		for (guint j = 0; keys[j] != NULL; j++) {
			g_autofree gchar *value = g_key_file_get_value (host_file, schema_id, keys[j], NULL);
			if (value != NULL)
				g_key_file_set_value (file, schema_id, keys[j], value);
		}
		data = g_key_file_to_data (file, NULL, NULL);
		g_checksum_update (checksum, (const guchar *) g_ptr_array_index (names, i), -1);
		g_checksum_update (checksum, (const guchar *) data, -1);
		g_ptr_array_add (overrides, data);
		g_ptr_array_add (override_names, g_strdup (g_ptr_array_index (names, i)));
	}
	if (overrides->len == 0)
		return NULL;

	if (!g_file_get_contents (schema_file, &schema, NULL, error))
		return NULL;
	g_checksum_update (checksum, (const guchar *) schema, -1);

	stamp_file = g_build_filename (cache_dir, "stamp", NULL);
	compiled_file = g_build_filename (cache_dir, "gschemas.compiled", NULL);
	if (g_file_get_contents (stamp_file, &stamp, NULL, NULL) &&
	    g_strcmp0 (stamp, g_checksum_get_string (checksum)) == 0 &&
	    g_file_test (compiled_file, G_FILE_TEST_EXISTS))
		return g_strdup (cache_dir);

	if (g_mkdir_with_parents (cache_dir, 0755) != 0) {
		gint errsv = errno;
		g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errsv),
			     "Failed to create %s: %s", cache_dir, g_strerror (errsv));
		return NULL;
	}
	/* the files of an earlier compile, whose overrides can be gone */
	old_dir = g_dir_open (cache_dir, 0, error);
	if (old_dir == NULL)
		return NULL;
	while ((name = g_dir_read_name (old_dir)) != NULL) {
		g_autofree gchar *filename = g_build_filename (cache_dir, name, NULL);
		g_unlink (filename);
	}

	{
		g_autofree gchar *filename = g_build_filename (cache_dir, "org.gnome.software.gschema.xml", NULL);
		if (!g_file_set_contents (filename, schema, -1, error))
			return NULL;
	}
	for (guint i = 0; i < overrides->len; i++) {
		/* numbered, so that they keep the order of the host */
		g_autofree gchar *basename = g_strdup_printf ("%03u-%s", i, (const gchar *) g_ptr_array_index (override_names, i));
		g_autofree gchar *filename = g_build_filename (cache_dir, basename, NULL);
		if (!g_file_set_contents (filename, g_ptr_array_index (overrides, i), -1, error))
			return NULL;
	}

	if (!g_spawn_sync (NULL, (gchar **) argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL,
			   NULL, NULL, NULL, &compiler_stderr, &wait_status, error))
		return NULL;
	if (compiler_stderr != NULL && *compiler_stderr != '\0')
		g_debug ("glib-compile-schemas: %s", compiler_stderr);
	if (!g_spawn_check_wait_status (wait_status, error)) {
		g_prefix_error (error, "Failed to compile the schema in %s: ", cache_dir);
		return NULL;
	}

	if (!g_file_set_contents (stamp_file, g_checksum_get_string (checksum), -1, error))
		return NULL;

	return g_strdup (cache_dir);
}

/**
 * gs_utils_use_host_schema_overrides:
 *
 * In a Flatpak sandbox, makes the defaults the host sets for
 * `org.gnome.software` in its overrides the defaults of this process, as
 * they are for the gnome-software of the host (see
 * gs_utils_compile_host_schema_overrides()). It must be called before the
 * first use of GSettings; values the user set are kept.
 *
 * Since: 51
 **/
void
gs_utils_use_host_schema_overrides (void)
{
	const gchar *old_dirs;
	g_autofree gchar *host_schemas_dir = NULL;
	g_autofree gchar *schema_file = NULL;
	g_autofree gchar *cache_dir = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *dirs = NULL;
	g_autoptr(GError) local_error = NULL;

	if (!gs_utils_is_sandboxed ())
		return;

	host_schemas_dir = g_build_filename (gs_utils_get_host_datadir (), "glib-2.0", "schemas", NULL);
	schema_file = g_build_filename (DATADIR, "glib-2.0", "schemas", "org.gnome.software.gschema.xml", NULL);
	cache_dir = g_build_filename (g_get_user_cache_dir (), "gnome-software", "schemas", NULL);
	dir = gs_utils_compile_host_schema_overrides (host_schemas_dir, schema_file, cache_dir, &local_error);
	if (dir == NULL) {
		if (local_error != NULL)
			g_warning ("Not using the settings overrides of the host: %s", local_error->message);
		return;
	}

	old_dirs = g_getenv ("GSETTINGS_SCHEMA_DIR");
	if (old_dirs != NULL && *old_dirs != '\0')
		dirs = g_strjoin (G_SEARCHPATH_SEPARATOR_S, dir, old_dirs, NULL);
	else
		dirs = g_strdup (dir);
	g_setenv ("GSETTINGS_SCHEMA_DIR", dirs, TRUE);
	g_debug ("Using the settings overrides of the host, compiled in %s", dir);
}

/**
 * gs_utils_host_has_system_service:
 * @bus_name: a well-known name on the system bus
 *
 * Gets whether the host can start a service with @bus_name on the system
 * bus, from its D-Bus service file. Unlike asking the bus, this does not
 * block, so plugins can use it when they are created to tell whether the
 * daemon they talk to is there, as in a Flatpak sandbox, where one build
 * of gnome-software runs on hosts with different package managers.
 *
 * Returns: %TRUE if the host has a service file for @bus_name
 *
 * Since: 51
 **/
gboolean
gs_utils_host_has_system_service (const gchar *bus_name)
{
	g_autofree gchar *basename = NULL;
	g_autofree gchar *filename = NULL;

	g_return_val_if_fail (bus_name != NULL, FALSE);

	basename = g_strconcat (bus_name, ".service", NULL);
	filename = g_build_filename (gs_utils_get_host_datadir (), "dbus-1", "system-services", basename, NULL);

	return g_file_test (filename, G_FILE_TEST_EXISTS);
}

/**
 * gs_utils_run_on_host_sync:
 * @argv: (array zero-terminated=1): the command and its arguments
 * @cancellable: a #GCancellable, or %NULL
 * @error: a #GError, or %NULL
 *
 * Runs a command on the host and waits for it, from a worker thread. In a
 * Flatpak sandbox this is done with `flatpak-spawn --host`, so the app needs
 * to be allowed to talk to `org.freedesktop.Flatpak`; this lets plugins use
 * the tools of the host, which match its databases, instead of copies of
 * their libraries.
 *
 * Returns: (transfer full): the standard output of the command, or %NULL
 *    with @error set if it could not be run or exited with an error
 *
 * Since: 51
 **/
gchar *
gs_utils_run_on_host_sync (const gchar * const  *argv,
			   GCancellable         *cancellable,
			   GError              **error)
{
	g_autoptr(GPtrArray) host_argv = g_ptr_array_new ();
	g_autoptr(GSubprocess) subprocess = NULL;
	g_autofree gchar *stdout_buf = NULL;
	g_autofree gchar *stderr_buf = NULL;

	g_return_val_if_fail (argv != NULL && argv[0] != NULL, NULL);

	if (gs_utils_is_sandboxed ()) {
		g_ptr_array_add (host_argv, (gpointer) "flatpak-spawn");
		g_ptr_array_add (host_argv, (gpointer) "--host");
		g_ptr_array_add (host_argv, (gpointer) "--watch-bus");
	}
	for (gsize i = 0; argv[i] != NULL; i++)
		g_ptr_array_add (host_argv, (gpointer) argv[i]);
	g_ptr_array_add (host_argv, NULL);

	subprocess = g_subprocess_newv ((const gchar * const *) host_argv->pdata,
					G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
					error);
	if (subprocess == NULL)
		return NULL;
	if (!g_subprocess_communicate_utf8 (subprocess, NULL, cancellable, &stdout_buf, &stderr_buf, error))
		return NULL;
	if (!g_subprocess_get_if_exited (subprocess) ||
	    g_subprocess_get_exit_status (subprocess) != 0) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
			     "%s failed: %s", argv[0],
			     stderr_buf != NULL ? g_strstrip (stderr_buf) : "");
		return NULL;
	}

	return g_steal_pointer (&stdout_buf);
}

/**
 * gs_utils_get_host_path:
 * @path: an absolute path, as it can be opened from here
 *
 * Gets the path of a file as other processes of the session see it, for
 * example to pass it to gnome-shell. In a Flatpak sandbox, files of the host
 * are under `/run/host`, and files of the app and its runtime cannot be
 * opened by the host at all.
 *
 * Returns: (transfer full) (nullable): the path on the host, or %NULL if the
 *    host cannot open the file
 *
 * Since: 51
 **/
gchar *
gs_utils_get_host_path (const gchar *path)
{
	g_return_val_if_fail (path != NULL, NULL);

	if (!gs_utils_is_sandboxed ())
		return g_strdup (path);

	/* the exports of the Flatpak installations, see flatpak-run.c */
	if (g_str_has_prefix (path, "/run/host/share/"))
		return g_build_filename (g_getenv ("FLATPAK_SYSTEM_DIR") != NULL ? g_getenv ("FLATPAK_SYSTEM_DIR") : "/var/lib/flatpak",
					 "exports", path + strlen ("/run/host"), NULL);
	if (g_str_has_prefix (path, "/run/host/user-share/"))
		return g_build_filename (g_get_home_dir (), ".local", "share", "flatpak", "exports", "share",
					 path + strlen ("/run/host/user-share"), NULL);

	if (g_str_has_prefix (path, "/run/host/"))
		return g_strdup (path + strlen ("/run/host"));
	if (g_str_has_prefix (path, "/app/") ||
	    g_str_has_prefix (path, "/usr/") ||
	    g_str_has_prefix (path, "/etc/"))
		return NULL;

	return g_strdup (path);
}

/**
 * gs_utils_spawn_on_host:
 * @argv: (array zero-terminated=1): the command and its arguments
 * @activation_token: (nullable): an XDG activation token for the started
 *    process, or %NULL
 * @error: a #GError, or %NULL
 *
 * Starts a command on the host, without waiting for it to finish. In a
 * Flatpak sandbox this is done with `flatpak-spawn --host`, so the app needs
 * to be allowed to talk to `org.freedesktop.Flatpak`.
 *
 * Returns: %TRUE if the command was started
 *
 * Since: 51
 **/
gboolean
gs_utils_spawn_on_host (const gchar * const  *argv,
			const gchar          *activation_token,
			GError              **error)
{
	g_autoptr(GPtrArray) host_argv = g_ptr_array_new_with_free_func (g_free);
	g_auto(GStrv) envp = g_get_environ ();

	g_return_val_if_fail (argv != NULL && argv[0] != NULL, FALSE);

	if (gs_utils_is_sandboxed ()) {
		g_ptr_array_add (host_argv, g_strdup ("flatpak-spawn"));
		g_ptr_array_add (host_argv, g_strdup ("--host"));
		if (activation_token != NULL) {
			g_ptr_array_add (host_argv, g_strdup_printf ("--env=XDG_ACTIVATION_TOKEN=%s", activation_token));
			g_ptr_array_add (host_argv, g_strdup_printf ("--env=DESKTOP_STARTUP_ID=%s", activation_token));
		}
	}
	for (gsize i = 0; argv[i] != NULL; i++)
		g_ptr_array_add (host_argv, g_strdup (argv[i]));
	g_ptr_array_add (host_argv, NULL);

	if (activation_token != NULL && !gs_utils_is_sandboxed ()) {
		envp = g_environ_setenv (envp, "XDG_ACTIVATION_TOKEN", activation_token, TRUE);
		envp = g_environ_setenv (envp, "DESKTOP_STARTUP_ID", activation_token, TRUE);
	}

	return g_spawn_async (NULL, (gchar **) host_argv->pdata, envp,
			      G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, error);
}

/**
 * gs_utils_stage_file_for_host:
 * @path: an absolute path of a file, as it can be opened from here
 * @out_stage_dir: (out) (optional) (nullable) (transfer full): where to store
 *    the directory to remove with gs_utils_remove_stage_dir() when done
 * @error: a #GError, or %NULL
 *
 * Gets a path of the file which the root daemons of the host (like dnf5daemon,
 * PackageKit or rpm-ostreed) can read. The path of the host, as returned by
 * gs_utils_get_host_path(), is used when possible. Files of the document
 * portal (as passed to a Flatpak by an open request) and files only visible
 * in the sandbox are copied into a new private directory under `/var/tmp`,
 * which the Flatpak shares with the host, and @out_stage_dir is set to it.
 * Outside of a sandbox the @path is returned as is.
 *
 * Returns: (transfer full): the path to give to the daemon, or %NULL on error
 *
 * Since: 51
 **/
gchar *
gs_utils_stage_file_for_host (const gchar *path,
			      gchar **out_stage_dir,
			      GError **error)
{
	g_autofree gchar *host_path = NULL;
	g_autofree gchar *stage_dir = NULL;
	g_autofree gchar *staged_path = NULL;
	g_autofree gchar *basename = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *portal_prefix = NULL;
	gsize length = 0;

	g_return_val_if_fail (path != NULL, NULL);

	if (out_stage_dir != NULL)
		*out_stage_dir = NULL;

	if (!gs_utils_is_sandboxed ())
		return g_strdup (path);

	host_path = gs_utils_get_host_path (path);
	portal_prefix = g_strdup_printf ("%s/doc/", g_get_user_runtime_dir ());
	if (host_path != NULL && !g_str_has_prefix (host_path, portal_prefix))
		return g_steal_pointer (&host_path);

	stage_dir = g_build_filename ("/var/tmp", "gnome-software-XXXXXX", NULL);
	if (g_mkdtemp_full (stage_dir, 0700) == NULL) {
		g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
			     "Failed to create a directory in /var/tmp: %s", g_strerror (errno));
		return NULL;
	}

	/* the name is kept, because the daemons derive the type from it */
	basename = g_path_get_basename (path);
	staged_path = g_build_filename (stage_dir, basename, NULL);
	if (!g_file_get_contents (path, &contents, &length, error) ||
	    !g_file_set_contents (staged_path, contents, length, error)) {
		gs_utils_remove_stage_dir (g_steal_pointer (&stage_dir));
		return NULL;
	}

	if (out_stage_dir != NULL)
		*out_stage_dir = g_steal_pointer (&stage_dir);
	else
		gs_utils_remove_stage_dir (g_steal_pointer (&stage_dir));
	return g_steal_pointer (&staged_path);
}

/**
 * gs_utils_remove_stage_dir:
 * @stage_dir: (nullable): a directory returned in @out_stage_dir by
 *    gs_utils_stage_file_for_host()
 *
 * Removes the directory with the copied file and frees @stage_dir. It does nothing for %NULL, thus
 * it can be used as a free function for a #GPtrArray.
 *
 * Since: 51
 **/
void
gs_utils_remove_stage_dir (gpointer stage_dir)
{
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	if (stage_dir == NULL)
		return;

	dir = g_dir_open (stage_dir, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name (dir)) != NULL) {
		g_autofree gchar *filename = g_build_filename (stage_dir, name, NULL);
		g_unlink (filename);
	}
	g_rmdir (stage_dir);
	g_free (stage_dir);
}
