/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <gnome-software.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs-shell-extension-package.h"

/*
 * Extension packages of the approved tier, which this client installs
 * itself where GNOME Shell cannot: a ZIP file whose size and SHA-256 the
 * signed index lists, with metadata.json at its top.
 *
 * The reader handles what extension packages use, stored and deflated
 * entries in a single-disk archive, and refuses everything else before it
 * writes a byte: absolute paths, `..`, symbolic links and other special
 * files, encryption, ZIP64, duplicate names, and more entries or a larger
 * total size than an extension has any reason for. It extracts into a new
 * directory next to the target and renames it into place, so the target
 * appears complete or not at all.
 */

#define MAX_ENTRIES	4096
#define MAX_TOTAL_SIZE	(128 * 1024 * 1024)
#define MAX_NAME	1024
#define MAX_METADATA	(64 * 1024)

#define SIG_LOCAL	0x04034b50
#define SIG_CENTRAL	0x02014b50
#define SIG_END		0x06054b50

#define METHOD_STORED	0
#define METHOD_DEFLATED	8

/* "version made by" names the host whose file attributes an entry has */
#define HOST_UNIX	3

typedef struct {
	gchar *path;		/* relative, without a trailing slash */
	gboolean is_dir;
	gboolean executable;
	guint16 method;
	guint32 compressed_size;
	guint32 size;
	guint64 data_offset;
} ZipEntry;

static void
zip_entry_free (ZipEntry *entry)
{
	g_free (entry->path);
	g_free (entry);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZipEntry, zip_entry_free)

static guint16
read16 (const guint8 *p)
{
	return (guint16) (p[0] | (p[1] << 8));
}

static guint32
read32 (const guint8 *p)
{
	return (guint32) p[0] | ((guint32) p[1] << 8) | ((guint32) p[2] << 16) | ((guint32) p[3] << 24);
}

/**
 * gs_shell_extension_package_verify:
 * @package: the downloaded package
 * @size: its size as the signed index lists it
 * @sha256: its SHA-256 as the signed index lists it, in lower case hex
 * @error: return location for a #GError
 *
 * Returns: %TRUE if @package is the one the index lists
 */
gboolean
gs_shell_extension_package_verify (GBytes       *package,
				   guint64       size,
				   const gchar  *sha256,
				   GError      **error)
{
	g_autofree gchar *checksum = NULL;

	if (g_bytes_get_size (package) != size) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     "The extension package has %" G_GSIZE_FORMAT " bytes, "
			     "not the %" G_GUINT64_FORMAT " the repository index lists",
			     g_bytes_get_size (package), size);
		return FALSE;
	}
	checksum = g_compute_checksum_for_bytes (G_CHECKSUM_SHA256, package);
	if (g_strcmp0 (checksum, sha256) != 0) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
				     "The extension package does not match the repository index");
		return FALSE;
	}
	return TRUE;
}

/* A relative path of plain components, as an entry name of @len bytes */
static gchar *
safe_path (const gchar *name,
	   gsize        len,
	   gboolean    *is_dir)
{
	g_autofree gchar *path = NULL;
	g_auto(GStrv) parts = NULL;

	if (len == 0 || len > MAX_NAME || !g_utf8_validate_len (name, len, NULL))
		return NULL;
	for (gsize i = 0; i < len; i++) {
		if ((guchar) name[i] < 0x20 || name[i] == 0x7f || name[i] == '\\')
			return NULL;
	}
	path = g_strndup (name, len);
	if (path[0] == '/')
		return NULL;
	*is_dir = path[len - 1] == '/';
	if (*is_dir)
		path[len - 1] = '\0';

	parts = g_strsplit (path, "/", -1);
	for (guint i = 0; parts[i] != NULL; i++) {
		if (*parts[i] == '\0' || g_strcmp0 (parts[i], ".") == 0 || g_strcmp0 (parts[i], "..") == 0)
			return NULL;
	}
	return g_steal_pointer (&path);
}

