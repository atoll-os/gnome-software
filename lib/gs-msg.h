/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

#include "gs-app-record.h"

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
	GS_MSG_SOURCE_CHANGED,	/* a source's metadata or installation changed */
} GsMsgType;

/* What changed in a source; a bitfield. */
typedef enum {
	GS_SOURCE_CHANGED_META		= 1 << 0,
	GS_SOURCE_CHANGED_INSTALL	= 1 << 1,
} GsSourceChanged;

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
			gchar *query;		/* (owned), the query's canonical description */
			GPtrArray *keys;	/* (element-type GRefString) (owned) */
			gboolean installed;	/* whether the query lists installed apps */
		} result;
		struct {
			GsSourceChanged what;
		} source_changed;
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
GsMsg	*gs_msg_new_source_changed	(GsSourceId	 source,
					 GsSourceChanged what);
GsMsg	*gs_msg_ref			(GsMsg		*msg);
void	 gs_msg_unref			(GsMsg		*msg);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsMsg, gs_msg_unref)

G_END_DECLS
