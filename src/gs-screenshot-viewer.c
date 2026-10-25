/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-screenshot-viewer
 * @short_description: The screenshots of an app enlarged over the window
 *
 * #GsScreenshotViewer shows screenshots over the whole window, from the
 * largest image each has, in a carousel which the arrow keys move, and lets
 * the user zoom into them. Clicking the screenshot shown in a
 * #GsScreenshotCarousel opens it: the screenshot grows from where the
 * carousel shows it, and goes back there when the viewer is closed, with
 * Back, Escape or by swiping it up or down.
 *
 * The design follows the media viewers of Fractal and Tuba, which GNOME's
 * designers named for it in GNOME Software's issue #313.
 */

#include "config.h"

#include <glib/gi18n.h>
#include <math.h>

#include "gs-screenshot-image.h"
#include "gs-screenshot-viewer.h"
#include "gs-shell.h"

#define ANIMATION_MS		250
#define SWIPE_CANCEL_MS		400
/* the progress at which the source has faded out, as in Tuba */
#define CROSS_FADE_END		0.3f
/* the page shows through on a large window; on a small one the screenshot
 * covers most of it anyway */
#define BACKGROUND_ALPHA	0.85

struct _GsScreenshotViewer
{
	AdwBreakpointBin	 parent_instance;

	GtkWidget		*button_back;
	GtkWidget		*button_zoom_in;
	GtkWidget		*button_zoom_out;
	GtkWidget		*caption_label;
	GtkWidget		*caption_revealer;
	GtkWidget		*carousel;
	GtkWidget		*zoom_reset_revealer;

	gboolean		 opaque;

	/* the carousel the viewer was opened from, and the picture there it
	 * grows from and goes back to, hidden meanwhile */
	GsScreenshotCarousel	*from;  /* (nullable) (weak) */
	GtkWidget		*source;  /* (nullable) (weak) */
	GdkTexture		*source_texture;  /* (owned) (nullable) */
	graphene_rect_t		 source_bounds;  /* last known */
	gboolean		 reduce_motion;

	/* 0 shows the source, 1 the viewer */
	AdwAnimation		*animation;  /* (owned) (nullable) */
	gdouble			 progress;
	gboolean		 closing;

	AdwSwipeTracker		*swipe_tracker;  /* (owned) */
	AdwAnimation		*swipe_animation;  /* (owned) (nullable) */
	gdouble			 swipe_progress;  /* -1 to 1, the screenshot moved up or down */
};

static void gs_screenshot_viewer_swipeable_init (AdwSwipeableInterface *iface);

G_DEFINE_TYPE_WITH_CODE (GsScreenshotViewer, gs_screenshot_viewer, ADW_TYPE_BREAKPOINT_BIN,
			 G_IMPLEMENT_INTERFACE (ADW_TYPE_SWIPEABLE, gs_screenshot_viewer_swipeable_init))

