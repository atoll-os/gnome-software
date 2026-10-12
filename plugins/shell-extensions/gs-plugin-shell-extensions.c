/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <config.h>
#include <errno.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gnome-software.h>
#include <string.h>

#include "gs-plugin-shell-extensions.h"
#include "gs-shell-extension-index.h"

/*
 * SECTION:
 * Lists GNOME Shell extensions from a signed static catalogue and installs
 * them through GNOME Shell.
 *
 * A GNOME Shell that installs from such a catalogue itself has it set in
 * org.gnome.shell: `extension-repository` names its index.json and
 * `extension-repository-key` holds the Ed25519 key that signs it. When that
 * Shell has a repository set, this plugin uses it. Otherwise, as with a
 * stock Shell, it uses its own settings, org.gnome.software
 * `shell-extension-repository` and `shell-extension-repository-key`. All
 * are changeable at any time.
 *
 * The plugin verifies the index's detached signature against the key,
 * refuses an expired index and one older than an index already seen, and
 * lists the extensions that have a release for the running Shell, in search
 * results and in the Shell Extensions add-on category. A repository URL
 * without a valid key is refused and reported as an error; nothing is
 * listed from it. Without a URL the plugin lists nothing.
 *
 * Installing calls Shell's InstallRemoteExtension: Shell asks the user and
 * loads the extension at once. A Shell with a repository set downloads the
 * package from it and checks its SHA-256; a stock Shell installs from
 * extensions.gnome.org, which reviewed the mirrored releases. Updates stay
 * with Shell. Uninstalling calls UninstallExtension.
 *
 * Everything runs in the main thread; Shell does the work over D-Bus.
 */

#define SHELL_BUS_NAME "org.gnome.Shell"
#define SHELL_OBJECT_PATH "/org/gnome/Shell"
#define SHELL_EXTENSIONS_IFACE "org.gnome.Shell.Extensions"

#define CATEGORY_GROUP "Addon::ShellExtension"

/* GNOME Shell's ExtensionType */
#define SHELL_EXTENSION_TYPE_PER_USER 2

struct _GsPluginShellExtensions
{
	GsPlugin parent;

	GSettings *settings;		/* (owned) (nullable) */
	GSettings *shell_settings;	/* (owned) (nullable) */
	gboolean shell_has_repository;	/* whether Shell has extension-repository */
	gboolean has_key_setting;
	GError *refusal;		/* (owned) (nullable), why the repository is refused */
	gboolean refusal_reported;	/* since the settings last changed */
	SoupSession *soup_session;	/* (owned) (nullable) */
	guint state_changed_id;

	gchar *shell_major;		/* (owned) (nullable), once read from Shell */

	/* the loaded catalogue */
	gchar *catalogue_url;		/* (owned) (nullable) */
	GDateTime *catalogue_expires_at; /* (owned) (nullable) */
	GHashTable *catalogue;		/* (owned) (element-type utf8 GsApp) */

	/* the extensions Shell knows, read at installed_read_at */
	GHashTable *installed;		/* (owned) (nullable) (element-type utf8 GVariant) */
	guint installed_read_at;
};

G_DEFINE_TYPE (GsPluginShellExtensions, gs_plugin_shell_extensions, GS_TYPE_PLUGIN)

/* The repository URL and key: Shell's when it has a repository set, else
 * ours */
static void
get_repository (GsPluginShellExtensions  *self,
		gchar                   **url_out,
		gchar                   **key_out)
{
	g_autofree gchar *url = NULL;
	g_autofree gchar *key = NULL;

	if (self->shell_has_repository)
		url = g_settings_get_string (self->shell_settings, "extension-repository");
	if (url != NULL && *url != '\0') {
		key = self->has_key_setting ?
		      g_settings_get_string (self->shell_settings, "extension-repository-key") :
		      g_strdup ("");
	} else if (self->settings != NULL) {
		g_free (url);
		url = g_settings_get_string (self->settings, "shell-extension-repository");
		key = g_settings_get_string (self->settings, "shell-extension-repository-key");
	}

	*url_out = (url != NULL && *url != '\0') ? g_steal_pointer (&url) : NULL;
	*key_out = (key != NULL) ? g_steal_pointer (&key) : g_strdup ("");
}

/* HTTPS, or plain HTTP on the loopback interface for tests, as Shell requires */
static gboolean
repository_url_is_allowed (const gchar *url)
{
	g_autoptr(GUri) uri = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);
	const gchar *host;

	if (uri == NULL)
		return FALSE;
	if (g_strcmp0 (g_uri_get_scheme (uri), "https") == 0)
		return TRUE;
	host = g_uri_get_host (uri);
	return g_strcmp0 (g_uri_get_scheme (uri), "http") == 0 &&
	       (g_strcmp0 (host, "127.0.0.1") == 0 || g_strcmp0 (host, "::1") == 0 ||
		g_strcmp0 (host, "localhost") == 0);
}

static void
drop_catalogue (GsPluginShellExtensions *self)
{
	g_clear_pointer (&self->catalogue_url, g_free);
	g_clear_pointer (&self->catalogue_expires_at, g_date_time_unref);
	g_hash_table_remove_all (self->catalogue);
}

static void
settings_changed_cb (GsPluginShellExtensions *self)
{
	drop_catalogue (self);
	self->refusal_reported = FALSE;
	gs_plugin_reload (GS_PLUGIN (self));
}

static void
extension_state_changed_cb (GDBusConnection *connection,
			    const gchar     *sender_name,
			    const gchar     *object_path,
			    const gchar     *interface_name,
			    const gchar     *signal_name,
			    GVariant        *parameters,
			    gpointer         user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (user_data);

	g_clear_pointer (&self->installed, g_hash_table_unref);
	gs_plugin_states_changed (GS_PLUGIN (self));
}

