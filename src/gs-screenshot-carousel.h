/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2021 Adrien Plazas <adrien.plazas@puri.sm>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <adwaita.h>
#include <appstream.h>
#include <gtk/gtk.h>

#ifdef ENABLE_UI_TRACE
#include <json-glib/json-glib.h>
#endif

G_BEGIN_DECLS

#define GS_TYPE_SCREENSHOT_CAROUSEL (gs_screenshot_carousel_get_type ())

G_DECLARE_FINAL_TYPE (GsScreenshotCarousel, gs_screenshot_carousel, GS, SCREENSHOT_CAROUSEL, GtkWidget)

void			 gs_screenshot_carousel_load_screenshots	(GsScreenshotCarousel *self,
									 GPtrArray            *screenshots,
									 AsComponentKind       kind,
									 gboolean              is_online,
									 GCancellable         *cancellable);
gboolean		 gs_screenshot_carousel_get_has_screenshots	(GsScreenshotCarousel *self);
guint			 gs_screenshot_carousel_get_page		(GsScreenshotCarousel *self);
void			 gs_screenshot_carousel_set_page		(GsScreenshotCarousel *self,
									 guint                 page);
AsScreenshot		*gs_screenshot_carousel_get_screenshot		(GsScreenshotCarousel *self);
GtkWidget		*gs_screenshot_carousel_get_image		(GsScreenshotCarousel *self);
guint			 gs_screenshot_carousel_get_n_pages		(GsScreenshotCarousel *self);
void			 gs_screenshot_carousel_set_placeholders	(GsScreenshotCarousel *self,
									 GsScreenshotCarousel *from);
gboolean		 gs_screenshot_carousel_get_zoomed		(GsScreenshotCarousel *self);
void			 gs_screenshot_carousel_navigate		(GsScreenshotCarousel   *self,
									 AdwNavigationDirection  direction);

#ifdef ENABLE_UI_TRACE
void			 gs_screenshot_carousel_describe_ui		(GsScreenshotCarousel *self,
									 JsonBuilder          *builder);
gboolean		 gs_screenshot_carousel_click_ui		(GsScreenshotCarousel *self,
									 const gchar          *button);
#endif

G_END_DECLS
