/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gstdio.h>

#include "gnome-software-private.h"

#include "gs-appstream.h"
#include "gs-test.h"

static gchar *
create_desktop_dir (const gchar *name)
{
	g_autofree gchar *dir = g_build_filename (g_get_user_data_dir (), name, NULL);
	g_autofree gchar *basename = g_strdup_printf ("org.example.%s.desktop", name);
	g_autofree gchar *filename = g_build_filename (dir, basename, NULL);
	g_autofree gchar *contents = g_strdup_printf ("[Desktop Entry]\n"
						      "Type=Application\n"
						      "Name=%s\n"
						      "Exec=%s\n",
						      name, name);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint (g_mkdir_with_parents (dir, 0755), ==, 0);
	g_file_set_contents (filename, contents, -1, &error);
	g_assert_no_error (error);

	return g_steal_pointer (&dir);
}

static void
merge_desktop_dir (const gchar *dir)
{
	g_autoptr(XbBuilder) builder = xb_builder_new ();
	g_autoptr(GPtrArray) desktop_paths = g_ptr_array_new ();

	g_ptr_array_add (desktop_paths, (gpointer) dir);
	gs_appstream_add_data_merge_fixup (builder, NULL, desktop_paths, NULL);
}

/* Returns the merge-desktop cache files, sorted by name */
static GPtrArray *
list_desktop_caches (const gchar *cache_dir)
{
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *name;

	dir = g_dir_open (cache_dir, 0, &error);
	g_assert_no_error (error);
	while ((name = g_dir_read_name (dir)) != NULL) {
		if (g_str_has_prefix (name, "merge-desktop"))
			g_ptr_array_add (names, g_strdup (name));
	}
	g_ptr_array_sort_values (names, (GCompareFunc) g_strcmp0);

	return g_steal_pointer (&names);
}

static void
gs_appstream_merge_cache_func (void)
{
	g_autofree gchar *cache_root = g_build_filename (g_get_user_cache_dir (), "gs-test", NULL);
	g_autofree gchar *cache_dir = g_build_filename (cache_root, "appstream", NULL);
	g_autofree gchar *legacy_fn = g_build_filename (cache_dir, "merge-desktop.xmlb", NULL);
	g_autofree gchar *dir_a = create_desktop_dir ("AppA");
	g_autofree gchar *dir_b = create_desktop_dir ("AppB");
	g_autofree gchar *cache_a = NULL;
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf st_before, st_after;

	g_setenv ("GS_TEST_CACHEDIR", cache_root, TRUE);

	/* the file older versions shared between all the callers */
	g_assert_cmpint (g_mkdir_with_parents (cache_dir, 0755), ==, 0);
	g_file_set_contents (legacy_fn, "", -1, &error);
	g_assert_no_error (error);

	merge_desktop_dir (dir_a);
	names = list_desktop_caches (cache_dir);
	g_assert_cmpuint (names->len, ==, 1);
	cache_a = g_build_filename (cache_dir, g_ptr_array_index (names, 0), NULL);
	g_clear_pointer (&names, g_ptr_array_unref);
	g_assert_false (g_file_test (legacy_fn, G_FILE_TEST_EXISTS));

	/* different sources get their own cache file */
	merge_desktop_dir (dir_b);
	names = list_desktop_caches (cache_dir);
	g_assert_cmpuint (names->len, ==, 2);
	g_clear_pointer (&names, g_ptr_array_unref);

	/* and the first one is still valid, so it is not compiled again */
	g_assert_cmpint (g_stat (cache_a, &st_before), ==, 0);
	merge_desktop_dir (dir_a);
	g_assert_cmpint (g_stat (cache_a, &st_after), ==, 0);
	g_assert_cmpuint (st_before.st_ino, ==, st_after.st_ino);
	g_assert_cmpint (st_before.st_mtime, ==, st_after.st_mtime);

	names = list_desktop_caches (cache_dir);
	g_assert_cmpuint (names->len, ==, 2);

	gs_utils_rmtree (cache_root, NULL);
}

int
main (int argc, char **argv)
{
	gs_test_init (&argc, &argv);

	g_test_add_func ("/gnome-software/lib/appstream/merge-cache", gs_appstream_merge_cache_func);

	return g_test_run ();
}
