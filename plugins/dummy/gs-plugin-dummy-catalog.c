/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <config.h>

#include <string.h>
#include <glib/gstdio.h>
#include <gnome-software.h>

#include "gs-plugin-dummy-catalog.h"

/*
 * SECTION:
 * A fake backend for the flow tests in tests/flows: a small, coherent
 * catalogue of apps read from the key file GS_TEST_DUMMY_CATALOG, which can
 * behave the way the Flatpak plugin does.
 *
 * The [catalog] group sets the timing of each operation and the Flatpak
 * profile, every other group is an app. See tests/flows/README.md for the
 * keys. The plugin disables itself when GS_TEST_DUMMY_CATALOG is not set.
 *
 * With profile=flatpak (each switch can also be set on its own):
 *  - uninstall_progress=none: no progress while removing, as libflatpak;
 *  - job_tail_ms: the job goes on after the operation is done (triggers,
 *    pruning, refresh), and state_at=op-done|job-end sets when the new
 *    state is known;
 *  - new_object_after_op: the plugin cache is emptied at the end of each
 *    operation, so later lookups create a second GsApp for the same app;
 *  - installed_changed_after_op: a reload is requested after each
 *    operation, as the file monitor of the installation does;
 *  - export_desktop_ms: the desktop file of an app is exported this long
 *    before its install is done;
 *  - serial_ops: one operation runs at a time, the others wait for it, as
 *    in the long running worker of the Flatpak plugin;
 *  - refresh_cached_after_op: when an operation is done, the state of the
 *    app's object in the plugin cache is looked up too, if it is not the
 *    job's object; without it, only the job's object changes state.
 *
 * Two more switches, off unless set:
 *  - lookup_ignores_updates: a state lookup finds an updatable app
 *    installed, as Flatpak's finds the installed ref and does not ask the
 *    remote whether it has an update;
 *  - updates_need_network: the list of updates is empty while the network
 *    is unavailable, as libflatpak resolves the refs of a remote it cannot
 *    reach to their installed commits.
 *
 * branch_when_installed=<branch> gives an installed app a branch, which it
 * has none of while it is only available, so that an install gives the app
 * another unique ID, as a package or an app from the AppStream data gets
 * its full one once it is installed.
 *
 * generate=<n> adds n available apps, org.flows.Tile001 and on, in the
 * desktop categories of generate_categories, for flows which need many
 * apps, such as a category page.
 *
 * An app can be featured and curated (featured=true, curated=true), have
 * been released some days ago (released_days_ago=<n>), have more launchers
 * than its own (launchers=<list>, exported as <id>.<launcher>.desktop with
 * X-Flatpak=<id>, as Flatpak exports those of LibreOffice, which its
 * AppStream data does not list), provide tags such as
 * MIME types (provides=<list>), which the overview and the extras page ask
 * for, and come from a repository (repository=<name>), which the flow can
 * disable. An app lists its addons (addons=<list> of the IDs of other
 * groups, with kind=addon), which a refine for the addons gives it.
 *
 * An updatable app with offline=true is updated offline, as a package is:
 * the Updates page lists it under Requires Restart, and a download of its
 * update (update_ms) leaves it downloaded, with nothing more to download.
 *
 * An updatable app with critical=true has a critical update (its update
 * urgency is AS_URGENCY_KIND_CRITICAL), as the update monitor sees it.
 *
 * An app with untranslated=true has translations, but none in the language of
 * the user, and a page to contribute one, which the details page says.
 *
 * An updatable app with needs_reboot=true needs a reboot for its update, and
 * kind=os-update makes it the operating system: together, the update of an
 * rpm-ostree deployment, under Requires Restart with Restart & Update.
 *
 * An app with kind=os-upgrade is a distro upgrade: no list of apps has it,
 * the Updates page lists it as an upgrade (with its version=), and its
 * download takes upgrade_ms and leaves it ready to install.
 *
 * An app with kind=package is a plain package of the system, as PackageKit
 * lists them: no desktop app, but a generic component of the system scope.
 * The generic-updates plugin groups the updatable ones under its System
 * Updates proxy, and an update of the proxy runs on them, one after the
 * other, as for any app of the plugin.
 *
 * The group [app <id>@<origin>] is the app <id> from another source: an
 * alternate of the app with the origin <origin> and the packaging format
 * flatpak, as the same app from Flathub and from Fedora's Flatpaks.
 *
 * A link catalog://<id> opens the app <id> of the catalogue's own source,
 * as a new object rather than the one the lists of apps return, as the snap
 * plugin makes one for a snap:// link and one per channel for its sources.
 *
 * It runs entirely in the main thread, so it needs no locking. A flow can
 * inject failures and changes through the "fake" action of the action
 * group set as the "gs-ui-trace-fake" data of the plugin.
 */

typedef enum {
	CATALOG_STATE_AVAILABLE,
	CATALOG_STATE_INSTALLED,
	CATALOG_STATE_UPDATABLE,
} CatalogState;

typedef struct {
	gchar		*key;  /* the ID, or <id>@<origin> for another source */
	gchar		*id;
	gchar		*origin;  /* (nullable) for the catalogue's own source */
	gchar		*name;
	gchar		*summary;
	AsComponentKind	 kind;
	CatalogState	 state;
	gboolean	 desktop;
	gchar		**launchers;  /* (nullable), its other launchers */
	gchar		**categories;  /* (nullable), desktop categories */
	gboolean	 featured;
	gboolean	 curated;
	gint		 released_days_ago;  /* < 0 when unset */
	gchar		**provides;  /* (nullable), such as MIME types */
	gchar		*repository;  /* (nullable) */
	gboolean	 repository_off;
	gchar		**addons;  /* (nullable), the IDs of its addons */
	gchar		**screenshots;  /* (nullable), the file:// URLs of its screenshots */
	gchar		*version;  /* (nullable) */
	gboolean	 offline;  /* its update is installed offline */
	gboolean	 needs_reboot;  /* its update needs a reboot (GS_APP_QUIRK_NEEDS_REBOOT) */
	gboolean	 untranslated;  /* it has translations, but none in the user's language */
	gboolean	 critical;  /* its update is critical (AS_URGENCY_KIND_CRITICAL) */
	gboolean	 upgrade;  /* a distro upgrade, which no list of apps has */
	gboolean	 downloaded;  /* the offline update was downloaded */
} CatalogEntry;

struct _GsPluginDummyCatalog {
	GsPlugin		 parent;

	GHashTable		*entries;  /* (element-type utf8 CatalogEntry), by key */
	GPtrArray		*order;  /* (element-type utf8), the keys in file order */
	GSimpleActionGroup	*fake_actions;

	guint			 install_ms;
	guint			 uninstall_ms;
	guint			 update_ms;
	guint			 upgrade_ms;
	guint			 refine_ms;
	guint			 slow_refine_ms;
	guint			 list_updates_ms;
	guint			 search_ms;
	guint			 category_ms;
	guint			 refresh_ms;
	guint			 job_tail_ms;
	gint			 export_desktop_ms;  /* < 0 to export when done */
	gboolean		 state_at_job_end;
	gboolean		 uninstall_progress;
	gboolean		 new_object_after_op;
	gboolean		 installed_changed_after_op;
	gboolean		 serial_ops;
	gboolean		 refresh_cached_after_op;
	gboolean		 refine_state_at_start;
	GQueue			 waiting_ops;  /* (element-type GTask) */
	gboolean		 op_running;

	gboolean		 fail_next_install;
	gboolean		 fail_next_uninstall;
	gboolean		 fail_next_update;
	gboolean		 fail_next_upgrade;
	gboolean		 fail_list_updates;
	gboolean		 lookup_ignores_updates;
	gboolean		 updates_need_network;
	gchar			*refresh_makes_updatable;  /* (nullable) */
	gchar			*branch_when_installed;  /* (nullable) */
};

G_DEFINE_TYPE (GsPluginDummyCatalog, gs_plugin_dummy_catalog, GS_TYPE_PLUGIN)

static void
catalog_entry_free (CatalogEntry *entry)
{
	g_free (entry->key);
	g_free (entry->id);
	g_free (entry->origin);
	g_free (entry->name);
	g_free (entry->summary);
	g_strfreev (entry->launchers);
	g_strfreev (entry->categories);
	g_strfreev (entry->provides);
	g_free (entry->repository);
	g_strfreev (entry->addons);
	g_strfreev (entry->screenshots);
	g_free (entry->version);
	g_free (entry);
}

static void
gs_plugin_dummy_catalog_init (GsPluginDummyCatalog *self)
{
	GsPlugin *plugin = GS_PLUGIN (self);

	if (g_getenv ("GS_TEST_DUMMY_CATALOG") == NULL) {
		gs_plugin_set_enabled (plugin, FALSE);
		return;
	}

	gs_plugin_add_rule (plugin, GS_PLUGIN_RULE_RUN_AFTER, "appstream");
	self->entries = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify) catalog_entry_free);
	self->order = g_ptr_array_new ();
}

