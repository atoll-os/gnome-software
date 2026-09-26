/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

#include "gs-store.h"

G_BEGIN_DECLS

/*
 * Runs the store's commands (ARCHITECTURE.md, 8.2): the edge where the
 * reducer's decisions become loader jobs. An operation job runs on the
 * objects the plugins last returned for its keys, observed so that what the
 * plugin does to them comes back to the store as job messages.
 */

typedef struct _GsStoreRunner GsStoreRunner;

GsStoreRunner	*gs_store_runner_new	(GsPluginLoader	*plugin_loader,
					 GsStore	*store);
void		 gs_store_runner_free	(GsStoreRunner	*runner);
void		 gs_store_runner_load_offline_queue	(GsStoreRunner	*runner);
gchar		**gs_store_runner_parse_offline_queue	(const gchar	*contents,
							 gboolean	 legacy);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsStoreRunner, gs_store_runner_free)

G_END_DECLS
