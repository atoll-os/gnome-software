/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <config.h>

#include <gnome-software.h>
#include <gnutls/abstract.h>
#include <gnutls/gnutls.h>
#include <json-glib/json-glib.h>
#include <string.h>

#include "gs-shell-extension-index.h"

/*
 * The static extension catalogue (schema version 1) written by
 * shell-extension-registry: index.json, with a detached Ed25519 signature
 * over its exact bytes in index.json.sig (base64 of the 64 raw bytes). The
 * public key is pinned as base64 of its 32 raw bytes.
 *
 * Everything here works on bytes already in memory, so it can be tested
 * without a network or a running Shell.
 */

#define MAX_TEXT 5000
#define MAX_SUMMARY 200

static void
gs_shell_extension_entry_free (GsShellExtensionEntry *entry)
{
	g_free (entry->uuid);
	g_free (entry->name);
	g_free (entry->summary);
	g_free (entry->description);
	g_free (entry->creator);
	g_free (entry->homepage);
	g_free (entry->link);
	g_free (entry->tier);
	g_free (entry->license);
	g_free (entry->download);
	g_free (entry->sha256);
	g_free (entry);
}

void
gs_shell_extension_index_free (GsShellExtensionIndex *index)
{
	g_clear_pointer (&index->expires_at, g_date_time_unref);
	g_clear_pointer (&index->entries, g_ptr_array_unref);
	g_free (index);
}

static gboolean
decode_base64 (const gchar  *text,
	       gsize         text_len,
	       gsize         expected_len,
	       guint8       *out,
	       const gchar  *what,
	       GError      **error)
{
	g_autofree gchar *trimmed = g_strstrip (g_strndup (text, text_len));
	g_autofree guchar *raw = NULL;
	gsize raw_len = 0;

	/* g_base64_decode() skips invalid characters; refuse them instead */
	for (const gchar *p = trimmed; *p != '\0'; p++) {
		if (!g_ascii_isalnum (*p) && *p != '+' && *p != '/' && *p != '=') {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "%s is not base64", what);
			return FALSE;
		}
	}
	if (*trimmed != '\0')
		raw = g_base64_decode (trimmed, &raw_len);
	if (raw_len != expected_len) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
			     "%s must be %" G_GSIZE_FORMAT " bytes, not %" G_GSIZE_FORMAT,
			     what, expected_len, raw_len);
		return FALSE;
	}
	memcpy (out, raw, expected_len);
	return TRUE;
}

/**
 * gs_shell_extension_key_is_valid:
 * @public_key_b64: (nullable): a key as the extension-repository-key setting holds it
 *
 * Returns: %TRUE if @public_key_b64 is base64 of 32 bytes, an Ed25519 key
 */
gboolean
gs_shell_extension_key_is_valid (const gchar *public_key_b64)
{
	guint8 raw[32];

	return public_key_b64 != NULL &&
	       decode_base64 (public_key_b64, strlen (public_key_b64), sizeof (raw), raw, "key", NULL);
}

/**
 * gs_shell_extension_repository_url_is_valid:
 * @url: (nullable): an index URL
 *
 * Returns: %TRUE if @url uses HTTPS, or plain HTTP on the loopback interface
 *   for tests, as GNOME Shell requires
 */
gboolean
gs_shell_extension_repository_url_is_valid (const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	const gchar *host;

	if (url == NULL)
		return FALSE;
	uri = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_host (uri) == NULL || *g_uri_get_host (uri) == '\0')
		return FALSE;
	if (g_strcmp0 (g_uri_get_scheme (uri), "https") == 0)
		return TRUE;
	host = g_uri_get_host (uri);
	return g_strcmp0 (g_uri_get_scheme (uri), "http") == 0 &&
	       (g_strcmp0 (host, "127.0.0.1") == 0 || g_strcmp0 (host, "::1") == 0 ||
		g_strcmp0 (host, "localhost") == 0);
}