static void
gs_plugin_dummy_catalog_dispose (GObject *object)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (object);

	g_clear_pointer (&self->order, g_ptr_array_unref);
	g_clear_pointer (&self->entries, g_hash_table_unref);
	g_clear_object (&self->fake_actions);
	g_clear_pointer (&self->refresh_makes_updatable, g_free);
	g_clear_pointer (&self->branch_when_installed, g_free);
	g_queue_clear_full (&self->waiting_ops, g_object_unref);

	G_OBJECT_CLASS (gs_plugin_dummy_catalog_parent_class)->dispose (object);
}

/* The catalogue */

static guint
get_ms (GKeyFile    *key_file,
        const gchar *key,
        guint        default_value)
{
	g_autoptr(GError) local_error = NULL;
	gint value = g_key_file_get_integer (key_file, "catalog", key, &local_error);

	if (local_error != NULL || value < 0)
		return default_value;
	return (guint) value;
}

static gboolean
get_switch (GKeyFile    *key_file,
            const gchar *key,
            gboolean     default_value)
{
	g_autoptr(GError) local_error = NULL;
	gboolean value = g_key_file_get_boolean (key_file, "catalog", key, &local_error);

	if (local_error != NULL)
		return default_value;
	return value;
}

static CatalogState
catalog_state_from_string (const gchar *state)
{
	if (g_strcmp0 (state, "installed") == 0)
		return CATALOG_STATE_INSTALLED;
	if (g_strcmp0 (state, "updatable") == 0)
		return CATALOG_STATE_UPDATABLE;
	return CATALOG_STATE_AVAILABLE;
}

static AsComponentKind
catalog_kind_from_string (const gchar *kind)
{
	if (g_strcmp0 (kind, "addon") == 0)
		return AS_COMPONENT_KIND_ADDON;
	if (g_strcmp0 (kind, "runtime") == 0)
		return AS_COMPONENT_KIND_RUNTIME;
	if (g_strcmp0 (kind, "os-upgrade") == 0 || g_strcmp0 (kind, "os-update") == 0)
		return AS_COMPONENT_KIND_OPERATING_SYSTEM;
	if (g_strcmp0 (kind, "package") == 0)
		return AS_COMPONENT_KIND_GENERIC;
	return AS_COMPONENT_KIND_DESKTOP_APP;
}

static gchar *
get_desktop_file_path (const gchar *id)
{
	g_autofree gchar *basename = g_strconcat (id, ".desktop", NULL);
	return g_build_filename (g_get_user_data_dir (), "applications", basename, NULL);
}

static gchar *
get_launcher_id (CatalogEntry *entry,
                 const gchar  *launcher)
{
	return g_strconcat (entry->id, ".", launcher, NULL);
}

static void
write_desktop_file (const gchar *id,
                    const gchar *contents)
{
	g_autofree gchar *path = get_desktop_file_path (id);
	g_autoptr(GError) local_error = NULL;

	if (!gs_mkdir_parent (path, &local_error) ||
	    !g_file_set_contents (path, contents, -1, &local_error))
		g_warning ("Failed to export %s: %s", path, local_error->message);
}

static void
export_desktop_file (CatalogEntry *entry)
{
	g_autofree gchar *contents = NULL;

	if (!entry->desktop)
		return;

	contents = g_strdup_printf ("[Desktop Entry]\n"
				    "Type=Application\n"
				    "Name=%s\n"
				    "Exec=true\n",
				    entry->name);
	write_desktop_file (entry->id, contents);

	for (guint i = 0; entry->launchers != NULL && entry->launchers[i] != NULL; i++) {
		g_autofree gchar *launcher_id = get_launcher_id (entry, entry->launchers[i]);
		g_autofree gchar *launcher_contents = NULL;

		launcher_contents = g_strdup_printf ("[Desktop Entry]\n"
						     "Type=Application\n"
						     "Name=%s %s\n"
						     "Exec=true\n"
						     "X-Flatpak=%s\n",
						     entry->name, entry->launchers[i], entry->id);
		write_desktop_file (launcher_id, launcher_contents);
	}
}

static void
unexport_desktop_file (CatalogEntry *entry)
{
	g_autofree gchar *path = get_desktop_file_path (entry->id);

	g_unlink (path);

	for (guint i = 0; entry->launchers != NULL && entry->launchers[i] != NULL; i++) {
		g_autofree gchar *launcher_id = get_launcher_id (entry, entry->launchers[i]);
		g_autofree gchar *launcher_path = get_desktop_file_path (launcher_id);

		g_unlink (launcher_path);
	}
}

static void
catalog_add_entry (GsPluginDummyCatalog *self,
                   CatalogEntry         *entry)
{
	if (entry->key == NULL)
		entry->key = g_strdup (entry->id);
	g_hash_table_insert (self->entries, entry->key, entry);
	g_ptr_array_add (self->order, entry->key);

	if (entry->state != CATALOG_STATE_AVAILABLE)
		export_desktop_file (entry);
}

static void
catalog_generate (GsPluginDummyCatalog *self,
                  GKeyFile             *key_file)
{
	guint n_apps = get_ms (key_file, "generate", 0);
	g_auto(GStrv) categories = g_key_file_get_string_list (key_file, "catalog", "generate_categories", NULL, NULL);

	for (guint i = 1; i <= n_apps; i++) {
		CatalogEntry *entry = g_new0 (CatalogEntry, 1);

		entry->id = g_strdup_printf ("org.flows.Tile%03u", i);
		entry->name = g_strdup_printf ("Tile %03u", i);
		entry->summary = g_strdup_printf ("The generated app %u of the flow tests", i);
		entry->kind = AS_COMPONENT_KIND_DESKTOP_APP;
		entry->state = CATALOG_STATE_AVAILABLE;
		entry->desktop = TRUE;
		entry->categories = g_strdupv (categories);
		entry->released_days_ago = -1;
		catalog_add_entry (self, entry);
	}
}

/* Reads the screenshots of an app group as file:// URLs. A relative path is
 * one from the directory of the flow file, GS_TEST_DUMMY_CATALOG_DIR, as
 * run.sh hands over a copy of the catalogue */
static gchar **
catalog_get_screenshots (GKeyFile    *key_file,
                         const gchar *group,
                         const gchar *filename)
{
	g_auto(GStrv) paths = g_key_file_get_string_list (key_file, group, "screenshots", NULL, NULL);
	g_autofree gchar *dir = NULL;
	g_autoptr(GStrvBuilder) urls = NULL;

	if (paths == NULL)
		return NULL;

	dir = (g_getenv ("GS_TEST_DUMMY_CATALOG_DIR") != NULL) ?
		g_strdup (g_getenv ("GS_TEST_DUMMY_CATALOG_DIR")) : g_path_get_dirname (filename);
	urls = g_strv_builder_new ();
	for (guint i = 0; paths[i] != NULL; i++) {
		g_autofree gchar *path = g_path_is_absolute (paths[i]) ?
			g_strdup (paths[i]) : g_build_filename (dir, paths[i], NULL);
		g_autoptr(GFile) file = g_file_new_for_path (path);

		g_strv_builder_take (urls, g_file_get_uri (file));
	}
	return g_strv_builder_end (urls);
}

