/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

#include "gs-app-record.h"
#include "gs-msg.h"

G_BEGIN_DECLS

/*
 * The store's state (ARCHITECTURE.md, section 6): one record per key, the
 * result set of each query, the generations of each source, the job table,
 * what the needs of views know of each key (6.6) and the keys whose
 * object moved to another key (9.3).
 *
 * gs_reduce() is pure: it reads the state and a message and writes a patch.
 * Later messages of the same batch read through the patch, so a batch
 * reduces exactly as if each message had been applied alone.
 * gs_state_apply() commits a patch; only it changes the state.
 */

/* The keys of the two result sets the store keeps live (ARCHITECTURE.md,
 * 9.1): what gs_app_query_dup_key() gives for the Installed page's query
 * and for the updates list's. */
#define GS_QUERY_INSTALLED	"is-installed=1"
#define GS_QUERY_FOR_UPDATE	"is-for-update=1"

/* How many result sets which no view watches the state keeps, the least
 * recently used pruned first; the two live ones are never pruned. */
#define GS_STATE_MAX_UNWATCHED_RESULTS	64

/* What a view shows of a result set (ARCHITECTURE.md, 9.5); a query the
 * store has no result set for has never been asked for, or was dropped.
 * Only LOADING is a reason for a spinner. */
typedef enum {
	GS_RESULT_STATUS_LOADING,	/* the first load runs; no keys yet */
	GS_RESULT_STATUS_READY,
	GS_RESULT_STATUS_REFRESHING,	/* a newer load runs; the keys are the last ones */
	GS_RESULT_STATUS_FAILED,	/* the last load failed; the keys are the last ones, if any */
} GsResultStatus;

typedef struct {
	gatomicrefcount	 ref_count;
	gchar		*query;
	GsSourceChanged	 deps;		/* the generations its keys can change with, from
					 * @query alone (ARCHITECTURE.md, 9.1) */
	GsSourceId	 source;
	GsGens		 gens;		/* the sums of the generations of every source the
					 * result was read at, both whatever @deps says */
	gboolean	 installed;	/* whether the query lists installed apps */
	GPtrArray	*keys;		/* (element-type GRefString), in order, never modified */
	GHashTable	*alternates;	/* (nullable) (element-type GRefString GPtrArray), never
					 * modified: each key of a group of duplicates of which
					 * @keys holds the installed one → the group's keys,
					 * in the order of priority; the reducer chooses from
					 * the records (9.1) */
	GPtrArray	*candidates;	/* (nullable) (element-type GRefString), never modified:
					 * every key of the load, @keys as it listed them and the
					 * other keys of @alternates; %NULL without @alternates */
	gboolean	 truncated;	/* more apps matched than @keys holds */
	guint		 size_peak;	/* how many apps matched, at least @keys->len */
	gboolean	 loaded;	/* whether a load ever returned keys */
	gboolean	 keys_only;	/* the last load posted no records of its keys (a prefetch) */
	gboolean	 failed;	/* whether the last load which ended failed */
	guint		 n_loading;	/* list jobs dispatched and not ended */
	guint64		 last_used;	/* when a load or a view last used it, to prune */
	guint		 n_watchers[GS_QUERY_PRIORITY_LAST];	/* views showing it, per priority */
	gboolean	 requested;	/* a GS_COMMAND_RUN_QUERY whose job did not start yet,
					 * or a GS_COMMAND_PROMOTE_QUERY */
	GsQueryPriority	 requested_priority;	/* the priority it was asked for with */
	gboolean	 rerun;		/* a source changed while it loaded */
} GsResultSet;

/* A view's watched load (ARCHITECTURE.md, 9.5): something a view loads
 * itself which is not the result of a list-apps query, such as the
 * overview's categories or the distro upgrades. The view says what it
 * reads, and the store says when to load it: while a view watches it and
 * it is stale, one load at a time, so that a burst of changes during a
 * load costs one more load. The view does the loading and keeps what it
 * loaded; the state keeps only when it was loaded. */