/**
 * gs_shell_extension_index_verify:
 * @index: the exact bytes of index.json
 * @signature_b64: the contents of index.json.sig
 * @public_key_b64: the pinned Ed25519 key, base64 of its 32 raw bytes
 * @error: return location for a #GError
 *
 * Returns: %TRUE if @signature_b64 is a valid signature of @index by the key
 */
gboolean
gs_shell_extension_index_verify (GBytes       *index,
				 GBytes       *signature_b64,
				 const gchar  *public_key_b64,
				 GError      **error)
{
	guint8 key_raw[32], sig_raw[64];
	gnutls_datum_t key_datum = { key_raw, sizeof (key_raw) };
	gnutls_datum_t sig_datum = { sig_raw, sizeof (sig_raw) };
	gnutls_datum_t data_datum;
	gnutls_pubkey_t pubkey = NULL;
	gsize sig_len = 0;
	const gchar *sig_text = g_bytes_get_data (signature_b64, &sig_len);
	gsize data_len = 0;
	int rc;

	if (public_key_b64 == NULL ||
	    !decode_base64 (public_key_b64, strlen (public_key_b64), sizeof (key_raw), key_raw,
			    "The pinned extension repository key", error))
		return FALSE;
	if (!decode_base64 (sig_text, sig_len, sizeof (sig_raw), sig_raw,
			    "The extension repository signature", error))
		return FALSE;

	data_datum.data = (guchar *) g_bytes_get_data (index, &data_len);
	data_datum.size = data_len;

	rc = gnutls_pubkey_init (&pubkey);
	if (rc >= 0)
		rc = gnutls_pubkey_import_ecc_raw (pubkey, GNUTLS_ECC_CURVE_ED25519, &key_datum, NULL);
	if (rc >= 0)
		rc = gnutls_pubkey_verify_data2 (pubkey, GNUTLS_SIGN_EDDSA_ED25519, 0, &data_datum, &sig_datum);
	if (pubkey != NULL)
		gnutls_pubkey_deinit (pubkey);
	if (rc < 0) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     "The extension repository index signature does not verify: %s",
			     gnutls_strerror (rc));
		return FALSE;
	}
	return TRUE;
}

/* Display text from the index: drop control characters but newlines, cap it. */
static gchar *
clean_text (JsonObject  *object,
	    const gchar *member,
	    gsize        maximum)
{
	JsonNode *node = json_object_get_member (object, member);
	const gchar *value;
	GString *out;
	gsize n_chars = 0;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
	    json_node_get_value_type (node) != G_TYPE_STRING)
		return g_strdup ("");
	value = json_node_get_string (node);
	if (!g_utf8_validate (value, -1, NULL))
		return g_strdup ("");

	out = g_string_new (NULL);
	for (const gchar *p = value; *p != '\0' && n_chars < maximum; p = g_utf8_next_char (p)) {
		gunichar c = g_utf8_get_char (p);
		if (c == '\n' || !g_unichar_iscntrl (c)) {
			g_string_append_unichar (out, c);
			n_chars++;
		}
	}
	return g_strstrip (g_string_free (out, FALSE));
}

