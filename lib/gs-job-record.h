/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gio/gio.h>

#include "gs-app.h"

G_BEGIN_DECLS

/*
 * The job table's records (ARCHITECTURE.md, 8.1): one per operation the
 * user asked for, from the intent until it finished. Only operations are
 * jobs; refines and lists are not, so they cannot make an app look busy.
 *
 * Like app records, job records are immutable once published: the reducer
 * replaces a record to change it.
 */

typedef enum {
	GS_JOB_KIND_INSTALL,
	GS_JOB_KIND_UNINSTALL,
	GS_JOB_KIND_UPDATE,
	GS_JOB_KIND_UPGRADE_DOWNLOAD,	/* the download of a distro upgrade */
	GS_JOB_KIND_UPDATE_DOWNLOAD,	/* the download of updates, applied later */
	GS_JOB_KIND_UPGRADE_TRIGGER,	/* the preparation of a downloaded upgrade's install */
	GS_JOB_KIND_LAST,
} GsJobKind;

typedef enum {
	GS_JOB_QUEUED_OFFLINE,	/* waits for the network */
	GS_JOB_WAITING,		/* behind another operation of the same source */
	GS_JOB_RUNNING,
	GS_JOB_CANCELLING,
} GsJobStatus;

typedef enum {
	GS_OP_PENDING,
	GS_OP_RUNNING,
	GS_OP_DONE_AWAITING_FACTS,	/* done, presence unknown: a lookup is on its way */
	GS_OP_DONE,
	GS_OP_FAILED,
} GsOpStatus;

/* The kind of operation an app is in, as the plugin reports it. */
typedef enum {
	GS_OP_TYPE_INSTALL,
	GS_OP_TYPE_REMOVE,
	GS_OP_TYPE_DOWNLOAD,
} GsOpType;

#define GS_OP_PROGRESS_UNKNOWN ((guint) -1)

/* How a job ended */
typedef enum {
	GS_JOB_OUTCOME_OK,
	GS_JOB_OUTCOME_CANCELLED,
	GS_JOB_OUTCOME_FAILED,
} GsJobOutcome;

typedef struct {
	GsOpStatus	 status;
	GsOpType	 type;
	guint		 progress;	/* 0–100, or GS_OP_PROGRESS_UNKNOWN */
	gboolean	 allow_cancel;
} GsOpState;

typedef struct {
	gatomicrefcount	 ref_count;
	guint64		 id;
	GsJobKind	 kind;
	GsJobStatus	 status;
	guint		 source;	/* the source it runs on; 0 if unknown */
	gboolean	 finished;	/* the loader job ended; kept while a lookup is on its way */
	GPtrArray	*keys;		/* (element-type GRefString), what the user asked for */
	GHashTable	*ops;		/* GRefString key → GsOpState */
} GsJobRecord;

/* The end of a job, as a commit tells the views of it (GsChangeset.ended):
 * by then the job may be gone from the table, as one which settles at its
 * end is removed. Immutable once published. */
typedef struct {
	guint64		 id;
	GsJobKind	 kind;
	GPtrArray	*keys;		/* (element-type GRefString), the job's */
	GsJobOutcome	 outcome;
	GError		*error;		/* (owned) (nullable), with GS_JOB_OUTCOME_FAILED */
	GObject		*plugin_job;	/* (owned) (nullable), the loader's job which ran it,
					 * which its error is claimed with; opaque to the
					 * reducer */
} GsJobEnd;

GsJobEnd	*gs_job_end_new		(const GsJobRecord	*job,
					 GsJobOutcome		 outcome,
					 const GError		*error,
					 GObject		*plugin_job);
void		 gs_job_end_free	(GsJobEnd		*end);

GsJobRecord	*gs_job_record_new	(guint64		 id,
					 GsJobKind		 kind,
					 GsJobStatus		 status,
					 guint			 source,
					 GPtrArray		*keys);
GsJobRecord	*gs_job_record_copy	(const GsJobRecord	*job);
GsJobRecord	*gs_job_record_ref	(GsJobRecord		*job);
void		 gs_job_record_unref	(GsJobRecord		*job);
const GsOpState	*gs_job_record_get_op	(const GsJobRecord	*job,
					 GRefString		*key);
void		 gs_job_record_set_op	(GsJobRecord		*job,
					 GRefString		*key,
					 const GsOpState	*op);
gboolean	 gs_job_record_has_key	(const GsJobRecord	*job,
					 GRefString		*key);
gboolean	 gs_job_record_is_settled	(const GsJobRecord	*job);
gboolean	 gs_job_record_op_shows	(const GsJobRecord	*job,
					 const GsOpState	*op);
gboolean	 gs_job_record_op_is_done	(const GsOpState	*op);

GsOpType	 gs_op_type_for_job_kind	(GsJobKind		 kind);
gboolean	 gs_job_kind_changes_installation	(GsJobKind	 kind);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsJobRecord, gs_job_record_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsJobEnd, gs_job_end_free)

G_END_DECLS
