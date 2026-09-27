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

/* A plugin which does nothing, as the plugin cache needs one */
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

static const gchar *test_xml =
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	"<components origin=\"test-one\" version=\"0.9\">\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Game</id>\n"
	"    <name>Game</name>\n"
	"    <summary>Play a game</summary>\n"
	"    <description><p>A game to play.</p></description>\n"
	"    <bundle type=\"flatpak\">app/org.example.Game/x86_64/stable</bundle>\n"
	"  </component>\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Editor</id>\n"
	"    <name>Editor</name>\n"
	"    <summary>Edit text</summary>\n"
	"    <pkgname>example-editor</pkgname>\n"
	"  </component>\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Wildcard</id>\n"
	"    <summary>Has neither a name nor a metadata license</summary>\n"
	"  </component>\n"
	"  <component type=\"desktop-application\">\n"
	"    <id>org.example.Broken</id>\n"
	"    <name>Broken</name>\n"
	"    <bundle type=\"flatpak\">app/org.example.Broken</bundle>\n"
	"  </component>\n"
	"</components>\n";

static XbNode *
find_component (XbSilo *silo, const gchar *id)
{
	g_autofree gchar *xpath = g_strdup_printf ("components/component/id[text()='%s']/..", id);
	g_autoptr(GError) error = NULL;
	XbNode *component = xb_silo_query_first (silo, xpath, &error);

	g_assert_no_error (error);
	g_assert_nonnull (component);
	return component;
}

/* Creating an app for a component caches it under the unique ID it gets, and
 * the next call finds it from the component alone, without creating another
 * app. Only a created app is refined for the flags. */
static void
gs_appstream_create_app_full_func (void)
{
	g_autoptr(GTestDBus) bus = g_test_dbus_new (G_TEST_DBUS_NONE);
	g_autoptr(GDBusConnection) connection = NULL;
	g_autoptr(GsPlugin) plugin = NULL;
	g_autoptr(XbBuilder) builder = xb_builder_new ();
	g_autoptr(XbBuilderSource) source = xb_builder_source_new ();
	g_autoptr(XbSilo) silo = NULL;
	g_autoptr(GError) error = NULL;
	struct {
		const gchar *id;
		const gchar *unique_id;
	} tests[] = {
		{ "org.example.Game", "user/flatpak/test-one/org.example.Game/stable" },
		{ "org.example.Editor", "user/package/test-one/org.example.Editor/*" },
	};

	g_test_dbus_up (bus);
	connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
	g_assert_no_error (error);
	plugin = g_object_new (gs_test_plugin_get_type (),
			       "name", "test",
			       "session-bus-connection", connection,
			       "system-bus-connection", connection,
			       NULL);

	xb_builder_source_load_xml (source, test_xml, XB_BUILDER_SOURCE_FLAG_NONE, &error);
	g_assert_no_error (error);
	xb_builder_import_source (builder, source);
	silo = xb_builder_compile (builder, XB_BUILDER_COMPILE_FLAG_NONE, NULL, &error);
	g_assert_no_error (error);
	g_assert_nonnull (silo);

	for (gsize i = 0; i < G_N_ELEMENTS (tests); i++) {
		g_autoptr(XbNode) component = find_component (silo, tests[i].id);
		g_autoptr(GsApp) app = NULL;
		g_autoptr(GsApp) app2 = NULL;
		g_autoptr(GsApp) app3 = NULL;
		gboolean created = FALSE;

		app = gs_appstream_create_app_full (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER,
						    GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION, NULL,
						    &created, &error);
		g_assert_no_error (error);
		g_assert_nonnull (app);
		g_assert_true (created);
		g_assert_cmpstr (gs_app_get_unique_id (app), ==, tests[i].unique_id);
		g_assert_false (gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD));

		/* found in the cache, as it is */
		app2 = gs_appstream_create_app_full (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER,
						     GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON, NULL,
						     &created, &error);
		g_assert_no_error (error);
		g_assert_true (app2 == app);
		g_assert_false (created);

		/* and by the plain function too */
		app3 = gs_appstream_create_app (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER, &error);
		g_assert_no_error (error);
		g_assert_true (app3 == app);
	}

	/* the created app was refined for the flags */
	{
		g_autoptr(XbNode) component = find_component (silo, "org.example.Game");
		g_autoptr(GsApp) app = gs_appstream_create_app (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER, &error);

		g_assert_no_error (error);
		g_assert_nonnull (gs_app_get_description (app));
		g_assert_true (g_str_has_prefix (gs_app_get_description (app), "A game to play."));
	}

	/* wildcards are never cached */
	{
		g_autoptr(XbNode) component = find_component (silo, "org.example.Wildcard");
		g_autoptr(GsApp) app = NULL;
		g_autoptr(GsApp) app2 = NULL;
		gboolean created = FALSE;

		app = gs_appstream_create_app_full (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER,
						    GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID, NULL, &created, &error);
		g_assert_no_error (error);
		g_assert_true (created);
		g_assert_true (gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD));

		app2 = gs_appstream_create_app_full (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER,
						     GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID, NULL, &created, &error);
		g_assert_no_error (error);
		g_assert_true (created);
		g_assert_true (app2 != app);
	}

	/* an invalid flatpak ref fails every time */
	for (guint i = 0; i < 2; i++) {
		g_autoptr(XbNode) component = find_component (silo, "org.example.Broken");
		g_autoptr(GsApp) app = NULL;
		g_autoptr(GError) error_local = NULL;

		app = gs_appstream_create_app (plugin, silo, component, "", AS_COMPONENT_SCOPE_USER, &error_local);
		g_assert_error (error_local, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_NOT_SUPPORTED);
		g_assert_null (app);
	}

	g_clear_object (&plugin);
	g_clear_object (&connection);
	g_test_dbus_down (bus);
}

int
main (int argc, char **argv)
{
	gs_test_init (&argc, &argv);

	g_test_add_func ("/gnome-software/lib/appstream/create-app-full", gs_appstream_create_app_full_func);

	return g_test_run ();
}
