/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <appstream.h>
#include <glib.h>

#include "gs-app.h"
#include "gs-app-permissions.h"
#include "gs-plugin-types.h"

G_BEGIN_DECLS

/*
 * The store's view of an app (ARCHITECTURE.md, section 5): an immutable
 * record per key, made of two parts that are replaced, never modified. The
 * install part says what is installed and is replaced by every operation
 * and lookup; the metadata part holds what the app is and is replaced when
 * its source's metadata changes or new fields arrive. A merge that changes
 * one part shares the other.
 *
 * Everything here is pure: no I/O, no plugin, no main loop.
 */

/* Where an install fact comes from; a higher value wins at the same generation. */
typedef enum {
	GS_PROVENANCE_CARRIED,		/* on an object a list or plain refine returned */
	GS_PROVENANCE_LOOKUP,		/* a refine which looked the state up */
	GS_PROVENANCE_OPERATION,	/* an operation reported it */
} GsProvenance;

/* The generations of one source: a plugin, or a Flatpak installation. */
typedef struct {
	guint32	meta;		/* increased when the source's metadata changed */
	guint32	install;	/* increased when its installation changed */
} GsGens;

typedef struct {
	gatomicrefcount		 ref_count;
	guint32			 gen;		/* the source's install generation it was read at */
	GsProvenance		 provenance;
	GsAppState		 presence;	/* never a transient state, never unknown */
	gboolean		 update_unknown;	/* found by a state lookup the store asked
						 * for, which tells installed from not
						 * installed but not whether an update is
						 * available (Flatpak's reads the installed
						 * ref, not the remote) */
	gboolean		 from_update_list;	/* read by a list of updates, which knows
							 * whether an update is available */
	GRefString		*version;	/* (nullable) */
	GRefString		*update_version;	/* (nullable) */
	AsUrgencyKind		 urgency;
	guint64			 size_installed;
	guint64			 size_download;
	guint64			 size_user_data;	/* 0: unknown, as the sizes above */
	guint64			 size_cache_data;	/* 0: unknown, as the sizes above */
	/* the download size of the runtime and related apps not installed,
	 * read only by a job which asked for sizes; unlike the sizes above,
	 * 0 is a size here: nothing more to download */
	GsSizeType		 size_download_dependencies_type;
	guint64			 size_download_dependencies;	/* valid with the type VALID */
} GsAppInstall;

typedef struct {
	gatomicrefcount		 ref_count;
	guint32			 gen;		/* the source's metadata generation */
	GRefString		*name;		/* (nullable) */
	GsAppQuality		 name_quality;
	GRefString		*summary;	/* (nullable) */
	GsAppQuality		 summary_quality;
	GRefString		*description;	/* (nullable), shared with the GsApp it was read from */
	GsAppQuality		 description_quality;
	GRefString		*license;	/* (nullable) */
	GsAppQuality		 license_quality;
	GRefString		*developer;	/* (nullable) */
	GRefString		*origin_ui;	/* (nullable) */
	GPtrArray		*icons;		/* (nullable) (element-type GIcon), shared, never modified */
	GPtrArray		*screenshots;	/* (nullable) (element-type AsScreenshot), shared, never modified */
	GsAppPermissions	*permissions;	/* (nullable), sealed */
	GPtrArray		*addons;	/* (nullable) (element-type GRefString), keys */
	GPtrArray		*related;	/* (nullable) (element-type GRefString), keys */
	GRefString		*runtime;	/* (nullable), a key */
	guint64			 quirk;		/* the GsAppQuirk bitmask; a plain scalar, "reported value replaces" like developer/origin_ui */
	GRefString		*id;		/* (nullable), the component ID, interned */
	guint64			 release_date;	/* seconds since the epoch, 0 if unknown */
	GsAppSpecialKind	 special_kind;
	gint			 rating;	/* 0–100 from the review ratings, -1 if unknown */
	GPtrArray		*relations;	/* (nullable) (element-type AsRelation), shared, never modified */
	AsContentRating		*content_rating;	/* (nullable), never modified */
	GPtrArray		*urls;		/* (nullable) (element-type GRefString), AS_URL_KIND_LAST
						 * entries by AsUrlKind, each (nullable), shared, never
						 * modified; %NULL without any URL */
	gboolean		 unread;	/* the empty part of a record no metadata reached yet,
						 * which knows nothing, not even the quirks */
} GsAppMeta;

