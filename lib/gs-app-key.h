/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <appstream.h>
#include <glib.h>

#include "gs-app.h"

G_BEGIN_DECLS

/*
 * A key identifies an app in the store: its complete unique ID
 * ("scope/bundle-kind/origin/id/branch", as gs_utils_build_unique_id()
 * builds it), interned with g_ref_string_new_intern(). Two keys are equal
 * if and only if their pointers are equal, so they hash with
 * g_direct_hash(). Interning is safe from any thread.
 *
 * The key of an object is its unique ID when its key was first asked for,
 * and stays its key while it lives, though a refine may change its unique
 * ID later (ARCHITECTURE.md, 5.1). A new object takes the key of its
 * unique ID at that time, so objects with the same unique ID share a key.
 *
 * A key has no wildcard parts: a wildcard app is a request, not an app, and
 * gets no key.
 */

GRefString	*gs_app_key_new		(AsComponentScope	 scope,
					 AsBundleKind		 bundle_kind,
					 const gchar		*origin,
					 const gchar		*id,
					 const gchar		*branch);
GRefString	*gs_app_key_for_app	(GsApp			*app);

G_END_DECLS
