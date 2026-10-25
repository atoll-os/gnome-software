/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2016 Joaquim Rocha <jrocha@endlessm.com>
 * Copyright (C) 2016-2018 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2016-2019 Kalev Lember <klember@redhat.com>
 * Copyright (C) 2025 GNOME Foundation, Inc.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Additional authors:
 *  - Philip Withnall <pwithnall@gnome.org>
 */

/* Notes:
 *
 * All GsApp's created have management-plugin set to flatpak
 * The GsApp:origin is the remote name, e.g. test-repo
 *
 * Two #FlatpakInstallation objects are kept: `installation_noninteractive` and
 * `installation_interactive`. One has flatpak_installation_set_no_interaction()
 * set to %TRUE, the other to %FALSE.
 *
 * This is because multiple #GsFlatpak operations can be ongoing with different
 * interactive states (for example, a background refresh operation while the
 * user is refining an app in the foreground), but the #FlatpakInstallation
 * methods don’t support per-operation interactive state.
 *
 * Internally, each #FlatpakInstallation will use a separate #FlatpakDir
 * pointing to the same repository. Those #FlatpakDirs will lock the repository
 * when using it, so parallel operations won’t race.
 */

#include <config.h>

#include <glib/gi18n.h>
#include <malloc.h>
#include <xmlb.h>

#include "gs-appstream.h"
#include "gs-app-private.h"
#include "gs-flatpak-app.h"
#include "gs-flatpak.h"
#include "gs-flatpak-transaction.h"
#include "gs-flatpak-utils.h"
#include "gs-profiler.h"
#include "gs-worker-thread.h"

struct _GsFlatpak {
	GObject			 parent_instance;
	GsFlatpakFlags		 flags;
	FlatpakInstallation	*installation_noninteractive;  /* (owned) */
	FlatpakInstallation	*installation_interactive;  /* (owned) */
	GPtrArray		*installed_refs;  /* must be entirely replaced rather than updated internally */
	GHashTable		*installed_refs_by_key;  /* (owned) (nullable) (element-type InstalledRefKey FlatpakInstalledRef); cleared with installed_refs */
	GHashTable		*remotes_by_name;
	GMutex			 installed_refs_mutex;
	GHashTable		*broken_remotes;
	GMutex			 broken_remotes_mutex;
	GFileMonitor		*monitor;
	AsComponentScope	 scope;
	GsPlugin		*plugin;
	GsSiloWrapper		*silo_wrapper;
	gchar			*id;
	guint			 changed_id;
	GHashTable		*app_silos;
	GMutex			 app_silos_mutex;
	GHashTable		*remote_title; /* gchar *remote name ~> gchar *remote title */
	GMutex			 remote_title_mutex;
	GHashTable		*remote_refs; /* (owned) (element-type utf8 RemoteRefs); by origin, see gs_flatpak_fetch_remote_ref() */
	guint			 remote_refs_generation; /* incremented whenever remote_refs are dropped */
	GMutex			 remote_refs_mutex;
	GCond			 remote_refs_cond; /* signalled when a listing finished or remote_refs were dropped */
	gchar			*remotes_state; /* (owned) (nullable); see gs_flatpak_drop_remote_refs_if_changed() */
	gint			 requires_full_rescan; /* (atomic) */
	gint			 busy; /* (atomic) */
	gint			 changed_while_busy;  /* (atomic) */
	/* stamps of the installation (gs_flatpak_dup_changed_stamp()) */
	GMutex			 stamps_mutex;
	gchar			*stamp_cached; /* (owned) (nullable); stamps_mutex; what the caches reflect */
	gchar			*silo_stamp; /* (owned) (nullable); stamps_mutex; the installation the silo was built from */
	gchar			*silo_remotes; /* (owned) (nullable); stamps_mutex; the remotes it was built from */
	gchar			*silo_remotes_config; /* (owned) (nullable); stamps_mutex; the same without their metadata */
	GMutex			 silo_worker_mutex;
	GsWorkerThread		*silo_worker; /* (owned) (nullable); silo_worker_mutex; where the silo is rebuilt */
	gint			 silo_rebuild_queued; /* (atomic) */
	gint			 silo_rebuild_report; /* (atomic) reload the plugin after the rebuild */
	gchar			*stamp_reported; /* (owned) (nullable); main thread; the last change reported */
	gchar			*remotes_reported; /* (owned) (nullable); main thread; the remotes then */
};

G_DEFINE_TYPE (GsFlatpak, gs_flatpak, G_TYPE_OBJECT)

static void
gs_plugin_refine_item_scope (GsFlatpak *self, GsApp *app)
{
	if (gs_app_get_scope (app) == AS_COMPONENT_SCOPE_UNKNOWN &&
	    (self->flags & GS_FLATPAK_FLAG_IS_TEMPORARY) == 0) {
		gboolean is_user = flatpak_installation_get_is_user (self->installation_noninteractive);
		gs_app_set_scope (app, is_user ? AS_COMPONENT_SCOPE_USER : AS_COMPONENT_SCOPE_SYSTEM);
	}
}

static void
gs_flatpak_claim_app (GsFlatpak *self, GsApp *app)
{
	if (!gs_app_has_management_plugin (app, NULL))
		return;

	gs_app_set_management_plugin (app, self->plugin);
	gs_flatpak_app_set_packaging_info (app);

	/* only when we have a non-temp object */
	if ((self->flags & GS_FLATPAK_FLAG_IS_TEMPORARY) == 0) {
		gs_app_set_scope (app, self->scope);
		gs_flatpak_app_set_object_id (app, gs_flatpak_get_id (self));
	}
}

static void
gs_flatpak_ensure_remote_title (GsFlatpak *self,
				gboolean interactive,
				GCancellable *cancellable)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->remote_title_mutex);
	g_autoptr(GPtrArray) xremotes = NULL;

	if (g_hash_table_size (self->remote_title))
		return;

	xremotes = flatpak_installation_list_remotes (gs_flatpak_get_installation (self, interactive), cancellable, NULL);
	if (xremotes) {
		guint ii;

		for (ii = 0; ii < xremotes->len; ii++) {
			FlatpakRemote *xremote = g_ptr_array_index (xremotes, ii);

			if (flatpak_remote_get_disabled (xremote) ||
			    !flatpak_remote_get_name (xremote))
				continue;

			g_hash_table_insert (self->remote_title, g_strdup (flatpak_remote_get_name (xremote)), flatpak_remote_get_title (xremote));
		}
	}
}

static void
gs_flatpak_set_app_origin (GsFlatpak *self,
			   GsApp *app,
			   const gchar *origin,
			   FlatpakRemote *xremote,
			   gboolean interactive,
			   GCancellable *cancellable)
{
	g_autoptr(GMutexLocker) locker = NULL;
	g_autofree gchar *tmp = NULL;
	const gchar *title = NULL;

	g_return_if_fail (GS_IS_APP (app));
	g_return_if_fail (origin != NULL);

	if (xremote) {
		tmp = flatpak_remote_get_title (xremote);
		title = tmp;
	} else {
		locker = g_mutex_locker_new (&self->remote_title_mutex);
		title = g_hash_table_lookup (self->remote_title, origin);
	}

	if (!title) {
		g_autoptr(GPtrArray) xremotes = NULL;

		xremotes = flatpak_installation_list_remotes (gs_flatpak_get_installation (self, interactive), cancellable, NULL);

		if (xremotes) {
			guint ii;

			for (ii = 0; ii < xremotes->len; ii++) {
				FlatpakRemote *yremote = g_ptr_array_index (xremotes, ii);

				if (flatpak_remote_get_disabled (yremote))
					continue;

				if (g_strcmp0 (flatpak_remote_get_name (yremote), origin) == 0) {
					title = flatpak_remote_get_title (yremote);

					if (!locker)
						locker = g_mutex_locker_new (&self->remote_title_mutex);

					/* Takes ownership of the 'title' */
					g_hash_table_insert (self->remote_title, g_strdup (origin), (gpointer) title);
					break;
				}
			}
		}
	}

	if (g_strcmp0 (origin, "flathub-beta") == 0 ||
	    g_strcmp0 (gs_app_get_branch (app), "devel") == 0 ||
	    g_strcmp0 (gs_app_get_branch (app), "master") == 0 ||
	    (gs_app_get_branch (app) && g_str_has_suffix (gs_app_get_branch (app), "beta")))
		gs_app_add_quirk (app, GS_APP_QUIRK_FROM_DEVELOPMENT_REPOSITORY);

	gs_app_set_origin (app, origin);
	gs_app_set_origin_ui (app, title);
}

static void
gs_flatpak_claim_app_list (GsFlatpak *self,
			   GsAppList *list,
			   gboolean   interactive)
{
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);

		/* Do not claim ownership of a wildcard app */
		if (gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD))
			continue;

		if (gs_app_get_origin (app))
			gs_flatpak_set_app_origin (self, app, gs_app_get_origin (app), NULL, interactive, NULL);

		gs_flatpak_claim_app (self, app);
	}
}

static void
gs_flatpak_set_runtime_kind_from_id (GsApp *app)
{
	const gchar *id = gs_app_get_id (app);
	/* this is anything that's not an app, including locales
	 * sources and debuginfo */
	if (g_str_has_suffix (id, ".Locale")) {
		gs_app_set_kind (app, AS_COMPONENT_KIND_LOCALIZATION);
	} else if (g_str_has_suffix (id, ".Debug") ||
		   g_str_has_suffix (id, ".Sources") ||
		   g_str_has_prefix (id, "org.freedesktop.Platform.Icontheme.") ||
		   g_str_has_prefix (id, "org.gtk.Gtk3theme.")) {
		gs_app_set_kind (app, AS_COMPONENT_KIND_GENERIC);
	} else if (gs_app_get_kind (app) == AS_COMPONENT_KIND_UNKNOWN) {
		gs_app_set_kind (app, AS_COMPONENT_KIND_RUNTIME);
	}
}

static void
gs_flatpak_set_kind_from_flatpak (GsApp *app, FlatpakRef *xref)
{
	if (flatpak_ref_get_kind (xref) == FLATPAK_REF_KIND_APP) {
		/* the appstream plugin can set proper kind, like console-application,
		   from the appstream data */
		if (gs_app_get_kind (app) == AS_COMPONENT_KIND_UNKNOWN)
			gs_app_set_kind (app, AS_COMPONENT_KIND_DESKTOP_APP);
	} else if (flatpak_ref_get_kind (xref) == FLATPAK_REF_KIND_RUNTIME) {
		gs_flatpak_set_runtime_kind_from_id (app);
	}
}

static void
gs_flatpak_set_update_permissions (GsFlatpak           *self,
                                   GsApp               *app,
                                   FlatpakInstalledRef *xref,
                                   gboolean             interactive,
                                   GCancellable        *cancellable)
{
	g_autoptr(GBytes) old_bytes = NULL;
	g_autoptr(GKeyFile) old_keyfile = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GKeyFile) keyfile = NULL;
	g_autoptr(GsAppPermissions) additional_permissions = NULL;
	g_autoptr(GError) error_local = NULL;

	old_bytes = flatpak_installed_ref_load_metadata (FLATPAK_INSTALLED_REF (xref), NULL, &error_local);
	if (old_bytes == NULL) {
		g_debug ("Failed to get metadata for app ‘%s’: %s",
			 gs_app_get_id (app), error_local->message);
		g_clear_error (&error_local);

		/* Permissions are unknown, so leave @additional_permissions as NULL */
		g_assert (additional_permissions == NULL);

		goto finish;
	}

	old_keyfile = g_key_file_new ();
	g_key_file_load_from_data (old_keyfile,
	                           g_bytes_get_data (old_bytes, NULL),
	                           g_bytes_get_size (old_bytes),
	                           0, NULL);

	bytes = flatpak_installation_fetch_remote_metadata_sync (gs_flatpak_get_installation (self, interactive),
	                                                         gs_app_get_origin (app),
	                                                         FLATPAK_REF (xref),
	                                                         cancellable,
	                                                         &error_local);
	if (bytes == NULL) {
		g_debug ("Failed to get metadata for remote ‘%s’: %s",
			 gs_app_get_origin (app), error_local->message);
		g_clear_error (&error_local);

		/* Permissions are unknown, so leave @additional_permissions as NULL */
		g_assert (additional_permissions == NULL);
	} else {
		g_autoptr(GsAppPermissions) old_permissions = NULL;
		g_autoptr(GsAppPermissions) new_permissions = NULL;

		keyfile = g_key_file_new ();
		g_key_file_load_from_data (keyfile,
			                   g_bytes_get_data (bytes, NULL),
			                   g_bytes_get_size (bytes),
			                   0, NULL);

		old_permissions = gs_flatpak_app_build_permissions_from_metadata (old_keyfile);
		new_permissions = gs_flatpak_app_build_permissions_from_metadata (keyfile);
		additional_permissions = gs_app_permissions_diff (old_permissions, new_permissions);
	}

finish:
	/* Have new permissions been requested by the app? */
	gs_app_set_update_permissions (app, additional_permissions);

	if (additional_permissions != NULL &&
	    !gs_app_permissions_is_empty (additional_permissions))
		gs_app_add_quirk (app, GS_APP_QUIRK_NEW_PERMISSIONS);
	else
		gs_app_remove_quirk (app, GS_APP_QUIRK_NEW_PERMISSIONS);
}

static void
gs_flatpak_set_metadata (GsFlatpak *self, GsApp *app, FlatpakRef *xref)
{
	g_autofree gchar *ref_tmp = flatpak_ref_format_ref (FLATPAK_REF (xref));
	guint64 installed_size = 0, download_size = 0;

	/* core */
	gs_flatpak_claim_app (self, app);
	gs_app_set_branch (app, flatpak_ref_get_branch (xref));
	gs_app_add_source (app, ref_tmp);
	gs_app_set_metadata (app, "GnomeSoftware::packagename-value",  ref_tmp);
	gs_plugin_refine_item_scope (self, app);

	/* flatpak specific */
	gs_flatpak_app_set_ref_kind (app, flatpak_ref_get_kind (xref));
	gs_flatpak_app_set_ref_name (app, flatpak_ref_get_name (xref));
	gs_flatpak_app_set_ref_arch (app, flatpak_ref_get_arch (xref));
	gs_flatpak_app_set_commit (app, flatpak_ref_get_commit (xref));

	/* map the flatpak kind to the gnome-software kind */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_UNKNOWN ||
	    gs_app_get_kind (app) == AS_COMPONENT_KIND_GENERIC) {
		gs_flatpak_set_kind_from_flatpak (app, xref);
	}

	if (FLATPAK_IS_REMOTE_REF (xref) && flatpak_remote_ref_get_eol (FLATPAK_REMOTE_REF (xref)) != NULL)
		gs_app_set_metadata (app, "GnomeSoftware::EolReason", flatpak_remote_ref_get_eol (FLATPAK_REMOTE_REF (xref)));
	else if (FLATPAK_IS_INSTALLED_REF (xref) && flatpak_installed_ref_get_eol (FLATPAK_INSTALLED_REF (xref)) != NULL)
		gs_app_set_metadata (app, "GnomeSoftware::EolReason", flatpak_installed_ref_get_eol (FLATPAK_INSTALLED_REF (xref)));

	if (FLATPAK_IS_REMOTE_REF (xref)) {
		installed_size = flatpak_remote_ref_get_installed_size (FLATPAK_REMOTE_REF (xref));
		download_size = flatpak_remote_ref_get_download_size (FLATPAK_REMOTE_REF (xref));
	} else if (FLATPAK_IS_INSTALLED_REF (xref)) {
		installed_size = flatpak_installed_ref_get_installed_size (FLATPAK_INSTALLED_REF (xref));
	}

	gs_app_set_size_installed (app, (installed_size != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, installed_size);
	gs_app_set_size_download (app, (download_size != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, download_size);
}

static GsApp *
gs_flatpak_create_app (GsFlatpak *self,
		       const gchar *origin,
		       FlatpakRef *xref,
		       FlatpakRemote *xremote,
		       gboolean interactive,
		       gboolean allow_cached,
		       GCancellable *cancellable)
{
	GsApp *app_cached;
	g_autoptr(GsApp) app = NULL;

	/* create a temp GsApp */
	app = gs_app_new (flatpak_ref_get_name (xref));
	gs_flatpak_set_metadata (self, app, xref);
	if (origin != NULL) {
		gs_flatpak_set_app_origin (self, app, origin, xremote, interactive, cancellable);

		if (allow_cached && !(self->flags & GS_FLATPAK_FLAG_IS_TEMPORARY)) {
			/* return the ref'd cached copy, only if the origin is known */
			app_cached = gs_plugin_cache_lookup (self->plugin, gs_app_get_unique_id (app));
			if (app_cached != NULL)
				return app_cached;
		}
	}

	/* fallback values */
	if (gs_flatpak_app_get_ref_kind (app) == FLATPAK_REF_KIND_RUNTIME) {
		g_autoptr(GIcon) icon = NULL;
		gs_app_set_name (app, GS_APP_QUALITY_NORMAL,
				 flatpak_ref_get_name (FLATPAK_REF (xref)));
		gs_app_set_summary (app, GS_APP_QUALITY_NORMAL,
				    "Framework for applications");
		gs_app_set_version (app, flatpak_ref_get_branch (FLATPAK_REF (xref)));
		icon = g_themed_icon_new ("system-component-runtime");
		gs_app_add_icon (app, icon);
	}

	/* Don't add NULL origin apps to the cache. If the app is later set to
	 * origin x the cache may return it as a match for origin y since the cache
	 * hash table uses as_utils_data_id_equal() as the equal func and a NULL
	 * origin becomes a "*" in gs_utils_build_unique_id().
	 */
	if (origin != NULL && allow_cached && !(self->flags & GS_FLATPAK_FLAG_IS_TEMPORARY))
		return gs_plugin_cache_add_or_lookup (self->plugin, app);

	/* no existing match, just steal the temp object */
	return g_steal_pointer (&app);
}

static GsApp *
gs_flatpak_create_source (GsFlatpak *self, FlatpakRemote *xremote)
{
	g_autoptr(GsApp) app = NULL;

	/* create a temp GsApp */
	app = gs_flatpak_app_new_from_remote (self->plugin, xremote,
					      flatpak_installation_get_is_user (self->installation_noninteractive));
	gs_flatpak_claim_app (self, app);

	/* the ref'd cached copy if there is one, else this one, cached */
	return gs_plugin_cache_add_or_lookup (self->plugin, app);
}

/* Drops the installed refs and the remotes, which are looked up together.
 * Must be called with installed_refs_mutex held, or while finalizing. */
static void
gs_flatpak_drop_installed_refs_locked (GsFlatpak *self)
{
	g_clear_pointer (&self->installed_refs, g_ptr_array_unref);
	g_clear_pointer (&self->installed_refs_by_key, g_hash_table_unref);
	g_clear_pointer (&self->remotes_by_name, g_hash_table_unref);
}

typedef enum {
	REMOTE_REFS_NOT_LISTED,
	REMOTE_REFS_LISTING,
	REMOTE_REFS_LISTED,  /* all the refs of the default arch are known */
	REMOTE_REFS_UNLISTABLE,  /* not listed again until the refs are dropped */
} RemoteRefsState;

/* The refs of a remote which were listed or looked up. */
typedef struct {
	RemoteRefsState	 state;
	GHashTable	*refs;  /* (owned) (element-type RemoteRefEntry RemoteRefEntry) */
} RemoteRefs;

/* What the callers read of a ref, which is much smaller than its
 * FlatpakRemoteRef with the metadata of the ref: a listing of Flathub keeps
 * thousands of refs. The names, arches, branches and EOL reasons are
 * interned, as many refs share them. The key is @kind, @name and, if
 * @with_arch and @with_branch are set, @arch and @branch; they are unset if
 * the ref was looked up without them. */
typedef struct {
	FlatpakRefKind	 kind;
	gboolean	 with_arch;
	gboolean	 with_branch;
	GRefString	*name;  /* (owned) */
	GRefString	*arch;  /* (owned) (nullable) */
	GRefString	*branch;  /* (owned) (nullable) */
	gchar		*commit;  /* (owned) (nullable) */
	GRefString	*eol;  /* (owned) (nullable) */
	GRefString	*eol_rebase;  /* (owned) (nullable) */
	guint64		 installed_size;
	guint64		 download_size;
} RemoteRefEntry;

static guint
remote_ref_entry_hash (gconstpointer key)
{
	const RemoteRefEntry *entry = key;
	const gchar *fields[] = { entry->name,
				  entry->with_arch ? entry->arch : NULL,
				  entry->with_branch ? entry->branch : NULL };
	guint hash = entry->kind;

	for (gsize i = 0; i < G_N_ELEMENTS (fields); i++)
		hash = hash * 31 + (fields[i] != NULL ? g_str_hash (fields[i]) : 0);

	return hash;
}

static gboolean
remote_ref_entry_equal (gconstpointer a,
			gconstpointer b)
{
	const RemoteRefEntry *ea = a;
	const RemoteRefEntry *eb = b;

	return ea->kind == eb->kind &&
	       ea->with_arch == eb->with_arch &&
	       ea->with_branch == eb->with_branch &&
	       g_strcmp0 (ea->name, eb->name) == 0 &&
	       (!ea->with_arch || g_strcmp0 (ea->arch, eb->arch) == 0) &&
	       (!ea->with_branch || g_strcmp0 (ea->branch, eb->branch) == 0);
}

static GRefString *
ref_string_new_intern_nullable (const gchar *str)
{
	return (str != NULL) ? g_ref_string_new_intern (str) : NULL;
}

static void
remote_ref_entry_free (gpointer data)
{
	RemoteRefEntry *entry = data;

	g_clear_pointer (&entry->name, g_ref_string_release);
	g_clear_pointer (&entry->arch, g_ref_string_release);
	g_clear_pointer (&entry->branch, g_ref_string_release);
	g_free (entry->commit);
	g_clear_pointer (&entry->eol, g_ref_string_release);
	g_clear_pointer (&entry->eol_rebase, g_ref_string_release);
	g_free (entry);
}

static void
remote_refs_free (gpointer data)
{
	RemoteRefs *remote = data;

	g_hash_table_unref (remote->refs);
	g_free (remote);
}

/* The debug info and the sources of the apps are many of the refs of
 * Flathub, and only looked up if one was installed by other means. They
 * are not kept when listing a remote, and looked up on their own instead. */
static gboolean
remote_ref_name_is_listed (const gchar *name)
{
	return !g_str_has_suffix (name, ".Debug") && !g_str_has_suffix (name, ".Sources");
}

static void
remote_refs_add (RemoteRefs       *remote,
		 FlatpakRemoteRef *ref,
		 gboolean          with_arch,
		 gboolean          with_branch)
{
	FlatpakRef *xref = FLATPAK_REF (ref);
	RemoteRefEntry *entry = g_new0 (RemoteRefEntry, 1);

	entry->kind = flatpak_ref_get_kind (xref);
	entry->with_arch = with_arch;
	entry->with_branch = with_branch;
	entry->name = g_ref_string_new_intern (flatpak_ref_get_name (xref));
	entry->arch = ref_string_new_intern_nullable (flatpak_ref_get_arch (xref));
	entry->branch = ref_string_new_intern_nullable (flatpak_ref_get_branch (xref));
	entry->commit = g_strdup (flatpak_ref_get_commit (xref));
	entry->eol = ref_string_new_intern_nullable (flatpak_remote_ref_get_eol (ref));
	entry->eol_rebase = ref_string_new_intern_nullable (flatpak_remote_ref_get_eol_rebase (ref));
	entry->installed_size = flatpak_remote_ref_get_installed_size (ref);
	entry->download_size = flatpak_remote_ref_get_download_size (ref);
	g_hash_table_add (remote->refs, entry);
}

/* Returns a new FlatpakRemoteRef of @origin for the kept ref, which has no
 * metadata and no collection ID, as the callers do not read them. */
static FlatpakRemoteRef *
remote_refs_lookup (RemoteRefs     *remote,
		    const gchar    *origin,
		    FlatpakRefKind  kind,
		    const gchar    *name,
		    const gchar    *arch,
		    const gchar    *branch)
{
	RemoteRefEntry key = {
		.kind = kind,
		.with_arch = (arch != NULL),
		.with_branch = (branch != NULL),
		.name = (GRefString *) name,
		.arch = (GRefString *) arch,
		.branch = (GRefString *) branch,
	};
	RemoteRefEntry *entry = g_hash_table_lookup (remote->refs, &key);

	if (entry == NULL)
		return NULL;

	return g_object_new (FLATPAK_TYPE_REMOTE_REF,
			     "kind", entry->kind,
			     "name", entry->name,
			     "arch", entry->arch,
			     "branch", entry->branch,
			     "commit", entry->commit,
			     "remote-name", origin,
			     "installed-size", entry->installed_size,
			     "download-size", entry->download_size,
			     "end-of-life", entry->eol,
			     "end-of-life-rebase", entry->eol_rebase,
			     NULL);
}

/* Must be called with remote_refs_mutex held. */
static RemoteRefs *
gs_flatpak_get_remote_refs_locked (GsFlatpak   *self,
				   const gchar *origin)
{
	RemoteRefs *remote = g_hash_table_lookup (self->remote_refs, origin);

	if (remote != NULL)
		return remote;

	remote = g_new0 (RemoteRefs, 1);
	remote->refs = g_hash_table_new_full (remote_ref_entry_hash, remote_ref_entry_equal,
					      remote_ref_entry_free, NULL);
	g_hash_table_insert (self->remote_refs, g_strdup (origin), remote);

	return remote;
}

static void
gs_flatpak_drop_remote_refs (GsFlatpak *self)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->remote_refs_mutex);

	g_hash_table_remove_all (self->remote_refs);
	self->remote_refs_generation++;
	g_cond_broadcast (&self->remote_refs_cond);
}

/* Returns what the remotes are like, which changes when a remote is added,
 * removed or changed, or, with @with_metadata, its metadata is downloaded,
 * as then the refs listed from it may have changed. */
