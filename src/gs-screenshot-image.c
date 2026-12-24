/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2016 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <math.h>

#include "gs-download-utils.h"
#include "gs-screenshot-image.h"
#include "gs-common.h"

#define SPINNER_TIMEOUT_SECS 2

/* zoom of a zoomable image: the largest, a step of the buttons and the
 * keys, and the one a double click goes to */
#define ZOOM_MAX		5.0
#define ZOOM_STEP		1.25
#define ZOOM_DOUBLE_CLICK	2.5
#define ZOOM_ANIMATION_MS	200

struct _GsScreenshotImage
{
	GtkWidget	 parent_instance;

	AsScreenshot	*screenshot;
	GtkWidget	*spinner;
	GtkWidget	*stack;
	GtkWidget	*box_error;
	GtkWidget	*image1;
	GtkWidget	*image2;
	GtkWidget	*video;
	GtkWidget	*label_error;
	GSettings	*settings;
	SoupSession	*session;
	SoupMessage	*message;
	GCancellable	*cancellable;
	GCancellable	*texture_cancellable;
	gchar		*filename;
	const gchar	*current_image;
	guint		 width;
	guint		 height;
	gboolean	 fit_width;
	guint		 scale;
	guint		 load_timeout_id;
	gboolean	 showing_image;
	gboolean	 decode;
	gboolean	 texture_pending;  /* the cache file is not decoded, as @decode is unset */
	GdkTexture	*texture;  /* (owned) (nullable) the image shown */
	GdkTexture	*placeholder;  /* (owned) (nullable) shown until the image is */

	/* the image is drawn @zoom times as large as it fits, its centre
	 * moved by @pan_x, @pan_y from the centre of the widget */
	gboolean	 zoomable;
	gdouble		 zoom;
	gdouble		 pan_x;
	gdouble		 pan_y;
	gdouble		 gesture_zoom;  /* at the start of a pinch */
	gdouble		 drag_pan_x;  /* at the start of a drag */
	gdouble		 drag_pan_y;
	AdwAnimation	*zoom_animation;  /* (owned) (nullable) */
	struct {
		gdouble	 zoom, pan_x, pan_y;
	} animation_from, animation_to;
};

G_DEFINE_TYPE (GsScreenshotImage, gs_screenshot_image, GTK_TYPE_WIDGET)

enum {
	SIGNAL_CLICKED,
	SIGNAL_LAST
};

typedef enum {
	PROP_ZOOM = 1,
} GsScreenshotImageProperty;

static GParamSpec *obj_props[PROP_ZOOM + 1] = { NULL, };

static void gs_screenshot_image_toggle_zoom (GsScreenshotImage *ssimg, gdouble x, gdouble y);

static guint signals [SIGNAL_LAST] = { 0 };

static void
gs_screenshot_image_clicked_cb (GtkGestureClick *gesture,
				gint n_press,
				gdouble x,
				gdouble y,
				gpointer user_data)
{
	GsScreenshotImage *self = user_data;
	if (n_press == 1)
		g_signal_emit (self, signals[SIGNAL_CLICKED], 0);
	else if (n_press == 2 && self->zoomable)
		gs_screenshot_image_toggle_zoom (self, x, y);
}

static void
gs_screenshot_image_start_spinner (GsScreenshotImage *ssimg)
{
	gtk_widget_set_visible (ssimg->spinner, TRUE);
}

static void
gs_screenshot_image_stop_spinner (GsScreenshotImage *ssimg)
{
	gtk_widget_set_visible (ssimg->spinner, FALSE);
}

/* The width is not requested, thus the image shrinks when the window width is
 * small, and neither is the height when it follows the width */
static void
gs_screenshot_image_update_size_request (GsScreenshotImage *ssimg)
{
	gtk_widget_set_size_request (ssimg->stack, -1, ssimg->fit_width ? -1 : (gint) ssimg->height);
}

static void
gs_screenshot_image_set_error (GsScreenshotImage *ssimg, const gchar *message)
{
	gint width, height;

	gtk_stack_set_visible_child_name (GTK_STACK (ssimg->stack), "error");
	gtk_label_set_label (GTK_LABEL (ssimg->label_error), message);
	gtk_widget_get_size_request (ssimg->stack, &width, &height);
	gtk_widget_set_visible (ssimg->label_error, (width >= 200));
	ssimg->showing_image = FALSE;
	gs_screenshot_image_stop_spinner (ssimg);
}

/* Whether the image is shown as large as the space it is given, from the
 * largest file there is, rather than at the size it was given */
static gboolean
gs_screenshot_image_is_full_size (GsScreenshotImage *ssimg)
{
	return ssimg->width == G_MAXUINT || ssimg->height == G_MAXUINT;
}

/* The texture is kept at the size it was downloaded at. This returns a
 * paintable of the requested size which draws it scaled to fit, so the
 * widget is as large as before and the scaling is done when rendering. */
static GdkPaintable *
gs_screenshot_image_fit_texture (GsScreenshotImage *ssimg,
				 GdkTexture *texture)
{
	g_autoptr(GtkSnapshot) snapshot = NULL;
	float texture_width = (float) gdk_texture_get_width (texture);
	float texture_height = (float) gdk_texture_get_height (texture);
	float width, height, scale;

	if (gs_screenshot_image_is_full_size (ssimg))
		return GDK_PAINTABLE (g_object_ref (texture));

	width = (float) ssimg->width;
	height = (float) ssimg->height;
	scale = MIN (width / texture_width, height / texture_height);

	/* without the empty space around it, which would make the image
	 * smaller than it needs to be where the space is narrow */
	if (ssimg->fit_width) {
		width = texture_width * scale;
		height = texture_height * scale;
	}

	snapshot = gtk_snapshot_new ();
	gtk_snapshot_append_scaled_texture (snapshot, texture,
					    GSK_SCALING_FILTER_LINEAR,
					    &GRAPHENE_RECT_INIT ((width - texture_width * scale) / 2,
								 (height - texture_height * scale) / 2,
								 texture_width * scale,
								 texture_height * scale));
	return gtk_snapshot_free_to_paintable (g_steal_pointer (&snapshot),
					       &GRAPHENE_SIZE_INIT (width, height));
}

/* The image shown, or %NULL while there is none */
static GdkPaintable *
gs_screenshot_image_get_paintable (GsScreenshotImage *ssimg)
{
	GtkWidget *child = gtk_stack_get_visible_child (GTK_STACK (ssimg->stack));

	return GTK_IS_PICTURE (child) ? gtk_picture_get_paintable (GTK_PICTURE (child)) : NULL;
}

/* The picture which is not shown keeps the previous image once the
 * crossfade to the other one finished, so it is dropped then. */
static void
gs_screenshot_image_clear_hidden_picture (GsScreenshotImage *ssimg)
{
	if (gtk_stack_get_transition_running (GTK_STACK (ssimg->stack)))
		return;

	if (g_strcmp0 (ssimg->current_image, "image1") != 0)
		gtk_picture_set_paintable (GTK_PICTURE (ssimg->image1), NULL);
	if (g_strcmp0 (ssimg->current_image, "image2") != 0)
		gtk_picture_set_paintable (GTK_PICTURE (ssimg->image2), NULL);
}

static void
gs_screenshot_image_set_texture (GsScreenshotImage *ssimg,
				 GdkTexture *texture)
{
	g_autoptr(GdkPaintable) paintable = gs_screenshot_image_fit_texture (ssimg, texture);

	g_set_object (&ssimg->texture, texture);

	/* switch between the two pictures, so the stack crossfades */
	if (g_strcmp0 (ssimg->current_image, "image1") == 0) {
		gtk_picture_set_paintable (GTK_PICTURE (ssimg->image2), paintable);
		ssimg->current_image = "image2";
	} else {
		gtk_picture_set_paintable (GTK_PICTURE (ssimg->image1), paintable);
		ssimg->current_image = "image1";
	}

	gtk_stack_set_visible_child_name (GTK_STACK (ssimg->stack), ssimg->current_image);
	gtk_widget_set_visible (GTK_WIDGET (ssimg), TRUE);
	gs_screenshot_image_stop_spinner (ssimg);
	gs_screenshot_image_clear_hidden_picture (ssimg);
}

