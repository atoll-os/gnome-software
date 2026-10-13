/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2015-2017 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "gs-page.h"

G_BEGIN_DECLS

#define GS_TYPE_CATEGORY_PAGE (gs_category_page_get_type ())

G_DECLARE_FINAL_TYPE (GsCategoryPage, gs_category_page, GS, CATEGORY_PAGE, GsPage)

void		 gs_category_page_set_category	(GsCategoryPage		*self,
						 GsCategory		*category);
GsCategory	*gs_category_page_get_category	(GsCategoryPage		*self);
void		 gs_category_page_prefetch	(GsCategoryPage		*self);
GsAppQuery	*gs_category_page_new_main_query	(GsPage			*page,
							 GsCategory		*subcategory);

#ifdef ENABLE_UI_TRACE
void		 gs_category_page_describe_ui	(GsCategoryPage		*self,
						 JsonBuilder		*builder);
void		 gs_category_page_scroll_ui	(GsCategoryPage		*self,
						 gdouble		 value);
gboolean	 gs_category_page_focus_ui	(GsCategoryPage		*self);
GsApp		*gs_category_page_find_app_ui	(GsCategoryPage		*self,
						 const gchar		*id);
#endif

G_END_DECLS
