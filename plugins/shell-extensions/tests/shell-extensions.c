/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <sys/stat.h>

#include "gnome-software-private.h"

#include "gs-shell-extension-index.h"
#include "gs-shell-extension-package.h"
#include "gs-shell-extensions-iface.h"
#include "gs-test.h"

#include <libglib-testing/dbus-queue.h>

/* A throwaway Ed25519 key, made with OpenSSL for this run */
static gchar *tmp_dir;
static gchar *key_path;
static gchar *public_key;

static gboolean
run_openssl (const gchar * const *args)
{
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new ();
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *err = NULL;
	gint status = 0;

	g_strv_builder_add (builder, "openssl");
	g_strv_builder_addv (builder, (const gchar **) args);
	argv = g_strv_builder_end (builder);
	if (!g_spawn_sync (NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL,
			   NULL, NULL, NULL, &err, &status, NULL))
		return FALSE;
	if (!g_spawn_check_wait_status (status, NULL)) {
		g_test_message ("openssl failed: %s", err);
		return FALSE;
	}
	return TRUE;
}

static gboolean
make_key (const gchar  *path,
	  gchar       **public_key_out)
{
	g_autofree gchar *der_path = g_strconcat (path, ".der", NULL);
	g_autofree gchar *der = NULL;
	gsize der_len = 0;
	const gchar *genpkey[] = { "genpkey", "-algorithm", "ed25519", "-out", path, NULL };
	const gchar *pubout[] = { "pkey", "-in", path, "-pubout", "-outform", "DER", "-out", der_path, NULL };

	if (!run_openssl (genpkey) || !run_openssl (pubout) ||
	    !g_file_get_contents (der_path, &der, &der_len, NULL) || der_len != 44)
		return FALSE;
	/* the raw key is the last 32 bytes of the SubjectPublicKeyInfo */
	*public_key_out = g_base64_encode ((const guchar *) der + 12, 32);
	return TRUE;
}

static gchar *
sign (const gchar *data)
{
	g_autofree gchar *in = g_build_filename (tmp_dir, "message", NULL);
	g_autofree gchar *out = g_build_filename (tmp_dir, "message.sig", NULL);
	g_autofree gchar *sig = NULL;
	gsize sig_len = 0;
	const gchar *args[] = { "pkeyutl", "-sign", "-rawin", "-inkey", key_path, "-in", in, "-out", out, NULL };

	g_assert_true (g_file_set_contents (in, data, -1, NULL));
	g_assert_true (run_openssl (args));
	g_assert_true (g_file_get_contents (out, &sig, &sig_len, NULL));
	g_assert_cmpuint (sig_len, ==, 64);
	return g_base64_encode ((const guchar *) sig, sig_len);
}

static gchar *
make_index (gint64       serial,
	    const gchar *expires_at)
{
	return g_strdup_printf (
		"{\"schema_version\": 1, \"serial\": %" G_GINT64_FORMAT ", \"expires_at\": \"%s\",\n"
		" \"minimum_shell_version\": 50, \"extensions\": [\n"
		"  {\"uuid\": \"a@x\", \"name\": \"Alpha\", \"description\": \"Does alpha things\\nAnd \\u0007more\",\n"
		"   \"creator\": \"someone\", \"homepage\": \"https://gitlab.com/a\", \"tier\": \"ego-mirror\",\n"
		"   \"origin\": {\"site\": \"https://extensions.gnome.org\", \"extension_id\": 1,\n"
		"              \"link\": \"https://extensions.gnome.org/extension/1/a/\"},\n"
		"   \"releases\": [\n"
		"    {\"version\": 3, \"shell_versions\": [\"50\"], \"sha256\": \"00\", \"size\": 100, \"download\": \"downloads/3.zip\", \"license\": \"MIT\"},\n"
		"    {\"version\": 4, \"shell_versions\": [\"50\", \"51\"], \"sha256\": \"00\", \"size\": 200, \"download\": \"downloads/4.zip\", \"license\": \"MIT\"}]},\n"
		"  {\"uuid\": \"b@x\", \"name\": \"Beta\", \"description\": \"\", \"tier\": \"ego-mirror\",\n"
		"   \"releases\": [{\"version\": 1, \"shell_versions\": [\"50\"], \"size\": 5}]},\n"
		"  {\"uuid\": \"c@x\", \"name\": \"Gamma\", \"description\": \"\", \"tier\": \"experimental\",\n"
		"   \"releases\": [{\"version\": 1, \"shell_versions\": [\"51\"], \"size\": 5}]},\n"
		"  {\"uuid\": \"not a uuid\", \"name\": \"Delta\", \"tier\": \"ego-mirror\",\n"
		"   \"releases\": [{\"version\": 1, \"shell_versions\": [\"51\"], \"size\": 5}]},\n"
		"  {\"uuid\": \"a@x\", \"name\": \"Alpha again\", \"tier\": \"ego-mirror\",\n"
		"   \"releases\": [{\"version\": 9, \"shell_versions\": [\"51\"], \"size\": 5}]}]}\n",
		serial, expires_at);
}

static gchar *
iso_in_days (gint days)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_utc ();
	g_autoptr(GDateTime) then = g_date_time_add_days (now, days);
	return g_date_time_format (then, "%Y-%m-%dT%H:%M:%SZ");
}

/* Extension packages: a ZIP writer for the fixtures, which can also
 * write what a hostile package would */

typedef struct {
	const gchar *name;
	const gchar *contents;	/* (nullable) for a directory */
	guint32 mode;		/* Unix mode, with its file type */
	gboolean deflate;
} ZipFile;