/* Shows the placeholder while a picture would show nothing */
static void
gs_screenshot_image_show_placeholder (GsScreenshotImage *ssimg)
{
	GtkWidget *child = gtk_stack_get_visible_child (GTK_STACK (ssimg->stack));
	gboolean spinning;

	/* not over an error or a video */
	if (ssimg->placeholder == NULL || !ssimg->decode ||
	    !GTK_IS_PICTURE (child) || gtk_picture_get_paintable (GTK_PICTURE (child)) != NULL)
		return;

	/* the spinner says the image itself is still being downloaded */
	spinning = gtk_widget_get_visible (ssimg->spinner);
	gs_screenshot_image_set_texture (ssimg, ssimg->placeholder);
	gtk_widget_set_visible (ssimg->spinner, spinning);
}

typedef struct {
	gchar *filename;
	GBytes *bytes;  /* (nullable) */
	guint max_width, max_height;  /* in pixels, both 0 if unknown */
} LoadTextureData;

static void
load_texture_data_free (LoadTextureData *data)
{
	g_free (data->filename);
	g_clear_pointer (&data->bytes, g_bytes_unref);
	g_free (data);
}

/* Screenshots larger than this are refused rather than decoded, as a small file
 * can claim a size which takes gigabytes of memory to decode. */
#define SCREENSHOT_MAX_SIDE 16384
#define SCREENSHOT_MAX_PIXELS (64 * 1024 * 1024)

static void
image_size_prepared_cb (GdkPixbufLoader *loader,
                        gint             width,
                        gint             height,
                        gpointer         user_data)
{
	gint *size = user_data;

	size[0] = width;
	size[1] = height;
}

/* Reads the size of the image in @bytes from its header, without decoding it.
 * Returns %FALSE if the size is not known, for example as the format is not
 * supported by GdkPixbuf. */
static gboolean
gs_screenshot_image_get_size (GBytes *bytes,
                              gint   *out_width,
                              gint   *out_height)
{
	g_autoptr(GdkPixbufLoader) loader = gdk_pixbuf_loader_new ();
	const guchar *data;
	gsize size;
	gint image_size[2] = { 0, 0 };

	g_signal_connect (loader, "size-prepared",
			  G_CALLBACK (image_size_prepared_cb), image_size);

	data = g_bytes_get_data (bytes, &size);
	for (gsize offset = 0; offset < size && image_size[0] == 0; offset += 4096) {
		if (!gdk_pixbuf_loader_write (loader, data + offset, MIN (4096, size - offset), NULL))
			break;
	}

	/* the loader complains about the image being incomplete */
	gdk_pixbuf_loader_close (loader, NULL);

	*out_width = image_size[0];
	*out_height = image_size[1];

	return image_size[0] > 0 && image_size[1] > 0;
}

/* Returns the image in @bytes scaled to fit @width by @height */
static GdkPixbuf *
gs_screenshot_image_shrink (GBytes *bytes,
			    guint width,
			    guint height,
			    GError **error)
{
	g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes (bytes);

	return gdk_pixbuf_new_from_stream_at_scale (stream, (gint) width, (gint) height,
						    TRUE, NULL, error);
}

/* Build a texture directly from @pixbuf’s own pixel data, avoiding an
 * unnecessary PNG encode/decode round trip. */
static GdkTexture *
gs_screenshot_image_texture_new_from_pixbuf (GdkPixbuf *pixbuf)
{
	g_autoptr(GBytes) bytes = gdk_pixbuf_read_pixel_bytes (pixbuf);
	GdkMemoryFormat format = gdk_pixbuf_get_has_alpha (pixbuf) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8;

	return gdk_memory_texture_new (gdk_pixbuf_get_width (pixbuf),
				       gdk_pixbuf_get_height (pixbuf),
				       format,
				       bytes,
				       gdk_pixbuf_get_rowstride (pixbuf));
}

static void
gs_screenshot_image_load_texture_thread (GTask *task,
					 gpointer source_object,
					 gpointer task_data,
					 GCancellable *cancellable)
{
	LoadTextureData *data = task_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GdkPixbuf) shrunk_pixbuf = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GError) error = NULL;
	gint width, height;

	if (data->bytes != NULL) {
		bytes = g_bytes_ref (data->bytes);
	} else {
		g_autoptr(GFile) file = g_file_new_for_path (data->filename);
		bytes = g_file_load_bytes (file, cancellable, NULL, &error);
		if (bytes == NULL) {
			g_task_return_error (task, g_steal_pointer (&error));
			return;
		}
	}

	if (gs_screenshot_image_get_size (bytes, &width, &height)) {
		if (width > SCREENSHOT_MAX_SIDE || height > SCREENSHOT_MAX_SIDE ||
		    (guint64) width * (guint64) height > SCREENSHOT_MAX_PIXELS) {
			g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
						 "Screenshot is too large: %d×%d", width, height);
			return;
		}

		/* if the image is larger than needed, show and cache a scaled
		 * down copy instead, as the texture would take more memory */
		if (data->max_width > 0 &&
		    ((guint) width > data->max_width || (guint) height > data->max_height)) {
			shrunk_pixbuf = gs_screenshot_image_shrink (bytes, data->max_width, data->max_height, &error);
			if (shrunk_pixbuf == NULL) {
				g_task_return_error (task, g_steal_pointer (&error));
				return;
			}
		}
	}

	/* build the texture from the scaled pixbuf directly if there is one,
	 * rather than round-tripping it through a PNG encode and decode */
	if (shrunk_pixbuf != NULL) {
		texture = gs_screenshot_image_texture_new_from_pixbuf (shrunk_pixbuf);
	} else {
		texture = gdk_texture_new_from_bytes (bytes, &error);
		if (texture == NULL) {
			g_task_return_error (task, g_steal_pointer (&error));
			return;
		}
	}

	/* only cache downloaded data which could be loaded */
	if (data->bytes != NULL) {
		gboolean saved;

		if (shrunk_pixbuf != NULL) {
			g_autofree gchar *buffer = NULL;
			gsize buffer_size = 0;

			saved = gdk_pixbuf_save_to_buffer (shrunk_pixbuf, &buffer, &buffer_size, "png", &error, NULL) &&
				g_file_set_contents (data->filename, buffer, (gssize) buffer_size, &error);
		} else {
			saved = g_file_set_contents (data->filename,
						     g_bytes_get_data (bytes, NULL),
						     (gssize) g_bytes_get_size (bytes),
						     &error);
		}

		if (!saved)
			g_warning ("Failed to save screenshot '%s': %s",
				   data->filename, error->message);
	}

	g_task_return_pointer (task, g_steal_pointer (&texture), g_object_unref);
}

static void
gs_screenshot_image_load_texture_cb (GObject *source_object,
				     GAsyncResult *result,
				     gpointer user_data)
{
	GsScreenshotImage *ssimg = GS_SCREENSHOT_IMAGE (source_object);
	LoadTextureData *data = g_task_get_task_data (G_TASK (result));
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GError) error = NULL;

	texture = g_task_propagate_pointer (G_TASK (result), &error);
	if (texture == NULL) {
		if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		g_debug ("Failed to load screenshot for '%s': %s",
			 data->filename, error->message);
		/* TRANSLATORS: possibly image file corrupt or not an image */
		gs_screenshot_image_set_error (ssimg, _("Failed to load image"));
		return;
	}

	/* not wanted any more since the load started; the downloaded data
	 * was saved to the cache file, which is decoded when it is wanted */
	if (!ssimg->decode) {
		ssimg->texture_pending = TRUE;
		return;
	}

	gs_screenshot_image_set_texture (ssimg, texture);
}