static void
gs_plugin_shell_extensions_setup_async (GsPlugin            *plugin,
					GCancellable        *cancellable,
					GAsyncReadyCallback  callback,
					gpointer             user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (plugin);
	GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
	g_autoptr(GSettingsSchema) schema = NULL;
	g_autoptr(GTask) task = NULL;

	task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_shell_extensions_setup_async);

	/* GSettings aborts on a key its schema lacks, and only some Shells
	 * have the repository keys, so each is looked up first */
	if (source != NULL)
		schema = g_settings_schema_source_lookup (source, "org.gnome.shell", TRUE);
	if (schema == NULL || !g_settings_schema_has_key (schema, "enabled-extensions")) {
		g_task_return_new_error (task, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED,
					 "GNOME Shell is not installed");
		return;
	}

	self->settings = g_settings_new ("org.gnome.software");
	g_signal_connect_object (self->settings, "changed::shell-extension-repository",
				 G_CALLBACK (settings_changed_cb), self, G_CONNECT_SWAPPED);
	g_signal_connect_object (self->settings, "changed::shell-extension-repository-key",
				 G_CALLBACK (settings_changed_cb), self, G_CONNECT_SWAPPED);

	self->shell_settings = g_settings_new ("org.gnome.shell");
	self->shell_has_repository = g_settings_schema_has_key (schema, "extension-repository");
	self->has_key_setting = g_settings_schema_has_key (schema, "extension-repository-key");
	if (self->shell_has_repository)
		g_signal_connect_object (self->shell_settings, "changed::extension-repository",
					 G_CALLBACK (settings_changed_cb), self, G_CONNECT_SWAPPED);
	if (self->has_key_setting)
		g_signal_connect_object (self->shell_settings, "changed::extension-repository-key",
					 G_CALLBACK (settings_changed_cb), self, G_CONNECT_SWAPPED);

	self->state_changed_id =
		g_dbus_connection_signal_subscribe (gs_plugin_get_session_bus_connection (plugin),
						    SHELL_BUS_NAME, SHELL_EXTENSIONS_IFACE,
						    "ExtensionStateChanged", SHELL_OBJECT_PATH,
						    NULL, G_DBUS_SIGNAL_FLAGS_NONE,
						    extension_state_changed_cb, self, NULL);

	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_shell_extensions_setup_finish (GsPlugin      *plugin,
					 GAsyncResult  *result,
					 GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_shell_extensions_init (GsPluginShellExtensions *self)
{
	self->catalogue = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
}

static void
gs_plugin_shell_extensions_dispose (GObject *object)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (object);

	if (self->state_changed_id != 0) {
		g_dbus_connection_signal_unsubscribe (gs_plugin_get_session_bus_connection (GS_PLUGIN (self)),
						      self->state_changed_id);
		self->state_changed_id = 0;
	}
	g_clear_object (&self->settings);
	g_clear_object (&self->shell_settings);
	g_clear_object (&self->soup_session);
	g_clear_pointer (&self->installed, g_hash_table_unref);
	g_clear_error (&self->refusal);
	if (self->catalogue != NULL)
		drop_catalogue (self);

	G_OBJECT_CLASS (gs_plugin_shell_extensions_parent_class)->dispose (object);
}

static void
gs_plugin_shell_extensions_finalize (GObject *object)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (object);

	g_free (self->shell_major);
	g_hash_table_unref (self->catalogue);

	G_OBJECT_CLASS (gs_plugin_shell_extensions_parent_class)->finalize (object);
}

/* Catalogue files. The URL's hash names them so a changed URL starts afresh. */

static gchar *
get_cache_path (const gchar  *url,
		const gchar  *suffix,
		GError      **error)
{
	g_autofree gchar *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256, url, -1);
	g_autofree gchar *name = g_strdup_printf ("%.16s-%s", hash, suffix);

	return gs_utils_get_cache_filename ("shell-extensions", name,
					    GS_UTILS_CACHE_FLAG_WRITEABLE |
					    GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY,
					    error);
}

static GsApp *
app_for_entry (GsPluginShellExtensions *self,
	       const gchar             *url,
	       GsShellExtensionEntry   *entry)
{
	g_autoptr(GsApp) app = gs_plugin_cache_lookup (GS_PLUGIN (self), entry->uuid);
	g_autoptr(GUri) uri = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);
	g_autoptr(GIcon) icon = NULL;
	g_autofree gchar *version = g_strdup_printf ("%" G_GINT64_FORMAT, entry->version);

	/* another repository's app is another app */
	if (app != NULL && gs_app_get_origin (app) != NULL &&
	    g_strcmp0 (gs_app_get_origin (app), url) != 0)
		g_clear_object (&app);
	if (app == NULL) {
		app = gs_app_new (entry->uuid);
		gs_app_set_kind (app, AS_COMPONENT_KIND_DESKTOP_APP);
		gs_app_set_scope (app, AS_COMPONENT_SCOPE_USER);
		gs_app_set_management_plugin (app, GS_PLUGIN (self));
		gs_app_add_quirk (app, GS_APP_QUIRK_NOT_LAUNCHABLE);
		gs_app_set_metadata (app, "GnomeSoftware::PackagingFormat", _("GNOME Shell Extension"));
		gs_app_set_metadata (app, "GnomeSoftware::PackagingIcon", "application-x-addon-symbolic");
		icon = g_themed_icon_new ("application-x-addon");
		gs_app_add_icon (app, icon);
		gs_plugin_cache_add (GS_PLUGIN (self), entry->uuid, app);
	}

	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, entry->name);
	gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, entry->summary);
	gs_app_set_description (app, GS_APP_QUALITY_NORMAL, entry->description);
	if (*entry->creator != '\0')
		gs_app_set_developer_name (app, entry->creator);
	/* The page at the origin, where the release was reviewed, is the
	 * extension's page here; its own homepage is usually its source. */
	if (entry->link != NULL)
		gs_app_set_url (app, AS_URL_KIND_HOMEPAGE, entry->link);
	if (entry->homepage != NULL)
		gs_app_set_url (app, entry->link != NULL ? AS_URL_KIND_CONTRIBUTE : AS_URL_KIND_HOMEPAGE,
				entry->homepage);
	if (entry->license != NULL)
		gs_app_set_license (app, GS_APP_QUALITY_NORMAL, entry->license);
	gs_app_set_version (app, version);
	gs_app_set_size_download (app, GS_SIZE_TYPE_VALID, entry->size);
	gs_app_set_origin (app, url);
	if (uri != NULL && g_uri_get_host (uri) != NULL)
		gs_app_set_origin_hostname (app, g_uri_get_host (uri));
	/* Never present a mirrored release as approved by the catalogue:
	 * extensions.gnome.org reviewed it, nobody else. */
	if (g_strcmp0 (entry->tier, GS_SHELL_EXTENSION_TIER_EGO_MIRROR) == 0)
		gs_app_set_origin_ui (app, _("Reviewed by extensions.gnome.org"));

	return g_steal_pointer (&app);
}