static GPtrArray *
read_entries (GBytes  *package,
	      GError **error)
{
	gsize len = 0;
	const guint8 *data = g_bytes_get_data (package, &len);
	g_autoptr(GPtrArray) entries = g_ptr_array_new_with_free_func ((GDestroyNotify) zip_entry_free);
	g_autoptr(GHashTable) names = g_hash_table_new (g_str_hash, g_str_equal);
	guint64 end_offset = G_MAXUINT64, cd_offset, cd_end, p, total = 0;
	guint n_entries;

	/* the end of central directory record, before a comment of up to 64 KiB */
	if (len >= 22) {
		guint64 lowest = len > 22 + G_MAXUINT16 ? len - 22 - G_MAXUINT16 : 0;
		for (guint64 i = len - 22; ; i--) {
			if (read32 (data + i) == SIG_END && i + 22 + read16 (data + i + 20) == len) {
				end_offset = i;
				break;
			}
			if (i == lowest)
				break;
		}
	}
	if (end_offset == G_MAXUINT64) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package is not a ZIP file");
		return NULL;
	}

	n_entries = read16 (data + end_offset + 10);
	cd_offset = read32 (data + end_offset + 16);
	cd_end = cd_offset + read32 (data + end_offset + 12);
	if (read16 (data + end_offset + 4) != 0 || read16 (data + end_offset + 6) != 0 ||
	    read16 (data + end_offset + 8) != n_entries ||
	    n_entries == G_MAXUINT16 || cd_offset == G_MAXUINT32 || cd_end > end_offset) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package is a multi-disk or ZIP64 archive");
		return NULL;
	}
	if (n_entries > MAX_ENTRIES) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     "The extension package has more than %u files", (guint) MAX_ENTRIES);
		return NULL;
	}

	p = cd_offset;
	for (guint i = 0; i < n_entries; i++) {
		g_autoptr(ZipEntry) entry = NULL;
		guint16 made_by, flags, name_len, extra_len, comment_len;
		guint32 attributes, local;
		guint64 local_name_len, local_extra_len;
		gboolean is_dir = FALSE;
		gchar *path;

		if (cd_end - p < 46 || read32 (data + p) != SIG_CENTRAL) {
			g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
					     "The extension package has a broken central directory");
			return NULL;
		}
		made_by = read16 (data + p + 4);
		flags = read16 (data + p + 8);
		name_len = read16 (data + p + 28);
		extra_len = read16 (data + p + 30);
		comment_len = read16 (data + p + 32);
		attributes = read32 (data + p + 38);
		local = read32 (data + p + 42);
		if (cd_end - p < 46 + (guint64) name_len + extra_len + comment_len) {
			g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
					     "The extension package has a broken central directory");
			return NULL;
		}

		path = safe_path ((const gchar *) data + p + 46, name_len, &is_dir);
		if (path == NULL) {
			g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
					     "The extension package has a file outside its directory");
			return NULL;
		}
		entry = g_new0 (ZipEntry, 1);
		entry->path = path;
		entry->is_dir = is_dir;
		entry->method = read16 (data + p + 10);
		entry->compressed_size = read32 (data + p + 20);
		entry->size = read32 (data + p + 24);

		if ((flags & 0x1) != 0 ||
		    (entry->method != METHOD_STORED && entry->method != METHOD_DEFLATED)) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package stores %s encrypted or compressed in an unknown way",
				     entry->path);
			return NULL;
		}
		if ((made_by >> 8) == HOST_UNIX) {
			guint32 mode = attributes >> 16;
			guint32 type = mode & S_IFMT;

			if ((type != 0 && type != S_IFREG && type != S_IFDIR) ||
			    (type == S_IFDIR && !is_dir) || (type == S_IFREG && is_dir)) {
				g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
					     "The extension package has a link or special file, %s",
					     entry->path);
				return NULL;
			}
			entry->executable = (mode & S_IXUSR) != 0;
		}
		if ((is_dir && entry->size != 0) ||
		    (entry->method == METHOD_STORED && entry->compressed_size != entry->size)) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package has a broken entry, %s", entry->path);
			return NULL;
		}
		total += entry->size;
		if (total > MAX_TOTAL_SIZE) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
				     "The extension package unpacks to more than %u MiB",
				     (guint) (MAX_TOTAL_SIZE / 1024 / 1024));
			return NULL;
		}

		/* the data follows the local header, whose name and extra
		 * field may differ in length from the central directory's */
		if (local >= len || len - local < 30 || read32 (data + local) != SIG_LOCAL) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package has a broken entry, %s", entry->path);
			return NULL;
		}
		local_name_len = read16 (data + local + 26);
		local_extra_len = read16 (data + local + 28);
		entry->data_offset = (guint64) local + 30 + local_name_len + local_extra_len;
		if (entry->data_offset > len || len - entry->data_offset < entry->compressed_size) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package has a broken entry, %s", entry->path);
			return NULL;
		}

		if (!g_hash_table_add (names, entry->path)) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
				     "The extension package has %s twice", entry->path);
			return NULL;
		}
		g_ptr_array_add (entries, g_steal_pointer (&entry));
		p += 46 + (guint64) name_len + extra_len + comment_len;
	}

	return g_steal_pointer (&entries);
}