/* Decodes the image in a thread and shows it. If @bytes is set, it is the
 * downloaded data, which is saved to the cache file once it could be
 * decoded. Otherwise the cache file is loaded, unless the image is not to
 * be decoded now. */
static void
gs_screenshot_image_load_texture (GsScreenshotImage *ssimg,
				  GBytes *bytes)
{
	g_autoptr(GTask) task = NULL;
	LoadTextureData *data;

	ssimg->texture_pending = FALSE;
	if (bytes == NULL && !ssimg->decode) {
		ssimg->texture_pending = TRUE;
		ssimg->showing_image = TRUE;
		return;
	}

	/* a new load replaces a running one */
	if (ssimg->texture_cancellable != NULL) {
		g_cancellable_cancel (ssimg->texture_cancellable);
		g_clear_object (&ssimg->texture_cancellable);
	}
	ssimg->texture_cancellable = g_cancellable_new ();

	data = g_new0 (LoadTextureData, 1);
	data->filename = g_strdup (ssimg->filename);
	if (bytes != NULL)
		data->bytes = g_bytes_ref (bytes);
	if (!gs_screenshot_image_is_full_size (ssimg)) {
		data->max_width = ssimg->width * ssimg->scale;
		data->max_height = ssimg->height * ssimg->scale;
	}

	task = g_task_new (ssimg, ssimg->texture_cancellable,
			   gs_screenshot_image_load_texture_cb, NULL);
	g_task_set_source_tag (task, gs_screenshot_image_load_texture);
	g_task_set_task_data (task, data, (GDestroyNotify) load_texture_data_free);
	g_task_run_in_thread (task, gs_screenshot_image_load_texture_thread);

	/* set before the load finishes, as the carousel checks it straight
	 * after loading from the cache */
	ssimg->showing_image = TRUE;
}

static void
as_screenshot_show_image (GsScreenshotImage *ssimg)
{
	if (as_screenshot_get_media_kind (ssimg->screenshot) != AS_SCREENSHOT_MEDIA_KIND_VIDEO) {
		gs_screenshot_image_load_texture (ssimg, NULL);
		return;
	}

	gtk_video_set_filename (GTK_VIDEO (ssimg->video), ssimg->filename);
	ssimg->current_image = "video";
	gtk_stack_set_visible_child_name (GTK_STACK (ssimg->stack), ssimg->current_image);
	gtk_widget_set_visible (GTK_WIDGET (ssimg), TRUE);
	ssimg->showing_image = TRUE;
	gs_screenshot_image_stop_spinner (ssimg);
}

static void
gs_screenshot_image_complete_cb (GObject *source_object,
				 GAsyncResult *result,
				 gpointer user_data)
{
	g_autoptr(GsScreenshotImage) ssimg = GS_SCREENSHOT_IMAGE (user_data);
	g_autoptr(GError) error = NULL;
	guint status_code;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *uri = NULL;
	SoupMessage *msg;

	msg = soup_session_get_async_result_message (SOUP_SESSION (source_object), result);
	uri = g_uri_to_string (soup_message_get_uri (msg));

	bytes = soup_session_send_and_read_finish (SOUP_SESSION (source_object), result, &error);
	if (bytes == NULL) {
		if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			g_warning ("Failed to download screenshot '%s': %s", uri, error->message);
			gs_screenshot_image_update_size_request (ssimg);
			gs_screenshot_image_stop_spinner (ssimg);
			gs_screenshot_image_set_error (ssimg, _("Screenshot not found"));
		}
		return;
	}

	status_code = soup_message_get_status (msg);
	if (ssimg->load_timeout_id) {
		g_source_remove (ssimg->load_timeout_id);
		ssimg->load_timeout_id = 0;
	}

	/* return immediately if the message was cancelled or if we're in destruction */
	if (ssimg->session == NULL)
		return;

	gs_screenshot_image_update_size_request (ssimg);

	/* only a conditional request, sent when the screenshot is cached, can
	 * be answered with 304 */
	if (gs_download_message_is_not_modified (msg)) {
		g_autoptr(GFile) file = g_file_new_for_path (ssimg->filename);

		g_debug ("screenshot has not been modified");

		/* the cache age is the file age, so reset it */
		gs_utils_touch_file (file);

		/* the cached file is already shown */
		gs_screenshot_image_stop_spinner (ssimg);
		return;
	}
	if (status_code != SOUP_STATUS_OK) {
		/* Ignore failures due to being offline */
		if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_HOST_UNREACHABLE) &&
		    !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE)) {
			const gchar *reason_phrase;
			reason_phrase = soup_message_get_reason_phrase (msg);
			g_warning ("Screenshot download '%s' failed with "
				   "status code '%u': %s", uri, status_code,
				   reason_phrase);
		}
		gs_screenshot_image_stop_spinner (ssimg);
		/* if we're already showing an image, then don't set the error
		 * as having an image (even if outdated) is better */
		if (ssimg->showing_image)
			return;
		/* TRANSLATORS: this is when we try to download a screenshot and
		 * we get back 404 */
		gs_screenshot_image_set_error (ssimg, _("Screenshot not found"));
		return;
	}

	gs_screenshot_image_load_texture (ssimg, bytes);
}

void
gs_screenshot_image_set_screenshot (GsScreenshotImage *ssimg,
				    AsScreenshot *screenshot)
{
	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));
	g_return_if_fail (AS_IS_SCREENSHOT (screenshot));

	if (ssimg->screenshot == screenshot)
		return;
	if (ssimg->screenshot)
		g_object_unref (ssimg->screenshot);
	ssimg->screenshot = g_object_ref (screenshot);

	/* we reset this flag here too because it referred to the previous
	 * screenshot, and thus avoids potentially assuming that the new
	 * screenshot is shown when it is the previous one instead */
	ssimg->showing_image = FALSE;
	ssimg->texture_pending = FALSE;
}

/**
 * gs_screenshot_image_set_fit_width:
 * @ssimg: a #GsScreenshotImage
 *
 * Lets the image be less high than the height it was given when it gets less
 * than the width it was given, instead of keeping the height empty around it.
 * This has to be called before the screenshot is loaded.
 */
void
gs_screenshot_image_set_fit_width (GsScreenshotImage *ssimg)
{
	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	ssimg->fit_width = TRUE;
	gs_screenshot_image_update_size_request (ssimg);
	gtk_widget_queue_resize (GTK_WIDGET (ssimg));
}

/**
 * gs_screenshot_image_get_height_for_width:
 * @ssimg: a #GsScreenshotImage
 * @width: the width there is
 *
 * Get how high the image is in @width, with its margins: never more than the
 * height it was given, and all of that from the width it was given on.
 *
 * Returns: the height, in pixels
 */
gint
gs_screenshot_image_get_height_for_width (GsScreenshotImage *ssimg,
					  gint               width)
{
	gdouble ratio = 0.0;

	g_return_val_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg), 0);

	width -= GS_IMAGE_MARGIN_WIDTH;
	if (width >= (gint) ssimg->width)
		return (gint) ssimg->height + GS_IMAGE_MARGIN_HEIGHT;

	/* the size the metadata has says it before the image is there */
	if (ssimg->texture != NULL) {
		ratio = (gdouble) gdk_texture_get_width (ssimg->texture) / gdk_texture_get_height (ssimg->texture);
	} else if (ssimg->screenshot != NULL) {
		GPtrArray *images = as_screenshot_get_images (ssimg->screenshot);

		for (guint i = 0; i < images->len && ratio <= 0.0; i++) {
			AsImage *image = g_ptr_array_index (images, i);

			if (as_image_get_width (image) > 0 && as_image_get_height (image) > 0)
				ratio = (gdouble) as_image_get_width (image) / as_image_get_height (image);
		}
	}
	if (ratio <= 0.0)
		ratio = (gdouble) ssimg->width / ssimg->height;

	return (gint) MIN (ssimg->height, ceil (MAX (width, 1) / ratio)) + GS_IMAGE_MARGIN_HEIGHT;
}