static guint32
crc32 (const guint8 *data,
       gsize         len)
{
	guint32 crc = 0xffffffff;

	for (gsize i = 0; i < len; i++) {
		crc ^= data[i];
		for (guint k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
	}
	return ~crc;
}

static void
put16 (GByteArray *out,
       guint16     value)
{
	guint8 b[] = { value & 0xff, value >> 8 };
	g_byte_array_append (out, b, sizeof (b));
}

static void
put32 (GByteArray *out,
       guint32     value)
{
	put16 (out, value & 0xffff);
	put16 (out, value >> 16);
}

static GBytes *
deflate_raw (const gchar *contents)
{
	g_autoptr(GConverter) compressor = G_CONVERTER (g_zlib_compressor_new (G_ZLIB_COMPRESSOR_FORMAT_RAW, 9));
	g_autoptr(GOutputStream) memory = g_memory_output_stream_new_resizable ();
	g_autoptr(GOutputStream) out = g_converter_output_stream_new (memory, compressor);

	g_assert_true (g_output_stream_write_all (out, contents, strlen (contents), NULL, NULL, NULL));
	g_assert_true (g_output_stream_close (out, NULL, NULL));
	return g_memory_output_stream_steal_as_bytes (G_MEMORY_OUTPUT_STREAM (memory));
}

static GBytes *
make_zip (const ZipFile *files)
{
	g_autoptr(GByteArray) out = g_byte_array_new ();
	g_autoptr(GByteArray) central = g_byte_array_new ();
	guint n = 0;
	guint32 central_offset;

	for (; files[n].name != NULL; n++) {
		const ZipFile *file = &files[n];
		const gchar *contents = file->contents != NULL ? file->contents : "";
		g_autoptr(GBytes) data = file->deflate ? deflate_raw (contents)
						       : g_bytes_new_static (contents, strlen (contents));
		guint32 crc = crc32 ((const guint8 *) contents, strlen (contents));
		guint32 offset = out->len;
		guint16 method = file->deflate ? 8 : 0;

		put32 (out, 0x04034b50);
		put16 (out, 20);
		put16 (out, 0);
		put16 (out, method);
		put16 (out, 0);
		put16 (out, 0x21);
		put32 (out, crc);
		put32 (out, g_bytes_get_size (data));
		put32 (out, strlen (contents));
		put16 (out, strlen (file->name));
		put16 (out, 0);
		g_byte_array_append (out, (const guint8 *) file->name, strlen (file->name));
		g_byte_array_append (out, g_bytes_get_data (data, NULL), g_bytes_get_size (data));

		put32 (central, 0x02014b50);
		put16 (central, (3 << 8) | 20);
		put16 (central, 20);
		put16 (central, 0);
		put16 (central, method);
		put16 (central, 0);
		put16 (central, 0x21);
		put32 (central, crc);
		put32 (central, g_bytes_get_size (data));
		put32 (central, strlen (contents));
		put16 (central, strlen (file->name));
		put16 (central, 0);
		put16 (central, 0);
		put16 (central, 0);
		put16 (central, 0);
		put32 (central, file->mode << 16);
		put32 (central, offset);
		g_byte_array_append (central, (const guint8 *) file->name, strlen (file->name));
	}

	central_offset = out->len;
	g_byte_array_append (out, central->data, central->len);
	put32 (out, 0x06054b50);
	put16 (out, 0);
	put16 (out, 0);
	put16 (out, n);
	put16 (out, n);
	put32 (out, central->len);
	put32 (out, central_offset);
	put16 (out, 0);
	return g_byte_array_free_to_bytes (g_steal_pointer (&out));
}

#define FILE_MODE (S_IFREG | 0644)
#define EXEC_MODE (S_IFREG | 0755)
#define DIR_MODE (S_IFDIR | 0755)

static GBytes *
make_package (const gchar *uuid,
	      gint64       version,
	      const gchar *shell_version)
{
	g_autofree gchar *metadata = g_strdup_printf ("{\"uuid\": \"%s\", \"name\": \"Own\", "
						      "\"shell-version\": [\"%s\"], \"version\": %" G_GINT64_FORMAT "}",
						      uuid, shell_version, version);
	const ZipFile files[] = {
		{ "metadata.json", metadata, FILE_MODE, FALSE },
		{ "extension.js", "export default class Own {}\n// padding padding padding padding\n", FILE_MODE, TRUE },
		{ "bin/", NULL, DIR_MODE, FALSE },
		{ "bin/helper", "#!/bin/sh\n", EXEC_MODE, FALSE },
		{ NULL }
	};
	return make_zip (files);
}

/* The catalogue module */

static void
index_verify_func (void)
{
	g_autofree gchar *expires = iso_in_days (14);
	g_autofree gchar *index = make_index (10, expires);
	g_autofree gchar *sig = sign (index);
	g_autofree gchar *other_key = g_base64_encode ((const guchar *) "0123456789abcdef0123456789abcdef", 32);
	g_autoptr(GBytes) index_bytes = g_bytes_new_static (index, strlen (index));
	g_autoptr(GBytes) sig_bytes = g_bytes_new (sig, strlen (sig));
	g_autoptr(GBytes) tampered = NULL;
	g_autoptr(GBytes) bad_sig = g_bytes_new_static ("not!base64", 10);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tampered_text = g_strdup (index);

	g_assert_true (gs_shell_extension_index_verify (index_bytes, sig_bytes, public_key, &error));
	g_assert_no_error (error);

	*strstr (tampered_text, "Alpha") = 'B';
	tampered = g_bytes_new_static (tampered_text, strlen (tampered_text));
	g_assert_false (gs_shell_extension_index_verify (tampered, sig_bytes, public_key, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
	g_clear_error (&error);

	g_assert_false (gs_shell_extension_index_verify (index_bytes, sig_bytes, other_key, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
	g_clear_error (&error);

	g_assert_false (gs_shell_extension_index_verify (index_bytes, bad_sig, public_key, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT);
	g_clear_error (&error);

	g_assert_false (gs_shell_extension_index_verify (index_bytes, sig_bytes, "", &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT);
}

static void
index_parse_func (void)
{
	g_autofree gchar *expires = iso_in_days (14);
	g_autofree gchar *expired = iso_in_days (-1);
	g_autofree gchar *text = make_index (10, expires);
	g_autofree gchar *old_text = make_index (10, expired);
	g_autoptr(GBytes) bytes = g_bytes_new_static (text, strlen (text));
	g_autoptr(GBytes) old_bytes = g_bytes_new_static (old_text, strlen (old_text));
	g_autoptr(GBytes) future = g_bytes_new_static ("{\"schema_version\": 2}", 21);
	g_autoptr(GDateTime) now = g_date_time_new_now_utc ();
	g_autoptr(GsShellExtensionIndex) index = NULL;
	g_autoptr(GsShellExtensionIndex) index_50 = NULL;
	g_autoptr(GError) error = NULL;
	GsShellExtensionEntry *entry;

	/* Shell 51: only a@x has a release; the unknown tier, the invalid
	 * uuid and the duplicate are left out */
	index = gs_shell_extension_index_parse (bytes, "51", now, &error);
	g_assert_no_error (error);
	g_assert_cmpint (index->serial, ==, 10);
	g_assert_cmpuint (index->entries->len, ==, 1);
	entry = g_ptr_array_index (index->entries, 0);
	g_assert_cmpstr (entry->uuid, ==, "a@x");
	g_assert_cmpstr (entry->name, ==, "Alpha");
	g_assert_cmpstr (entry->summary, ==, "Does alpha things");
	g_assert_cmpstr (entry->description, ==, "Does alpha things\nAnd more");
	g_assert_cmpstr (entry->homepage, ==, "https://gitlab.com/a");
	g_assert_cmpstr (entry->link, ==, "https://extensions.gnome.org/extension/1/a/");
	g_assert_cmpstr (entry->tier, ==, GS_SHELL_EXTENSION_TIER_EGO_MIRROR);
	g_assert_cmpint (entry->version, ==, 4);
	g_assert_cmpuint (entry->size, ==, 200);
	g_assert_cmpstr (entry->license, ==, "MIT");

	/* Shell 50 sees the newest release for it, and Beta, whose
	 * empty description falls back to the name */
	index_50 = gs_shell_extension_index_parse (bytes, "50", now, &error);
	g_assert_no_error (error);
	g_assert_cmpuint (index_50->entries->len, ==, 2);
	entry = g_ptr_array_index (index_50->entries, 0);
	g_assert_cmpint (entry->version, ==, 4);
	entry = g_ptr_array_index (index_50->entries, 1);
	g_assert_cmpstr (entry->uuid, ==, "b@x");
	g_assert_cmpstr (entry->summary, ==, "Beta");
	g_assert_null (entry->license);

	g_assert_null (gs_shell_extension_index_parse (old_bytes, "51", now, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
	g_clear_error (&error);

	g_assert_null (gs_shell_extension_index_parse (future, "51", now, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_INVALID_FORMAT);
}

static void
index_tiers_func (void)
{
	const gchar *sha = "2bcf218871d48de4f63a76fd7b86adb0cf4d2af6dc25c27457639a9f133181b2";
	g_autofree gchar *expires = iso_in_days (14);
	g_autofree gchar *text = g_strdup_printf (
		"{\"schema_version\": 1, \"serial\": 1, \"expires_at\": \"%s\", \"extensions\": [\n"
		"  {\"uuid\": \"m@x\", \"name\": \"Imposter\", \"tier\": \"registry-reviewed\",\n"
		"   \"releases\": [{\"version\": 9, \"shell_versions\": [\"51\"], \"size\": 5, \"sha256\": \"%s\", \"download\": \"downloads/m.zip\"}]},\n"
		"  {\"uuid\": \"m@x\", \"name\": \"Mirrored\", \"tier\": \"ego-mirror\",\n"
		"   \"releases\": [{\"version\": 1, \"shell_versions\": [\"51\"], \"size\": 5}]},\n"
		"  {\"uuid\": \"own@x\", \"name\": \"Own\", \"tier\": \"registry-reviewed\",\n"
		"   \"releases\": [{\"version\": 2, \"shell_versions\": [\"51\"], \"size\": 5, \"sha256\": \"%s\", \"download\": \"downloads/own.zip\"}]},\n"
		"  {\"uuid\": \"nopkg@x\", \"name\": \"No package\", \"tier\": \"registry-reviewed\",\n"
		"   \"releases\": [{\"version\": 2, \"shell_versions\": [\"51\"], \"size\": 5}]},\n"
		"  {\"uuid\": \"up@x\", \"name\": \"Elsewhere\", \"tier\": \"registry-reviewed\",\n"
		"   \"releases\": [{\"version\": 2, \"shell_versions\": [\"51\"], \"size\": 5, \"sha256\": \"%s\", \"download\": \"../up.zip\"}]}]}\n",
		expires, sha, sha, sha);
	g_autoptr(GBytes) bytes = g_bytes_new_static (text, strlen (text));
	g_autoptr(GDateTime) now = g_date_time_new_now_utc ();
	g_autoptr(GsShellExtensionIndex) index = NULL;
	g_autoptr(GError) error = NULL;
	GsShellExtensionEntry *entry;

	/* the approved entry of a mirrored uuid is left out, wherever it is
	 * listed, as are approved entries without a package below the index */
	index = gs_shell_extension_index_parse (bytes, "51", now, &error);
	g_assert_no_error (error);
	g_assert_cmpuint (index->entries->len, ==, 2);
	entry = g_ptr_array_index (index->entries, 0);
	g_assert_cmpstr (entry->uuid, ==, "m@x");
	g_assert_cmpstr (entry->name, ==, "Mirrored");
	g_assert_cmpstr (entry->tier, ==, GS_SHELL_EXTENSION_TIER_EGO_MIRROR);
	entry = g_ptr_array_index (index->entries, 1);
	g_assert_cmpstr (entry->uuid, ==, "own@x");
	g_assert_cmpstr (entry->tier, ==, GS_SHELL_EXTENSION_TIER_REGISTRY_REVIEWED);
	g_assert_cmpstr (entry->download, ==, "downloads/own.zip");
	g_assert_cmpstr (entry->sha256, ==, sha);

	/* repository URLs and keys */
	g_assert_true (gs_shell_extension_repository_url_is_valid ("https://example.org/index.json"));
	g_assert_true (gs_shell_extension_repository_url_is_valid ("http://127.0.0.1:8080/index.json"));
	g_assert_false (gs_shell_extension_repository_url_is_valid ("http://example.org/index.json"));
	g_assert_false (gs_shell_extension_repository_url_is_valid ("file:///index.json"));
	g_assert_false (gs_shell_extension_repository_url_is_valid ("index.json"));
	g_assert_true (gs_shell_extension_key_is_valid ("37rwPeZLAvu/3PO70cbnr6trHwutr7SetPnOkCNm5/g="));
	g_assert_false (gs_shell_extension_key_is_valid ("bm90IGEga2V5"));
	g_assert_false (gs_shell_extension_key_is_valid (""));
}

static void
index_serial_func (void)
{
	g_autofree gchar *path = g_build_filename (tmp_dir, "serials.json", NULL);
	const gchar *url = "https://example.org/index.json";
	const gchar *other = "https://example.com/index.json";
	g_autoptr(GError) error = NULL;

	g_assert_true (gs_shell_extension_index_check_serial (path, url, 5, &error));
	g_assert_no_error (error);
	g_assert_true (gs_shell_extension_index_check_serial (path, url, 5, &error));
	g_assert_true (gs_shell_extension_index_check_serial (path, other, 1, &error));
	g_assert_no_error (error);

	/* a rollback is refused, for that URL only */
	g_assert_false (gs_shell_extension_index_check_serial (path, url, 4, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
	g_clear_error (&error);

	g_assert_true (gs_shell_extension_index_check_serial (path, url, 6, &error));
	g_assert_no_error (error);
	g_assert_false (gs_shell_extension_index_check_serial (path, other, 0, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
}

static gboolean
extract_fails (GBytes      *package,
	       const gchar *uuid,
	       const gchar *target,
	       gint         code)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *parent = g_path_get_dirname (target);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	gboolean ret = gs_shell_extension_package_extract (package, uuid, "51", target, &error);

	g_assert_false (ret);
	g_assert_error (error, GS_PLUGIN_ERROR, code);
	g_test_message ("Refused as expected: %s", error->message);
	g_assert_false (g_file_test (target, G_FILE_TEST_EXISTS));
	/* and nothing is left beside the target */
	dir = g_dir_open (parent, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
		g_assert_false (g_str_has_prefix (name, "."));
	return TRUE;
}

static void
package_func (void)
{
	g_autofree gchar *root = g_build_filename (tmp_dir, "package", NULL);
	g_autofree gchar *target = g_build_filename (root, "extensions", "own@x", NULL);
	g_autofree gchar *helper = g_build_filename (target, "bin", "helper", NULL);
	g_autofree gchar *script = g_build_filename (target, "extension.js", NULL);
	g_autofree gchar *outside = g_build_filename (root, "extensions", "evil.js", NULL);
	g_autofree gchar *contents = NULL;
	g_autoptr(GBytes) package = make_package ("own@x", 2, "51");
	g_autofree gchar *sha256 = g_compute_checksum_for_bytes (G_CHECKSUM_SHA256, package);
	g_autoptr(GError) error = NULL;
	GStatBuf st;
	const ZipFile traversal[] = {
		{ "metadata.json", "{\"uuid\": \"own@x\", \"shell-version\": [\"51\"]}", FILE_MODE, FALSE },
		{ "../evil.js", "boo", FILE_MODE, FALSE },
		{ NULL }
	};
	const ZipFile absolute[] = {
		{ "metadata.json", "{\"uuid\": \"own@x\", \"shell-version\": [\"51\"]}", FILE_MODE, FALSE },
		{ "/tmp/evil.js", "boo", FILE_MODE, FALSE },
		{ NULL }
	};
	const ZipFile symlink[] = {
		{ "metadata.json", "{\"uuid\": \"own@x\", \"shell-version\": [\"51\"]}", FILE_MODE, FALSE },
		{ "link", "/etc/passwd", S_IFLNK | 0777, FALSE },
		{ NULL }
	};
	const ZipFile twice[] = {
		{ "metadata.json", "{\"uuid\": \"own@x\", \"shell-version\": [\"51\"]}", FILE_MODE, FALSE },
		{ "a.js", "1", FILE_MODE, FALSE },
		{ "a.js", "2", FILE_MODE, FALSE },
		{ NULL }
	};
	const ZipFile nested[] = {
		{ "own@x/metadata.json", "{\"uuid\": \"own@x\", \"shell-version\": [\"51\"]}", FILE_MODE, FALSE },
		{ NULL }
	};
	g_autoptr(GBytes) traversal_zip = make_zip (traversal);
	g_autoptr(GBytes) absolute_zip = make_zip (absolute);
	g_autoptr(GBytes) symlink_zip = make_zip (symlink);
	g_autoptr(GBytes) twice_zip = make_zip (twice);
	g_autoptr(GBytes) nested_zip = make_zip (nested);
	g_autoptr(GBytes) other_uuid = make_package ("other@x", 2, "51");
	g_autoptr(GBytes) old_shell = make_package ("own@x", 2, "50");
	g_autoptr(GBytes) truncated = g_bytes_new_from_bytes (package, 0, g_bytes_get_size (package) - 30);

	/* the index's size and checksum */
	g_assert_true (gs_shell_extension_package_verify (package, g_bytes_get_size (package), sha256, &error));
	g_assert_no_error (error);
	g_assert_false (gs_shell_extension_package_verify (package, g_bytes_get_size (package) + 1, sha256, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
	g_clear_error (&error);
	g_assert_false (gs_shell_extension_package_verify (package, g_bytes_get_size (package),
							   "0000000000000000000000000000000000000000000000000000000000000000",
							   &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);
	g_clear_error (&error);

	/* hostile and broken packages write nothing */
	extract_fails (traversal_zip, "own@x", target, GS_PLUGIN_ERROR_NO_SECURITY);
	g_assert_false (g_file_test (outside, G_FILE_TEST_EXISTS));
	extract_fails (absolute_zip, "own@x", target, GS_PLUGIN_ERROR_NO_SECURITY);
	extract_fails (symlink_zip, "own@x", target, GS_PLUGIN_ERROR_NO_SECURITY);
	extract_fails (twice_zip, "own@x", target, GS_PLUGIN_ERROR_NO_SECURITY);
	extract_fails (nested_zip, "own@x", target, GS_PLUGIN_ERROR_INVALID_FORMAT);
	extract_fails (other_uuid, "own@x", target, GS_PLUGIN_ERROR_NO_SECURITY);
	extract_fails (old_shell, "own@x", target, GS_PLUGIN_ERROR_NOT_SUPPORTED);
	extract_fails (truncated, "own@x", target, GS_PLUGIN_ERROR_INVALID_FORMAT);

	/* a good one, deflated and stored entries alike */
	g_assert_true (gs_shell_extension_package_extract (package, "own@x", "51", target, &error));
	g_assert_no_error (error);
	g_assert_true (g_file_get_contents (script, &contents, NULL, NULL));
	g_assert_true (g_str_has_prefix (contents, "export default class Own"));
	g_assert_cmpint (g_stat (helper, &st), ==, 0);
	g_assert_cmpint (st.st_mode & 0777, ==, 0755);
	g_assert_cmpint (g_stat (target, &st), ==, 0);
	g_assert_cmpint (st.st_mode & 0777, ==, 0755);

	/* the target is never replaced */
	g_assert_false (gs_shell_extension_package_extract (package, "own@x", "51", target, &error));
	g_assert_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_WRITE_FAILED);
	g_clear_error (&error);

	g_assert_true (gs_shell_extension_package_remove_dir (root, &error));
	g_assert_no_error (error);
	g_assert_false (g_file_test (root, G_FILE_TEST_EXISTS));
}

/* The plugin, against a mock GNOME Shell and a local HTTP catalogue */

static GMutex server_lock;
static gchar *served_index;	/* (owned) (nullable) */
static gchar *served_sig;	/* (owned) (nullable) */
static guint server_port;
static GCond server_cond;
static gint installed_a;	/* (atomic) whether the mock Shell has a@x */
static gint listed_own;		/* (atomic) the version of own@x the mock Shell has, or 0 */

/* our own repository, which also has approved releases */
static gchar *served_own_index;	/* (owned) (nullable) */
static gchar *served_own_sig;	/* (owned) (nullable) */
static GHashTable *served_packages;	/* (owned) (element-type utf8 GBytes), by path */

/* uninstalling it stops the mock Shell */
#define STOP_UUID "stop@test"

static void
serve_cb (SoupServer        *server,
	  SoupServerMessage *msg,
	  const char        *path,
	  GHashTable        *query,
	  gpointer           user_data)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&server_lock);
	const gchar *body = NULL;

	GBytes *package = g_hash_table_lookup (served_packages, path);

	if (package != NULL) {
		soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
		soup_server_message_set_response (msg, "application/zip", SOUP_MEMORY_COPY,
						  g_bytes_get_data (package, NULL), g_bytes_get_size (package));
		return;
	}
	if (g_strcmp0 (path, "/index.json") == 0)
		body = served_index;
	else if (g_strcmp0 (path, "/index.json.sig") == 0)
		body = served_sig;
	else if (g_strcmp0 (path, "/own/index.json") == 0)
		body = served_own_index;
	else if (g_strcmp0 (path, "/own/index.json.sig") == 0)
		body = served_own_sig;
	if (body == NULL) {
		soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
		return;
	}
	soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
	soup_server_message_set_response (msg, "application/json", SOUP_MEMORY_COPY, body, strlen (body));
}

static gpointer
server_thread (gpointer user_data)
{
	g_autoptr(GMainContext) context = g_main_context_new ();
	g_autoptr(GMainLoop) loop = g_main_loop_new (context, FALSE);
	g_autoptr(SoupServer) server = NULL;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	g_main_context_push_thread_default (context);
	server = soup_server_new (NULL, NULL);
	soup_server_add_handler (server, NULL, serve_cb, NULL, NULL);
	soup_server_listen_local (server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error);
	g_assert_no_error (error);
	uris = soup_server_get_uris (server);

	g_mutex_lock (&server_lock);
	server_port = g_uri_get_port (uris->data);
	g_cond_signal (&server_cond);
	g_mutex_unlock (&server_lock);
	g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

	g_main_loop_run (loop);
	return NULL;
}

static void
serve_index (gint64 serial)
{
	g_autofree gchar *expires = iso_in_days (14);
	g_autofree gchar *index = make_index (serial, expires);
	g_autofree gchar *sig = sign (index);
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&server_lock);

	g_free (served_index);
	g_free (served_sig);
	served_index = g_steal_pointer (&index);
	served_sig = g_steal_pointer (&sig);
}

/* Our repository: a@x mirrored, with an approved entry of the same uuid
 * that must be ignored, own@x approved, and approved packages that must
 * not be installed */
static void
serve_own_index (gint64 own_version)
{
	g_autofree gchar *expires = iso_in_days (14);
	g_autoptr(GBytes) own = make_package ("own@x", own_version, "51");
	g_autoptr(GBytes) evil = NULL;
	g_autoptr(GBytes) other = make_package ("wrongid@other", 1, "51");
	g_autoptr(GString) text = g_string_new (NULL);
	g_autofree gchar *sig = NULL;
	g_autoptr(GMutexLocker) locker = NULL;
	const ZipFile evil_files[] = {
		{ "metadata.json", "{\"uuid\": \"evil@x\", \"shell-version\": [\"51\"]}", FILE_MODE, FALSE },
		{ "../evil.js", "boo", FILE_MODE, FALSE },
		{ NULL }
	};
	struct {
		const gchar *uuid;
		const gchar *path;
		GBytes *package;
		gboolean bad_sum;
	} approved[] = {
		{ "own@x", "downloads/own.zip", own, FALSE },
		{ "evil@x", "downloads/evil.zip", NULL, FALSE },
		{ "wrongid@x", "downloads/wrongid.zip", other, FALSE },
		{ "badsum@x", "downloads/own.zip", own, TRUE },
		{ "a@x", "downloads/own.zip", own, FALSE },
	};

	evil = make_zip (evil_files);
	approved[1].package = evil;

	g_string_append_printf (text,
		"{\"schema_version\": 1, \"serial\": %" G_GINT64_FORMAT ", \"expires_at\": \"%s\", \"extensions\": [\n"
		"  {\"uuid\": \"a@x\", \"name\": \"Alpha\", \"description\": \"Does alpha things\", \"tier\": \"ego-mirror\",\n"
		"   \"releases\": [{\"version\": 4, \"shell_versions\": [\"51\"], \"sha256\": \"00\", \"size\": 200, \"download\": \"downloads/4.zip\"}]}",
		own_version, expires);
	for (guint i = 0; i < G_N_ELEMENTS (approved); i++) {
		g_autofree gchar *sha256 = g_compute_checksum_for_bytes (G_CHECKSUM_SHA256, approved[i].package);
		g_autofree gchar *path = g_strconcat ("/own/", approved[i].path, NULL);

		g_string_append_printf (text,
			",\n  {\"uuid\": \"%s\", \"name\": \"Approved %s\", \"description\": \"Reviewed here\", \"tier\": \"registry-reviewed\",\n"
			"   \"releases\": [{\"version\": %" G_GINT64_FORMAT ", \"shell_versions\": [\"51\"], \"sha256\": \"%s\", "
			"\"size\": %" G_GSIZE_FORMAT ", \"download\": \"%s\", \"license\": \"GPL-2.0-or-later\"}]}",
			approved[i].uuid, approved[i].uuid, own_version,
			approved[i].bad_sum ? "0000000000000000000000000000000000000000000000000000000000000000" : sha256,
			g_bytes_get_size (approved[i].package), approved[i].path);
		locker = g_mutex_locker_new (&server_lock);
		g_hash_table_replace (served_packages, g_steal_pointer (&path), g_bytes_ref (approved[i].package));
		g_clear_pointer (&locker, g_mutex_locker_free);
	}
	g_string_append (text, "]}\n");

	sig = sign (text->str);
	locker = g_mutex_locker_new (&server_lock);
	g_free (served_own_index);
	g_free (served_own_sig);
	served_own_index = g_string_free (g_steal_pointer (&text), FALSE);
	served_own_sig = g_steal_pointer (&sig);
}

/* GNOME Shell 51 with one extension of its own, one from the system and,
 * once installed, a@x. Returns %FALSE when told to stop. */
static gboolean
handle_shell_call (GDBusMethodInvocation *invocation)
{
	const gchar *method = g_dbus_method_invocation_get_method_name (invocation);
	GVariant *parameters = g_dbus_method_invocation_get_parameters (invocation);
	const gchar *uuid = NULL;

	if (g_strcmp0 (method, "Get") == 0) {
		g_dbus_method_invocation_return_value (invocation,
						       g_variant_new_parsed ("(<'51.1'>,)"));
	} else if (g_strcmp0 (method, "ListExtensions") == 0) {
		GVariantBuilder builder;

		g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sa{sv}}"));
		g_variant_builder_add_parsed (&builder, "{'mine@x', {'name': <'Mine'>, 'description': <'Made here\nby me'>, 'type': <2.0>}}");
		g_variant_builder_add_parsed (&builder, "{'system@x', {'name': <'System'>, 'type': <1.0>}}");
		if (g_atomic_int_get (&installed_a))
			g_variant_builder_add_parsed (&builder, "{'a@x', {'name': <'Alpha'>, 'type': <2.0>}}");
		if (g_atomic_int_get (&listed_own) > 0)
			g_variant_builder_add (&builder, "{s@a{sv}}", "own@x",
					       g_variant_new_parsed ("{'name': <'Own'>, 'type': <2.0>, 'version': <%d>}",
								     (gdouble) g_atomic_int_get (&listed_own)));
		g_dbus_method_invocation_return_value (invocation, g_variant_new ("(a{sa{sv}})", &builder));
	} else if (g_strcmp0 (method, "InstallRemoteExtension") == 0) {
		g_variant_get (parameters, "(&s)", &uuid);
		g_assert_cmpstr (uuid, ==, "a@x");
		g_atomic_int_set (&installed_a, TRUE);
		g_dbus_method_invocation_return_value (invocation, g_variant_new ("(s)", "successful"));
	} else if (g_strcmp0 (method, "UninstallExtension") == 0) {
		g_variant_get (parameters, "(&s)", &uuid);
		if (g_strcmp0 (uuid, STOP_UUID) == 0) {
			g_dbus_method_invocation_return_value (invocation, g_variant_new ("(b)", TRUE));
			return FALSE;
		}
		if (g_strcmp0 (uuid, "own@x") == 0) {
			g_assert_cmpint (g_atomic_int_get (&listed_own), >, 0);
			g_atomic_int_set (&listed_own, 0);
		} else {
			g_assert_cmpstr (uuid, ==, "a@x");
			g_atomic_int_set (&installed_a, FALSE);
		}
		g_dbus_method_invocation_return_value (invocation, g_variant_new ("(b)", TRUE));
	} else {
		g_dbus_method_invocation_return_dbus_error (invocation,
							    "org.freedesktop.DBus.Error.UnknownMethod",
							    method);
	}
	return TRUE;
}

/* This is run in a worker thread, until the test stops it */
static void
shell_mock_server_cb (GtDBusQueue *queue,
		      gpointer     user_data)
{
	gboolean running = TRUE;

	while (running) {
		g_autoptr(GDBusMethodInvocation) invocation = NULL;

		g_assert_true (gt_dbus_queue_pop_message (queue, &invocation));
		running = handle_shell_call (invocation);
	}
}

static GsAppList *
list_apps (GsPluginLoader *plugin_loader,
	   GsAppQuery     *query)
{
	g_autoptr(GsPluginJob) plugin_job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_autoptr(GError) error = NULL;
	GsAppList *list;

	gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job));
	g_assert_nonnull (list);
	return g_object_ref (list);
}

static GsAppList *
search (GsPluginLoader *plugin_loader,
	const gchar    *keyword)
{
	const gchar *keywords[] = { keyword, NULL };
	g_autoptr(GsAppQuery) query = gs_app_query_new ("keywords", keywords,
							"refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN,
							"dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
							NULL);
	return list_apps (plugin_loader, query);
}

static void
plugin_enabled_func (GsPluginLoader *plugin_loader)
{
	g_assert_true (gs_plugin_loader_get_enabled (plugin_loader, "shell_extensions"));
}

static void
plugin_search_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppList) list = search (plugin_loader, "ALPHA");
	g_autoptr(GsAppList) none = NULL;
	g_autofree gchar *origin_ui = NULL;
	GsApp *app;

	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "a@x");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_cmpstr (gs_app_get_name (app), ==, "Alpha");
	g_assert_cmpstr (gs_app_get_version (app), ==, "4");
	g_assert_cmpstr (gs_app_get_developer_name (app), ==, "someone");
	g_assert_true (gs_app_has_quirk (app, GS_APP_QUIRK_NOT_LAUNCHABLE));
	g_assert_false (gs_app_has_quirk (app, GS_APP_QUIRK_DEVELOPER_VERIFIED));
	origin_ui = gs_app_dup_origin_ui (app, FALSE);
	g_assert_cmpstr (origin_ui, ==, "Reviewed by extensions.gnome.org");
	g_assert_true (gs_app_get_license_is_free (app));

	/* Beta has no release for Shell 51; Gamma's tier is unknown */
	none = search (plugin_loader, "beta");
	g_assert_cmpuint (gs_app_list_length (none), ==, 0);
	g_clear_object (&none);
	none = search (plugin_loader, "gamma");
	g_assert_cmpuint (gs_app_list_length (none), ==, 0);
}

static void
plugin_installed_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppQuery) query = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE,
							"dedupe-flags", GS_APP_QUERY_DEDUPE_FLAGS_DEFAULT,
							NULL);
	g_autoptr(GsAppList) list = list_apps (plugin_loader, query);
	GsApp *app;

	/* per-user extensions only; the system one belongs to a package */
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "mine@x");
	g_assert_cmpstr (gs_app_get_summary (app), ==, "Made here");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
}

static void
plugin_install_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppList) list = search (plugin_loader, "alpha");
	g_autoptr(GsPluginJob) install = NULL;
	g_autoptr(GsPluginJob) uninstall = NULL;
	g_autoptr(GError) error = NULL;
	GsApp *app;

	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);

	install = gs_plugin_job_install_apps_new (list, GS_PLUGIN_INSTALL_APPS_FLAGS_NONE);
	gs_plugin_loader_job_process (plugin_loader, install, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_true (g_atomic_int_get (&installed_a));
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);

	uninstall = gs_plugin_job_uninstall_apps_new (list, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE);
	gs_plugin_loader_job_process (plugin_loader, uninstall, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	g_assert_false (g_atomic_int_get (&installed_a));
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
}

static void
plugin_category_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsCategoryManager) manager = gs_category_manager_new ();
	g_autoptr(GPtrArray) categories = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GsAppQuery) query = NULL;
	g_autoptr(GsAppList) list = NULL;
	g_autoptr(GError) error = NULL;
	GsCategory *addons = NULL, *codecs = NULL, *all;
	g_autofree gchar *homepage = NULL;
	GsApp *app;

	/* the add-on category counts the catalogue, others are left alone */
	plugin_job = gs_plugin_job_list_categories_new (GS_PLUGIN_REFINE_CATEGORIES_FLAGS_SIZE);
	gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
	categories = g_ptr_array_ref (gs_plugin_job_list_categories_get_result_list (GS_PLUGIN_JOB_LIST_CATEGORIES (plugin_job)));
	for (guint i = 0; i < categories->len; i++) {
		GsCategory *category = g_ptr_array_index (categories, i);
		if (g_strcmp0 (gs_category_get_id (category), "shell-extensions") == 0)
			addons = category;
		else if (g_strcmp0 (gs_category_get_id (category), "codecs") == 0)
			codecs = category;
	}
	g_assert_nonnull (addons);
	g_assert_cmpuint (gs_category_get_size (addons), ==, 1);
	g_assert_nonnull (codecs);
	g_assert_cmpuint (gs_category_get_size (codecs), ==, 0);

	all = gs_category_find_child (addons, "all");
	g_assert_nonnull (all);
	query = gs_app_query_new ("category", all, NULL);
	list = list_apps (plugin_loader, query);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "a@x");
	g_assert_cmpstr (gs_app_get_url (app, AS_URL_KIND_HOMEPAGE), ==, "https://extensions.gnome.org/extension/1/a/");
	g_assert_cmpstr (gs_app_get_url (app, AS_URL_KIND_CONTRIBUTE), ==, "https://gitlab.com/a");
	g_clear_object (&query);
	g_clear_object (&list);

	query = gs_app_query_new ("category", gs_category_find_child (codecs, "all"), NULL);
	list = list_apps (plugin_loader, query);
	g_assert_cmpuint (gs_app_list_length (list), ==, 0);
}