typedef struct {
	gchar		*key;
	GsSourceChanged	 deps;		/* the generations it reads */
	GRefString	*subject;	/* (nullable), an app whose operations change what it reads */
	gboolean	 watched;	/* a view shows it */
	gboolean	 loaded;	/* a load ended */
	GsGens		 gens;		/* the sums of the generations the last ended load
					 * started at */
	guint		 serial;	/* increases when what it reads changed otherwise:
					 * invalidated, or an operation on @subject ended */
	guint		 loaded_serial;	/* @serial when the last ended load started */
	gboolean	 running;	/* a load was asked for, or begun, and did not end */
	gboolean	 forced;	/* invalidated to load even if unwatched */
	GsGens		 started_gens;	/* @gens and @serial when the last load started */
	guint		 started_serial;
} GsLoad;

/* What a view shows of the fields it needs of a key (ARCHITECTURE.md,
 * 6.6), as a result set's status says what it shows of its keys (9.5).
 * Only LOADING is a reason for a spinner: REFRESHING has what was read
 * before. */
typedef enum {
	GS_NEED_STATUS_NEVER,		/* never asked for, or asked for and not refined yet */
	GS_NEED_STATUS_LOADING,		/* the first refine of them runs */
	GS_NEED_STATUS_READY,		/* read; current, or stale with no refine of them asked for */
	GS_NEED_STATUS_REFRESHING,	/* stale; a refine of them runs, or waits for the one which runs */
	GS_NEED_STATUS_FAILED,		/* the last refine of them failed, and none was read since */
} GsNeedStatus;

/* A refine the store asked for a need, which has not ended */
typedef struct {
	guint64				 serial;
	GsPluginRefineRequireFlags	 flags;
	gboolean			 lookup_state;
	GsGens				 sums;	/* the sums of the sources' generations when asked for */
	guint				 serial_at;	/* the entry's @serial when asked for */
} GsNeedRefine;

/* A need a view watches: asked for again whenever it goes stale */
typedef struct {
	GsPluginRefineRequireFlags	 flags;
	gboolean			 lookup_state;
	GsNeedPriority			 priority;
	guint				 n_watchers;
} GsNeedWatch;

/* What a view asks the store for (ARCHITECTURE.md, 6.7): a request. The
 * state keeps one table of them, found by kind and key; what is common to
 * every kind, being watched, going stale, running and ending, is reduced
 * once for all of them, and only what a kind answers is its own. A
 * request is immutable once published; the reducer replaces it. */
typedef enum {
	GS_REQUEST_NEED,	/* the fields views need of an app (6.6); @key is the app's */
} GsRequestKind;

/* What the table finds a request by */
typedef struct {
	GsRequestKind	 kind;
	GRefString	*key;
} GsRequestId;

typedef struct _GsRequest GsRequest;

struct _GsRequest {
	union {
		GsRequestId	 id;
		struct {
			GsRequestKind	 kind;
			GRefString	*key;
		};
	};
	gatomicrefcount	 ref_count;
	guint		 serial;	/* increases when what it read changed otherwise than
					 * by a generation: an operation on its app ended */
	guint		 n_watchers[GS_QUERY_PRIORITY_LAST];	/* views watching it, per priority */
	guint64		 last_used;	/* when a view last used it, to prune */
	union {
		/* GS_REQUEST_NEED: the fields a refine read, whether that is
		 * stale, the refines which run and the needs views watch. The
		 * record says what the fields are, as far as it holds them;
		 * this says what was read, also of the fields it does not
		 * hold, such as the reviews. */
		struct {
			GsPluginRefineRequireFlags	 answered;	/* read since it was last stale */
			GsPluginRefineRequireFlags	 ever;		/* read by any refine */
			GsPluginRefineRequireFlags	 failed_fields;	/* asked for by a refine which
									 * failed, since it was last
									 * stale and not read since */
			gboolean			 stale;		/* the metadata changed, or an
									 * operation on the key ended,
									 * since @answered was asked for */
			GArray				*running;	/* (element-type GsNeedRefine) */
			GArray				*watches;	/* (element-type GsNeedWatch) */
		};
	};
};