void
gs_screenshot_image_set_size (GsScreenshotImage *ssimg,
			      guint width, guint height)
{
	GtkAlign align;

	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));
	g_return_if_fail (width != 0);
	g_return_if_fail (height != 0);

	ssimg->width = width;
	ssimg->height = height;
	align = gs_screenshot_image_is_full_size (ssimg) ? GTK_ALIGN_FILL : GTK_ALIGN_CENTER;
	gs_screenshot_image_update_size_request (ssimg);

	/* a full size image is scaled to the space it is given, also up when
	 * there is no larger file */
	gtk_widget_set_halign (ssimg->image1, align);
	gtk_widget_set_valign (ssimg->image1, align);
	gtk_widget_set_halign (ssimg->image2, align);
	gtk_widget_set_valign (ssimg->image2, align);
}

static gchar *
gs_screenshot_get_cachefn_for_url (const gchar *url)
{
	g_autofree gchar *basename = NULL;
	g_autofree gchar *checksum = NULL;
	checksum = g_compute_checksum_for_string (G_CHECKSUM_SHA256, url, -1);
	basename = g_path_get_basename (url);
	return g_strdup_printf ("%s-%s", checksum, basename);
}

static void
gs_screenshot_soup_msg_set_modified_request (SoupMessage *msg, GFile *file)
{
	g_autoptr(GDateTime) date_time = NULL;
	g_autoptr(GFileInfo) info = NULL;
	g_autofree gchar *mod_date = NULL;

	info = g_file_query_info (file,
				  G_FILE_ATTRIBUTE_TIME_MODIFIED,
				  G_FILE_QUERY_INFO_NONE,
				  NULL,
				  NULL);
	if (info == NULL)
		return;
	date_time = g_file_info_get_modification_date_time (info);
	if (date_time == NULL)
		return;

	/* g_date_time_format() would use the locale and print "UTC",
	 * which servers do not accept as an HTTP date */
	mod_date = soup_date_time_to_string (date_time, SOUP_DATE_HTTP);
	soup_message_headers_append (soup_message_get_request_headers (msg),
				     "If-Modified-Since",
				     mod_date);
}

static gboolean
gs_screenshot_show_spinner_cb (gpointer user_data)
{
	GsScreenshotImage *ssimg = user_data;

	ssimg->load_timeout_id = 0;
	gs_screenshot_image_start_spinner (ssimg);

	return FALSE;
}

static const gchar *
gs_screenshot_image_get_url (GsScreenshotImage *ssimg)
{
	const gchar *url = NULL;

	/* load an image according to the scale factor */
	ssimg->scale = (guint) gtk_widget_get_scale_factor (GTK_WIDGET (ssimg));

	if (as_screenshot_get_media_kind (ssimg->screenshot) == AS_SCREENSHOT_MEDIA_KIND_VIDEO) {
		GPtrArray *videos;
		AsVideo *best_video = NULL;
		gint64 best_size = G_MAXINT64;
		gint64 wh = 0;

		/* a full size video is the largest one */
		if (!gs_screenshot_image_is_full_size (ssimg))
			wh = (gint64) ssimg->width * ssimg->scale * ssimg->height * ssimg->scale;

		videos = as_screenshot_get_videos (ssimg->screenshot);
		for (guint i = 0; videos != NULL && i < videos->len; i++) {
			AsVideo *adept = g_ptr_array_index (videos, i);
			gint64 area = (gint64) as_video_get_width (adept) * as_video_get_height (adept);
			gint64 tmp;

			tmp = (wh > 0) ? ABS (wh - area) : G_MAXINT64 - area;
			if (tmp < best_size) {
				best_size = tmp;
				best_video = adept;
				if (!tmp)
					break;
			}
		}

		if (best_video)
			url = as_video_get_url (best_video);
	} else if (as_screenshot_get_media_kind (ssimg->screenshot) == AS_SCREENSHOT_MEDIA_KIND_IMAGE &&
		   gs_screenshot_image_is_full_size (ssimg)) {
		GPtrArray *images = as_screenshot_get_images (ssimg->screenshot);
		AsImage *im = NULL;
		guint64 best_area = 0;

		/* the source image, which often has no size given, else the
		 * largest thumbnail; asking appstream for the one closest to
		 * G_MAXUINT×G_MAXUINT overflows its sum and gives the smallest */
		for (guint i = 0; images != NULL && i < images->len; i++) {
			AsImage *adept = g_ptr_array_index (images, i);
			guint64 area = (guint64) as_image_get_width (adept) * as_image_get_height (adept);

			if (as_image_get_kind (adept) == AS_IMAGE_KIND_SOURCE) {
				im = adept;
				break;
			}
			if (im == NULL || area > best_area) {
				im = adept;
				best_area = area;
			}
		}

		if (im)
			url = as_image_get_url (im);
	} else if (as_screenshot_get_media_kind (ssimg->screenshot) == AS_SCREENSHOT_MEDIA_KIND_IMAGE) {
		AsImage *im;

#if AS_CHECK_VERSION(1, 0, 0)
		im = as_screenshot_get_image (ssimg->screenshot,
					      ssimg->width,
					      ssimg->height,
					      ssimg->scale);
#else
		im = as_screenshot_get_image (ssimg->screenshot,
					      ssimg->width * ssimg->scale,
					      ssimg->height * ssimg->scale);
#endif

		/* if we've failed to load a HiDPI image, fallback to LoDPI */
		if (im == NULL && ssimg->scale > 1) {
			ssimg->scale = 1;
#if AS_CHECK_VERSION(1, 0, 0)
			im = as_screenshot_get_image (ssimg->screenshot,
						      ssimg->width,
						      ssimg->height,
						      1);
#else
			im = as_screenshot_get_image (ssimg->screenshot,
						      ssimg->width,
						      ssimg->height);
#endif
		}

		if (im)
			url = as_image_get_url (im);
	}

	return url;
}

static void
gs_screenshot_video_downloaded_cb (GObject *source_object,
				   GAsyncResult *result,
				   gpointer user_data)
{
	g_autoptr(GsScreenshotImage) ssimg = user_data;
	g_autoptr(GError) error = NULL;

	if (gs_download_file_finish (ssimg->session, result, &error) ||
	    g_error_matches (error, GS_DOWNLOAD_ERROR, GS_DOWNLOAD_ERROR_NOT_MODIFIED)) {
		gs_screenshot_image_stop_spinner (ssimg);
		as_screenshot_show_image (ssimg);

		g_clear_object (&ssimg->cancellable);
	} else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_debug ("Failed to download screenshot video: %s", error->message);
		gs_screenshot_image_update_size_request (ssimg);
		gs_screenshot_image_stop_spinner (ssimg);
		gs_screenshot_image_set_error (ssimg, _("Screenshot not found"));
	}
}