static void
refresh (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsPluginJob) plugin_job = gs_plugin_job_refresh_metadata_new (0, GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	g_autoptr(GError) error = NULL;

	gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
	gs_test_flush_main_context ();
	g_assert_no_error (error);
}

/* The settings which name the repository the plugin uses: Shell's, or
 * ours on a stock Shell */
static gboolean stock;
static const gchar *repository_schema;
static const gchar *repository_key_setting;
static gchar *own_url;

static void
plugin_refused_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GSettings) shell_settings = g_settings_new (repository_schema);
	const gchar *keys[] = { "", "bm90IGEga2V5", NULL };

	/* a repository without a valid key lists nothing, and refreshing it
	 * says why, once; installed extensions are still listed */
	for (guint i = 0; keys[i] != NULL; i++) {
		g_autoptr(GsPluginJob) plugin_job = gs_plugin_job_refresh_metadata_new (0, GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
		g_autoptr(GsAppList) list = NULL;
		g_autoptr(GsAppList) installed = NULL;
		g_autoptr(GsAppQuery) query = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE, NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(GPtrArray) events = NULL;
		const GError *reported;

		g_settings_set_string (shell_settings, repository_key_setting, keys[i]);
		gs_test_flush_main_context ();
		gs_plugin_loader_remove_events (plugin_loader);

		gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
		gs_test_flush_main_context ();
		g_assert_no_error (error);
		events = gs_plugin_loader_get_events (plugin_loader);
		g_assert_cmpuint (events->len, ==, 1);
		reported = gs_plugin_event_get_error (g_ptr_array_index (events, 0));
		g_assert_error (reported, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NO_SECURITY);

		list = search (plugin_loader, "alpha");
		g_assert_cmpuint (gs_app_list_length (list), ==, 0);
		installed = list_apps (plugin_loader, query);
		g_assert_cmpuint (gs_app_list_length (installed), ==, 1);
		g_clear_pointer (&events, g_ptr_array_unref);
		events = gs_plugin_loader_get_events (plugin_loader);
		g_assert_cmpuint (events->len, ==, 1);
	}

	/* the right key brings it back */
	serve_index (40);
	g_settings_set_string (shell_settings, repository_key_setting, public_key);
	gs_test_flush_main_context ();
	{
		g_autoptr(GsAppList) list = search (plugin_loader, "alpha");
		g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	}
}