/* Verifies and loads a downloaded or cached index pair, replacing the
 * catalogue only once everything checked out. */
static gboolean
load_catalogue (GsPluginShellExtensions  *self,
		const gchar              *url,
		const gchar              *key,
		const gchar              *index_path,
		const gchar              *sig_path,
		GError                  **error)
{
	g_autoptr(GBytes) index_bytes = NULL;
	g_autoptr(GBytes) sig_bytes = NULL;
	g_autoptr(GsShellExtensionIndex) index = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_utc ();
	g_autofree gchar *serials_path = NULL;
	gchar *contents = NULL;
	gsize len = 0;

	if (!g_file_get_contents (index_path, &contents, &len, error) ||
	    (index_bytes = g_bytes_new_take (contents, len), contents = NULL,
	     !g_file_get_contents (sig_path, &contents, &len, error))) {
		gs_utils_error_convert_gio (error);
		return FALSE;
	}
	sig_bytes = g_bytes_new_take (contents, len);

	if (!gs_shell_extension_index_verify (index_bytes, sig_bytes, key, error))
		return FALSE;
	index = gs_shell_extension_index_parse (index_bytes, self->shell_major, now, error);
	if (index == NULL)
		return FALSE;
	serials_path = get_cache_path ("serials", "serials.json", error);
	if (serials_path == NULL ||
	    !gs_shell_extension_index_check_serial (serials_path, url, index->serial, error))
		return FALSE;

	drop_catalogue (self);
	self->catalogue_url = g_strdup (url);
	self->catalogue_expires_at = g_date_time_ref (index->expires_at);
	for (guint i = 0; i < index->entries->len; i++) {
		GsShellExtensionEntry *entry = g_ptr_array_index (index->entries, i);
		g_hash_table_insert (self->catalogue, g_strdup (entry->uuid),
				     app_for_entry (self, url, entry));
	}
	g_debug ("Loaded %u extensions from %s (serial %" G_GINT64_FORMAT ")",
		 index->entries->len, url, index->serial);
	return TRUE;
}

static gboolean
catalogue_is_current (GsPluginShellExtensions *self,
		      const gchar             *url)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_utc ();

	return self->catalogue_url != NULL && g_strcmp0 (self->catalogue_url, url) == 0 &&
	       g_date_time_compare (self->catalogue_expires_at, now) > 0;
}

/* Whether the cached index is missing or older than @cache_age_secs */
static gboolean
cache_needs_download (const gchar *index_path,
		      guint64      cache_age_secs)
{
	GStatBuf st;
	gint64 now = g_get_real_time () / G_USEC_PER_SEC;

	if (g_stat (index_path, &st) != 0)
		return TRUE;
	return cache_age_secs != G_MAXUINT64 && (guint64) (now - st.st_mtime) >= cache_age_secs;
}

/* Ensuring the Shell version, catalogue and installed extensions are known */

typedef struct {
	guint64 cache_age_secs;
	gboolean allow_download;
	gboolean download_tried;
	gchar *url;		/* (owned) (nullable) */
	gchar *key;		/* (owned) (nullable) */
	gchar *index_path;	/* (owned) (nullable) */
	gchar *sig_path;	/* (owned) (nullable) */
	gchar *index_new;	/* (owned) (nullable) */
	gchar *sig_new;		/* (owned) (nullable) */
	GError *download_error;	/* (owned) (nullable) */
	guint read_at;
} EnsureData;

static void
ensure_data_free (EnsureData *data)
{
	g_free (data->url);
	g_free (data->key);
	g_free (data->index_path);
	g_free (data->sig_path);
	g_free (data->index_new);
	g_free (data->sig_new);
	g_clear_error (&data->download_error);
	g_free (data);
}

static void ensure_step (GTask *task);

static void
shell_version_cb (GObject      *source_object,
		  GAsyncResult *result,
		  gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariant) value = NULL;
	g_autoptr(GError) local_error = NULL;
	const gchar *version;

	reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source_object), result, &local_error);
	if (reply == NULL) {
		gs_utils_error_convert_gdbus (&local_error);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}
	g_variant_get (reply, "(v)", &value);
	if (!g_variant_is_of_type (value, G_VARIANT_TYPE_STRING)) {
		g_task_return_new_error (task, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED,
					 "GNOME Shell reported no version");
		return;
	}
	version = g_variant_get_string (value, NULL);
	self->shell_major = g_strndup (version, strcspn (version, "."));
	ensure_step (g_steal_pointer (&task));
}

static void
list_extensions_cb (GObject      *source_object,
		    GAsyncResult *result,
		    gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	EnsureData *data = g_task_get_task_data (task);
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariantIter) iter = NULL;
	g_autoptr(GError) local_error = NULL;
	const gchar *uuid;
	GVariant *info;

	reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source_object), result, &local_error);
	if (reply == NULL) {
		gs_utils_error_convert_gdbus (&local_error);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	g_clear_pointer (&self->installed, g_hash_table_unref);
	self->installed = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
						 (GDestroyNotify) g_variant_unref);
	self->installed_read_at = data->read_at;
	g_variant_get (reply, "(a{sa{sv}})", &iter);
	while (g_variant_iter_next (iter, "{&s@a{sv}}", &uuid, &info))
		g_hash_table_insert (self->installed, g_strdup (uuid), info);

	ensure_step (g_steal_pointer (&task));
}

