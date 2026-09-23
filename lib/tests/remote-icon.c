/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>

#include "gnome-software-private.h"
#include "gs-test.h"

#define ICON_ETAG "\"test-etag\""

/* An HTTP server which runs in its own thread, so that the synchronous API can
 * be tested from the main thread. Icons whose path starts with /slow are sent
 * after a delay. */
typedef struct {
	GThread *thread;
	GMainContext *context;
	GMainLoop *loop;
	SoupServer *server;
	gchar *base_uri;
	GBytes *png;

	GMutex mutex;
	GCond cond;

	/* atomic */
	gint n_requests;
	gint n_not_modified;
	gint n_active;
	gint max_active;
} TestServer;

typedef struct {
	TestServer *server;
	SoupServerMessage *msg;  /* (owned) */
} DelayedResponse;

static void
send_icon (TestServer        *server,
           SoupServerMessage *msg)
{
	soup_message_headers_replace (soup_server_message_get_response_headers (msg), "ETag", ICON_ETAG);
	soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
	soup_server_message_set_response (msg, "image/png", SOUP_MEMORY_COPY,
					  g_bytes_get_data (server->png, NULL),
					  g_bytes_get_size (server->png));
}

static gboolean
delayed_response_cb (gpointer user_data)
{
	DelayedResponse *response = user_data;

	send_icon (response->server, response->msg);
	soup_server_message_unpause (response->msg);
	g_atomic_int_dec_and_test (&response->server->n_active);

	g_object_unref (response->msg);
	g_free (response);

	return G_SOURCE_REMOVE;
}

static void
server_cb (SoupServer        *soup_server,
           SoupServerMessage *msg,
           const char        *path,
           GHashTable        *query,
           gpointer           user_data)
{
	TestServer *server = user_data;
	SoupMessageHeaders *request_headers = soup_server_message_get_request_headers (msg);
	g_autoptr(GSource) source = NULL;
	DelayedResponse *response;
	gint n_active, max_active;

	g_atomic_int_inc (&server->n_requests);

	if (g_strcmp0 (soup_message_headers_get_one (request_headers, "If-None-Match"), ICON_ETAG) == 0 ||
	    soup_message_headers_get_one (request_headers, "If-Modified-Since") != NULL) {
		g_atomic_int_inc (&server->n_not_modified);
		soup_server_message_set_status (msg, SOUP_STATUS_NOT_MODIFIED, NULL);
		return;
	}

	if (!g_str_has_prefix (path, "/slow")) {
		send_icon (server, msg);
		return;
	}

	n_active = g_atomic_int_add (&server->n_active, 1) + 1;
	do {
		max_active = g_atomic_int_get (&server->max_active);
	} while (n_active > max_active &&
		 !g_atomic_int_compare_and_exchange (&server->max_active, max_active, n_active));

	response = g_new0 (DelayedResponse, 1);
	response->server = server;
	response->msg = g_object_ref (msg);
	soup_server_message_pause (msg);

	source = g_timeout_source_new (300);
	g_source_set_callback (source, delayed_response_cb, response, NULL);
	g_source_attach (source, server->context);
}

static gpointer
server_thread_cb (gpointer user_data)
{
	TestServer *server = user_data;
	g_autoptr(GMainContextPusher) pusher = g_main_context_pusher_new (server->context);
	g_autoptr(GError) local_error = NULL;
	GSList *uris;

	server->server = soup_server_new (NULL, NULL);
	soup_server_add_handler (server->server, NULL, server_cb, server, NULL);
	soup_server_listen_local (server->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &local_error);
	g_assert_no_error (local_error);

	uris = soup_server_get_uris (server->server);
	g_mutex_lock (&server->mutex);
	server->base_uri = g_uri_to_string (uris->data);
	g_cond_signal (&server->cond);
	g_mutex_unlock (&server->mutex);
	g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

	g_main_loop_run (server->loop);

	g_clear_object (&server->server);

	return NULL;
}

static TestServer *
test_server_new (void)
{
	TestServer *server = g_new0 (TestServer, 1);
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	g_autoptr(GError) local_error = NULL;
	gchar *buffer = NULL;
	gsize buffer_size = 0;

	pixbuf = gdk_pixbuf_new (GDK_COLORSPACE_RGB, TRUE, 8, 64, 64);
	gdk_pixbuf_fill (pixbuf, 0x3584e4ff);
	gdk_pixbuf_save_to_buffer (pixbuf, &buffer, &buffer_size, "png", &local_error, NULL);
	g_assert_no_error (local_error);
	server->png = g_bytes_new_take (buffer, buffer_size);

	g_mutex_init (&server->mutex);
	g_cond_init (&server->cond);
	server->context = g_main_context_new ();
	server->loop = g_main_loop_new (server->context, FALSE);
	server->thread = g_thread_new ("test-server", server_thread_cb, server);

	g_mutex_lock (&server->mutex);
	while (server->base_uri == NULL)
		g_cond_wait (&server->cond, &server->mutex);
	g_mutex_unlock (&server->mutex);

	return server;
}