/* The contents of @entry, exactly as large as the central directory says */
static GBytes *
read_contents (GBytes    *package,
	       ZipEntry  *entry,
	       GError   **error)
{
	const guint8 *data = g_bytes_get_data (package, NULL);
	const guint8 *in = data + entry->data_offset;
	g_autoptr(GConverter) converter = NULL;
	g_autofree guint8 *out = NULL;
	gsize in_pos = 0, out_pos = 0;

	if (entry->method == METHOD_STORED)
		return g_bytes_new_from_bytes (package, entry->data_offset, entry->size);

	/* one byte more than declared, to notice an entry that is larger */
	out = g_malloc ((gsize) entry->size + 1);
	converter = G_CONVERTER (g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_RAW));
	for (;;) {
		gsize bytes_read = 0, bytes_written = 0;
		g_autoptr(GError) local_error = NULL;
		GConverterResult result;

		result = g_converter_convert (converter, in + in_pos, entry->compressed_size - in_pos,
					      out + out_pos, (gsize) entry->size + 1 - out_pos,
					      G_CONVERTER_INPUT_AT_END,
					      &bytes_read, &bytes_written, &local_error);
		if (result == G_CONVERTER_ERROR ||
		    (result != G_CONVERTER_FINISHED && bytes_read == 0 && bytes_written == 0)) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package has a broken entry, %s: %s", entry->path,
				     local_error != NULL ? local_error->message : "no progress");
			return NULL;
		}
		in_pos += bytes_read;
		out_pos += bytes_written;
		if (out_pos > entry->size)
			break;
		if (result == G_CONVERTER_FINISHED)
			break;
	}
	if (out_pos != entry->size) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
			     "The extension package has a broken entry, %s", entry->path);
		return NULL;
	}
	return g_bytes_new_take (g_steal_pointer (&out), out_pos);
}

static gboolean
check_metadata (GBytes       *metadata,
		const gchar  *uuid,
		const gchar  *shell_major,
		GError      **error)
{
	g_autoptr(JsonParser) parser = json_parser_new_immutable ();
	JsonNode *root, *node;
	JsonObject *object;
	gsize len = 0;
	const gchar *data = g_bytes_get_data (metadata, &len);

	if (len > MAX_METADATA || !json_parser_load_from_data (parser, data, len, NULL) ||
	    (root = json_parser_get_root (parser)) == NULL || !JSON_NODE_HOLDS_OBJECT (root)) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package has an invalid metadata.json");
		return FALSE;
	}
	object = json_node_get_object (root);

	node = json_object_get_member (object, "uuid");
	if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
	    json_node_get_value_type (node) != G_TYPE_STRING ||
	    g_strcmp0 (json_node_get_string (node), uuid) != 0) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY,
			     "The extension package is not the one of %s", uuid);
		return FALSE;
	}

	node = json_object_get_member (object, "shell-version");
	if (node != NULL && JSON_NODE_HOLDS_ARRAY (node)) {
		JsonArray *versions = json_node_get_array (node);

		for (guint i = 0; i < json_array_get_length (versions); i++) {
			JsonNode *version = json_array_get_element (versions, i);
			const gchar *text;

			if (!JSON_NODE_HOLDS_VALUE (version) ||
			    json_node_get_value_type (version) != G_TYPE_STRING)
				continue;
			text = json_node_get_string (version);
			if (strncmp (text, shell_major, strcspn (text, ".")) == 0 &&
			    strlen (shell_major) == strcspn (text, "."))
				return TRUE;
		}
	}
	g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED,
		     "The extension package of %s does not support GNOME Shell %s",
		     uuid, shell_major);
	return FALSE;
}

static gboolean
write_file (const gchar  *path,
	    GBytes       *contents,
	    gboolean      executable,
	    GError      **error)
{
	gsize len = 0;
	const guint8 *data = g_bytes_get_data (contents, &len);
	gint fd;

	fd = g_open (path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		     executable ? 0755 : 0644);
	if (fd < 0)
		goto fail;
	while (len > 0) {
		gssize written = write (fd, data, len);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0) {
			gint saved_errno = errno;
			g_close (fd, NULL);
			errno = saved_errno;
			goto fail;
		}
		data += written;
		len -= (gsize) written;
	}
	if (!g_close (fd, NULL))
		goto fail;
	return TRUE;

fail:
	g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED,
		     "Failed to write %s: %s", path, g_strerror (errno));
	return FALSE;
}

