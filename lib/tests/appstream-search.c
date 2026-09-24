/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gnome-software-private.h"

#include "gs-appstream.h"
#include "gs-test.h"

/* A plugin which does nothing, as gs_appstream_search() needs one */
typedef struct {
	GsPlugin parent;
} GsTestPlugin;

typedef struct {
	GsPluginClass parent_class;
} GsTestPluginClass;

static GType gs_test_plugin_get_type (void);
G_DEFINE_TYPE (GsTestPlugin, gs_test_plugin, GS_TYPE_PLUGIN)

static void
gs_test_plugin_class_init (GsTestPluginClass *klass)
{
}

static void
gs_test_plugin_init (GsTestPlugin *self)
{
}

/* Two sources, so there are two `components` parents with different origins */
static const gchar *test_xml1 =
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	"<components origin=\"test-one\" version=\"0.9\">\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Editor</id>\n"
	"    <name>Text Editor</name>\n"
	"    <name xml:lang=\"de\">Texteditor</name>\n"
	"    <summary>Edit text files</summary>\n"
	"    <summary xml:lang=\"de\">Textdateien bearbeiten</summary>\n"
	"    <pkgname>example-editor</pkgname>\n"
	"    <launchable type=\"desktop-id\">org.example.Editor.desktop</launchable>\n"
	"    <keywords>\n"
	"      <keyword>writing</keyword>\n"
	"      <keyword>notes</keyword>\n"
	"    </keywords>\n"
	"    <provides>\n"
	"      <mediatype>text/plain</mediatype>\n"
	"    </provides>\n"
	"    <mimetypes>\n"
	"      <mimetype>text/plain</mimetype>\n"
	"    </mimetypes>\n"
	"  </component>\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Photos</id>\n"
	"    <name>Photos</name>\n"
	"    <summary>Organize your photos</summary>\n"
	"    <pkgname>example-photos</pkgname>\n"
	"    <keywords>\n"
	"      <keyword>pictures</keyword>\n"
	"    </keywords>\n"
	"  </component>\n"
	"  <component type=\"addon\">\n"
	"    <id>org.example.Editor.SpellCheck</id>\n"
	"    <extends>org.example.Editor</extends>\n"
	"    <name>Spell Checking</name>\n"
	"    <summary>Checks the spelling while editing</summary>\n"
	"  </component>\n"
	"</components>\n";

static const gchar *test_xml2 =
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	"<components origin=\"test-two\" version=\"0.9\">\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Runner</id>\n"
	"    <name>Runner</name>\n"
	"    <summary>Run programs quickly</summary>\n"
	"    <pkgname>runner</pkgname>\n"
	"    <keywords>\n"
	"      <keyword>launcher</keyword>\n"
	"    </keywords>\n"
	"  </component>\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.EditorTwo</id>\n"
	"    <name>Editor Two</name>\n"
	"    <summary>Another text editor for test-one files</summary>\n"
	"    <pkgname>editor-two</pkgname>\n"
	"  </component>\n"
	"</components>\n";

static gboolean
gs_appstream_search_tokenize_cb (XbBuilderFixup *self,
				 XbBuilderNode *bn,
				 gpointer user_data,
				 GError **error)
{
	const gchar * const elements_to_tokenize[] = {
		"id",
		"keyword",
		"launchable",
		"mimetype",
		"name",
		"summary",
		NULL };
	if (xb_builder_node_get_element (bn) != NULL &&
	    g_strv_contains (elements_to_tokenize, xb_builder_node_get_element (bn)))
		xb_builder_node_tokenize_text (bn);
	return TRUE;
}

static gint
compare_strings_cb (gconstpointer a, gconstpointer b)
{
	return g_strcmp0 (*(const gchar * const *) a, *(const gchar * const *) b);
}

/* Returns the results as a sorted, comma separated list of
 * `id:origin:match-value` */
static gchar *
search (GsPlugin *plugin, XbSilo *silo, const gchar * const *keywords)
{
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GPtrArray) results = g_ptr_array_new_with_free_func (g_free);
	g_autoptr(GError) error = NULL;
	gboolean ret;

	ret = gs_appstream_search (plugin, silo, keywords, list, NULL, &error);
	g_assert_no_error (error);
	g_assert_true (ret);

	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);
		g_ptr_array_add (results, g_strdup_printf ("%s:%s:%u",
							   gs_app_get_id (app),
							   gs_app_get_origin_appstream (app),
							   gs_app_get_match_value (app)));
	}
	g_ptr_array_sort (results, compare_strings_cb);
	g_ptr_array_add (results, NULL);

	return g_strjoinv (",", (gchar **) results->pdata);
}

static void
gs_appstream_search_func (void)
{
	g_autoptr(GTestDBus) bus = g_test_dbus_new (G_TEST_DBUS_NONE);
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GsPlugin) plugin = NULL;
	g_autoptr(XbBuilder) builder = xb_builder_new ();
	g_autoptr(XbBuilderFixup) fixup = NULL;
	const gchar *xmls[] = { test_xml1, test_xml2 };
	g_autoptr(XbSilo) silo = NULL;
	g_autoptr(GError) error = NULL;