enum {
	SIGNAL_CLOSED,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

static GsScreenshotImage *
gs_screenshot_viewer_get_image (GsScreenshotViewer *self)
{
	GtkWidget *image = gs_screenshot_carousel_get_image (GS_SCREENSHOT_CAROUSEL (self->carousel));

	return (image != NULL) ? GS_SCREENSHOT_IMAGE (image) : NULL;
}

/* The caption of the screenshot shown is shown below it */
static void
gs_screenshot_viewer_notify_page_cb (GsScreenshotViewer *self)
{
	AsScreenshot *ss = gs_screenshot_carousel_get_screenshot (GS_SCREENSHOT_CAROUSEL (self->carousel));
	const gchar *caption = (ss != NULL) ? as_screenshot_get_caption (ss) : NULL;
	gboolean has_caption = caption != NULL && *caption != '\0';

	if (has_caption)
		gtk_label_set_label (GTK_LABEL (self->caption_label), caption);
	gtk_revealer_set_reveal_child (GTK_REVEALER (self->caption_revealer), has_caption);
}

/* A zoomed screenshot is moved by a swipe, rather than closed */
static void
gs_screenshot_viewer_notify_zoomed_cb (GsScreenshotViewer *self)
{
	gboolean zoomed = gs_screenshot_carousel_get_zoomed (GS_SCREENSHOT_CAROUSEL (self->carousel));

	gtk_revealer_set_reveal_child (GTK_REVEALER (self->zoom_reset_revealer), zoomed);
	gtk_widget_set_sensitive (self->button_zoom_out, zoomed);
	adw_swipe_tracker_set_enabled (self->swipe_tracker, !zoomed && !self->closing);
}

static void
gs_screenshot_viewer_zoom_in_cb (GsScreenshotViewer *self)
{
	GsScreenshotImage *image = gs_screenshot_viewer_get_image (self);

	if (image != NULL)
		gs_screenshot_image_zoom_by (image, 1);
}

static void
gs_screenshot_viewer_zoom_out_cb (GsScreenshotViewer *self)
{
	GsScreenshotImage *image = gs_screenshot_viewer_get_image (self);

	if (image != NULL)
		gs_screenshot_image_zoom_by (image, -1);
}

static void
gs_screenshot_viewer_zoom_reset_cb (GsScreenshotViewer *self)
{
	GsScreenshotImage *image = gs_screenshot_viewer_get_image (self);

	if (image != NULL)
		gs_screenshot_image_reset_zoom (image, TRUE);
}

static void
gs_screenshot_viewer_breakpoint_apply_cb (GsScreenshotViewer *self)
{
	self->opaque = TRUE;
	gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
gs_screenshot_viewer_breakpoint_unapply_cb (GsScreenshotViewer *self)
{
	self->opaque = FALSE;
	gtk_widget_queue_draw (GTK_WIDGET (self));
}

/* The source and the viewer */

static void
gs_screenshot_viewer_set_source (GsScreenshotViewer *self,
				 GtkWidget          *source)
{
	if (self->source == source)
		return;

	if (self->source != NULL) {
		gtk_widget_set_opacity (self->source, 1.0);
		g_object_remove_weak_pointer (G_OBJECT (self->source), (gpointer *) &self->source);
	}
	self->source = source;
	if (self->source != NULL)
		g_object_add_weak_pointer (G_OBJECT (self->source), (gpointer *) &self->source);
}

/* What @widget draws, as a texture, to draw it where it moves to */
static GdkTexture *
gs_screenshot_viewer_render_widget (GtkWidget *widget)
{
	g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new (widget);
	g_autoptr(GtkSnapshot) snapshot = gtk_snapshot_new ();
	g_autoptr(GskRenderNode) node = NULL;
	GtkNative *native = gtk_widget_get_native (widget);

	gdk_paintable_snapshot (paintable, snapshot,
				gdk_paintable_get_intrinsic_width (paintable),
				gdk_paintable_get_intrinsic_height (paintable));
	node = gtk_snapshot_free_to_node (g_steal_pointer (&snapshot));
	if (node == NULL || native == NULL)
		return NULL;
	return gsk_renderer_render_texture (gtk_native_get_renderer (native), node, NULL);
}

/* Takes the picture which the screenshot shown in @from draws as the place
 * to grow from or go back to, and hides it while the viewer is over it */
static void
gs_screenshot_viewer_take_source (GsScreenshotViewer   *self,
				  GsScreenshotCarousel *from)
{
	GtkWidget *image = gs_screenshot_carousel_get_image (from);
	GtkWidget *source = NULL;

	g_clear_object (&self->source_texture);
	if (image != NULL)
		source = gs_screenshot_image_get_picture (GS_SCREENSHOT_IMAGE (image));
	if (source == NULL)
		source = image;
	gs_screenshot_viewer_set_source (self, source);
	if (source == NULL || !gtk_widget_get_mapped (source))
		return;

	if (!gtk_widget_compute_bounds (source, GTK_WIDGET (self), &self->source_bounds))
		return;
	if (!self->reduce_motion)
		self->source_texture = gs_screenshot_viewer_render_widget (source);
	gtk_widget_set_opacity (source, 0.0);
}

static void
gs_screenshot_viewer_animation_cb (gdouble             value,
				   GsScreenshotViewer *self)
{
	self->progress = value;
	gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
gs_screenshot_viewer_closed_cb (GsScreenshotViewer *self)
{
	g_autoptr(GsScreenshotViewer) keep = g_object_ref (self);
	GtkWidget *image = (self->from != NULL) ? gs_screenshot_carousel_get_image (self->from) : NULL;

	gs_screenshot_viewer_set_source (self, NULL);
	g_signal_emit (self, signals[SIGNAL_CLOSED], 0);

	/* the focus goes back to the screenshot the viewer closed on */
	if (image != NULL && gtk_widget_get_focusable (image))
		gtk_widget_grab_focus (image);
}

static void
gs_screenshot_viewer_animate (GsScreenshotViewer *self,
			      gdouble             to)
{
	AdwAnimationTarget *target;

	if (self->animation != NULL)
		adw_animation_pause (self->animation);
	g_clear_object (&self->animation);

	target = adw_callback_animation_target_new ((AdwAnimationTargetFunc) gs_screenshot_viewer_animation_cb,
						    self, NULL);
	self->animation = adw_timed_animation_new (GTK_WIDGET (self), self->progress, to, ANIMATION_MS, target);
	adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (self->animation), ADW_EASE_OUT_QUART);
	if (to == 0.0)
		g_signal_connect_object (self->animation, "done",
					 G_CALLBACK (gs_screenshot_viewer_closed_cb), self,
					 G_CONNECT_SWAPPED);
	adw_animation_play (self->animation);
}

/**
 * gs_screenshot_viewer_close:
 * @self: a #GsScreenshotViewer
 *
 * Closes the viewer: the screenshot goes back to its place in the carousel
 * it was opened from, which shows the screenshot the viewer showed. The
 * viewer emits #GsScreenshotViewer::closed once it is gone.
 */
void
gs_screenshot_viewer_close (GsScreenshotViewer *self)
{
	g_return_if_fail (GS_IS_SCREENSHOT_VIEWER (self));

	if (self->closing)
		return;
	self->closing = TRUE;
	gtk_widget_set_can_target (GTK_WIDGET (self), FALSE);
	adw_swipe_tracker_set_enabled (self->swipe_tracker, FALSE);

	if (self->from != NULL) {
		gs_screenshot_carousel_set_page (self->from,
						 gs_screenshot_carousel_get_page (GS_SCREENSHOT_CAROUSEL (self->carousel)));
		gs_screenshot_viewer_take_source (self, self->from);
	}

	gs_screenshot_viewer_animate (self, 0.0);
}

/* Fits a rectangle of the size ratio of @source into @area */
static void
gs_screenshot_viewer_fit (const graphene_rect_t *source,
			  const graphene_rect_t *area,
			  graphene_rect_t       *out)
{
	gfloat ratio = (source->size.height > 0.0f) ? source->size.width / source->size.height : 1.0f;
	gfloat width = area->size.width;
	gfloat height = area->size.height;

	if (height > 0.0f && width / height > ratio)
		width = height * ratio;
	else
		height = width / ratio;
	graphene_rect_init (out,
			    area->origin.x + (area->size.width - width) / 2.0f,
			    area->origin.y + (area->size.height - height) / 2.0f,
			    width, height);
}

static void
gs_screenshot_viewer_snapshot (GtkWidget   *widget,
			       GtkSnapshot *snapshot)
{
	GsScreenshotViewer *self = GS_SCREENSHOT_VIEWER (widget);
	gfloat width = gtk_widget_get_width (widget);
	gfloat height = gtk_widget_get_height (widget);
	gfloat progress = (gfloat) CLAMP (self->progress, 0.0, 1.0);
	gfloat swipe = (gfloat) self->swipe_progress;
	gfloat alpha = (self->opaque ? 1.0f : BACKGROUND_ALPHA) * progress * (1.0f - fabsf (swipe));
	graphene_rect_t source_bounds, target, now;
	gfloat scale;

	/* the background fades over the whole window, while the screenshot
	 * grows and follows a swipe */
	gtk_snapshot_append_color (snapshot, &(GdkRGBA) { 0.0f, 0.0f, 0.0f, alpha },
				   &GRAPHENE_RECT_INIT (0.0f, 0.0f, width, height));

	/* a screenshot swiped away goes back from where it was let go */
	gtk_snapshot_save (snapshot);
	gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT (0.0f, swipe * height * progress));

	if (progress >= 1.0f || self->source_texture == NULL) {
		gtk_snapshot_push_opacity (snapshot, progress);
		GTK_WIDGET_CLASS (gs_screenshot_viewer_parent_class)->snapshot (widget, snapshot);
		gtk_snapshot_pop (snapshot);
		gtk_snapshot_restore (snapshot);
		return;
	}

	/* the source picture moves from where it is to where the viewer shows
	 * it, and the viewer, scaled the same way, fades in over it */
	if (self->source == NULL ||
	    !gtk_widget_compute_bounds (self->source, widget, &source_bounds))
		source_bounds = self->source_bounds;
	gs_screenshot_viewer_fit (&source_bounds, &GRAPHENE_RECT_INIT (0.0f, 0.0f, width, height), &target);
	graphene_rect_interpolate (&source_bounds, &target, progress, &now);
	scale = (target.size.width > 0.0f) ? now.size.width / target.size.width : 1.0f;

	/* the source is a thumbnail of another size ratio than the image the
	 * viewer shows, so it is only seen at the start */
	gtk_snapshot_push_cross_fade (snapshot, MIN (1.0f, progress / CROSS_FADE_END));

	gtk_snapshot_save (snapshot);
	gtk_snapshot_translate (snapshot, &now.origin);
	gdk_paintable_snapshot (GDK_PAINTABLE (self->source_texture), snapshot,
				now.size.width, now.size.height);
	gtk_snapshot_restore (snapshot);
	gtk_snapshot_pop (snapshot);

	gtk_snapshot_save (snapshot);
	gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT (now.origin.x - target.origin.x * scale,
							       now.origin.y - target.origin.y * scale));
	gtk_snapshot_scale (snapshot, scale, scale);
	GTK_WIDGET_CLASS (gs_screenshot_viewer_parent_class)->snapshot (widget, snapshot);
	gtk_snapshot_restore (snapshot);
	gtk_snapshot_pop (snapshot);