static GsApp *
find_app (GsAppList   *list,
	  const gchar *uuid)
{
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		if (g_strcmp0 (gs_app_get_id (gs_app_list_index (list, i)), uuid) == 0)
			return gs_app_list_index (list, i);
	}
	return NULL;
}

static GError *
run_on_app (GsPluginLoader *plugin_loader,
	    GsPluginJob    *plugin_job)
{
	g_autoptr(GsPluginJob) owned = plugin_job;
	GError *error = NULL;

	gs_plugin_loader_job_process (plugin_loader, plugin_job, NULL, &error);
	gs_test_flush_main_context ();
	return error;
}

static GsAppList *
list_updates (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppQuery) query = gs_app_query_new ("is-for-update", GS_APP_QUERY_TRISTATE_TRUE, NULL);
	return list_apps (plugin_loader, query);
}

static gboolean
is_enabled (const gchar *uuid)
{
	g_autoptr(GSettings) shell_settings = g_settings_new ("org.gnome.shell");
	g_auto(GStrv) enabled = g_settings_get_strv (shell_settings, "enabled-extensions");
	return g_strv_contains ((const gchar * const *) enabled, uuid);
}

static gchar *
user_shell_path (const gchar *subdir,
		 const gchar *name)
{
	return g_build_filename (g_get_user_data_dir (), "gnome-shell", subdir, name, NULL);
}

