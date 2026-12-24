/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2016 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2015-2019 Kalev Lember <klember@redhat.com>
 * Copyright (C) 2019 Joaquim Rocha <jrocha@endlessm.com>
 * Copyright (C) 2021 Adrien Plazas <adrien.plazas@puri.sm>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * SECTION:gs-screenshot-carousel
 * @short_description: A carousel presenting the screenshots of an app
 *
 * #GsScreenshotCarousel loads the screenshots of an app and present them to
 * the users.
 *
 * If the carousel doesn't have any screenshot to display, an empty state
 * fallback will be presented, and it will be considered to have screenshots as
 * long as it is trying to load some.
 *
 * Since: 41
 */

#include "config.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <locale.h>
#include <math.h>
#include <string.h>

#include "gs-common.h"
#include "gs-download-utils.h"
#include "gs-utils.h"

#include "gs-screenshot-carousel.h"
#include "gs-screenshot-image.h"
#include "gs-screenshot-viewer.h"
#include "gs-ui-trace.h"

struct _GsScreenshotCarousel
{
	GtkWidget		 parent_instance;

	SoupSession		*session;  /* (owned) (not nullable) */
	GCancellable		*load_cancellable;  /* (owned) (nullable), for the loads of a full size one */
	gboolean		 has_screenshots;
	gchar			*screenshots_key;  /* (owned) (nullable) */
	gboolean		 full_size;
	gboolean		 zoomed;
	guint			 page;
	guint			 pending_page;  /* G_MAXUINT unless a scroll waits for the allocation */
	guint			 pending_tick_id;

	GtkWidget		*box_carousel;
	GtkWidget		*button_next;
	GtkWidget		*button_next_revealer;
	GtkWidget		*button_previous;
	GtkWidget		*button_previous_revealer;
	GtkWidget		*carousel;
	GtkWidget		*carousel_indicator;
	GtkStack                *stack;
	GBinding		*transition_binding;  /* (nullable) (unowned) while mapped */
};

typedef enum {
	PROP_HAS_SCREENSHOTS = 1,
	PROP_FULL_SIZE,
	PROP_PAGE,
	PROP_ZOOMED,
} GsScreenshotCarouselProperty;

static GParamSpec *obj_props[PROP_ZOOMED + 1] = { NULL, };

G_DEFINE_TYPE (GsScreenshotCarousel, gs_screenshot_carousel, GTK_TYPE_WIDGET)

static void
_set_state (GsScreenshotCarousel *self, guint length, gboolean allow_fallback, gboolean is_online)
{
	gboolean has_screenshots;

	/* the viewer shows the caption there instead */
	gtk_widget_set_visible (self->carousel_indicator, length > 1 && !self->full_size);
	gtk_stack_set_visible_child_name (self->stack, length > 0 ? "carousel" : "fallback");

	has_screenshots = length > 0 || (allow_fallback && is_online);
	if (self->has_screenshots != has_screenshots) {
		self->has_screenshots = has_screenshots;
		g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_HAS_SCREENSHOTS]);
	}
}

static void
gs_screenshot_carousel_clear_pending_page (GsScreenshotCarousel *self)
{
	self->pending_page = G_MAXUINT;
	if (self->pending_tick_id != 0) {
		gtk_widget_remove_tick_callback (self->carousel, self->pending_tick_id);
		self->pending_tick_id = 0;
	}
	gtk_widget_set_opacity (GTK_WIDGET (self->stack), 1.0);
}

/* Until the carousel has placed its pages, a scroll goes to the first one,
 * so it is asked again on each frame once the carousel has a size, until
 * the page is shown */
static gboolean
gs_screenshot_carousel_pending_page_tick_cb (GtkWidget     *carousel,
					     GdkFrameClock *frame_clock,
					     gpointer       user_data)
{
	GsScreenshotCarousel *self = user_data;

	if (gtk_widget_get_width (carousel) > 0 &&
	    self->pending_page < adw_carousel_get_n_pages (ADW_CAROUSEL (carousel)))
		adw_carousel_scroll_to (ADW_CAROUSEL (carousel),
					adw_carousel_get_nth_page (ADW_CAROUSEL (carousel), self->pending_page),
					FALSE);
	return G_SOURCE_CONTINUE;
}

/* While the screenshot shown is zoomed, a swipe moves it rather than going
 * to the next one */
static void
gs_screenshot_carousel_update_zoomed (GsScreenshotCarousel *self)
{
	GtkWidget *image = gs_screenshot_carousel_get_image (self);
	gboolean zoomed = image != NULL && gs_screenshot_image_get_zoom (GS_SCREENSHOT_IMAGE (image)) > 1.0;

	if (zoomed == self->zoomed)
		return;

	self->zoomed = zoomed;
	adw_carousel_set_interactive (ADW_CAROUSEL (self->carousel), !zoomed);
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_ZOOMED]);
}

/* Opens the screenshots shown, in the order shown, in a viewer at the
 * current one */