	gtk_snapshot_restore (snapshot);
}

/* Swiping the screenshot up or down closes the viewer */

static gdouble
gs_screenshot_viewer_get_distance (AdwSwipeable *swipeable)
{
	return gtk_widget_get_height (GTK_WIDGET (swipeable));
}

static gdouble *
gs_screenshot_viewer_get_snap_points (AdwSwipeable *swipeable,
				      gint         *n_snap_points)
{
	gdouble *points = g_new (gdouble, 3);

	points[0] = -1.0;
	points[1] = 0.0;
	points[2] = 1.0;
	*n_snap_points = 3;
	return points;
}

static gdouble
gs_screenshot_viewer_get_progress (AdwSwipeable *swipeable)
{
	return GS_SCREENSHOT_VIEWER (swipeable)->swipe_progress;
}

static gdouble
gs_screenshot_viewer_get_cancel_progress (AdwSwipeable *swipeable)
{
	return 0.0;
}

static void
gs_screenshot_viewer_get_swipe_area (AdwSwipeable           *swipeable,
				     AdwNavigationDirection  navigation_direction,
				     gboolean                is_drag,
				     GdkRectangle           *rect)
{
	rect->x = 0;
	rect->y = 0;
	rect->width = gtk_widget_get_width (GTK_WIDGET (swipeable));
	rect->height = gtk_widget_get_height (GTK_WIDGET (swipeable));
}

