/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/*
 * A list model over the keys of a result set (ARCHITECTURE.md, section
 * 9.1). It stores keys, not items: an item is made by the item function
 * only when GTK asks for its position. Changing the keys emits the minimal
 * items-changed of the keyed diff (section 9.2).
 */

#define GS_TYPE_RESULT_MODEL (gs_result_model_get_type ())

G_DECLARE_FINAL_TYPE (GsResultModel, gs_result_model, GS, RESULT_MODEL, GObject)

/**
 * GsResultModelItemFunc:
 * @key: the key of the item
 * @user_data: the data passed to gs_result_model_new()
 *
 * Makes the item shown for @key.
 *
 * Returns: (transfer full): an item of the model's item type
 */
typedef GObject *(*GsResultModelItemFunc) (GRefString	*key,
					   gpointer	 user_data);

GsResultModel	*gs_result_model_new		(GType			 item_type,
						 GsResultModelItemFunc	 item_func,
						 gpointer		 user_data,
						 GDestroyNotify		 user_data_free);
void		 gs_result_model_set_keys	(GsResultModel		*self,
						 GRefString		**keys,
						 guint			 n_keys);
GRefString	*gs_result_model_get_key	(GsResultModel		*self,
						 guint			 position);

G_END_DECLS