/* What the needs of the views know of one key */
typedef GsRequest GsNeedEntry;

GsRequest		*gs_request_ref		(GsRequest		*request);
void			 gs_request_unref	(GsRequest		*request);
GsNeedStatus		 gs_need_entry_get_status	(const GsNeedEntry	*entry,
							 GsPluginRefineRequireFlags flags);

typedef enum {
	GS_COMMAND_LOOKUP_STATE,	/* refine the key with a state lookup */
	GS_COMMAND_RUN_JOB,		/* run the operation job */
	GS_COMMAND_CANCEL_JOB,		/* cancel the running operation job */
	GS_COMMAND_PERSIST_OFFLINE_QUEUE,	/* write the jobs waiting for the network */
	GS_COMMAND_REFINE,		/* refine the key for a view's need */
	GS_COMMAND_RUN_QUERY,		/* load the result of a watched query */
	GS_COMMAND_RUN_LOAD,		/* load a view's watched load */
	GS_COMMAND_PROMOTE_QUERY,	/* post the records of a keys-only result from its objects */
} GsCommandType;

typedef struct {
	GsCommandType	 type;
	GsSourceId	 source;
	GRefString	*key;		/* (nullable) */
	guint64		 job_id;	/* for the job commands */
	GsPluginRefineRequireFlags flags;	/* GS_COMMAND_REFINE: the fields to read */
	gboolean	 lookup_state;	/* GS_COMMAND_REFINE: look the state up too */
	GsNeedPriority	 priority;	/* GS_COMMAND_REFINE */
	guint64		 need_serial;	/* GS_COMMAND_REFINE: the refine's, for its GS_NEED_OP_DONE */
	gchar		*query;		/* (nullable), GS_COMMAND_RUN_QUERY and
					 * GS_COMMAND_PROMOTE_QUERY: the query's key */
	GsQueryPriority	 query_priority;	/* GS_COMMAND_RUN_QUERY and GS_COMMAND_PROMOTE_QUERY */
	gchar		*load;		/* (nullable), GS_COMMAND_RUN_LOAD: the load's key */
} GsCommand;

typedef struct _GsState GsState;
typedef struct _GsPatch GsPatch;

/* What a commit changed. */
typedef struct {
	GPtrArray	*keys;		/* (element-type GRefString), records replaced, in a changed
					 * job, or whose need entry was replaced */
	GArray		*requests;	/* (element-type GsRequestId), requests replaced or removed */
	GPtrArray	*queries;	/* (element-type utf8), result sets replaced */
	GArray		*sources;	/* (element-type GsSourceId), generations increased */
	guint		 job_kinds;	/* a bit (1 << GsJobKind) per kind of job added or removed */
	GPtrArray	*loads;		/* (element-type utf8), watched loads replaced or removed */
	GPtrArray	*moved;		/* (element-type GRefString), keys whose forward was added,
					 * replaced or forgotten (gs_state_lookup_forward()) */
} GsChangeset;

gboolean		 gs_changeset_has_query	(const GsChangeset	*changes,
						 const gchar		*query);
gboolean		 gs_changeset_has_load	(const GsChangeset	*changes,
						 const gchar		*key);

gboolean		 gs_load_is_stale	(const GsLoad		*load,
						 const GsState		*state);

GsResultSet		*gs_result_set_ref	(GsResultSet		*result);
void			 gs_result_set_unref	(GsResultSet		*result);
GsResultStatus		 gs_result_set_get_status	(const GsResultSet	*result);
gboolean		 gs_result_set_is_current	(const GsResultSet	*result,
							 const GsState		*state);
gboolean		 gs_result_set_is_stale	(const GsResultSet	*result,
						 const GsState		*state);