static const gchar *
get_string (JsonObject  *object,
	    const gchar *member)
{
	JsonNode *node = json_object_get_member (object, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
	    json_node_get_value_type (node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string (node);
}

static gboolean
get_int (JsonObject  *object,
	 const gchar *member,
	 gint64      *out)
{
	JsonNode *node = json_object_get_member (object, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
	    json_node_get_value_type (node) != G_TYPE_INT64)
		return FALSE;
	*out = json_node_get_int (node);
	return TRUE;
}

static gboolean
uuid_is_valid (const gchar *uuid)
{
	return uuid != NULL && strlen (uuid) <= 255 &&
	       g_regex_match_simple ("^[A-Za-z0-9_.-]+@[A-Za-z0-9_.-]+$", uuid, 0, 0);
}

static gboolean
sha256_is_valid (const gchar *sha256)
{
	if (sha256 == NULL || strlen (sha256) != 64)
		return FALSE;
	for (const gchar *p = sha256; *p != '\0'; p++) {
		if (!g_ascii_isdigit (*p) && !(*p >= 'a' && *p <= 'f'))
			return FALSE;
	}
	return TRUE;
}

/* A path below the index, as the registry writes them */
static gboolean
download_is_valid (const gchar *download)
{
	g_auto(GStrv) parts = NULL;

	if (download == NULL || *download == '\0' || strlen (download) > 500 ||
	    !g_regex_match_simple ("^[A-Za-z0-9_./-]+$", download, 0, 0))
		return FALSE;
	parts = g_strsplit (download, "/", -1);
	for (guint i = 0; parts[i] != NULL; i++) {
		if (*parts[i] == '\0' || g_strcmp0 (parts[i], ".") == 0 || g_strcmp0 (parts[i], "..") == 0)
			return FALSE;
	}
	return TRUE;
}

static gboolean
tier_is_known (const gchar *tier)
{
	return g_strcmp0 (tier, GS_SHELL_EXTENSION_TIER_EGO_MIRROR) == 0 ||
	       g_strcmp0 (tier, GS_SHELL_EXTENSION_TIER_REGISTRY_REVIEWED) == 0;
}

static gchar *
https_or_null (const gchar *url)
{
	if (url == NULL || !g_str_has_prefix (url, "https://") || strlen (url) > 500)
		return NULL;
	return g_strdup (url);
}

/* The newest release whose Shell versions include @shell_major. */
static JsonObject *
pick_release (JsonObject  *extension,
	      const gchar *shell_major)
{
	JsonNode *node = json_object_get_member (extension, "releases");
	JsonObject *best = NULL;
	gint64 best_version = G_MININT64;
	JsonArray *releases;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY (node))
		return NULL;
	releases = json_node_get_array (node);
	for (guint i = 0; i < json_array_get_length (releases); i++) {
		JsonNode *release_node = json_array_get_element (releases, i);
		JsonObject *release;
		JsonNode *shells;
		gboolean compatible = FALSE;
		gint64 version, size;

		if (!JSON_NODE_HOLDS_OBJECT (release_node))
			continue;
		release = json_node_get_object (release_node);
		if (!get_int (release, "version", &version) ||
		    !get_int (release, "size", &size) || size <= 0)
			continue;

		shells = json_object_get_member (release, "shell_versions");
		if (shells == NULL || !JSON_NODE_HOLDS_ARRAY (shells))
			continue;
		for (guint j = 0; j < json_array_get_length (json_node_get_array (shells)); j++) {
			JsonNode *shell = json_array_get_element (json_node_get_array (shells), j);
			if (JSON_NODE_HOLDS_VALUE (shell) &&
			    json_node_get_value_type (shell) == G_TYPE_STRING &&
			    g_strcmp0 (json_node_get_string (shell), shell_major) == 0)
				compatible = TRUE;
		}
		if (compatible && version > best_version) {
			best = release;
			best_version = version;
		}
	}
	return best;
}

/**
 * gs_shell_extension_index_parse:
 * @index: the bytes of a verified index.json
 * @shell_major: the running Shell's major version, e.g. "51"
 * @now: the current time, to refuse an expired index
 * @error: return location for a #GError
 *
 * Lists the extensions with a release for @shell_major. Entries this
 * client does not understand, or whose tier it does not know, are left
 * out rather than shown with a label they may not deserve. So is an
 * approved entry for a uuid the index also mirrors from
 * extensions.gnome.org: one uuid is one extension, and a package served
 * under the name of a reviewed one must not replace it.
 *
 * Returns: (transfer full): the index, or %NULL on error
 */
GsShellExtensionIndex *
gs_shell_extension_index_parse (GBytes       *index,
				const gchar  *shell_major,
				GDateTime    *now,
				GError      **error)
{
	g_autoptr(JsonParser) parser = json_parser_new_immutable ();
	g_autoptr(GsShellExtensionIndex) result = g_new0 (GsShellExtensionIndex, 1);
	g_autoptr(GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
	g_autoptr(GHashTable) mirrored = g_hash_table_new (g_str_hash, g_str_equal);
	JsonNode *root, *extensions_node;
	JsonObject *object;
	JsonArray *extensions;
	const gchar *expires;
	gint64 schema_version;
	gsize len = 0;
	const gchar *data = g_bytes_get_data (index, &len);

	if (!json_parser_load_from_data (parser, data, len, error)) {
		g_prefix_error (error, "Invalid extension repository index: ");
		return NULL;
	}
	root = json_parser_get_root (parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root)) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "Invalid extension repository index");
		return NULL;
	}
	object = json_node_get_object (root);
	if (!get_int (object, "schema_version", &schema_version) || schema_version != 1) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "Unsupported extension repository index");
		return NULL;
	}
	if (!get_int (object, "serial", &result->serial) || result->serial < 0) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension repository index has no serial");
		return NULL;
	}
	expires = get_string (object, "expires_at");
	if (expires != NULL)
		result->expires_at = g_date_time_new_from_iso8601 (expires, NULL);
	if (result->expires_at == NULL || g_date_time_compare (result->expires_at, now) <= 0) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
				     "The extension repository index has expired");
		return NULL;
	}

	extensions_node = json_object_get_member (object, "extensions");
	if (extensions_node == NULL || !JSON_NODE_HOLDS_ARRAY (extensions_node)) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension repository index lists no extensions");
		return NULL;
	}
	extensions = json_node_get_array (extensions_node);
	result->entries = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_shell_extension_entry_free);

	for (guint i = 0; i < json_array_get_length (extensions); i++) {
		JsonNode *node = json_array_get_element (extensions, i);
		const gchar *uuid;

		if (!JSON_NODE_HOLDS_OBJECT (node))
			continue;
		uuid = get_string (json_node_get_object (node), "uuid");
		if (uuid != NULL &&
		    g_strcmp0 (get_string (json_node_get_object (node), "tier"),
			       GS_SHELL_EXTENSION_TIER_EGO_MIRROR) == 0)
			g_hash_table_add (mirrored, (gpointer) uuid);
	}

	for (guint i = 0; i < json_array_get_length (extensions); i++) {
		JsonNode *node = json_array_get_element (extensions, i);
		JsonObject *extension, *release, *origin = NULL;
		JsonNode *origin_node;
		GsShellExtensionEntry *entry;
		const gchar *uuid, *tier;
		gint64 size;
		gchar *newline;

		if (!JSON_NODE_HOLDS_OBJECT (node))
			continue;
		extension = json_node_get_object (node);
		uuid = get_string (extension, "uuid");
		tier = get_string (extension, "tier");
		if (!uuid_is_valid (uuid) || g_hash_table_contains (seen, uuid))
			continue;
		if (!tier_is_known (tier))
			continue;
		if (g_strcmp0 (tier, GS_SHELL_EXTENSION_TIER_REGISTRY_REVIEWED) == 0 &&
		    g_hash_table_contains (mirrored, uuid)) {
			g_debug ("Ignoring the approved entry of %s, which is mirrored from extensions.gnome.org", uuid);
			continue;
		}
		release = pick_release (extension, shell_major);
		if (release == NULL)
			continue;
		/* this client installs approved releases itself */
		if (g_strcmp0 (tier, GS_SHELL_EXTENSION_TIER_REGISTRY_REVIEWED) == 0 &&
		    (!sha256_is_valid (get_string (release, "sha256")) ||
		     !download_is_valid (get_string (release, "download")) ||
		     !get_int (release, "size", &size) || size > GS_SHELL_EXTENSION_MAX_PACKAGE_SIZE))
			continue;
		g_hash_table_add (seen, (gpointer) uuid);

		entry = g_new0 (GsShellExtensionEntry, 1);
		entry->uuid = g_strdup (uuid);
		entry->tier = g_strdup (tier);
		entry->name = clean_text (extension, "name", MAX_SUMMARY);
		if (*entry->name == '\0') {
			g_free (entry->name);
			entry->name = g_strdup (uuid);
		}
		entry->description = clean_text (extension, "description", MAX_TEXT);
		entry->creator = clean_text (extension, "creator", MAX_SUMMARY);
		entry->homepage = https_or_null (get_string (extension, "homepage"));
		origin_node = json_object_get_member (extension, "origin");
		if (origin_node != NULL && JSON_NODE_HOLDS_OBJECT (origin_node))
			origin = json_node_get_object (origin_node);
		entry->link = origin != NULL ? https_or_null (get_string (origin, "link")) : NULL;
		get_int (release, "version", &entry->version);
		get_int (release, "size", &size);
		entry->size = (guint64) size;
		entry->license = clean_text (release, "license", MAX_SUMMARY);
		if (*entry->license == '\0')
			g_clear_pointer (&entry->license, g_free);
		if (sha256_is_valid (get_string (release, "sha256")))
			entry->sha256 = g_strdup (get_string (release, "sha256"));
		if (download_is_valid (get_string (release, "download")))
			entry->download = g_strdup (get_string (release, "download"));

		/* the summary is the description's first line */
		entry->summary = g_strndup (entry->description, MAX_SUMMARY);
		newline = strchr (entry->summary, '\n');
		if (newline != NULL)
			*newline = '\0';
		if (*entry->summary == '\0') {
			g_free (entry->summary);
			entry->summary = g_strdup (entry->name);
		}

		g_ptr_array_add (result->entries, entry);
	}

	return g_steal_pointer (&result);
}