static void
gs_screenshot_viewer_swipeable_init (AdwSwipeableInterface *iface)
{
	iface->get_distance = gs_screenshot_viewer_get_distance;
	iface->get_snap_points = gs_screenshot_viewer_get_snap_points;
	iface->get_progress = gs_screenshot_viewer_get_progress;
	iface->get_cancel_progress = gs_screenshot_viewer_get_cancel_progress;
	iface->get_swipe_area = gs_screenshot_viewer_get_swipe_area;
}

static void
gs_screenshot_viewer_set_swipe_progress (gdouble             value,
					 GsScreenshotViewer *self)
{
	self->swipe_progress = value;
	gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
gs_screenshot_viewer_prepare_swipe_cb (GsScreenshotViewer *self)
{
	if (self->swipe_animation != NULL)
		adw_animation_pause (self->swipe_animation);
}

static void
gs_screenshot_viewer_end_swipe_cb (GsScreenshotViewer *self,
				   gdouble             velocity,
				   gdouble             to)
{
	AdwAnimationTarget *target;

	if (to != 0.0) {
		gs_screenshot_viewer_close (self);
		return;
	}

	g_clear_object (&self->swipe_animation);
	target = adw_callback_animation_target_new ((AdwAnimationTargetFunc) gs_screenshot_viewer_set_swipe_progress,
						    self, NULL);
	self->swipe_animation = adw_timed_animation_new (GTK_WIDGET (self), self->swipe_progress, 0.0,
							 SWIPE_CANCEL_MS, target);
	adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (self->swipe_animation), ADW_EASE_OUT_CUBIC);
	adw_animation_play (self->swipe_animation);
}

/* Keys */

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

