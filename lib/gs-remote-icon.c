/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2021 Endless OS Foundation, Inc
 *
 * Author: Philip Withnall <pwithnall@endlessos.org>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-remote-icon
 * @short_description: A #GIcon implementation for remote icons
 *
 * #GsRemoteIcon is a #GIcon implementation which represents remote icons —
 * icons which have an HTTP or HTTPS URI. It provides a well-known local filename
 * for a cached copy of the icon, accessible as #GFileIcon:file, and a method
 * to download the icon to the cache, gs_remote_icon_ensure_cached().
 *
 * Constructing a #GsRemoteIcon does not guarantee that the icon is cached. Call
 * gs_remote_icon_ensure_cached() for that.
 *
 * #GsRemoteIcon is immutable after construction and hence is entirely thread
 * safe.
 *
 * Since: 40
 */

#include "config.h"

#include <gio/gio.h>
#include <glib.h>
#include <glib-object.h>
#include <glib/gstdio.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <libsoup/soup.h>

#include "gs-download-utils.h"
#include "gs-icon.h"
#include "gs-remote-icon.h"
#include "gs-utils.h"

/* FIXME: Work around the fact that GFileIcon is not derivable, by deriving from
 * it anyway by copying its `struct GFileIcon` definition inline here. This will
 * work as long as the size of `struct GFileIcon` doesn’t change within GIO.
 * There’s no way of knowing if that’s the case.
 *
 * See https://gitlab.gnome.org/GNOME/glib/-/issues/2345 for why this is
 * necessary. */
struct _GsRemoteIcon
{
	/* struct GFileIcon { */
	GObject		 grandparent;
	GFile		*file;
	/* } */

	gchar		*uri;  /* (owned), immutable after construction */
};

G_DEFINE_TYPE (GsRemoteIcon, gs_remote_icon, G_TYPE_FILE_ICON)

typedef enum {
	PROP_URI = 1,
} GsRemoteIconProperty;

static GParamSpec *obj_props[PROP_URI + 1] = { NULL, };

