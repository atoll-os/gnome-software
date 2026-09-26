/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib-object.h>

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

G_END_DECLS