static void
gs_screenshot_carousel_show_viewer (GsScreenshotCarousel *self)
{
	AdwCarousel *carousel = ADW_CAROUSEL (self->carousel);
	g_autoptr(GPtrArray) screenshots = g_ptr_array_new_with_free_func (g_object_unref);
	g_autoptr(GtkWidget) viewer = NULL;

	for (guint i = 0; i < adw_carousel_get_n_pages (carousel); i++) {
		GsScreenshotImage *ssimg = GS_SCREENSHOT_IMAGE (adw_carousel_get_nth_page (carousel, i));

		g_ptr_array_add (screenshots, g_object_ref (gs_screenshot_image_get_screenshot (ssimg)));
	}

	viewer = g_object_ref_sink (gs_screenshot_viewer_new (screenshots, self->page));
	gs_screenshot_viewer_present (GS_SCREENSHOT_VIEWER (viewer), self);
}

static void
gs_screenshot_carousel_img_clicked_cb (GtkWidget *ssimg,
				       gpointer user_data)
{
	GsScreenshotCarousel *self = user_data;

	if (!self->full_size &&
	    ssimg == adw_carousel_get_nth_page (ADW_CAROUSEL (self->carousel), self->page)) {
		gs_screenshot_carousel_show_viewer (self);
		return;
	}

	adw_carousel_scroll_to (ADW_CAROUSEL (self->carousel), ssimg, TRUE);
}

static gboolean
is_current_environment (const gchar *env,
			const gchar *current_desktop)
{
	size_t len = current_desktop ? strlen (current_desktop) : 0;
	if (current_desktop == NULL || *current_desktop == '\0')
		return FALSE;
	return g_str_has_prefix (env, current_desktop) && (env[len] == '\0' || env[len] == ':');
}

typedef struct {
	GHashTable *indexes; /* AsScreenshot *~>gint, index in original array */
	char *desktop;
	gboolean is_dark;
} SortData;

/* Sort function to sort screenshots by environment (e.g. light/dark theme).
 *
 * Screenshots are sorted by:
 *  - Darkness/Lightness: if the user has a dark theme, dark screenshots are ordered first, otherwise light ones are
 *  - Then theme: screenshots whose environment matches the user’s desktop theme are then ordered first
 *  - Then the screenshots’ original order in the metainfo file
 */
static gint
_sort_by_environment_cb (gconstpointer aa,
			 gconstpointer bb,
			 gpointer user_data)
{
	AsScreenshot *screenshot1 = (AsScreenshot *) aa;
	AsScreenshot *screenshot2 = (AsScreenshot *) bb;
	SortData *sd = user_data;
	const char *env1, *env2;
	gboolean is_current_env1, is_current_env2;
	gboolean is_dark1, is_dark2;

	env1 = as_screenshot_get_environment (screenshot1);
	env2 = as_screenshot_get_environment (screenshot2);

	if (env1 == NULL || *env1 == '\0') {
		is_current_env1 = FALSE;
		is_dark1 = FALSE;
	} else {
		is_current_env1 = is_current_environment (env1, sd->desktop);
		is_dark1 = g_str_has_suffix (env1, ":dark");
	}
	if (env2 == NULL || *env2 == '\0') {
		is_current_env2 = FALSE;
		is_dark2 = FALSE;
	} else {
		is_current_env2 = is_current_environment (env2, sd->desktop);
		is_dark2 = g_str_has_suffix (env2, ":dark");
	}

	if (is_dark1 != is_dark2) {
		gint multiplier = sd->is_dark ? 1 : -1;

		if (is_dark1)
			return -1 * multiplier;
		else
			return 1 * multiplier;
	}

	if (is_current_env1 != is_current_env2) {
		if (is_current_env1)
			return -1;
		else
			return 1;
	}

	return (int) GPOINTER_TO_UINT (g_hash_table_lookup (sd->indexes, screenshot1)) -
	       (int) GPOINTER_TO_UINT (g_hash_table_lookup (sd->indexes, screenshot2));
}

/* Describes @screenshots by the addresses of their images and videos, so
 * screenshots which are loaded again compare equal. */
static gchar *
get_screenshots_key (GPtrArray *screenshots,
                     gboolean   is_online)
{
	g_autoptr(GString) key = g_string_new (is_online ? "online" : "offline");

	for (guint i = 0; i < screenshots->len; i++) {
		AsScreenshot *ss = g_ptr_array_index (screenshots, i);
		GPtrArray *images = as_screenshot_get_images (ss);
		GPtrArray *videos = as_screenshot_get_videos (ss);
		const gchar *caption = as_screenshot_get_caption (ss);

		g_string_append_printf (key, "\n%s", (caption != NULL) ? caption : "");
		for (guint j = 0; images != NULL && j < images->len; j++)
			g_string_append_printf (key, " %s", as_image_get_url (g_ptr_array_index (images, j)));
		for (guint j = 0; videos != NULL && j < videos->len; j++)
			g_string_append_printf (key, " %s", as_video_get_url (g_ptr_array_index (videos, j)));
	}

	return g_string_free (g_steal_pointer (&key), FALSE);
}