static void download_index_cb (GObject      *source_object,
			       GAsyncResult *result,
			       gpointer      user_data);
static void download_sig_cb (GObject      *source_object,
			     GAsyncResult *result,
			     gpointer      user_data);

static void
start_download (GTask *task)
{
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	EnsureData *data = g_task_get_task_data (task);
	g_autoptr(GFile) file = NULL;

	data->download_tried = TRUE;
	data->index_new = g_strconcat (data->index_path, ".new", NULL);
	data->sig_new = g_strconcat (data->sig_path, ".new", NULL);
	if (self->soup_session == NULL)
		self->soup_session = gs_build_soup_session ();

	file = g_file_new_for_path (data->index_new);
	gs_download_file_async (self->soup_session, data->url, file, G_PRIORITY_LOW,
				NULL, NULL, g_task_get_cancellable (task),
				download_index_cb, task);
}

static void
download_failed (GTask  *task,
		 GError *error)
{
	EnsureData *data = g_task_get_task_data (task);

	g_unlink (data->index_new);
	g_unlink (data->sig_new);
	g_propagate_error (&data->download_error, error);
	ensure_step (task);
}

static void
download_index_cb (GObject      *source_object,
		   GAsyncResult *result,
		   gpointer      user_data)
{
	GTask *task = G_TASK (user_data);
	EnsureData *data = g_task_get_task_data (task);
	g_autofree gchar *sig_url = g_strconcat (data->url, ".sig", NULL);
	g_autoptr(GFile) file = g_file_new_for_path (data->sig_new);
	GError *local_error = NULL;

	if (!gs_download_file_finish (SOUP_SESSION (source_object), result, &local_error)) {
		download_failed (task, local_error);
		return;
	}
	gs_download_file_async (SOUP_SESSION (source_object), sig_url, file, G_PRIORITY_LOW,
				NULL, NULL, g_task_get_cancellable (task),
				download_sig_cb, task);
}

static void
download_sig_cb (GObject      *source_object,
		 GAsyncResult *result,
		 gpointer      user_data)
{
	GTask *task = G_TASK (user_data);
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	EnsureData *data = g_task_get_task_data (task);
	GError *local_error = NULL;

	if (!gs_download_file_finish (SOUP_SESSION (source_object), result, &local_error) ||
	    !load_catalogue (self, data->url, data->key, data->index_new, data->sig_new, &local_error)) {
		download_failed (task, local_error);
		return;
	}

	/* keep the verified pair for offline use */
	if (g_rename (data->index_new, data->index_path) != 0 ||
	    g_rename (data->sig_new, data->sig_path) != 0)
		g_warning ("Failed to keep the extension repository index: %s", g_strerror (errno));
	ensure_step (task);
}