static gboolean
catalog_load (GsPluginDummyCatalog  *self,
              const gchar           *filename,
              GError               **error)
{
	g_autoptr(GKeyFile) key_file = g_key_file_new ();
	g_auto(GStrv) groups = NULL;
	g_autofree gchar *profile = NULL;
	g_autofree gchar *state_at = NULL;
	g_autofree gchar *uninstall_progress = NULL;
	gboolean flatpak;

	if (!g_key_file_load_from_file (key_file, filename, G_KEY_FILE_NONE, error))
		return FALSE;

	profile = g_key_file_get_string (key_file, "catalog", "profile", NULL);
	flatpak = g_strcmp0 (profile, "flatpak") == 0;

	self->install_ms = get_ms (key_file, "install_ms", 1000);
	self->uninstall_ms = get_ms (key_file, "uninstall_ms", 1000);
	self->update_ms = get_ms (key_file, "update_ms", 1000);
	self->upgrade_ms = get_ms (key_file, "upgrade_ms", 2000);
	self->refine_ms = get_ms (key_file, "refine_ms", 0);
	self->slow_refine_ms = get_ms (key_file, "slow_refine_ms", 0);
	self->list_updates_ms = get_ms (key_file, "list_updates_ms", 0);
	self->search_ms = get_ms (key_file, "search_ms", 0);
	self->category_ms = get_ms (key_file, "category_ms", 0);
	self->refresh_ms = get_ms (key_file, "refresh_ms", 1000);
	self->job_tail_ms = get_ms (key_file, "job_tail_ms", flatpak ? 1000 : 0);
	self->export_desktop_ms = (gint) get_ms (key_file, "export_desktop_ms", flatpak ? 200 : 0);
	self->new_object_after_op = get_switch (key_file, "new_object_after_op", flatpak);
	self->installed_changed_after_op = get_switch (key_file, "installed_changed_after_op", flatpak);
	self->serial_ops = get_switch (key_file, "serial_ops", flatpak);
	self->refresh_cached_after_op = get_switch (key_file, "refresh_cached_after_op", TRUE);
	self->refine_state_at_start = get_switch (key_file, "refine_state_at_start", FALSE);
	self->lookup_ignores_updates = get_switch (key_file, "lookup_ignores_updates", FALSE);
	self->updates_need_network = get_switch (key_file, "updates_need_network", FALSE);
	state_at = g_key_file_get_string (key_file, "catalog", "state_at", NULL);
	self->state_at_job_end = g_strcmp0 (state_at, "job-end") == 0;
	uninstall_progress = g_key_file_get_string (key_file, "catalog", "uninstall_progress", NULL);
	self->uninstall_progress = (uninstall_progress != NULL) ? g_strcmp0 (uninstall_progress, "none") != 0 : !flatpak;
	self->refresh_makes_updatable = g_key_file_get_string (key_file, "catalog", "refresh_makes_updatable", NULL);
	self->branch_when_installed = g_key_file_get_string (key_file, "catalog", "branch_when_installed", NULL);

	groups = g_key_file_get_groups (key_file, NULL);
	for (guint i = 0; groups[i] != NULL; i++) {
		CatalogEntry *entry;
		g_autofree gchar *state = NULL;
		g_autofree gchar *kind = NULL;

		if (!g_str_has_prefix (groups[i], "app "))
			continue;

		entry = g_new0 (CatalogEntry, 1);
		entry->key = g_strdup (groups[i] + strlen ("app "));
		if (strchr (entry->key, '@') != NULL) {
			entry->id = g_strndup (entry->key, strchr (entry->key, '@') - entry->key);
			entry->origin = g_strdup (strchr (entry->key, '@') + 1);
		} else {
			entry->id = g_strdup (entry->key);
		}
		entry->name = g_key_file_get_string (key_file, groups[i], "name", NULL);
		if (entry->name == NULL)
			entry->name = g_strdup (entry->id);
		entry->summary = g_key_file_get_string (key_file, groups[i], "summary", NULL);
		if (entry->summary == NULL)
			entry->summary = g_strdup_printf ("The %s app of the flow tests", entry->name);
		state = g_key_file_get_string (key_file, groups[i], "state", NULL);
		entry->state = catalog_state_from_string (state);
		kind = g_key_file_get_string (key_file, groups[i], "kind", NULL);
		entry->kind = catalog_kind_from_string (kind);
		entry->upgrade = g_strcmp0 (kind, "os-upgrade") == 0;
		entry->desktop = entry->kind == AS_COMPONENT_KIND_DESKTOP_APP &&
				 !g_key_file_has_key (key_file, groups[i], "desktop", NULL);
		if (g_key_file_has_key (key_file, groups[i], "desktop", NULL))
			entry->desktop = g_key_file_get_boolean (key_file, groups[i], "desktop", NULL);
		entry->launchers = g_key_file_get_string_list (key_file, groups[i], "launchers", NULL, NULL);
		entry->categories = g_key_file_get_string_list (key_file, groups[i], "categories", NULL, NULL);
		entry->featured = g_key_file_get_boolean (key_file, groups[i], "featured", NULL);
		entry->curated = g_key_file_get_boolean (key_file, groups[i], "curated", NULL);
		entry->released_days_ago = -1;
		if (g_key_file_has_key (key_file, groups[i], "released_days_ago", NULL))
			entry->released_days_ago = MAX (0, g_key_file_get_integer (key_file, groups[i], "released_days_ago", NULL));
		entry->provides = g_key_file_get_string_list (key_file, groups[i], "provides", NULL, NULL);
		entry->repository = g_key_file_get_string (key_file, groups[i], "repository", NULL);
		entry->addons = g_key_file_get_string_list (key_file, groups[i], "addons", NULL, NULL);
		entry->screenshots = catalog_get_screenshots (key_file, groups[i], filename);
		entry->version = g_key_file_get_string (key_file, groups[i], "version", NULL);
		entry->offline = g_key_file_get_boolean (key_file, groups[i], "offline", NULL);
		entry->needs_reboot = g_key_file_get_boolean (key_file, groups[i], "needs_reboot", NULL);
		entry->untranslated = g_key_file_get_boolean (key_file, groups[i], "untranslated", NULL);
		entry->critical = g_key_file_get_boolean (key_file, groups[i], "critical", NULL);

		catalog_add_entry (self, entry);
	}

	catalog_generate (self, key_file);

	return TRUE;
}

static GsAppState
catalog_entry_get_app_state (CatalogEntry *entry)
{
	switch (entry->state) {
	case CATALOG_STATE_INSTALLED:
		return GS_APP_STATE_INSTALLED;
	case CATALOG_STATE_UPDATABLE:
		return entry->offline ? GS_APP_STATE_UPDATABLE : GS_APP_STATE_UPDATABLE_LIVE;
	case CATALOG_STATE_AVAILABLE:
	default:
		/* no longer available from a disabled repository */
		if (entry->repository_off)
			return GS_APP_STATE_UNAVAILABLE;
		return GS_APP_STATE_AVAILABLE;
	}
}

static CatalogEntry *
lookup_entry (GsPluginDummyCatalog *self,
              GsApp                *app)
{
	const gchar *origin = gs_app_get_origin (app);
	g_autofree gchar *key = NULL;

	if (gs_app_get_id (app) == NULL)
		return NULL;
	if (origin == NULL || g_str_equal (origin, "dummy-catalog"))
		return g_hash_table_lookup (self->entries, gs_app_get_id (app));
	key = g_strdup_printf ("%s@%s", gs_app_get_id (app), origin);
	return g_hash_table_lookup (self->entries, key);
}

/* Gives @app the branch of an installed app (branch_when_installed), or
 * none while it is only available */
static void
set_branch (GsPluginDummyCatalog *self,
            GsApp                *app,
            CatalogEntry         *entry)
{
	if (self->branch_when_installed == NULL)
		return;
	gs_app_set_branch (app, entry->state != CATALOG_STATE_AVAILABLE ?
			   self->branch_when_installed : NULL);
}

/* Gives @app a screenshot for each file of its entry, as Flathub's
 * catalogue does: a thumbnail at the size of the details page and the
 * source image, here with no size, as metainfo files often have it */
static void
add_screenshots (GsApp        *app,
                 CatalogEntry *entry)
{
	for (guint i = 0; entry->screenshots != NULL && entry->screenshots[i] != NULL; i++) {
		g_autoptr(AsScreenshot) ss = as_screenshot_new ();
		g_autoptr(AsImage) thumbnail = as_image_new ();
		g_autoptr(AsImage) source = as_image_new ();
		/* one word, so that a rule can name it */
		g_autofree gchar *caption = g_strdup_printf ("%s-%u", entry->name, i + 1);

		as_screenshot_set_kind (ss, (i == 0) ? AS_SCREENSHOT_KIND_DEFAULT : AS_SCREENSHOT_KIND_EXTRA);
		as_screenshot_set_caption (ss, caption, NULL);
		as_image_set_kind (thumbnail, AS_IMAGE_KIND_THUMBNAIL);
		as_image_set_url (thumbnail, entry->screenshots[i]);
		as_image_set_width (thumbnail, 624);
		as_image_set_height (thumbnail, 351);
		as_screenshot_add_image (ss, thumbnail);
		as_image_set_kind (source, AS_IMAGE_KIND_SOURCE);
		as_image_set_url (source, entry->screenshots[i]);
		as_screenshot_add_image (ss, source);
		gs_app_add_screenshot (app, ss);
	}
}

/* Returns a new object for the app of @entry */
static GsApp *
new_app (GsPluginDummyCatalog *self,
         CatalogEntry         *entry)
{
	GsPlugin *plugin = GS_PLUGIN (self);
	g_autoptr(GsApp) app = gs_app_new (entry->id);
	g_autoptr(GIcon) icon = NULL;

	gs_app_set_kind (app, entry->kind);
	if (entry->needs_reboot)
		gs_app_add_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT);
	if (entry->critical)
		gs_app_set_update_urgency (app, AS_URGENCY_KIND_CRITICAL);
	/* a package of the system, which generic-updates groups */
	if (entry->kind == AS_COMPONENT_KIND_GENERIC) {
		gs_app_set_scope (app, AS_COMPONENT_SCOPE_SYSTEM);
		gs_app_set_bundle_kind (app, AS_BUNDLE_KIND_PACKAGE);
	} else {
		gs_app_set_scope (app, AS_COMPONENT_SCOPE_USER);
	}
	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, entry->name);
	gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, entry->summary);
	gs_app_set_description (app, GS_APP_QUALITY_NORMAL, entry->summary);
	gs_app_set_origin (app, entry->origin != NULL ? entry->origin : "dummy-catalog");
	/* another source is a flatpak, which a packaging-format-preference names */
	if (entry->origin != NULL)
		gs_app_set_metadata (app, "GnomeSoftware::PackagingFormat", "flatpak");
	gs_app_set_version (app, entry->version != NULL ? entry->version : "1.0");
	gs_app_set_license (app, GS_APP_QUALITY_NORMAL, "GPL-2.0-or-later");
	if (entry->untranslated) {
		gs_app_set_has_translations (app, TRUE);
		gs_app_set_url (app, AS_URL_KIND_TRANSLATE, "https://example.org/translate");
	}
	gs_app_set_metadata (app, "GnomeSoftware::Creator", gs_plugin_get_name (plugin));
	gs_app_set_management_plugin (app, plugin);
	if (entry->desktop) {
		g_autofree gchar *desktop_id = g_strconcat (entry->id, ".desktop", NULL);
		gs_app_set_launchable (app, AS_LAUNCHABLE_KIND_DESKTOP_ID, desktop_id);
	}
	icon = g_themed_icon_new ("application-x-executable");
	/* the carousel of the overview shows only apps with a large icon */
	if (entry->featured)
		gs_icon_set_width (icon, 128);
	gs_app_add_icon (app, icon);
	add_screenshots (app, entry);
	if (entry->released_days_ago >= 0)
		gs_app_set_release_date (app, (guint64) (g_get_real_time () / G_USEC_PER_SEC) -
					 (guint64) entry->released_days_ago * 24 * 60 * 60);
	if (entry->state == CATALOG_STATE_UPDATABLE)
		gs_app_set_update_details_text (app, "Fixes from the flow tests.");
	gs_app_set_state (app, catalog_entry_get_app_state (entry));
	set_branch (self, app, entry);

	return g_steal_pointer (&app);
}

