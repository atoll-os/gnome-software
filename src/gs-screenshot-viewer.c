/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-screenshot-viewer
 * @short_description: A dialog showing the screenshots of an app enlarged
 *
 * #GsScreenshotViewer shows screenshots as large as the window allows, from
 * the largest image each has, in a carousel which the arrow keys move.
 * Clicking the screenshot shown in a #GsScreenshotCarousel opens it.
 */

#include "config.h"

#include <glib/gi18n.h>

#include "gs-screenshot-carousel.h"
#include "gs-screenshot-viewer.h"

struct _GsScreenshotViewer
{
	AdwDialog	 parent_instance;

	GtkWidget	*carousel;
};

G_DEFINE_TYPE (GsScreenshotViewer, gs_screenshot_viewer, ADW_TYPE_DIALOG)

/* The title is the caption of the screenshot shown */
static void
gs_screenshot_viewer_notify_page_cb (GsScreenshotViewer *self)
{
	AsScreenshot *ss = gs_screenshot_carousel_get_screenshot (GS_SCREENSHOT_CAROUSEL (self->carousel));
	const gchar *caption = (ss != NULL) ? as_screenshot_get_caption (ss) : NULL;

	adw_dialog_set_title (ADW_DIALOG (self),
			      (caption != NULL && *caption != '\0') ? caption : _("Screenshots"));
}

static gboolean
gs_screenshot_viewer_navigate_cb (GtkWidget *widget,
				  GVariant  *args,
				  gpointer   user_data)
{
	GsScreenshotViewer *self = GS_SCREENSHOT_VIEWER (widget);
	gboolean forward = g_variant_get_boolean (args);

	/* the carousel runs from right to left in a right-to-left language */
	if (gtk_widget_get_direction (widget) == GTK_TEXT_DIR_RTL)
		forward = !forward;

	gs_screenshot_carousel_navigate (GS_SCREENSHOT_CAROUSEL (self->carousel),
					 forward ? ADW_NAVIGATION_DIRECTION_FORWARD : ADW_NAVIGATION_DIRECTION_BACK);
	return TRUE;
}

static void
gs_screenshot_viewer_class_init (GsScreenshotViewerClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	g_type_ensure (GS_TYPE_SCREENSHOT_CAROUSEL);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-screenshot-viewer.ui");
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, carousel);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_notify_page_cb);

	gtk_widget_class_add_binding (widget_class, GDK_KEY_Left, 0, gs_screenshot_viewer_navigate_cb, "b", FALSE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_Left, 0, gs_screenshot_viewer_navigate_cb, "b", FALSE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_Right, 0, gs_screenshot_viewer_navigate_cb, "b", TRUE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_Right, 0, gs_screenshot_viewer_navigate_cb, "b", TRUE);
}

static void
gs_screenshot_viewer_init (GsScreenshotViewer *self)
{
	gtk_widget_init_template (GTK_WIDGET (self));
}

/**
 * gs_screenshot_viewer_new:
 * @screenshots: (element-type AsScreenshot): the screenshots, in the order
 *   to show them
 * @page: the index of the one to show first
 *
 * Creates a viewer for @screenshots, which shows the one at @page.
 *
 * Returns: (transfer floating): a new #GsScreenshotViewer
 */
GtkWidget *
gs_screenshot_viewer_new (GPtrArray *screenshots,
			  guint      page)
{
	GsScreenshotViewer *self;

	g_return_val_if_fail (screenshots != NULL, NULL);

	self = g_object_new (GS_TYPE_SCREENSHOT_VIEWER, NULL);

	/* as online, so that no screenshot is left out; one which cannot be
	 * loaded says so, and the others keep their place */
	gs_screenshot_carousel_load_screenshots (GS_SCREENSHOT_CAROUSEL (self->carousel), screenshots,
						 AS_COMPONENT_KIND_DESKTOP_APP, TRUE, NULL);
	gtk_widget_set_visible (self->carousel, TRUE);
	gs_screenshot_carousel_set_page (GS_SCREENSHOT_CAROUSEL (self->carousel), page);
	gs_screenshot_viewer_notify_page_cb (self);

	return GTK_WIDGET (self);
}

/**
 * gs_screenshot_viewer_present:
 * @self: a #GsScreenshotViewer
 * @parent: the widget to present the viewer over
 *
 * Presents the viewer as large as the window of @parent.
 */
void
gs_screenshot_viewer_present (GsScreenshotViewer *self,
			      GtkWidget          *parent)
{
	GtkRoot *root;

	g_return_if_fail (GS_IS_SCREENSHOT_VIEWER (self));
	g_return_if_fail (GTK_IS_WIDGET (parent));

	/* a floating dialog keeps a margin to the edges of the window */
	root = gtk_widget_get_root (parent);
	if (root != NULL) {
		adw_dialog_set_content_width (ADW_DIALOG (self), gtk_widget_get_width (GTK_WIDGET (root)));
		adw_dialog_set_content_height (ADW_DIALOG (self), gtk_widget_get_height (GTK_WIDGET (root)));
	}

	adw_dialog_present (ADW_DIALOG (self), parent);
}

#ifdef ENABLE_UI_TRACE
/* Adds what the viewer shows to the object being built, for the UI trace of
 * the flow tests */
void
gs_screenshot_viewer_describe_ui (GsScreenshotViewer *self,
				  JsonBuilder        *builder)
{
	json_builder_set_member_name (builder, "title");
	json_builder_add_string_value (builder, adw_dialog_get_title (ADW_DIALOG (self)));
	gs_screenshot_carousel_describe_ui (GS_SCREENSHOT_CAROUSEL (self->carousel), builder);
}

gboolean
gs_screenshot_viewer_click_ui (GsScreenshotViewer *self,
			       const gchar        *button)
{
	if (g_strcmp0 (button, "close") == 0)
		return adw_dialog_close (ADW_DIALOG (self));
	return gs_screenshot_carousel_click_ui (GS_SCREENSHOT_CAROUSEL (self->carousel), button);
}
#endif  /* ENABLE_UI_TRACE */