static gchar *
gs_flatpak_dup_remotes_state_full (GsFlatpak *self,
				   gboolean   with_metadata)
{
	g_autoptr(GPtrArray) xremotes = NULL;
	g_autoptr(GString) state = g_string_new (NULL);

	xremotes = flatpak_installation_list_remotes (self->installation_noninteractive, NULL, NULL);
	if (xremotes == NULL)
		return NULL;

	for (guint i = 0; i < xremotes->len; i++) {
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		g_autofree gchar *url = flatpak_remote_get_url (xremote);
		g_autofree gchar *filter = flatpak_remote_get_filter (xremote);
		g_autoptr(GFile) timestamp = flatpak_remote_get_appstream_timestamp (xremote, NULL);
		g_autoptr(GFileInfo) info = NULL;
		guint64 mtime = 0;
		guint32 mtime_usec = 0;

		if (with_metadata)
			info = g_file_query_info (timestamp,
						  G_FILE_ATTRIBUTE_TIME_MODIFIED "," G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC,
						  G_FILE_QUERY_INFO_NONE, NULL, NULL);
		if (info != NULL) {
			mtime = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
			mtime_usec = g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
		}

		g_string_append_printf (state, "%s %s %s %d %" G_GUINT64_FORMAT ".%06u\n",
					flatpak_remote_get_name (xremote),
					url != NULL ? url : "",
					filter != NULL ? filter : "",
					flatpak_remote_get_disabled (xremote),
					mtime, mtime_usec);
	}

	return g_string_free (g_steal_pointer (&state), FALSE);
}

static gchar *
gs_flatpak_dup_remotes_state (GsFlatpak *self)
{
	return gs_flatpak_dup_remotes_state_full (self, TRUE);
}

/* Drops the refs listed from the remotes if a remote changed since they were
 * last dropped here. A change of the installation which is not one of a
 * remote, such as an install, update or uninstall, keeps them: listing the
 * refs of Flathub again takes a second or more after an operation, and the
 * refines of the pages wait for it. */
static void
gs_flatpak_drop_remote_refs_if_changed (GsFlatpak *self)
{
	g_autofree gchar *remotes_state = gs_flatpak_dup_remotes_state (self);
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->remote_refs_mutex);

	if (remotes_state != NULL && g_strcmp0 (remotes_state, self->remotes_state) == 0)
		return;

	g_debug ("the remotes changed, so their listed refs are dropped");
	g_free (self->remotes_state);
	self->remotes_state = g_steal_pointer (&remotes_state);
	g_clear_pointer (&locker, g_mutex_locker_free);

	gs_flatpak_drop_remote_refs (self);
}

/* Returns a stamp of the installation's `.changed` file, which libflatpak
 * touches whenever it installs, updates or removes a ref or changes a
 * remote, and which the file monitor of the installation watches; %NULL if
 * it cannot be read. A burst of events of the monitor for one change finds
 * the same stamp. */
static gchar *
gs_flatpak_dup_changed_stamp (GsFlatpak *self)
{
	g_autoptr(GFile) path = flatpak_installation_get_path (self->installation_noninteractive);
	g_autoptr(GFile) changed = g_file_get_child (path, ".changed");
	g_autoptr(GFileInfo) info = NULL;

	info = g_file_query_info (changed,
				  G_FILE_ATTRIBUTE_UNIX_INODE ","
				  G_FILE_ATTRIBUTE_TIME_MODIFIED ","
				  G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC,
				  G_FILE_QUERY_INFO_NONE, NULL, NULL);
	if (info == NULL)
		return NULL;

	return g_strdup_printf ("%" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT ".%06u",
				g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_UNIX_INODE),
				g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED),
				g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC));
}

/* The caches are dropped, so they reflect the installation at least as it
 * is now: a change reported later with the same stamp is known to them. */
static void
gs_flatpak_note_caches_dropped (GsFlatpak *self)
{
	g_autofree gchar *stamp = gs_flatpak_dup_changed_stamp (self);
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->stamps_mutex);

	g_free (self->stamp_cached);
	self->stamp_cached = g_steal_pointer (&stamp);
}

/* Returns whether the caches reflect the installation as @stamp says it is */
static gboolean
gs_flatpak_caches_reflect (GsFlatpak   *self,
			   const gchar *stamp)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->stamps_mutex);

	return stamp != NULL && g_strcmp0 (stamp, self->stamp_cached) == 0;
}

static void gs_flatpak_invalidate_silo (GsFlatpak *self);
static void gs_flatpak_request_silo_rebuild (GsFlatpak *self,
					     gboolean   report);

/* Rebuilds the silo if what it is built from changed since it was built,
 * as rebuilding the silo of a large remote takes a second or more. A
 * change of the remotes invalidates it, so that the next query does not
 * read the apps of a remote which was removed or disabled. New metadata of
 * the same remotes, or a change of the installed apps, which the silo only
 * merges the desktop files of, rebuilds it in the background, and the
 * queries read the silo in use meanwhile; after new metadata, the plugin
 * reloads once the new silo is in use, so the pages show it. */
static void
gs_flatpak_invalidate_silo_if_changed (GsFlatpak *self)
{
	g_autofree gchar *stamp = gs_flatpak_dup_changed_stamp (self);
	g_autofree gchar *remotes_state = gs_flatpak_dup_remotes_state (self);
	g_autofree gchar *remotes_config = gs_flatpak_dup_remotes_state_full (self, FALSE);
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->stamps_mutex);
	gboolean same_config = (remotes_config != NULL && g_strcmp0 (remotes_config, self->silo_remotes_config) == 0);
	gboolean same_remotes = (remotes_state != NULL && g_strcmp0 (remotes_state, self->silo_remotes) == 0);
	gboolean same_stamp = (stamp != NULL && g_strcmp0 (stamp, self->silo_stamp) == 0);

	g_clear_pointer (&locker, g_mutex_locker_free);

	if (!same_config) {
		gs_flatpak_invalidate_silo (self);
		return;
	}
	if (!same_remotes) {
		g_debug ("%s: the metadata of the remotes changed, so the silo is rebuilt in the background", gs_flatpak_get_id (self));
		gs_flatpak_request_silo_rebuild (self, TRUE);
		return;
	}
	if (!same_stamp) {
		g_debug ("%s: the installed apps changed, so the silo is rebuilt in the background", gs_flatpak_get_id (self));
		gs_flatpak_request_silo_rebuild (self, FALSE);
		return;
	}
	g_debug ("%s: the installation and the remotes did not change, so the silo is kept", gs_flatpak_get_id (self));
}

static void
gs_flatpak_invalidate_silo (GsFlatpak *self)
{
	gs_silo_wrapper_invalidate (self->silo_wrapper);

	/* the remote refs come from the same metadata as the silo */
	gs_flatpak_drop_remote_refs_if_changed (self);
}

/* Drops what is read from the installation, but not the silo */
static void
gs_flatpak_drop_caches (GsFlatpak *self)
{
	g_autoptr(GMutexLocker) locker = NULL;

	/* drop the installed refs cache */
	locker = g_mutex_locker_new (&self->installed_refs_mutex);
	gs_flatpak_drop_installed_refs_locked (self);
	g_clear_pointer (&locker, g_mutex_locker_free);

	/* drop the remote title cache */
	locker = g_mutex_locker_new (&self->remote_title_mutex);
	g_hash_table_remove_all (self->remote_title);
	g_clear_pointer (&locker, g_mutex_locker_free);

	/* give all the repos a second chance */
	locker = g_mutex_locker_new (&self->broken_remotes_mutex);
	g_hash_table_remove_all (self->broken_remotes);
	g_clear_pointer (&locker, g_mutex_locker_free);

	gs_flatpak_note_caches_dropped (self);

	g_atomic_int_set (&self->requires_full_rescan, TRUE);
}

static void
gs_flatpak_internal_data_changed (GsFlatpak *self)
{
	gs_flatpak_invalidate_silo (self);
	gs_flatpak_drop_caches (self);
}

/* Run in the background lane of the plugin's worker */
static void
gs_flatpak_rebuild_silo_thread_cb (GTask        *task,
				   gpointer      source_object,
				   gpointer      task_data,
				   GCancellable *cancellable)
{
	GsFlatpak *self = GS_FLATPAK (source_object);
	g_autoptr(GError) local_error = NULL;
	gboolean replaced = FALSE;

	/* a change from now on queues one more rebuild */
	g_atomic_int_set (&self->silo_rebuild_queued, FALSE);

	if (!gs_silo_wrapper_rebuild (self->silo_wrapper, FALSE, &replaced, cancellable, &local_error)) {
		/* the next query builds it and reports the error */
		g_debug ("%s: failed to rebuild the silo: %s", gs_flatpak_get_id (self), local_error->message);
		gs_silo_wrapper_invalidate (self->silo_wrapper);
	} else if (replaced) {
		g_debug ("%s: the rebuilt silo is in use", gs_flatpak_get_id (self));
	}

	if (g_atomic_int_compare_and_exchange (&self->silo_rebuild_report, TRUE, FALSE)) {
		gs_plugin_cache_invalidate (self->plugin);
		gs_plugin_reload (self->plugin);
	}

	g_task_return_boolean (task, TRUE);
}

/* Marks the silo stale and rebuilds it in the background, once for any
 * number of requests made before the rebuild starts: the queries read the
 * silo in use meanwhile. With @report, the plugin reloads after it. */
static void
gs_flatpak_request_silo_rebuild (GsFlatpak *self,
				 gboolean   report)
{
	g_autoptr(GMutexLocker) locker = NULL;
	g_autoptr(GTask) task = NULL;

	if (report)
		g_atomic_int_set (&self->silo_rebuild_report, TRUE);
	gs_silo_wrapper_mark_stale (self->silo_wrapper);

	locker = g_mutex_locker_new (&self->silo_worker_mutex);

	/* no worker, or it is shutting down: the next query rebuilds it */
	if (self->silo_worker == NULL) {
		gs_silo_wrapper_invalidate (self->silo_wrapper);
		if (g_atomic_int_compare_and_exchange (&self->silo_rebuild_report, TRUE, FALSE)) {
			gs_plugin_cache_invalidate (self->plugin);
			gs_plugin_reload (self->plugin);
		}
		return;
	}

	if (!g_atomic_int_compare_and_exchange (&self->silo_rebuild_queued, FALSE, TRUE))
		return;

	task = g_task_new (self, NULL, NULL, NULL);
	g_task_set_source_tag (task, gs_flatpak_request_silo_rebuild);
	gs_worker_thread_queue (self->silo_worker, G_PRIORITY_LOW,
				gs_flatpak_rebuild_silo_thread_cb, g_steal_pointer (&task));
}

static void
remote_refs_wait_cancelled_cb (GCancellable *cancellable,
			       GsFlatpak    *self)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->remote_refs_mutex);

	g_cond_broadcast (&self->remote_refs_cond);
}

/* Waits until no listing of @origin is running any more. Returns %FALSE if
 * @cancellable was cancelled meanwhile. Must be called without
 * remote_refs_mutex held. */
static gboolean
gs_flatpak_wait_for_remote_listing (GsFlatpak    *self,
				    const gchar  *origin,
				    GCancellable *cancellable)
{
	gulong handler_id = 0;

	/* connected before taking the lock, as the handler takes it, and
	 * runs right away if @cancellable is cancelled already */
	if (cancellable != NULL)
		handler_id = g_cancellable_connect (cancellable, G_CALLBACK (remote_refs_wait_cancelled_cb), self, NULL);

	g_mutex_lock (&self->remote_refs_mutex);
	while (gs_flatpak_get_remote_refs_locked (self, origin)->state == REMOTE_REFS_LISTING &&
	       !g_cancellable_is_cancelled (cancellable))
		g_cond_wait (&self->remote_refs_cond, &self->remote_refs_mutex);
	g_mutex_unlock (&self->remote_refs_mutex);

	g_cancellable_disconnect (cancellable, handler_id);

	return !g_cancellable_is_cancelled (cancellable);
}

/* Lists all the refs of @origin, once until the refs are dropped. A listing
 * of @origin which is already running is waited for, until @cancellable is
 * cancelled. */