/* Returns the plugin's object for the app, creating it when the cache has
 * none, as the Flatpak plugin does */
static GsApp *
get_app (GsPluginDummyCatalog *self,
         CatalogEntry         *entry)
{
	GsPlugin *plugin = GS_PLUGIN (self);
	g_autoptr(GsApp) app = gs_plugin_cache_lookup (plugin, entry->key);

	if (app != NULL)
		return g_steal_pointer (&app);

	app = new_app (self, entry);
	gs_plugin_cache_add (plugin, entry->key, app);
	return g_steal_pointer (&app);
}

/* Gives @app the objects of the addons its entry lists */
static void
add_addons (GsPluginDummyCatalog *self,
            GsApp                *app,
            CatalogEntry         *entry)
{
	g_autoptr(GsAppList) addons = NULL;

	if (entry->addons == NULL)
		return;

	addons = gs_app_list_new ();
	for (guint i = 0; entry->addons[i] != NULL; i++) {
		CatalogEntry *addon_entry = g_hash_table_lookup (self->entries, entry->addons[i]);
		g_autoptr(GsApp) addon = NULL;

		if (addon_entry == NULL)
			continue;
		addon = get_app (self, addon_entry);
		gs_app_list_add (addons, addon);
	}
	gs_app_add_addons (app, addons);
}

/* Whether an operation on the app runs, which owns its state */
static gboolean
state_is_transient (GsAppState state)
{
	return state == GS_APP_STATE_INSTALLING || state == GS_APP_STATE_REMOVING ||
	       state == GS_APP_STATE_DOWNLOADING || state == GS_APP_STATE_QUEUED_FOR_INSTALL;
}

static void
refine_app (GsPluginDummyCatalog       *self,
            GsApp                      *app,
            GsPluginRefineRequireFlags  require_flags,
            gboolean                    lookup_state,
            GsAppState                  state_at_start)
{
	CatalogEntry *entry = lookup_entry (self, app);
	gboolean transient;

	if (entry == NULL || !gs_app_has_management_plugin (app, GS_PLUGIN (self)))
		return;

	/* with refine_state_at_start, the refine sets the state it read when
	 * it started, whatever happened to the app meanwhile, as a Flatpak
	 * refine which read the installed refs before an operation finished
	 * does (race R6). Otherwise the state is looked up when unknown, or
	 * whatever state the app has when the refine asks for a lookup, as
	 * with Flatpak; never while an operation on the app runs. */
	transient = state_is_transient (gs_app_get_state (app));
	if (state_at_start != GS_APP_STATE_UNKNOWN && !transient)
		gs_app_set_state (app, state_at_start);
	else if (lookup_state && !transient)
		gs_app_set_state (app, GS_APP_STATE_UNKNOWN);
	if (gs_app_get_state (app) == GS_APP_STATE_UNKNOWN)
		gs_app_set_state (app, catalog_entry_get_app_state (entry));
	if (lookup_state && !transient && self->lookup_ignores_updates &&
	    entry->state == CATALOG_STATE_UPDATABLE)
		gs_app_set_state (app, GS_APP_STATE_INSTALLED);

	if (require_flags & (GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE | GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE_DATA)) {
		gs_app_set_size_installed (app, GS_SIZE_TYPE_VALID, 10 * 1024 * 1024);
		gs_app_set_size_download (app, GS_SIZE_TYPE_VALID, entry->downloaded ? 0 : 5 * 1024 * 1024);
		gs_app_set_size_user_data (app, GS_SIZE_TYPE_VALID, 0);
		gs_app_set_size_cache_data (app, GS_SIZE_TYPE_VALID, 0);
	}

	if ((require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS) != 0) {
		g_autoptr(GsAppPermissions) permissions = gs_app_permissions_new ();
		gs_app_permissions_seal (permissions);
		gs_app_set_permissions (app, permissions);
	}

	if ((require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS) != 0)
		add_addons (self, app, entry);
}

/* A GTask done after a delay, or at once without one */

static gboolean
delay_done_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);

	if (!g_task_return_error_if_cancelled (task))
		g_task_return_boolean (task, TRUE);
	return G_SOURCE_REMOVE;
}

static void
return_after (GTask *task,
              guint  delay_ms)
{
	g_autoptr(GSource) source = NULL;

	if (delay_ms == 0) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	source = g_timeout_source_new (delay_ms);
	g_task_attach_source (task, source, delay_done_cb);
}

/* The plugin interface */

static void
gs_plugin_dummy_catalog_setup_async (GsPlugin            *plugin,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	g_autoptr(GError) local_error = NULL;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_setup_async);

	if (!catalog_load (self, g_getenv ("GS_TEST_DUMMY_CATALOG"), &local_error)) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_dummy_catalog_setup_finish (GsPlugin      *plugin,
                                      GAsyncResult  *result,
                                      GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_dummy_catalog_adopt_app (GsPlugin *plugin,
                                   GsApp    *app)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);

	if (lookup_entry (self, app) != NULL)
		gs_app_set_management_plugin (app, plugin);
}

typedef struct {
	GsAppList			*list;
	GsPluginRefineRequireFlags	 require_flags;
	gboolean			 lookup_state;
	GArray				*states_at_start;  /* (nullable) (element-type GsAppState) */
} RefineData;

static void
refine_data_free (RefineData *data)
{
	g_object_unref (data->list);
	g_clear_pointer (&data->states_at_start, g_array_unref);
	g_free (data);
}

static void
refine_delay_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data);

static void
gs_plugin_dummy_catalog_refine_async (GsPlugin                   *plugin,
                                      GsAppList                  *list,
                                      GsPluginRefineFlags         job_flags,
                                      GsPluginRefineRequireFlags  require_flags,
                                      GsPluginEventCallback       event_callback,
                                      void                       *event_user_data,
                                      GCancellable               *cancellable,
                                      GAsyncReadyCallback         callback,
                                      gpointer                    user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	g_autoptr(GTask) delay = NULL;
	RefineData *data;
	guint delay_ms = self->refine_ms;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_refine_async);

	/* the permissions and the size of the data take long to find out
	 * for an app which is not installed, as with Flatpak */
	if ((require_flags & (GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS | GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE_DATA)) != 0)
		delay_ms += self->slow_refine_ms;

	data = g_new0 (RefineData, 1);
	data->list = g_object_ref (list);
	data->require_flags = require_flags;
	data->lookup_state = (job_flags & GS_PLUGIN_REFINE_FLAGS_LOOKUP_STATE) != 0;
	if (self->refine_state_at_start) {
		data->states_at_start = g_array_new (FALSE, FALSE, sizeof (GsAppState));
		for (guint i = 0; i < gs_app_list_length (list); i++) {
			CatalogEntry *entry = lookup_entry (self, gs_app_list_index (list, i));
			GsAppState state = (entry != NULL) ? catalog_entry_get_app_state (entry) : GS_APP_STATE_UNKNOWN;

			g_array_append_val (data->states_at_start, state);
		}
	}
	g_task_set_task_data (task, data, (GDestroyNotify) refine_data_free);

	delay = g_task_new (plugin, cancellable, refine_delay_cb, g_steal_pointer (&task));
	return_after (delay, delay_ms);
}

