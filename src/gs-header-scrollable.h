/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define GS_TYPE_HEADER_SCROLLABLE (gs_header_scrollable_get_type ())

G_DECLARE_FINAL_TYPE (GsHeaderScrollable, gs_header_scrollable, GS, HEADER_SCROLLABLE, GtkWidget)

GtkWidget	*gs_header_scrollable_new		(void);

GtkWidget	*gs_header_scrollable_get_header	(GsHeaderScrollable	*self);
void		 gs_header_scrollable_set_header	(GsHeaderScrollable	*self,
							 GtkWidget		*header);
GtkWidget	*gs_header_scrollable_get_child		(GsHeaderScrollable	*self);
void		 gs_header_scrollable_set_child		(GsHeaderScrollable	*self,
							 GtkWidget		*child);

G_END_DECLS