static void
gs_flatpak_ensure_remote_listed (GsFlatpak           *self,
				 FlatpakInstallation *installation,
				 const gchar         *origin,
				 GCancellable        *cancellable)
{
	g_autoptr(GMutexLocker) locker = NULL;
	g_autoptr(GPtrArray) xrefs = NULL;
	g_autoptr(FlatpakRemote) xremote = NULL;
	g_autoptr(GError) error_local = NULL;
	RemoteRefs *remote;
	guint generation;

	locker = g_mutex_locker_new (&self->remote_refs_mutex);
	remote = gs_flatpak_get_remote_refs_locked (self, origin);
	while (remote->state == REMOTE_REFS_LISTING) {
		g_clear_pointer (&locker, g_mutex_locker_free);

		/* the caller is not interested any more, for example as the
		 * page it refines for shows another app now */
		if (!gs_flatpak_wait_for_remote_listing (self, origin, cancellable))
			return;

		/* the refs may have been dropped meanwhile */
		locker = g_mutex_locker_new (&self->remote_refs_mutex);
		remote = gs_flatpak_get_remote_refs_locked (self, origin);
	}
	if (remote->state != REMOTE_REFS_NOT_LISTED)
		return;

	remote->state = REMOTE_REFS_LISTING;
	generation = self->remote_refs_generation;
	g_clear_pointer (&locker, g_mutex_locker_free);

	gs_flatpak_test_delay ("GS_TEST_FLATPAK_LIST_DELAY_MS");
	xrefs = flatpak_installation_list_remote_refs_sync (installation, origin,
							    cancellable, &error_local);
	if (xrefs != NULL)
		xremote = flatpak_installation_get_remote_by_name (installation, origin,
								   cancellable, &error_local);

	locker = g_mutex_locker_new (&self->remote_refs_mutex);

	/* the refs were dropped while listing them, so these may be
	 * outdated; the waiters were woken up when they were dropped */
	if (generation != self->remote_refs_generation)
		return;

	remote = gs_flatpak_get_remote_refs_locked (self, origin);
	g_cond_broadcast (&self->remote_refs_cond);

	if (g_error_matches (error_local, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		remote->state = REMOTE_REFS_NOT_LISTED;
		return;
	}

	if (xrefs == NULL) {
		g_debug ("failed to list the refs of %s: %s", origin, error_local->message);
		remote->state = REMOTE_REFS_UNLISTABLE;
		return;
	}

	for (guint i = 0; i < xrefs->len; i++) {
		FlatpakRemoteRef *xref = g_ptr_array_index (xrefs, i);

		if (remote_ref_name_is_listed (flatpak_ref_get_name (FLATPAK_REF (xref))))
			remote_refs_add (remote, xref, TRUE, TRUE);
	}

	/* a remote which does not enumerate its refs only lists some of them */
	if (xremote == NULL || flatpak_remote_get_noenumerate (xremote)) {
		remote->state = REMOTE_REFS_UNLISTABLE;
		return;
	}

	remote->state = REMOTE_REFS_LISTED;
}

/* Returns the ref @name of @origin. Every lookup in libflatpak loads and
 * validates the summary of the remote and lists all of its refs, which takes
 * long for large remotes. So all the refs of a remote are listed at once, and
 * kept until a remote changed or its metadata was downloaded. Other refs are
 * looked up one at a time.
 *
 * A ref which is not in the listing may have been published since, so it is
 * looked up on its own before it is reported as missing. If it exists, the
 * listing is outdated and all the refs are dropped. */
static FlatpakRemoteRef *
gs_flatpak_fetch_remote_ref (GsFlatpak            *self,
                             FlatpakInstallation  *installation,
                             const gchar          *origin,
                             FlatpakRefKind        kind,
                             const gchar          *name,
                             const gchar          *arch,
                             const gchar          *branch,
                             GCancellable         *cancellable,
                             GError              **error)
{
	g_autoptr(GMutexLocker) locker = NULL;
	g_autoptr(FlatpakRemoteRef) remote_ref = NULL;
	RemoteRefs *remote;
	gboolean listable = (branch != NULL && g_strcmp0 (arch, flatpak_get_default_arch ()) == 0 &&
			     remote_ref_name_is_listed (name));
	gboolean listed_as_missing;
	guint generation;

	locker = g_mutex_locker_new (&self->remote_refs_mutex);
	remote = gs_flatpak_get_remote_refs_locked (self, origin);
	remote_ref = remote_refs_lookup (remote, origin, kind, name, arch, branch);
	if (remote_ref != NULL)
		return g_steal_pointer (&remote_ref);

	if (listable &&
	    (remote->state == REMOTE_REFS_NOT_LISTED || remote->state == REMOTE_REFS_LISTING)) {
		g_clear_pointer (&locker, g_mutex_locker_free);
		gs_flatpak_ensure_remote_listed (self, installation, origin, cancellable);

		locker = g_mutex_locker_new (&self->remote_refs_mutex);
		remote = gs_flatpak_get_remote_refs_locked (self, origin);
		remote_ref = remote_refs_lookup (remote, origin, kind, name, arch, branch);
		if (remote_ref != NULL)
			return g_steal_pointer (&remote_ref);
	}

	listed_as_missing = (listable && remote->state == REMOTE_REFS_LISTED);
	generation = self->remote_refs_generation;
	g_clear_pointer (&locker, g_mutex_locker_free);

	remote_ref = flatpak_installation_fetch_remote_ref_sync (installation, origin, kind,
								 name, arch, branch,
								 cancellable, error);
	if (remote_ref == NULL)
		return NULL;

	if (listed_as_missing) {
		g_debug ("%s was published to %s after its refs were listed", name, origin);
		gs_flatpak_drop_remote_refs (self);
		return g_steal_pointer (&remote_ref);
	}

	/* do not keep a ref which may be outdated */
	locker = g_mutex_locker_new (&self->remote_refs_mutex);
	if (generation == self->remote_refs_generation)
		remote_refs_add (gs_flatpak_get_remote_refs_locked (self, origin), remote_ref,
				 arch != NULL, branch != NULL);

	return g_steal_pointer (&remote_ref);
}

/* Reports a change of the installation, once per change: the file monitor
 * fires several times for one, and goes on firing after the busy period of
 * the operation which made it ended.
 *
 * A change which the caches already reflect was made by an operation of
 * this plugin, which refreshed them after it, and whose job reported the
 * new state of its apps to the store (ARCHITECTURE.md): nothing is dropped
 * and loaded again for it, unless the operation changed the remotes, as
 * installing a .flatpakref adds one, and with them the metadata. Runs in
 * the main thread. */
static gboolean
gs_flatpak_claim_changed_idle_cb (gpointer user_data)
{
	GsFlatpak *self = user_data;
	g_autofree gchar *stamp = gs_flatpak_dup_changed_stamp (self);
	g_autofree gchar *remotes_state = NULL;
	gboolean remotes_changed;

	if (stamp != NULL && g_strcmp0 (stamp, self->stamp_reported) == 0) {
		g_debug ("%s: the change %s is known already", gs_flatpak_get_id (self), stamp);
		return G_SOURCE_REMOVE;
	}
	g_free (self->stamp_reported);
	self->stamp_reported = g_strdup (stamp);

	remotes_state = gs_flatpak_dup_remotes_state_full (self, FALSE);
	remotes_changed = (remotes_state == NULL || g_strcmp0 (remotes_state, self->remotes_reported) != 0);
	g_free (self->remotes_reported);
	self->remotes_reported = g_steal_pointer (&remotes_state);

	/* another program changed the remotes: the next query reads them */
	if (!gs_flatpak_caches_reflect (self, stamp) && remotes_changed) {
		gs_flatpak_internal_data_changed (self);
		gs_plugin_cache_invalidate (self->plugin);
		gs_plugin_reload (self->plugin);
		return G_SOURCE_REMOVE;
	}

	/* another program installed, updated or removed apps: their state is
	 * read again at once, and the plugin reloads once the silo, which
	 * merges their desktop files, was rebuilt in the background */
	if (!gs_flatpak_caches_reflect (self, stamp)) {
		gs_flatpak_drop_caches (self);
		gs_flatpak_request_silo_rebuild (self, TRUE);
		return G_SOURCE_REMOVE;
	}

	if (!remotes_changed) {
		g_debug ("%s: the caches reflect the change %s already", gs_flatpak_get_id (self), stamp);
		return G_SOURCE_REMOVE;
	}

	g_debug ("%s: the caches reflect the change %s, which changed the remotes", gs_flatpak_get_id (self), stamp);
	gs_plugin_reload (self->plugin);

	return G_SOURCE_REMOVE;
}

/* This is called whenever a flatpak in this `FlatpakInstallation` is installed,
 * updated or uninstalled. */
static void
gs_plugin_flatpak_changed_cb (GFileMonitor *monitor,
			      GFile *child,
			      GFile *other_file,
			      GFileMonitorEvent event_type,
			      GsFlatpak *self)
{
	/* The worker can end the busy period between the check and setting
	 * the flag, so set it first and claim it here if the period is over:
	 * gs_flatpak_set_busy() claims it otherwise, and only one of them
	 * wins the exchange. */
	g_debug ("%s: the installation changed (event %u)", gs_flatpak_get_id (self), (guint) event_type);
	g_atomic_int_set (&self->changed_while_busy, TRUE);
	if (gs_flatpak_get_busy (self))
		return;
	if (g_atomic_int_compare_and_exchange (&self->changed_while_busy, TRUE, FALSE))
		gs_flatpak_claim_changed_idle_cb (self);
}

static gboolean
gs_flatpak_add_flatpak_keyword_cb (XbBuilderFixup *self,
				   XbBuilderNode *bn,
				   gpointer user_data,
				   GError **error)
{
	if (g_strcmp0 (xb_builder_node_get_element (bn), "component") == 0)
		gs_appstream_component_add_keyword (bn, "flatpak");
	return TRUE;
}

static gboolean
gs_flatpak_fix_id_desktop_suffix_cb (XbBuilderFixup *self,
				     XbBuilderNode *bn,
				     gpointer user_data,
				     GError **error)
{
	if (g_strcmp0 (xb_builder_node_get_element (bn), "component") == 0) {
		g_auto(GStrv) split = NULL;
		g_autoptr(XbBuilderNode) id = xb_builder_node_get_child (bn, "id", NULL);
		g_autoptr(XbBuilderNode) bundle = xb_builder_node_get_child (bn, "bundle", NULL);
		if (id == NULL || bundle == NULL)
			return TRUE;
		split = g_strsplit (xb_builder_node_get_text (bundle), "/", -1);
		if (g_strv_length (split) != 4)
			return TRUE;
		if (g_strcmp0 (xb_builder_node_get_text (id), split[1]) != 0) {
			g_debug ("fixing up <id>%s</id> to %s",
				 xb_builder_node_get_text (id), split[1]);
			gs_appstream_component_add_provide (bn, xb_builder_node_get_text (id));
			xb_builder_node_set_text (id, split[1], -1);
		}
	}
	return TRUE;
}

static gboolean
gs_flatpak_add_bundle_tag_cb (XbBuilderFixup *self,
			      XbBuilderNode *bn,
			      gpointer user_data,
			      GError **error)
{
	const char *app_ref = (char *)user_data;
	if (g_strcmp0 (xb_builder_node_get_element (bn), "component") == 0) {
		g_autoptr(XbBuilderNode) id = xb_builder_node_get_child (bn, "id", NULL);
		g_autoptr(XbBuilderNode) bundle = xb_builder_node_get_child (bn, "bundle", NULL);
		if (id == NULL || bundle != NULL)
			return TRUE;
		g_debug ("adding <bundle> tag for %s", app_ref);
		xb_builder_node_insert_text (bn, "bundle", app_ref, "type", "flatpak", NULL);
	}
	return TRUE;
}

static gboolean
gs_flatpak_fix_metadata_tag_cb (XbBuilderFixup *self,
				XbBuilderNode *bn,
				gpointer user_data,
				GError **error)
{
	if (g_strcmp0 (xb_builder_node_get_element (bn), "component") == 0) {
		g_autoptr(XbBuilderNode) metadata = xb_builder_node_get_child (bn, "metadata", NULL);
		if (metadata != NULL)
			xb_builder_node_set_element (metadata, "custom");
	}
	return TRUE;
}

static gboolean
gs_flatpak_set_origin_cb (XbBuilderFixup *self,
			  XbBuilderNode *bn,
			  gpointer user_data,
			  GError **error)
{
	const char *remote_name = (char *)user_data;
	if (g_strcmp0 (xb_builder_node_get_element (bn), "components") == 0) {
		xb_builder_node_set_attr (bn, "origin",
					  remote_name);
	}
	return TRUE;
}

static gboolean
gs_flatpak_filter_default_branch_cb (XbBuilderFixup *self,
				     XbBuilderNode *bn,
				     gpointer user_data,
				     GError **error)
{
	const gchar *default_branch = (const gchar *) user_data;
	if (g_strcmp0 (xb_builder_node_get_element (bn), "component") == 0) {
		g_autoptr(XbBuilderNode) bc = xb_builder_node_get_child (bn, "bundle", NULL);
		g_auto(GStrv) split = NULL;
		if (bc == NULL) {
			g_debug ("no bundle for component");
			return TRUE;
		}
		split = g_strsplit (xb_builder_node_get_text (bc), "/", -1);
		if (split == NULL || g_strv_length (split) != 4)
			return TRUE;
		if (g_strcmp0 (split[3], default_branch) != 0) {
			g_debug ("not adding app with branch %s as filtering to %s",
				 split[3], default_branch);
			xb_builder_node_add_flag (bn, XB_BUILDER_NODE_FLAG_IGNORE);
		}
	}
	return TRUE;
}

static gboolean
gs_flatpak_filter_noenumerate_cb (XbBuilderFixup *self,
				  XbBuilderNode *bn,
				  gpointer user_data,
				  GError **error)
{
	const gchar *main_ref = (const gchar *) user_data;

	if (g_strcmp0 (xb_builder_node_get_element (bn), "component") == 0) {
		g_autoptr(XbBuilderNode) bc = xb_builder_node_get_child (bn, "bundle", NULL);
		if (bc == NULL) {
			g_debug ("no bundle for component");
			return TRUE;
		}
		if (g_strcmp0 (xb_builder_node_get_text (bc), main_ref) != 0) {
			g_debug ("not adding app %s as filtering to %s",
				 xb_builder_node_get_text (bc), main_ref);
			xb_builder_node_add_flag (bn, XB_BUILDER_NODE_FLAG_IGNORE);
		}
	}
	return TRUE;
}

static gboolean
gs_flatpak_tokenize_cb (XbBuilderFixup *self,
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

static void
fixup_flatpak_appstream_xml (XbBuilderSource *source,
		             const char *origin)
{
	g_autoptr(XbBuilderFixup) fixup1 = NULL;
	g_autoptr(XbBuilderFixup) fixup2 = NULL;
	g_autoptr(XbBuilderFixup) fixup3 = NULL;
	g_autoptr(XbBuilderFixup) fixup5 = NULL;

	/* add the flatpak search keyword */
	fixup1 = xb_builder_fixup_new ("AddKeywordFlatpak",
				       gs_flatpak_add_flatpak_keyword_cb,
				       NULL, NULL);
	xb_builder_fixup_set_max_depth (fixup1, 2);
	xb_builder_source_add_fixup (source, fixup1);

	/* ensure the <id> matches the flatpak ref ID  */
	fixup2 = xb_builder_fixup_new ("FixIdDesktopSuffix",
				       gs_flatpak_fix_id_desktop_suffix_cb,
				       NULL, NULL);
	xb_builder_fixup_set_max_depth (fixup2, 2);
	xb_builder_source_add_fixup (source, fixup2);

	/* Fixup <metadata> to <custom> for appstream versions >= 0.9 */
	fixup3 = xb_builder_fixup_new ("FixMetadataTag",
				       gs_flatpak_fix_metadata_tag_cb,
				       NULL, NULL);
	xb_builder_fixup_set_max_depth (fixup3, 2);
	xb_builder_source_add_fixup (source, fixup3);

	fixup5 = xb_builder_fixup_new ("TextTokenize",
				       gs_flatpak_tokenize_cb,
				       NULL, NULL);
	xb_builder_fixup_set_max_depth (fixup5, 2);
	xb_builder_source_add_fixup (source, fixup5);

	if (origin != NULL) {
		g_autoptr(XbBuilderFixup) fixup4 = NULL;

		/* override the *AppStream* origin */
		fixup4 = xb_builder_fixup_new ("SetOrigin",
					       gs_flatpak_set_origin_cb,
					       g_strdup (origin), g_free);
		xb_builder_fixup_set_max_depth (fixup4, 1);
		xb_builder_source_add_fixup (source, fixup4);
	}
}

static gboolean
gs_flatpak_refresh_appstream_remote (GsFlatpak *self,
				     const gchar *remote_name,
				     gboolean interactive,
				     GCancellable *cancellable,
				     GError **error);

static gboolean
gs_flatpak_add_apps_from_xremote (GsFlatpak *self,
				  XbBuilder *builder,
				  FlatpakRemote *xremote,
				  gboolean interactive,
				  GCancellable *cancellable,
				  GError **error)
{
	g_autofree gchar *appstream_dir_fn = NULL;
	g_autofree gchar *appstream_fn = NULL;
	g_autofree gchar *icon_prefix = NULL;
	g_autofree gchar *default_branch = NULL;
	g_autoptr(GFile) appstream_dir = NULL;
	g_autoptr(GFile) file_xml = NULL;
	g_autoptr(GSettings) settings = NULL;
	g_autoptr(XbBuilderNode) info = NULL;
	g_autoptr(XbBuilderSource) source = xb_builder_source_new ();
	const gchar *remote_name = flatpak_remote_get_name (xremote);
	gboolean did_refresh = FALSE;

	/* get the AppStream data location */
	appstream_dir = flatpak_remote_get_appstream_dir (xremote, NULL);
	if (appstream_dir == NULL) {
		g_autoptr(GError) error_local = NULL;
		g_debug ("no appstream dir for %s, trying refresh...",
			 remote_name);

		if (!gs_flatpak_refresh_appstream_remote (self, remote_name, interactive, cancellable, &error_local)) {
			g_debug ("Failed to refresh appstream data for '%s': %s", remote_name, error_local->message);
			if (g_error_matches (error_local, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED)) {
				g_autoptr(GMutexLocker) locker = NULL;

				locker = g_mutex_locker_new (&self->broken_remotes_mutex);

				/* don't try to fetch this again until refresh() */
				g_hash_table_insert (self->broken_remotes,
						     g_strdup (remote_name),
						     GUINT_TO_POINTER (1));
			}
			return TRUE;
		}

		appstream_dir = flatpak_remote_get_appstream_dir (xremote, NULL);
		if (appstream_dir == NULL) {
			g_debug ("no appstream dir for %s even after refresh, skipping",
				 remote_name);
			return TRUE;
		}

		did_refresh = TRUE;
	}

	/* load the file into a temp silo */
	appstream_dir_fn = g_file_get_path (appstream_dir);
	appstream_fn = g_build_filename (appstream_dir_fn, "appstream.xml.gz", NULL);
	if (!g_file_test (appstream_fn, G_FILE_TEST_EXISTS)) {
		g_autoptr(GError) error_local = NULL;
		g_debug ("no appstream metadata found for '%s' (file: %s), %s",
			 remote_name,
			 appstream_fn,
			 did_refresh ? "skipping" : "trying refresh...");
		if (did_refresh)
			return TRUE;

		if (!gs_flatpak_refresh_appstream_remote (self, remote_name, interactive, cancellable, &error_local)) {
			g_debug ("Failed to refresh appstream data for '%s': %s", remote_name, error_local->message);
			if (g_error_matches (error_local, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED)) {
				g_autoptr(GMutexLocker) locker = NULL;

				locker = g_mutex_locker_new (&self->broken_remotes_mutex);

				/* don't try to fetch this again until refresh() */
				g_hash_table_insert (self->broken_remotes,
						     g_strdup (remote_name),
						     GUINT_TO_POINTER (1));
			}
			return TRUE;
		}

		if (!g_file_test (appstream_fn, G_FILE_TEST_EXISTS)) {
			g_debug ("no appstream metadata found for '%s', even after refresh (file: %s), skipping",
				 remote_name,
				 appstream_fn);
			return TRUE;
		}
	}

	/* add source */
	file_xml = g_file_new_for_path (appstream_fn);
	if (!xb_builder_source_load_file (source, file_xml,
					  XB_BUILDER_SOURCE_FLAG_WATCH_FILE |
					  XB_BUILDER_SOURCE_FLAG_LITERAL_TEXT,
					  cancellable,
					  error))
		return FALSE;

	fixup_flatpak_appstream_xml (source, remote_name);

	/* add metadata */
	icon_prefix = g_build_filename (appstream_dir_fn, "icons", NULL);
	info = xb_builder_node_insert (NULL, "info", NULL);
	xb_builder_node_insert_text (info, "scope", as_component_scope_to_string (self->scope), NULL);
	xb_builder_node_insert_text (info, "icon-prefix", icon_prefix, NULL);
	xb_builder_source_set_info (source, info);

	/* only add the specific app for noenumerate=true */
	if (flatpak_remote_get_noenumerate (xremote)) {
		g_autofree gchar *main_ref = NULL;

		main_ref = flatpak_remote_get_main_ref (xremote);

		if (main_ref != NULL) {
			g_autoptr(XbBuilderFixup) fixup = NULL;
			fixup = xb_builder_fixup_new ("FilterNoEnumerate",
						      gs_flatpak_filter_noenumerate_cb,
						      g_strdup (main_ref),
						      g_free);
			xb_builder_fixup_set_max_depth (fixup, 2);
			xb_builder_source_add_fixup (source, fixup);
		}
	}

	/* do we want to filter to the default branch */
	settings = g_settings_new ("org.gnome.software");
	default_branch = flatpak_remote_get_default_branch (xremote);
	if (g_settings_get_boolean (settings, "filter-default-branch") &&
	    default_branch != NULL) {
		g_autoptr(XbBuilderFixup) fixup = NULL;
		fixup = xb_builder_fixup_new ("FilterDefaultbranch",
					      gs_flatpak_filter_default_branch_cb,
					      flatpak_remote_get_default_branch (xremote),
					      g_free);
		xb_builder_fixup_set_max_depth (fixup, 2);
		xb_builder_source_add_fixup (source, fixup);
	}

	/* success */
	xb_builder_import_source (builder, source);
	return TRUE;
}

static gchar *
gs_flatpak_get_desktop_files_dir (GsFlatpak *self)
{
	g_autoptr(GFile) path = NULL;
	g_autofree gchar *path_str = NULL;

	path = flatpak_installation_get_path (self->installation_noninteractive);
	path_str = g_file_get_path (path);
	return g_build_filename (path_str, "exports", "share", "applications", NULL);
}

static void
gs_flatpak_rescan_installed (GsFlatpak *self,
			     XbBuilder *builder,
			     GCancellable *cancellable,
			     GError **error)
{
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error_local = NULL;

	/* add all installed desktop files */
	path = gs_flatpak_get_desktop_files_dir (self);
	if (!gs_appstream_load_desktop_files (builder, path, NULL, NULL, cancellable, &error_local))
		g_debug ("Failed to read flatpak .desktop files in %s: %s", path, error_local->message);
}

static XbSilo *
gs_flatpak_build_silo (GsSiloWrapper *wrapper,
		       gboolean interactive,
		       gpointer user_data,
		       GCancellable *cancellable,
		       GError **error)
{
	GsFlatpak *self = user_data;
	g_autofree gchar *blobfn = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GPtrArray) xremotes = NULL;
	g_autoptr(GPtrArray) desktop_paths = NULL;
	g_autoptr(XbBuilder) builder = NULL;
	g_autoptr(XbSilo) silo = NULL;
	g_autofree gchar *silo_stamp = NULL;
	g_autofree gchar *silo_remotes = NULL;
	g_autofree gchar *silo_remotes_config = NULL;
	g_autoptr(GMutexLocker) locker = NULL;
	gboolean rebuild;

	/* recorded first: a change while building makes them differ */
	silo_stamp = gs_flatpak_dup_changed_stamp (self);
	silo_remotes = gs_flatpak_dup_remotes_state (self);
	silo_remotes_config = gs_flatpak_dup_remotes_state_full (self, FALSE);
	locker = g_mutex_locker_new (&self->stamps_mutex);
	rebuild = (self->silo_remotes != NULL);
	g_free (self->silo_stamp);
	self->silo_stamp = g_steal_pointer (&silo_stamp);
	g_free (self->silo_remotes);
	self->silo_remotes = g_steal_pointer (&silo_remotes);
	g_free (self->silo_remotes_config);
	self->silo_remotes_config = g_steal_pointer (&silo_remotes_config);
	g_clear_pointer (&locker, g_mutex_locker_free);

	/* for the flow tests: rebuilding the silo of Flathub takes a second
	 * or more; the first build is not delayed */
	if (rebuild)
		gs_flatpak_test_delay ("GS_TEST_FLATPAK_SILO_REBUILD_MS");

	builder = xb_builder_new ();

	/* verbose profiling */
	if (g_getenv ("GS_XMLB_VERBOSE") != NULL) {
		xb_builder_set_profile_flags (builder,
					      XB_SILO_PROFILE_FLAG_XPATH |
					      XB_SILO_PROFILE_FLAG_DEBUG);
	}

	gs_appstream_add_current_locales (builder);

	/* go through each remote adding metadata */
	xremotes = flatpak_installation_list_remotes (gs_flatpak_get_installation (self, interactive),
						      cancellable,
						      error);
	if (xremotes == NULL) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	for (guint i = 0; i < xremotes->len; i++) {
		g_autoptr(GError) error_local = NULL;
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		if (flatpak_remote_get_disabled (xremote))
			continue;
		g_debug ("found remote %s",
			 flatpak_remote_get_name (xremote));
		if (!gs_flatpak_add_apps_from_xremote (self, builder, xremote, interactive, cancellable, &error_local)) {
			g_debug ("Failed to add apps from remote ‘%s’; skipping: %s",
				 flatpak_remote_get_name (xremote), error_local->message);
			if (g_cancellable_set_error_if_cancelled (cancellable, error)) {
				gs_flatpak_error_convert (error);
				return NULL;
			}
		}
	}

	/* add any installed files without AppStream info */
	gs_flatpak_rescan_installed (self, builder, cancellable, error);

	/* regenerate with each minor release */
	xb_builder_append_guid (builder, PACKAGE_VERSION);

	/* Merge data from the installed files and the system appstream data,
	   which is always checked, even when the 'appstream_paths' is NULL. */
	desktop_paths = g_ptr_array_new_with_free_func (g_free);
	g_ptr_array_add (desktop_paths, gs_flatpak_get_desktop_files_dir (self));
	gs_appstream_add_data_merge_fixup (builder, NULL, desktop_paths, cancellable);

	/* create per-user cache */
	blobfn = gs_utils_get_cache_filename (gs_flatpak_get_id (self),
					      "components.xmlb",
					      GS_UTILS_CACHE_FLAG_WRITEABLE |
					      GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY,
					      error);
	if (blobfn == NULL)
		return NULL;
	file = g_file_new_for_path (blobfn);
	g_debug ("ensuring %s", blobfn);

	silo = xb_builder_ensure (builder, file,
				  XB_BUILDER_COMPILE_FLAG_IGNORE_INVALID |
				  XB_BUILDER_COMPILE_FLAG_SINGLE_LANG,
				  cancellable, error);
#ifdef __GLIBC__
	/* https://gitlab.gnome.org/GNOME/gnome-software/-/issues/941 
	 * libxmlb <= 0.3.22 makes lots of temporary heap allocations parsing large XMLs
	 * trim the heap after parsing to control RSS growth. */
	malloc_trim (0);
#endif

	return g_steal_pointer (&silo);
}

/* when returned non-NULL, release with gs_silo_wrapper_release() */
static GsSiloWrapper * /* (transfer none) */
gs_flatpak_acquire_silo_wrapper (GsFlatpak *self,
				 gboolean interactive,
				 GCancellable *cancellable,
				 GError **error)
{
	if (!gs_silo_wrapper_acquire (self->silo_wrapper, interactive, cancellable, error))
		return NULL;

	return self->silo_wrapper;
}

/* the returned silo_wrapper is "acquired", call gs_silo_wrapper_release() when no loger needed */
static gboolean
gs_flatpak_rescan_app_data (GsFlatpak *self,
			    gboolean interactive,
			    GsPluginEventCallback event_callback,
			    void *event_user_data,
			    GsSiloWrapper **out_silo_wrapper, /* (transfer none) */
			    GCancellable *cancellable,
			    GError **error)
{
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	/* This runs on more than one worker. The flag is cleared before
	 * refreshing, so that a change while refreshing is not lost. */
	if (g_atomic_int_compare_and_exchange (&self->requires_full_rescan, TRUE, FALSE)) {
		/* Only download the metadata of new remotes. Anything else is
		 * kept up to date by the periodic refresh, and downloading it
		 * here would block all queries until it is done. */
		if (!gs_flatpak_refresh (self, G_MAXUINT, interactive, event_callback, event_user_data, cancellable, error)) {
			gs_flatpak_internal_data_changed (self);
			return FALSE;
		}
	}

	silo_handle = gs_flatpak_acquire_silo_wrapper (self, interactive, cancellable, error);
	if (silo_handle == NULL) {
		gs_flatpak_internal_data_changed (self);
		return FALSE;
	}

	if (out_silo_wrapper != NULL)
		*out_silo_wrapper = g_steal_pointer (&silo_handle);

	return TRUE;
}

gboolean
gs_flatpak_setup (GsFlatpak *self, GCancellable *cancellable, GError **error)
{
	/* watch for changes */
	self->monitor = flatpak_installation_create_monitor (self->installation_noninteractive,
							     cancellable,
							     error);
	if (self->monitor == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	self->changed_id =
		g_signal_connect (self->monitor, "changed",
				  G_CALLBACK (gs_plugin_flatpak_changed_cb), self);

	/* what the remotes are like before their refs are first listed */
	self->remotes_state = gs_flatpak_dup_remotes_state (self);

	/* the installation as the caches, not filled yet, will first read it */
	self->stamp_reported = gs_flatpak_dup_changed_stamp (self);
	self->remotes_reported = gs_flatpak_dup_remotes_state_full (self, FALSE);
	gs_flatpak_note_caches_dropped (self);

	/* success */
	return TRUE;
}

typedef struct {
	GsPlugin	*plugin;
	GsApp		*app;
} GsFlatpakProgressHelper;

static void
gs_flatpak_progress_helper_free (GsFlatpakProgressHelper *phelper)
{
	g_object_unref (phelper->plugin);
	if (phelper->app != NULL)
		g_object_unref (phelper->app);
	g_slice_free (GsFlatpakProgressHelper, phelper);
}

static GsFlatpakProgressHelper *
gs_flatpak_progress_helper_new (GsPlugin *plugin, GsApp *app)
{
	GsFlatpakProgressHelper *phelper;
	phelper = g_slice_new0 (GsFlatpakProgressHelper);
	phelper->plugin = g_object_ref (plugin);
	if (app != NULL)
		phelper->app = g_object_ref (app);
	return phelper;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(GsFlatpakProgressHelper, gs_flatpak_progress_helper_free)

static void
gs_flatpak_progress_cb (const gchar *status,
			guint progress,
			gboolean estimating,
			gpointer user_data)
{
	GsFlatpakProgressHelper *phelper = (GsFlatpakProgressHelper *) user_data;

	if (phelper->app != NULL) {
		if (estimating)
			gs_app_set_progress (phelper->app, GS_APP_PROGRESS_UNKNOWN);
		else
			gs_app_set_progress (phelper->app, progress);
	}
}

static gboolean
gs_flatpak_refresh_appstream_remote (GsFlatpak *self,
				     const gchar *remote_name,
				     gboolean interactive,
				     GCancellable *cancellable,
				     GError **error)
{
	g_autofree gchar *str = NULL;
	g_autoptr(GsApp) app_dl = gs_app_new (gs_plugin_get_name (self->plugin));
	g_autoptr(GsFlatpakProgressHelper) phelper = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);
	g_autoptr(GError) error_local = NULL;

	if ((self->flags & GS_FLATPAK_FLAG_DISABLE_UPDATE) != 0 && !interactive) {
		g_debug ("Not updating remote '%s', because disabled", remote_name);
		return TRUE;
	}

	/* TRANSLATORS: status text when downloading new metadata */
	str = g_strdup_printf (_("Getting flatpak metadata for %s…"), remote_name);
	gs_app_set_summary_missing (app_dl, str);

	gs_flatpak_test_delay ("GS_TEST_FLATPAK_REFRESH_DELAY_MS");
	if (!flatpak_installation_update_remote_sync (installation,
						      remote_name,
						      cancellable,
						      &error_local)) {
		g_debug ("Failed to update metadata for remote %s: %s",
			 remote_name, error_local->message);
		gs_flatpak_error_convert (&error_local);
		g_propagate_error (error, g_steal_pointer (&error_local));
		return FALSE;
	}
	phelper = gs_flatpak_progress_helper_new (self->plugin, app_dl);
	if (!flatpak_installation_update_appstream_full_sync (installation,
							      remote_name,
							      NULL, /* arch */
							      gs_flatpak_progress_cb,
							      phelper,
							      NULL, /* out_changed */
							      cancellable,
							      error)) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	/* success */
	gs_app_set_progress (app_dl, 100);
	return TRUE;
}

static gboolean
gs_flatpak_refresh_appstream (GsFlatpak              *self,
                              guint64                 cache_age_secs,
                              gboolean                interactive,
                              GsPluginEventCallback   event_callback,
                              void                   *event_user_data,
                              GCancellable           *cancellable,
                              GError                **error)
{
	gboolean ret;
	g_autoptr(GPtrArray) xremotes = NULL;
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	/* get remotes */
	xremotes = flatpak_installation_list_remotes (gs_flatpak_get_installation (self, interactive),
						      cancellable,
						      error);
	if (xremotes == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	for (guint i = 0; i < xremotes->len; i++) {
		const gchar *remote_name;
		guint64 tmp;
		g_autoptr(GError) error_local = NULL;
		g_autoptr(GFile) file = NULL;
		g_autoptr(GFile) file_timestamp = NULL;
		g_autofree gchar *appstream_fn = NULL;
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		g_autoptr(GMutexLocker) locker = NULL;

		/* not enabled */
		if (flatpak_remote_get_disabled (xremote))
			continue;

		remote_name = flatpak_remote_get_name (xremote);
		locker = g_mutex_locker_new (&self->broken_remotes_mutex);

		/* skip known-broken repos */
		if (g_hash_table_lookup (self->broken_remotes, remote_name) != NULL) {
			g_debug ("skipping known broken remote: %s", remote_name);
			continue;
		}

		g_clear_pointer (&locker, g_mutex_locker_free);

		/* is the timestamp new enough */
		file_timestamp = flatpak_remote_get_appstream_timestamp (xremote, NULL);
		tmp = gs_utils_get_file_age (file_timestamp);
		if (tmp < cache_age_secs) {
			g_autofree gchar *fn = g_file_get_path (file_timestamp);
			g_debug ("%s is only %" G_GUINT64_FORMAT " seconds old, so ignoring refresh",
				 fn, tmp);
			continue;
		}

		/* download new data */
		g_debug ("%s is %" G_GUINT64_FORMAT " seconds old, so downloading new data",
			 remote_name, tmp);
		ret = gs_flatpak_refresh_appstream_remote (self,
							   remote_name,
							   interactive,
							   cancellable,
							   &error_local);
		if (!ret) {
			g_autoptr(GsPluginEvent) event = NULL;
			if (g_error_matches (error_local,
					     GS_PLUGIN_ERROR,
					     GS_PLUGIN_ERROR_FAILED)) {
				g_debug ("Failed to get AppStream metadata: %s",
					 error_local->message);

				locker = g_mutex_locker_new (&self->broken_remotes_mutex);

				/* don't try to fetch this again until refresh() */
				g_hash_table_insert (self->broken_remotes,
						     g_strdup (remote_name),
						     GUINT_TO_POINTER (1));
				continue;
			}

			/* allow the plugin loader to decide if this should be
			 * shown the user, possibly only for interactive jobs */
			gs_flatpak_error_convert (&error_local);
			event = gs_plugin_event_new ("error", error_local,
						     NULL);
			if (interactive)
				gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
			gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);
			if (event_callback != NULL)
				event_callback (self->plugin, event, event_user_data);
			continue;
		}

		/* add the new AppStream repo to the shared silo */
		file = flatpak_remote_get_appstream_dir (xremote, NULL);
		appstream_fn = g_file_get_path (file);
		g_debug ("using AppStream metadata found at: %s", appstream_fn);
	}

	/* the summaries of the remotes were downloaded with the metadata */
	gs_flatpak_drop_remote_refs_if_changed (self);

	/* rebuild the AppStream silo with the new metadata; the queries read
	 * the one in use meanwhile, unless the remotes changed, or there is
	 * none yet, which the acquire then builds */
	gs_flatpak_invalidate_silo_if_changed (self);
	silo_handle = gs_flatpak_acquire_silo_wrapper (self, interactive, cancellable, error);
	if (silo_handle == NULL) {
		gs_flatpak_internal_data_changed (self);
		return FALSE;
	}

	return TRUE;
}

static void
gs_flatpak_set_metadata_installed (GsFlatpak *self,
				   GsApp *app,
				   FlatpakInstalledRef *xref,
				   gboolean interactive,
				   GCancellable *cancellable)
{
	const gchar *appdata_version;
	guint64 mtime;
	guint64 size_installed;
	g_autofree gchar *metadata_fn = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileInfo) info = NULL;

	/* for all types */
	gs_flatpak_set_metadata (self, app, FLATPAK_REF (xref));
	if (gs_app_get_metadata_item (app, "GnomeSoftware::Creator") == NULL) {
		gs_app_set_metadata (app, "GnomeSoftware::Creator",
				     gs_plugin_get_name (self->plugin));
	}

	/* get the last time the app was updated */
	metadata_fn = g_build_filename (flatpak_installed_ref_get_deploy_dir (xref),
					"..",
					"active",
					"metadata",
					NULL);
	file = g_file_new_for_path (metadata_fn);
	info = g_file_query_info (file,
				  G_FILE_ATTRIBUTE_TIME_MODIFIED,
				  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
				  NULL, NULL);
	if (info != NULL) {
		mtime = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
		gs_app_set_install_date (app, mtime);
	}

	/* If it's a runtime, check if the main-app info should be set. Note that
	 * checking the app for AS_COMPONENT_KIND_RUNTIME is not good enough because it
	 * could be e.g. AS_COMPONENT_KIND_LOCALIZATION and still be a runtime from
	 * Flatpak's perspective.
	 */
	if (gs_flatpak_app_get_ref_kind (app) == FLATPAK_REF_KIND_RUNTIME &&
	    gs_flatpak_app_get_main_app_ref_name (app) == NULL) {
		g_autoptr(GError) error = NULL;
		g_autoptr(GKeyFile) metadata_file = NULL;
		metadata_file = g_key_file_new ();
		if (g_key_file_load_from_file (metadata_file, metadata_fn,
					       G_KEY_FILE_NONE, &error)) {
			g_autofree gchar *main_app = g_key_file_get_string (metadata_file,
									    "ExtensionOf",
									    "ref", NULL);
			if (main_app != NULL)
				gs_flatpak_app_set_main_app_ref_name (app, main_app);
		} else {
			g_warning ("Error loading the metadata file for '%s': %s",
				   gs_app_get_unique_id (app), error->message);
		}
	}

	/* this is faster than resolving */
	if (gs_app_get_origin (app) == NULL)
		gs_flatpak_set_app_origin (self, app, flatpak_installed_ref_get_origin (xref), NULL, interactive, cancellable);

	/* this is faster than flatpak_installation_fetch_remote_size_sync() */
	size_installed = flatpak_installed_ref_get_installed_size (xref);
	gs_app_set_size_installed (app, (size_installed != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, size_installed);

	appdata_version = flatpak_installed_ref_get_appdata_version (xref);
	if (appdata_version != NULL)
		gs_app_set_version (app, appdata_version);
}

static GsApp *
gs_flatpak_create_installed (GsFlatpak *self,
			     FlatpakInstalledRef *xref,
			     FlatpakRemote *xremote,
			     gboolean interactive,
			     GCancellable *cancellable)
{
	g_autoptr(GsApp) app = NULL;
	const gchar *origin;

	g_return_val_if_fail (xref != NULL, NULL);

	/* create new object */
	origin = flatpak_installed_ref_get_origin (xref);
	app = gs_flatpak_create_app (self, origin, FLATPAK_REF (xref), xremote, interactive, TRUE, cancellable);

	/* Set the state to installed only from some states, to not override the updatable-live or other states */
	if (gs_app_get_state (app) == GS_APP_STATE_UNKNOWN ||
	    gs_app_get_state (app) == GS_APP_STATE_AVAILABLE) {
		gs_app_set_state (app, GS_APP_STATE_UNKNOWN);
		gs_app_set_state (app, GS_APP_STATE_INSTALLED);
	}

	gs_flatpak_set_metadata_installed (self, app, xref, interactive, cancellable);
	return g_steal_pointer (&app);
}

gboolean
gs_flatpak_add_installed (GsFlatpak *self,
			  GsAppList *list,
			  gboolean interactive,
			  GCancellable *cancellable,
			  GError **error)
{
	g_autoptr(GPtrArray) xrefs = NULL;

	/* get apps and runtimes */
	xrefs = flatpak_installation_list_installed_refs (gs_flatpak_get_installation (self, interactive),
							  cancellable, error);
	if (xrefs == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	gs_flatpak_ensure_remote_title (self, interactive, cancellable);

	for (guint i = 0; i < xrefs->len; i++) {
		FlatpakInstalledRef *xref = g_ptr_array_index (xrefs, i);
		g_autoptr(GsApp) app = gs_flatpak_create_installed (self, xref, NULL, interactive, cancellable);
		gs_app_list_add (list, app);
	}

	return TRUE;
}

gboolean
gs_flatpak_add_repositories (GsFlatpak              *self,
                             GsAppList              *list,
                             gboolean                interactive,
                             GsPluginEventCallback   event_callback,
                             void                   *event_user_data,
                             GCancellable           *cancellable,
                             GError                **error)
{
	g_autoptr(GPtrArray) xrefs = NULL;
	g_autoptr(GPtrArray) xremotes = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	/* refresh */
	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, NULL, cancellable, error))
		return FALSE;

	/* get installed apps and runtimes */
	xrefs = flatpak_installation_list_installed_refs (installation,
							  cancellable,
							  error);
	if (xrefs == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	/* get available remotes */
	xremotes = flatpak_installation_list_remotes (installation,
						      cancellable,
						      error);
	if (xremotes == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	for (guint i = 0; i < xremotes->len; i++) {
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		g_autoptr(GsApp) app = NULL;

		/* apps installed from bundles add their own remote that only
		 * can be used for updating that app only -- so hide them */
		if (flatpak_remote_get_noenumerate (xremote))
			continue;

		/* create app */
		app = gs_flatpak_create_source (self, xremote);
		gs_app_list_add (list, app);

		/* add related apps, i.e. what was installed from there */
		for (guint j = 0; j < xrefs->len; j++) {
			FlatpakInstalledRef *xref = g_ptr_array_index (xrefs, j);
			g_autoptr(GsApp) related = NULL;

			/* only apps */
			if (flatpak_ref_get_kind (FLATPAK_REF (xref)) != FLATPAK_REF_KIND_APP)
				continue;
			if (g_strcmp0 (flatpak_installed_ref_get_origin (xref),
				       flatpak_remote_get_name (xremote)) != 0)
				continue;
			related = gs_flatpak_create_installed (self, xref, xremote, interactive, cancellable);
			gs_app_add_related (app, related);
		}
	}
	return TRUE;
}

GsApp *
gs_flatpak_find_repository_by_url (GsFlatpak     *self,
                                   const gchar   *url,
                                   gboolean       interactive,
                                   GCancellable  *cancellable,
                                   GError       **error)
{
	g_autoptr(GPtrArray) xremotes = NULL;

	g_return_val_if_fail (url != NULL, NULL);

	xremotes = flatpak_installation_list_remotes (gs_flatpak_get_installation (self, interactive), cancellable, error);
	if (xremotes == NULL)
		return NULL;
	for (guint i = 0; i < xremotes->len; i++) {
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		g_autofree gchar *url_tmp = flatpak_remote_get_url (xremote);
		if (g_strcmp0 (url, url_tmp) == 0)
			return gs_flatpak_create_source (self, xremote);
	}
	g_set_error (error,
		     GS_PLUGIN_ERROR,
		     GS_PLUGIN_ERROR_NOT_SUPPORTED,
		     "cannot find %s", url);
	return NULL;
}

/* transfer full */
GsApp *
gs_flatpak_ref_to_app (GsFlatpak *self,
		       const gchar *ref,
		       gboolean interactive,
		       GCancellable *cancellable,
		       GError **error)
{
	g_autoptr(GPtrArray) xremotes = NULL;
	g_autoptr(FlatpakRef) parsed_ref = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	g_return_val_if_fail (ref != NULL, NULL);

	g_mutex_lock (&self->installed_refs_mutex);

	if (self->installed_refs == NULL) {
		self->installed_refs = flatpak_installation_list_installed_refs (installation,
								 cancellable, error);

		if (self->installed_refs == NULL) {
			g_mutex_unlock (&self->installed_refs_mutex);
			gs_flatpak_error_convert (error);
			return NULL;
		}
	}

	for (guint i = 0; i < self->installed_refs->len; i++) {
		g_autoptr(FlatpakInstalledRef) xref = g_object_ref (g_ptr_array_index (self->installed_refs, i));
		g_autofree gchar *ref_tmp = flatpak_ref_format_ref (FLATPAK_REF (xref));
		if (g_strcmp0 (ref, ref_tmp) == 0) {
			g_mutex_unlock (&self->installed_refs_mutex);
			return gs_flatpak_create_installed (self, xref, NULL, interactive, cancellable);
		}
	}

	g_mutex_unlock (&self->installed_refs_mutex);

	/* look it up in each remote */
	parsed_ref = flatpak_ref_parse (ref, NULL);
	if (parsed_ref == NULL) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_NOT_SUPPORTED,
			     "cannot find %s", ref);
		return NULL;
	}

	xremotes = flatpak_installation_list_remotes (installation,
						      cancellable, error);
	if (xremotes == NULL) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	for (guint i = 0; i < xremotes->len; i++) {
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		const gchar *origin = flatpak_remote_get_name (xremote);
		g_autoptr(GError) error_local = NULL;
		g_autoptr(FlatpakRemoteRef) remote_ref = NULL;

		/* disabled */
		if (flatpak_remote_get_disabled (xremote))
			continue;

		remote_ref = gs_flatpak_fetch_remote_ref (self, installation, origin,
							  flatpak_ref_get_kind (parsed_ref),
							  flatpak_ref_get_name (parsed_ref),
							  flatpak_ref_get_arch (parsed_ref),
							  flatpak_ref_get_branch (parsed_ref),
							  cancellable, &error_local);
		if (remote_ref == NULL) {
			g_debug ("failed to find %s in '%s': %s", ref, origin, error_local->message);
			continue;
		}

		return gs_flatpak_create_app (self, origin, FLATPAK_REF (remote_ref), xremote, interactive, TRUE, cancellable);
	}

	/* nothing found */
	g_set_error (error,
		     GS_PLUGIN_ERROR,
		     GS_PLUGIN_ERROR_NOT_SUPPORTED,
		     "cannot find %s", ref);
	return NULL;
}

/* This is essentially the inverse of gs_flatpak_app_new_from_repo_file() */
static void
gs_flatpak_update_remote_from_app (GsFlatpak     *self,
                                   FlatpakRemote *xremote,
                                   GsApp         *app)
{
	const gchar *gpg_key;
	const gchar *branch;
	const gchar *title, *homepage, *comment, *description;
	const gchar *filter;
	g_autoptr(GPtrArray) icons = NULL;

	flatpak_remote_set_disabled (xremote, FALSE);

	flatpak_remote_set_url (xremote, gs_flatpak_app_get_repo_url (app));
	flatpak_remote_set_noenumerate (xremote, FALSE);

	title = gs_app_get_name (app);
	if (title != NULL)
		flatpak_remote_set_title (xremote, title);

	/* decode GPG key if set */
	gpg_key = gs_flatpak_app_get_repo_gpgkey (app);
	if (gpg_key != NULL) {
		gsize data_len = 0;
		g_autofree guchar *data = NULL;
		g_autoptr(GBytes) bytes = NULL;
		data = g_base64_decode (gpg_key, &data_len);
		bytes = g_bytes_new (data, data_len);
		flatpak_remote_set_gpg_verify (xremote, TRUE);
		flatpak_remote_set_gpg_key (xremote, bytes);
	} else {
		flatpak_remote_set_gpg_verify (xremote, FALSE);
	}

	/* default branch */
	branch = gs_app_get_branch (app);
	if (branch != NULL)
		flatpak_remote_set_default_branch (xremote, branch);

	/* optional data */
	homepage = gs_app_get_url (app, AS_URL_KIND_HOMEPAGE);
	if (homepage != NULL)
		flatpak_remote_set_homepage (xremote, homepage);

	comment = gs_app_get_summary (app);
	if (comment != NULL)
		flatpak_remote_set_comment (xremote, comment);

	description = gs_app_get_description (app);
	if (description != NULL)
		flatpak_remote_set_description (xremote, description);

	icons = gs_app_dup_icons (app);
	for (guint i = 0; icons != NULL && i < icons->len; i++) {
		GIcon *icon = g_ptr_array_index (icons, i);

		if (GS_IS_REMOTE_ICON (icon)) {
			flatpak_remote_set_icon (xremote,
						 gs_remote_icon_get_uri (GS_REMOTE_ICON (icon)));
			break;
		}
	}

	/* With the other fields, we always want to add as much information as
	 * we can to the @xremote. With the filter, though, we want to drop it
	 * if no filter is set on the @app. Importing an updated flatpakrepo
	 * file is one of the methods for switching from (for example) filtered
	 * flathub to unfiltered flathub. So if @app doesn’t have a filter set,
	 * clear it on the @xremote (i.e. don’t check for NULL). */
	filter = gs_flatpak_app_get_repo_filter (app);
	flatpak_remote_set_filter (xremote, filter);
}

static FlatpakRemote *
gs_flatpak_create_new_remote (GsFlatpak *self,
                              GsApp *app,
                              GCancellable *cancellable,
                              GError **error)
{
	g_autoptr(FlatpakRemote) xremote = NULL;

	/* create a new remote */
	xremote = flatpak_remote_new (gs_app_get_id (app));
	gs_flatpak_update_remote_from_app (self, xremote, app);

	return g_steal_pointer (&xremote);
}

static FlatpakRemote * /* (transfer full) */
gs_flatpak_remote_by_name (GsFlatpak *self,
			   const gchar *lookup_name,
			   gboolean interactive,
			   GCancellable *cancellable,
			   GError **error)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->installed_refs_mutex);
	FlatpakRemote *res = NULL;

	if (self->remotes_by_name == NULL) {
		g_autoptr(GPtrArray) remotes = flatpak_installation_list_remotes (gs_flatpak_get_installation (self, interactive),
										  cancellable, error);
		if (remotes == NULL)
			return NULL;
		self->remotes_by_name = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
		for (guint i = 0; i < remotes->len; i++) {
			FlatpakRemote *remote = g_ptr_array_index (remotes, i);
			const gchar *name = flatpak_remote_get_name (remote);
			if (name != NULL) {
				g_hash_table_insert (self->remotes_by_name, g_strdup (name), g_object_ref (remote));
				if (res == NULL && g_strcmp0 (name, lookup_name) == 0)
					res = g_object_ref (remote);
			}
		}
	} else {
		res = g_hash_table_lookup (self->remotes_by_name, lookup_name);
		if (res != NULL)
			g_object_ref (res);
	}

	if (res == NULL && error != NULL && *error == NULL)
		g_set_error (error, FLATPAK_ERROR, FLATPAK_ERROR_REMOTE_NOT_FOUND, "Remote '%s' not found", lookup_name);

	return res;
}