static void
ensure_step (GTask *task)
{
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	EnsureData *data = g_task_get_task_data (task);
	GDBusConnection *connection = gs_plugin_get_session_bus_connection (GS_PLUGIN (self));
	GCancellable *cancellable = g_task_get_cancellable (task);
	g_autoptr(GError) local_error = NULL;

	if (self->shell_major == NULL) {
		g_dbus_connection_call (connection, SHELL_BUS_NAME, SHELL_OBJECT_PATH,
					"org.freedesktop.DBus.Properties", "Get",
					g_variant_new ("(ss)", SHELL_EXTENSIONS_IFACE, "ShellVersion"),
					G_VARIANT_TYPE ("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, -1,
					cancellable, shell_version_cb, task);
		return;
	}

	if (data->url != NULL && data->index_path != NULL) {
		gboolean stale = cache_needs_download (data->index_path, data->cache_age_secs);

		if (stale && data->allow_download && !data->download_tried) {
			start_download (task);
			return;
		}
		/* fall back to the cached pair: offline, or the download failed */
		if (!catalogue_is_current (self, data->url) &&
		    !load_catalogue (self, data->url, data->key, data->index_path, data->sig_path,
				     &local_error)) {
			drop_catalogue (self);
			if (data->download_error != NULL) {
				g_task_return_error (task, g_steal_pointer (&data->download_error));
				g_object_unref (task);
				return;
			}
			if (!g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) {
				g_task_return_error (task, g_steal_pointer (&local_error));
				g_object_unref (task);
				return;
			}
		}
		if (data->download_error != NULL)
			g_debug ("Using the cached extension repository index: %s",
				 data->download_error->message);
	} else {
		drop_catalogue (self);
	}

	if (self->installed == NULL) {
		data->read_at = gs_app_state_clock_now ();
		g_dbus_connection_call (connection, SHELL_BUS_NAME, SHELL_OBJECT_PATH,
					SHELL_EXTENSIONS_IFACE, "ListExtensions", NULL,
					G_VARIANT_TYPE ("(a{sa{sv}})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, -1,
					cancellable, list_extensions_cb, task);
		return;
	}

	g_task_return_boolean (task, TRUE);
	g_object_unref (task);
}

/* Reads the Shell version, the catalogue (downloading it if it is missing or
 * older than @cache_age_secs and @allow_download is set) and the installed
 * extensions, as far as they are not known yet. */
static void
ensure_async (GsPluginShellExtensions *self,
	      guint64                  cache_age_secs,
	      gboolean                 allow_download,
	      GCancellable            *cancellable,
	      GAsyncReadyCallback      callback,
	      gpointer                 user_data)
{
	GTask *task = g_task_new (self, cancellable, callback, user_data);
	EnsureData *data = g_new0 (EnsureData, 1);
	g_autofree gchar *url = NULL;
	g_autofree gchar *key = NULL;
	g_autoptr(GError) local_error = NULL;

	g_task_set_source_tag (task, ensure_async);
	g_task_set_task_data (task, data, (GDestroyNotify) ensure_data_free);
	get_repository (self, &url, &key);
	data->cache_age_secs = cache_age_secs;
	data->allow_download = allow_download;

	/* Fail closed: a catalogue nobody can verify is never listed. The
	 * installed extensions are still read. */
	g_clear_error (&self->refusal);
	if (url != NULL && !repository_url_is_allowed (url)) {
		g_set_error (&self->refusal, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     _("The extension repository %s does not use HTTPS"), url);
	} else if (url != NULL && !gs_shell_extension_key_is_valid (key)) {
		g_set_error (&self->refusal, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     *key == '\0' ? _("The extension repository %s has no signing key")
					: _("The signing key of the extension repository %s is invalid"),
			     url);
	} else if (url != NULL) {
		data->url = g_steal_pointer (&url);
		data->key = g_steal_pointer (&key);
		data->index_path = get_cache_path (data->url, "index.json", &local_error);
		data->sig_path = get_cache_path (data->url, "index.json.sig", NULL);
		if (data->index_path == NULL) {
			g_task_return_error (task, g_steal_pointer (&local_error));
			g_object_unref (task);
			return;
		}
	}

	ensure_step (task);
}

static gboolean
ensure_finish (GsPluginShellExtensions  *self,
	       GAsyncResult             *result,
	       GError                  **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* Says once per settings change why the repository lists nothing. */
static void
report_refusal (GsPluginShellExtensions *self,
		GsPluginEventCallback    event_callback,
		void                    *event_user_data,
		gboolean                 interactive)
{
	g_autoptr(GsPluginEvent) event = NULL;

	if (self->refusal == NULL || self->refusal_reported || event_callback == NULL)
		return;
	event = gs_plugin_event_new ("error", self->refusal, NULL);
	gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);
	if (interactive)
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
	event_callback (GS_PLUGIN (self), event, event_user_data);
	self->refusal_reported = TRUE;
}

/* Sets the state of @app from the installed extensions, following
 * gs_plugin_app_needs_state_lookup(). */
static void
refine_app_state (GsPluginShellExtensions *self,
		  GsApp                   *app,
		  GsPluginRefineFlags      job_flags)
{
	gboolean lookup = gs_plugin_app_needs_state_lookup (GS_PLUGIN (self), app, job_flags);
	const gchar *uuid = gs_app_get_id (app);
	GVariant *info;
	GsAppState state;

	if (!lookup && gs_app_get_state (app) != GS_APP_STATE_UNKNOWN)
		return;

	info = self->installed != NULL ? g_hash_table_lookup (self->installed, uuid) : NULL;
	if (info != NULL)
		state = GS_APP_STATE_INSTALLED;
	else if (g_hash_table_contains (self->catalogue, uuid))
		state = GS_APP_STATE_AVAILABLE;
	else
		state = GS_APP_STATE_UNAVAILABLE;

	if (info != NULL) {
		gdouble type = 0;
		/* Extensions installed for the whole system belong to a package */
		if (g_variant_lookup (info, "type", "d", &type) &&
		    (gint) type != SHELL_EXTENSION_TYPE_PER_USER)
			gs_app_add_quirk (app, GS_APP_QUIRK_COMPULSORY);
	}

	if (lookup && state != gs_app_get_state (app))
		gs_app_set_state (app, GS_APP_STATE_UNKNOWN);
	if (gs_app_get_state (app) == GS_APP_STATE_UNKNOWN)
		gs_app_set_state (app, state);
	gs_app_set_state_read_at (app, self->installed_read_at);
}

/* An installed per-user extension the catalogue does not list */
static GsApp *
app_for_installed (GsPluginShellExtensions *self,
		   const gchar             *uuid,
		   GVariant                *info)
{
	g_autoptr(GsApp) app = gs_plugin_cache_lookup (GS_PLUGIN (self), uuid);
	g_autoptr(GIcon) icon = NULL;
	const gchar *name = NULL, *description = NULL;
	g_autofree gchar *summary = NULL;

	if (app != NULL)
		return g_steal_pointer (&app);

	g_variant_lookup (info, "name", "&s", &name);
	g_variant_lookup (info, "description", "&s", &description);
	if (description != NULL)
		summary = g_strndup (description, strcspn (description, "\n"));

	app = gs_app_new (uuid);
	gs_app_set_kind (app, AS_COMPONENT_KIND_DESKTOP_APP);
	gs_app_set_scope (app, AS_COMPONENT_SCOPE_USER);
	gs_app_set_management_plugin (app, GS_PLUGIN (self));
	gs_app_add_quirk (app, GS_APP_QUIRK_NOT_LAUNCHABLE);
	gs_app_set_metadata (app, "GnomeSoftware::PackagingFormat", _("GNOME Shell Extension"));
	gs_app_set_metadata (app, "GnomeSoftware::PackagingIcon", "application-x-addon-symbolic");
	icon = g_themed_icon_new ("application-x-addon");
	gs_app_add_icon (app, icon);
	gs_app_set_name (app, GS_APP_QUALITY_LOWEST, name != NULL && *name != '\0' ? name : uuid);
	gs_app_set_summary (app, GS_APP_QUALITY_LOWEST,
			    summary != NULL && *summary != '\0' ? summary : uuid);
	if (description != NULL)
		gs_app_set_description (app, GS_APP_QUALITY_LOWEST, description);
	gs_plugin_cache_add (GS_PLUGIN (self), uuid, app);
	return g_steal_pointer (&app);
}

/* Listing */

static void list_apps_ensure_cb (GObject      *source_object,
				 GAsyncResult *result,
				 gpointer      user_data);

static void
gs_plugin_shell_extensions_list_apps_async (GsPlugin              *plugin,
					    GsAppQuery            *query,
					    GsPluginListAppsFlags  flags,
					    GsPluginEventCallback  event_callback,
					    void                  *event_user_data,
					    GCancellable          *cancellable,
					    GAsyncReadyCallback    callback,
					    gpointer               user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (plugin);
	g_autoptr(GTask) task = NULL;
	GsAppQueryTristate is_installed = GS_APP_QUERY_TRISTATE_UNSET;
	const gchar * const *keywords = NULL;
	GsCategory *category = NULL;

	task = gs_plugin_list_apps_data_new_task (plugin, query, flags,
						  event_callback, event_user_data,
						  cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_shell_extensions_list_apps_async);

	if (query != NULL) {
		is_installed = gs_app_query_get_is_installed (query);
		keywords = gs_app_query_get_keywords (query);
		category = gs_app_query_get_category (query);
	}

	/* Only searches, the category and the installed list, one at a time */
	if (query == NULL ||
	    gs_app_query_get_n_properties_set (query) != 1 ||
	    (keywords == NULL && category == NULL && is_installed != GS_APP_QUERY_TRISTATE_TRUE)) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
					 "Unsupported query");
		return;
	}
	if (category != NULL && !gs_category_has_desktop_group (category, CATEGORY_GROUP)) {
		g_task_return_pointer (task, gs_app_list_new (), g_object_unref);
		return;
	}

	ensure_async (self, G_MAXUINT64, TRUE, cancellable, list_apps_ensure_cb, g_steal_pointer (&task));
}