void
gs_screenshot_image_load_async (GsScreenshotImage *ssimg,
				GCancellable *cancellable)
{
	const gchar *url;
	g_autofree gchar *basename = NULL;
	g_autofree gchar *cache_kind = NULL;
	g_autofree gchar *sizedir = NULL;
	g_autoptr(GUri) base_uri = NULL;

	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	g_return_if_fail (AS_IS_SCREENSHOT (ssimg->screenshot));
	g_return_if_fail (ssimg->width != 0);
	g_return_if_fail (ssimg->height != 0);

	gs_screenshot_image_update_size_request (ssimg);

	url = gs_screenshot_image_get_url (ssimg);
	if (url == NULL) {
		/* TRANSLATORS: this is when we request a screenshot size that
		 * the generator did not create or the parser did not add */
		gs_screenshot_image_set_error (ssimg, _("Screenshot size not found"));
		return;
	}

	/* check if the URL points to a local file */
	if (g_str_has_prefix (url, "file://")) {
		g_free (ssimg->filename);
		ssimg->filename = g_strdup (url + 7);
		if (g_file_test (ssimg->filename, G_FILE_TEST_EXISTS)) {
			as_screenshot_show_image (ssimg);
			return;
		}
	}

	basename = gs_screenshot_get_cachefn_for_url (url);
	if (gs_screenshot_image_is_full_size (ssimg)) {
		sizedir = g_strdup ("unknown");
	} else {
		sizedir = g_strdup_printf ("%ux%u", ssimg->width * ssimg->scale, ssimg->height * ssimg->scale);
	}
	cache_kind = g_build_filename ("screenshots", sizedir, NULL);
	g_free (ssimg->filename);
	ssimg->filename = gs_utils_get_cache_filename (cache_kind,
						       basename,
						       GS_UTILS_CACHE_FLAG_NONE,
						       NULL);
	g_assert (ssimg->filename != NULL);

	/* does local file already exist and has recently been downloaded */
	if (g_file_test (ssimg->filename, G_FILE_TEST_EXISTS)) {
		guint64 age_max;
		g_autoptr(GFile) file = NULL;

		/* show the image we have in cache while we're checking for the
		 * new screenshot (which probably won't have changed) */
		as_screenshot_show_image (ssimg);

		/* verify the cache age against the maximum allowed */
		age_max = g_settings_get_uint (ssimg->settings,
					       "screenshot-cache-age-maximum");
		file = g_file_new_for_path (ssimg->filename);
		/* image new enough, not re-requesting from server */
		if (age_max > 0 && gs_utils_get_file_age (file) < age_max)
			return;
	}

	/* re-request the cache filename, which might be different as it needs
	 * to be writable this time */
	g_free (ssimg->filename);
	ssimg->filename = gs_utils_get_cache_filename (cache_kind,
						       basename,
						       GS_UTILS_CACHE_FLAG_WRITEABLE |
						       GS_UTILS_CACHE_FLAG_CREATE_DIRECTORY,
						       NULL);
	if (ssimg->filename == NULL) {
		/* TRANSLATORS: this is when we try create the cache directory
		 * but we were out of space or permission was denied */
		gs_screenshot_image_set_error (ssimg, _("Could not create cache"));
		return;
	}

	/* download file */
	g_debug ("downloading %s to %s", url, ssimg->filename);
	base_uri = g_uri_parse (url, SOUP_HTTP_URI_FLAGS, NULL);
	if (base_uri == NULL ||
	    (g_strcmp0 (g_uri_get_scheme (base_uri), "http") != 0 &&
	     g_strcmp0 (g_uri_get_scheme (base_uri), "https") != 0) ||
	    g_uri_get_host (base_uri) == NULL ||
	    g_uri_get_path (base_uri) == NULL) {
		/* TRANSLATORS: this is when we try to download a screenshot
		 * that was not a valid URL */
		gs_screenshot_image_set_error (ssimg, _("Screenshot not valid"));
		return;
	}

	if (ssimg->load_timeout_id) {
		g_source_remove (ssimg->load_timeout_id);
		ssimg->load_timeout_id = 0;
	}

	/* cancel any previous messages */
	if (ssimg->cancellable != NULL) {
		g_cancellable_cancel (ssimg->cancellable);
		g_clear_object (&ssimg->cancellable);
	}

	if (ssimg->message != NULL) {
		g_clear_object (&ssimg->message);
	}

	if (as_screenshot_get_media_kind (ssimg->screenshot) == AS_SCREENSHOT_MEDIA_KIND_VIDEO) {
		g_autofree gchar *uri_str = g_uri_to_string (base_uri);
		g_autoptr(GFile) output_file = NULL;

		ssimg->cancellable = g_cancellable_new ();
		output_file = g_file_new_for_path (ssimg->filename);

		/* Make sure the spinner takes approximately the height the
		 * screenshot will use. Do not request the width: nothing resets
		 * it once the video is shown, and it would make the details
		 * page wider than a narrow window. */
		gs_screenshot_image_update_size_request (ssimg);

		gs_download_file_async (ssimg->session, uri_str, output_file, G_PRIORITY_DEFAULT, NULL, NULL,
					ssimg->cancellable, gs_screenshot_video_downloaded_cb, g_object_ref (ssimg));

		return;
	}

	ssimg->message = soup_message_new_from_uri (SOUP_METHOD_GET, base_uri);
	if (ssimg->message == NULL) {
		/* TRANSLATORS: this is when networking is not available */
		gs_screenshot_image_set_error (ssimg, _("Screenshot not available"));
		return;
	}

	/* not all servers support If-Modified-Since, but worst case we just
	 * re-download the entire file again every 30 days */
	if (g_file_test (ssimg->filename, G_FILE_TEST_EXISTS)) {
		g_autoptr(GFile) file = g_file_new_for_path (ssimg->filename);
		gs_screenshot_soup_msg_set_modified_request (ssimg->message, file);
	}

	ssimg->load_timeout_id = g_timeout_add_seconds (SPINNER_TIMEOUT_SECS,
		gs_screenshot_show_spinner_cb, ssimg);

	/* send async */
	ssimg->cancellable = g_cancellable_new ();
	gs_download_session_send_and_read_async (ssimg->session, ssimg->message, G_PRIORITY_DEFAULT, ssimg->cancellable,
						 gs_screenshot_image_complete_cb, g_object_ref (ssimg));
}

/**
 * gs_screenshot_image_set_decode:
 * @ssimg: a #GsScreenshotImage
 * @decode: whether to decode the image
 *
 * Sets whether the image is decoded and kept in memory, which it is by
 * default. An image which is not decoded is still downloaded to the cache,
 * and decoded from there once this is set again.
 */
void
gs_screenshot_image_set_decode (GsScreenshotImage *ssimg,
				gboolean decode)
{
	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	if (ssimg->decode == decode)
		return;
	ssimg->decode = decode;

	if (decode) {
		gs_screenshot_image_show_placeholder (ssimg);
		if (ssimg->texture_pending)
			gs_screenshot_image_load_texture (ssimg, NULL);
		return;
	}

	/* a running load drops its texture when it finishes; the placeholder
	 * is not loaded, but shown again */
	if (gtk_picture_get_paintable (GTK_PICTURE (ssimg->image1)) != NULL ||
	    gtk_picture_get_paintable (GTK_PICTURE (ssimg->image2)) != NULL) {
		gtk_picture_set_paintable (GTK_PICTURE (ssimg->image1), NULL);
		gtk_picture_set_paintable (GTK_PICTURE (ssimg->image2), NULL);
		if (ssimg->texture != ssimg->placeholder)
			ssimg->texture_pending = TRUE;
	}
	g_clear_object (&ssimg->texture);
}

/**
 * gs_screenshot_image_get_texture:
 * @ssimg: a #GsScreenshotImage
 *
 * Gets the image shown, at the size it was loaded at.
 *
 * Returns: (transfer none) (nullable): the image, or %NULL while none is
 *   shown
 */
GdkTexture *
gs_screenshot_image_get_texture (GsScreenshotImage *ssimg)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg), NULL);

	return (gs_screenshot_image_get_paintable (ssimg) != NULL) ? ssimg->texture : NULL;
}

/**
 * gs_screenshot_image_set_placeholder:
 * @ssimg: a #GsScreenshotImage
 * @placeholder: (nullable): a smaller copy of the image
 *
 * Sets an image to show until the image itself is loaded, such as the one
 * another #GsScreenshotImage shows of the same screenshot at a smaller size.
 */
void
gs_screenshot_image_set_placeholder (GsScreenshotImage *ssimg,
				     GdkTexture        *placeholder)
{
	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	if (!g_set_object (&ssimg->placeholder, placeholder))
		return;
	gs_screenshot_image_show_placeholder (ssimg);
}

/**
 * gs_screenshot_image_get_picture:
 * @ssimg: a #GsScreenshotImage
 *
 * Get the picture which shows the image, as large as the image is drawn.
 *
 * Returns: (transfer none) (nullable): the picture, or %NULL while no image
 *   is shown
 */