/* @is_install is %TRUE if the repo is being installed, or %FALSE if it’s being
 * enabled. If it’s being enabled, no properties apart from enabled/disabled
 * should be modified. */
gboolean
gs_flatpak_add_repository_app (GsFlatpak *self,
			       GsApp *app,
			       gboolean is_install,
			       gboolean interactive,
			       GCancellable *cancellable,
			       GError **error)
{
	g_autoptr(FlatpakRemote) xremote = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	xremote = gs_flatpak_remote_by_name (self, gs_app_get_id (app), interactive, cancellable, NULL);
	if (xremote != NULL) {
		/* if the remote already exists, just enable it and update it */
		g_debug ("modifying existing remote %s", flatpak_remote_get_name (xremote));
		flatpak_remote_set_disabled (xremote, FALSE);

		if (is_install &&
		    gs_flatpak_app_get_file_kind (app) == GS_FLATPAK_APP_FILE_KIND_REPO) {
			gs_flatpak_update_remote_from_app (self, xremote, app);
		}
	} else if (!is_install) {
		g_set_error (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED, "Cannot enable flatpak remote '%s', remote not found", gs_app_get_id (app));
	} else {
		/* create a new remote */
		xremote = gs_flatpak_create_new_remote (self, app, cancellable, error);
	}

	/* install it */
	gs_app_set_state (app, GS_APP_STATE_INSTALLING);
	if (!flatpak_installation_modify_remote (installation,
						 xremote,
						 cancellable,
						 error)) {
		gs_flatpak_error_convert (error);
		g_prefix_error (error, "cannot modify remote: ");
		gs_app_set_state_recover (app);
		gs_flatpak_internal_data_changed (self);
		return FALSE;
	}

	/* Mark the internal cache as obsolete. */
	gs_flatpak_internal_data_changed (self);

	/* success */
	gs_app_set_state (app, GS_APP_STATE_INSTALLED);

	gs_plugin_repository_changed (self->plugin, app);

	return TRUE;
}

static GsApp *
get_main_app_of_related (GsFlatpak *self,
			 GsApp *related_app,
			 gboolean interactive,
			 GCancellable *cancellable,
			 GError **error)
{
	g_autoptr(FlatpakInstalledRef) ref = NULL;
	const gchar *ref_name;
	g_auto(GStrv) app_tokens = NULL;
	FlatpakRefKind ref_kind = FLATPAK_REF_KIND_RUNTIME;

	ref_name = gs_flatpak_app_get_main_app_ref_name (related_app);
	if (ref_name == NULL) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			     "%s doesn't have a main app set to it.",
			     gs_app_get_unique_id (related_app));
		return NULL;
	}

	app_tokens = g_strsplit (ref_name, "/", -1);
	if (g_strv_length (app_tokens) != 4) {
		g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			     "The main app of %s has an invalid name: %s",
			     gs_app_get_unique_id (related_app), ref_name);
		return NULL;
	}

	/* get the right ref kind for the main app */
	if (g_strcmp0 (app_tokens[0], "app") == 0)
		ref_kind = FLATPAK_REF_KIND_APP;

	/* this function only returns G_IO_ERROR_NOT_FOUND when the metadata file
	 * is missing, but if that's the case then things should have broken before
	 * this point */
	ref = flatpak_installation_get_installed_ref (gs_flatpak_get_installation (self, interactive),
						      ref_kind,
						      app_tokens[1],
						      app_tokens[2],
						      app_tokens[3],
						      cancellable,
						      error);
	if (ref == NULL)
		return NULL;

	return gs_flatpak_create_installed (self, ref, NULL, interactive, cancellable);
}

static GsApp *
get_real_app_for_update (GsFlatpak *self,
			 GsApp *app,
			 gboolean interactive,
			 GCancellable *cancellable,
			 GError **error)
{
	GsApp *main_app = NULL;
	g_autoptr(GError) error_local = NULL;

	if (gs_flatpak_app_get_ref_kind (app) == FLATPAK_REF_KIND_RUNTIME)
		main_app = get_main_app_of_related (self, app, interactive, cancellable, &error_local);

	if (main_app == NULL) {
		/* not all runtimes are extensions, and in that case we get the
		 * not-found error, so we only report other types of errors */
		if (error_local != NULL &&
		    !g_error_matches (error_local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) {
			g_propagate_error (error, g_steal_pointer (&error_local));
			gs_flatpak_error_convert (error);
			return NULL;
		}

		main_app = g_object_ref (app);
	} else {
		g_debug ("Related extension app %s of main app %s is updatable, so "
			 "setting the latter's state instead.", gs_app_get_unique_id (app),
			 gs_app_get_unique_id (main_app));
		gs_app_set_state (main_app, GS_APP_STATE_UPDATABLE_LIVE);
		/* Make sure the 'app' is not forgotten, it'll be added into the transaction later */
		gs_app_add_related (main_app, app);
	}

	return main_app;
}

/* Returns the remote ref which @xref, of @app, is updated to. */
static FlatpakRemoteRef *
gs_flatpak_fetch_remote_ref_for_update (GsFlatpak            *self,
                                        FlatpakInstallation  *installation,
                                        GsApp                *app,
                                        FlatpakInstalledRef  *xref,
                                        GCancellable         *cancellable,
                                        GError              **error)
{
	return gs_flatpak_fetch_remote_ref (self, installation,
					    gs_app_get_origin (app),
					    flatpak_ref_get_kind (FLATPAK_REF (xref)),
					    flatpak_ref_get_name (FLATPAK_REF (xref)),
					    flatpak_ref_get_arch (FLATPAK_REF (xref)),
					    flatpak_ref_get_branch (FLATPAK_REF (xref)),
					    cancellable,
					    error);
}

gboolean
gs_flatpak_add_updates (GsFlatpak *self,
			GsAppList *list,
			gboolean interactive,
			GsPluginEventCallback event_callback,
			void *event_user_data,
			GCancellable *cancellable,
			GError **error)
{
	g_autoptr(GPtrArray) xrefs = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);
	gboolean refs_dropped = FALSE;

	/* ensure valid */
	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, NULL, cancellable, error))
		return FALSE;

	/* get all the updatable apps and runtimes */
	xrefs = flatpak_installation_list_installed_refs_for_update (installation,
								     cancellable,
								     error);
	if (xrefs == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	gs_flatpak_ensure_remote_title (self, interactive, cancellable);

	/* look at each installed xref */
	for (guint i = 0; i < xrefs->len; i++) {
		FlatpakInstalledRef *xref = g_ptr_array_index (xrefs, i);
		const gchar *commit;
		const gchar *latest_commit;
		g_autoptr(GsApp) app = NULL;
		g_autoptr(GError) error_local = NULL;
		g_autoptr(GsApp) main_app = NULL;

		/* check the application has already been downloaded */
		commit = flatpak_ref_get_commit (FLATPAK_REF (xref));
		latest_commit = flatpak_installed_ref_get_latest_commit (xref);
		app = gs_flatpak_create_installed (self, xref, NULL, interactive, cancellable);
		main_app = get_real_app_for_update (self, app, interactive, cancellable, &error_local);
		if (main_app == NULL) {
			g_debug ("Couldn't get the main app for updatable app extension %s: "
				 "%s; adding the app itself to the updates list...",
				 gs_app_get_unique_id (app), error_local->message);
			g_clear_error (&error_local);
			main_app = g_object_ref (app);
		}

		/* if for some reason the app is already getting updated, then
		 * don't change its state */
		if (gs_app_get_state (main_app) != GS_APP_STATE_INSTALLING)
			gs_app_set_state (main_app, GS_APP_STATE_UPDATABLE_LIVE);

		/* set updatable state on the extension too, as it will have
		 * its state updated to installing then installed later on */
		if (gs_app_get_state (app) != GS_APP_STATE_INSTALLING)
			gs_app_set_state (app, GS_APP_STATE_UPDATABLE_LIVE);

		/* already downloaded */
		if (latest_commit && g_strcmp0 (commit, latest_commit) != 0) {
			g_debug ("%s has a downloaded update %s->%s",
				 flatpak_ref_get_name (FLATPAK_REF (xref)),
				 commit, latest_commit);
			gs_app_set_update_details_markup (main_app, NULL);
			gs_app_set_update_version (main_app, NULL);
			gs_app_set_update_urgency (main_app, AS_URGENCY_KIND_UNKNOWN);
			gs_app_set_size_download (main_app, GS_SIZE_TYPE_VALID, 0);

		/* needs download */
		} else {
			g_debug ("%s needs update",
				 flatpak_ref_get_name (FLATPAK_REF (xref)));

			/* get the current download size */
			if (gs_app_get_size_download (main_app, NULL) != GS_SIZE_TYPE_VALID) {
				g_autoptr(FlatpakRemoteRef) remote_ref = NULL;

				remote_ref = gs_flatpak_fetch_remote_ref_for_update (self, installation, app, xref,
										     cancellable, &error_local);

				/* The update was found in the current summary of
				 * the remote, so a kept ref which still has the
				 * installed commit was listed before the update was
				 * published. Look it up again, once per check. */
				if (remote_ref != NULL && !refs_dropped &&
				    g_strcmp0 (flatpak_ref_get_commit (FLATPAK_REF (remote_ref)), commit) == 0) {
					g_debug ("the kept ref of %s is older than its update",
						 flatpak_ref_get_name (FLATPAK_REF (xref)));
					refs_dropped = TRUE;
					g_clear_object (&remote_ref);
					gs_flatpak_drop_remote_refs (self);
					remote_ref = gs_flatpak_fetch_remote_ref_for_update (self, installation, app, xref,
											     cancellable, &error_local);
				}

				if (remote_ref == NULL) {
					g_warning ("failed to get download size: %s",
						   error_local->message);
					g_clear_error (&error_local);
					gs_app_set_size_download (main_app, GS_SIZE_TYPE_UNKNOWABLE, 0);
				} else {
					gs_app_set_size_download (main_app, GS_SIZE_TYPE_VALID,
								  flatpak_remote_ref_get_download_size (remote_ref));
				}
			}
		}
		gs_flatpak_set_update_permissions (self, main_app, xref, interactive, cancellable);
		gs_app_list_add (list, main_app);
	}

	/* success */
	return TRUE;
}

gboolean
gs_flatpak_refresh (GsFlatpak *self,
		    guint64 cache_age_secs,
		    gboolean interactive,
		    GsPluginEventCallback event_callback,
		    void *event_user_data,
		    GCancellable *cancellable,
		    GError **error)
{
	/* give all the repos a second chance */
	g_mutex_lock (&self->broken_remotes_mutex);
	g_hash_table_remove_all (self->broken_remotes);
	g_mutex_unlock (&self->broken_remotes_mutex);

	/* manually drop the cache in both installation instances;
	 * it's needed to have them both agree on the content. */
	if (!flatpak_installation_drop_caches (gs_flatpak_get_installation (self, FALSE),
					       cancellable,
					       error)) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	if (!flatpak_installation_drop_caches (gs_flatpak_get_installation (self, TRUE),
					       cancellable,
					       error)) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	/* drop the installed refs cache */
	g_mutex_lock (&self->installed_refs_mutex);
	gs_flatpak_drop_installed_refs_locked (self);
	g_mutex_unlock (&self->installed_refs_mutex);
	gs_flatpak_note_caches_dropped (self);

	/* update AppStream metadata; this rebuilds the silo if the metadata
	 * or the installation changed */
	if (!gs_flatpak_refresh_appstream (self, cache_age_secs, interactive, event_callback, event_user_data, cancellable, error))
		return FALSE;

	/* success */
	return TRUE;
}

static gboolean
gs_plugin_refine_item_origin_hostname (GsFlatpak *self,
				       GsApp *app,
				       gboolean interactive,
				       GCancellable *cancellable,
				       GError **error)
{
	g_autoptr(FlatpakRemote) xremote = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(GError) error_local = NULL;

	/* already set */
	if (gs_app_get_origin_hostname (app) != NULL)
		return TRUE;

	/* no origin */
	if (gs_app_get_origin (app) == NULL)
		return TRUE;

	/* get the remote  */
	xremote = gs_flatpak_remote_by_name (self, gs_app_get_origin (app), interactive, cancellable, &error_local);
	if (xremote == NULL) {
		if (g_error_matches (error_local,
				     FLATPAK_ERROR,
				     FLATPAK_ERROR_REMOTE_NOT_FOUND)) {
			/* if the user deletes the -origin remote for a locally
			 * installed flatpakref file then we should just show
			 * 'localhost' and not return an error */
			gs_app_set_origin_hostname (app, "");
			return TRUE;
		}
		g_propagate_error (error, g_steal_pointer (&error_local));
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	url = flatpak_remote_get_url (xremote);
	if (url == NULL) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_INVALID_FORMAT,
			     "no URL for remote %s",
			     flatpak_remote_get_name (xremote));
		return FALSE;
	}
	gs_app_set_origin_hostname (app, url);
	return TRUE;
}

static gboolean
gs_refine_item_metadata (GsFlatpak  *self,
                         GsApp      *app,
                         GError    **error)
{
	g_autoptr(FlatpakRef) xref = NULL;

	/* already set */
	if (gs_flatpak_app_get_ref_name (app) != NULL)
		return TRUE;

	/* not a valid type */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_REPOSITORY)
		return TRUE;

	/* AppStream sets the source to appname/arch/branch, if this isn't set
	 * we can't break out the fields */
	if (gs_app_get_default_source (app) == NULL) {
		g_autofree gchar *tmp = gs_app_to_string (app);
		g_warning ("no source set by appstream for %s: %s",
			   gs_plugin_get_name (self->plugin), tmp);
		return TRUE;
	}

	/* parse the ref */
	xref = flatpak_ref_parse (gs_app_get_default_source (app), error);
	if (xref == NULL) {
		gs_flatpak_error_convert (error);
		g_prefix_error (error, "failed to parse '%s': ",
				gs_app_get_default_source (app));
		return FALSE;
	}
	gs_flatpak_set_metadata (self, app, xref);

	/* success */
	return TRUE;
}