/**
 * gs_screenshot_carousel_load_screenshots:
 * @self: a #GsScreenshotCarousel
 * @screenshots: (element-type AsScreenshot): the screenshots of the app
 * @kind: the kind of the app, which decides whether the fallback is shown
 * @is_online: %TRUE if the network is expected to work to load screenshots, %FALSE otherwise
 *
 * Clear the existing set of screenshot images, and load
 * @screenshots instead. Display them, or display a
 * fallback if no screenshots could be loaded (and the fallback
 * is enabled). If the same screenshots are shown already, they
 * are kept.
 *
 * This will start some asynchronous network requests to download
 * screenshots. Those requests may continue after this function
 * call returns.
 *
 * Since: 41
 */
void
gs_screenshot_carousel_load_screenshots (GsScreenshotCarousel *self,
					 GPtrArray            *screenshots,
					 AsComponentKind       kind,
					 gboolean              is_online,
					 GCancellable         *cancellable)
{
	g_autoptr(GPtrArray) screenshots_sorted = NULL;
	gboolean allow_fallback;
	guint num_screenshots_loaded = 0;
	gboolean has_environment = FALSE;
	g_autofree gchar *key = NULL;

	g_return_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self));
	g_return_if_fail (screenshots != NULL);

	/* fallback warning */
	switch (kind) {
	case AS_COMPONENT_KIND_GENERIC:
	case AS_COMPONENT_KIND_CODEC:
	case AS_COMPONENT_KIND_ADDON:
	case AS_COMPONENT_KIND_REPOSITORY:
	case AS_COMPONENT_KIND_FIRMWARE:
	case AS_COMPONENT_KIND_DRIVER:
	case AS_COMPONENT_KIND_INPUT_METHOD:
	case AS_COMPONENT_KIND_LOCALIZATION:
	case AS_COMPONENT_KIND_RUNTIME:
		allow_fallback = FALSE;
		break;
	default:
		allow_fallback = TRUE;
		break;
	}

	for (guint i = 0; !has_environment && i < screenshots->len; i++) {
		AsScreenshot *ss = g_ptr_array_index (screenshots, i);
		has_environment = as_screenshot_get_environment (ss) != NULL;
	}

	/* Sort by light/dark to match the user’s theme; see
	 * https://www.freedesktop.org/software/appstream/docs/chap-Metadata.html#tag-screenshots */
	if (has_environment) {
		g_autoptr(GHashTable) indexes = g_hash_table_new (g_direct_hash, g_direct_equal);
		SortData sd = { NULL, };

		screenshots_sorted = g_ptr_array_copy (screenshots, (GCopyFunc) (void *) g_object_ref, NULL);

		for (guint i = 0; i < screenshots_sorted->len; i++) {
			AsScreenshot *ss = g_ptr_array_index (screenshots_sorted, i);
			g_hash_table_insert (indexes, ss, GUINT_TO_POINTER (i));
		}

		sd.indexes = indexes;
		sd.is_dark = adw_style_manager_get_dark (adw_style_manager_get_default ());
		sd.desktop = g_strdup (g_getenv ("DESKTOP_SESSION"));
		if (sd.desktop != NULL) {
			for (guint i = 0; sd.desktop[i] != '\0'; i++) {
				sd.desktop[i] = g_ascii_tolower (sd.desktop[i]);
			}
			/* cover "gnome-classic" */
			if (g_str_has_prefix (sd.desktop, "gnome"))
				sd.desktop[5] = '\0';
		}

		g_ptr_array_sort_values_with_data (screenshots_sorted, _sort_by_environment_cb, &sd);

		screenshots = screenshots_sorted;

		g_free (sd.desktop);
	}

	/* the same screenshots are already shown, for example when the page
	 * is reloaded, so keep them instead of downloading them again */
	key = get_screenshots_key (screenshots, is_online);
	if (screenshots->len > 0 && self->has_screenshots &&
	    g_strcmp0 (key, self->screenshots_key) == 0)
		return;
	g_free (self->screenshots_key);
	self->screenshots_key = g_steal_pointer (&key);

	/* reset screenshots */
	g_set_object (&self->load_cancellable, cancellable);
	gs_widget_remove_all (self->carousel, (GsRemoveFunc) adw_carousel_remove);
	self->page = 0;
	gs_screenshot_carousel_clear_pending_page (self);

	for (guint i = 0; i < screenshots->len && !g_cancellable_is_cancelled (cancellable); i++) {
		AsScreenshot *ss = g_ptr_array_index (screenshots, i);
		GtkWidget *ssimg = gs_screenshot_image_new (self->session);
		gtk_widget_set_can_focus (gtk_widget_get_first_child (ssimg), FALSE);
		/* the shown one opens the viewer from the keyboard too */
		gtk_widget_set_focusable (ssimg, !self->full_size && num_screenshots_loaded == 0);
		gtk_widget_set_tooltip_text (ssimg, as_screenshot_get_caption (ss));
		gs_screenshot_image_set_screenshot (GS_SCREENSHOT_IMAGE (ssimg), ss);
		if (self->full_size) {
			gs_screenshot_image_set_size (GS_SCREENSHOT_IMAGE (ssimg), G_MAXUINT, G_MAXUINT);
			gs_screenshot_image_set_zoomable (GS_SCREENSHOT_IMAGE (ssimg));
			g_signal_connect_object (ssimg, "notify::zoom",
						 G_CALLBACK (gs_screenshot_carousel_update_zoomed), self,
						 G_CONNECT_SWAPPED);
		} else {
			gs_screenshot_image_set_size (GS_SCREENSHOT_IMAGE (ssimg),
						      GS_IMAGE_NORMAL_WIDTH,
						      GS_IMAGE_NORMAL_HEIGHT);
			gs_screenshot_image_set_fit_width (GS_SCREENSHOT_IMAGE (ssimg));
		}
		/* the carousel starts at the first one; the one next to it is
		 * decoded once the carousel is shown */
		gs_screenshot_image_set_decode (GS_SCREENSHOT_IMAGE (ssimg),
						num_screenshots_loaded <= (gtk_widget_get_mapped (GTK_WIDGET (self)) ? 1 : 0));
		gtk_widget_add_css_class (ssimg, "screenshot-image-main");
		/* a full size screenshot is large, so it is downloaded only
		 * once it comes near the one shown */
		if (self->full_size)
			g_object_set_data (G_OBJECT (ssimg), "load-pending", GINT_TO_POINTER (TRUE));
		else
			gs_screenshot_image_load_async (GS_SCREENSHOT_IMAGE (ssimg), cancellable);

		/* when we're offline, the load will be immediate, so we
		 * can check if it succeeded, and just skip it and its
		 * thumbnails otherwise */
		if (!is_online && !self->full_size &&
		    !gs_screenshot_image_is_showing (GS_SCREENSHOT_IMAGE (ssimg))) {
			g_object_ref_sink (ssimg);
			g_object_unref (ssimg);
			continue;
		}

		g_signal_connect_object (ssimg, "clicked",
			G_CALLBACK (gs_screenshot_carousel_img_clicked_cb), self, 0);

		adw_carousel_append (ADW_CAROUSEL (self->carousel), ssimg);
		gtk_widget_set_visible (ssimg, TRUE);
		gs_screenshot_image_set_description (GS_SCREENSHOT_IMAGE (ssimg),
						     as_screenshot_get_caption (ss));
		++num_screenshots_loaded;
	}

	_set_state (self, num_screenshots_loaded, allow_fallback, is_online);
}