GtkWidget *
gs_screenshot_image_get_picture (GsScreenshotImage *ssimg)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg), NULL);

	if (gs_screenshot_image_get_paintable (ssimg) == NULL)
		return NULL;
	return gtk_stack_get_visible_child (GTK_STACK (ssimg->stack));
}

AsScreenshot *
gs_screenshot_image_get_screenshot (GsScreenshotImage *ssimg)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg), NULL);

	return ssimg->screenshot;
}

gboolean
gs_screenshot_image_is_showing (GsScreenshotImage *ssimg)
{
	return ssimg->showing_image;
}

#ifdef ENABLE_UI_TRACE
/* Adds whether the screenshot shows its image, and the width of the image
 * drawn, for the UI trace of the flow tests: a full size one is drawn as
 * large as its file, any other one at the size it was given */
void
gs_screenshot_image_describe_ui (GsScreenshotImage *ssimg,
				 JsonBuilder       *builder)
{
	GdkPaintable *paintable = gs_screenshot_image_get_paintable (ssimg);

	json_builder_set_member_name (builder, "shown");
	json_builder_add_boolean_value (builder, ssimg->showing_image);
	/* the smaller image shown until the image is loaded */
	json_builder_set_member_name (builder, "placeholder");
	json_builder_add_boolean_value (builder, paintable != NULL && ssimg->texture == ssimg->placeholder);
	json_builder_set_member_name (builder, "width");
	json_builder_add_int_value (builder, (paintable != NULL) ? gdk_paintable_get_intrinsic_width (paintable) : 0);
	/* in percent */
	json_builder_set_member_name (builder, "zoom");
	json_builder_add_int_value (builder, (gint64) round (ssimg->zoom * 100.0));
}
#endif  /* ENABLE_UI_TRACE */

void
gs_screenshot_image_set_description (GsScreenshotImage *ssimg,
				     const gchar *description)
{
	gtk_accessible_update_property (GTK_ACCESSIBLE (ssimg->image1),
					GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, description,
					-1);
	gtk_accessible_update_property (GTK_ACCESSIBLE (ssimg->image2),
					GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, description,
					-1);
}

/* The size the image is drawn at when it is not zoomed: as large as it fits
 * in the widget */
static void
gs_screenshot_image_get_fit_size (GsScreenshotImage *ssimg,
				  gdouble           *out_width,
				  gdouble           *out_height)
{
	gdouble width = gtk_widget_get_width (GTK_WIDGET (ssimg));
	gdouble height = gtk_widget_get_height (GTK_WIDGET (ssimg));
	GdkPaintable *paintable = gs_screenshot_image_get_paintable (ssimg);
	gdouble ratio = 0.0;

	if (paintable != NULL)
		ratio = gdk_paintable_get_intrinsic_aspect_ratio (paintable);

	*out_width = width;
	*out_height = height;
	if (ratio <= 0.0 || width <= 0.0 || height <= 0.0)
		return;
	if (width / height > ratio)
		*out_width = height * ratio;
	else
		*out_height = width / ratio;
}

/* Keeps a zoomed image over the whole widget where it is larger than the
 * widget, and centred where it is not */
static void
gs_screenshot_image_clamp_pan (GsScreenshotImage *ssimg)
{
	gdouble fit_width, fit_height, max_x, max_y;

	gs_screenshot_image_get_fit_size (ssimg, &fit_width, &fit_height);
	max_x = MAX (0.0, (fit_width * ssimg->zoom - gtk_widget_get_width (GTK_WIDGET (ssimg))) / 2.0);
	max_y = MAX (0.0, (fit_height * ssimg->zoom - gtk_widget_get_height (GTK_WIDGET (ssimg))) / 2.0);
	ssimg->pan_x = CLAMP (ssimg->pan_x, -max_x, max_x);
	ssimg->pan_y = CLAMP (ssimg->pan_y, -max_y, max_y);
}

static void
gs_screenshot_image_set_view (GsScreenshotImage *ssimg,
			      gdouble            zoom,
			      gdouble            pan_x,
			      gdouble            pan_y)
{
	gdouble old_zoom = ssimg->zoom;

	ssimg->zoom = CLAMP (zoom, 1.0, ZOOM_MAX);
	ssimg->pan_x = pan_x;
	ssimg->pan_y = pan_y;
	gs_screenshot_image_clamp_pan (ssimg);
	gtk_widget_queue_allocate (GTK_WIDGET (ssimg));

	if (ssimg->zoom != old_zoom)
		g_object_notify_by_pspec (G_OBJECT (ssimg), obj_props[PROP_ZOOM]);
}

/* The pan which keeps the point of the image at @x, @y where it is when
 * the image is zoomed to @zoom */
static void
gs_screenshot_image_get_pan_at (GsScreenshotImage *ssimg,
				gdouble            zoom,
				gdouble            x,
				gdouble            y,
				gdouble           *out_pan_x,
				gdouble           *out_pan_y)
{
	gdouble from_centre_x = x - gtk_widget_get_width (GTK_WIDGET (ssimg)) / 2.0;
	gdouble from_centre_y = y - gtk_widget_get_height (GTK_WIDGET (ssimg)) / 2.0;
	gdouble ratio = CLAMP (zoom, 1.0, ZOOM_MAX) / ssimg->zoom;

	*out_pan_x = from_centre_x - (from_centre_x - ssimg->pan_x) * ratio;
	*out_pan_y = from_centre_y - (from_centre_y - ssimg->pan_y) * ratio;
}

static void
gs_screenshot_image_stop_zoom_animation (GsScreenshotImage *ssimg)
{
	if (ssimg->zoom_animation != NULL &&
	    adw_animation_get_state (ssimg->zoom_animation) == ADW_ANIMATION_PLAYING)
		adw_animation_pause (ssimg->zoom_animation);
}

static void
gs_screenshot_image_zoom_at (GsScreenshotImage *ssimg,
			     gdouble            zoom,
			     gdouble            x,
			     gdouble            y)
{
	gdouble pan_x, pan_y;

	gs_screenshot_image_stop_zoom_animation (ssimg);
	gs_screenshot_image_get_pan_at (ssimg, zoom, x, y, &pan_x, &pan_y);
	gs_screenshot_image_set_view (ssimg, zoom, pan_x, pan_y);
}

static void
gs_screenshot_image_zoom_animation_cb (gdouble            value,
				       GsScreenshotImage *ssimg)
{
	gs_screenshot_image_set_view (ssimg,
				      adw_lerp (ssimg->animation_from.zoom, ssimg->animation_to.zoom, value),
				      adw_lerp (ssimg->animation_from.pan_x, ssimg->animation_to.pan_x, value),
				      adw_lerp (ssimg->animation_from.pan_y, ssimg->animation_to.pan_y, value));
}

static void
gs_screenshot_image_animate_view (GsScreenshotImage *ssimg,
				  gdouble            zoom,
				  gdouble            pan_x,
				  gdouble            pan_y)
{
	if (ssimg->zoom_animation == NULL) {
		AdwAnimationTarget *target;

		target = adw_callback_animation_target_new ((AdwAnimationTargetFunc) gs_screenshot_image_zoom_animation_cb,
							    ssimg, NULL);
		ssimg->zoom_animation = adw_timed_animation_new (GTK_WIDGET (ssimg), 0.0, 1.0,
								 ZOOM_ANIMATION_MS, target);
		adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (ssimg->zoom_animation), ADW_EASE_OUT_CUBIC);
	}

	gs_screenshot_image_stop_zoom_animation (ssimg);
	ssimg->animation_from.zoom = ssimg->zoom;
	ssimg->animation_from.pan_x = ssimg->pan_x;
	ssimg->animation_from.pan_y = ssimg->pan_y;
	ssimg->animation_to.zoom = zoom;
	ssimg->animation_to.pan_x = pan_x;
	ssimg->animation_to.pan_y = pan_y;
	adw_animation_reset (ssimg->zoom_animation);
	adw_animation_play (ssimg->zoom_animation);
}