static gboolean
gs_plugin_refine_item_origin (GsFlatpak *self,
			      GsApp *app,
			      gboolean interactive,
			      GCancellable *cancellable,
			      GError **error)
{
	g_autofree gchar *ref_display = NULL;
	g_autoptr(GPtrArray) xremotes = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	/* already set */
	if (gs_app_get_origin (app) != NULL)
		return TRUE;

	/* not applicable */
	if (gs_app_get_state (app) == GS_APP_STATE_AVAILABLE_LOCAL)
		return TRUE;

	/* ensure metadata exists */
	if (!gs_refine_item_metadata (self, app, error))
		return FALSE;

	/* find list of remotes */
	ref_display = gs_flatpak_app_get_ref_display (app);
	g_debug ("looking for a remote for %s", ref_display);
	xremotes = flatpak_installation_list_remotes (installation,
						      cancellable, error);
	if (xremotes == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	for (guint i = 0; i < xremotes->len; i++) {
		const gchar *remote_name;
		FlatpakRemote *xremote = g_ptr_array_index (xremotes, i);
		g_autoptr(FlatpakRemoteRef) xref = NULL;
		g_autoptr(GError) error_local = NULL;

		/* not enabled */
		if (flatpak_remote_get_disabled (xremote))
			continue;

		/* sync */
		remote_name = flatpak_remote_get_name (xremote);
		g_debug ("looking at remote %s", remote_name);
		xref = gs_flatpak_fetch_remote_ref (self, installation,
						    remote_name,
						    gs_flatpak_app_get_ref_kind (app),
						    gs_flatpak_app_get_ref_name (app),
						    gs_flatpak_app_get_ref_arch (app),
						    gs_app_get_branch (app),
						    cancellable,
						    &error_local);
		if (xref != NULL) {
			g_debug ("found remote %s", remote_name);
			gs_flatpak_set_app_origin (self, app, remote_name, xremote, interactive, cancellable);
			gs_flatpak_app_set_commit (app, flatpak_ref_get_commit (FLATPAK_REF (xref)));
			gs_flatpak_set_metadata (self, app, FLATPAK_REF (xref));
			gs_plugin_refine_item_scope (self, app);
			return TRUE;
		}
		g_debug ("%s failed to find remote %s: %s",
			 ref_display, remote_name, error_local->message);
	}

	/* not found */
	g_set_error (error,
		     GS_PLUGIN_ERROR,
		     GS_PLUGIN_ERROR_NOT_SUPPORTED,
		     "%s not found in any remote",
		     ref_display);
	return FALSE;
}

static FlatpakRef *
gs_flatpak_create_fake_ref (GsApp *app, GError **error)
{
	FlatpakRef *xref;
	g_autofree gchar *id = NULL;
	id = g_strdup_printf ("%s/%s/%s/%s",
			      gs_flatpak_app_get_ref_kind_as_str (app),
			      gs_flatpak_app_get_ref_name (app),
			      gs_flatpak_app_get_ref_arch (app),
			      gs_app_get_branch (app));
	xref = flatpak_ref_parse (id, error);
	if (xref == NULL) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	return xref;
}

/* The fields which identify an installed ref of an app. Any of them may be
 * %NULL, which only matches %NULL, like with g_strcmp0(). */
typedef struct {
	const gchar *origin;
	const gchar *name;
	const gchar *arch;
	const gchar *branch;
} InstalledRefKey;

static guint
installed_ref_key_hash (gconstpointer key)
{
	const InstalledRefKey *k = key;
	const gchar *fields[] = { k->origin, k->name, k->arch, k->branch };
	guint hash = 0;

	for (gsize i = 0; i < G_N_ELEMENTS (fields); i++)
		hash = hash * 31 + (fields[i] != NULL ? g_str_hash (fields[i]) : 0);

	return hash;
}

static gboolean
installed_ref_key_equal (gconstpointer a,
			 gconstpointer b)
{
	const InstalledRefKey *ka = a;
	const InstalledRefKey *kb = b;

	return g_strcmp0 (ka->origin, kb->origin) == 0 &&
	       g_strcmp0 (ka->name, kb->name) == 0 &&
	       g_strcmp0 (ka->arch, kb->arch) == 0 &&
	       g_strcmp0 (ka->branch, kb->branch) == 0;
}

/* The keys point to strings of the refs, which the table owns. */
static GHashTable *
installed_refs_by_key_new (GPtrArray *installed_refs)
{
	GHashTable *by_key = g_hash_table_new_full (installed_ref_key_hash, installed_ref_key_equal,
						    g_free, g_object_unref);

	for (guint i = 0; i < installed_refs->len; i++) {
		FlatpakInstalledRef *ref = g_ptr_array_index (installed_refs, i);
		InstalledRefKey *key = g_new0 (InstalledRefKey, 1);

		key->origin = flatpak_installed_ref_get_origin (ref);
		key->name = flatpak_ref_get_name (FLATPAK_REF (ref));
		key->arch = flatpak_ref_get_arch (FLATPAK_REF (ref));
		key->branch = flatpak_ref_get_branch (FLATPAK_REF (ref));

		/* the first one wins, like in a linear search */
		if (g_hash_table_contains (by_key, key)) {
			g_free (key);
			continue;
		}

		g_hash_table_insert (by_key, key, g_object_ref (ref));
	}

	return by_key;
}

static gboolean
gs_flatpak_refine_app_state_internal (GsFlatpak *self,
                                      GsApp *app,
                                      gboolean interactive,
				      gboolean force_state_update,
                                      GCancellable *cancellable,
                                      GError **error)
{
	g_autoptr(FlatpakInstalledRef) ref = NULL;
	FlatpakInstalledRef *found_ref;
	g_autofree gchar *origin = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *arch = NULL;
	g_autofree gchar *branch = NULL;
	InstalledRefKey key;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	/* already found */
	if (!force_state_update &&
	    gs_app_get_state (app) != GS_APP_STATE_UNKNOWN)
		return TRUE;

	/* need broken out metadata */
	if (!gs_refine_item_metadata (self, app, error))
		return FALSE;

	/* ensure origin set */
	if (!gs_plugin_refine_item_origin (self, app, interactive, cancellable, error))
		return FALSE;

	/* find the app using the origin and the ID */
	origin = g_strdup (gs_app_get_origin (app));
	name = g_strdup (gs_flatpak_app_get_ref_name (app));
	arch = g_strdup (gs_flatpak_app_get_ref_arch (app));
	branch = g_strdup (gs_app_get_branch (app));
	key.origin = origin;
	key.name = name;
	key.arch = arch;
	key.branch = branch;

	g_mutex_lock (&self->installed_refs_mutex);

	if (self->installed_refs == NULL) {
		self->installed_refs = flatpak_installation_list_installed_refs (installation,
								 cancellable, error);

		if (self->installed_refs == NULL) {
			g_mutex_unlock (&self->installed_refs_mutex);
			gs_flatpak_error_convert (error);
			return FALSE;
		}
	}

	if (self->installed_refs_by_key == NULL)
		self->installed_refs_by_key = installed_refs_by_key_new (self->installed_refs);

	found_ref = g_hash_table_lookup (self->installed_refs_by_key, &key);
	if (found_ref != NULL)
		ref = g_object_ref (found_ref);
	g_mutex_unlock (&self->installed_refs_mutex);
	if (ref != NULL) {
		g_debug ("marking %s as installed with flatpak",
			 gs_app_get_unique_id (app));
		gs_flatpak_set_metadata_installed (self, app, ref, interactive, cancellable);
		if (force_state_update || gs_app_get_state (app) == GS_APP_STATE_UNKNOWN)
			gs_app_set_state (app, GS_APP_STATE_INSTALLED);

		/* flatpak only allows one installed app to be launchable */
		if (flatpak_installed_ref_get_is_current (ref)) {
			gs_app_remove_quirk (app, GS_APP_QUIRK_NOT_LAUNCHABLE);
		} else {
			g_debug ("%s is not current, and therefore not launchable",
				 gs_app_get_unique_id (app));
			gs_app_add_quirk (app, GS_APP_QUIRK_NOT_LAUNCHABLE);
		}
		return TRUE;
	}

	/* anything not installed just check the remote is still present */
	if ((force_state_update || gs_app_get_state (app) == GS_APP_STATE_UNKNOWN) &&
	    gs_app_get_origin (app) != NULL) {
		g_autoptr(FlatpakRemote) xremote = NULL;
		xremote = gs_flatpak_remote_by_name (self, gs_app_get_origin (app), interactive, cancellable, NULL);
		if (xremote != NULL) {
			if (flatpak_remote_get_disabled (xremote)) {
				g_debug ("%s is available with flatpak "
					 "but %s is disabled",
					 gs_app_get_unique_id (app),
					 flatpak_remote_get_name (xremote));
				gs_app_set_state (app, GS_APP_STATE_UNAVAILABLE);
			} else {
				g_debug ("marking %s as available with flatpak",
					 gs_app_get_unique_id (app));
				gs_app_set_state (app, GS_APP_STATE_AVAILABLE);
			}
		} else {
			gs_app_set_state (app, GS_APP_STATE_UNKNOWN);
			g_debug ("failed to find %s remote %s for %s",
				 self->id,
				 gs_app_get_origin (app),
				 gs_app_get_unique_id (app));
		}
	}

	/* success */
	return TRUE;
}

gboolean
gs_flatpak_refine_app_state (GsFlatpak *self,
                             GsApp *app,
                             gboolean interactive,
			     gboolean force_state_update,
			     GsPluginEventCallback event_callback,
			     void *event_user_data,
                             GCancellable *cancellable,
                             GError **error)
{
	/* ensure valid */
	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, NULL, cancellable, error))
		return FALSE;

	return gs_flatpak_refine_app_state_internal (self, app, interactive, force_state_update, cancellable, error);
}

/* Whether @app is the runtime of @split, its name, arch and branch: a
 * cached app found under the unique ID of a runtime need not be, as the
 * unique ID does not have the arch, and may have wildcards */
static gboolean
gs_flatpak_app_is_runtime (GsApp        *app,
			   gchar       **split)
{
	return g_strcmp0 (gs_flatpak_app_get_ref_name (app), split[0]) == 0 &&
	       g_strcmp0 (gs_flatpak_app_get_ref_arch (app), split[1]) == 0 &&
	       g_strcmp0 (gs_app_get_branch (app), split[2]) == 0;
}

static GsApp *
gs_flatpak_create_runtime (GsFlatpak   *self,
                           GsApp       *parent,
                           const gchar *runtime,
                           gboolean     interactive,
                           GCancellable *cancellable)
{
	g_autofree gchar *source = NULL;
	g_auto(GStrv) split = NULL;
	g_autoptr(GsApp) app_cache = NULL;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(GError) local_error = NULL;
	const gchar *origin;

	/* get the name/arch/branch */
	split = g_strsplit (runtime, "/", -1);
	if (g_strv_length (split) != 3)
		return NULL;

	/* create the complete GsApp from the single string */
	app = gs_app_new (split[0]);
	gs_flatpak_claim_app (self, app);
	source = g_strdup_printf ("runtime/%s", runtime);
	gs_app_add_source (app, source);
	gs_app_set_metadata (app, "GnomeSoftware::packagename-value",  source);
	gs_app_set_kind (app, AS_COMPONENT_KIND_RUNTIME);
	gs_app_set_branch (app, split[2]);

	origin = gs_app_get_origin (parent);
	if (origin != NULL) {
		g_autoptr(FlatpakRemoteRef) xref = NULL;

		xref = gs_flatpak_fetch_remote_ref (self, gs_flatpak_get_installation (self, interactive),
						    origin,
						    FLATPAK_REF_KIND_RUNTIME,
						    gs_app_get_id (app),
						    gs_flatpak_app_get_ref_arch (parent),
						    gs_app_get_branch (app),
						    cancellable,
						    NULL);

		/* Prefer runtime from the same origin as the parent application */
		if (xref)
			gs_app_set_origin (app, origin);
	}

	/* search in the cache */
	app_cache = gs_plugin_cache_lookup (self->plugin, gs_app_get_unique_id (app));
	if (app_cache != NULL && gs_flatpak_app_is_runtime (app_cache, split)) {
		/* since the cached runtime can have been created somewhere else
		 * (we're using a global cache), we need to make sure that a
		 * source is set */
		if (gs_app_get_default_source (app_cache) == NULL) {
			gs_app_add_source (app_cache, source);
			gs_app_set_metadata (app_cache, "GnomeSoftware::packagename-value",  source);
		}
		return g_steal_pointer (&app_cache);
	} else {
		g_clear_object (&app_cache);
	}

	/* if the app is per-user we can also use the installed system runtime */
	if (gs_app_get_scope (parent) == AS_COMPONENT_SCOPE_USER) {
		gs_app_set_scope (app, AS_COMPONENT_SCOPE_UNKNOWN);
		app_cache = gs_plugin_cache_lookup (self->plugin, gs_app_get_unique_id (app));
		if (app_cache != NULL && gs_flatpak_app_is_runtime (app_cache, split)) {
			return g_steal_pointer (&app_cache);
		} else {
			g_clear_object (&app_cache);
		}
	}

	/* set superclassed app properties */
	gs_flatpak_app_set_ref_kind (app, FLATPAK_REF_KIND_RUNTIME);
	gs_flatpak_app_set_ref_name (app, split[0]);
	gs_flatpak_app_set_ref_arch (app, split[1]);

	if (!gs_flatpak_refine_app_state_internal (self, app, interactive, FALSE, NULL, &local_error))
		g_debug ("Failed to refine state for runtime '%s': %s", gs_app_get_unique_id (app), local_error->message);

	/* save in the cache, unless another thread cached this runtime
	 * meanwhile; an app cached under the unique ID which is not this
	 * runtime was rejected above, and is replaced, as before */
	app_cache = gs_plugin_cache_add_or_lookup (self->plugin, app);
	if (app_cache == app || gs_flatpak_app_is_runtime (app_cache, split))
		return g_steal_pointer (&app_cache);
	g_clear_object (&app_cache);
	gs_plugin_cache_add (self->plugin, NULL, app);
	return g_steal_pointer (&app);
}

static gboolean
gs_flatpak_set_app_metadata (GsFlatpak *self,
			     GsApp *app,
			     const gchar *data,
			     gsize length,
			     gboolean interactive,
			     GCancellable *cancellable,
			     GError **error)
{
	gboolean secure = TRUE;
	g_autofree gchar *name = NULL;
	g_autofree gchar *runtime = NULL;
	g_autoptr(GKeyFile) kf = NULL;
	g_autoptr(GsApp) app_runtime = NULL;
	g_autoptr(GsAppPermissions) permissions = NULL;
	g_auto(GStrv) shared = NULL;
	g_auto(GStrv) sockets = NULL;
	g_auto(GStrv) filesystems = NULL;

	kf = g_key_file_new ();
	if (!g_key_file_load_from_data (kf, data, length, G_KEY_FILE_NONE, error)) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	name = g_key_file_get_string (kf, "Application", "name", error);
	if (name == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	gs_flatpak_app_set_ref_name (app, name);
	runtime = g_key_file_get_string (kf, "Application", "runtime", error);
	if (runtime == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	shared = g_key_file_get_string_list (kf, "Context", "shared", NULL, NULL);
	if (shared != NULL) {
		/* SHM isn't secure enough */
		if (g_strv_contains ((const gchar * const *) shared, "ipc"))
			secure = FALSE;
	}
	sockets = g_key_file_get_string_list (kf, "Context", "sockets", NULL, NULL);
	if (sockets != NULL) {
		/* Sockets predate portals, so any unknown socket has to be
		 * assumed to be unsafe. Many of the known sockets are also
		 * unsafe for potentially malicious apps.
		 * See https://docs.flatpak.org/en/latest/sandbox-permissions.html#standard-permissions */
		const char *known_safe_sockets[] = {
			"fallback-x11",
			"wayland",
			NULL,
		};

		for (size_t i = 0; sockets[i] != NULL; i++) {
			if (!g_strv_contains (known_safe_sockets, sockets[i])) {
				secure = FALSE;
				break;
			}
		}
	}
	filesystems = g_key_file_get_string_list (kf, "Context", "filesystems", NULL, NULL);
	if (filesystems != NULL) {
		/* secure apps should be using portals */
		if (g_strv_contains ((const gchar * const *) filesystems, "home"))
			secure = FALSE;
	}

	permissions = gs_flatpak_app_build_permissions_from_metadata (kf);
	gs_app_set_permissions (app, permissions);
	/* this is actually quite hard to achieve */
	if (secure)
		gs_app_add_kudo (app, GS_APP_KUDO_SANDBOXED_SECURE);

	/* create runtime */
	app_runtime = gs_flatpak_create_runtime (self, app, runtime, interactive, cancellable);
	if (app_runtime != NULL) {
		gs_plugin_refine_item_scope (self, app_runtime);
		gs_app_set_runtime (app, app_runtime);
	}

	/* we always get this, but it's a low bar... */
	gs_app_add_kudo (app, GS_APP_KUDO_SANDBOXED);

	return TRUE;
}

static GBytes *
gs_flatpak_fetch_remote_metadata (GsFlatpak *self,
				  GsApp *app,
				  gboolean interactive,
				  GCancellable *cancellable,
				  GError **error)
{
	g_autoptr(GBytes) data = NULL;
	g_autoptr(FlatpakRef) xref = NULL;
	g_autoptr(GError) local_error = NULL;

	/* no origin */
	if (gs_app_get_origin (app) == NULL) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_NOT_SUPPORTED,
			     "no origin set when getting metadata for %s",
			     gs_app_get_unique_id (app));
		return NULL;
	}

	/* fetch from the server */
	xref = gs_flatpak_create_fake_ref (app, error);
	if (xref == NULL)
		return NULL;
	gs_flatpak_test_delay ("GS_TEST_FLATPAK_METADATA_DELAY_MS");
	data = flatpak_installation_fetch_remote_metadata_sync (gs_flatpak_get_installation (self, interactive),
								gs_app_get_origin (app),
								xref,
								cancellable,
								&local_error);
	if (data == NULL) {
		if (g_error_matches (local_error, FLATPAK_ERROR, FLATPAK_ERROR_REF_NOT_FOUND) &&
		    !gs_plugin_get_network_available (self->plugin)) {
			local_error->code = GS_PLUGIN_ERROR_NO_NETWORK;
			local_error->domain = GS_PLUGIN_ERROR;
		} else {
			gs_flatpak_error_convert (&local_error);
		}
		g_propagate_error (error, g_steal_pointer (&local_error));
		return NULL;
	}
	return g_steal_pointer (&data);
}

static gboolean
gs_plugin_refine_item_metadata (GsFlatpak *self,
				GsApp *app,
				gboolean interactive,
				GCancellable *cancellable,
				GError **error)
{
	const gchar *str;
	gsize len = 0;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *installation_path_str = NULL;
	g_autofree gchar *install_path = NULL;
	g_autoptr(GBytes) data = NULL;
	g_autoptr(GFile) installation_path = NULL;

	/* not applicable */
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_REPOSITORY)
		return TRUE;
	if (gs_flatpak_app_get_ref_kind (app) != FLATPAK_REF_KIND_APP)
		return TRUE;

	/* already done */
	if (gs_app_has_kudo (app, GS_APP_KUDO_SANDBOXED))
		return TRUE;

	/* this is quicker than doing network IO */
	installation_path = flatpak_installation_get_path (self->installation_noninteractive);
	installation_path_str = g_file_get_path (installation_path);
	install_path = g_build_filename (installation_path_str,
					 gs_flatpak_app_get_ref_kind_as_str (app),
					 gs_flatpak_app_get_ref_name (app),
					 gs_flatpak_app_get_ref_arch (app),
					 gs_app_get_branch (app),
					 "active",
					 "metadata",
					 NULL);
	if (g_file_test (install_path, G_FILE_TEST_EXISTS)) {
		if (!g_file_get_contents (install_path, &contents, &len, error))
			return FALSE;
		str = contents;
	} else {
		data = gs_flatpak_fetch_remote_metadata (self, app, interactive,
							 cancellable,
							 error);
		if (data == NULL)
			return FALSE;
		str = g_bytes_get_data (data, &len);
	}

	/* parse key file */
	if (!gs_flatpak_set_app_metadata (self, app, str, len, interactive, cancellable, error))
		return FALSE;
	return TRUE;
}

static FlatpakInstalledRef *
gs_flatpak_get_installed_ref (GsFlatpak *self,
			      GsApp *app,
			      gboolean interactive,
			      GCancellable *cancellable,
			      GError **error)
{
	FlatpakInstalledRef *ref;
	ref = flatpak_installation_get_installed_ref (gs_flatpak_get_installation (self, interactive),
						      gs_flatpak_app_get_ref_kind (app),
						      gs_flatpak_app_get_ref_name (app),
						      gs_flatpak_app_get_ref_arch (app),
						      gs_app_get_branch (app),
						      cancellable,
						      error);
	if (ref == NULL)
		gs_flatpak_error_convert (error);
	return ref;
}

static gboolean
gs_flatpak_prune_addons_list (GsFlatpak *self,
			      GsApp *app,
			      gboolean interactive,
			      GCancellable *cancellable,
			      GError **error)
{
	g_autoptr(GsAppList) addons_list = NULL;
	g_autoptr(GPtrArray) installed_related_refs = NULL;
	g_autoptr(GPtrArray) remote_related_refs = NULL;
	g_autoptr(GPtrArray) remove_addons = NULL;
	g_autoptr(GHashTable) related_refs = NULL;
	g_autofree gchar *ref = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);
	g_autoptr(GError) error_local = NULL;

	addons_list = gs_app_dup_addons (app);
	if (addons_list == NULL || gs_app_list_length (addons_list) == 0)
		return TRUE;

	if (gs_app_get_origin (app) == NULL)
		return TRUE;

	/* return early if the addons haven't been refined */
	for (guint i = 0; i < gs_app_list_length (addons_list); i++) {
		GsApp *app_addon = gs_app_list_index (addons_list, i);

		if (gs_flatpak_app_get_ref_name (app_addon) == NULL ||
		    gs_flatpak_app_get_ref_arch (app_addon) == NULL ||
		    gs_app_get_branch (app_addon) == NULL)
			return TRUE;
	}

	/* return early if the API we need isn't available */
#if !FLATPAK_CHECK_VERSION(1,11,1)
	if (gs_app_get_state (app) == GS_APP_STATE_INSTALLED)
		return TRUE;
#endif

	ref = g_strdup_printf ("%s/%s/%s/%s",
			      gs_flatpak_app_get_ref_kind_as_str (app),
			      gs_flatpak_app_get_ref_name (app),
			      gs_flatpak_app_get_ref_arch (app),
			      gs_app_get_branch (app));

	/* Find installed related refs in case the app is installed */
	installed_related_refs = flatpak_installation_list_installed_related_refs_sync (installation,
											gs_app_get_origin (app),
											ref,
											cancellable,
											&error_local);
	if (installed_related_refs == NULL &&
	    !g_error_matches (error_local,
			      FLATPAK_ERROR,
			      FLATPAK_ERROR_NOT_INSTALLED)) {
		gs_flatpak_error_convert (&error_local);
		g_propagate_error (error, g_steal_pointer (&error_local));
		return FALSE;
	}

	g_clear_error (&error_local);

#if FLATPAK_CHECK_VERSION(1,11,1)
	/* Find remote related refs that match the installed version in case the app is installed */
	remote_related_refs = flatpak_installation_list_remote_related_refs_for_installed_sync (installation,
												gs_app_get_origin (app),
												ref,
												cancellable,
												&error_local);
	if (remote_related_refs == NULL &&
	    !g_error_matches (error_local,
			      FLATPAK_ERROR,
			      FLATPAK_ERROR_NOT_INSTALLED)) {
		gs_flatpak_error_convert (&error_local);
		g_propagate_error (error, g_steal_pointer (&error_local));
		return FALSE;
	}

	g_clear_error (&error_local);
#endif

	/* Find remote related refs in case the app is not installed */
	if (remote_related_refs == NULL) {
		remote_related_refs = flatpak_installation_list_remote_related_refs_sync (installation,
											  gs_app_get_origin (app),
											  ref,
											  cancellable,
											  &error_local);
		/* don't make the error fatal in case we're offline */
		if (error_local != NULL)
			g_debug ("failed to list remote related refs of %s: %s",
				 gs_app_get_unique_id (app), error_local->message);
	}

	g_clear_error (&error_local);

	/* format each related ref once, rather than once per addon */
	related_refs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
	for (guint j = 0; installed_related_refs && j < installed_related_refs->len; j++) {
		FlatpakRelatedRef *rel = g_ptr_array_index (installed_related_refs, j);
		g_hash_table_add (related_refs, flatpak_ref_format_ref (FLATPAK_REF (rel)));
	}
	for (guint j = 0; remote_related_refs && j < remote_related_refs->len; j++) {
		FlatpakRelatedRef *rel = g_ptr_array_index (remote_related_refs, j);
		g_hash_table_add (related_refs, flatpak_ref_format_ref (FLATPAK_REF (rel)));
	}

	remove_addons = g_ptr_array_new_full (gs_app_list_length (addons_list), g_object_unref);
	/* For each addon, if it is neither installed nor available, hide it
	 * since it may be intended for a different version of the app. We
	 * don't want to show both org.videolan.VLC.Plugin.bdj//3-19.08 and
	 * org.videolan.VLC.Plugin.bdj//3-20.08 in the UI; only one will work
	 * for the installed app
	 */
	for (guint i = 0; i < gs_app_list_length (addons_list); i++) {
		GsApp *app_addon = gs_app_list_index (addons_list, i);
		g_autofree char *addon_ref = NULL;

		addon_ref = g_strdup_printf ("%s/%s/%s/%s",
					     gs_flatpak_app_get_ref_kind_as_str (app_addon),
					     gs_flatpak_app_get_ref_name (app_addon),
					     gs_flatpak_app_get_ref_arch (app_addon),
					     gs_app_get_branch (app_addon));

		if (!g_hash_table_contains (related_refs, addon_ref))
			g_ptr_array_add (remove_addons, g_object_ref (app_addon));
	}

	for (guint i = 0; i < remove_addons->len; i++) {
		GsApp *addon = g_ptr_array_index (remove_addons, i);
		g_debug ("removing addon '%s' from app '%s', because not related to it",
			 gs_app_get_unique_id (addon), gs_app_get_unique_id (app));
		gs_app_remove_addon (app, addon);
	}

	return TRUE;
}

static guint64
gs_flatpak_get_app_directory_size (GsApp *app,
				   const gchar *subdir_name,
				   GCancellable *cancellable)
{
	g_autofree gchar *filename = NULL;
	filename = g_build_filename (g_get_home_dir (), ".var", "app", gs_app_get_id (app), subdir_name, NULL);
	return gs_utils_get_file_size (filename, NULL, NULL, cancellable);
}