static void
refine_delay_cb (GObject      *source_object,
                 GAsyncResult *result,
                 gpointer      user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	RefineData *data = g_task_get_task_data (task);
	g_autoptr(GError) local_error = NULL;

	if (!g_task_propagate_boolean (G_TASK (result), &local_error)) {
		gs_utils_error_convert_gio (&local_error);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	for (guint i = 0; i < gs_app_list_length (data->list); i++)
		refine_app (self, gs_app_list_index (data->list, i), data->require_flags,
			    data->lookup_state, data->states_at_start != NULL ?
			    g_array_index (data->states_at_start, GsAppState, i) : GS_APP_STATE_UNKNOWN);

	g_task_return_boolean (task, TRUE);
}

static gboolean
gs_plugin_dummy_catalog_refine_finish (GsPlugin      *plugin,
                                       GAsyncResult  *result,
                                       GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* A desktop group such as "Game::ActionGame" matches an app which is in all
 * of its categories */
static gboolean
entry_matches_desktop_group (CatalogEntry *entry,
                             const gchar  *desktop_group)
{
	g_auto(GStrv) parts = g_strsplit (desktop_group, "::", -1);

	if (entry->categories == NULL)
		return FALSE;

	for (guint i = 0; parts[i] != NULL; i++) {
		if (!g_strv_contains ((const gchar * const *) entry->categories, parts[i]))
			return FALSE;
	}

	return TRUE;
}

static gboolean
entry_matches_category (CatalogEntry *entry,
                        GsCategory   *category)
{
	GPtrArray *desktop_groups = gs_category_get_desktop_groups (category);

	for (guint i = 0; i < desktop_groups->len; i++) {
		if (entry_matches_desktop_group (entry, g_ptr_array_index (desktop_groups, i)))
			return TRUE;
	}

	return FALSE;
}

/* Whether the app was released at @since or later */
static gboolean
entry_released_since (CatalogEntry *entry,
                      GDateTime    *since)
{
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) released = NULL;

	if (entry->released_days_ago < 0)
		return FALSE;

	now = g_date_time_new_now_local ();
	released = g_date_time_add_days (now, -entry->released_days_ago);
	return g_date_time_compare (released, since) >= 0;
}

static gboolean
entry_matches_keywords (CatalogEntry        *entry,
                        const gchar * const *keywords)
{
	for (guint i = 0; keywords[i] != NULL; i++) {
		g_autofree gchar *keyword = g_utf8_strdown (keywords[i], -1);
		g_autofree gchar *id = g_utf8_strdown (entry->id, -1);
		g_autofree gchar *name = g_utf8_strdown (entry->name, -1);

		if (strstr (id, keyword) == NULL && strstr (name, keyword) == NULL)
			return FALSE;
	}

	return TRUE;
}

/* Answers from the catalogue as it is when asked, as a backend which lists
 * what it has and then takes a while to return it */
static GsAppList *
list_apps (GsPluginDummyCatalog *self,
           GsAppQuery           *query)
{
	g_autoptr(GsAppList) list = gs_app_list_new ();
	const gchar * const *keywords = NULL;
	GsApp *alternate_of = NULL;
	GsCategory *category = NULL;
	GsAppQueryTristate is_installed = GS_APP_QUERY_TRISTATE_UNSET;
	GsAppQueryTristate is_for_update = GS_APP_QUERY_TRISTATE_UNSET;
	GsAppQueryTristate is_featured = GS_APP_QUERY_TRISTATE_UNSET;
	GsAppQueryTristate is_curated = GS_APP_QUERY_TRISTATE_UNSET;
	GDateTime *released_since = NULL;
	const gchar *provides_tag = NULL;

	if (query != NULL) {
		keywords = gs_app_query_get_keywords (query);
		category = gs_app_query_get_category (query);
		alternate_of = gs_app_query_get_alternate_of (query);
		is_installed = gs_app_query_get_is_installed (query);
		is_for_update = gs_app_query_get_is_for_update (query);
		is_featured = gs_app_query_get_is_featured (query);
		is_curated = gs_app_query_get_is_curated (query);
		released_since = gs_app_query_get_released_since (query);
		if (gs_app_query_get_provides (query, &provides_tag) == GS_APP_QUERY_PROVIDES_UNKNOWN)
			provides_tag = NULL;
	}

	/* anything else, such as the apps of some developers, finds nothing */
	if (keywords == NULL && alternate_of == NULL && category == NULL &&
	    is_installed == GS_APP_QUERY_TRISTATE_UNSET &&
	    is_for_update == GS_APP_QUERY_TRISTATE_UNSET &&
	    is_featured == GS_APP_QUERY_TRISTATE_UNSET &&
	    is_curated == GS_APP_QUERY_TRISTATE_UNSET &&
	    released_since == NULL && provides_tag == NULL)
		return g_steal_pointer (&list);

	for (guint i = 0; i < self->order->len; i++) {
		CatalogEntry *entry = g_hash_table_lookup (self->entries, g_ptr_array_index (self->order, i));
		g_autoptr(GsApp) app = NULL;

		/* a distro upgrade is listed by list_distro_upgrades() only */
		if (entry->upgrade)
			continue;
		if (keywords != NULL && !entry_matches_keywords (entry, keywords))
			continue;
		if (alternate_of != NULL && g_strcmp0 (gs_app_get_id (alternate_of), entry->id) != 0)
			continue;
		if (category != NULL && !entry_matches_category (entry, category))
			continue;
		if (is_installed == GS_APP_QUERY_TRISTATE_TRUE && entry->state == CATALOG_STATE_AVAILABLE)
			continue;
		if (is_installed == GS_APP_QUERY_TRISTATE_FALSE && entry->state != CATALOG_STATE_AVAILABLE)
			continue;
		if (is_for_update == GS_APP_QUERY_TRISTATE_TRUE && entry->state != CATALOG_STATE_UPDATABLE)
			continue;
		if (is_for_update == GS_APP_QUERY_TRISTATE_TRUE && self->updates_need_network &&
		    !gs_plugin_get_network_available (GS_PLUGIN (self)))
			continue;
		if (is_featured != GS_APP_QUERY_TRISTATE_UNSET &&
		    entry->featured != (is_featured == GS_APP_QUERY_TRISTATE_TRUE))
			continue;
		if (is_curated != GS_APP_QUERY_TRISTATE_UNSET &&
		    entry->curated != (is_curated == GS_APP_QUERY_TRISTATE_TRUE))
			continue;
		if (released_since != NULL && !entry_released_since (entry, released_since))
			continue;
		if (provides_tag != NULL &&
		    (entry->provides == NULL || !g_strv_contains ((const gchar * const *) entry->provides, provides_tag)))
			continue;

		app = get_app (self, entry);
		gs_app_list_add (list, app);
	}

	return g_steal_pointer (&list);
}

static gboolean
list_apps_done_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);
	GsAppList *list = g_object_get_data (G_OBJECT (task), "list");

	if (g_task_return_error_if_cancelled (task))
		return G_SOURCE_REMOVE;
	/* the list job drops the other errors of a plugin and lists
	 * what the other plugins found, but it fails as a whole when a
	 * plugin says its list was cancelled */
	if (g_object_get_data (G_OBJECT (task), "fail") != NULL) {
		g_task_return_new_error (task, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED,
					 "The flow script cancelled the list of updates");
		return G_SOURCE_REMOVE;
	}

	g_task_return_pointer (task, g_object_ref (list), g_object_unref);
	return G_SOURCE_REMOVE;
}

static void
gs_plugin_dummy_catalog_list_apps_async (GsPlugin              *plugin,
                                         GsAppQuery            *query,
                                         GsPluginListAppsFlags  flags,
                                         GsPluginEventCallback  event_callback,
                                         void                  *event_user_data,
                                         GCancellable          *cancellable,
                                         GAsyncReadyCallback    callback,
                                         gpointer               user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GSource) source = NULL;
	guint delay_ms = 0;

	task = gs_plugin_list_apps_data_new_task (plugin, query, flags, event_callback, event_user_data,
						  cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_dummy_catalog_list_apps_async);
	g_object_set_data_full (G_OBJECT (task), "list", list_apps (self, query), g_object_unref);

	if (query != NULL && gs_app_query_get_is_for_update (query) == GS_APP_QUERY_TRISTATE_TRUE) {
		delay_ms = self->list_updates_ms;
		if (self->fail_list_updates)
			g_object_set_data (G_OBJECT (task), "fail", GINT_TO_POINTER (TRUE));
	} else if (query != NULL && gs_app_query_get_keywords (query) != NULL)
		delay_ms = self->search_ms;
	else if (query != NULL && gs_app_query_get_category (query) != NULL)
		delay_ms = self->category_ms;

	source = g_timeout_source_new (delay_ms);
	g_task_attach_source (task, source, list_apps_done_cb);
}

static GsAppList *
gs_plugin_dummy_catalog_list_apps_finish (GsPlugin      *plugin,
                                          GAsyncResult  *result,
                                          GError       **error)
{
	return g_task_propagate_pointer (G_TASK (result), error);
}

/* Operations: install, uninstall and update run one app at a time, each in
 * steps of a timer, followed by the job tail */

typedef enum {
	OPERATION_INSTALL,
	OPERATION_UNINSTALL,
	OPERATION_UPDATE,
	OPERATION_DOWNLOAD_UPGRADE,
} OperationKind;

typedef struct {
	GsPluginDummyCatalog	*self;  /* (unowned) */
	OperationKind		 kind;
	GsAppList		*apps;  /* (owned) */
	guint			 index;
	guint			 step;
	guint			 n_steps;
	gboolean		 exported;
	gboolean		 download_only;
	gboolean		 interactive;
	GsPluginProgressCallback progress_callback;
	gpointer		 progress_user_data;
	GsPluginEventCallback	 event_callback;
	void			*event_user_data;
} Operation;

static void
operation_free (Operation *op)
{
	g_object_unref (op->apps);
	g_free (op);
}

static const guint n_steps = 20;

static guint
operation_duration (Operation *op)
{
	switch (op->kind) {
	case OPERATION_INSTALL:
		return op->self->install_ms;
	case OPERATION_UNINSTALL:
		return op->self->uninstall_ms;
	case OPERATION_DOWNLOAD_UPGRADE:
		return op->self->upgrade_ms;
	case OPERATION_UPDATE:
	default:
		return op->self->update_ms;
	}
}

