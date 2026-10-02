/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

#include "gs-app-record.h"
#include "gs-job-record.h"

G_BEGIN_DECLS

/*
 * Messages: everything that changes the store's state is one of these,
 * reduced by gs_reduce() on the main thread (ARCHITECTURE.md, section 6.2
 * and appendix 16). A message owns its payload and is immutable once
 * posted. This covers what stage 2 needs; the job messages come with the
 * job table (stage 3).
 */

/* The index of a source (a plugin, or a Flatpak installation). */
typedef guint GsSourceId;

typedef enum {
	GS_MSG_FACTS,		/* what a job read about some apps */
	GS_MSG_RESULT,		/* the keys a list job returned for a query */
	GS_MSG_RESULT_STARTED,	/* a list job for a query was dispatched */
	GS_MSG_RESULT_FAILED,	/* a list job for a query failed */
	GS_MSG_SOURCE_CHANGED,	/* a source's metadata or installation changed */
	GS_MSG_INTENT,		/* the user asked for an operation, or to cancel one */
	GS_MSG_JOB_OP_STARTED,	/* the operation on one app of a job started */
	GS_MSG_JOB_PROGRESS,	/* its progress changed */
	GS_MSG_JOB_OP_DONE,	/* it is done; with what the app is now */
	GS_MSG_JOB_OP_FAILED,	/* it failed */
	GS_MSG_JOB_FINISHED,	/* the loader job ended */
	GS_MSG_REFRESH_STARTED,	/* a check for updates started */
	GS_MSG_ENVIRONMENT,	/* the network came or went */
	GS_MSG_NEED,		/* a view needs fields or the state of an app */
	GS_MSG_WATCH,		/* a view shows the result of a query */
	GS_MSG_UNWATCH,		/* it does not any more */
	GS_MSG_LOAD,		/* about a view's watched load (GsLoadOp) */
	GS_MSG_ICON_READY,	/* the icons of an app can be drawn now */
} GsMsgType;

/* How urgently a view needs something (ARCHITECTURE.md, 6.6). */
typedef enum {
	GS_NEED_PRIORITY_VISIBLE,	/* a row or tile on screen */
	GS_NEED_PRIORITY_FOCUS,		/* the subject of the page the user looks at */
} GsNeedPriority;

/* What a %GS_MSG_NEED says (ARCHITECTURE.md, 6.6) */
typedef enum {
	GS_NEED_OP_NEED,	/* a view needs the fields now */
	GS_NEED_OP_WATCH,	/* and again whenever they go stale, until unwatched */
	GS_NEED_OP_UNWATCH,	/* it does not watch them any more */
	GS_NEED_OP_DONE,	/* a refine asked for a need ended */
} GsNeedOp;

/* How a refine asked for a need ended */
typedef enum {
	GS_NEED_DONE_OK,
	GS_NEED_DONE_FAILED,	/* it failed, or the store had no object to refine */
	GS_NEED_DONE_CANCELLED,
} GsNeedOutcome;

/* How urgently a view needs the result of a query (ARCHITECTURE.md, 9.5):
 * BACKGROUND loads one at a time and not interactively, as a prefetch. */
typedef enum {
	GS_QUERY_PRIORITY_BACKGROUND,
	GS_QUERY_PRIORITY_VISIBLE,	/* a list on screen */
	GS_QUERY_PRIORITY_FOCUS,	/* the list of the page the user looks at */
	GS_QUERY_PRIORITY_LAST,
} GsQueryPriority;

typedef enum {
	GS_INTENT_INSTALL,
	GS_INTENT_UNINSTALL,
	GS_INTENT_UPDATE,
	GS_INTENT_CANCEL,
	GS_INTENT_DOWNLOAD_UPGRADE,	/* download a distro upgrade, for a later install */
	GS_INTENT_DOWNLOAD_UPDATES,	/* download updates, for a later install */
	GS_INTENT_TRIGGER_UPGRADE,	/* prepare the install of a downloaded distro upgrade */
} GsIntentKind;

