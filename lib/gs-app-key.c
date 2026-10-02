/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-app-key.h"
#include "gs-app-private.h"
#include "gs-utils.h"

/**
 * gs_app_key_new:
 * @scope: the app's scope
 * @bundle_kind: the app's bundle kind
 * @origin: (nullable): the app's origin
 * @id: the app's ID
 * @branch: (nullable): the app's branch
 *
 * Builds the key of the app with these unique ID parts.
 *
 * Returns: (transfer full): the interned key
 */
GRefString *
gs_app_key_new (AsComponentScope  scope,
		AsBundleKind      bundle_kind,
		const gchar      *origin,
		const gchar      *id,
		const gchar      *branch)
{
	g_autofree gchar *unique_id = NULL;

	g_return_val_if_fail (id != NULL, NULL);

	unique_id = gs_utils_build_unique_id (scope, bundle_kind, origin, id, branch);
	return g_ref_string_new_intern (unique_id);
}

/**
 * gs_app_key_for_app:
 * @app: a #GsApp
 *
 * Gets the key of @app: its unique ID when its key was first asked for,
 * which stays its key while it lives (ARCHITECTURE.md, 5.1).
 *
 * Returns: (transfer full) (nullable): the interned key, or %NULL for an app
 *   without an ID or a wildcard app
 */
GRefString *
gs_app_key_for_app (GsApp *app)
{
	g_return_val_if_fail (GS_IS_APP (app), NULL);

	if (gs_app_has_quirk (app, GS_APP_QUIRK_IS_WILDCARD))
		return NULL;
	return gs_app_dup_key (app);
}
