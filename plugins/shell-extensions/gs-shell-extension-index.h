/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* The one tier the catalogue defines so far: releases mirrored from
 * extensions.gnome.org, reviewed there and nowhere else. */
#define GS_SHELL_EXTENSION_TIER_EGO_MIRROR "ego-mirror"

typedef struct {
	gchar *uuid;
	gchar *name;
	gchar *summary;
	gchar *description;
	gchar *creator;
	gchar *homepage;	/* (nullable) */
	gchar *link;		/* (nullable), the page at the origin */
	gchar *tier;
	gint64 version;		/* of the newest release for this Shell */
	guint64 size;		/* of that release's package */
	gchar *license;		/* (nullable), SPDX expression of that release */
} GsShellExtensionEntry;

typedef struct {
	gint64 serial;
	GDateTime *expires_at;
	GPtrArray *entries;	/* (element-type GsShellExtensionEntry) */
} GsShellExtensionIndex;

gboolean		 gs_shell_extension_key_is_valid	(const gchar	 *public_key_b64);
gboolean		 gs_shell_extension_index_verify	(GBytes		 *index,
								 GBytes		 *signature_b64,
								 const gchar	 *public_key_b64,
								 GError		**error);
GsShellExtensionIndex	*gs_shell_extension_index_parse		(GBytes		 *index,
								 const gchar	 *shell_major,
								 GDateTime	 *now,
								 GError		**error);
gboolean		 gs_shell_extension_index_check_serial	(const gchar	 *serials_path,
								 const gchar	 *url,
								 gint64		  serial,
								 GError		**error);
void			 gs_shell_extension_index_free		(GsShellExtensionIndex *index);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsShellExtensionIndex, gs_shell_extension_index_free)

G_END_DECLS
