/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 The Atoll authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>
#include <glib-object.h>

G_BEGIN_DECLS

#define GS_TYPE_PLUGIN_ATOLL_UPDATES (gs_plugin_atoll_updates_get_type ())

G_DECLARE_FINAL_TYPE (GsPluginAtollUpdates, gs_plugin_atoll_updates, GS, PLUGIN_ATOLL_UPDATES, GsPlugin)

G_END_DECLS
