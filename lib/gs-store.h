/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib-object.h>

#include "gs-app.h"
#include "gs-app-handle.h"
#include "gs-app-query.h"
#include "gs-msg.h"
#include "gs-state.h"

G_BEGIN_DECLS

/*
 * The store (ARCHITECTURE.md, section 6): the state, and the inbox every
 * change goes through. Any thread posts messages; the main thread reduces
 * everything posted since the last flush as one batch and commits it.
 *
 * When to flush is up to the scheduler: without one, the store flushes as
 * soon as the main loop runs the inbox; the application ties flushes to
 * the frame clock instead, so everything reduced in a frame is drawn in it.
 */

#define GS_TYPE_STORE (gs_store_get_type ())

G_DECLARE_FINAL_TYPE (GsStore, gs_store, GS, STORE, GObject)

/* Called on the main thread when the inbox has messages; it must arrange
 * for gs_store_flush() to be called soon. */
typedef void (*GsStoreScheduleFunc)	(GsStore	*store,
					 gpointer	 user_data);

/* Starts a load of a view's watched load (gs_store_add_load()); called on
 * the main thread after the commit which asked for it. The view ends it
 * with gs_store_end_load(). */
typedef void (*GsStoreLoadFunc)	(GsStore	*store,
				 const gchar	*key,
				 gpointer	 user_data);

/* What a commit did; passed to GsStore::committed. */
typedef struct {
	GPtrArray	*msgs;		/* (element-type GsMsg), in the order reduced */
	GsChangeset	*changes;
	GPtrArray	*commands;	/* (element-type GsCommand) */
} GsCommit;

GsStore		*gs_store_new			(void);
GsSourceId	 gs_store_register_source	(GsStore		*self,
						 const gchar		*name);
void		 gs_store_post			(GsStore		*self,
						 GsMsg			*msg);
void		 gs_store_set_scheduler		(GsStore		*self,
						 GsStoreScheduleFunc	 func,
						 gpointer		 user_data,
						 GDestroyNotify		 user_data_free);
void		 gs_store_flush			(GsStore		*self);
const GsState	*gs_store_get_state		(GsStore		*self);
GsAppHandle	*gs_store_get_handle		(GsStore		*self,
						 GRefString		*key);
void		 gs_store_need			(GsStore		*self,
						 GRefString		*key,
						 GsPluginRefineRequireFlags flags,
						 gboolean		 lookup_state,
						 GsNeedPriority		 priority);
void		 gs_store_watch_need		(GsStore		*self,
						 GRefString		*key,
						 GsPluginRefineRequireFlags flags,
						 gboolean		 lookup_state,
						 GsNeedPriority		 priority);
void		 gs_store_unwatch_need		(GsStore		*self,
						 GRefString		*key,
						 GsPluginRefineRequireFlags flags,
						 gboolean		 lookup_state,
						 GsNeedPriority		 priority);
gchar		*gs_store_watch_query		(GsStore		*self,
						 GsAppQuery		*query,
						 GsPluginListAppsFlags	 flags,
						 GsAppListSortFunc	 presort_func,
						 gpointer		 presort_data,
						 GsQueryPriority	 priority);
void		 gs_store_unwatch_query		(GsStore		*self,
						 const gchar		*key,
						 GsQueryPriority	 priority);
GsAppQuery	*gs_store_dup_query_spec	(GsStore		*self,
						 const gchar		*key,
						 GsPluginListAppsFlags	*out_flags,
						 GsAppListSortFunc	*out_presort_func,
						 gpointer		*out_presort_data);
void		 gs_store_add_load		(GsStore		*self,
						 const gchar		*key,
						 GsSourceChanged	 deps,
						 GsStoreLoadFunc	 func,
						 gpointer		 user_data);
void		 gs_store_remove_load		(GsStore		*self,
						 const gchar		*key);
void		 gs_store_watch_load		(GsStore		*self,
						 const gchar		*key,
						 GRefString		*subject);
void		 gs_store_unwatch_load		(GsStore		*self,
						 const gchar		*key);
void		 gs_store_invalidate_load	(GsStore		*self,
						 const gchar		*key,
						 gboolean		 unwatched);
void		 gs_store_end_load		(GsStore		*self,
						 const gchar		*key,
						 gboolean		 loaded);
GArray		*gs_store_dup_gens		(GsStore		*self);
GObject		*gs_store_handle_item_func	(GRefString		*key,
						 gpointer		 store);
gboolean	 gs_store_bind_handle		(GsStore		*self,
						 GsApp			*app,
						 GsAppHandle		**handle,
						 gulong			*notify_id,
						 GCallback		 notify_cb,
						 gpointer		 user_data);
gboolean	 gs_store_follow_handle		(GsStore		*self,
						 GsAppHandle		**handle,
						 gulong			*notify_id,
						 GCallback		 notify_cb,
						 gpointer		 user_data);
void		 gs_store_note_object		(GsStore		*self,
						 GRefString		*key,
						 GsApp			*app);
void		 gs_store_note_facts		(GsStore		*self,
						 GsApp			*app,
						 const GsAppFacts	*facts);
gboolean	 gs_store_has_meta_from		(GsStore		*self,
						 GRefString		*key,
						 GsApp			*app,
						 guint32		 meta_gen,
						 GsPluginRefineRequireFlags have);
GsApp		*gs_store_dup_object		(GsStore		*self,
						 GRefString		*key);
guint		 gs_store_count_objects		(GsStore		*self,
						 GRefString		*key,
						 const GsAppRecord	*record,
						 gboolean		*out_differ);

/* The store of the plugin loader; declared here as the store is private. */
typedef struct _GsPluginLoader GsPluginLoader;
GsStore		*gs_plugin_loader_get_store	(GsPluginLoader		*plugin_loader);
typedef struct _GsPluginJob GsPluginJob;
void		 gs_plugin_loader_emit_operation_finished	(GsPluginLoader	*plugin_loader,
								 GsPluginJob	*plugin_job,
								 const GError	*error);
void		 gs_plugin_loader_post_app_state	(GsPluginLoader	*plugin_loader,
							 GsApp		*app);

/* The store the icon downloader tells of icons ready (GS_MSG_ICON_READY). */
typedef struct _GsIconDownloader GsIconDownloader;
void		 gs_icon_downloader_set_store	(GsIconDownloader	*self,
						 GsStore		*store);

G_END_DECLS
