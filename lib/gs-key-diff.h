/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * The keyed diff (ARCHITECTURE.md, section 9.2): the splices that turn one
 * list of keys into another, for a list model to emit as items-changed.
 *
 * A splice removes @removed items at @position and inserts @added items in
 * their place, taken from the new keys starting at @new_index. Splices are
 * applied in order; each @position is valid in the list the splices before
 * it left.
 */
typedef struct {
	guint	position;
	guint	removed;
	guint	new_index;
	guint	added;
} GsSplice;

void	gs_key_diff	(GRefString	**old,
			 guint		  n_old,
			 GRefString	**new,
			 guint		  n_new,
			 GArray		 *splices);
gboolean gs_keys_equal	(GRefString	**a,
			 guint		  n_a,
			 GRefString	**b,
			 guint		  n_b);

G_END_DECLS