/* What changed in a source; a bitfield. */
typedef enum {
	GS_SOURCE_CHANGED_META		= 1 << 0,
	GS_SOURCE_CHANGED_INSTALL	= 1 << 1,
} GsSourceChanged;

/* What a %GS_MSG_LOAD says of a view's watched load (GsRequest in gs-state.h) */
typedef enum {
	GS_LOAD_OP_WATCH,	/* the view shows it: it is loaded while it is stale */
	GS_LOAD_OP_UNWATCH,	/* it does not any more */
	GS_LOAD_OP_INVALIDATE,	/* what it reads changed otherwise than by a generation */
	GS_LOAD_OP_END,		/* the load which ran ended */
	GS_LOAD_OP_REMOVE,	/* the view is gone */
} GsLoadOp;

typedef struct {
	gatomicrefcount	 ref_count;
	GsMsgType	 type;
	GsSourceId	 source;
	GsGens		 gens;		/* the generations the job was dispatched with */
	union {
		struct {
			GPtrArray *facts;	/* (element-type GsAppFacts) (owned) */
		} facts;
		struct {
			GRefString *query;	/* (owned), the query's canonical description, interned */
			GPtrArray *keys;	/* (element-type GRefString) (owned), NULL unless GS_MSG_RESULT */
			gboolean installed;	/* whether the query lists installed apps */
			gboolean truncated;	/* GS_MSG_RESULT: more apps matched than @keys holds */
			guint size_peak;	/* GS_MSG_RESULT: how many matched before the truncation */
			GHashTable *alternates;	/* (owned) (nullable) (element-type GRefString GPtrArray),
						 * GS_MSG_RESULT: each key of a group of duplicates
						 * of which the result lists the installed one →
						 * the group's keys, in the order of priority
						 * (GsRequest.alternates) */
			GPtrArray *candidates;	/* (owned) (nullable) (element-type GRefString),
						 * GS_MSG_RESULT: @keys and the other keys of
						 * @alternates; %NULL without @alternates */
		} result;
		struct {
			GsSourceChanged what;
			GsSourceId cause;	/* the source whose change this one follows,
						 * or the source itself */
			guint serial;		/* the cause's change request it reports
						 * (gs_plugin_get_emitted_change_serial()),
						 * or 0 if unknown */
		} source_changed;
		struct {
			GsIntentKind kind;
			GPtrArray *keys;	/* (element-type GRefString) (owned) (nullable) */
			guint64 job_id;		/* for GS_INTENT_CANCEL */
		} intent;
		struct {
			guint64 job_id;
			GRefString *key;	/* (owned) (nullable) */
			GsOpType op_type;	/* GS_MSG_JOB_OP_STARTED */
			guint progress;		/* GS_MSG_JOB_PROGRESS */
			gboolean allow_cancel;	/* GS_MSG_JOB_PROGRESS */
			GsAppFacts *facts;	/* (owned) (nullable), GS_MSG_JOB_OP_DONE */
			guint serial;		/* GS_MSG_JOB_FINISHED: the last change request
						 * of any plugin at the job's end
						 * (gs_plugin_get_change_serial()) */
			GsJobOutcome outcome;	/* GS_MSG_JOB_FINISHED */
			GError *error;		/* (owned) (nullable), GS_MSG_JOB_FINISHED */
			GObject *plugin_job;	/* (owned) (nullable), GS_MSG_JOB_FINISHED: the
						 * loader's job which ran it (GsJobEnd) */
		} job;
		struct {
			gboolean online;
			gboolean metered;
		} environment;
		struct {
			GRefString *key;	/* (owned) */
			GsNeedOp op;
			GsPluginRefineRequireFlags flags;
			gboolean lookup_state;	/* refine with a state lookup (7.2) */
			GsNeedPriority priority;
			guint64 serial;		/* GS_NEED_OP_DONE: the refine's (GsNeedRefine) */
			GsNeedOutcome outcome;	/* GS_NEED_OP_DONE */
		} need;
		struct {
			GRefString *query;	/* (owned), the query's key, interned */
			gboolean installed;	/* whether the query lists installed apps */
			GsQueryPriority priority;
		} watch;
		struct {
			GRefString *key;	/* (owned), the load's key, interned */
			GsLoadOp op;
			GsSourceChanged deps;	/* GS_LOAD_OP_WATCH: the generations it reads */
			GRefString *subject;	/* (owned) (nullable), GS_LOAD_OP_WATCH: an app
						 * whose operations change what it reads */
			gboolean flag;		/* GS_LOAD_OP_INVALIDATE: load it even unwatched;
						 * GS_LOAD_OP_END: whether it loaded */
		} load;
		struct {
			GRefString *key;	/* (owned), of the app whose icons were downloaded */
		} icon;
	};
} GsMsg;