static gboolean
gs_plugin_refine_item_size (GsFlatpak *self,
			    GsApp *app,
			    gboolean interactive,
			    GCancellable *cancellable,
			    GError **error)
{
	guint64 download_size = 0;
	guint64 installed_size = 0;
	GsSizeType size_type = GS_SIZE_TYPE_UNKNOWABLE;

	/* not applicable */
	if (gs_app_get_state (app) == GS_APP_STATE_AVAILABLE_LOCAL)
		return TRUE;
	if (gs_app_get_kind (app) == AS_COMPONENT_KIND_REPOSITORY)
		return TRUE;

	/* already set */
	if (gs_app_is_installed (app)) {
		/* only care about the installed size if the app is installed */
		if (gs_app_get_size_installed (app, NULL) == GS_SIZE_TYPE_VALID)
			return TRUE;
	} else {
		if (gs_app_get_size_installed (app, NULL) == GS_SIZE_TYPE_VALID &&
		    gs_app_get_size_download (app, NULL) == GS_SIZE_TYPE_VALID)
		return TRUE;
	}

	/* need runtime */
	if (!gs_plugin_refine_item_metadata (self, app, interactive, cancellable, error))
		return FALSE;

	/* calculate the platform size too if the app is not installed */
	if (gs_app_get_state (app) == GS_APP_STATE_AVAILABLE &&
	    gs_flatpak_app_get_ref_kind (app) == FLATPAK_REF_KIND_APP) {
		GsApp *app_runtime;

		/* is the app_runtime already installed? */
		app_runtime = gs_app_get_runtime (app);
		if (!gs_flatpak_refine_app_state_internal (self,
		                                           app_runtime,
		                                           interactive,
							   FALSE,
		                                           cancellable,
		                                           error))
			return FALSE;
		if (gs_app_get_state (app_runtime) == GS_APP_STATE_INSTALLED) {
			g_debug ("runtime %s is already installed, so not adding size",
				 gs_app_get_unique_id (app_runtime));
		} else {
			if (!gs_plugin_refine_item_size (self,
							 app_runtime,
							 interactive,
							 cancellable,
							 error))
				return FALSE;
		}
	}

	/* just get the size of the app */
	if (!gs_plugin_refine_item_origin (self, app, interactive,
					   cancellable, error))
		return FALSE;

	/* if the app is installed we use the ref to fetch the installed size
	 * and ignore the download size as this is faster */
	if (gs_app_is_installed (app)) {
		g_autoptr(FlatpakInstalledRef) xref = NULL;
		xref = gs_flatpak_get_installed_ref (self, app, interactive, cancellable, error);
		if (xref == NULL)
			return FALSE;
		installed_size = flatpak_installed_ref_get_installed_size (xref);
		size_type = (installed_size > 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWABLE;
	} else {
		g_autoptr(FlatpakRemoteRef) remote_ref = NULL;
		g_autoptr(GError) error_local = NULL;

		/* no origin */
		if (gs_app_get_origin (app) == NULL) {
			g_set_error (error,
				     GS_PLUGIN_ERROR,
				     GS_PLUGIN_ERROR_NOT_SUPPORTED,
				     "no origin set for %s",
				     gs_app_get_unique_id (app));
			return FALSE;
		}

		/* the remote ref has the sizes, and it is likely looked up
		 * already, which is faster than flatpak_installation_fetch_remote_size_sync() */
		remote_ref = gs_flatpak_fetch_remote_ref (self,
							  gs_flatpak_get_installation (self, interactive),
							  gs_app_get_origin (app),
							  gs_flatpak_app_get_ref_kind (app),
							  gs_flatpak_app_get_ref_name (app),
							  gs_flatpak_app_get_ref_arch (app),
							  gs_app_get_branch (app),
							  cancellable,
							  &error_local);
		if (remote_ref == NULL) {
			/* This can happen when the remote is filtered */
			g_debug ("libflatpak failed to return application size: %s", error_local->message);
			g_clear_error (&error_local);
		} else {
			download_size = flatpak_remote_ref_get_download_size (remote_ref);
			installed_size = flatpak_remote_ref_get_installed_size (remote_ref);
			size_type = GS_SIZE_TYPE_VALID;
		}
	}

	gs_app_set_size_installed (app, size_type, installed_size);
	gs_app_set_size_download (app, size_type, download_size);

	return TRUE;
}

static void
gs_flatpak_refine_appstream_release (XbNode *component, GsApp *app)
{
	GsAppState state = gs_app_get_state (app);
	const gchar *version;

	/* the version is not used in any other state, so do not query for it;
	 * a new app is refined before its state is known */
	if (state != GS_APP_STATE_INSTALLED &&
	    state != GS_APP_STATE_AVAILABLE &&
	    state != GS_APP_STATE_AVAILABLE_LOCAL &&
	    state != GS_APP_STATE_UPDATABLE &&
	    state != GS_APP_STATE_UPDATABLE_LIVE)
		return;

	/* get first release */
	version = xb_node_query_attr (component, "releases/release", "version", NULL);
	if (version == NULL)
		return;
	if (state == GS_APP_STATE_UPDATABLE || state == GS_APP_STATE_UPDATABLE_LIVE)
		gs_app_set_update_version (app, version);
	else
		gs_app_set_version (app, version);
}

/* This function is like gs_flatpak_refine_appstream(), but takes gzip
 * compressed appstream data as a GBytes and assumes they are already uniquely
 * tied to the app (and therefore app ID alone can be used to find the right
 * component).
 */
static gboolean
gs_flatpak_refine_appstream_from_bytes (GsFlatpak *self,
					GsApp *app,
					const char *origin, /* (nullable) */
					FlatpakInstalledRef *installed_ref, /* (nullable) */
					GBytes *appstream_gz,
					GsPluginRefineRequireFlags require_flags,
					gboolean interactive,
					const gchar *silo_filename,
					GHashTable *silo_installed_by_desktopid,
					GCancellable *cancellable,
					GError **error)
{
	g_autofree gchar *xpath = NULL;
	g_autoptr(XbBuilder) builder = NULL;
	g_autoptr(XbBuilderSource) source = xb_builder_source_new ();
	g_autoptr(XbNode) component_node = NULL;
	g_autoptr(XbNode) n = NULL;
	g_autoptr(XbSilo) silo = NULL;
	g_autoptr(XbBuilderFixup) bundle_fixup = NULL;
	g_autoptr(GBytes) appstream = NULL;
	g_autoptr(GInputStream) stream_data = NULL;
	g_autoptr(GInputStream) stream_gz = NULL;
	g_autoptr(GZlibDecompressor) decompressor = NULL;
	g_autoptr(GMainContext) old_thread_default = NULL;

	/* FIXME: https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1422 */
	old_thread_default = g_main_context_ref_thread_default ();
	if (old_thread_default == g_main_context_default ())
		g_clear_pointer (&old_thread_default, g_main_context_unref);
	if (old_thread_default != NULL)
		g_main_context_pop_thread_default (old_thread_default);
	builder = xb_builder_new ();
	if (old_thread_default != NULL)
		g_main_context_push_thread_default (old_thread_default);
	g_clear_pointer (&old_thread_default, g_main_context_unref);

	gs_appstream_add_current_locales (builder);

	/* decompress data */
	decompressor = g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP);
	stream_gz = g_memory_input_stream_new_from_bytes (appstream_gz);
	if (stream_gz == NULL) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_INVALID_FORMAT,
			     "unable to decompress appstream data");
		return FALSE;
	}
	stream_data = g_converter_input_stream_new (stream_gz,
						    G_CONVERTER (decompressor));

	appstream = g_input_stream_read_bytes (stream_data,
					       0x100000, /* 1Mb */
					       cancellable,
					       error);
	if (appstream == NULL) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}

	/* build silo */
	if (!xb_builder_source_load_bytes (source, appstream,
					   XB_BUILDER_SOURCE_FLAG_NONE,
					   error))
		return FALSE;

	/* Appdata from flatpak_installed_ref_load_appdata() may be missing the
	 * <bundle> tag but for this function we know it's the right component.
	 */
	bundle_fixup = xb_builder_fixup_new ("AddBundle",
				       gs_flatpak_add_bundle_tag_cb,
				       gs_flatpak_app_get_ref_display (app), g_free);
	xb_builder_fixup_set_max_depth (bundle_fixup, 2);
	xb_builder_source_add_fixup (source, bundle_fixup);

	fixup_flatpak_appstream_xml (source, origin);

	/* add metadata */
	if (installed_ref != NULL) {
		g_autoptr(XbBuilderNode) info = NULL;
		g_autofree char *icon_prefix = NULL;

		info = xb_builder_node_insert (NULL, "info", NULL);
		xb_builder_node_insert_text (info, "scope", as_component_scope_to_string (self->scope), NULL);
		icon_prefix = g_build_filename (flatpak_installed_ref_get_deploy_dir (installed_ref),
						"files", "share", "app-info", "icons", "flatpak", NULL);
		xb_builder_node_insert_text (info, "icon-prefix", icon_prefix, NULL);
		xb_builder_source_set_info (source, info);
	}

	xb_builder_import_source (builder, source);

	/* FIXME: https://gitlab.gnome.org/GNOME/gnome-software/-/issues/1422 */
	old_thread_default = g_main_context_ref_thread_default ();
	if (old_thread_default == g_main_context_default ())
		g_clear_pointer (&old_thread_default, g_main_context_unref);
	if (old_thread_default != NULL)
		g_main_context_pop_thread_default (old_thread_default);

	silo = xb_builder_compile (builder,
				   XB_BUILDER_COMPILE_FLAG_SINGLE_LANG,
				   cancellable,
				   error);

	if (old_thread_default != NULL)
		g_main_context_push_thread_default (old_thread_default);

	if (silo == NULL)
		return FALSE;
	if (g_getenv ("GS_XMLB_VERBOSE") != NULL) {
		g_autofree gchar *xml = NULL;
		xml = xb_silo_export (silo,
				      XB_NODE_EXPORT_FLAG_FORMAT_INDENT |
				      XB_NODE_EXPORT_FLAG_FORMAT_MULTILINE,
				      NULL);
		g_debug ("showing AppStream data: %s", xml);
	}

	/* check for sanity */
	n = xb_silo_query_first (silo, "components/component", NULL);
	if (n == NULL) {
		g_set_error_literal (error,
				     GS_PLUGIN_ERROR,
				     GS_PLUGIN_ERROR_NOT_SUPPORTED,
				     "no apps found in AppStream data");
		return FALSE;
	}

	/* find app */
	xpath = g_strdup_printf ("components/component/id[text()='%s']/..",
				 gs_flatpak_app_get_ref_name (app));
	component_node = xb_silo_query_first (silo, xpath, NULL);
	if (component_node == NULL) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_INVALID_FORMAT,
			     "application %s not found",
			     gs_flatpak_app_get_ref_name (app));
		return FALSE;
	}

	/* copy details from AppStream to app */
	if (!gs_appstream_refine_app (self->plugin, app, silo, component_node, require_flags, silo_installed_by_desktopid,
				      silo_filename ? silo_filename : "", self->scope, error))
		return FALSE;

	if (gs_app_get_origin (app))
		gs_flatpak_set_app_origin (self, app, gs_app_get_origin (app), NULL, interactive, cancellable);

	/* use the default release as the version number */
	gs_flatpak_refine_appstream_release (component_node, app);

	/* save the silo so it can be used for searches */
	{
		g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&self->app_silos_mutex);
		g_hash_table_replace (self->app_silos,
				      gs_flatpak_app_get_ref_display (app),
				      g_steal_pointer (&silo));
	}

	return TRUE;
}

static XbNode *
get_renamed_component (GsFlatpak *self,
		       GsApp *app,
		       XbSilo *silo,
		       gboolean interactive,
		       GCancellable *cancellable,
		       GError **error)
{
	const gchar *origin = gs_app_get_origin (app);
	const gchar *renamed_to;
	g_autoptr(XbQuery) query = NULL;
	g_auto(XbQueryContext) context = XB_QUERY_CONTEXT_INIT ();
	g_autoptr(FlatpakRemoteRef) remote_ref = NULL;
	g_autoptr(XbNode) component = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	remote_ref = gs_flatpak_fetch_remote_ref (self, installation,
						  origin,
						  gs_flatpak_app_get_ref_kind (app),
						  gs_flatpak_app_get_ref_name (app),
						  gs_flatpak_app_get_ref_arch (app),
						  gs_app_get_branch (app),
						  cancellable, error);
	if (remote_ref == NULL)
		return NULL;

	renamed_to = flatpak_remote_ref_get_eol_rebase (remote_ref);
	if (renamed_to == NULL)
		return NULL;

#if LIBXMLB_CHECK_VERSION(0, 3, 27)
	query = xb_silo_lookup_query_full (silo, "components[@origin=?]/component/bundle[@type='flatpak'][text()=?]/..", error);
	if (query == NULL)
		return NULL;
#else
	query = xb_silo_lookup_query (silo, "components[@origin=?]/component/bundle[@type='flatpak'][text()=?]/..");
#endif

	xb_value_bindings_bind_str (xb_query_context_get_bindings (&context), 0, origin, NULL);
	xb_value_bindings_bind_str (xb_query_context_get_bindings (&context), 1, renamed_to, NULL);
	component = xb_silo_query_first_with_context (silo, query, &context, NULL);

	/* Get the previous name so it can be displayed in the UI */
	if (component != NULL) {
		g_autoptr(FlatpakInstalledRef) installed_ref = NULL;
		const gchar *installed_name = NULL;

		installed_ref = flatpak_installation_get_installed_ref (installation,
									gs_flatpak_app_get_ref_kind (app),
									gs_flatpak_app_get_ref_name (app),
									gs_flatpak_app_get_ref_arch (app),
									gs_app_get_branch (app),
									cancellable, error);
		if (installed_ref != NULL)
			installed_name = flatpak_installed_ref_get_appdata_name (installed_ref);
		if (installed_name != NULL)
			gs_app_set_renamed_from (app, installed_name);
	}

	return g_steal_pointer (&component);
}

/* Returns %TRUE if @error exists and is set to G_IO_ERROR_CANCELLED */
static inline gboolean
propagate_cancelled_error (GError **dest,
                           GError **error)
{
	g_assert (error != NULL);

	if (*error && g_error_matches (*error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_propagate_error (dest, g_steal_pointer (error));
		return TRUE;
	}

	return FALSE;
}

/* The components of a silo by ID, and by origin and flatpak bundle. Querying
 * the silo for the component of an app looks at every component, and this is
 * done for every app which is refined. Only wildcards are looked up by ID, so
 * the two tables are built separately, when they are first needed.
 *
 * The IDs are strings owned by the silo, which owns the tables. The nodes do
 * not hold a reference on the silo, so they must not outlive the tables. */
static GHashTable *  /* (element-type utf8 GPtrArray<XbNode>) */
components_by_id_new (XbSilo *silo)
{
	GHashTable *by_id = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify) g_ptr_array_unref);
	g_autoptr(GPtrArray) ids = NULL;
	g_autoptr(GError) error_local = NULL;

	ids = xb_silo_query (silo, "components/component/id", 0, &error_local);
	if (ids == NULL && !g_error_matches (error_local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
		g_warning ("Failed to query component IDs: %s", error_local->message);

	for (guint i = 0; ids != NULL && i < ids->len; i++) {
		XbNode *node = g_ptr_array_index (ids, i);
		const gchar *id = xb_node_get_text (node);
		GPtrArray *comps;

		if (id == NULL)
			continue;

		comps = g_hash_table_lookup (by_id, id);
		if (comps == NULL) {
			comps = g_ptr_array_new_with_free_func (g_object_unref);
			g_hash_table_insert (by_id, (gpointer) id, comps);
		}
		g_ptr_array_add (comps, xb_node_get_parent (node));
	}

	return by_id;
}

static GHashTable *  /* (element-type utf8 XbNode) */
components_by_bundle_new (XbSilo *silo)
{
	GHashTable *by_bundle = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
	g_autoptr(GPtrArray) bundles = NULL;

	bundles = xb_silo_query (silo, "/components/component/bundle[@type='flatpak']", 0, NULL);
	for (guint i = 0; bundles != NULL && i < bundles->len; i++) {
		XbNode *bundle_node = g_ptr_array_index (bundles, i);
		g_autoptr(XbNode) component_node = xb_node_get_parent (bundle_node);
		g_autoptr(XbNode) components_node = xb_node_get_parent (component_node);
		const gchar *origin = xb_node_get_attr (components_node, "origin");
		const gchar *bundle = xb_node_get_text (bundle_node);
		g_autofree gchar *key = NULL;

		if (origin == NULL || bundle == NULL)
			continue;

		/* the first one wins, like with xb_silo_query_first() */
		key = g_strconcat (origin, "\n", bundle, NULL);
		if (!g_hash_table_contains (by_bundle, key))
			g_hash_table_insert (by_bundle, g_steal_pointer (&key), g_steal_pointer (&component_node));
	}

	return by_bundle;
}

/* Returns the table for @silo, which stays valid as long as @silo. */
static GHashTable *
gs_flatpak_get_components_by_id (XbSilo *silo)
{
	return gs_appstream_silo_get_data (silo, "gs-flatpak-components-by-id",
					   (GsAppstreamSiloDataFunc) components_by_id_new,
					   (GDestroyNotify) g_hash_table_unref);
}

/* Returns the table for @silo, keyed by "origin\nbundle", which stays valid as
 * long as @silo. */
static GHashTable *
gs_flatpak_get_components_by_bundle (XbSilo *silo)
{
	return gs_appstream_silo_get_data (silo, "gs-flatpak-components-by-bundle",
					   (GsAppstreamSiloDataFunc) components_by_bundle_new,
					   (GDestroyNotify) g_hash_table_unref);
}

/* Finds the component of @app in @silo. Returns %NULL if there is none, or if
 * the operation was cancelled, in which case @error is set. */
static XbNode *
gs_flatpak_find_component (GsFlatpak     *self,
                           GsApp         *app,
                           XbSilo        *silo,
                           gboolean       interactive,
                           GCancellable  *cancellable,
                           GError       **error)
{
	const gchar *origin = gs_app_get_origin (app);
	const gchar *source = gs_app_get_default_source (app);
	g_autofree gchar *key = NULL;
	g_autoptr(XbNode) component = NULL;

	if (origin == NULL || source == NULL)
		return NULL;

	/* find using source and origin */
	key = g_strconcat (origin, "\n", source, NULL);
	component = g_hash_table_lookup (gs_flatpak_get_components_by_bundle (silo), key);
	if (component != NULL)
		g_object_ref (component);

	/* Ensure the gs_flatpak_app_get_ref_*() metadata are set */
	gs_refine_item_metadata (self, app, NULL);

	/* If the app was renamed, use the appstream data from the new name;
	 * usually it will not exist under the old name */
	if (component == NULL && gs_flatpak_app_get_ref_kind (app) == FLATPAK_REF_KIND_APP) {
		g_autoptr(GError) renamed_component_error = NULL;

		component = get_renamed_component (self, app, silo,
						   interactive,
						   cancellable,
						   &renamed_component_error);

		if (propagate_cancelled_error (error, &renamed_component_error))
			return NULL;
	}

	return g_steal_pointer (&component);
}

static gpointer
silo_serial_new (XbSilo *silo)
{
	static gint last_serial = 0;
	guint *serial = g_new (guint, 1);

	*serial = (guint) g_atomic_int_add (&last_serial, 1) + 1;
	return serial;
}

/* A serial number of @silo, unique in the process, so a record of it does not
 * need to hold a reference on it, and cannot match a later silo which happens
 * to be allocated at the same address. */
static guint
gs_flatpak_get_silo_serial (XbSilo *silo)
{
	return *(guint *) gs_appstream_silo_get_data (silo, "gs-flatpak-silo-serial",
						      (GsAppstreamSiloDataFunc) silo_serial_new,
						      g_free);
}

/* What the AppStream data of an app was read for last: from which silo, and
 * for which require flags. Listing a category resolves its wildcards again
 * each time, mostly to apps in the plugin cache, and reading their components
 * again would only set what is set already. */
typedef struct {
	guint silo_serial;
	GsPluginRefineRequireFlags require_flags;
} AppstreamRefined;

/* Protects the #AppstreamRefined of all apps, which several threads refine */
static GMutex appstream_refined_mutex;

static GQuark
appstream_refined_quark (void)
{
	return g_quark_from_static_string ("gs-flatpak-appstream-refined");
}

static void
gs_flatpak_mark_appstream_refined (GsApp                      *app,
                                   XbSilo                     *silo,
                                   GsPluginRefineRequireFlags  require_flags)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new (&appstream_refined_mutex);
	guint silo_serial = gs_flatpak_get_silo_serial (silo);
	AppstreamRefined *refined = g_object_get_qdata (G_OBJECT (app), appstream_refined_quark ());

	if (refined != NULL && refined->silo_serial == silo_serial) {
		refined->require_flags |= require_flags;
		return;
	}

	refined = g_new0 (AppstreamRefined, 1);
	refined->silo_serial = silo_serial;
	refined->require_flags = require_flags;
	g_object_set_qdata_full (G_OBJECT (app), appstream_refined_quark (), refined, g_free);
}

/* Whether the AppStream data of @app was read from @silo for @require_flags
 * already. The update details depend on the state, and the addons are apps of
 * their own, so a refine asking for them always reads the component again, as
 * does the refine of a details page. */
static gboolean
gs_flatpak_is_appstream_refined (GsApp                      *app,
                                 XbSilo                     *silo,
                                 GsPluginRefineRequireFlags  require_flags)
{
	g_autoptr(GMutexLocker) locker = NULL;
	AppstreamRefined *refined;

	if ((require_flags & (GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPDATE_DETAILS |
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS)) != 0)
		return FALSE;

	locker = g_mutex_locker_new (&appstream_refined_mutex);
	refined = g_object_get_qdata (G_OBJECT (app), appstream_refined_quark ());

	return (refined != NULL &&
		refined->silo_serial == gs_flatpak_get_silo_serial (silo) &&
		(require_flags & ~refined->require_flags) == 0);
}

static gboolean
gs_flatpak_refine_appstream (GsFlatpak *self,
			     GsApp *app,
			     XbSilo *silo,
			     const gchar *silo_filename,
			     GHashTable *silo_installed_by_desktopid,
			     GsPluginRefineRequireFlags require_flags,
			     gboolean interactive,
			     XbNode **out_component,
			     GCancellable *cancellable,
			     GError **error)
{
	g_autoptr(GError) error_local = NULL;
	g_autoptr(XbNode) component = NULL;

	if (out_component != NULL)
		*out_component = NULL;

	if (gs_app_get_origin (app) == NULL || gs_app_get_default_source (app) == NULL)
		return TRUE;

	component = gs_flatpak_find_component (self, app, silo, interactive, cancellable, &error_local);
	if (propagate_cancelled_error (error, &error_local))
		return FALSE;

	if (component == NULL) {
		g_autoptr(FlatpakInstalledRef) installed_ref = NULL;
		g_autoptr(GBytes) appstream_gz = NULL;

		/* For apps installed from .flatpak bundles there may not be any remote
		 * appstream data in @silo for it, so use the appstream data from
		 * within the app.
		 */
		installed_ref = flatpak_installation_get_installed_ref (gs_flatpak_get_installation (self, interactive),
									gs_flatpak_app_get_ref_kind (app),
									gs_flatpak_app_get_ref_name (app),
									gs_flatpak_app_get_ref_arch (app),
									gs_app_get_branch (app),
									cancellable,
									&error_local);

		if (installed_ref == NULL)
			return !propagate_cancelled_error (error, &error_local); /* the app may not be installed */

		appstream_gz = flatpak_installed_ref_load_appdata (installed_ref,
								   cancellable,
								   &error_local);
		if (appstream_gz == NULL)
			return !propagate_cancelled_error (error, &error_local);

		g_debug ("using installed appdata for %s", gs_flatpak_app_get_ref_name (app));
		return gs_flatpak_refine_appstream_from_bytes (self,
				                               app,
							       flatpak_installed_ref_get_origin (installed_ref),
							       installed_ref,
							       appstream_gz,
							       require_flags,
							       interactive,
							       silo_filename, silo_installed_by_desktopid,
							       cancellable, error);
	}

	if (!gs_appstream_refine_app (self->plugin, app, silo, component, require_flags, silo_installed_by_desktopid,
				      silo_filename ? silo_filename : "", self->scope, error))
		return FALSE;

	gs_flatpak_mark_appstream_refined (app, silo, require_flags);

	/* use the default release as the version number */
	gs_flatpak_refine_appstream_release (component, app);

	if (out_component != NULL)
		*out_component = g_steal_pointer (&component);

	return TRUE;
}

/* @refined_component is the component in @silo which the AppStream data of
 * @app was read from for @require_flags already, if any, so it is not read
 * again. */