static gboolean
gs_screenshot_viewer_zoom_key_cb (GtkWidget *widget,
				  GVariant  *args,
				  gpointer   user_data)
{
	GsScreenshotViewer *self = GS_SCREENSHOT_VIEWER (widget);
	GsScreenshotImage *image = gs_screenshot_viewer_get_image (self);
	gint steps = g_variant_get_int32 (args);

	if (image == NULL)
		return TRUE;
	if (steps == 0)
		gs_screenshot_image_reset_zoom (image, TRUE);
	else
		gs_screenshot_image_zoom_by (image, steps);
	return TRUE;
}

/* Escape shows the whole screenshot first, then closes the viewer */
static gboolean
gs_screenshot_viewer_escape_cb (GtkWidget *widget,
				GVariant  *args,
				gpointer   user_data)
{
	GsScreenshotViewer *self = GS_SCREENSHOT_VIEWER (widget);
	GsScreenshotImage *image = gs_screenshot_viewer_get_image (self);

	if (image != NULL && gs_screenshot_image_get_zoom (image) > 1.0)
		gs_screenshot_image_reset_zoom (image, TRUE);
	else
		gs_screenshot_viewer_close (self);
	return TRUE;
}

static void
gs_screenshot_viewer_dispose (GObject *object)
{
	GsScreenshotViewer *self = GS_SCREENSHOT_VIEWER (object);

	gs_screenshot_viewer_set_source (self, NULL);
	if (self->from != NULL) {
		g_object_remove_weak_pointer (G_OBJECT (self->from), (gpointer *) &self->from);
		self->from = NULL;
	}
	g_clear_object (&self->source_texture);
	g_clear_object (&self->animation);
	g_clear_object (&self->swipe_animation);
	g_clear_object (&self->swipe_tracker);

	G_OBJECT_CLASS (gs_screenshot_viewer_parent_class)->dispose (object);
}

static void
gs_screenshot_viewer_class_init (GsScreenshotViewerClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->dispose = gs_screenshot_viewer_dispose;
	widget_class->snapshot = gs_screenshot_viewer_snapshot;

	/**
	 * GsScreenshotViewer::closed:
	 *
	 * Emitted when the viewer is closed and the screenshot went back to
	 * its place; the viewer is removed then.
	 */
	signals[SIGNAL_CLOSED] =
		g_signal_new ("closed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	g_type_ensure (GS_TYPE_SCREENSHOT_CAROUSEL);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-screenshot-viewer.ui");
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, button_back);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, button_zoom_in);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, button_zoom_out);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, caption_label);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, caption_revealer);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, carousel);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotViewer, zoom_reset_revealer);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_close);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_notify_page_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_notify_zoomed_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_zoom_in_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_zoom_out_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_zoom_reset_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_breakpoint_apply_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_viewer_breakpoint_unapply_cb);

	gtk_widget_class_add_binding (widget_class, GDK_KEY_Escape, 0, gs_screenshot_viewer_escape_cb, NULL);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_Left, 0, gs_screenshot_viewer_navigate_cb, "b", FALSE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_Left, 0, gs_screenshot_viewer_navigate_cb, "b", FALSE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_Right, 0, gs_screenshot_viewer_navigate_cb, "b", TRUE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_Right, 0, gs_screenshot_viewer_navigate_cb, "b", TRUE);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_plus, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", 1);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_plus, GDK_CONTROL_MASK | GDK_SHIFT_MASK, gs_screenshot_viewer_zoom_key_cb, "i", 1);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_equal, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", 1);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_Add, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", 1);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_minus, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", -1);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_Subtract, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", -1);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_0, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", 0);
	gtk_widget_class_add_binding (widget_class, GDK_KEY_KP_0, GDK_CONTROL_MASK, gs_screenshot_viewer_zoom_key_cb, "i", 0);
}

