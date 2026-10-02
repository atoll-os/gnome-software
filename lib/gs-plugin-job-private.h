/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2017 Richard Hughes <richard@hughsie.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib-object.h>

#include "gs-plugin-job.h"

G_BEGIN_DECLS

gchar			*gs_plugin_job_to_string		(GsPluginJob	*self);
void			 gs_plugin_job_cancel			(GsPluginJob	*self);

/* What the store learns from a job (ARCHITECTURE.md, 11.1). */
typedef enum {
	GS_PLUGIN_JOB_STORE_POST_ALL,		/* its apps' facts, and a list's result */
	GS_PLUGIN_JOB_STORE_POST_KEYS_ONLY,	/* a list's result and its objects, no facts */
	GS_PLUGIN_JOB_STORE_POST_NOTHING,
} GsPluginJobStorePosting;

void			 gs_plugin_job_set_store_posting	(GsPluginJob		*self,
								 GsPluginJobStorePosting posting);
GsPluginJobStorePosting	 gs_plugin_job_get_store_posting	(GsPluginJob		*self);
void			 gs_plugin_job_set_store_query		(GsPluginJob		*self,
								 const gchar		*query);
const gchar		*gs_plugin_job_get_store_query		(GsPluginJob		*self);
void			 gs_plugin_job_set_store_need		(GsPluginJob		*self,
								 GRefString		*key,
								 guint64		 serial);
GRefString		*gs_plugin_job_get_store_need		(GsPluginJob		*self,
								 guint64		*out_serial);

G_END_DECLS