typedef struct {
	gatomicrefcount		 ref_count;
	GRefString		*key;
	AsComponentKind		 kind;
	guint			 source;	/* the source of the install part; 0 if unknown */
	GsPluginRefineRequireFlags have;	/* which fields have been read */
	GsAppMeta		*meta;		/* (not nullable) */
	GsAppInstall		*install;	/* (nullable) until something reported presence */
} GsAppRecord;

/* The fields a record holds; a job's facts claim to have read only these,
 * so a need for any other field is never answered from the store. */
#define GS_APP_RECORD_FIELDS (GS_PLUGIN_REFINE_REQUIRE_FLAGS_ID | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_URL | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_SIZE | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_RELATED | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_ADDONS | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_PERMISSIONS | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN_UI | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_RUNTIME | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_SCREENSHOTS | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_DEVELOPER_NAME | \
			      GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON_METADATA)

/* What one job read about one app: the parts it has, as candidates. */
typedef struct {
	GRefString		*key;
	AsComponentKind		 kind;
	guint			 source;	/* the source read from; 0 if unknown */
	GsPluginRefineRequireFlags have;
	GsAppMeta		*meta;		/* (nullable) */
	GsAppInstall		*install;	/* (nullable) */
} GsAppFacts;

gboolean	 gs_app_state_is_presence	(GsAppState		 state);
gboolean	 gs_app_state_is_installed	(GsAppState		 state);
gboolean	 gs_app_state_is_updatable	(GsAppState		 state);

GsAppInstall	*gs_app_install_new	(guint32		 gen,
					 GsProvenance		 provenance,
					 GsAppState		 presence);
GsAppInstall	*gs_app_install_ref	(GsAppInstall		*install);
void		 gs_app_install_unref	(GsAppInstall		*install);
gboolean	 gs_app_install_equal	(const GsAppInstall	*a,
					 const GsAppInstall	*b);

GsAppMeta	*gs_app_meta_new	(guint32		 gen);
GsAppMeta	*gs_app_meta_ref	(GsAppMeta		*meta);
void		 gs_app_meta_unref	(GsAppMeta		*meta);

GsAppRecord	*gs_app_record_ref	(GsAppRecord		*record);
void		 gs_app_record_unref	(GsAppRecord		*record);

GsAppFacts	*gs_app_facts_new	(GRefString		*key,
					 AsComponentKind	 kind,
					 GsPluginRefineRequireFlags have,
					 GsAppMeta		*meta,
					 GsAppInstall		*install);
void		 gs_app_facts_free	(GsAppFacts		*facts);

GsAppRecord	*gs_app_record_merge	(const GsAppRecord	*old,
					 const GsAppFacts	*facts,
					 const GsGens		*current);

gint		 gs_app_record_kind_rank	(const GsAppRecord	*record);
gboolean	 gs_app_record_has_quirk	(const GsAppRecord	*record,
						 GsAppQuirk		 quirk);
const gchar	*gs_app_record_get_url		(const GsAppRecord	*record,
						 AsUrlKind		 kind);
GPtrArray	*gs_app_urls_new		(void);

/* The collation keys of the records' names, memoised per key and name
 * (ARCHITECTURE.md, 6.5); main thread, owned by one view. */
typedef struct _GsSortKeys GsSortKeys;

GsSortKeys	*gs_sort_keys_new	(void);
void		 gs_sort_keys_free	(GsSortKeys		*self);
const gchar	*gs_sort_keys_lookup	(GsSortKeys		*self,
					 const GsAppRecord	*record);
void		 gs_sort_keys_prune	(GsSortKeys		*self,
					 GHashTable		*keep);
gint		 gs_sort_keys_compare_kind	(GsSortKeys		*self,
						 const GsAppRecord	*a,
						 const GsAppRecord	*b);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsAppInstall, gs_app_install_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsAppMeta, gs_app_meta_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsAppRecord, gs_app_record_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsAppFacts, gs_app_facts_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsSortKeys, gs_sort_keys_free)

G_END_DECLS
