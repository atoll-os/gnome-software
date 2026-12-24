/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2015 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gtk/gtk.h>
#include <libsoup/soup.h>

#include "gnome-software-private.h"

#ifdef ENABLE_UI_TRACE
#include <json-glib/json-glib.h>
#endif

G_BEGIN_DECLS

#define GS_TYPE_SCREENSHOT_IMAGE (gs_screenshot_image_get_type ())

G_DECLARE_FINAL_TYPE (GsScreenshotImage, gs_screenshot_image, GS, SCREENSHOT_IMAGE, GtkWidget)

#define GS_IMAGE_LARGE_HEIGHT		423
#define GS_IMAGE_LARGE_WIDTH		752
#define GS_IMAGE_NORMAL_HEIGHT		351
#define GS_IMAGE_NORMAL_WIDTH		624

/* the margins around the image in the carousel, from style.css */
#define GS_IMAGE_MARGIN_HEIGHT		18
#define GS_IMAGE_MARGIN_WIDTH		12

GtkWidget	*gs_screenshot_image_new		(SoupSession		*session);

void		 gs_screenshot_image_set_screenshot	(GsScreenshotImage	*ssimg,
							 AsScreenshot		*screenshot);
void		 gs_screenshot_image_set_size		(GsScreenshotImage	*ssimg,
							 guint			 width,
							 guint			 height);
void		 gs_screenshot_image_set_fit_width	(GsScreenshotImage	*ssimg);
gint		 gs_screenshot_image_get_height_for_width (GsScreenshotImage	*ssimg,
							 gint			 width);
void		 gs_screenshot_image_load_async		(GsScreenshotImage	*ssimg,
							 GCancellable		*cancellable);
void		 gs_screenshot_image_set_decode		(GsScreenshotImage	*ssimg,
							 gboolean		 decode);
AsScreenshot	*gs_screenshot_image_get_screenshot	(GsScreenshotImage	*ssimg);
GtkWidget	*gs_screenshot_image_get_picture	(GsScreenshotImage	*ssimg);
GdkTexture	*gs_screenshot_image_get_texture	(GsScreenshotImage	*ssimg);
void		 gs_screenshot_image_set_placeholder	(GsScreenshotImage	*ssimg,
							 GdkTexture		*placeholder);
void		 gs_screenshot_image_set_zoomable	(GsScreenshotImage	*ssimg);
gdouble		 gs_screenshot_image_get_zoom		(GsScreenshotImage	*ssimg);
void		 gs_screenshot_image_zoom_by		(GsScreenshotImage	*ssimg,
							 gint			 steps);
void		 gs_screenshot_image_reset_zoom		(GsScreenshotImage	*ssimg,
							 gboolean		 animate);
gboolean	 gs_screenshot_image_is_showing		(GsScreenshotImage	*ssimg);
void		 gs_screenshot_image_set_description	(GsScreenshotImage	*ssimg,
							 const gchar		*description);

#ifdef ENABLE_UI_TRACE
void		 gs_screenshot_image_describe_ui	(GsScreenshotImage	*ssimg,
							 JsonBuilder		*builder);
#endif

G_END_DECLS