static gboolean
quit_loop_cb (gpointer user_data)
{
	g_main_loop_quit (user_data);
	return G_SOURCE_REMOVE;
}

static void
test_server_free (TestServer *server)
{
	g_main_context_invoke (server->context, quit_loop_cb, server->loop);
	g_thread_join (server->thread);

	g_main_loop_unref (server->loop);
	g_main_context_unref (server->context);
	g_bytes_unref (server->png);
	g_free (server->base_uri);
	g_cond_clear (&server->cond);
	g_mutex_clear (&server->mutex);
	g_free (server);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (TestServer, test_server_free)

static GIcon *
test_server_new_icon (TestServer  *server,
                      const gchar *path)
{
	g_autofree gchar *uri = g_uri_resolve_relative (server->base_uri, path, G_URI_FLAGS_NONE, NULL);
	return gs_remote_icon_new (uri);
}

static void
set_file_age (GFile *file,
              gint64 age_secs)
{
	g_autoptr(GError) local_error = NULL;

	g_file_set_attribute_uint64 (file, G_FILE_ATTRIBUTE_TIME_MODIFIED,
				     g_get_real_time () / G_USEC_PER_SEC - age_secs,
				     G_FILE_QUERY_INFO_NONE, NULL, &local_error);
	g_assert_no_error (local_error);
}

static void
async_result_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GAsyncResult **result_out = user_data;

	*result_out = g_object_ref (result);
}

static void
test_remote_icon_cache (void)
{
	g_autoptr(TestServer) server = test_server_new ();
	g_autoptr(SoupSession) soup_session = soup_session_new ();
	g_autoptr(GIcon) icon = test_server_new_icon (server, "/cache.png");
	GFile *file = g_file_icon_get_file (G_FILE_ICON (icon));
	g_autoptr(GError) local_error = NULL;
	gboolean ret;

	/* downloaded once */
	ret = gs_remote_icon_ensure_cached (GS_REMOTE_ICON (icon), soup_session, 160, 1, NULL, &local_error);
	g_assert_no_error (local_error);
	g_assert_true (ret);
	g_assert_cmpint (g_atomic_int_get (&server->n_requests), ==, 1);
	g_assert_cmpuint (gs_icon_get_width (icon), ==, 64);
	g_assert_true (g_file_query_exists (file, NULL));

	ret = gs_remote_icon_ensure_cached (GS_REMOTE_ICON (icon), soup_session, 160, 1, NULL, &local_error);
	g_assert_no_error (local_error);
	g_assert_true (ret);
	g_assert_cmpint (g_atomic_int_get (&server->n_requests), ==, 1);

	/* an old icon is checked again, and kept if it did not change */
	set_file_age (file, 60 * 60 * 24 * 31);

	ret = gs_remote_icon_ensure_cached (GS_REMOTE_ICON (icon), soup_session, 160, 1, NULL, &local_error);
	g_assert_no_error (local_error);
	g_assert_true (ret);
	g_assert_cmpint (g_atomic_int_get (&server->n_requests), ==, 2);
	g_assert_cmpint (g_atomic_int_get (&server->n_not_modified), ==, 1);

	ret = gs_remote_icon_ensure_cached (GS_REMOTE_ICON (icon), soup_session, 160, 1, NULL, &local_error);
	g_assert_no_error (local_error);
	g_assert_true (ret);
	g_assert_cmpint (g_atomic_int_get (&server->n_requests), ==, 2);
}

static void
test_remote_icon_cancel (void)
{
	g_autoptr(TestServer) server = test_server_new ();
	g_autoptr(SoupSession) soup_session = soup_session_new ();
	g_autoptr(GIcon) icon = test_server_new_icon (server, "/slow-cancel.png");
	g_autofree gchar *failed_filename = g_strconcat (g_file_peek_path (g_file_icon_get_file (G_FILE_ICON (icon))), ".failed", NULL);
	g_autoptr(GCancellable) cancellable = g_cancellable_new ();
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) local_error = NULL;

	gs_remote_icon_ensure_cached_async (GS_REMOTE_ICON (icon), soup_session, 160, 1, cancellable,
					    async_result_cb, &result);
	while (g_atomic_int_get (&server->n_requests) == 0)
		g_main_context_iteration (NULL, TRUE);
	g_cancellable_cancel (cancellable);

	while (result == NULL)
		g_main_context_iteration (NULL, TRUE);
	g_assert_false (gs_remote_icon_ensure_cached_finish (GS_REMOTE_ICON (icon), result, &local_error));
	g_assert_error (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	/* a cancelled download is tried again */
	g_assert_false (g_file_test (failed_filename, G_FILE_TEST_EXISTS));
}