/**
 * gs_shell_extension_package_remove_dir:
 * @path: a directory or file
 * @error: return location for a #GError
 *
 * Removes @path and everything below it, without following symbolic links.
 *
 * Returns: %TRUE if @path is gone
 */
gboolean
gs_shell_extension_package_remove_dir (const gchar  *path,
				       GError      **error)
{
	GStatBuf st;

	if (g_lstat (path, &st) != 0) {
		if (errno == ENOENT)
			return TRUE;
		goto fail;
	}
	if (S_ISDIR (st.st_mode)) {
		g_autoptr(GDir) dir = g_dir_open (path, 0, NULL);
		const gchar *name;

		if (dir == NULL)
			goto fail;
		while ((name = g_dir_read_name (dir)) != NULL) {
			g_autofree gchar *child = g_build_filename (path, name, NULL);
			if (!gs_shell_extension_package_remove_dir (child, error))
				return FALSE;
		}
	}
	if (g_remove (path) != 0)
		goto fail;
	return TRUE;

fail:
	g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED,
		     "Failed to remove %s: %s", path, g_strerror (errno));
	return FALSE;
}

static gboolean
extract_entries (GBytes       *package,
		 GPtrArray    *entries,
		 const gchar  *dir,
		 GError      **error)
{
	for (guint i = 0; i < entries->len; i++) {
		ZipEntry *entry = g_ptr_array_index (entries, i);
		g_autofree gchar *path = g_build_filename (dir, entry->path, NULL);
		g_autofree gchar *parent = g_path_get_dirname (path);
		g_autoptr(GBytes) contents = NULL;

		/* every name is a plain relative path, and the new directory
		 * holds no links, so nothing is written outside it */
		if (g_mkdir_with_parents (entry->is_dir ? path : parent, 0755) != 0) {
			g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED,
				     "Failed to create a directory for %s: %s",
				     entry->path, g_strerror (errno));
			return FALSE;
		}
		if (entry->is_dir)
			continue;
		contents = read_contents (package, entry, error);
		if (contents == NULL || !write_file (path, contents, entry->executable, error))
			return FALSE;
	}
	return TRUE;
}

/**
 * gs_shell_extension_package_extract:
 * @package: a verified package
 * @uuid: the extension the package must be of
 * @shell_major: the running Shell's major version, which the package must support
 * @target_dir: the directory to create, which must not exist
 * @error: return location for a #GError
 *
 * Checks @package as a whole and extracts it into @target_dir: into a new
 * directory beside it first, which is renamed once complete.
 *
 * Returns: %TRUE if @target_dir now holds the extension
 */
gboolean
gs_shell_extension_package_extract (GBytes       *package,
				    const gchar  *uuid,
				    const gchar  *shell_major,
				    const gchar  *target_dir,
				    GError      **error)
{
	g_autoptr(GPtrArray) entries = read_entries (package, error);
	g_autoptr(GBytes) metadata = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *tmp_dir = NULL;
	ZipEntry *metadata_entry = NULL;

	if (entries == NULL)
		return FALSE;
	for (guint i = 0; i < entries->len && metadata_entry == NULL; i++) {
		ZipEntry *entry = g_ptr_array_index (entries, i);
		if (!entry->is_dir && g_strcmp0 (entry->path, "metadata.json") == 0)
			metadata_entry = entry;
	}
	if (metadata_entry == NULL || metadata_entry->size > MAX_METADATA) {
		g_set_error_literal (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT,
				     "The extension package has no metadata.json at its top");
		return FALSE;
	}
	metadata = read_contents (package, metadata_entry, error);
	if (metadata == NULL || !check_metadata (metadata, uuid, shell_major, error))
		return FALSE;

	parent = g_path_get_dirname (target_dir);
	name = g_path_get_basename (target_dir);
	if (g_mkdir_with_parents (parent, 0755) != 0) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED,
			     "Failed to create %s: %s", parent, g_strerror (errno));
		return FALSE;
	}
	tmp_dir = g_strdup_printf ("%s/.%s-XXXXXX", parent, name);
	if (g_mkdtemp_full (tmp_dir, 0700) == NULL) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED,
			     "Failed to create a directory in %s: %s", parent, g_strerror (errno));
		return FALSE;
	}

	if (!extract_entries (package, entries, tmp_dir, error))
		goto fail;
	if (g_chmod (tmp_dir, 0755) != 0 || g_rename (tmp_dir, target_dir) != 0) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED,
			     "Failed to create %s: %s", target_dir, g_strerror (errno));
		goto fail;
	}
	return TRUE;

fail:
	gs_shell_extension_package_remove_dir (tmp_dir, NULL);
	return FALSE;
}