#if AS_CHECK_VERSION(1, 0, 0)
	const guint n = as_utils_get_tag_search_weight ("name");
	const guint su = as_utils_get_tag_search_weight ("summary");
	const guint k = as_utils_get_tag_search_weight ("keyword");
	const guint p = as_utils_get_tag_search_weight ("pkgname");
	const guint m = as_utils_get_tag_search_weight ("mediatype");
#else
	const guint n = AS_SEARCH_TOKEN_MATCH_NAME;
	const guint su = AS_SEARCH_TOKEN_MATCH_SUMMARY;
	const guint k = AS_SEARCH_TOKEN_MATCH_KEYWORD;
	const guint p = AS_SEARCH_TOKEN_MATCH_PKGNAME;
	const guint m = AS_SEARCH_TOKEN_MATCH_MEDIATYPE;
#endif
	/* The keywords are chosen so that stemming does not change them, as
	 * libxmlb may be built without libstemmer. The ID match is not part of
	 * the match value, and the origin query currently never matches. */
	struct {
		const gchar *keywords[3];
		const gchar *expected;
		guint values[3];
	} tests[] = {
		{ { "editor", NULL },
		  "org.example.Editor.SpellCheck:test-one:0,org.example.Editor:test-one:0,"
		  "org.example.Editor:test-one:%u,org.example.EditorTwo:test-two:%u",
		  { n | n / 2 | p | p / 2, n | su | p | p / 2 } },
		{ { "text", "editor", NULL },
		  "org.example.Editor:test-one:%u,org.example.EditorTwo:test-two:%u",
		  { n | n / 2 | su | p | p / 2 | m, n | su | p | p / 2 } },
		{ { "edit", NULL },
		  "org.example.Editor.SpellCheck:test-one:%u,org.example.Editor:test-one:0,"
		  "org.example.Editor:test-one:%u,org.example.EditorTwo:test-two:%u",
		  { su, n | n / 2 | su | p | p / 2, n | su | p | p / 2 } },
		{ { "photo", NULL }, "org.example.Photos:test-one:%u", { n | su | p | p / 2 } },
		{ { "runner", NULL }, "org.example.Runner:test-two:%u", { n | p | p / 2 } },
		{ { "launcher", NULL }, "org.example.Runner:test-two:%u", { k } },
		{ { "spell", NULL },
		  "org.example.Editor.SpellCheck:test-one:%u,org.example.Editor:test-one:0",
		  { n | su } },
		{ { "plain", NULL }, "org.example.Editor:test-one:%u", { m } },
		{ { "test", NULL }, "org.example.EditorTwo:test-two:%u", { su } },
		{ { "Textdateien", NULL }, "org.example.Editor:test-one:%u", { su } },
		{ { "editor", "missing", NULL }, "", { 0 } },
		{ { "zzzz", NULL }, "", { 0 } },
	};

	g_test_dbus_up (bus);
	connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
	g_assert_no_error (error);
	plugin = g_object_new (gs_test_plugin_get_type (),
			       "name", "test",
			       "session-bus-connection", connection,
			       "system-bus-connection", connection,
			       NULL);

	fixup = xb_builder_fixup_new ("TextTokenize",
				      gs_appstream_search_tokenize_cb,
				      NULL, NULL);
	xb_builder_fixup_set_max_depth (fixup, 4);
	for (gsize i = 0; i < G_N_ELEMENTS (xmls); i++) {
		g_autoptr(XbBuilderSource) source = xb_builder_source_new ();

		xb_builder_source_add_fixup (source, fixup);
		xb_builder_source_load_xml (source, xmls[i], XB_BUILDER_SOURCE_FLAG_NONE, &error);
		g_assert_no_error (error);
		xb_builder_import_source (builder, source);
	}
	silo = xb_builder_compile (builder, XB_BUILDER_COMPILE_FLAG_NONE, NULL, &error);
	g_assert_no_error (error);
	g_assert_nonnull (silo);

	for (gsize i = 0; i < G_N_ELEMENTS (tests); i++) {
		g_autofree gchar *results = search (plugin, silo, tests[i].keywords);
		g_autofree gchar *expected = NULL;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
		expected = g_strdup_printf (tests[i].expected,
					    tests[i].values[0],
					    tests[i].values[1],
					    tests[i].values[2]);
#pragma GCC diagnostic pop
		g_test_message ("%s %s: %s", tests[i].keywords[0],
				tests[i].keywords[1] != NULL ? tests[i].keywords[1] : "",
				results);
		g_assert_cmpstr (results, ==, expected);
	}

	g_clear_object (&plugin);
	g_clear_object (&connection);
	g_test_dbus_down (bus);
}

int
main (int argc, char **argv)
{
	gs_test_init (&argc, &argv);

	g_test_add_func ("/gnome-software/lib/appstream/search", gs_appstream_search_func);

	return g_test_run ();
}