/* Our repository is used when Shell's is unset, as on a stock Shell: its
 * approved releases are listed then, and only then */
static void
plugin_fallback_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GSettings) shell_settings = g_settings_new ("org.gnome.shell");
	g_autofree gchar *shell_url = g_settings_get_string (shell_settings, "extension-repository");
	g_autoptr(GsAppList) list = NULL;
	g_autoptr(GsAppList) approved = NULL;
	g_autofree gchar *origin_ui = NULL;
	GsApp *app;

	/* a validly signed index again, after the forged one of the rollback
	 * test, as the catalogue is downloaded again */
	serve_index (50);
	list = search (plugin_loader, "alpha");
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_origin (gs_app_list_index (list, 0)), ==, shell_url);
	g_clear_object (&list);
	approved = search (plugin_loader, "approved");
	g_assert_cmpuint (gs_app_list_length (approved), ==, 0);
	g_clear_object (&approved);

	g_settings_set_string (shell_settings, "extension-repository", "");
	gs_test_flush_main_context ();
	list = search (plugin_loader, "alpha");
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_origin (gs_app_list_index (list, 0)), ==, own_url);
	origin_ui = gs_app_dup_origin_ui (gs_app_list_index (list, 0), FALSE);
	g_assert_cmpstr (origin_ui, ==, "Reviewed by extensions.gnome.org");
	g_clear_object (&list);
	approved = search (plugin_loader, "approved");
	g_assert_cmpuint (gs_app_list_length (approved), ==, 4);
	app = find_app (approved, "own@x");
	g_assert_nonnull (app);
	g_assert_true (gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT));
	g_clear_pointer (&origin_ui, g_free);
	origin_ui = gs_app_dup_origin_ui (app, FALSE);
	g_assert_cmpstr (origin_ui, !=, "Reviewed by extensions.gnome.org");
	/* the approved entry for a mirrored uuid is not listed */
	g_assert_null (find_app (approved, "a@x"));
	g_clear_object (&approved);

	g_settings_set_string (shell_settings, "extension-repository", shell_url);
	gs_test_flush_main_context ();
	list = search (plugin_loader, "alpha");
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	g_assert_cmpstr (gs_app_get_origin (gs_app_list_index (list, 0)), ==, shell_url);
	approved = search (plugin_loader, "approved");
	g_assert_cmpuint (gs_app_list_length (approved), ==, 0);
}