static gboolean
gs_flatpak_refine_app_internal (GsFlatpak *self,
                                GsApp *app,
                                GsPluginRefineRequireFlags require_flags,
                                gboolean interactive,
				gboolean force_state_update,
                                XbSilo *silo,
				const gchar *silo_filename,
				GHashTable *silo_installed_by_desktopid,
				XbNode *refined_component,
                                GCancellable *cancellable,
                                GError **error)
{
	GsAppState old_state = gs_app_get_state (app);
	g_autoptr(XbNode) component = NULL;
	g_autoptr(GError) local_error = NULL;

	/* not us */
	if (gs_app_get_bundle_kind (app) != AS_BUNDLE_KIND_FLATPAK)
		return TRUE;

	/* always do AppStream properties, unless they are done already */
	if (refined_component != NULL) {
		component = g_object_ref (refined_component);
		gs_flatpak_refine_appstream_release (component, app);
	} else if (!gs_flatpak_refine_appstream (self, app, silo, silo_filename, silo_installed_by_desktopid,
						 require_flags, interactive,
						 &component, cancellable, error)) {
		return FALSE;
	}

	/* AppStream sets the source to appname/arch/branch */
	if (!gs_refine_item_metadata (self, app, error)) {
		g_prefix_error (error, "failed to get metadata: ");
		return FALSE;
	}

	/* check the installed state */
	if (!gs_flatpak_refine_app_state_internal (self, app, interactive, force_state_update, cancellable, error)) {
		g_prefix_error (error, "failed to get state: ");
		return FALSE;
	}

	/* hide any addons that aren't for this app */
	if (!gs_flatpak_prune_addons_list (self, app, interactive, cancellable, &local_error)) {
		g_warning ("failed to prune addons: %s", local_error->message);
		g_clear_error (&local_error);
	}

	/* scope is fast, do unconditionally */
	if (gs_app_get_state (app) != GS_APP_STATE_AVAILABLE_LOCAL)
		gs_plugin_refine_item_scope (self, app);

	/* if the state was changed, perhaps set the version from the release */
	if (old_state != gs_app_get_state (app)) {
		/* Only the version and the update details depend on the state,
		 * so avoid refining everything again if possible */
		if (component != NULL &&
		    !((require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_UPDATE_DETAILS) != 0 &&
		      gs_app_is_updatable (app))) {
			gs_flatpak_refine_appstream_release (component, app);
		} else if (!gs_flatpak_refine_appstream (self, app, silo, silo_filename, silo_installed_by_desktopid,
							 require_flags, interactive,
							 NULL, cancellable, error)) {
			return FALSE;
		}
	}

	/* version fallback */
	if (require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION) {
		if (gs_app_get_version (app) == NULL) {
			const gchar *branch;
			branch = gs_app_get_branch (app);
			gs_app_set_version (app, branch);
		}
	}

	/* EOL data, which we can only get from a FlatpakRemoteRef (or a
	 * FlatpakInstalledRef, but that’s easy and always happens in create_installed()) */
	if ((require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION) &&
	    gs_app_get_metadata_item (app, "GnomeSoftware::EolReason") == NULL) {
		g_autoptr(FlatpakRemoteRef) remote_ref = NULL;
		FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

		remote_ref = gs_flatpak_fetch_remote_ref (self, installation,
							  gs_app_get_origin (app),
							  gs_flatpak_app_get_ref_kind (app),
							  gs_flatpak_app_get_ref_name (app),
							  gs_flatpak_app_get_ref_arch (app),
							  gs_app_get_branch (app),
							  cancellable, error);
		if (remote_ref == NULL)
			return FALSE;

		if (flatpak_remote_ref_get_eol (remote_ref) != NULL)
			gs_app_set_metadata (app, "GnomeSoftware::EolReason", flatpak_remote_ref_get_eol (remote_ref));
	}

	/* size */
	if (require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE) {
		g_autoptr(GError) error_local = NULL;
		if (!gs_plugin_refine_item_size (self, app, interactive,
						 cancellable, &error_local)) {
			if (g_error_matches (error_local, GS_PLUGIN_ERROR,
					     GS_PLUGIN_ERROR_NO_NETWORK)) {
				g_debug ("failed to get size while "
					 "refining app %s: %s",
					 gs_app_get_unique_id (app),
					 error_local->message);
			} else {
				g_prefix_error (&error_local, "failed to get size: ");
				g_propagate_error (error, g_steal_pointer (&error_local));
				return FALSE;
			}
		}
	}

	if ((require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE_DATA) != 0 &&
	    gs_app_is_installed (app) &&
	    gs_app_get_kind (app) != AS_COMPONENT_KIND_RUNTIME) {
		if (gs_app_get_size_cache_data (app, NULL) != GS_SIZE_TYPE_VALID)
			gs_app_set_size_cache_data (app, GS_SIZE_TYPE_VALID,
						    gs_flatpak_get_app_directory_size (app, "cache", cancellable));
		if (gs_app_get_size_user_data (app, NULL) != GS_SIZE_TYPE_VALID)
			gs_app_set_size_user_data (app, GS_SIZE_TYPE_VALID,
						   gs_flatpak_get_app_directory_size (app, "config", cancellable) +
						   gs_flatpak_get_app_directory_size (app, "data", cancellable));

		if (g_cancellable_is_cancelled (cancellable)) {
			gs_app_set_size_cache_data (app, GS_SIZE_TYPE_UNKNOWABLE, 0);
			gs_app_set_size_user_data (app, GS_SIZE_TYPE_UNKNOWABLE, 0);
		}
	}

	/* origin-hostname */
	if (require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN_HOSTNAME) {
		if (!gs_plugin_refine_item_origin_hostname (self, app, interactive,
							    cancellable,
							    error)) {
			g_prefix_error (error, "failed to get origin-hostname: ");
			return FALSE;
		}
	}

	/* permissions */
	if (require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME ||
	    require_flags & GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS) {
		g_autoptr(GError) error_local = NULL;
		if (!gs_plugin_refine_item_metadata (self, app, interactive,
						     cancellable, &error_local)) {
			if (!gs_plugin_get_network_available (self->plugin) &&
			    g_error_matches (error_local, GS_PLUGIN_ERROR,
					     GS_PLUGIN_ERROR_NO_NETWORK)) {
				g_debug ("failed to get permissions while "
					 "refining app %s: %s",
					 gs_app_get_unique_id (app),
					 error_local->message);
			} else {
				g_prefix_error (&error_local, "failed to read permissions from app '%s' metadata: ", gs_app_get_unique_id (app));
				g_propagate_error (error, g_steal_pointer (&error_local));
				return FALSE;
			}
		}
	}

	if (gs_app_get_origin (app))
		gs_flatpak_set_app_origin (self, app, gs_app_get_origin (app), NULL, interactive, cancellable);

	return TRUE;
}

void
gs_flatpak_refine_addons (GsFlatpak *self,
			  GsApp *parent_app,
			  GsPluginRefineRequireFlags require_flags,
			  GsAppState state,
			  gboolean interactive,
			  GsPluginEventCallback event_callback,
			  void *event_user_data,
			  GCancellable *cancellable)
{
	XbSilo *silo = NULL;
	const gchar *silo_filename = NULL;
	GHashTable *silo_installed_by_desktopid = NULL;
	g_autoptr(GsSiloHandle) silo_handle = NULL;
	g_autoptr(GsAppList) addons = NULL;
	g_autoptr(GString) errors = NULL;
	guint ii, sz;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, NULL))
		return;

	silo = gs_silo_wrapper_get_silo (silo_handle);
	silo_filename = gs_silo_wrapper_get_filename (silo_handle);
	silo_installed_by_desktopid = gs_silo_wrapper_get_installed_by_desktopid (silo_handle);

	addons = gs_app_dup_addons (parent_app);
	sz = addons ? gs_app_list_length (addons) : 0;

	for (ii = 0; ii < sz; ii++) {
		GsApp *addon = gs_app_list_index (addons, ii);
		g_autoptr(GError) local_error = NULL;

		if (state != gs_app_get_state (addon))
			continue;

		if (!gs_flatpak_refine_app_internal (self, addon, require_flags, interactive, TRUE, silo, silo_filename,
						     silo_installed_by_desktopid, NULL, cancellable, &local_error)) {
			if (errors)
				g_string_append_c (errors, '\n');
			else
				errors = g_string_new (NULL);
			g_string_append_printf (errors, _("Failed to refine addon ‘%s’: %s"),
				gs_app_get_name (addon), local_error->message);
		}
	}

	if (errors) {
		g_autoptr(GsPluginEvent) event = NULL;
		g_autoptr(GError) error_local = g_error_new_literal (GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED,
			errors->str);

		event = gs_plugin_event_new ("error", error_local,
					     "app", parent_app,
					     NULL);
		if (interactive)
			gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);
		if (event_callback != NULL)
			event_callback (self->plugin, event, event_user_data);
	}
}

gboolean
gs_flatpak_refine_app (GsFlatpak *self,
		       GsApp *app,
		       GsPluginRefineRequireFlags require_flags,
		       gboolean interactive,
		       gboolean force_state_update,
		       GsPluginEventCallback event_callback,
		       void *event_user_data,
		       GCancellable *cancellable,
		       GError **error)
{
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	/* ensure valid */
	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	return gs_flatpak_refine_app_internal (self, app, require_flags, interactive, force_state_update,
					       gs_silo_wrapper_get_silo (silo_handle),
					       gs_silo_wrapper_get_filename (silo_handle),
					       gs_silo_wrapper_get_installed_by_desktopid (silo_handle),
					       NULL, cancellable, error);
}

gboolean
gs_flatpak_refine_wildcards (GsFlatpak *self,
			     GPtrArray *wildcard_apps,
			     GsAppList *list,
			     GsPluginRefineRequireFlags require_flags,
			     gboolean interactive,
			     GCancellable *cancellable,
			     GError **error)
{
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GsSiloHandle) silo_handle = NULL;
	GHashTable *by_id;
	XbSilo *silo;
	GHashTable *silo_installed_by_desktopid = NULL;
	const gchar *silo_filename = NULL;

	GS_PROFILER_BEGIN_SCOPED (FlatpakRefineWildcard, "Flatpak (refine wildcard)", NULL);

	silo_handle = gs_flatpak_acquire_silo_wrapper (self, interactive, cancellable, error);
	if (silo_handle == NULL)
		return FALSE;

	silo = gs_silo_wrapper_get_silo (silo_handle);
	silo_filename = gs_silo_wrapper_get_filename (silo_handle);
	silo_installed_by_desktopid = gs_silo_wrapper_get_installed_by_desktopid (silo_handle);

	GS_PROFILER_BEGIN_SCOPED (FlatpakRefineWildcardQuerySilo, "Flatpak (query silo)", NULL);

	by_id = gs_flatpak_get_components_by_id (silo);
	if (g_hash_table_size (by_id) == 0)
		return TRUE;

	GS_PROFILER_END_SCOPED (FlatpakRefineWildcardQuerySilo);

	gs_flatpak_ensure_remote_title (self, interactive, cancellable);

	for (guint j = 0; j < wildcard_apps->len; j++) {
		GsApp *app = g_ptr_array_index (wildcard_apps, j);
		GPtrArray *components = NULL;
		const gchar *id;

		/* not enough info to find */
		id = gs_app_get_id (app);
		if (id == NULL)
			continue;

		components = g_hash_table_lookup (by_id, id);
		if (components == NULL)
			continue;

		GS_PROFILER_BEGIN_SCOPED (FlatpakRefineWildcardGenerateApps, "Flatpak (create app)", NULL);
		for (guint i = 0; i < components->len; i++) {
			XbNode *component = g_ptr_array_index (components, i);
			g_autoptr(GsApp) new = NULL;
			gboolean created = FALSE;
			gboolean refined;

			/* An app from the plugin cache is returned as it is,
			 * while a new app is refined for @require_flags from
			 * @component already. */
			GS_PROFILER_BEGIN_SCOPED (FlatpakRefineWildcardCreateAppstreamApp, "Flatpak (create Appstream app)", NULL);
			new = gs_appstream_create_app_full (self->plugin, silo, component, silo_filename ? silo_filename : "",
							    self->scope, require_flags, silo_installed_by_desktopid,
							    &created, error);
			GS_PROFILER_END_SCOPED (FlatpakRefineWildcardCreateAppstreamApp);

			if (new == NULL)
				return FALSE;

			if (created)
				gs_flatpak_mark_appstream_refined (new, silo, require_flags);
			refined = gs_flatpak_is_appstream_refined (new, silo, require_flags);

			gs_flatpak_claim_app (self, new);

			/* The appstream plugin did not find the component in the plugin's cache,
			   thus read the required info from the 'bundle' element. */
			if (gs_flatpak_app_get_ref_name (new) == NULL ||
			    gs_flatpak_app_get_ref_arch (new) == NULL) {
				const gchar *xref_str = NULL;
				g_autoptr(XbNode) child = NULL;
				g_autoptr(XbNode) next = NULL;

				/* the only source of an app from a flatpak
				 * bundle is the bundle */
				if (gs_app_get_bundle_kind (new) == AS_BUNDLE_KIND_FLATPAK &&
				    gs_app_get_sources (new)->len == 1)
					xref_str = gs_app_get_default_source (new);

				for (child = (xref_str == NULL) ? xb_node_get_child (component) : NULL;
				     child != NULL && xref_str == NULL;
				     g_object_unref (child), child = g_steal_pointer (&next)) {
					next = xb_node_get_next (child);
					if (g_strcmp0 (xb_node_get_element (child), "bundle") == 0 &&
					    g_strcmp0 (xb_node_get_attr (child, "type"), "flatpak") == 0) {
						xref_str = xb_node_get_text (child);
						break;
					}
				}
				if (xref_str != NULL) {
					g_autoptr(FlatpakRef) xref = NULL;

					/* parse the ref */
					xref = flatpak_ref_parse (xref_str, &error_local);
					if (xref != NULL)
						gs_flatpak_set_metadata (self, new, xref);
					else
						g_debug ("Failed to parse ref ‘%s’ for wildcard ‘%s’: %s",
							 xref_str, id, error_local->message);
					g_clear_error (&error_local);
				}
			}

			if (gs_flatpak_app_get_ref_name (new) == NULL ||
			    gs_flatpak_app_get_ref_arch (new) == NULL) {
				g_debug ("Failed to get ref info for '%s' from wildcard '%s', skipping it...", gs_app_get_id (new), id);
			} else {
				GS_PROFILER_BEGIN_SCOPED (FlatpakRefineWildcardRefineNewApp, "Flatpak (refine new app)", NULL);
				if (!gs_flatpak_refine_app_internal (self, new, require_flags, interactive, FALSE,
								     silo, silo_filename, silo_installed_by_desktopid,
								     refined ? component : NULL,
								     cancellable, error))
					return FALSE;
				GS_PROFILER_END_SCOPED (FlatpakRefineWildcardRefineNewApp);

				GS_PROFILER_BEGIN_SCOPED (FlatpakRefineWildcardSubsumeMetadata, "Flatpak (subsume metadata)", NULL);
				gs_app_subsume_metadata (new, app);
				GS_PROFILER_END_SCOPED (FlatpakRefineWildcardSubsumeMetadata);

				gs_app_list_add (list, new);
			}
		}
		GS_PROFILER_END_SCOPED (FlatpakRefineWildcardGenerateApps);
	}

	GS_PROFILER_END_SCOPED (FlatpakRefineWildcard);

	/* success */
	return TRUE;
}

gboolean
gs_flatpak_launch (GsFlatpak *self,
		   GsApp *app,
		   gboolean interactive,
		   GCancellable *cancellable,
		   GError **error)
{
	/* libflatpak would start the app in a sandbox within the sandbox of
	 * gnome-software, which fails; let flatpak of the host start it */
	if (gs_utils_is_sandboxed ()) {
		FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);
		const gchar *id = flatpak_installation_get_id (installation);
		g_autofree gchar *where = NULL;
		g_autofree gchar *branch = g_strdup_printf ("--branch=%s", gs_app_get_branch (app));
		g_autofree gchar *arch = g_strdup_printf ("--arch=%s", gs_flatpak_app_get_ref_arch (app));
		const gchar *argv[7];

		/* an installation opened by its path, as the system one is
		 * in the sandbox, has no ID */
		if (flatpak_installation_get_is_user (installation))
			where = g_strdup ("--user");
		else if (id == NULL || g_strcmp0 (id, "default") == 0)
			where = g_strdup ("--system");
		else
			where = g_strdup_printf ("--installation=%s", id);

		argv[0] = "flatpak";
		argv[1] = "run";
		argv[2] = where;
		argv[3] = branch;
		argv[4] = arch;
		argv[5] = gs_flatpak_app_get_ref_name (app);
		argv[6] = NULL;

		return gs_utils_spawn_on_host (argv, NULL, error);
	}

	/* launch the app */
	if (!flatpak_installation_launch (gs_flatpak_get_installation (self, interactive),
					  gs_flatpak_app_get_ref_name (app),
					  gs_flatpak_app_get_ref_arch (app),
					  gs_app_get_branch (app),
					  NULL,
					  cancellable,
					  error)) {
		gs_flatpak_error_convert (error);
		return FALSE;
	}
	return TRUE;
}

gboolean
gs_flatpak_remove_repository_app (GsFlatpak     *self,
                                  GsApp         *app,
                                  gboolean       is_remove,
                                  gboolean       interactive,
                                  GCancellable  *cancellable,
                                  GError       **error)
{
	g_autoptr(FlatpakRemote) xremote = NULL;
	gboolean success;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	/* find the remote */
	xremote = gs_flatpak_remote_by_name (self, gs_app_get_id (app), interactive, cancellable, error);
	if (xremote == NULL) {
		gs_flatpak_error_convert (error);
		g_prefix_error (error,
				"flatpak source %s not found: ",
				gs_app_get_id (app));
		return FALSE;
	}

	/* remove */
	gs_app_set_state (app, GS_APP_STATE_REMOVING);
	if (is_remove) {
		success = flatpak_installation_remove_remote (installation, gs_app_get_id (app), cancellable, error);
	} else {
		gboolean was_disabled = flatpak_remote_get_disabled (xremote);
		flatpak_remote_set_disabled (xremote, TRUE);
		success = flatpak_installation_modify_remote (installation, xremote, cancellable, error);
		if (!success)
			flatpak_remote_set_disabled (xremote, was_disabled);
	}

	if (!success) {
		gs_flatpak_error_convert (error);
		gs_app_set_state_recover (app);
		return FALSE;
	}

	/* invalidate cache */
	gs_flatpak_invalidate_silo (self);

	gs_app_set_state (app, is_remove ? GS_APP_STATE_UNAVAILABLE : GS_APP_STATE_AVAILABLE);

	gs_plugin_repository_changed (self->plugin, app);

	return TRUE;
}

GsApp *
gs_flatpak_file_to_app_bundle (GsFlatpak *self,
			       GFile *file,
			       gboolean unrefined,
			       gboolean interactive,
			       GCancellable *cancellable,
			       GError **error)
{
	g_autoptr(GBytes) appstream_gz = NULL;
	g_autoptr(GBytes) icon_data64 = NULL, icon_data128 = NULL;
	g_autoptr(GBytes) metadata = NULL;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(FlatpakBundleRef) xref_bundle = NULL;

	/* load bundle */
	xref_bundle = flatpak_bundle_ref_new (file, error);
	if (xref_bundle == NULL) {
		gs_flatpak_error_convert (error);
		g_prefix_error (error, "error loading bundle: ");
		return NULL;
	}

	/* load metadata */
	app = gs_flatpak_create_app (self, NULL, FLATPAK_REF (xref_bundle), NULL, interactive, FALSE, cancellable);
	if (unrefined)
		return g_steal_pointer (&app);

	gs_flatpak_app_set_file_kind (app, GS_FLATPAK_APP_FILE_KIND_BUNDLE);
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE_LOCAL);
	gs_app_set_size_installed (app, GS_SIZE_TYPE_VALID, flatpak_bundle_ref_get_installed_size (xref_bundle));
	gs_flatpak_set_metadata (self, app, FLATPAK_REF (xref_bundle));
	metadata = flatpak_bundle_ref_get_metadata (xref_bundle);
	if (!gs_flatpak_set_app_metadata (self, app,
					  g_bytes_get_data (metadata, NULL),
					  g_bytes_get_size (metadata),
					  interactive,
					  cancellable,
					  error))
		return NULL;

	/* load AppStream */
	appstream_gz = flatpak_bundle_ref_get_appstream (xref_bundle);
	if (appstream_gz != NULL) {
		g_autoptr(GsSiloHandle) silo_handle = NULL;
		const gchar *silo_filename;
		GHashTable *silo_installed_by_desktopid;

		silo_handle = gs_flatpak_acquire_silo_wrapper (self, interactive, cancellable, error);
		if (silo_handle == NULL)
			return NULL;

		silo_filename  = gs_silo_wrapper_get_filename (silo_handle);
		silo_installed_by_desktopid = gs_silo_wrapper_get_installed_by_desktopid (silo_handle);

		if (!gs_flatpak_refine_appstream_from_bytes (self, app, NULL, NULL,
							     appstream_gz,
							     GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID,
							     interactive,
							     silo_filename, silo_installed_by_desktopid,
							     cancellable, error))
			return NULL;
	} else {
		g_warning ("no appstream metadata in file");
		gs_app_set_name (app, GS_APP_QUALITY_LOWEST,
				 gs_flatpak_app_get_ref_name (app));
		gs_app_set_summary (app, GS_APP_QUALITY_LOWEST,
				    "A flatpak application");
		gs_app_set_description (app, GS_APP_QUALITY_LOWEST, "");
	}

	/* Load icons. Currently flatpak only supports exactly 64px or 128px
	 * icons in bundles. */
	icon_data64 = flatpak_bundle_ref_get_icon (xref_bundle, 64);
	if (icon_data64 != NULL) {
		g_autoptr(GIcon) icon = g_bytes_icon_new (icon_data64);
		gs_icon_set_width (icon, 64);
		gs_icon_set_height (icon, 64);
		gs_app_add_icon (app, icon);
	}

	icon_data128 = flatpak_bundle_ref_get_icon (xref_bundle, 128);
	if (icon_data128 != NULL) {
		g_autoptr(GIcon) icon = g_bytes_icon_new (icon_data128);
		gs_icon_set_width (icon, 128);
		gs_icon_set_height (icon, 128);
		gs_app_add_icon (app, icon);
	}

	/* Fallback */
	if (icon_data64 == NULL && icon_data128 == NULL) {
		g_autoptr(GIcon) icon = g_themed_icon_new ("system-component-application");
		gs_app_add_icon (app, icon);
	}

	/* not quite true: this just means we can update this specific app */
	if (flatpak_bundle_ref_get_origin (xref_bundle))
		gs_app_add_quirk (app, GS_APP_QUIRK_LOCAL_HAS_REPOSITORY);

	/* success */
	return g_steal_pointer (&app);
}

static gboolean
_txn_abort_on_ready (FlatpakTransaction *transaction)
{
	return FALSE;
}

static gboolean
_txn_add_new_remote (FlatpakTransaction *transaction,
		     FlatpakTransactionRemoteReason reason,
		     const char *from_id,
		     const char *remote_name,
		     const char *url)
{
	return TRUE;
}

static int
_txn_choose_remote_for_ref (FlatpakTransaction *transaction,
			    const char *for_ref,
			    const char *runtime_ref,
			    const char * const *remotes)
{
	/* This transaction is just for displaying the app not installing it so
	 * this choice shouldn't matter */
	return 0;
}