/**
 * gs_screenshot_carousel_get_has_screenshots:
 * @self: a #GsScreenshotCarousel
 *
 * Get whether the carousel contains any screenshots.
 *
 * Returns: %TRUE if there are screenshots, %FALSE otherwise
 *
 * Since: 41
 */
gboolean
gs_screenshot_carousel_get_has_screenshots (GsScreenshotCarousel *self)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self), FALSE);

	return self->has_screenshots;
}

/**
 * gs_screenshot_carousel_get_page:
 * @self: a #GsScreenshotCarousel
 *
 * Get the index of the screenshot shown, or the one shown most while the
 * carousel moves between two.
 *
 * Returns: the index of the page shown
 */
guint
gs_screenshot_carousel_get_page (GsScreenshotCarousel *self)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self), 0);

	return self->page;
}

/**
 * gs_screenshot_carousel_set_page:
 * @self: a #GsScreenshotCarousel
 * @page: the index of the screenshot to show
 *
 * Show the screenshot @page, without an animation.
 */
void
gs_screenshot_carousel_set_page (GsScreenshotCarousel *self,
				 guint                 page)
{
	AdwCarousel *carousel;

	g_return_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self));

	carousel = ADW_CAROUSEL (self->carousel);
	if (page >= adw_carousel_get_n_pages (carousel))
		return;
	adw_carousel_scroll_to (carousel, adw_carousel_get_nth_page (carousel, page), FALSE);

	/* pages just added are not placed yet, so the carousel scrolls later,
	 * after frames which show the first page; show nothing in them */
	if (self->page == page) {
		gs_screenshot_carousel_clear_pending_page (self);
	} else {
		self->pending_page = page;
		gtk_widget_set_opacity (GTK_WIDGET (self->stack), 0.0);
		if (self->pending_tick_id == 0)
			self->pending_tick_id = gtk_widget_add_tick_callback (self->carousel,
									      gs_screenshot_carousel_pending_page_tick_cb,
									      self, NULL);
	}
}

/**
 * gs_screenshot_carousel_get_image:
 * @self: a #GsScreenshotCarousel
 *
 * Get the widget of the screenshot shown.
 *
 * Returns: (transfer none) (nullable): the #GsScreenshotImage of the page
 *   shown, or %NULL if there is none
 */