static void
plugin_stock_search_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppList) list = search (plugin_loader, "alpha");
	g_autoptr(GsAppList) approved = NULL;
	g_autofree gchar *origin_ui = NULL;
	GsApp *app;

	/* our repository, as Shell has none */
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "a@x");
	g_assert_cmpstr (gs_app_get_origin (app), ==, own_url);
	g_assert_false (gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT));
	origin_ui = gs_app_dup_origin_ui (app, FALSE);
	g_assert_cmpstr (origin_ui, ==, "Reviewed by extensions.gnome.org");

	approved = search (plugin_loader, "approved");
	g_assert_cmpuint (gs_app_list_length (approved), ==, 4);
	for (guint i = 0; i < gs_app_list_length (approved); i++) {
		app = gs_app_list_index (approved, i);
		g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
		g_assert_true (gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT));
	}
	g_assert_null (find_app (approved, "a@x"));
}

/* An approved release, which Shell cannot install, is installed here */
static void
plugin_install_here_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppList) list = search (plugin_loader, "approved");
	g_autoptr(GsAppList) one = gs_app_list_new ();
	g_autoptr(GsAppList) installed = NULL;
	g_autoptr(GsAppList) updates = NULL;
	g_autoptr(GsAppQuery) query = gs_app_query_new ("is-installed", GS_APP_QUERY_TRISTATE_TRUE, NULL);
	g_autofree gchar *dir = user_shell_path ("extensions", "own@x");
	g_autofree gchar *metadata = g_build_filename (dir, "metadata.json", NULL);
	g_autofree gchar *helper = g_build_filename (dir, "bin", "helper", NULL);
	g_autofree gchar *staged = user_shell_path ("extension-updates", "own@x");
	g_autofree gchar *staged_metadata = g_build_filename (staged, "metadata.json", NULL);
	g_autofree gchar *contents = NULL;
	g_autoptr(GError) error = NULL;
	GsApp *app = find_app (list, "own@x");

	g_assert_nonnull (app);
	gs_app_list_add (one, app);

	/* extracted and enabled; Shell loads it at the next login */
	error = run_on_app (plugin_loader, gs_plugin_job_install_apps_new (one, GS_PLUGIN_INSTALL_APPS_FLAGS_NONE));
	g_assert_no_error (error);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_PENDING_INSTALL);
	g_assert_true (g_file_test (metadata, G_FILE_TEST_IS_REGULAR));
	g_assert_true (g_file_test (helper, G_FILE_TEST_IS_EXECUTABLE));
	g_assert_true (is_enabled ("own@x"));
	g_assert_false (g_atomic_int_get (&installed_a));

	installed = list_apps (plugin_loader, query);
	g_assert_nonnull (find_app (installed, "own@x"));
	g_assert_nonnull (find_app (installed, "mine@x"));
	g_assert_cmpint (gs_app_get_state (find_app (installed, "own@x")), ==, GS_APP_STATE_PENDING_INSTALL);
	g_clear_object (&installed);

	/* uninstalled before Shell loaded it, which only this plugin can do */
	error = run_on_app (plugin_loader, gs_plugin_job_uninstall_apps_new (one, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE));
	g_assert_no_error (error);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
	g_assert_false (g_file_test (dir, G_FILE_TEST_EXISTS));
	g_assert_false (is_enabled ("own@x"));

	/* installed again and, after a login, loaded by Shell as version 1,
	 * while the repository has version 2 */
	error = run_on_app (plugin_loader, gs_plugin_job_install_apps_new (one, GS_PLUGIN_INSTALL_APPS_FLAGS_NONE));
	g_assert_no_error (error);
	g_atomic_int_set (&listed_own, 1);
	gs_test_flush_main_context ();

	updates = list_updates (plugin_loader);
	g_assert_cmpuint (gs_app_list_length (updates), ==, 1);
	app = gs_app_list_index (updates, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "own@x");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE);
	g_assert_cmpstr (gs_app_get_version (app), ==, "1");
	g_assert_cmpstr (gs_app_get_update_version (app), ==, "2");

	/* the update is staged for Shell to apply at the next login */
	error = run_on_app (plugin_loader, gs_plugin_job_update_apps_new (updates, GS_PLUGIN_UPDATE_APPS_FLAGS_NONE));
	g_assert_no_error (error);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	g_assert_true (g_file_get_contents (staged_metadata, &contents, NULL, NULL));
	g_assert_nonnull (strstr (contents, "\"version\": 2"));
	g_assert_true (g_file_test (metadata, G_FILE_TEST_IS_REGULAR));
	g_clear_object (&updates);
	updates = list_updates (plugin_loader);
	g_assert_cmpuint (gs_app_list_length (updates), ==, 0);

	/* once loaded, Shell uninstalls it */
	error = run_on_app (plugin_loader, gs_plugin_job_uninstall_apps_new (one, GS_PLUGIN_UNINSTALL_APPS_FLAGS_NONE));
	g_assert_no_error (error);
	g_assert_cmpint (g_atomic_int_get (&listed_own), ==, 0);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
}