static void
gs_remote_icon_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
	GsRemoteIcon *self = GS_REMOTE_ICON (object);

	switch ((GsRemoteIconProperty) prop_id) {
	case PROP_URI:
		g_value_set_string (value, gs_remote_icon_get_uri (self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_remote_icon_set_property (GObject      *object,
                             guint         prop_id,
                             const GValue *value,
                             GParamSpec   *pspec)
{
	GsRemoteIcon *self = GS_REMOTE_ICON (object);

	switch ((GsRemoteIconProperty) prop_id) {
	case PROP_URI:
		/* Construct only */
		g_assert (self->uri == NULL);
		self->uri = g_value_dup_string (value);
		g_assert (g_str_has_prefix (self->uri, "http:") ||
			  g_str_has_prefix (self->uri, "https:"));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_remote_icon_finalize (GObject *object)
{
	GsRemoteIcon *self = GS_REMOTE_ICON (object);

	g_free (self->uri);

	G_OBJECT_CLASS (gs_remote_icon_parent_class)->finalize (object);
}

static void
gs_remote_icon_class_init (GsRemoteIconClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->get_property = gs_remote_icon_get_property;
	object_class->set_property = gs_remote_icon_set_property;
	object_class->finalize = gs_remote_icon_finalize;

	/**
	 * GsRemoteIcon:uri: (not nullable)
	 *
	 * Remote URI of the icon. This must be an HTTP or HTTPS URI; it is a
	 * programmer error to provide other URI schemes.
	 *
	 * Since: 40
	 */
	obj_props[PROP_URI] =
		g_param_spec_string ("uri", NULL, NULL,
				     NULL,
				     G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);
}

static void
gs_remote_icon_init (GsRemoteIcon *self)
{
}

/* Use a hash-prefixed filename to avoid cache clashes.
 * This can only fail if @create_directory is %TRUE. */
static gchar *
gs_remote_icon_get_cache_filename (const gchar  *uri,
                                   gboolean      create_directory,
                                   GError      **error)
{
	g_autofree gchar *uri_checksum = NULL;
	g_autofree gchar *uri_basename = NULL;
	g_autofree gchar *cache_basename = NULL;
	GsUtilsCacheFlags flags;

	uri_checksum = g_compute_checksum_for_string (G_CHECKSUM_SHA1,
						      uri,
						      -1);
	uri_basename = g_path_get_basename (uri);

	/* convert filename from jpg to png, as we always convert to PNG on
	 * download */
	if (g_str_has_suffix (uri_basename, ".jpg"))
		memcpy (uri_basename + strlen (uri_basename) - 4, ".png", 4);

	cache_basename = g_strdup_printf ("%s-%s", uri_checksum, uri_basename);

	flags = GS_UTILS_CACHE_FLAG_WRITEABLE;
	if (create_directory)
		flags |= GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY;

	return gs_utils_get_cache_filename ("icons",
					    cache_basename,
					    flags,
					    error);
}

/**
 * gs_remote_icon_new:
 * @uri: remote URI of the icon
 *
 * Create a new #GsRemoteIcon representing @uri. The #GFileIcon:file of the
 * resulting icon will represent the local cache location for the icon.
 *
 * Returns: (transfer full): a new remote icon
 * Since: 40
 */
GIcon *
gs_remote_icon_new (const gchar *uri)
{
	g_autofree gchar *cache_filename = NULL;
	g_autoptr(GFile) file = NULL;

	g_return_val_if_fail (uri != NULL, NULL);

	/* The file is the expected cached location of the icon, once it’s
	 * downloaded. By setting it as the #GFileIcon:file property, existing
	 * code (particularly in GTK) which operates on #GFileIcons will work
	 * transparently with this.
	 *
	 * Ideally, #GFileIcon would be an interface rather than a class, which
	 * would make this implementation cleaner, but this is what we’re stuck
	 * with.
	 *
	 * See https://gitlab.gnome.org/GNOME/glib/-/issues/2345 */
	cache_filename = gs_remote_icon_get_cache_filename (uri, FALSE, NULL);
	g_assert (cache_filename != NULL);
	file = g_file_new_for_path (cache_filename);

	return g_object_new (GS_TYPE_REMOTE_ICON,
			     "file", file,
			     "uri", uri,
			     NULL);
}

/**
 * gs_remote_icon_get_uri:
 * @self: a #GsRemoteIcon
 *
 * Gets the value of #GsRemoteIcon:uri.
 *
 * Returns: (not nullable): remote URI of the icon
 * Since: 40
 */
const gchar *
gs_remote_icon_get_uri (GsRemoteIcon *self)
{
	g_return_val_if_fail (GS_IS_REMOTE_ICON (self), NULL);

	return self->uri;
}

/* Sets the size of the icon from the size of the cached image, which is in
 * device pixels. */
static void
gs_remote_icon_set_size (GsRemoteIcon *self,
                         int           pixbuf_width,
                         int           pixbuf_height)
{
	GIcon *icon = G_ICON (self);
	guint scale;
	unsigned int icon_device_width, icon_device_height;

	/* We know the pixbuf’s (device) dimensions, so need to convert those
	 * to logical dimensions using the icon’s scale. The caller will have
	 * set the scale on the #GsIcon already, or it will default to 1. */
	scale = gs_icon_get_scale (icon);
	g_assert (scale > 0);

	icon_device_width = pixbuf_width / scale;
	icon_device_height = pixbuf_height / scale;

	if (gs_icon_get_width (icon) != 0 && gs_icon_get_height (icon) != 0 &&
	    (gs_icon_get_width (icon) != icon_device_width ||
	     gs_icon_get_height (icon) != icon_device_height)) {
		g_debug ("Icon downloaded from ‘%s’ has dimensions %ux%u@%u, "
		         "but was expected to have dimensions %ux%u@%u "
		         "according to metadata. Overriding with downloaded "
		         "dimensions.",
		         self->uri, icon_device_width, icon_device_height, scale,
		         gs_icon_get_width (icon), gs_icon_get_height (icon),
		         gs_icon_get_scale (icon));
		gs_icon_set_width (icon, icon_device_width);
		gs_icon_set_height (icon, icon_device_height);
	} else if (gs_icon_get_width (icon) == 0 || gs_icon_get_height (icon) == 0) {
		gs_icon_set_width (icon, icon_device_width);
		gs_icon_set_height (icon, icon_device_height);
	}
}

static void
gs_remote_icon_update_size (GsRemoteIcon *self,
                            const gchar  *cache_filename)
{
	int pixbuf_width = 0, pixbuf_height = 0;

	gdk_pixbuf_get_file_info (cache_filename, &pixbuf_width, &pixbuf_height);
	gs_remote_icon_set_size (self, pixbuf_width, pixbuf_height);
}

/* Checks whether the icon is in the cache and not older than 30 days. If so,
 * @out_msg is set to %NULL and the icon size is updated. Otherwise @out_msg is
 * set to the request to download the icon.
 *
 * Returns %FALSE if downloading the icon failed recently. */
static gboolean
gs_remote_icon_lookup_cache (GsRemoteIcon  *self,
                             gchar        **out_cache_filename,
                             SoupMessage  **out_msg,
                             GError       **error)
{
	const gchar *uri = gs_remote_icon_get_uri (self);
	g_autofree gchar *cache_filename = NULL;
	g_autofree gchar *failed_filename = NULL;
	g_autoptr(GFile) cache_file = NULL;
	g_autofree gchar *last_etag = NULL;
	g_autoptr(GDateTime) last_modified_date = NULL;
	g_autoptr(SoupMessage) msg = NULL;
	GStatBuf stat_buf;

	cache_filename = gs_remote_icon_get_cache_filename (uri, TRUE, error);
	if (cache_filename == NULL)
		return FALSE;

	if (g_stat (cache_filename, &stat_buf) != -1 &&
	    S_ISREG (stat_buf.st_mode) &&
	    (g_get_real_time () / G_USEC_PER_SEC) - stat_buf.st_mtim.tv_sec < (60 * 60 * 24 * 30)) {
		gs_remote_icon_update_size (self, cache_filename);
		*out_cache_filename = g_steal_pointer (&cache_filename);
		*out_msg = NULL;
		return TRUE;
	}

	/* re-try max once per day for failed downloads */
	failed_filename = g_strconcat (cache_filename, ".failed", NULL);
	if (g_stat (failed_filename, &stat_buf) != -1 &&
	    S_ISREG (stat_buf.st_mode) &&
	    (g_get_real_time () / G_USEC_PER_SEC) - stat_buf.st_mtim.tv_sec < (60 * 60 * 24)) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Previously failed to download '%s'", uri);
		return FALSE;
	}

	msg = soup_message_new (SOUP_METHOD_GET, uri);
	if (msg == NULL) {
		g_set_error (error,
			     G_IO_ERROR,
			     G_IO_ERROR_INVALID_DATA,
			     "Icon has an invalid URL '%s'", uri);
		return FALSE;
	}

	cache_file = g_file_new_for_path (cache_filename);
	last_etag = gs_utils_get_file_etag (cache_file, &last_modified_date, NULL);
	if (last_etag != NULL && *last_etag != '\0') {
		soup_message_headers_append (soup_message_get_request_headers (msg), "If-None-Match", last_etag);
	} else if (last_modified_date != NULL) {
		g_autofree gchar *last_modified_date_str = soup_date_time_to_string (last_modified_date, SOUP_DATE_HTTP);
		soup_message_headers_append (soup_message_get_request_headers (msg), "If-Modified-Since", last_modified_date_str);
	}

	*out_cache_filename = g_steal_pointer (&cache_filename);
	*out_msg = g_steal_pointer (&msg);
	return TRUE;
}

static gboolean
gs_remote_icon_save (GsRemoteIcon  *self,
                     const gchar   *cache_filename,
                     SoupMessage   *msg,
                     GBytes        *bytes,
                     guint          maximum_icon_size,
                     GError       **error)
{
	guint status_code = soup_message_get_status (msg);
	guint max_size = maximum_icon_size * gs_icon_get_scale (G_ICON (self));
	g_autoptr(GFile) cache_file = g_file_new_for_path (cache_filename);
	g_autoptr(GInputStream) stream = NULL;
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	g_autoptr(GdkPixbuf) scaled_pixbuf = NULL;
	g_autofree gchar *png_data = NULL;
	gsize png_size = 0;
	const gchar *new_etag;

	if (status_code == SOUP_STATUS_NOT_MODIFIED) {
		/* only a conditional request can be answered with 304, and only
		 * if the icon was cached already */
		if (!gs_download_message_is_not_modified (msg)) {
			g_set_error_literal (error,
					     G_IO_ERROR,
					     G_IO_ERROR_FAILED,
					     "Unexpected “Not Modified” response");
			return FALSE;
		}

		/* keep using the cached icon for another 30 days */
		gs_utils_touch_file (cache_file);
		gs_remote_icon_update_size (self, cache_filename);
		return TRUE;
	}

	if (status_code != SOUP_STATUS_OK) {
		g_set_error_literal (error,
				     G_IO_ERROR,
				     G_IO_ERROR_FAILED,
				     soup_status_get_phrase (status_code));
		return FALSE;
	}

	/* Typically these icons are 64x64px PNG files. If not, resize down
	 * so it’s at most @max_size square, to minimise the size of the on-disk
	 * cache.*/
	stream = g_memory_input_stream_new_from_bytes (bytes);
	pixbuf = gdk_pixbuf_new_from_stream (stream, NULL, error);
	if (pixbuf == NULL)
		return FALSE;

	if ((guint) gdk_pixbuf_get_height (pixbuf) <= max_size &&
	    (guint) gdk_pixbuf_get_width (pixbuf) <= max_size) {
		scaled_pixbuf = g_object_ref (pixbuf);
	} else {
		scaled_pixbuf = gdk_pixbuf_scale_simple (pixbuf, max_size, max_size,
							 GDK_INTERP_BILINEAR);
	}

	/* write it to a new file which replaces the old one, so no partly
	 * written icon is left behind */
	if (!gdk_pixbuf_save_to_buffer (scaled_pixbuf, &png_data, &png_size, "png", error, NULL) ||
	    !g_file_set_contents (cache_filename, png_data, png_size, error))
		return FALSE;

	new_etag = soup_message_headers_get_one (soup_message_get_response_headers (msg), "ETag");
	gs_utils_set_file_etag (cache_file, new_etag, NULL);

	gs_remote_icon_set_size (self,
				 gdk_pixbuf_get_width (scaled_pixbuf),
				 gdk_pixbuf_get_height (scaled_pixbuf));

	return TRUE;
}

/* Saves the downloaded icon, or remembers that downloading it failed.
 * Takes ownership of @download_error. */
static gboolean
gs_remote_icon_download_finished (GsRemoteIcon  *self,
                                  const gchar   *cache_filename,
                                  SoupMessage   *msg,
                                  GBytes        *bytes,
                                  GError        *download_error,
                                  guint          maximum_icon_size,
                                  GError       **error)
{
	g_autoptr(GError) local_error = download_error;
	g_autofree gchar *failed_filename = g_strconcat (cache_filename, ".failed", NULL);

	if (local_error == NULL &&
	    gs_remote_icon_save (self, cache_filename, msg, bytes, maximum_icon_size, &local_error)) {
		(void) g_unlink (failed_filename);
		return TRUE;
	}

	/* a cancelled download did not fail, so try it again next time */
	if (!g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_autoptr(GError) save_error = NULL;

		if (!g_file_set_contents_full (failed_filename, "", 0, G_FILE_SET_CONTENTS_NONE, 0600, &save_error))
			g_debug ("%s: Failed to save '%s' for uri '%s': %s", G_STRFUNC, failed_filename,
				 gs_remote_icon_get_uri (self), save_error->message);
	}

	g_prefix_error (&local_error, "Failed to download icon '%s': ", gs_remote_icon_get_uri (self));
	g_propagate_error (error, g_steal_pointer (&local_error));
	return FALSE;
}

/**
 * gs_remote_icon_ensure_cached:
 * @self: a #GsRemoteIcon
 * @soup_session: a #SoupSession to use to download the icon
 * @maximum_icon_size: maximum size (in logical pixels) of the icon to save
 * @scale: scale the icon will be used at
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @error: return location for a #GError, or %NULL
 *
 * Ensure the given icon is present in the local cache, potentially downloading
 * it from its remote server if needed. This will do network and disk I/O.
 *
 * @maximum_icon_size specifies the maximum size (in logical pixels) of the icon
 * which should be saved to the cache. This is the maximum size that the icon
 * can ever be used at, as icons can be downscaled but never upscaled. Typically
 * this will be 160px. The device scale factor (`gtk_widget_get_scale_factor()`)
 * is provided separately as @scale.
 *
 * This can be called from any thread, as #GsRemoteIcon is immutable and hence
 * thread-safe.
 *
 * Returns: %TRUE on success, %FALSE otherwise
 * Since: 48
 */
gboolean
gs_remote_icon_ensure_cached (GsRemoteIcon  *self,
                              SoupSession   *soup_session,
                              guint          maximum_icon_size,
                              guint          scale,
                              GCancellable  *cancellable,
                              GError       **error)
{
	g_autofree gchar *cache_filename = NULL;
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) bytes = NULL;
	GError *download_error = NULL;

	g_return_val_if_fail (GS_IS_REMOTE_ICON (self), FALSE);
	g_return_val_if_fail (SOUP_IS_SESSION (soup_session), FALSE);
	g_return_val_if_fail (maximum_icon_size > 0, FALSE);
	g_return_val_if_fail (scale > 0, FALSE);
	g_return_val_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	if (!gs_remote_icon_lookup_cache (self, &cache_filename, &msg, error))
		return FALSE;
	if (msg == NULL)
		return TRUE;

	bytes = soup_session_send_and_read (soup_session, msg, cancellable, &download_error);

	return gs_remote_icon_download_finished (self, cache_filename, msg, bytes, download_error,
						 maximum_icon_size, error);
}

typedef struct {
	gchar *cache_filename;  /* (owned) */
	SoupMessage *msg;  /* (owned) */
	guint maximum_icon_size;
} EnsureCachedData;

static void
ensure_cached_data_free (EnsureCachedData *data)
{
	g_free (data->cache_filename);
	g_clear_object (&data->msg);
	g_free (data);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (EnsureCachedData, ensure_cached_data_free)

static void ensure_cached_download_cb (GObject      *source_object,
                                       GAsyncResult *result,
                                       gpointer      user_data);

/**
 * gs_remote_icon_ensure_cached_async:
 * @self: a #GsRemoteIcon
 * @soup_session: a #SoupSession to use to download the icon
 * @maximum_icon_size: maximum size (in logical pixels) of the icon to save
 * @scale: scale the icon will be used at
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: callback for once the operation is complete
 * @user_data: data to pass to @callback
 *
 * Asynchronous version of gs_remote_icon_ensure_cached().
 *
 * Only the download is asynchronous, so several icons can be downloaded at
 * the same time. The cache is still read and written synchronously in the
 * thread-default main context of the caller, so this must not be called from
 * the main thread.
 *
 * Since: 51
 */
void
gs_remote_icon_ensure_cached_async (GsRemoteIcon        *self,
                                    SoupSession         *soup_session,
                                    guint                maximum_icon_size,
                                    guint                scale,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(EnsureCachedData) data = NULL;
	SoupMessage *msg;
	g_autoptr(GError) local_error = NULL;

	g_return_if_fail (GS_IS_REMOTE_ICON (self));
	g_return_if_fail (SOUP_IS_SESSION (soup_session));
	g_return_if_fail (maximum_icon_size > 0);
	g_return_if_fail (scale > 0);
	g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

	task = g_task_new (self, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_remote_icon_ensure_cached_async);

	data = g_new0 (EnsureCachedData, 1);
	data->maximum_icon_size = maximum_icon_size;

	if (!gs_remote_icon_lookup_cache (self, &data->cache_filename, &data->msg, &local_error)) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}
	if (data->msg == NULL) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	msg = data->msg;
	g_task_set_task_data (task, g_steal_pointer (&data), (GDestroyNotify) ensure_cached_data_free);

	gs_download_session_send_and_read_async (soup_session,
						 msg,
						 G_PRIORITY_DEFAULT,
						 cancellable,
						 ensure_cached_download_cb,
						 g_steal_pointer (&task));
}

static void
ensure_cached_download_cb (GObject      *source_object,
                           GAsyncResult *result,
                           gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsRemoteIcon *self = g_task_get_source_object (task);
	EnsureCachedData *data = g_task_get_task_data (task);
	g_autoptr(GBytes) bytes = NULL;
	GError *download_error = NULL;
	g_autoptr(GError) local_error = NULL;

	bytes = soup_session_send_and_read_finish (SOUP_SESSION (source_object), result, &download_error);

	if (!gs_remote_icon_download_finished (self, data->cache_filename, data->msg, bytes, download_error,
					       data->maximum_icon_size, &local_error))
		g_task_return_error (task, g_steal_pointer (&local_error));
	else
		g_task_return_boolean (task, TRUE);
}

/**
 * gs_remote_icon_ensure_cached_finish:
 * @self: a #GsRemoteIcon
 * @result: result of the asynchronous operation
 * @error: return location for a #GError, or %NULL
 *
 * Finish an asynchronous operation started with
 * gs_remote_icon_ensure_cached_async().
 *
 * Returns: %TRUE on success, %FALSE otherwise
 * Since: 51
 */
gboolean
gs_remote_icon_ensure_cached_finish (GsRemoteIcon  *self,
                                     GAsyncResult  *result,
                                     GError       **error)
{
	g_return_val_if_fail (GS_IS_REMOTE_ICON (self), FALSE);
	g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
	g_return_val_if_fail (g_async_result_is_tagged (result, gs_remote_icon_ensure_cached_async), FALSE);
	g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

	return g_task_propagate_boolean (G_TASK (result), error);
}