static GsAppState
operation_running_state (Operation *op)
{
	switch (op->kind) {
	case OPERATION_INSTALL:
		return GS_APP_STATE_INSTALLING;
	case OPERATION_UNINSTALL:
		return GS_APP_STATE_REMOVING;
	case OPERATION_DOWNLOAD_UPGRADE:
		return GS_APP_STATE_DOWNLOADING;
	case OPERATION_UPDATE:
	default:
		return op->download_only ? GS_APP_STATE_DOWNLOADING : GS_APP_STATE_INSTALLING;
	}
}

static gboolean
operation_take_failure (Operation *op)
{
	GsPluginDummyCatalog *self = op->self;
	gboolean *fail;

	switch (op->kind) {
	case OPERATION_INSTALL:
		fail = &self->fail_next_install;
		break;
	case OPERATION_UNINSTALL:
		fail = &self->fail_next_uninstall;
		break;
	case OPERATION_DOWNLOAD_UPGRADE:
		fail = &self->fail_next_upgrade;
		break;
	case OPERATION_UPDATE:
	default:
		fail = &self->fail_next_update;
		break;
	}

	if (!*fail)
		return FALSE;
	*fail = FALSE;
	return TRUE;
}

static gboolean operation_step_cb (gpointer user_data);

static void
operation_finish (GTask *task)
{
	Operation *op = g_task_get_task_data (task);
	GsPluginDummyCatalog *self = op->self;

	/* the state is only known once the job ends */
	if (self->state_at_job_end) {
		for (guint i = 0; i < gs_app_list_length (op->apps); i++) {
			GsApp *app = gs_app_list_index (op->apps, i);
			CatalogEntry *entry = lookup_entry (self, app);
			if (entry != NULL && gs_app_get_state (app) == GS_APP_STATE_UNKNOWN)
				gs_app_set_state (app, catalog_entry_get_app_state (entry));
		}
	}

	if (self->new_object_after_op)
		gs_plugin_cache_invalidate (GS_PLUGIN (self));
	if (self->installed_changed_after_op) {
		gs_plugin_reload (GS_PLUGIN (self));
		if (op->kind == OPERATION_UPDATE)
			gs_plugin_updates_changed (GS_PLUGIN (self));
	}

	if (!g_task_return_error_if_cancelled (task))
		g_task_return_boolean (task, TRUE);
}

static gboolean
operation_tail_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);

	operation_finish (task);
	return G_SOURCE_REMOVE;
}

static void
operation_done (GTask *task)
{
	Operation *op = g_task_get_task_data (task);
	g_autoptr(GSource) source = NULL;

	if (op->self->job_tail_ms == 0) {
		operation_finish (task);
		return;
	}

	source = g_timeout_source_new (op->self->job_tail_ms);
	g_task_attach_source (task, source, operation_tail_cb);
}

/* The operation of the app is done: record its new state, and tell the
 * UI either at once or at the end of the job */
static void
operation_app_done (Operation *op,
                    GsApp     *app)
{
	GsPluginDummyCatalog *self = op->self;
	CatalogEntry *entry = lookup_entry (self, app);

	/* a downloaded offline update has nothing more to download */
	if (op->download_only && entry != NULL && entry->offline) {
		entry->downloaded = TRUE;
		gs_app_set_progress (app, GS_APP_PROGRESS_UNKNOWN);
		gs_app_set_size_download (app, GS_SIZE_TYPE_VALID, 0);
		gs_app_set_state (app, GS_APP_STATE_UPDATABLE);
		return;
	}
	if (op->download_only) {
		gs_app_set_state (app, GS_APP_STATE_UPDATABLE_LIVE);
		return;
	}

	/* a downloaded upgrade is ready to install */
	if (op->kind == OPERATION_DOWNLOAD_UPGRADE) {
		gs_app_set_progress (app, GS_APP_PROGRESS_UNKNOWN);
		gs_app_set_state (app, GS_APP_STATE_UPDATABLE);
		return;
	}

	switch (op->kind) {
	case OPERATION_INSTALL:
	case OPERATION_UPDATE:
		entry->state = CATALOG_STATE_INSTALLED;
		if (!op->exported)
			export_desktop_file (entry);
		break;
	case OPERATION_UNINSTALL:
	default:
		entry->state = CATALOG_STATE_AVAILABLE;
		unexport_desktop_file (entry);
		break;
	}

	gs_app_set_progress (app, GS_APP_PROGRESS_UNKNOWN);
	gs_app_set_state (app, GS_APP_STATE_UNKNOWN);
	if (!self->state_at_job_end)
		gs_app_set_state (app, catalog_entry_get_app_state (entry));
	set_branch (self, app, entry);

	if (self->refresh_cached_after_op) {
		g_autoptr(GsApp) cached = gs_plugin_cache_lookup (GS_PLUGIN (self), entry->key);
		if (cached != NULL && cached != app) {
			gs_app_set_state (cached, GS_APP_STATE_UNKNOWN);
			gs_app_set_state (cached, catalog_entry_get_app_state (entry));
			set_branch (self, cached, entry);
		}
	}
}

static void
operation_fail (GTask *task,
                GsApp *app)
{
	Operation *op = g_task_get_task_data (task);
	g_autoptr(GError) local_error = NULL;
	g_autoptr(GsPluginEvent) event = NULL;

	gs_app_set_state_recover (app);
	g_set_error (&local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_DOWNLOAD_FAILED,
		     "The flow script made %s fail", gs_app_get_id (app));
	event = gs_plugin_event_new ("app", app, "error", local_error, NULL);
	if (op->interactive)
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
	if (op->event_callback != NULL)
		op->event_callback (GS_PLUGIN (op->self), event, op->event_user_data);
	g_task_return_error (task, g_steal_pointer (&local_error));
}

static void
operation_start_app (GTask *task)
{
	Operation *op = g_task_get_task_data (task);
	GsPluginDummyCatalog *self = op->self;
	g_autoptr(GSource) source = NULL;
	GsApp *app;

	/* all apps done */
	if (op->index >= gs_app_list_length (op->apps)) {
		operation_done (task);
		return;
	}

	app = gs_app_list_index (op->apps, op->index);
	if (lookup_entry (self, app) == NULL) {
		op->index++;
		operation_start_app (task);
		return;
	}

	/* queue for install if installation needs the network, as the
	 * Flatpak plugin does */
	if (op->kind == OPERATION_INSTALL && !gs_plugin_get_network_available (GS_PLUGIN (self))) {
		gs_app_set_state (app, GS_APP_STATE_QUEUED_FOR_INSTALL);
		op->index++;
		operation_start_app (task);
		return;
	}

	if (operation_take_failure (op)) {
		operation_fail (task, app);
		return;
	}

	op->step = 0;
	op->exported = FALSE;
	gs_app_set_state (app, operation_running_state (op));
	gs_app_set_progress (app, (op->kind == OPERATION_UNINSTALL && !self->uninstall_progress) ?
				  GS_APP_PROGRESS_UNKNOWN : 0);

	source = g_timeout_source_new (MAX (operation_duration (op) / op->n_steps, 1));
	g_task_attach_source (task, source, operation_step_cb);
}

static gboolean
operation_step_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);
	Operation *op = g_task_get_task_data (task);
	GsPluginDummyCatalog *self = op->self;
	GsApp *app = gs_app_list_index (op->apps, op->index);
	CatalogEntry *entry = lookup_entry (self, app);
	guint remaining_ms;
	g_autoptr(GError) local_error = NULL;

	if (g_cancellable_set_error_if_cancelled (g_task_get_cancellable (task), &local_error)) {
		gs_app_set_state_recover (app);
		if (op->exported)
			unexport_desktop_file (entry);
		gs_utils_error_convert_gio (&local_error);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return G_SOURCE_REMOVE;
	}

	op->step++;
	remaining_ms = (op->n_steps - op->step) * operation_duration (op) / op->n_steps;

	if (op->kind != OPERATION_UNINSTALL || self->uninstall_progress) {
		gs_app_set_progress (app, op->step * 100 / op->n_steps);
		if (op->progress_callback != NULL)
			op->progress_callback (GS_PLUGIN (self), op->step * 100 / op->n_steps, op->progress_user_data);
	}

	/* the desktop file is exported before the operation is done */
	if (op->kind != OPERATION_UNINSTALL && op->kind != OPERATION_DOWNLOAD_UPGRADE &&
	    !op->download_only && !op->exported &&
	    self->export_desktop_ms >= 0 && remaining_ms <= (guint) self->export_desktop_ms) {
		export_desktop_file (entry);
		op->exported = TRUE;
	}

	if (op->step < op->n_steps)
		return G_SOURCE_CONTINUE;

	operation_app_done (op, app);
	op->index++;
	operation_start_app (task);
	return G_SOURCE_REMOVE;
}

static void
operation_run (GsPluginDummyCatalog     *self,
               OperationKind             kind,
               GsAppList                *apps,
               gboolean                  download_only,
               gboolean                  interactive,
               GsPluginProgressCallback  progress_callback,
               gpointer                  progress_user_data,
               GsPluginEventCallback     event_callback,
               void                     *event_user_data,
               GTask                    *task)
{
	Operation *op = g_new0 (Operation, 1);

	op->self = self;
	op->kind = kind;
	op->apps = g_object_ref (apps);
	op->n_steps = n_steps;
	op->download_only = download_only;
	op->interactive = interactive;
	op->progress_callback = progress_callback;
	op->progress_user_data = progress_user_data;
	op->event_callback = event_callback;
	op->event_user_data = event_user_data;

	/* an update may carry task data of its own, so keep the operation
	 * on a task of its own */
	g_task_set_task_data (task, op, (GDestroyNotify) operation_free);

	if (self->serial_ops && self->op_running) {
		g_queue_push_tail (&self->waiting_ops, g_object_ref (task));
		return;
	}

	self->op_running = TRUE;
	operation_start_app (task);
}