static void
gs_screenshot_image_toggle_zoom (GsScreenshotImage *ssimg,
				 gdouble            x,
				 gdouble            y)
{
	gdouble pan_x, pan_y;

	if (ssimg->zoom > 1.0) {
		gs_screenshot_image_reset_zoom (ssimg, TRUE);
		return;
	}

	gs_screenshot_image_get_pan_at (ssimg, ZOOM_DOUBLE_CLICK, x, y, &pan_x, &pan_y);
	gs_screenshot_image_animate_view (ssimg, ZOOM_DOUBLE_CLICK, pan_x, pan_y);
}

/* Where the pointer is over @ssimg, from the event @controller handles;
 * the middle of it if the event has no position */
static void
gs_screenshot_image_get_event_point (GsScreenshotImage  *ssimg,
				     GtkEventController *controller,
				     graphene_point_t   *out_point)
{
	GtkWidget *widget = GTK_WIDGET (ssimg);
	GdkEvent *event = gtk_event_controller_get_current_event (controller);
	GtkNative *native = gtk_widget_get_native (widget);
	gdouble x, y, surface_x, surface_y;

	/* the position is in the surface, which may have a frame around the
	 * native widget */
	if (event != NULL && native != NULL && gdk_event_get_position (event, &x, &y)) {
		gtk_native_get_surface_transform (native, &surface_x, &surface_y);
		if (gtk_widget_compute_point (GTK_WIDGET (native), widget,
					      &GRAPHENE_POINT_INIT (x - surface_x, y - surface_y), out_point))
			return;
	}

	graphene_point_init (out_point, gtk_widget_get_width (widget) / 2.0f, gtk_widget_get_height (widget) / 2.0f);
}

/* A mouse wheel zooms at the pointer, as in image viewers, and so does a
 * touchpad with Ctrl; a touchpad pans a zoomed image, and else swipes
 * between the screenshots */
static gboolean
gs_screenshot_image_scroll_cb (GtkEventControllerScroll *controller,
			       gdouble                   dx,
			       gdouble                   dy,
			       GsScreenshotImage        *ssimg)
{
	GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (controller));
	gboolean wheel = gtk_event_controller_scroll_get_unit (controller) == GDK_SCROLL_UNIT_WHEEL;

	if (wheel || (state & GDK_CONTROL_MASK) != 0) {
		/* a wheel scrolls by steps, a touchpad by pixels */
		gdouble steps = wheel ? dy : dy / 10.0;
		graphene_point_t point;

		if (dy == 0.0)
			return GDK_EVENT_PROPAGATE;
		gs_screenshot_image_get_event_point (ssimg, GTK_EVENT_CONTROLLER (controller), &point);
		gs_screenshot_image_zoom_at (ssimg, ssimg->zoom * pow (ZOOM_STEP, -steps), point.x, point.y);
		return GDK_EVENT_STOP;
	}

	if (ssimg->zoom <= 1.0)
		return GDK_EVENT_PROPAGATE;

	gs_screenshot_image_stop_zoom_animation (ssimg);
	gs_screenshot_image_set_view (ssimg, ssimg->zoom, ssimg->pan_x - dx, ssimg->pan_y - dy);
	return GDK_EVENT_STOP;
}

static void
gs_screenshot_image_zoom_begin_cb (GtkGesture        *gesture,
				   GdkEventSequence  *sequence,
				   GsScreenshotImage *ssimg)
{
	gs_screenshot_image_stop_zoom_animation (ssimg);
	ssimg->gesture_zoom = ssimg->zoom;
}

static void
gs_screenshot_image_zoom_scale_changed_cb (GtkGestureZoom    *gesture,
					   gdouble            scale,
					   GsScreenshotImage *ssimg)
{
	gdouble x, y;

	if (!gtk_gesture_get_bounding_box_center (GTK_GESTURE (gesture), &x, &y))
		return;
	gs_screenshot_image_zoom_at (ssimg, ssimg->gesture_zoom * scale, x, y);
}

/* Only a zoomed image is dragged; otherwise the drag swipes between the
 * screenshots */
static void
gs_screenshot_image_drag_begin_cb (GtkGestureDrag    *gesture,
				   gdouble            x,
				   gdouble            y,
				   GsScreenshotImage *ssimg)
{
	if (ssimg->zoom <= 1.0) {
		gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
		return;
	}

	gs_screenshot_image_stop_zoom_animation (ssimg);
	ssimg->drag_pan_x = ssimg->pan_x;
	ssimg->drag_pan_y = ssimg->pan_y;
}

static void
gs_screenshot_image_drag_update_cb (GtkGestureDrag    *gesture,
				    gdouble            offset_x,
				    gdouble            offset_y,
				    GsScreenshotImage *ssimg)
{
	gs_screenshot_image_set_view (ssimg, ssimg->zoom,
				      ssimg->drag_pan_x + offset_x,
				      ssimg->drag_pan_y + offset_y);
}

/**
 * gs_screenshot_image_set_zoomable:
 * @ssimg: a #GsScreenshotImage
 *
 * Lets the user zoom into the image with the mouse wheel, Ctrl and a
 * touchpad, a pinch or a double click, and move the zoomed image around by
 * dragging it or with the touchpad.
 */
void
gs_screenshot_image_set_zoomable (GsScreenshotImage *ssimg)
{
	GtkGesture *gesture;
	GtkEventController *controller;

	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	if (ssimg->zoomable)
		return;
	ssimg->zoomable = TRUE;

	/* the zoomed image is drawn larger than the widget */
	gtk_widget_set_overflow (GTK_WIDGET (ssimg), GTK_OVERFLOW_HIDDEN);

	controller = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
	g_signal_connect_object (controller, "scroll", G_CALLBACK (gs_screenshot_image_scroll_cb), ssimg, 0);
	gtk_widget_add_controller (GTK_WIDGET (ssimg), controller);

	gesture = gtk_gesture_zoom_new ();
	g_signal_connect_object (gesture, "begin", G_CALLBACK (gs_screenshot_image_zoom_begin_cb), ssimg, 0);
	g_signal_connect_object (gesture, "scale-changed", G_CALLBACK (gs_screenshot_image_zoom_scale_changed_cb), ssimg, 0);
	gtk_widget_add_controller (GTK_WIDGET (ssimg), GTK_EVENT_CONTROLLER (gesture));

	gesture = gtk_gesture_drag_new ();
	g_signal_connect_object (gesture, "drag-begin", G_CALLBACK (gs_screenshot_image_drag_begin_cb), ssimg, 0);
	g_signal_connect_object (gesture, "drag-update", G_CALLBACK (gs_screenshot_image_drag_update_cb), ssimg, 0);
	gtk_widget_add_controller (GTK_WIDGET (ssimg), GTK_EVENT_CONTROLLER (gesture));
}

/**
 * gs_screenshot_image_get_zoom:
 * @ssimg: a #GsScreenshotImage
 *
 * Returns: how many times as large as it fits the image is drawn, 1 when it
 *   is not zoomed
 */
gdouble
gs_screenshot_image_get_zoom (GsScreenshotImage *ssimg)
{
	g_return_val_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg), 1.0);

	return ssimg->zoom;
}

/**
 * gs_screenshot_image_zoom_by:
 * @ssimg: a #GsScreenshotImage
 * @steps: how many steps to zoom in, or out when negative
 *
 * Zooms the image in or out at the centre of the widget, with an animation.
 */
void
gs_screenshot_image_zoom_by (GsScreenshotImage *ssimg,
			     gint               steps)
{
	gdouble zoom, pan_x, pan_y;

	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	zoom = CLAMP (ssimg->zoom * pow (ZOOM_STEP, steps), 1.0, ZOOM_MAX);
	gs_screenshot_image_get_pan_at (ssimg, zoom,
					gtk_widget_get_width (GTK_WIDGET (ssimg)) / 2.0,
					gtk_widget_get_height (GTK_WIDGET (ssimg)) / 2.0,
					&pan_x, &pan_y);
	gs_screenshot_image_animate_view (ssimg, zoom, pan_x, pan_y);
}