guint			 gs_result_set_get_n_watchers	(const GsResultSet	*result);
GPtrArray		*gs_result_set_get_candidates	(const GsResultSet	*result);
GsSourceChanged		 gs_query_get_deps	(const gchar		*query);
gboolean		 gs_result_set_is_foreground	(const GsResultSet	*result);

GsState			*gs_state_new		(void);
void			 gs_state_free		(GsState		*state);
const GsAppRecord	*gs_state_lookup_record	(const GsState		*state,
						 GRefString		*key);
GRefString		*gs_state_lookup_forward	(const GsState		*state,
							 GRefString		*key);
GRefString		*gs_state_resolve_key	(const GsState		*state,
						 GRefString		*key);
const GsResultSet	*gs_state_lookup_result	(const GsState		*state,
						 const gchar		*query);
GsResultStatus		 gs_state_get_result_status	(const GsState		*state,
							 const gchar		*query);
const GsNeedEntry	*gs_state_lookup_need	(const GsState		*state,
						 GRefString		*key);
const GsRequest		*gs_state_lookup_request	(const GsState		*state,
							 GsRequestKind		 kind,
							 const gchar		*key);
const GsLoad		*gs_state_lookup_load	(const GsState		*state,
						 const gchar		*key);
gboolean		 gs_state_load_is_running	(const GsState		*state,
							 const gchar		*key);
gboolean		 gs_state_foreground_busy	(const GsState		*state);
void			 gs_state_sum_gens	(const GsState		*state,
						 GsGens			*out_sum);
void			 gs_state_get_gens	(const GsState		*state,
						 GsSourceId		 source,
						 GsGens			*out_gens);
GArray			*gs_state_dup_gens	(const GsState		*state);
guint32			 gs_gens_array_sum_install	(GArray		*gens_array);
guint32			 gs_gens_array_sum_meta	(GArray		*gens_array);
guint			 gs_state_get_n_results	(const GsState		*state);
guint64			 gs_state_get_version	(const GsState		*state);
guint			 gs_state_get_n_records	(const GsState		*state);
gboolean		 gs_state_get_online	(const GsState		*state);
const GsJobRecord	*gs_state_lookup_job	(const GsState		*state,
						 guint64		 job_id);
const GsJobRecord	*gs_state_lookup_job_for_key	(const GsState		*state,
						 GRefString		*key,
						 const GsOpState	**out_op);
guint			 gs_state_get_n_jobs	(const GsState		*state);
void			 gs_state_foreach_job	(const GsState		*state,
						 GHFunc			 func,
						 gpointer		 user_data);
void			 gs_state_collect_job_keys	(const GsState	*state,
							 guint		 job_kinds,	/* bits 1 << GsJobKind */
							 GHashTable	*out_keys);
void			 gs_state_foreach_record	(const GsState		*state,
						 GHFunc			 func,
						 gpointer		 user_data);
GsChangeset		*gs_state_apply		(GsState		*state,
						 GsPatch		*patch);

GsPatch			*gs_patch_new		(void);
void			 gs_patch_free		(GsPatch		*patch);
gboolean		 gs_patch_is_empty	(const GsPatch		*patch);
const GsAppRecord	*gs_patch_lookup_record	(const GsPatch		*patch,
						 const GsState		*state,
						 GRefString		*key);
void			 gs_patch_get_gens	(const GsPatch		*patch,
						 const GsState		*state,
						 GsSourceId		 source,
						 GsGens			*out_gens);
GPtrArray		*gs_patch_get_commands	(const GsPatch		*patch);

void			 gs_changeset_free	(GsChangeset		*changes);

void			 gs_gens_array_get	(GArray			*gens_array,
						 GsSourceId		 source,
						 GsGens			*out_gens);

void			 gs_reduce		(const GsState		*state,
						 const GsMsg		*msg,
						 GsPatch		*patch);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsResultSet, gs_result_set_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsRequest, gs_request_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsState, gs_state_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsPatch, gs_patch_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsChangeset, gs_changeset_free)

G_END_DECLS