static void
operation_run_next (GsPluginDummyCatalog *self)
{
	g_autoptr(GTask) task = g_queue_pop_head (&self->waiting_ops);

	self->op_running = FALSE;
	if (task == NULL)
		return;

	self->op_running = TRUE;
	operation_start_app (task);
}

static void
operation_task_done_cb (GObject      *source_object,
                        GAsyncResult *result,
                        gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	g_autoptr(GError) local_error = NULL;

	operation_run_next (GS_PLUGIN_DUMMY_CATALOG (source_object));

	if (!g_task_propagate_boolean (G_TASK (result), &local_error)) {
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_dummy_catalog_install_apps_async (GsPlugin                           *plugin,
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
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	GTask *op_task;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_install_apps_async);
	op_task = g_task_new (plugin, cancellable, operation_task_done_cb, g_steal_pointer (&task));
	operation_run (self, OPERATION_INSTALL, apps, FALSE,
		       (flags & GS_PLUGIN_INSTALL_APPS_FLAGS_INTERACTIVE) != 0,
		       progress_callback, progress_user_data,
		       event_callback, event_user_data, op_task);
	g_object_unref (op_task);
}

static gboolean
gs_plugin_dummy_catalog_install_apps_finish (GsPlugin      *plugin,
                                             GAsyncResult  *result,
                                             GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_dummy_catalog_uninstall_apps_async (GsPlugin                           *plugin,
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
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	GTask *op_task;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_uninstall_apps_async);
	op_task = g_task_new (plugin, cancellable, operation_task_done_cb, g_steal_pointer (&task));

	/* no progress callback while removing, as libflatpak reports none */
	operation_run (self, OPERATION_UNINSTALL, apps, FALSE,
		       (flags & GS_PLUGIN_UNINSTALL_APPS_FLAGS_INTERACTIVE) != 0,
		       self->uninstall_progress ? progress_callback : NULL, progress_user_data,
		       event_callback, event_user_data, op_task);
	g_object_unref (op_task);
}

static gboolean
gs_plugin_dummy_catalog_uninstall_apps_finish (GsPlugin      *plugin,
                                               GAsyncResult  *result,
                                               GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_dummy_catalog_update_apps_async (GsPlugin                           *plugin,
                                           GsAppList                          *apps,
                                           GsPluginUpdateAppsFlags             flags,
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
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	GTask *op_task;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_update_apps_async);

	/* applying what was downloaded already takes no time here */
	if (flags & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_DOWNLOAD) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	op_task = g_task_new (plugin, cancellable, operation_task_done_cb, g_steal_pointer (&task));
	operation_run (self, OPERATION_UPDATE, apps,
		       (flags & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_APPLY) != 0,
		       (flags & GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE) != 0,
		       progress_callback, progress_user_data,
		       event_callback, event_user_data, op_task);
	g_object_unref (op_task);
}

static gboolean
gs_plugin_dummy_catalog_update_apps_finish (GsPlugin      *plugin,
                                            GAsyncResult  *result,
                                            GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* The distro upgrades are the apps of kind=os-upgrade */
static void
gs_plugin_dummy_catalog_list_distro_upgrades_async (GsPlugin                        *plugin,
                                                    GsPluginListDistroUpgradesFlags  flags,
                                                    GCancellable                    *cancellable,
                                                    GAsyncReadyCallback              callback,
                                                    gpointer                         user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	g_autoptr(GsAppList) list = gs_app_list_new ();

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_list_distro_upgrades_async);

	for (guint i = 0; i < self->order->len; i++) {
		CatalogEntry *entry = g_hash_table_lookup (self->entries, g_ptr_array_index (self->order, i));
		g_autoptr(GsApp) app = NULL;

		if (!entry->upgrade)
			continue;
		app = get_app (self, entry);
		gs_app_list_add (list, app);
	}

	g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
}

static GsAppList *
gs_plugin_dummy_catalog_list_distro_upgrades_finish (GsPlugin      *plugin,
                                                     GAsyncResult  *result,
                                                     GError       **error)
{
	return g_task_propagate_pointer (G_TASK (result), error);
}

static void
gs_plugin_dummy_catalog_download_upgrade_async (GsPlugin                     *plugin,
                                                GsApp                        *app,
                                                GsPluginDownloadUpgradeFlags  flags,
                                                GsPluginEventCallback         event_callback,
                                                void                         *event_user_data,
                                                GCancellable                 *cancellable,
                                                GAsyncReadyCallback           callback,
                                                gpointer                      user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	g_autoptr(GsAppList) apps = gs_app_list_new ();
	GTask *op_task;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_download_upgrade_async);
	gs_app_list_add (apps, app);
	op_task = g_task_new (plugin, cancellable, operation_task_done_cb, g_steal_pointer (&task));
	operation_run (self, OPERATION_DOWNLOAD_UPGRADE, apps, FALSE,
		       (flags & GS_PLUGIN_DOWNLOAD_UPGRADE_FLAGS_INTERACTIVE) != 0,
		       NULL, NULL, event_callback, event_user_data, op_task);
	g_object_unref (op_task);
}