GtkWidget *
gs_screenshot_carousel_get_image (GsScreenshotCarousel *self)
{
	AdwCarousel *carousel;

	g_return_val_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self), NULL);

	carousel = ADW_CAROUSEL (self->carousel);
	if (self->page >= adw_carousel_get_n_pages (carousel))
		return NULL;
	return adw_carousel_get_nth_page (carousel, self->page);
}

/**
 * gs_screenshot_carousel_get_n_pages:
 * @self: a #GsScreenshotCarousel
 *
 * Get the number of screenshots shown.
 *
 * Returns: the number of pages
 */
guint
gs_screenshot_carousel_get_n_pages (GsScreenshotCarousel *self)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self), 0);

	return adw_carousel_get_n_pages (ADW_CAROUSEL (self->carousel));
}

/**
 * gs_screenshot_carousel_set_placeholders:
 * @self: a #GsScreenshotCarousel
 * @from: a carousel which shows the same screenshots
 *
 * Shows the images @from shows, which are smaller, until the screenshots of
 * @self are loaded, so they are not blank meanwhile.
 */
void
gs_screenshot_carousel_set_placeholders (GsScreenshotCarousel *self,
					 GsScreenshotCarousel *from)
{
	AdwCarousel *carousel;
	guint n_pages;

	g_return_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self));
	g_return_if_fail (GS_IS_SCREENSHOT_CAROUSEL (from));

	carousel = ADW_CAROUSEL (self->carousel);
	n_pages = MIN (adw_carousel_get_n_pages (carousel), adw_carousel_get_n_pages (ADW_CAROUSEL (from->carousel)));
	for (guint i = 0; i < n_pages; i++) {
		GsScreenshotImage *source = GS_SCREENSHOT_IMAGE (adw_carousel_get_nth_page (ADW_CAROUSEL (from->carousel), i));

		gs_screenshot_image_set_placeholder (GS_SCREENSHOT_IMAGE (adw_carousel_get_nth_page (carousel, i)),
						     gs_screenshot_image_get_texture (source));
	}
}

/**
 * gs_screenshot_carousel_get_zoomed:
 * @self: a #GsScreenshotCarousel
 *
 * Get whether the screenshot shown is zoomed, in a full size carousel.
 *
 * Returns: %TRUE if it is zoomed
 */
gboolean
gs_screenshot_carousel_get_zoomed (GsScreenshotCarousel *self)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self), FALSE);

	return self->zoomed;
}

/**
 * gs_screenshot_carousel_get_screenshot:
 * @self: a #GsScreenshotCarousel
 *
 * Get the screenshot shown.
 *
 * Returns: (transfer none) (nullable): the screenshot of the page shown, or
 *   %NULL if there is none
 */
AsScreenshot *
gs_screenshot_carousel_get_screenshot (GsScreenshotCarousel *self)
{
	GtkWidget *image;

	g_return_val_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self), NULL);

	image = gs_screenshot_carousel_get_image (self);
	return (image != NULL) ? gs_screenshot_image_get_screenshot (GS_SCREENSHOT_IMAGE (image)) : NULL;
}

static void
_carousel_navigate (AdwCarousel *carousel, AdwNavigationDirection direction)
{
	g_autoptr (GList) children = NULL;
	GtkWidget *child;
	gdouble position;
	guint n_children;

	n_children = 0;
	for (child = gtk_widget_get_first_child (GTK_WIDGET (carousel));
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		children = g_list_prepend (children, child);
		n_children++;
	}
	children = g_list_reverse (children);

	position = adw_carousel_get_position (carousel);
	position += (direction == ADW_NAVIGATION_DIRECTION_BACK) ? -1 : 1;
	/* Round the position to the closest integer in the valid range. */
	position = round (position);
	position = MIN (position, n_children - 1);
	position = MAX (0, position);

	child = g_list_nth_data (children, position);
	if (child)
		adw_carousel_scroll_to (carousel, child, TRUE);
}

/**
 * gs_screenshot_carousel_navigate:
 * @self: a #GsScreenshotCarousel
 * @direction: whether to show the previous or the next screenshot
 *
 * Show the previous or the next screenshot, as the buttons do.
 */
void
gs_screenshot_carousel_navigate (GsScreenshotCarousel   *self,
				 AdwNavigationDirection  direction)
{
	g_return_if_fail (GS_IS_SCREENSHOT_CAROUSEL (self));

	_carousel_navigate (ADW_CAROUSEL (self->carousel), direction);
}

/* Keeps the index of the page shown, and lets only that one take the focus,
 * so Tab does not go through all of them */