static gboolean
app_matches (GsApp               *app,
	     const gchar * const *keywords)
{
	const gchar *fields[] = {
		gs_app_get_id (app), gs_app_get_name (app),
		gs_app_get_summary (app), gs_app_get_description (app),
		gs_app_get_developer_name (app),
	};

	/* every keyword must occur in one of the fields */
	for (gsize i = 0; keywords[i] != NULL; i++) {
		g_autofree gchar *keyword = g_utf8_casefold (keywords[i], -1);
		gboolean found = FALSE;

		for (gsize j = 0; j < G_N_ELEMENTS (fields) && !found; j++) {
			g_autofree gchar *field = NULL;
			if (fields[j] == NULL)
				continue;
			field = g_utf8_casefold (fields[j], -1);
			found = strstr (field, keyword) != NULL;
		}
		if (!found)
			return FALSE;
	}
	return TRUE;
}

static void
list_apps_ensure_cb (GObject      *source_object,
		     GAsyncResult *result,
		     gpointer      user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginListAppsData *data = g_task_get_task_data (task);
	g_autoptr(GsAppList) list = gs_app_list_new ();
	const gchar * const *keywords = gs_app_query_get_keywords (data->query);
	GsCategory *category = gs_app_query_get_category (data->query);
	g_autoptr(GError) local_error = NULL;
	GHashTableIter iter;
	gpointer key, value;

	if (!ensure_finish (self, result, &local_error)) {
		/* without a running Shell there is nothing to list or install */
		if (g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
			g_debug ("Not listing extensions: %s", local_error->message);
			g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
			return;
		}
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	if (keywords != NULL || category != NULL)
		report_refusal (self, data->event_callback, data->event_user_data,
				(data->flags & GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE) != 0);

	if (keywords != NULL || category != NULL) {
		g_hash_table_iter_init (&iter, self->catalogue);
		while (g_hash_table_iter_next (&iter, &key, &value)) {
			if (category != NULL || app_matches (value, keywords)) {
				refine_app_state (self, value, GS_PLUGIN_REFINE_FLAGS_NONE);
				gs_app_list_add (list, value);
			}
		}
	} else if (self->installed != NULL) {
		g_hash_table_iter_init (&iter, self->installed);
		while (g_hash_table_iter_next (&iter, &key, &value)) {
			GsApp *catalogue_app = g_hash_table_lookup (self->catalogue, key);
			g_autoptr(GsApp) app = NULL;
			gdouble type = 0;

			if (!g_variant_lookup (value, "type", "d", &type) ||
			    (gint) type != SHELL_EXTENSION_TYPE_PER_USER)
				continue;
			app = catalogue_app != NULL ? g_object_ref (catalogue_app)
						    : app_for_installed (self, key, value);
			refine_app_state (self, app, GS_PLUGIN_REFINE_FLAGS_NONE);
			gs_app_list_add (list, app);
		}
	}

	g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
}

static GsAppList *
gs_plugin_shell_extensions_list_apps_finish (GsPlugin      *plugin,
					     GAsyncResult  *result,
					     GError       **error)
{
	g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) ==
			      gs_plugin_shell_extensions_list_apps_async, NULL);
	return g_task_propagate_pointer (G_TASK (result), error);
}

/* Refining */

static void refine_ensure_cb (GObject      *source_object,
			      GAsyncResult *result,
			      gpointer      user_data);

static void
gs_plugin_shell_extensions_refine_async (GsPlugin                   *plugin,
					 GsAppList                  *list,
					 GsPluginRefineFlags         job_flags,
					 GsPluginRefineRequireFlags  require_flags,
					 GsPluginEventCallback       event_callback,
					 void                       *event_user_data,
					 GCancellable               *cancellable,
					 GAsyncReadyCallback         callback,
					 gpointer                    user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (plugin);
	g_autoptr(GTask) task = NULL;
	gboolean ours = FALSE;

	task = gs_plugin_refine_data_new_task (plugin, list, job_flags, require_flags,
					       event_callback, event_user_data,
					       cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_shell_extensions_refine_async);

	for (guint i = 0; i < gs_app_list_length (list) && !ours; i++)
		ours = gs_app_has_management_plugin (gs_app_list_index (list, i), plugin);
	if (!ours) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	/* a refine never downloads the catalogue */
	ensure_async (self, G_MAXUINT64, FALSE, cancellable, refine_ensure_cb, g_steal_pointer (&task));
}