static void
test_icon_downloader (void)
{
	g_autoptr(TestServer) server = test_server_new ();
	g_autoptr(SoupSession) soup_session = soup_session_new ();
	g_autoptr(GsIconDownloader) downloader = gs_icon_downloader_new (soup_session, 160);
	g_autoptr(GPtrArray) apps = g_ptr_array_new_with_free_func (g_object_unref);
	g_autoptr(GsApp) cached_app = gs_app_new ("cached");
	g_autoptr(GIcon) cached_icon = test_server_new_icon (server, "/cached.png");
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) local_error = NULL;
	gboolean ret;
	gboolean all_available;

	ret = gs_remote_icon_ensure_cached (GS_REMOTE_ICON (cached_icon), soup_session, 160, 1, NULL, &local_error);
	g_assert_no_error (local_error);
	g_assert_true (ret);
	gs_app_add_icon (cached_app, cached_icon);

	for (guint i = 0; i < 6; i++) {
		g_autofree gchar *id = g_strdup_printf ("slow%u", i);
		g_autofree gchar *path = g_strdup_printf ("/slow%u.png", i);
		g_autoptr(GsApp) app = gs_app_new (id);
		g_autoptr(GIcon) icon = test_server_new_icon (server, path);

		gs_app_add_icon (app, icon);
		gs_icon_downloader_queue_app (downloader, app, TRUE);
		g_ptr_array_add (apps, g_steal_pointer (&app));
	}

	/* an app which is already queued is not downloaded again */
	gs_icon_downloader_queue_app (downloader, g_ptr_array_index (apps, 0), TRUE);

	/* an app with a cached icon does not wait for the downloads */
	gs_icon_downloader_queue_app (downloader, cached_app, TRUE);
	while (gs_app_get_icons_state (cached_app) != GS_APP_ICONS_STATE_AVAILABLE)
		g_main_context_iteration (NULL, TRUE);
	g_assert_cmpint (gs_app_get_icons_state (g_ptr_array_index (apps, 0)), !=, GS_APP_ICONS_STATE_AVAILABLE);

	do {
		all_available = TRUE;
		for (guint i = 0; i < apps->len; i++)
			all_available &= gs_app_get_icons_state (g_ptr_array_index (apps, i)) == GS_APP_ICONS_STATE_AVAILABLE;
		if (!all_available)
			g_main_context_iteration (NULL, TRUE);
	} while (!all_available);

	/* the downloads ran at the same time, and each icon was downloaded once */
	g_assert_cmpint (g_atomic_int_get (&server->max_active), >, 1);
	g_assert_cmpint (g_atomic_int_get (&server->n_requests), ==, 1 + apps->len);

	/* already available icons stay available */
	gs_icon_downloader_queue_app (downloader, cached_app, TRUE);
	g_assert_cmpint (gs_app_get_icons_state (cached_app), ==, GS_APP_ICONS_STATE_AVAILABLE);

	gs_icon_downloader_shutdown_async (downloader, NULL, async_result_cb, &result);
	while (result == NULL)
		g_main_context_iteration (NULL, TRUE);
	g_assert_true (gs_icon_downloader_shutdown_finish (downloader, result, &local_error));
	g_assert_no_error (local_error);
}

int
main (int argc, char **argv)
{
	g_autofree gchar *cache_dir = NULL;
	g_autoptr(GError) local_error = NULL;
	int retval;

	/* gdk-pixbuf detects the image type using the MIME database, so load
	 * it before G_TEST_OPTION_ISOLATE_DIRS hides it */
	g_free (g_content_type_guess ("icon.png", NULL, 0, NULL));

	gs_test_init (&argc, &argv);

	cache_dir = g_dir_make_tmp ("gs-remote-icon-XXXXXX", &local_error);
	g_assert_no_error (local_error);
	g_setenv ("GS_TEST_CACHEDIR", cache_dir, TRUE);

	g_test_add_func ("/remote-icon/cache", test_remote_icon_cache);
	g_test_add_func ("/remote-icon/cancel", test_remote_icon_cancel);
	g_test_add_func ("/remote-icon/downloader", test_icon_downloader);

	retval = g_test_run ();

	gs_utils_rmtree (cache_dir, NULL);

	return retval;
}