static void
gs_screenshot_viewer_init (GsScreenshotViewer *self)
{
	gtk_widget_init_template (GTK_WIDGET (self));

	self->swipe_tracker = adw_swipe_tracker_new (ADW_SWIPEABLE (self));
	gtk_orientable_set_orientation (GTK_ORIENTABLE (self->swipe_tracker), GTK_ORIENTATION_VERTICAL);
	adw_swipe_tracker_set_allow_mouse_drag (self->swipe_tracker, FALSE);
	g_signal_connect_object (self->swipe_tracker, "prepare",
				 G_CALLBACK (gs_screenshot_viewer_prepare_swipe_cb), self, G_CONNECT_SWAPPED);
	g_signal_connect_object (self->swipe_tracker, "update-swipe",
				 G_CALLBACK (gs_screenshot_viewer_set_swipe_progress), self, G_CONNECT_SWAPPED);
	g_signal_connect_object (self->swipe_tracker, "end-swipe",
				 G_CALLBACK (gs_screenshot_viewer_end_swipe_cb), self, G_CONNECT_SWAPPED);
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

/* Whether the user asked for less motion, so that the viewer only fades in
 * and out; GTK knows since 4.22 */
static gboolean
gs_screenshot_viewer_get_reduce_motion (GtkWidget *widget)
{
#if GTK_CHECK_VERSION(4, 22, 0)
	GtkReducedMotion reduced_motion = GTK_REDUCED_MOTION_NO_PREFERENCE;

	g_object_get (gtk_widget_get_settings (widget),
		      "gtk-interface-reduced-motion", &reduced_motion, NULL);
	return reduced_motion == GTK_REDUCED_MOTION_REDUCE;
#else
	return FALSE;
#endif
}

/**
 * gs_screenshot_viewer_present:
 * @self: a #GsScreenshotViewer
 * @from: the carousel the viewer opens from
 *
 * Shows the viewer over the window of @from, growing from the screenshot
 * @from shows.
 */
void
gs_screenshot_viewer_present (GsScreenshotViewer   *self,
			      GsScreenshotCarousel *from)
{
	GtkRoot *root;

	g_return_if_fail (GS_IS_SCREENSHOT_VIEWER (self));
	g_return_if_fail (GS_IS_SCREENSHOT_CAROUSEL (from));

	root = gtk_widget_get_root (GTK_WIDGET (from));
	if (!GS_IS_SHELL (root))
		return;

	self->from = from;
	g_object_add_weak_pointer (G_OBJECT (from), (gpointer *) &self->from);

	self->reduce_motion = gs_screenshot_viewer_get_reduce_motion (GTK_WIDGET (from));

	gs_shell_show_screenshot_viewer (GS_SHELL (root), GTK_WIDGET (self));
	gs_screenshot_viewer_take_source (self, from);
	gtk_widget_child_focus (GTK_WIDGET (self), GTK_DIR_TAB_FORWARD);
	gs_screenshot_viewer_animate (self, 1.0);
}

#ifdef ENABLE_UI_TRACE
/* Adds what the viewer shows to the object being built, for the UI trace of
 * the flow tests */
void
gs_screenshot_viewer_describe_ui (GsScreenshotViewer *self,
				  JsonBuilder        *builder)
{
	json_builder_set_member_name (builder, "open");
	json_builder_add_boolean_value (builder, TRUE);
	json_builder_set_member_name (builder, "closing");
	json_builder_add_boolean_value (builder, self->closing);
	/* in percent: 0 shows the source, 100 the viewer */
	json_builder_set_member_name (builder, "progress");
	json_builder_add_int_value (builder, (gint64) round (self->progress * 100.0));
	json_builder_set_member_name (builder, "source_hidden");
	json_builder_add_boolean_value (builder, self->source != NULL && gtk_widget_get_opacity (self->source) == 0.0);
	json_builder_set_member_name (builder, "caption");
	json_builder_add_string_value (builder, gtk_revealer_get_reveal_child (GTK_REVEALER (self->caption_revealer)) ?
				       gtk_label_get_label (GTK_LABEL (self->caption_label)) : NULL);
	gs_screenshot_carousel_describe_ui (GS_SCREENSHOT_CAROUSEL (self->carousel), builder);
}

gboolean
gs_screenshot_viewer_click_ui (GsScreenshotViewer *self,
			       const gchar        *button)
{
	GtkWidget *widget = NULL;

	if (self->closing)
		return FALSE;
	if (g_strcmp0 (button, "back") == 0)
		widget = self->button_back;
	else if (g_strcmp0 (button, "zoom-in") == 0)
		widget = self->button_zoom_in;
	else if (g_strcmp0 (button, "zoom-out") == 0)
		widget = self->button_zoom_out;
	else if (g_strcmp0 (button, "zoom-reset") == 0)
		widget = gtk_revealer_get_reveal_child (GTK_REVEALER (self->zoom_reset_revealer)) ?
			 gtk_revealer_get_child (GTK_REVEALER (self->zoom_reset_revealer)) : NULL;
	else
		return gs_screenshot_carousel_click_ui (GS_SCREENSHOT_CAROUSEL (self->carousel), button);

	if (widget == NULL || !gtk_widget_get_sensitive (widget))
		return FALSE;
	g_signal_emit_by_name (widget, "clicked");
	return TRUE;
}
#endif  /* ENABLE_UI_TRACE */