/* Packages that do not match the index, or would write outside their
 * directory, or claim to be another extension, are not installed */
static void
plugin_unsafe_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppList) list = search (plugin_loader, "approved");
	g_autofree gchar *extensions = user_shell_path ("extensions", NULL);
	g_autofree gchar *outside = user_shell_path ("extensions", "evil.js");
	const gchar *uuids[] = { "evil@x", "wrongid@x", "badsum@x", NULL };

	for (guint i = 0; uuids[i] != NULL; i++) {
		g_autoptr(GsAppList) one = gs_app_list_new ();
		g_autofree gchar *dir = user_shell_path ("extensions", uuids[i]);
		g_autoptr(GError) error = NULL;
		g_autoptr(GDir) parent = NULL;
		const gchar *name;
		GsApp *app = find_app (list, uuids[i]);

		g_assert_nonnull (app);
		gs_app_list_add (one, app);
		error = run_on_app (plugin_loader, gs_plugin_job_install_apps_new (one, GS_PLUGIN_INSTALL_APPS_FLAGS_NONE));
		g_assert_nonnull (error);
		g_test_message ("%s refused: %s", uuids[i], error->message);
		g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_AVAILABLE);
		g_assert_false (g_file_test (dir, G_FILE_TEST_EXISTS));
		g_assert_false (is_enabled (uuids[i]));
		parent = g_dir_open (extensions, 0, NULL);
		while (parent != NULL && (name = g_dir_read_name (parent)) != NULL)
			g_assert_false (g_str_has_prefix (name, "."));
	}
	g_assert_false (g_file_test (outside, G_FILE_TEST_EXISTS));
}