/**
 * gs_shell_extension_index_check_serial:
 * @serials_path: the file keeping the highest serial seen per index URL
 * @url: the index URL
 * @serial: the serial of a verified index from @url
 * @error: return location for a #GError
 *
 * Refuses an index older than one already seen from @url, so a mirror or
 * an attacker cannot roll the catalogue back; records @serial otherwise.
 *
 * Returns: %TRUE if @serial is not lower than the highest seen
 */
gboolean
gs_shell_extension_index_check_serial (const gchar  *serials_path,
				       const gchar  *url,
				       gint64        serial,
				       GError      **error)
{
	g_autoptr(JsonParser) parser = json_parser_new_immutable ();
	g_autoptr(JsonBuilder) builder = json_builder_new ();
	g_autoptr(JsonGenerator) generator = json_generator_new ();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *contents = NULL;
	JsonObject *serials = NULL;
	gint64 seen = -1;

	if (g_file_get_contents (serials_path, &contents, NULL, NULL) &&
	    json_parser_load_from_data (parser, contents, -1, NULL) &&
	    json_parser_get_root (parser) != NULL &&
	    JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
		serials = json_node_get_object (json_parser_get_root (parser));
	if (serials != NULL)
		get_int (serials, url, &seen);

	if (serial < seen) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     "The extension repository index is older than one already seen "
			     "(serial %" G_GINT64_FORMAT " < %" G_GINT64_FORMAT ")", serial, seen);
		return FALSE;
	}
	if (serial == seen)
		return TRUE;

	json_builder_begin_object (builder);
	if (serials != NULL) {
		JsonObjectIter iter;
		const gchar *member;
		JsonNode *node;

		json_object_iter_init (&iter, serials);
		while (json_object_iter_next (&iter, &member, &node)) {
			if (g_strcmp0 (member, url) == 0)
				continue;
			json_builder_set_member_name (builder, member);
			json_builder_add_value (builder, json_node_copy (node));
		}
	}
	json_builder_set_member_name (builder, url);
	json_builder_add_int_value (builder, serial);
	json_builder_end_object (builder);

	root = json_builder_get_root (builder);
	json_generator_set_root (generator, root);
	g_clear_pointer (&contents, g_free);
	contents = json_generator_to_data (generator, NULL);
	if (!g_file_set_contents (serials_path, contents, -1, error)) {
		gs_utils_error_convert_gio (error);
		return FALSE;
	}
	return TRUE;
}
