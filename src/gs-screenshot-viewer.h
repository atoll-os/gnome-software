/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <adwaita.h>
#include <appstream.h>

#include "gs-screenshot-carousel.h"

#ifdef ENABLE_UI_TRACE
#include <json-glib/json-glib.h>
#endif

G_BEGIN_DECLS

#define GS_TYPE_SCREENSHOT_VIEWER (gs_screenshot_viewer_get_type ())

G_DECLARE_FINAL_TYPE (GsScreenshotViewer, gs_screenshot_viewer, GS, SCREENSHOT_VIEWER, AdwBreakpointBin)

GtkWidget	*gs_screenshot_viewer_new	(GPtrArray		*screenshots,
						 guint			 page);
void		 gs_screenshot_viewer_present	(GsScreenshotViewer	*self,
						 GsScreenshotCarousel	*from);
void		 gs_screenshot_viewer_close	(GsScreenshotViewer	*self);

#ifdef ENABLE_UI_TRACE
void		 gs_screenshot_viewer_describe_ui	(GsScreenshotViewer	*self,
							 JsonBuilder		*builder);
gboolean	 gs_screenshot_viewer_click_ui		(GsScreenshotViewer	*self,
							 const gchar		*button);
#endif

G_END_DECLS