static void
gs_screenshot_carousel_update_page (GsScreenshotCarousel *self)
{
	AdwCarousel *carousel = ADW_CAROUSEL (self->carousel);
	guint n_pages = adw_carousel_get_n_pages (carousel);
	guint page = (guint) MAX (0, round (adw_carousel_get_position (carousel)));

	page = MIN (page, MAX (n_pages, 1) - 1);
	if (page == self->pending_page)
		gs_screenshot_carousel_clear_pending_page (self);
	if (page == self->page)
		return;

	if (!self->full_size) {
		GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
		GtkWidget *focus = (root != NULL) ? gtk_root_get_focus (root) : NULL;
		gboolean had_focus = focus != NULL && self->page < n_pages &&
				     focus == adw_carousel_get_nth_page (carousel, self->page);

		for (guint i = 0; i < n_pages; i++) {
			GtkWidget *ssimg = adw_carousel_get_nth_page (carousel, i);

			gtk_widget_set_focusable (ssimg, i == page);
			/* the focus moves along with the screenshot shown */
			if (i == page && had_focus)
				gtk_widget_grab_focus (ssimg);
		}
	}

	/* the screenshot left is shown whole when it comes back */
	if (self->full_size && self->page < n_pages)
		gs_screenshot_image_reset_zoom (GS_SCREENSHOT_IMAGE (adw_carousel_get_nth_page (carousel, self->page)), FALSE);

	self->page = page;
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_PAGE]);
	gs_screenshot_carousel_update_zoomed (self);
}

static void
gs_screenshot_carousel_update_buttons (GsScreenshotCarousel *self)
{
	gdouble position = adw_carousel_get_position (ADW_CAROUSEL (self->carousel));
	guint n_pages = adw_carousel_get_n_pages (ADW_CAROUSEL (self->carousel));

	/* the viewer has buttons of its own, out of the way of the screenshot */
	if (self->full_size)
		return;

	gtk_revealer_set_reveal_child (GTK_REVEALER (self->button_previous_revealer), position >= 0.5);
	gtk_revealer_set_reveal_child (GTK_REVEALER (self->button_next_revealer), position < n_pages - 1.5);
}

/* Decodes the shown screenshot and the ones next to it, so they are shown
 * straight away when swiping to them, and drops the others, which are
 * decoded again from the cache when they are next to the shown one. A
 * full size one also downloads them only then. */
static void
gs_screenshot_carousel_update_decoded (GsScreenshotCarousel *self)
{
	AdwCarousel *carousel = ADW_CAROUSEL (self->carousel);
	gdouble position = (self->pending_page != G_MAXUINT) ? self->pending_page : adw_carousel_get_position (carousel);
	guint n_pages = adw_carousel_get_n_pages (carousel);

	/* the textures are not needed while the page is not shown */
	if (!gtk_widget_get_mapped (GTK_WIDGET (self)))
		return;

	for (guint i = 0; i < n_pages; i++) {
		GtkWidget *ssimg = adw_carousel_get_nth_page (carousel, i);
		gboolean near = i + 1 >= floor (position) && i <= ceil (position) + 1;

		gs_screenshot_image_set_decode (GS_SCREENSHOT_IMAGE (ssimg), near);
		if (near && g_object_get_data (G_OBJECT (ssimg), "load-pending") != NULL) {
			g_object_set_data (G_OBJECT (ssimg), "load-pending", NULL);
			gs_screenshot_image_load_async (GS_SCREENSHOT_IMAGE (ssimg), self->load_cancellable);
		}
	}
}

static void
gs_screenshot_carousel_notify_n_pages_cb (GsScreenshotCarousel *self)
{
	gs_screenshot_carousel_update_page (self);
	gs_screenshot_carousel_update_buttons (self);
	gs_screenshot_carousel_update_decoded (self);
}

static void
gs_screenshot_carousel_notify_position_cb (GsScreenshotCarousel *self)
{
	gs_screenshot_carousel_update_page (self);
	gs_screenshot_carousel_update_buttons (self);
	gs_screenshot_carousel_update_decoded (self);
}

static void
gs_screenshot_carousel_map (GtkWidget *widget)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (widget);

	GTK_WIDGET_CLASS (gs_screenshot_carousel_parent_class)->map (widget);

	self->transition_binding = gs_carousel_bind_to_page_transitions (self->carousel);
	gs_screenshot_carousel_update_decoded (self);
}

/* Drops the textures when the details page is left, rather than when the
 * next app is shown in it, except the shown one, so it is there straight
 * away if the page of the same app is shown again. */
static void
gs_screenshot_carousel_unmap (GtkWidget *widget)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (widget);
	AdwCarousel *carousel = ADW_CAROUSEL (self->carousel);

	gs_carousel_unbind_from_page_transitions (self->carousel, &self->transition_binding);

	GTK_WIDGET_CLASS (gs_screenshot_carousel_parent_class)->unmap (widget);

	for (guint i = 0; i < adw_carousel_get_n_pages (carousel); i++)
		gs_screenshot_image_set_decode (GS_SCREENSHOT_IMAGE (adw_carousel_get_nth_page (carousel, i)),
						i == self->page);
}

static void
gs_screenshot_carousel_button_previous_clicked_cb (GsScreenshotCarousel *self)
{
	_carousel_navigate (ADW_CAROUSEL (self->carousel),
			    ADW_NAVIGATION_DIRECTION_BACK);
}