GsMsg	*gs_msg_new_facts		(GsSourceId	 source,
					 const GsGens	*gens,
					 GPtrArray	*facts);
GsMsg	*gs_msg_new_result		(GsSourceId	 source,
					 const GsGens	*gens,
					 const gchar	*query,
					 GPtrArray	*keys,
					 gboolean	 installed);
GsMsg	*gs_msg_new_result_truncated	(GsSourceId	 source,
					 const GsGens	*gens,
					 const gchar	*query,
					 GPtrArray	*keys,
					 gboolean	 installed,
					 guint		 size_peak);
GsMsg	*gs_msg_new_result_started	(const gchar	*query,
					 gboolean	 installed);
GsMsg	*gs_msg_new_result_failed	(const gchar	*query);
GsMsg	*gs_msg_new_source_changed	(GsSourceId	 source,
					 GsSourceChanged what);
GsMsg	*gs_msg_new_source_changed_by	(GsSourceId	 source,
					 GsSourceChanged what,
					 GsSourceId	 cause,
					 guint		 serial);
GsMsg	*gs_msg_new_intent		(GsIntentKind	 kind,
					 GPtrArray	*keys,
					 guint64	 job_id);
GsMsg	*gs_msg_new_job_op_started	(guint64	 job_id,
					 GRefString	*key,
					 GsOpType	 op_type);
GsMsg	*gs_msg_new_job_progress	(guint64	 job_id,
					 GRefString	*key,
					 guint		 progress,
					 gboolean	 allow_cancel);
GsMsg	*gs_msg_new_job_op_done		(guint64	 job_id,
					 GRefString	*key,
					 GsAppFacts	*facts);
GsMsg	*gs_msg_new_job_op_failed	(guint64	 job_id,
					 GRefString	*key);
GsMsg	*gs_msg_new_job_finished	(guint64	 job_id,
					 guint		 serial);
GsMsg	*gs_msg_new_job_ended		(guint64	 job_id,
					 guint		 serial,
					 GsJobOutcome	 outcome,
					 const GError	*error,
					 GObject	*plugin_job);
GsMsg	*gs_msg_new_refresh_started	(void);
GsMsg	*gs_msg_new_environment		(gboolean	 online,
					 gboolean	 metered);
GsMsg	*gs_msg_new_need		(GRefString	*key,
					 GsPluginRefineRequireFlags flags,
					 gboolean	 lookup_state,
					 GsNeedPriority	 priority);
GsMsg	*gs_msg_new_need_watch		(GsNeedOp	 op,
					 GRefString	*key,
					 GsPluginRefineRequireFlags flags,
					 gboolean	 lookup_state,
					 GsNeedPriority	 priority);
GsMsg	*gs_msg_new_need_done		(GRefString	*key,
					 guint64	 serial,
					 GsNeedOutcome	 outcome);
GsMsg	*gs_msg_new_watch		(const gchar	*query,
					 gboolean	 installed,
					 GsQueryPriority priority);
GsMsg	*gs_msg_new_unwatch		(const gchar	*query,
					 GsQueryPriority priority);
GsMsg	*gs_msg_new_load		(GsLoadOp	 op,
					 const gchar	*key,
					 GsSourceChanged deps,
					 GRefString	*subject,
					 gboolean	 flag);
GsMsg	*gs_msg_new_icon_ready		(GRefString	*key);
GsMsg	*gs_msg_ref			(GsMsg		*msg);
void	 gs_msg_unref			(GsMsg		*msg);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsMsg, gs_msg_unref)

G_END_DECLS
