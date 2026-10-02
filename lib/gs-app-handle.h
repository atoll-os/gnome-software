/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib-object.h>

#include "gs-app.h"
#include "gs-app-record.h"
#include "gs-derive.h"
#include "gs-job-record.h"
#include "gs-state.h"

G_BEGIN_DECLS

/*
 * A handle is what widgets see of one key (ARCHITECTURE.md, 9.3): its
 * current record, the values derived from the record and the key's active
 * job, and read-only properties that notify only when their value changed.
 *
 * The store keeps at most one handle per key and updates it on every commit
 * which changed the key's record or job, inside one freeze/thaw pair, so a
 * state change and its progress arrive together. Handles live on the main
 * thread only; widgets never write to one.
 *
 * A key changes when the plugins learn more about an app, such as its
 * origin. When the store sees an object it holds under one key come back
 * under another, the handle of the old key notifies #GsAppHandle:moved-to,
 * and the widget takes the handle of the new key (gs_store_bind_handle()).
 */

#define GS_TYPE_APP_HANDLE (gs_app_handle_get_type ())

G_DECLARE_FINAL_TYPE (GsAppHandle, gs_app_handle, GS, APP_HANDLE, GObject)

GRefString		*gs_app_handle_get_key		(GsAppHandle		*self);
GRefString		*gs_app_handle_get_moved_to	(GsAppHandle		*self);
const GsAppRecord	*gs_app_handle_get_record	(GsAppHandle		*self);
GsAppState		 gs_app_handle_get_state	(GsAppHandle		*self);
guint			 gs_app_handle_get_progress	(GsAppHandle		*self);
GsAppActions		 gs_app_handle_get_actions	(GsAppHandle		*self);
GPtrArray		*gs_app_handle_get_icons	(GsAppHandle		*self);

gboolean		 gs_app_handle_is_known		(GsAppHandle		*self);
GsNeedStatus		 gs_app_handle_get_need_status	(GsAppHandle		*self,
							 GsPluginRefineRequireFlags flags);
GsAppState		 gs_app_handle_state_to_show	(GsAppHandle		*self,
							 GsApp			*app);
guint			 gs_app_handle_progress_to_show	(GsAppHandle		*self,
							 GsApp			*app);
gboolean		 gs_app_handle_has_quirk_or_app	(GsAppHandle		*self,
							 GsApp			*app,
							 GsAppQuirk		 quirk);

/**
 * GsSizeKind:
 * @GS_SIZE_KIND_INSTALLED: the installed size
 * @GS_SIZE_KIND_DOWNLOAD: the download size
 * @GS_SIZE_KIND_USER_DATA: the user data size
 * @GS_SIZE_KIND_CACHE_DATA: the cache data size
 *
 * Which of the install part's four size fields
 * gs_app_handle_get_size_or_app() reads.
 */
typedef enum {
	GS_SIZE_KIND_INSTALLED,
	GS_SIZE_KIND_DOWNLOAD,
	GS_SIZE_KIND_USER_DATA,
	GS_SIZE_KIND_CACHE_DATA,
} GsSizeKind;

GsSizeType		 gs_app_handle_get_size_or_app	(GsAppHandle		*self,
							 GsApp			*app,
							 GsSizeKind		 kind,
							 guint64		*out_size);
GsSizeType		 gs_app_handle_get_size_download_dependencies_or_app
							(GsAppHandle		*self,
							 GsApp			*app,
							 guint64		*out_size);
gint			 gs_app_handle_get_rating_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
GPtrArray		*gs_app_handle_dup_relations_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
AsContentRating		*gs_app_handle_dup_content_rating_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
const gchar		*gs_app_handle_get_url_or_app	(GsAppHandle		*self,
							 GsApp			*app,
							 AsUrlKind		 kind);
GsAppPermissions	*gs_app_handle_dup_permissions_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
const gchar		*gs_app_handle_get_name_or_app	(GsAppHandle		*self,
							 GsApp			*app);
const gchar		*gs_app_handle_get_summary_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
const gchar		*gs_app_handle_get_description_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
const gchar		*gs_app_handle_get_developer_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
const gchar		*gs_app_handle_get_license_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
gboolean		 gs_app_handle_get_license_is_free_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
AsComponentKind		 gs_app_handle_get_kind_or_app	(GsAppHandle		*self,
							 GsApp			*app);
gboolean		 gs_app_handle_is_application_or_app
							(GsAppHandle		*self,
							 GsApp			*app);
gboolean		 gs_app_handle_is_installed_or_app
							(GsAppHandle		*self,
							 GsApp			*app);

/* For GsStore only. */
GsAppHandle		*gs_app_handle_new		(GRefString		*key,
							 const GsAppRecord	*record,
							 const GsJobRecord	*job,
							 const GsOpState	*op);
void			 gs_app_handle_update		(GsAppHandle		*self,
							 const GsAppRecord	*record,
							 const GsJobRecord	*job,
							 const GsOpState	*op);
void			 gs_app_handle_set_moved_to	(GsAppHandle		*self,
							 GRefString		*moved_to);
void			 gs_app_handle_icons_ready	(GsAppHandle		*self);
void			 gs_app_handle_set_need		(GsAppHandle		*self,
							 const GsNeedEntry	*need);

G_END_DECLS
