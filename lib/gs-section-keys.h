/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * The keys a list with leaving rows shows (ARCHITECTURE.md, 9.6): the
 * current keys, and the keys which left while their rows slide shut, each
 * after the key it followed. Pure, so every order of events can be tested.
 *
 * The shown keys are unique, contain the current keys in their order, and
 * are exactly the current keys and the leaving ones. A key which comes back
 * while its row slides shut stays leaving: it is shown once, by that row,
 * until gs_section_keys_row_gone(), which then asks for a new row.
 */
typedef struct _GsSectionKeys GsSectionKeys;

GsSectionKeys	*gs_section_keys_new		(void);
void		 gs_section_keys_free		(GsSectionKeys	 *self);

void		 gs_section_keys_set		(GsSectionKeys	 *self,
						 GRefString	**keys,
						 guint		  n_keys,
						 GPtrArray	 *out_leaving);
gboolean	 gs_section_keys_row_gone	(GsSectionKeys	 *self,
						 GRefString	 *key,
						 GPtrArray	 *out_without);

GRefString	**gs_section_keys_get_shown	(GsSectionKeys	 *self,
						 guint		 *out_n_keys);
GRefString	**gs_section_keys_get_current	(GsSectionKeys	 *self,
						 guint		 *out_n_keys);
gboolean	 gs_section_keys_is_current	(GsSectionKeys	 *self,
						 GRefString	 *key);
gboolean	 gs_section_keys_is_shown	(GsSectionKeys	 *self,
						 GRefString	 *key);
gboolean	 gs_section_keys_is_leaving	(GsSectionKeys	 *self,
						 GRefString	 *key);
gboolean	 gs_section_keys_check		(GsSectionKeys	 *self,
						 gchar		**out_problem);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (GsSectionKeys, gs_section_keys_free)

G_END_DECLS