static void
gs_screenshot_carousel_button_next_clicked_cb (GsScreenshotCarousel *self)
{
	_carousel_navigate (ADW_CAROUSEL (self->carousel),
			    ADW_NAVIGATION_DIRECTION_FORWARD);
}

static void
gs_screenshot_carousel_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (object);

	switch ((GsScreenshotCarouselProperty) prop_id) {
	case PROP_HAS_SCREENSHOTS:
		g_value_set_boolean (value, self->has_screenshots);
		break;
	case PROP_FULL_SIZE:
		g_value_set_boolean (value, self->full_size);
		break;
	case PROP_PAGE:
		g_value_set_uint (value, self->page);
		break;
	case PROP_ZOOMED:
		g_value_set_boolean (value, self->zoomed);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_screenshot_carousel_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (object);

	switch ((GsScreenshotCarouselProperty) prop_id) {
	case PROP_HAS_SCREENSHOTS:
	case PROP_ZOOMED:
		/* Read only */
		g_assert_not_reached ();
		break;
	case PROP_FULL_SIZE:
		/* Construct only */
		self->full_size = g_value_get_boolean (value);
		break;
	case PROP_PAGE:
		gs_screenshot_carousel_set_page (self, g_value_get_uint (value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

#ifdef ENABLE_UI_TRACE
/* Adds the page shown, the number of pages and what the page shown shows to
 * the object being built, for the UI trace of the flow tests */
void
gs_screenshot_carousel_describe_ui (GsScreenshotCarousel *self,
				    JsonBuilder          *builder)
{
	GtkWidget *image = gs_screenshot_carousel_get_image (self);
	guint unloaded = 0;

	for (GtkWidget *child = gtk_widget_get_first_child (self->carousel); child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		if (g_object_get_data (G_OBJECT (child), "load-pending") != NULL)
			unloaded++;
	}

	json_builder_set_member_name (builder, "page");
	json_builder_add_int_value (builder, self->page);
	json_builder_set_member_name (builder, "pages");
	json_builder_add_int_value (builder, adw_carousel_get_n_pages (ADW_CAROUSEL (self->carousel)));
	/* the pages a full size carousel has not started to download yet */
	json_builder_set_member_name (builder, "unloaded");
	json_builder_add_int_value (builder, unloaded);
	/* how high the carousel is in the page */
	json_builder_set_member_name (builder, "height");
	json_builder_add_int_value (builder, gtk_widget_get_height (GTK_WIDGET (self)));
	/* hidden while it waits to show the page it was asked to */
	json_builder_set_member_name (builder, "visible");
	json_builder_add_boolean_value (builder, gtk_widget_get_opacity (GTK_WIDGET (self->stack)) > 0.0);
	if (image != NULL)
		gs_screenshot_image_describe_ui (GS_SCREENSHOT_IMAGE (image), builder);
}

/* Clicks the screenshot shown, or the button to the previous or the next
 * one while it is shown */
gboolean
gs_screenshot_carousel_click_ui (GsScreenshotCarousel *self,
				 const gchar          *button)
{
	GtkWidget *revealer = NULL;

	if (g_strcmp0 (button, "screenshot") == 0) {
		GtkWidget *image = gs_screenshot_carousel_get_image (self);

		if (!gtk_widget_get_mapped (GTK_WIDGET (self)) || image == NULL)
			return FALSE;
		g_signal_emit_by_name (image, "clicked");
		return TRUE;
	}

	if (g_strcmp0 (button, "previous") == 0)
		revealer = self->button_previous_revealer;
	else if (g_strcmp0 (button, "next") == 0)
		revealer = self->button_next_revealer;
	if (revealer == NULL ||
	    !gtk_widget_get_mapped (GTK_WIDGET (self)) ||
	    !gtk_revealer_get_reveal_child (GTK_REVEALER (revealer)))
		return FALSE;
	return gs_ui_trace_click (gtk_revealer_get_child (GTK_REVEALER (revealer)));
}
#endif  /* ENABLE_UI_TRACE */

static GtkSizeRequestMode
gs_screenshot_carousel_get_request_mode (GtkWidget *widget)
{
	return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

/* In a narrow window the carousel is as high as its highest screenshot is in
 * that width, rather than as in a wide one with empty space around it. It is
 * the highest of all, so the page does not move while swiping through them.
 * AdwCarousel does not tell its pages the width when it asks their height. */
static void
gs_screenshot_carousel_measure (GtkWidget      *widget,
				GtkOrientation  orientation,
				gint            for_size,
				gint           *minimum,
				gint           *natural,
				gint           *minimum_baseline,
				gint           *natural_baseline)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (widget);
	AdwCarousel *carousel = ADW_CAROUSEL (self->carousel);
	guint n_pages = adw_carousel_get_n_pages (carousel);
	gint height = 0, around;

	gtk_widget_measure (GTK_WIDGET (self->stack), orientation, for_size, minimum, natural, NULL, NULL);

	if (orientation == GTK_ORIENTATION_HORIZONTAL || self->full_size || n_pages == 0 ||
	    gtk_stack_get_visible_child (self->stack) != self->box_carousel)
		return;

	around = *natural - (GS_IMAGE_NORMAL_HEIGHT + GS_IMAGE_MARGIN_HEIGHT);
	for (guint i = 0; i < n_pages; i++) {
		GtkWidget *image = adw_carousel_get_nth_page (carousel, i);

		height = MAX (height, gs_screenshot_image_get_height_for_width (GS_SCREENSHOT_IMAGE (image),
										(for_size < 0) ? G_MAXINT : for_size));
	}
	*minimum = *natural = MAX (*minimum, height + around);
}

static void
gs_screenshot_carousel_size_allocate (GtkWidget *widget,
				      gint       width,
				      gint       height,
				      gint       baseline)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (widget);

	gtk_widget_allocate (GTK_WIDGET (self->stack), width, height, baseline, NULL);
}

static void
gs_screenshot_carousel_constructed (GObject *object)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (object);

	G_OBJECT_CLASS (gs_screenshot_carousel_parent_class)->constructed (object);

	/* the viewer shows nothing else, so the screenshots take the whole of
	 * it, on its background */
	if (self->full_size) {
		gtk_widget_remove_css_class (self->box_carousel, "frame");
		gtk_widget_remove_css_class (self->box_carousel, "view");
	}
}

static void
gs_screenshot_carousel_dispose (GObject *object)
{
	GsScreenshotCarousel *self = GS_SCREENSHOT_CAROUSEL (object);

	if (self->pending_tick_id != 0) {
		gtk_widget_remove_tick_callback (self->carousel, self->pending_tick_id);
		self->pending_tick_id = 0;
	}
	gs_widget_remove_all (GTK_WIDGET (self), NULL);

	g_clear_object (&self->session);
	g_clear_object (&self->load_cancellable);
	g_clear_pointer (&self->screenshots_key, g_free);

	G_OBJECT_CLASS (gs_screenshot_carousel_parent_class)->dispose (object);
}

static void
gs_screenshot_carousel_class_init (GsScreenshotCarouselClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->constructed = gs_screenshot_carousel_constructed;
	object_class->dispose = gs_screenshot_carousel_dispose;
	object_class->get_property = gs_screenshot_carousel_get_property;
	object_class->set_property = gs_screenshot_carousel_set_property;

	widget_class->get_request_mode = gs_screenshot_carousel_get_request_mode;
	widget_class->measure = gs_screenshot_carousel_measure;
	widget_class->size_allocate = gs_screenshot_carousel_size_allocate;
	widget_class->map = gs_screenshot_carousel_map;
	widget_class->unmap = gs_screenshot_carousel_unmap;

	/**
	 * GsScreenshotCarousel:has-screenshots:
	 *
	 * Whether the carousel contains any screenshots.
	 *
	 * Since: 41
	 */
	obj_props[PROP_HAS_SCREENSHOTS] =
		g_param_spec_boolean ("has-screenshots", NULL, NULL,
				      FALSE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * GsScreenshotCarousel:full-size:
	 *
	 * Whether the screenshots are shown as large as the carousel is,
	 * from the largest image there is, as in the screenshot viewer.
	 * Otherwise clicking the screenshot shown opens them in the viewer.
	 */
	obj_props[PROP_FULL_SIZE] =
		g_param_spec_boolean ("full-size", NULL, NULL,
				      FALSE,
				      G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	/**
	 * GsScreenshotCarousel:page:
	 *
	 * The index of the screenshot shown. Setting it shows that one
	 * without an animation.
	 */
	obj_props[PROP_PAGE] =
		g_param_spec_uint ("page", NULL, NULL,
				   0, G_MAXUINT, 0,
				   G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsScreenshotCarousel:zoomed:
	 *
	 * Whether the screenshot shown is zoomed, in a full size carousel.
	 * Swipes move the zoomed screenshot then, rather than going to the
	 * next one.
	 */
	obj_props[PROP_ZOOMED] =
		g_param_spec_boolean ("zoomed", NULL, NULL,
				      FALSE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-screenshot-carousel.ui");

	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, box_carousel);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, button_next);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, button_next_revealer);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, button_previous);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, button_previous_revealer);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, carousel);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, carousel_indicator);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotCarousel, stack);

	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_carousel_notify_n_pages_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_carousel_notify_position_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_carousel_button_previous_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, gs_screenshot_carousel_button_next_clicked_cb);

	gtk_widget_class_set_css_name (widget_class, "screenshot-carousel");
}

static void
gs_screenshot_carousel_init (GsScreenshotCarousel *self)
{
	gtk_widget_init_template (GTK_WIDGET (self));
	self->pending_page = G_MAXUINT;

	/* Disable scrolling through the carousel, as it’s typically used
	 * in app pages which are themselves scrollable. */
	adw_carousel_set_allow_scroll_wheel (ADW_CAROUSEL (self->carousel), FALSE);

	/* setup networking */
	self->session = gs_build_soup_session ();
}