static void
refine_ensure_cb (GObject      *source_object,
		  GAsyncResult *result,
		  gpointer      user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginRefineData *data = g_task_get_task_data (task);
	g_autoptr(GError) local_error = NULL;

	if (!ensure_finish (self, result, &local_error)) {
		if (g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED))
			g_task_return_boolean (task, TRUE);
		else
			g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	for (guint i = 0; i < gs_app_list_length (data->list); i++) {
		GsApp *app = gs_app_list_index (data->list, i);
		if (gs_app_has_management_plugin (app, GS_PLUGIN (self)))
			refine_app_state (self, app, data->job_flags);
	}
	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_shell_extensions_refine_finish (GsPlugin      *plugin,
					  GAsyncResult  *result,
					  GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* Refreshing */

static void refresh_ensure_cb (GObject      *source_object,
			       GAsyncResult *result,
			       gpointer      user_data);

static void
gs_plugin_shell_extensions_refresh_metadata_async (GsPlugin                     *plugin,
						   guint64                       cache_age_secs,
						   GsPluginRefreshMetadataFlags  flags,
						   GsPluginEventCallback         event_callback,
						   void                         *event_user_data,
						   GCancellable                 *cancellable,
						   GAsyncReadyCallback           callback,
						   gpointer                      user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (plugin);
	GTask *task = g_task_new (plugin, cancellable, callback, user_data);

	g_task_set_source_tag (task, gs_plugin_shell_extensions_refresh_metadata_async);
	g_task_set_task_data (task,
			      gs_plugin_refresh_metadata_data_new (cache_age_secs, flags,
								   event_callback, event_user_data),
			      (GDestroyNotify) gs_plugin_refresh_metadata_data_free);
	ensure_async (self, cache_age_secs, TRUE, cancellable, refresh_ensure_cb, task);
}

static void
refresh_ensure_cb (GObject      *source_object,
		   GAsyncResult *result,
		   gpointer      user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	g_autoptr(GError) local_error = NULL;

	if (!ensure_finish (self, result, &local_error) &&
	    !g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}
	if (self->refusal != NULL) {
		GsPluginRefreshMetadataData *data = g_task_get_task_data (task);
		report_refusal (self, data->event_callback, data->event_user_data,
				(data->flags & GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE) != 0);
		g_task_return_error (task, g_error_copy (self->refusal));
		return;
	}
	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_shell_extensions_refresh_metadata_finish (GsPlugin      *plugin,
						    GAsyncResult  *result,
						    GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* Counting the Shell Extensions add-on category */

static void refine_categories_ensure_cb (GObject      *source_object,
					 GAsyncResult *result,
					 gpointer      user_data);

static void
gs_plugin_shell_extensions_refine_categories_async (GsPlugin                      *plugin,
						    GPtrArray                     *list,
						    GsPluginRefineCategoriesFlags  flags,
						    GsPluginEventCallback          event_callback,
						    void                          *event_user_data,
						    GCancellable                  *cancellable,
						    GAsyncReadyCallback            callback,
						    gpointer                       user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (plugin);
	g_autoptr(GTask) task = NULL;

	task = gs_plugin_refine_categories_data_new_task (plugin, list, flags,
							  event_callback, event_user_data,
							  cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_shell_extensions_refine_categories_async);
	ensure_async (self, G_MAXUINT64, TRUE, cancellable, refine_categories_ensure_cb, g_steal_pointer (&task));
}

static void
refine_categories_ensure_cb (GObject      *source_object,
			     GAsyncResult *result,
			     gpointer      user_data)
{
	GsPluginShellExtensions *self = GS_PLUGIN_SHELL_EXTENSIONS (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginRefineCategoriesData *data = g_task_get_task_data (task);
	guint n_extensions;
	g_autoptr(GError) local_error = NULL;

	if (!ensure_finish (self, result, &local_error) &&
	    !g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED)) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	n_extensions = g_hash_table_size (self->catalogue);
	for (guint i = 0; n_extensions > 0 && i < data->list->len; i++) {
		GsCategory *parent = g_ptr_array_index (data->list, i);
		GPtrArray *children = gs_category_get_children (parent);

		for (guint j = 0; j < children->len; j++) {
			GsCategory *child = g_ptr_array_index (children, j);
			if (!gs_category_has_desktop_group (child, CATEGORY_GROUP))
				continue;
			gs_category_increment_size (parent, n_extensions);
			if (children->len > 1)
				gs_category_increment_size (child, n_extensions);
		}
	}
	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_shell_extensions_refine_categories_finish (GsPlugin      *plugin,
						     GAsyncResult  *result,
						     GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* Installing and uninstalling, one extension after another, through Shell */

typedef struct {
	GsAppList *apps;	/* (owned) */
	gboolean install;
	guint next;
} ManageData;

static void
manage_data_free (ManageData *data)
{
	g_clear_object (&data->apps);
	g_free (data);
}

static void manage_next (GTask *task);

static void
manage_cb (GObject      *source_object,
	   GAsyncResult *result,
	   gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	ManageData *data = g_task_get_task_data (task);
	GsApp *app = gs_app_list_index (data->apps, data->next - 1);
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) local_error = NULL;

	reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source_object), result, &local_error);
	if (reply != NULL && data->install) {
		const gchar *outcome;
		g_variant_get (reply, "(&s)", &outcome);
		if (g_strcmp0 (outcome, "cancelled") == 0)
			g_set_error (&local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED,
				     "Installing %s was cancelled", gs_app_get_id (app));
		else if (g_strcmp0 (outcome, "successful") != 0)
			g_set_error (&local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED,
				     "GNOME Shell could not install %s: %s", gs_app_get_id (app), outcome);
	} else if (reply != NULL) {
		gboolean success;
		g_variant_get (reply, "(b)", &success);
		if (!success)
			g_set_error (&local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED,
				     "GNOME Shell could not uninstall %s", gs_app_get_id (app));
	} else {
		gs_utils_error_convert_gdbus (&local_error);
	}

	if (local_error != NULL) {
		gs_app_set_state_recover (app);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	if (data->install)
		gs_app_set_state (app, GS_APP_STATE_INSTALLED);
	else if (g_hash_table_contains (self->catalogue, gs_app_get_id (app)))
		gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
	else
		gs_app_set_state (app, GS_APP_STATE_UNAVAILABLE);
	g_clear_pointer (&self->installed, g_hash_table_unref);

	manage_next (g_steal_pointer (&task));
}

static void
manage_next (GTask *task)
{
	GsPluginShellExtensions *self = g_task_get_source_object (task);
	ManageData *data = g_task_get_task_data (task);
	GsApp *app;

	if (data->next >= gs_app_list_length (data->apps)) {
		g_task_return_boolean (task, TRUE);
		g_object_unref (task);
		return;
	}

	app = gs_app_list_index (data->apps, data->next++);
	gs_app_set_state (app, data->install ? GS_APP_STATE_INSTALLING : GS_APP_STATE_REMOVING);

	/* Shell asks the user to confirm an install, so wait as long as it takes */
	g_dbus_connection_call (gs_plugin_get_session_bus_connection (GS_PLUGIN (self)),
				SHELL_BUS_NAME, SHELL_OBJECT_PATH, SHELL_EXTENSIONS_IFACE,
				data->install ? "InstallRemoteExtension" : "UninstallExtension",
				g_variant_new ("(s)", gs_app_get_id (app)),
				data->install ? G_VARIANT_TYPE ("(s)") : G_VARIANT_TYPE ("(b)"),
				G_DBUS_CALL_FLAGS_NO_AUTO_START,
				data->install ? G_MAXINT : -1,
				g_task_get_cancellable (task), manage_cb, task);
}

static void
manage_apps_async (GsPluginShellExtensions *self,
		   GsAppList               *apps,
		   gboolean                 install,
		   gboolean                 skip,
		   gpointer                 source_tag,
		   GCancellable            *cancellable,
		   GAsyncReadyCallback      callback,
		   gpointer                 user_data)
{
	GTask *task = g_task_new (self, cancellable, callback, user_data);
	ManageData *data = g_new0 (ManageData, 1);

	g_task_set_source_tag (task, source_tag);
	g_task_set_task_data (task, data, (GDestroyNotify) manage_data_free);
	data->install = install;
	data->apps = gs_app_list_new ();
	if (!skip) {
		for (guint i = 0; i < gs_app_list_length (apps); i++) {
			GsApp *app = gs_app_list_index (apps, i);
			if (gs_app_has_management_plugin (app, GS_PLUGIN (self)))
				gs_app_list_add (data->apps, app);
		}
	}
	manage_next (task);
}

static void
gs_plugin_shell_extensions_install_apps_async (GsPlugin                           *plugin,
					       GsAppList                          *apps,
					       GsPluginInstallAppsFlags            flags,
					       GsPluginProgressCallback            progress_callback,
					       gpointer                            progress_user_data,
					       GsPluginEventCallback               event_callback,
					       void                               *event_user_data,
					       GsPluginAppNeedsUserActionCallback  app_needs_user_action_callback,
					       gpointer                            app_needs_user_action_data,
					       GCancellable                       *cancellable,
					       GAsyncReadyCallback                 callback,
					       gpointer                            user_data)
{
	/* Shell downloads and installs in one step, so there is nothing to
	 * download ahead of time */
	manage_apps_async (GS_PLUGIN_SHELL_EXTENSIONS (plugin), apps, TRUE,
			   (flags & GS_PLUGIN_INSTALL_APPS_FLAGS_NO_APPLY) != 0,
			   gs_plugin_shell_extensions_install_apps_async,
			   cancellable, callback, user_data);
}

static gboolean
gs_plugin_shell_extensions_install_apps_finish (GsPlugin      *plugin,
						GAsyncResult  *result,
						GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_shell_extensions_uninstall_apps_async (GsPlugin                           *plugin,
						 GsAppList                          *apps,
						 GsPluginUninstallAppsFlags          flags,
						 GsPluginProgressCallback            progress_callback,
						 gpointer                            progress_user_data,
						 GsPluginEventCallback               event_callback,
						 void                               *event_user_data,
						 GsPluginAppNeedsUserActionCallback  app_needs_user_action_callback,
						 gpointer                            app_needs_user_action_data,
						 GCancellable                       *cancellable,
						 GAsyncReadyCallback                 callback,
						 gpointer                            user_data)
{
	manage_apps_async (GS_PLUGIN_SHELL_EXTENSIONS (plugin), apps, FALSE, FALSE,
			   gs_plugin_shell_extensions_uninstall_apps_async,
			   cancellable, callback, user_data);
}

static gboolean
gs_plugin_shell_extensions_uninstall_apps_finish (GsPlugin      *plugin,
						  GAsyncResult  *result,
						  GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_shell_extensions_class_init (GsPluginShellExtensionsClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPluginClass *plugin_class = GS_PLUGIN_CLASS (klass);

	object_class->dispose = gs_plugin_shell_extensions_dispose;
	object_class->finalize = gs_plugin_shell_extensions_finalize;

	plugin_class->setup_async = gs_plugin_shell_extensions_setup_async;
	plugin_class->setup_finish = gs_plugin_shell_extensions_setup_finish;
	plugin_class->refine_async = gs_plugin_shell_extensions_refine_async;
	plugin_class->refine_finish = gs_plugin_shell_extensions_refine_finish;
	plugin_class->list_apps_async = gs_plugin_shell_extensions_list_apps_async;
	plugin_class->list_apps_finish = gs_plugin_shell_extensions_list_apps_finish;
	plugin_class->refresh_metadata_async = gs_plugin_shell_extensions_refresh_metadata_async;
	plugin_class->refresh_metadata_finish = gs_plugin_shell_extensions_refresh_metadata_finish;
	plugin_class->refine_categories_async = gs_plugin_shell_extensions_refine_categories_async;
	plugin_class->refine_categories_finish = gs_plugin_shell_extensions_refine_categories_finish;
	plugin_class->install_apps_async = gs_plugin_shell_extensions_install_apps_async;
	plugin_class->install_apps_finish = gs_plugin_shell_extensions_install_apps_finish;
	plugin_class->uninstall_apps_async = gs_plugin_shell_extensions_uninstall_apps_async;
	plugin_class->uninstall_apps_finish = gs_plugin_shell_extensions_uninstall_apps_finish;
}

GType
gs_plugin_query_type (void)
{
	return GS_TYPE_PLUGIN_SHELL_EXTENSIONS;
}