GsApp *
gs_flatpak_file_to_app_ref (GsFlatpak *self,
			    GFile *file,
			    gboolean unrefined,
			    gboolean interactive,
			    GsPluginEventCallback event_callback,
			    void *event_user_data,
			    GCancellable *cancellable,
			    GError **error)
{
	GsApp *runtime;
	const gchar *remote_name = NULL;
	gboolean is_runtime, success;
	gsize len = 0;
	GList *txn_ops;
#if !FLATPAK_CHECK_VERSION(1,13,1)
	guint64 app_installed_size = 0, app_download_size = 0;
#endif
	g_autofree gchar *contents = NULL;
	g_autoptr(FlatpakTransaction) transaction = NULL;
	g_autoptr(FlatpakRef) parsed_ref = NULL;
	g_autoptr(FlatpakRemoteRef) remote_ref = NULL;
	g_autoptr(FlatpakRemote) xremote = NULL;
	g_autoptr(GBytes) ref_file_data = NULL;
	g_autoptr(GError) error_local = NULL;
	g_autoptr(GKeyFile) kf = NULL;
	g_autoptr(GsApp) app = NULL;
	g_autoptr(XbBuilder) builder = xb_builder_new ();
	g_autoptr(XbSilo) silo = NULL;
	g_autoptr(GsSiloHandle) silo_handle = NULL;
	g_autofree gchar *origin_url = NULL;
	g_autofree gchar *ref_comment = NULL;
	g_autofree gchar *ref_description = NULL;
	g_autofree gchar *ref_homepage = NULL;
	g_autofree gchar *ref_icon = NULL;
	g_autofree gchar *ref_title = NULL;
	g_autofree gchar *ref_name = NULL;
	g_autofree gchar *ref_branch = NULL;
	FlatpakInstallation *installation = gs_flatpak_get_installation (self, interactive);

	gs_appstream_add_current_locales (builder);

	/* get file data */
	if (!g_file_load_contents (file,
				   cancellable,
				   &contents,
				   &len,
				   NULL,
				   error)) {
		gs_utils_error_convert_gio (error);
		return NULL;
	}

	/* load the file */
	kf = g_key_file_new ();
	if (!g_key_file_load_from_data (kf, contents, len, G_KEY_FILE_NONE, error)) {
		gs_utils_error_convert_gio (error);
		return NULL;
	}

	/* check version */
	if (g_key_file_has_key (kf, "Flatpak Ref", "Version", NULL)) {
		guint64 ver = g_key_file_get_uint64 (kf, "Flatpak Ref", "Version", NULL);
		if (ver != 1) {
			g_set_error (error,
				     GS_PLUGIN_ERROR,
				     GS_PLUGIN_ERROR_NOT_SUPPORTED,
				     "unsupported version %" G_GUINT64_FORMAT, ver);
			return NULL;
		}
	}

	/* get name, branch, kind */
	ref_name = g_key_file_get_string (kf, "Flatpak Ref", "Name", error);
	if (ref_name == NULL) {
		gs_utils_error_convert_gio (error);
		return NULL;
	}
	if (g_key_file_has_key (kf, "Flatpak Ref", "Branch", NULL)) {
		ref_branch = g_key_file_get_string (kf, "Flatpak Ref", "Branch", error);
		if (ref_branch == NULL) {
			gs_utils_error_convert_gio (error);
			return NULL;
		}
	} else {
		ref_branch = g_strdup ("master");
	}
	if (g_key_file_has_key (kf, "Flatpak Ref", "IsRuntime", NULL)) {
		is_runtime = g_key_file_get_boolean (kf, "Flatpak Ref", "IsRuntime", error);
		if (error != NULL && *error != NULL) {
			gs_utils_error_convert_gio (error);
			return NULL;
		}
	} else {
		is_runtime = FALSE;
	}

	if (unrefined) {
		/* Note: we don't support non-default arch here but it's not a
		 * regression since we never have for a flatpakref
		 */
		g_autofree char *app_ref = g_strdup_printf ("%s/%s/%s/%s",
				                            is_runtime ? "runtime" : "app",
							    ref_name,
							    flatpak_get_default_arch (),
							    ref_branch);
		parsed_ref = flatpak_ref_parse (app_ref, error);
		if (parsed_ref == NULL) {
			gs_flatpak_error_convert (error);
			return NULL;
		}

		/* early return */
		app = gs_flatpak_create_app (self, NULL, parsed_ref, NULL, interactive, FALSE, cancellable);
		return g_steal_pointer (&app);
	}

	/* Add the remote (to the temporary installation) but abort the
	 * transaction before it installs the app
	 */
	transaction = flatpak_transaction_new_for_installation (installation, cancellable, error);
	if (transaction == NULL) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	flatpak_transaction_set_no_interaction (transaction, TRUE);
	g_signal_connect (transaction, "ready-pre-auth", G_CALLBACK (_txn_abort_on_ready), NULL);
	g_signal_connect (transaction, "add-new-remote", G_CALLBACK (_txn_add_new_remote), NULL);
	g_signal_connect (transaction, "choose-remote-for-ref", G_CALLBACK (_txn_choose_remote_for_ref), NULL);
	ref_file_data = g_bytes_new (contents, len);
	if (!flatpak_transaction_add_install_flatpakref (transaction, ref_file_data, error)) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	success = flatpak_transaction_run (transaction, cancellable, &error_local);
	g_assert (!success); /* aborted in _txn_abort_on_ready */

	/* We don't check for FLATPAK_ERROR_ALREADY_INSTALLED here because it's
	 * a temporary installation
	 */
	if (!g_error_matches (error_local, FLATPAK_ERROR, FLATPAK_ERROR_ABORTED)) {
		g_propagate_error (error, g_steal_pointer (&error_local));
		gs_flatpak_error_convert (error);
		return NULL;
	}

	g_clear_error (&error_local);

	/* find the operation for the flatpakref */
	txn_ops = flatpak_transaction_get_operations (transaction);
	for (GList *l = txn_ops; l != NULL; l = l->next) {
		FlatpakTransactionOperation *op = l->data;
		const char *op_ref = flatpak_transaction_operation_get_ref (op);
		parsed_ref = flatpak_ref_parse (op_ref, error);
		if (parsed_ref == NULL) {
			gs_flatpak_error_convert (error);
			return NULL;
		}
		if (g_strcmp0 (flatpak_ref_get_name (parsed_ref), ref_name) != 0) {
			g_clear_object (&parsed_ref);
		} else {
			remote_name = flatpak_transaction_operation_get_remote (op);
			g_debug ("auto-created remote name: %s", remote_name);
#if !FLATPAK_CHECK_VERSION(1,13,1)
			app_download_size = flatpak_transaction_operation_get_download_size (op);
			app_installed_size = flatpak_transaction_operation_get_installed_size (op);
#endif
			break;
		}
	}
	g_assert (parsed_ref != NULL);
	g_assert (remote_name != NULL);
	g_list_free_full (g_steal_pointer (&txn_ops), g_object_unref);

#if FLATPAK_CHECK_VERSION(1,13,1)
	/* fetch remote ref */
	g_assert (remote_name != NULL);
	remote_ref = gs_flatpak_fetch_remote_ref (self, installation,
						  remote_name,
						  flatpak_ref_get_kind (parsed_ref),
						  flatpak_ref_get_name (parsed_ref),
						  flatpak_ref_get_arch (parsed_ref),
						  flatpak_ref_get_branch (parsed_ref),
						  cancellable,
						  error);
	if (remote_ref == NULL) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	app = gs_flatpak_create_app (self, remote_name, FLATPAK_REF (remote_ref), NULL, interactive, FALSE, cancellable);
#else
	app = gs_flatpak_create_app (self, remote_name, parsed_ref, NULL, interactive, FALSE, cancellable);
	gs_app_set_size_download (app, (app_download_size != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, app_download_size);
	gs_app_set_size_installed (app, (app_installed_size != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, app_installed_size);
#endif

	gs_app_add_quirk (app, GS_APP_QUIRK_LOCAL_HAS_REPOSITORY);
	gs_flatpak_app_set_file_kind (app, GS_FLATPAK_APP_FILE_KIND_REF);
	gs_app_set_state (app, GS_APP_STATE_AVAILABLE);

	runtime = gs_app_get_runtime (app);
	if (runtime != NULL) {
		g_autofree char *runtime_ref = gs_flatpak_app_get_ref_display (runtime);
		if (gs_app_get_state (runtime) == GS_APP_STATE_UNKNOWN) {
			g_autofree gchar *uri = NULL;
			/* the new runtime is available from the RuntimeRepo */
			uri = g_key_file_get_string (kf, "Flatpak Ref", "RuntimeRepo", NULL);
			gs_flatpak_app_set_runtime_url (runtime, uri);
		}

		/* find the operation for the runtime to set its size data. Since this
		 * is all happening on a tmp installation, it won't be available later
		 * during the refine step
		 */
		txn_ops = flatpak_transaction_get_operations (transaction);
		for (GList *l = txn_ops; l != NULL; l = l->next) {
			FlatpakTransactionOperation *op = l->data;
			const char *op_ref = flatpak_transaction_operation_get_ref (op);
			if (g_strcmp0 (runtime_ref, op_ref) == 0) {
				guint64 installed_size = 0, download_size = 0;
				download_size = flatpak_transaction_operation_get_download_size (op);
				gs_app_set_size_download (runtime, (download_size != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, download_size);
				installed_size = flatpak_transaction_operation_get_installed_size (op);
				gs_app_set_size_installed (runtime, (installed_size != 0) ? GS_SIZE_TYPE_VALID : GS_SIZE_TYPE_UNKNOWN, installed_size);
				break;
			}
		}
		g_list_free_full (g_steal_pointer (&txn_ops), g_object_unref);
	}

	/* use the data from the flatpakref file as a fallback */
	ref_title = g_key_file_get_string (kf, "Flatpak Ref", "Title", NULL);
	if (ref_title != NULL)
		gs_app_set_name (app, GS_APP_QUALITY_NORMAL, ref_title);
	ref_comment = g_key_file_get_string (kf, "Flatpak Ref", "Comment", NULL);
	if (ref_comment != NULL)
		gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, ref_comment);
	ref_description = g_key_file_get_string (kf, "Flatpak Ref", "Description", NULL);
	if (ref_description != NULL)
		gs_app_set_description (app, GS_APP_QUALITY_NORMAL, ref_description);
	ref_homepage = g_key_file_get_string (kf, "Flatpak Ref", "Homepage", NULL);
	if (ref_homepage != NULL)
		gs_app_set_url (app, AS_URL_KIND_HOMEPAGE, ref_homepage);
	ref_icon = g_key_file_get_string (kf, "Flatpak Ref", "Icon", NULL);
	if (ref_icon != NULL &&
	    (g_str_has_prefix (ref_icon, "http:") ||
	     g_str_has_prefix (ref_icon, "https:"))) {
		/* Unfortunately the .flatpakref file doesn’t specify the icon
		 * size or scale out of band. */
		g_autoptr(GIcon) icon = gs_remote_icon_new (ref_icon);
		gs_app_add_icon (app, icon);
	}

	/* set the origin data */
	xremote = gs_flatpak_remote_by_name (self, remote_name, interactive, cancellable, error);
	if (xremote == NULL) {
		gs_flatpak_error_convert (error);
		return NULL;
	}
	origin_url = flatpak_remote_get_url (xremote);
	if (origin_url == NULL) {
		g_set_error (error,
			     GS_PLUGIN_ERROR,
			     GS_PLUGIN_ERROR_INVALID_FORMAT,
			     "no URL for remote %s",
			     flatpak_remote_get_name (xremote));
		return NULL;
	}
	gs_app_set_origin_hostname (app, origin_url);

	/* get the new appstream data (nonfatal for failure) */
	if (!gs_flatpak_refresh_appstream_remote (self, remote_name, interactive,
						  cancellable, &error_local)) {
		g_autoptr(GsPluginEvent) event = NULL;

		gs_flatpak_error_convert (&error_local);

		event = gs_plugin_event_new ("app", app,
					     "error", error_local,
					     NULL);
		if (interactive)
			gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
		gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);
		if (event_callback != NULL)
			event_callback (self->plugin, event, event_user_data);
		g_clear_error (&error_local);
	}

	/* get this now, as it's not going to be available at install time */
	if (!gs_plugin_refine_item_metadata (self, app, interactive, cancellable, error))
		return NULL;

	/* parse it */
	if (!gs_flatpak_add_apps_from_xremote (self, builder, xremote, interactive, cancellable, error))
		return NULL;

	/* build silo */
	/* No need to change the thread-default main context because the silo
	 * doesn’t live beyond this function */
	silo = xb_builder_compile (builder,
				   XB_BUILDER_COMPILE_FLAG_SINGLE_LANG,
				   cancellable,
				   error);
	if (silo == NULL)
		return NULL;
	if (g_getenv ("GS_XMLB_VERBOSE") != NULL) {
		g_autofree gchar *xml = NULL;
		xml = xb_silo_export (silo,
				      XB_NODE_EXPORT_FLAG_FORMAT_INDENT |
				      XB_NODE_EXPORT_FLAG_FORMAT_MULTILINE,
				      NULL);
		g_debug ("showing AppStream data: %s", xml);
	}

	silo_handle = gs_flatpak_acquire_silo_wrapper (self, interactive, cancellable, error);
	if (silo_handle == NULL)
		return NULL;

	/* get extra AppStream data if available */
	if (!gs_flatpak_refine_appstream (self, app, silo,
					  gs_silo_wrapper_get_filename (silo_handle),
					  gs_silo_wrapper_get_installed_by_desktopid (silo_handle),
					  GS_PLUGIN_REFINE_REQUIRE_FLAGS_MASK,
					  interactive,
					  NULL,
					  cancellable,
					  error))
		return NULL;

	/* success */
	return g_steal_pointer (&app);
}

gboolean
gs_flatpak_search (GsFlatpak *self,
		   const gchar * const *values,
		   GsAppList *list,
		   gboolean interactive,
		   GsPluginEventCallback event_callback,
		   void *event_user_data,
		   GCancellable *cancellable,
		   GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GMutexLocker) app_silo_locker = NULL;
	g_autoptr(GPtrArray) silos_to_remove = g_ptr_array_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;
	GHashTableIter iter;
	gpointer key, value;

	/* a failed rescan drops the cached data, so do not let a search
	 * which was cancelled before it started get that far */
	if (g_cancellable_set_error_if_cancelled (cancellable, error))
		return FALSE;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_search (self->plugin, gs_silo_wrapper_get_silo (silo_handle), values, list_tmp, cancellable, error))
		return FALSE;

	gs_flatpak_ensure_remote_title (self, interactive, cancellable);

	gs_flatpak_claim_app_list (self, list_tmp, interactive);
	gs_app_list_add_list (list, list_tmp);

	/* Also search silos from installed apps which were missing in self->silo_wrapper */
	app_silo_locker = g_mutex_locker_new (&self->app_silos_mutex);
	g_hash_table_iter_init (&iter, self->app_silos);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		g_autoptr(XbSilo) app_silo = g_object_ref (value);
		g_autoptr(GsAppList) app_list_tmp = gs_app_list_new ();
		const char *app_ref = (char *)key;
		g_autoptr(FlatpakInstalledRef) installed_ref = NULL;
		g_auto(GStrv) split = NULL;
		FlatpakRefKind kind;

		/* Ignore any silos of apps that have since been removed.
		 * FIXME: can we use self->installed_refs here? */
		split = g_strsplit (app_ref, "/", -1);
		g_assert (g_strv_length (split) == 4);
		if (g_strcmp0 (split[0], "app") == 0)
			kind = FLATPAK_REF_KIND_APP;
		else
			kind = FLATPAK_REF_KIND_RUNTIME;
		installed_ref = flatpak_installation_get_installed_ref (gs_flatpak_get_installation (self, interactive),
									kind,
									split[1],
									split[2],
									split[3],
									NULL, NULL);
		if (installed_ref == NULL) {
			g_ptr_array_add (silos_to_remove, (gpointer) app_ref);
			continue;
		}

		if (!gs_appstream_search (self->plugin, app_silo, values, app_list_tmp,
					  cancellable, error))
			return FALSE;

		gs_flatpak_claim_app_list (self, app_list_tmp, interactive);
		gs_app_list_add_list (list, app_list_tmp);
	}

	for (guint i = 0; i < silos_to_remove->len; i++) {
		const char *app_ref = g_ptr_array_index (silos_to_remove, i);
		g_hash_table_remove (self->app_silos, app_ref);
	}

	return TRUE;
}

gboolean
gs_flatpak_search_developer_apps (GsFlatpak *self,
				  const gchar * const *values,
				  GsAppList *list,
				  gboolean interactive,
				  GsPluginEventCallback event_callback,
				  void *event_user_data,
				  GCancellable *cancellable,
				  GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GMutexLocker) app_silo_locker = NULL;
	g_autoptr(GPtrArray) silos_to_remove = g_ptr_array_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;
	GHashTableIter iter;
	gpointer key, value;

	/* a failed rescan drops the cached data, so do not let a search
	 * which was cancelled before it started get that far */
	if (g_cancellable_set_error_if_cancelled (cancellable, error))
		return FALSE;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_search_developer_apps (self->plugin, gs_silo_wrapper_get_silo (silo_handle), values, list_tmp, cancellable, error))
		return FALSE;

	gs_flatpak_ensure_remote_title (self, interactive, cancellable);

	gs_flatpak_claim_app_list (self, list_tmp, interactive);
	gs_app_list_add_list (list, list_tmp);

	/* Also search silos from installed apps which were missing in self->silo_wrapper */
	app_silo_locker = g_mutex_locker_new (&self->app_silos_mutex);
	g_hash_table_iter_init (&iter, self->app_silos);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		g_autoptr(XbSilo) app_silo = g_object_ref (value);
		g_autoptr(GsAppList) app_list_tmp = gs_app_list_new ();
		const char *app_ref = (char *)key;
		g_autoptr(FlatpakInstalledRef) installed_ref = NULL;
		g_auto(GStrv) split = NULL;
		FlatpakRefKind kind;

		/* Ignore any silos of apps that have since been removed.
		 * FIXME: can we use self->installed_refs here? */
		split = g_strsplit (app_ref, "/", -1);
		g_assert (g_strv_length (split) == 4);
		if (g_strcmp0 (split[0], "app") == 0)
			kind = FLATPAK_REF_KIND_APP;
		else
			kind = FLATPAK_REF_KIND_RUNTIME;
		installed_ref = flatpak_installation_get_installed_ref (gs_flatpak_get_installation (self, interactive),
									kind,
									split[1],
									split[2],
									split[3],
									NULL, NULL);
		if (installed_ref == NULL) {
			g_ptr_array_add (silos_to_remove, (gpointer) app_ref);
			continue;
		}

		if (!gs_appstream_search_developer_apps (self->plugin, app_silo, values, app_list_tmp,
							 cancellable, error))
			return FALSE;

		gs_flatpak_claim_app_list (self, app_list_tmp, interactive);
		gs_app_list_add_list (list, app_list_tmp);
	}

	for (guint i = 0; i < silos_to_remove->len; i++) {
		const char *app_ref = g_ptr_array_index (silos_to_remove, i);
		g_hash_table_remove (self->app_silos, app_ref);
	}

	return TRUE;
}

gboolean
gs_flatpak_add_category_apps (GsFlatpak *self,
			      GsCategory *category,
			      GsAppList *list,
			      gboolean interactive,
			      GsPluginEventCallback event_callback,
			      void *event_user_data,
			      GCancellable *cancellable,
			      GError **error)
{
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	return gs_appstream_add_category_apps (self->plugin, gs_silo_wrapper_get_silo (silo_handle), category, list, cancellable, error);
}

gboolean
gs_flatpak_refine_category_sizes (GsFlatpak              *self,
                                  GPtrArray              *list,
                                  gboolean                interactive,
                                  GsPluginEventCallback   event_callback,
                                  void                   *event_user_data,
                                  GCancellable           *cancellable,
                                  GError                **error)
{
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	return gs_appstream_refine_category_sizes (gs_silo_wrapper_get_silo (silo_handle), list, cancellable, error);
}

gboolean
gs_flatpak_add_popular (GsFlatpak *self,
			GsAppList *list,
			gboolean interactive,
			GsPluginEventCallback event_callback,
			void *event_user_data,
			GCancellable *cancellable,
			GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_add_popular (gs_silo_wrapper_get_silo (silo_handle), list_tmp, cancellable, error))
		return FALSE;

	gs_app_list_add_list (list, list_tmp);

	return TRUE;
}

gboolean
gs_flatpak_add_featured (GsFlatpak *self,
			 GsAppList *list,
			 gboolean interactive,
			 GsPluginEventCallback event_callback,
			 void *event_user_data,
			 GCancellable *cancellable,
			 GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_add_featured (gs_silo_wrapper_get_silo (silo_handle), list_tmp, cancellable, error))
		return FALSE;

	gs_app_list_add_list (list, list_tmp);

	return TRUE;
}

gboolean
gs_flatpak_add_deployment_featured (GsFlatpak *self,
				    GsAppList *list,
				    gboolean interactive,
				    GsPluginEventCallback event_callback,
				    void *event_user_data,
				    const gchar *const *deployments,
				    GCancellable *cancellable,
				    GError **error)
{
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	return gs_appstream_add_deployment_featured (gs_silo_wrapper_get_silo (silo_handle), deployments, list, cancellable, error);
}

gboolean
gs_flatpak_add_alternates (GsFlatpak *self,
			   GsApp *app,
			   GsAppList *list,
			   gboolean interactive,
			   GsPluginEventCallback event_callback,
			   void *event_user_data,
			   GCancellable *cancellable,
			   GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_add_alternates (gs_silo_wrapper_get_silo (silo_handle), app, list_tmp, cancellable, error))
		return FALSE;

	gs_app_list_add_list (list, list_tmp);

	return TRUE;
}

gboolean
gs_flatpak_add_recent (GsFlatpak *self,
		       GsAppList *list,
		       guint64 age,
		       gboolean interactive,
		       GsPluginEventCallback event_callback,
		       void *event_user_data,
		       GCancellable *cancellable,
		       GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_add_recent (self->plugin, gs_silo_wrapper_get_silo (silo_handle), list_tmp, age, cancellable, error))
		return FALSE;

	gs_flatpak_claim_app_list (self, list_tmp, interactive);
	gs_app_list_add_list (list, list_tmp);

	return TRUE;
}

gboolean
gs_flatpak_url_to_app (GsFlatpak *self,
		       GsAppList *list,
		       const gchar *url,
		       gboolean interactive,
		       GsPluginEventCallback event_callback,
		       void *event_user_data,
		       GCancellable *cancellable,
		       GError **error)
{
	g_autoptr(GsAppList) list_tmp = gs_app_list_new ();
	g_autoptr(GsSiloHandle) silo_handle = NULL;

	if (!gs_flatpak_rescan_app_data (self, interactive, event_callback, event_user_data, &silo_handle, cancellable, error))
		return FALSE;

	if (!gs_appstream_url_to_app (self->plugin, gs_silo_wrapper_get_silo (silo_handle), list_tmp, url, cancellable, error))
		return FALSE;

	gs_flatpak_claim_app_list (self, list_tmp, interactive);
	gs_app_list_add_list (list, list_tmp);

	return TRUE;
}

const gchar *
gs_flatpak_get_id (GsFlatpak *self)
{
	if (self->id == NULL) {
		GString *str = g_string_new ("flatpak");
		g_string_append_printf (str, "-%s",
					as_component_scope_to_string (self->scope));
		if (flatpak_installation_get_id (self->installation_noninteractive) != NULL) {
			g_string_append_printf (str, "-%s",
						flatpak_installation_get_id (self->installation_noninteractive));
		}
		if (self->flags & GS_FLATPAK_FLAG_IS_TEMPORARY)
			g_string_append (str, "-temp");
		self->id = g_string_free (str, FALSE);
	}
	return self->id;
}

AsComponentScope
gs_flatpak_get_scope (GsFlatpak *self)
{
	return self->scope;
}

FlatpakInstallation *
gs_flatpak_get_installation (GsFlatpak *self,
                             gboolean   interactive)
{
	return interactive ? self->installation_interactive : self->installation_noninteractive;
}

static void
gs_flatpak_finalize (GObject *object)
{
	GsFlatpak *self;
	g_return_if_fail (GS_IS_FLATPAK (object));
	self = GS_FLATPAK (object);

	if (self->changed_id > 0) {
		g_signal_handler_disconnect (self->monitor, self->changed_id);
		self->changed_id = 0;
	}
	g_clear_object (&self->silo_wrapper);
	g_clear_object (&self->monitor);

	g_free (self->id);
	g_object_unref (self->installation_noninteractive);
	g_object_unref (self->installation_interactive);
	gs_flatpak_drop_installed_refs_locked (self);
	g_mutex_clear (&self->installed_refs_mutex);
	g_object_unref (self->plugin);
	g_hash_table_unref (self->broken_remotes);
	g_mutex_clear (&self->broken_remotes_mutex);
	g_hash_table_unref (self->app_silos);
	g_mutex_clear (&self->app_silos_mutex);
	g_clear_pointer (&self->remote_title, g_hash_table_unref);
	g_mutex_clear (&self->remote_title_mutex);
	g_clear_pointer (&self->remote_refs, g_hash_table_unref);
	g_mutex_clear (&self->remote_refs_mutex);
	g_cond_clear (&self->remote_refs_cond);
	g_free (self->remotes_state);
	g_mutex_clear (&self->stamps_mutex);
	g_free (self->stamp_cached);
	g_free (self->silo_stamp);
	g_free (self->silo_remotes);
	g_free (self->silo_remotes_config);
	g_mutex_clear (&self->silo_worker_mutex);
	g_clear_object (&self->silo_worker);
	g_free (self->stamp_reported);
	g_free (self->remotes_reported);

	G_OBJECT_CLASS (gs_flatpak_parent_class)->finalize (object);
}

static void
gs_flatpak_class_init (GsFlatpakClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = gs_flatpak_finalize;
}

static void
gs_flatpak_init (GsFlatpak *self)
{
	self->silo_wrapper = gs_silo_wrapper_new (gs_flatpak_build_silo, self, NULL);

	g_mutex_init (&self->installed_refs_mutex);
	self->installed_refs = NULL;
	self->remotes_by_name = NULL;
	g_mutex_init (&self->broken_remotes_mutex);
	self->broken_remotes = g_hash_table_new_full (g_str_hash, g_str_equal,
						      g_free, NULL);
	self->app_silos = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
	g_mutex_init (&self->app_silos_mutex);
	self->remote_title = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
	g_mutex_init (&self->remote_title_mutex);
	self->remote_refs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, remote_refs_free);
	g_mutex_init (&self->remote_refs_mutex);
	g_cond_init (&self->remote_refs_cond);
	g_mutex_init (&self->stamps_mutex);
	g_mutex_init (&self->silo_worker_mutex);
}

GsFlatpak *
gs_flatpak_new (GsPlugin *plugin, FlatpakInstallation *installation, GsFlatpakFlags flags)
{
	GsFlatpak *self;
	g_autoptr(GFile) path = NULL;
	gboolean is_user;

	path = flatpak_installation_get_path (installation);
	is_user = flatpak_installation_get_is_user (installation);

	self = g_object_new (GS_TYPE_FLATPAK, NULL);

	self->installation_noninteractive = g_object_ref (installation);
	flatpak_installation_set_no_interaction (self->installation_noninteractive, TRUE);

	/* Cloning it should never fail as the repo should already exist on disk. */
	self->installation_interactive = flatpak_installation_new_for_path (path, is_user, NULL, NULL);
	g_assert (self->installation_interactive != NULL);
	flatpak_installation_set_no_interaction (self->installation_interactive, FALSE);

	self->scope = is_user ? AS_COMPONENT_SCOPE_USER : AS_COMPONENT_SCOPE_SYSTEM;
	self->plugin = g_object_ref (plugin);
	self->flags = flags;
	return GS_FLATPAK (self);
}

void
gs_flatpak_set_busy (GsFlatpak *self,
		     gboolean busy)
{
	g_return_if_fail (GS_IS_FLATPAK (self));

	if (busy) {
		g_atomic_int_inc (&self->busy);
	} else {
		g_return_if_fail (g_atomic_int_get (&self->busy) > 0);
		if (g_atomic_int_dec_and_test (&self->busy) &&
		    g_atomic_int_compare_and_exchange (&self->changed_while_busy, TRUE, FALSE)) {
			g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, gs_flatpak_claim_changed_idle_cb,
				g_object_ref (self), g_object_unref);
		}
	}
}

gboolean
gs_flatpak_get_busy (GsFlatpak *self)
{
	g_return_val_if_fail (GS_IS_FLATPAK (self), FALSE);
	return g_atomic_int_get (&self->busy) > 0;
}

/* Sets the worker whose background lane rebuilds the silo after a change of
 * the installed apps, while the queries read the silo in use; %NULL before
 * it shuts down. Without one, the next query rebuilds it and waits for it. */
void
gs_flatpak_set_silo_worker (GsFlatpak      *self,
			    GsWorkerThread *worker)
{
	g_autoptr(GMutexLocker) locker = NULL;

	g_return_if_fail (GS_IS_FLATPAK (self));

	locker = g_mutex_locker_new (&self->silo_worker_mutex);
	g_set_object (&self->silo_worker, worker);
}

/* Drops the cached installed refs, so that the next lookup lists them again.
 * Use this when the installed refs are known to have changed while the file
 * monitor is held back, because the installation is busy. */
void
gs_flatpak_drop_installed_refs (GsFlatpak *self)
{
	g_autoptr(GMutexLocker) locker = NULL;

	g_return_if_fail (GS_IS_FLATPAK (self));

	locker = g_mutex_locker_new (&self->installed_refs_mutex);
	gs_flatpak_drop_installed_refs_locked (self);
}

gboolean
gs_flatpak_purge_sync (GsFlatpak    *self,
		       GCancellable *cancellable,
		       GError      **error)
{
	FlatpakInstallation *installation;
	g_autoptr(GPtrArray) unused_refs = NULL;

	installation = gs_flatpak_get_installation (self, FALSE);
	if (installation == NULL) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
				     "Non-interactive installation not found");
		return FALSE;
	}

	unused_refs = flatpak_installation_list_unused_refs (installation, NULL, cancellable, error);
	if (unused_refs == NULL)
		return FALSE;

	g_debug ("Installation '%s' has %u unused refs", gs_flatpak_get_id (self), unused_refs->len);

	if (unused_refs->len > 0) {
		g_autoptr(FlatpakTransaction) transaction = NULL;
		transaction = gs_flatpak_transaction_new (installation, GS_FLATPAK_ERROR_MODE_STOP_ON_FIRST_ERROR, cancellable, error);
		if (transaction == NULL) {
			g_prefix_error_literal (error, "failed to build transaction: ");
			return FALSE;
		}
		flatpak_transaction_set_no_interaction (transaction, TRUE);
		flatpak_transaction_set_no_pull (transaction, TRUE);

		/* use system installations as dependency sources for user installations */
		flatpak_transaction_add_default_dependency_sources (transaction);

		for (guint i = 0; i < unused_refs->len; i++) {
			g_autoptr(GsApp) app = NULL;
			FlatpakRef *ref = g_ptr_array_index (unused_refs, i);
			const gchar *ref_str = flatpak_ref_format_ref_cached (ref);
			app = gs_flatpak_ref_to_app (self, ref_str, FALSE, cancellable, error);
			if (app == NULL) {
				g_prefix_error (error, "failed to create app from ref '%s': ", ref_str);
				return FALSE;
			}
			gs_flatpak_transaction_add_app (transaction, app);
			if (!flatpak_transaction_add_uninstall (transaction, ref_str, error)) {
				g_prefix_error (error, "failed to add ref to transaction: ");
				return FALSE;
			}
			g_debug ("Going to uninstall '%s'", ref_str);
		}

		return gs_flatpak_transaction_run (transaction, cancellable, error);
	} else {
		/* Nothing to uninstall. */
		return TRUE;
	}
}