static void
plugin_rollback_func (GsPluginLoader *plugin_loader)
{
	g_autoptr(GsAppList) list = NULL;
	g_autofree gchar *index_path = NULL;
	g_autofree gchar *cached = NULL;
	g_autoptr(GMutexLocker) locker = NULL;

	/* a newer index replaces the cached one */
	serve_index (20);
	refresh (plugin_loader);

	/* an older, validly signed index is refused and the cached one kept */
	serve_index (15);
	refresh (plugin_loader);
	list = search (plugin_loader, "alpha");
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);

	/* as is a forged one */
	locker = g_mutex_locker_new (&server_lock);
	g_free (served_index);
	served_index = make_index (30, "2099-01-01T00:00:00Z");
	g_clear_pointer (&locker, g_mutex_locker_free);
	refresh (plugin_loader);

	index_path = g_build_filename (g_get_user_cache_dir (), "gnome-software", "shell-extensions", NULL);
	{
		g_autoptr(GDir) dir = g_dir_open (index_path, 0, NULL);
		const gchar *name;
		g_assert_nonnull (dir);
		while ((name = g_dir_read_name (dir)) != NULL) {
			if (g_str_has_suffix (name, "-index.json")) {
				g_autofree gchar *path = g_build_filename (index_path, name, NULL);
				g_assert_true (g_file_get_contents (path, &cached, NULL, NULL));
			}
			g_assert_false (g_str_has_suffix (name, ".new"));
		}
	}
	g_assert_nonnull (cached);
	g_assert_nonnull (strstr (cached, "\"serial\": 20,"));
}

int
main (int argc, char **argv)
{
	gboolean ret;
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginLoader) plugin_loader = NULL;
	g_autoptr(GtDBusQueue) queue = NULL;
	g_autoptr(GSettings) shell_settings = NULL;
	g_autoptr(GSettings) settings = NULL;
	g_autoptr(GSettingsSchema) shell_schema = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(GThread) thread = NULL;
	int res;
	const gchar *allowlist[] = {
		"shell_extensions",
		NULL
	};

	gs_test_init (&argc, &argv);

	tmp_dir = g_dir_make_tmp ("gs-shell-extensions-XXXXXX", &error);
	g_assert_no_error (error);
	key_path = g_build_filename (tmp_dir, "key.pem", NULL);
	if (!make_key (key_path, &public_key)) {
		g_test_skip ("OpenSSL with Ed25519 is needed to sign test catalogues");
		return 0;
	}

	g_test_add_func ("/gnome-software/plugins/shell-extensions/index/verify", index_verify_func);
	g_test_add_func ("/gnome-software/plugins/shell-extensions/index/parse", index_parse_func);
	g_test_add_func ("/gnome-software/plugins/shell-extensions/index/serial", index_serial_func);
	g_test_add_func ("/gnome-software/plugins/shell-extensions/index/tiers", index_tiers_func);
	g_test_add_func ("/gnome-software/plugins/shell-extensions/package", package_func);

	/* Shell's stand-in schema, of a Shell with a repository setting or
	 * of a stock one, depends on the run */
	shell_schema = g_settings_schema_source_lookup (g_settings_schema_source_get_default (),
							"org.gnome.shell", TRUE);
	g_assert_nonnull (shell_schema);
	stock = !g_settings_schema_has_key (shell_schema, "extension-repository");
	repository_schema = stock ? "org.gnome.software" : "org.gnome.shell";
	repository_key_setting = stock ? "shell-extension-repository-key" : "extension-repository-key";

	/* the catalogues, served on the loopback interface */
	served_packages = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_bytes_unref);
	serve_index (10);
	serve_own_index (2);
	thread = g_thread_new ("catalogue-server", server_thread, NULL);
	g_mutex_lock (&server_lock);
	while (server_port == 0)
		g_cond_wait (&server_cond, &server_lock);
	g_mutex_unlock (&server_lock);

	url = g_strdup_printf ("http://127.0.0.1:%u/index.json", server_port);
	own_url = g_strdup_printf ("http://127.0.0.1:%u/own/index.json", server_port);
	settings = g_settings_new ("org.gnome.software");
	g_settings_set_string (settings, "shell-extension-repository", own_url);
	g_settings_set_string (settings, "shell-extension-repository-key", public_key);
	if (!stock) {
		shell_settings = g_settings_new ("org.gnome.shell");
		g_settings_set_string (shell_settings, "extension-repository", url);
		g_settings_set_string (shell_settings, "extension-repository-key", public_key);
	}

	/* a mock GNOME Shell */
	queue = gt_dbus_queue_new ();
	gt_dbus_queue_connect (queue, &error);
	g_assert_no_error (error);
	gt_dbus_queue_own_name (queue, "org.gnome.Shell");
	gt_dbus_queue_export_object (queue, "/org/gnome/Shell",
				     (GDBusInterfaceInfo *) &org_gnome_shell_extensions_interface,
				     &error);
	g_assert_no_error (error);
	gt_dbus_queue_set_server_func (queue, shell_mock_server_cb, NULL);

	plugin_loader = gs_plugin_loader_new (gt_dbus_queue_get_client_connection (queue), NULL);
	gs_plugin_loader_add_location (plugin_loader, LOCALPLUGINDIR);
	ret = gs_plugin_loader_setup (plugin_loader, allowlist, NULL, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	g_test_add_data_func ("/gnome-software/plugins/shell-extensions/enabled",
			      plugin_loader, (GTestDataFunc) plugin_enabled_func);
	if (!stock) {
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/search",
				      plugin_loader, (GTestDataFunc) plugin_search_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/installed",
				      plugin_loader, (GTestDataFunc) plugin_installed_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/install",
				      plugin_loader, (GTestDataFunc) plugin_install_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/category",
				      plugin_loader, (GTestDataFunc) plugin_category_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/rollback",
				      plugin_loader, (GTestDataFunc) plugin_rollback_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/fallback",
				      plugin_loader, (GTestDataFunc) plugin_fallback_func);
	} else {
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/stock-search",
				      plugin_loader, (GTestDataFunc) plugin_stock_search_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/stock-installed",
				      plugin_loader, (GTestDataFunc) plugin_installed_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/stock-install",
				      plugin_loader, (GTestDataFunc) plugin_install_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/stock-install-here",
				      plugin_loader, (GTestDataFunc) plugin_install_here_func);
		g_test_add_data_func ("/gnome-software/plugins/shell-extensions/stock-unsafe",
				      plugin_loader, (GTestDataFunc) plugin_unsafe_func);
	}
	/* last: it changes the settings */
	g_test_add_data_func ("/gnome-software/plugins/shell-extensions/refused",
			      plugin_loader, (GTestDataFunc) plugin_refused_func);

	res = g_test_run ();

	gs_plugin_loader_shutdown (plugin_loader, NULL);
	g_dbus_connection_call_sync (gt_dbus_queue_get_client_connection (queue),
				     "org.gnome.Shell", "/org/gnome/Shell", "org.gnome.Shell.Extensions",
				     "UninstallExtension", g_variant_new ("(s)", STOP_UUID), NULL,
				     G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);
	g_assert_no_error (error);
	gt_dbus_queue_disconnect (queue, TRUE);
	gs_test_flush_main_context ();

	return res;
}