static gboolean
gs_plugin_dummy_catalog_download_upgrade_finish (GsPlugin      *plugin,
                                                 GAsyncResult  *result,
                                                 GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* A background check for updates: after refresh_ms, the app named by
 * refresh_makes_updatable gets an update, and the plugin says that the
 * updates changed */

static void
make_updatable (GsPluginDummyCatalog *self,
                const gchar          *id)
{
	CatalogEntry *entry = g_hash_table_lookup (self->entries, id);
	g_autoptr(GsApp) app = NULL;

	if (entry == NULL || entry->state == CATALOG_STATE_AVAILABLE)
		return;

	entry->state = CATALOG_STATE_UPDATABLE;
	app = gs_plugin_cache_lookup (GS_PLUGIN (self), id);
	/* live, or offline as the entry says */
	if (app != NULL && gs_app_get_state (app) == GS_APP_STATE_INSTALLED)
		gs_app_set_state (app, catalog_entry_get_app_state (entry));
}

static void
make_installed (GsPluginDummyCatalog *self,
                const gchar          *id)
{
	CatalogEntry *entry = g_hash_table_lookup (self->entries, id);
	g_autoptr(GsApp) app = NULL;

	if (entry == NULL || entry->state != CATALOG_STATE_UPDATABLE)
		return;

	entry->state = CATALOG_STATE_INSTALLED;
	app = gs_plugin_cache_lookup (GS_PLUGIN (self), id);
	if (app != NULL && (gs_app_get_state (app) == GS_APP_STATE_UPDATABLE ||
			    gs_app_get_state (app) == GS_APP_STATE_UPDATABLE_LIVE))
		gs_app_set_state (app, GS_APP_STATE_INSTALLED);
}

/* The app was installed or uninstalled by another program, with no job of
 * ours: the flow says when the UI learns about it */
static void
make_installed_elsewhere (GsPluginDummyCatalog *self,
                          const gchar          *id,
                          gboolean              installed)
{
	CatalogEntry *entry = g_hash_table_lookup (self->entries, id);
	g_autoptr(GsApp) app = NULL;

	if (entry == NULL || (entry->state != CATALOG_STATE_AVAILABLE) == installed)
		return;

	entry->state = installed ? CATALOG_STATE_INSTALLED : CATALOG_STATE_AVAILABLE;
	app = gs_plugin_cache_lookup (GS_PLUGIN (self), id);
	if (app != NULL)
		gs_app_set_state (app, catalog_entry_get_app_state (entry));
}

static void
refresh_delay_cb (GObject      *source_object,
                  GAsyncResult *result,
                  gpointer      user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	g_autoptr(GError) local_error = NULL;

	if (!g_task_propagate_boolean (G_TASK (result), &local_error)) {
		gs_utils_error_convert_gio (&local_error);
		g_task_return_error (task, g_steal_pointer (&local_error));
		return;
	}

	if (self->refresh_makes_updatable != NULL)
		make_updatable (self, self->refresh_makes_updatable);
	gs_plugin_updates_changed (GS_PLUGIN (self));
	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_dummy_catalog_refresh_metadata_async (GsPlugin                     *plugin,
                                                guint64                       cache_age_secs,
                                                GsPluginRefreshMetadataFlags  flags,
                                                GsPluginEventCallback         event_callback,
                                                void                         *event_user_data,
                                                GCancellable                 *cancellable,
                                                GAsyncReadyCallback           callback,
                                                gpointer                      user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = g_task_new (plugin, cancellable, callback, user_data);
	g_autoptr(GTask) delay = NULL;

	g_task_set_source_tag (task, gs_plugin_dummy_catalog_refresh_metadata_async);
	delay = g_task_new (plugin, cancellable, refresh_delay_cb, g_steal_pointer (&task));
	return_after (delay, self->refresh_ms);
}

static gboolean
gs_plugin_dummy_catalog_refresh_metadata_finish (GsPlugin      *plugin,
                                                 GAsyncResult  *result,
                                                 GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* Disables or enables a repository, as the repositories dialog does: its
 * apps are no longer available, or available again. As a real plugin does,
 * this says the repository changed and asks for a reload; the objects the
 * plugin already made keep the state they had, until it is looked up. */
static void
set_repository (GsPluginDummyCatalog *self,
                const gchar          *name,
                gboolean              enabled)
{
	GsPlugin *plugin = GS_PLUGIN (self);
	g_autoptr(GsApp) repository = gs_app_new (name);
	GHashTableIter iter;
	CatalogEntry *entry;

	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &entry)) {
		if (g_strcmp0 (entry->repository, name) == 0)
			entry->repository_off = !enabled;
	}

	gs_app_set_kind (repository, AS_COMPONENT_KIND_REPOSITORY);
	gs_app_set_management_plugin (repository, plugin);
	gs_app_set_state (repository, enabled ? GS_APP_STATE_INSTALLED : GS_APP_STATE_AVAILABLE);
	gs_plugin_repository_changed (plugin, repository);
	gs_plugin_reload (plugin);
}

/* The "fake" action: "fail next install|uninstall|update|upgrade",
 * "fail list-updates on|off", "invalidate-cache", "updatable <id>",
 * "installed <id>", "uninstalled <id>", "reinstalled <id>", "icon <id>",
 * "source-changed" or "repository <name> off|on" */
static void
fake_activate_cb (GSimpleAction *action,
                  GVariant      *parameter,
                  gpointer       user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (user_data);
	const gchar *what = g_variant_get_string (parameter, NULL);

	if (g_str_equal (what, "fail next install")) {
		self->fail_next_install = TRUE;
		return;
	}
	if (g_str_equal (what, "fail next uninstall")) {
		self->fail_next_uninstall = TRUE;
		return;
	}
	if (g_str_equal (what, "fail next update")) {
		self->fail_next_update = TRUE;
		return;
	}
	if (g_str_equal (what, "fail next upgrade")) {
		self->fail_next_upgrade = TRUE;
		return;
	}
	/* every list of updates fails, including the update monitor's */
	if (g_str_equal (what, "fail list-updates on") ||
	    g_str_equal (what, "fail list-updates off")) {
		self->fail_list_updates = g_str_equal (what, "fail list-updates on");
		return;
	}
	if (g_str_equal (what, "invalidate-cache")) {
		gs_plugin_cache_invalidate (GS_PLUGIN (self));
		return;
	}
	/* the flow says when the UI learns about it */
	if (g_str_has_prefix (what, "updatable ")) {
		make_updatable (self, what + strlen ("updatable "));
		return;
	}
	/* the update went away, as if it was installed elsewhere */
	if (g_str_has_prefix (what, "installed ")) {
		make_installed (self, what + strlen ("installed "));
		return;
	}
	if (g_str_has_prefix (what, "uninstalled ")) {
		make_installed_elsewhere (self, what + strlen ("uninstalled "), FALSE);
		return;
	}
	if (g_str_has_prefix (what, "reinstalled ")) {
		make_installed_elsewhere (self, what + strlen ("reinstalled "), TRUE);
		return;
	}
	/* the app got another icon, which the UI learns of with the store's
	 * icon-ready message (see step_fake) */
	if (g_str_has_prefix (what, "icon ")) {
		g_autoptr(GsApp) app = gs_plugin_cache_lookup (GS_PLUGIN (self), what + strlen ("icon "));
		g_autoptr(GIcon) icon = g_themed_icon_new ("folder");

		if (app != NULL) {
			gs_app_remove_all_icons (app);
			gs_app_add_icon (app, icon);
		}
		return;
	}
	/* what the plugin posts when its data changed: the plugin loader
	 * tells the store, which is how the pages learn about it */
	if (g_str_equal (what, "source-changed")) {
		gs_plugin_reload (GS_PLUGIN (self));
		return;
	}
	if (g_str_has_prefix (what, "repository ")) {
		g_auto(GStrv) args = g_strsplit (what + strlen ("repository "), " ", 2);
		if (args[0] != NULL && args[1] != NULL &&
		    (g_str_equal (args[1], "off") || g_str_equal (args[1], "on"))) {
			set_repository (self, args[0], g_str_equal (args[1], "on"));
			return;
		}
	}

	g_warning ("Unknown fake event ‘%s’", what);
}

static void
gs_plugin_dummy_catalog_constructed (GObject *object)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (object);
	g_autoptr(GSimpleAction) action = NULL;

	G_OBJECT_CLASS (gs_plugin_dummy_catalog_parent_class)->constructed (object);

	if (!gs_plugin_get_enabled (GS_PLUGIN (self)))
		return;

	self->fake_actions = g_simple_action_group_new ();
	action = g_simple_action_new ("fake", G_VARIANT_TYPE_STRING);
	g_signal_connect (action, "activate", G_CALLBACK (fake_activate_cb), self);
	g_action_map_add_action (G_ACTION_MAP (self->fake_actions), G_ACTION (action));
	g_object_set_data (object, "gs-ui-trace-fake", self->fake_actions);
}

/* A link catalog://<id>: the app of the catalogue's own source, as a new
 * object (see the top of this file) */
static void
gs_plugin_dummy_catalog_url_to_app_async (GsPlugin              *plugin,
                                          const gchar           *url,
                                          GsPluginUrlToAppFlags  flags,
                                          GsPluginEventCallback  event_callback,
                                          void                  *event_user_data,
                                          GCancellable          *cancellable,
                                          GAsyncReadyCallback    callback,
                                          gpointer               user_data)
{
	GsPluginDummyCatalog *self = GS_PLUGIN_DUMMY_CATALOG (plugin);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autofree gchar *scheme = NULL;

	task = gs_plugin_url_to_app_data_new_task (plugin, url, flags, event_callback, event_user_data,
						   cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_dummy_catalog_url_to_app_async);

	scheme = gs_utils_get_url_scheme (url);
	if (g_strcmp0 (scheme, "catalog") == 0) {
		g_autofree gchar *id = gs_utils_get_url_path (url);
		CatalogEntry *entry = g_hash_table_lookup (self->entries, id);

		if (entry != NULL && !entry->upgrade) {
			g_autoptr(GsApp) app = new_app (self, entry);
			gs_app_list_add (list, app);
		}
	}

	g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
}

static GsAppList *
gs_plugin_dummy_catalog_url_to_app_finish (GsPlugin      *plugin,
                                           GAsyncResult  *result,
                                           GError       **error)
{
	return g_task_propagate_pointer (G_TASK (result), error);
}

static void
gs_plugin_dummy_catalog_class_init (GsPluginDummyCatalogClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPluginClass *plugin_class = GS_PLUGIN_CLASS (klass);

	object_class->constructed = gs_plugin_dummy_catalog_constructed;
	object_class->dispose = gs_plugin_dummy_catalog_dispose;

	plugin_class->adopt_app = gs_plugin_dummy_catalog_adopt_app;
	plugin_class->setup_async = gs_plugin_dummy_catalog_setup_async;
	plugin_class->setup_finish = gs_plugin_dummy_catalog_setup_finish;
	plugin_class->refine_async = gs_plugin_dummy_catalog_refine_async;
	plugin_class->refine_finish = gs_plugin_dummy_catalog_refine_finish;
	plugin_class->list_apps_async = gs_plugin_dummy_catalog_list_apps_async;
	plugin_class->list_apps_finish = gs_plugin_dummy_catalog_list_apps_finish;
	plugin_class->install_apps_async = gs_plugin_dummy_catalog_install_apps_async;
	plugin_class->install_apps_finish = gs_plugin_dummy_catalog_install_apps_finish;
	plugin_class->uninstall_apps_async = gs_plugin_dummy_catalog_uninstall_apps_async;
	plugin_class->uninstall_apps_finish = gs_plugin_dummy_catalog_uninstall_apps_finish;
	plugin_class->update_apps_async = gs_plugin_dummy_catalog_update_apps_async;
	plugin_class->update_apps_finish = gs_plugin_dummy_catalog_update_apps_finish;
	plugin_class->url_to_app_async = gs_plugin_dummy_catalog_url_to_app_async;
	plugin_class->url_to_app_finish = gs_plugin_dummy_catalog_url_to_app_finish;
	plugin_class->list_distro_upgrades_async = gs_plugin_dummy_catalog_list_distro_upgrades_async;
	plugin_class->list_distro_upgrades_finish = gs_plugin_dummy_catalog_list_distro_upgrades_finish;
	plugin_class->download_upgrade_async = gs_plugin_dummy_catalog_download_upgrade_async;
	plugin_class->download_upgrade_finish = gs_plugin_dummy_catalog_download_upgrade_finish;
	plugin_class->refresh_metadata_async = gs_plugin_dummy_catalog_refresh_metadata_async;
	plugin_class->refresh_metadata_finish = gs_plugin_dummy_catalog_refresh_metadata_finish;
}

GType
gs_plugin_query_type (void)
{
	return GS_TYPE_PLUGIN_DUMMY_CATALOG;
}