/**
 * gs_screenshot_image_reset_zoom:
 * @ssimg: a #GsScreenshotImage
 * @animate: whether to animate the change
 *
 * Shows the whole image again.
 */
void
gs_screenshot_image_reset_zoom (GsScreenshotImage *ssimg,
				gboolean           animate)
{
	g_return_if_fail (GS_IS_SCREENSHOT_IMAGE (ssimg));

	if (animate) {
		gs_screenshot_image_animate_view (ssimg, 1.0, 0.0, 0.0);
		return;
	}

	gs_screenshot_image_stop_zoom_animation (ssimg);
	gs_screenshot_image_set_view (ssimg, 1.0, 0.0, 0.0);
}

static void
gs_screenshot_image_measure (GtkWidget      *widget,
			     GtkOrientation  orientation,
			     gint            for_size,
			     gint           *minimum,
			     gint           *natural,
			     gint           *minimum_baseline,
			     gint           *natural_baseline)
{
	GsScreenshotImage *ssimg = GS_SCREENSHOT_IMAGE (widget);
	GtkWidget *child = gtk_widget_get_first_child (widget);

	*minimum = *natural = 0;
	if (child != NULL)
		gtk_widget_measure (child, orientation, for_size, minimum, natural, NULL, NULL);

	/* the size it was given, whatever is shown of the image yet */
	if (ssimg->fit_width && !gs_screenshot_image_is_full_size (ssimg)) {
		if (orientation == GTK_ORIENTATION_HORIZONTAL)
			*natural = (gint) ssimg->width + GS_IMAGE_MARGIN_WIDTH;
		else
			*natural = (gint) ssimg->height + GS_IMAGE_MARGIN_HEIGHT;
		*natural = MAX (*minimum, *natural);
	}
}

/* The child is as large as the widget, times the zoom, and moved by the pan */
static void
gs_screenshot_image_size_allocate (GtkWidget *widget,
				   gint       width,
				   gint       height,
				   gint       baseline)
{
	GsScreenshotImage *ssimg = GS_SCREENSHOT_IMAGE (widget);
	GtkWidget *child = gtk_widget_get_first_child (widget);
	GskTransform *transform = NULL;
	gint child_width, child_height;

	if (child == NULL)
		return;

	if (ssimg->zoom <= 1.0) {
		gtk_widget_allocate (child, width, height, -1, NULL);
		return;
	}

	gs_screenshot_image_clamp_pan (ssimg);
	child_width = (gint) round (width * ssimg->zoom);
	child_height = (gint) round (height * ssimg->zoom);
	transform = gsk_transform_translate (NULL,
					     &GRAPHENE_POINT_INIT ((width - child_width) / 2.0 + ssimg->pan_x,
								   (height - child_height) / 2.0 + ssimg->pan_y));
	gtk_widget_allocate (child, child_width, child_height, -1, transform);
}

static void
gs_screenshot_image_get_property (GObject    *object,
				  guint       prop_id,
				  GValue     *value,
				  GParamSpec *pspec)
{
	GsScreenshotImage *ssimg = GS_SCREENSHOT_IMAGE (object);

	switch ((GsScreenshotImageProperty) prop_id) {
	case PROP_ZOOM:
		g_value_set_double (value, ssimg->zoom);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_screenshot_image_dispose (GObject *object)
{
	GsScreenshotImage *ssimg = GS_SCREENSHOT_IMAGE (object);

	g_clear_object (&ssimg->zoom_animation);
	g_clear_object (&ssimg->texture);
	g_clear_object (&ssimg->placeholder);

	if (ssimg->load_timeout_id) {
		g_source_remove (ssimg->load_timeout_id);
		ssimg->load_timeout_id = 0;
	}

	if (ssimg->cancellable != NULL) {
		g_cancellable_cancel (ssimg->cancellable);
		g_clear_object (&ssimg->cancellable);
	}

	if (ssimg->texture_cancellable != NULL) {
		g_cancellable_cancel (ssimg->texture_cancellable);
		g_clear_object (&ssimg->texture_cancellable);
	}

	if (ssimg->message != NULL) {
		g_clear_object (&ssimg->message);
	}
	gs_widget_remove_all (GTK_WIDGET (ssimg), NULL);
	g_clear_object (&ssimg->screenshot);
	g_clear_object (&ssimg->session);
	g_clear_object (&ssimg->settings);

	g_clear_pointer (&ssimg->filename, g_free);

	G_OBJECT_CLASS (gs_screenshot_image_parent_class)->dispose (object);
}

static void
gs_screenshot_image_init (GsScreenshotImage *ssimg)
{
	GtkGesture *gesture;

	ssimg->settings = g_settings_new ("org.gnome.software");
	ssimg->showing_image = FALSE;
	ssimg->decode = TRUE;
	ssimg->zoom = 1.0;

	gtk_widget_init_template (GTK_WIDGET (ssimg));

	g_signal_connect_object (ssimg->stack, "notify::transition-running",
				 G_CALLBACK (gs_screenshot_image_clear_hidden_picture), ssimg,
				 G_CONNECT_SWAPPED);

	gesture = gtk_gesture_click_new ();
	g_signal_connect_object (gesture, "released",
		G_CALLBACK (gs_screenshot_image_clicked_cb), ssimg, 0);
	gtk_widget_add_controller (GTK_WIDGET (ssimg), GTK_EVENT_CONTROLLER (gesture));
}

static void
gs_screenshot_image_class_init (GsScreenshotImageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->dispose = gs_screenshot_image_dispose;
	object_class->get_property = gs_screenshot_image_get_property;

	widget_class->measure = gs_screenshot_image_measure;
	widget_class->size_allocate = gs_screenshot_image_size_allocate;

	/**
	 * GsScreenshotImage:zoom:
	 *
	 * How many times as large as it fits the image is drawn, 1 when it is
	 * not zoomed. See gs_screenshot_image_set_zoomable().
	 */
	obj_props[PROP_ZOOM] =
		g_param_spec_double ("zoom", NULL, NULL,
				     1.0, ZOOM_MAX, 1.0,
				     G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	gtk_widget_class_set_template_from_resource (widget_class,
						     "/org/gnome/Software/gs-screenshot-image.ui");
	gtk_widget_class_set_accessible_role (widget_class, GTK_ACCESSIBLE_ROLE_IMG);

	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, spinner);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, stack);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, image1);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, image2);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, video);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, box_error);
	gtk_widget_class_bind_template_child (widget_class, GsScreenshotImage, label_error);

	/**
	 * GsScreenshotImage::clicked:
	 *
	 * Emitted when the screenshot is clicked, or activated with the
	 * keyboard while it has the focus.
	 *
	 * Since: 43
	 */
	signals [SIGNAL_CLICKED] =
		g_signal_new ("clicked",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION,
			      0,
			      NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	gtk_widget_class_add_binding_signal (widget_class, GDK_KEY_Return, 0, "clicked", NULL);
	gtk_widget_class_add_binding_signal (widget_class, GDK_KEY_KP_Enter, 0, "clicked", NULL);
	gtk_widget_class_add_binding_signal (widget_class, GDK_KEY_space, 0, "clicked", NULL);
	gtk_widget_class_add_binding_signal (widget_class, GDK_KEY_KP_Space, 0, "clicked", NULL);
}

GtkWidget *
gs_screenshot_image_new (SoupSession *session)
{
	GsScreenshotImage *ssimg;
	ssimg = g_object_new (GS_TYPE_SCREENSHOT_IMAGE, NULL);
	ssimg->session = g_object_ref (session);
	return GTK_WIDGET (ssimg);
}
