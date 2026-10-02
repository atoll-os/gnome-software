/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2016 Kalev Lember <klember@redhat.com>
 * Copyright (C) 2016 Richard Hughes <richard@hughsie.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gi18n.h>
#include <stdlib.h>

#include "gs-upgrade-banner.h"
#include "gs-app-handle.h"
#include "gs-common.h"
#ifdef ENABLE_UI_TRACE
#include "gs-ui-trace.h"
#endif

typedef struct
{
	GsApp		*app;
	GsStore		*store;  /* (owned) (nullable) */
	GsAppHandle	*handle;  /* (owned) (nullable), of app's key in store */
	gulong		 handle_notify_id;
	gboolean	 triggering;  /* the page prepares the upgrade's install */

	GtkWidget	*box_upgrades_info;
	GtkWidget	*box_upgrades_download;
	GtkWidget	*box_upgrades_downloading;
	GtkWidget	*box_upgrades_install;
	GtkWidget	*button_upgrades_download;
	GtkWidget	*button_upgrades_install;
	GtkWidget	*button_upgrades_cancel;
	GtkWidget	*button_upgrades_install_cancel;
	GtkWidget	*label_upgrades_summary;
	GtkWidget	*label_upgrades_title;
	GtkWidget	*label_download_info;
	GtkWidget	*label_upgrades_downloading;
	GtkWidget	*progressbar;
	guint		 progress_pulse_id;
	GtkCssProvider	*banner_provider;  /* (owned) (nullable) */
} GsUpgradeBannerPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (GsUpgradeBanner, gs_upgrade_banner, ADW_TYPE_BIN)

enum {
	SIGNAL_DOWNLOAD_CLICKED,
	SIGNAL_INSTALL_CLICKED,
	SIGNAL_CANCEL_CLICKED,
	SIGNAL_LAST
};

static guint signals [SIGNAL_LAST] = { 0 };

static gboolean
_pulse_cb (gpointer user_data)
{
	GsUpgradeBanner *self = GS_UPGRADE_BANNER (user_data);
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	gtk_progress_bar_pulse (GTK_PROGRESS_BAR (priv->progressbar));

	return G_SOURCE_CONTINUE;
}

static void
stop_progress_pulsing (GsUpgradeBanner *self)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	if (priv->progress_pulse_id != 0) {
		g_source_remove (priv->progress_pulse_id);
		priv->progress_pulse_id = 0;
	}
}

static void
gs_upgrade_banner_refresh (GsUpgradeBanner *self)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);
	const gchar *uri, *summary, *version;
	g_autofree gchar *str = NULL;
	guint percentage;
	GsSizeType size_download_type;
	guint64 size_download_bytes;
	GsAppState state;

	if (priv->app == NULL)
		return;

	/* the store's state and progress: the download is one of its jobs
	 * (ARCHITECTURE.md, 8.1). While the page prepares the install, the
	 * upgrade shows as pending, as the plugins set it for that time. */
	state = gs_app_handle_state_to_show (priv->handle, priv->app);
	if (priv->triggering)
		state = GS_APP_STATE_PENDING_INSTALL;

	version = gs_app_get_version (priv->app);

	if (version != NULL && *version != '\0') {
		/* TRANSLATORS: This is the text displayed when a distro
		 * upgrade is available. The first %s is the distro name
		 * and the 2nd %s is the version, e.g. "Fedora 35 Available" */
		str = g_strdup_printf (_("%s %s Available"), gs_app_get_name (priv->app), version);
	} else {
		/* TRANSLATORS: This is the text displayed when a distro
		 * upgrade is available. The %s is the distro name,
		 * e.g. "GNOME OS Available" */
		str = g_strdup_printf (_("%s Available"), gs_app_get_name (priv->app));
	}
	gtk_label_set_text (GTK_LABEL (priv->label_upgrades_title), str);

	/* Normally a distro upgrade state goes from
	 *
	 * AVAILABLE (available to download) to
	 * INSTALLING (downloading packages for later installation) to
	 * UPDATABLE (packages are downloaded and upgrade is ready to go)
	 * PENDING_INSTALL (upgrade is preparing, will ask to reboot when finished)
	 */
	switch (state) {
	case GS_APP_STATE_AVAILABLE:
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
		gtk_widget_set_visible (priv->box_upgrades_download, TRUE);
		gtk_widget_set_visible (priv->box_upgrades_downloading, FALSE);
		gtk_widget_set_visible (priv->box_upgrades_install, FALSE);
		break;
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_DOWNLOADING:
		gtk_widget_set_visible (priv->box_upgrades_download, FALSE);
		gtk_widget_set_visible (priv->box_upgrades_downloading, TRUE);
		gtk_widget_set_visible (priv->box_upgrades_install, FALSE);
		break;
	case GS_APP_STATE_UPDATABLE:
		gtk_widget_set_visible (priv->box_upgrades_download, FALSE);
		gtk_widget_set_visible (priv->box_upgrades_downloading, FALSE);
		gtk_widget_set_visible (priv->box_upgrades_install, TRUE);
		gtk_widget_set_visible (priv->button_upgrades_install, TRUE);
		gtk_widget_set_visible (priv->button_upgrades_install_cancel, FALSE);
		break;
	case GS_APP_STATE_PENDING_INSTALL:
		gtk_widget_set_visible (priv->box_upgrades_download, FALSE);
		gtk_widget_set_visible (priv->box_upgrades_downloading, FALSE);
		gtk_widget_set_visible (priv->box_upgrades_install, TRUE);
		gtk_widget_set_visible (priv->button_upgrades_install, FALSE);
		gtk_widget_set_visible (priv->button_upgrades_install_cancel, TRUE);
		break;
	default:
		g_critical ("Unexpected app state ‘%s’ of app ‘%s’",
			    gs_app_state_to_string (state),
			    gs_app_get_unique_id (priv->app));
		break;
	}

	/* Hide the upgrade box until the app state is known. */
	gtk_widget_set_visible (GTK_WIDGET (self),
				(state != GS_APP_STATE_UNKNOWN));

	/* Refresh the summary if we got anything better than the default blurb */
	summary = gs_app_get_summary (priv->app);
	if (summary != NULL)
		gtk_label_set_text (GTK_LABEL (priv->label_upgrades_summary), summary);

	uri = gs_app_get_url (priv->app, AS_URL_KIND_HOMEPAGE);
	size_download_type = gs_app_get_size_download (priv->app, &size_download_bytes);

	if (uri != NULL) {
		g_autofree gchar *link = NULL;
		link = g_markup_printf_escaped ("<a href=\"%s\">%s</a>", uri, _("Learn about the new version"));
		gtk_label_set_markup (GTK_LABEL (priv->label_download_info), link);
		gtk_widget_set_visible (priv->label_download_info, TRUE);
	} else if (size_download_type == GS_SIZE_TYPE_VALID &&
		   size_download_bytes > 0) {
		g_autofree gchar *tmp = NULL;
		g_clear_pointer (&str, g_free);
		tmp = g_format_size (size_download_bytes);
		/* Translators: the '%s' is replaced with the download size, forming text like "2 GB download" */
		str = g_strdup_printf ("%s download", tmp);
		gtk_label_set_text (GTK_LABEL (priv->label_download_info), str);
		gtk_widget_set_visible (priv->label_download_info, TRUE);
	} else {
		gtk_widget_set_visible (priv->label_download_info, FALSE);
	}

	/* do a fill bar for the current progress */
	switch (state) {
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_DOWNLOADING:
		percentage = gs_app_handle_progress_to_show (priv->handle, priv->app);
		if (percentage == GS_APP_PROGRESS_UNKNOWN) {
			if (priv->progress_pulse_id == 0)
				priv->progress_pulse_id = g_timeout_add (50, _pulse_cb, self);

			gtk_label_set_text (GTK_LABEL (priv->label_upgrades_downloading), _("Downloading…"));
			break;
		} else if (percentage <= 100) {
			stop_progress_pulsing (self);
			gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (priv->progressbar),
						       (gdouble) percentage / 100.f);
			g_clear_pointer (&str, g_free);

			if (size_download_type == GS_SIZE_TYPE_VALID) {
				g_autofree gchar *tmp = NULL;
				g_autofree gchar *downloaded_tmp = NULL;
				guint64 downloaded;

				downloaded = size_download_bytes * percentage / 100.0;
				downloaded_tmp = g_format_size (downloaded);
				tmp = g_format_size (size_download_bytes);
				/* Translators: the first '%s' is replaced with the downloaded size, the second '%s'
				   with the total download size, forming text like "135 MB of 2 GB downloaded" */
				str = g_strdup_printf (_("%s of %s downloaded"), downloaded_tmp, tmp);
			} else {
				/* Translators: the '%u' is replaced with the actual percentage being already
				   downloaded, forming text like "13% downloaded" */
				str = g_strdup_printf (_("%u%% downloaded"), percentage);
			}
			gtk_label_set_text (GTK_LABEL (priv->label_upgrades_downloading), str);
			break;
		}
		break;
	default:
		stop_progress_pulsing (self);
		break;
	}
}

static gboolean
app_refresh_idle (gpointer user_data)
{
	GsUpgradeBanner *self = GS_UPGRADE_BANNER (user_data);

	gs_upgrade_banner_refresh (self);

	g_object_unref (self);
	return G_SOURCE_REMOVE;
}

static void
schedule_app_refresh (GsUpgradeBanner *self)
{
	g_idle_add (app_refresh_idle, g_object_ref (self));
}

/* The handle's state and progress are what the banner follows; when the
 * upgrade moved to another key, it takes the handle of that key. */
static void
handle_notify_cb (GObject    *object,
		  GParamSpec *pspec,
		  gpointer    user_data)
{
	GsUpgradeBanner *self = GS_UPGRADE_BANNER (user_data);
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	if (g_strcmp0 (pspec->name, "moved-to") == 0)
		gs_store_bind_handle (priv->store, priv->app, &priv->handle, &priv->handle_notify_id,
				      G_CALLBACK (handle_notify_cb), self);
	schedule_app_refresh (self);
}

static void
gs_upgrade_banner_clear_handle (GsUpgradeBanner *self)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	if (priv->handle == NULL)
		return;
	g_clear_signal_handler (&priv->handle_notify_id, priv->handle);
	g_clear_object (&priv->handle);
}

static void
download_button_cb (GtkWidget *widget, GsUpgradeBanner *self)
{
	g_signal_emit (self, signals[SIGNAL_DOWNLOAD_CLICKED], 0);
}

static void
install_button_cb (GtkWidget *widget, GsUpgradeBanner *self)
{
	g_signal_emit (self, signals[SIGNAL_INSTALL_CLICKED], 0);
}

static void
cancel_button_cb (GtkWidget *widget, GsUpgradeBanner *self)
{
	g_signal_emit (self, signals[SIGNAL_CANCEL_CLICKED], 0);
}

void
gs_upgrade_banner_set_app (GsUpgradeBanner *self, GsApp *app)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);
	const gchar *css;
	g_autofree gchar *modified_css = NULL;

	g_return_if_fail (GS_IS_UPGRADE_BANNER (self));
	g_return_if_fail (GS_IS_APP (app) || app == NULL);

	gs_upgrade_banner_clear_handle (self);
	g_set_object (&priv->app, app);
	if (!app)
		return;

	if (priv->store != NULL)
		gs_store_bind_handle (priv->store, priv->app, &priv->handle, &priv->handle_notify_id,
				      G_CALLBACK (handle_notify_cb), self);

	/* perhaps set custom css */
	css = gs_app_get_metadata_item (app, "GnomeSoftware::UpgradeBanner-css");
	modified_css = gs_utils_set_key_colors_in_css (css, app);
	gs_utils_widget_set_css (priv->box_upgrades_info, &priv->banner_provider, modified_css);

	gs_upgrade_banner_refresh (self);
}

/**
 * gs_upgrade_banner_set_store:
 * @self: a #GsUpgradeBanner
 * @store: the store whose handle of the upgrade the banner follows
 *
 * Call before gs_upgrade_banner_set_app(): the banner shows the state and
 * the progress the store has for its upgrade (ARCHITECTURE.md, 9.3).
 */
void
gs_upgrade_banner_set_store (GsUpgradeBanner *self,
			     GsStore         *store)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	g_return_if_fail (GS_IS_UPGRADE_BANNER (self));
	g_return_if_fail (GS_IS_STORE (store));

	g_set_object (&priv->store, store);
}

/**
 * gs_upgrade_banner_set_triggering:
 * @self: a #GsUpgradeBanner
 * @triggering: whether the page prepares the install of the upgrade
 *
 * The preparation is no job of the store: the page says when it runs, and
 * the banner shows the upgrade as pending meanwhile.
 */
void
gs_upgrade_banner_set_triggering (GsUpgradeBanner *self,
				  gboolean         triggering)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	g_return_if_fail (GS_IS_UPGRADE_BANNER (self));

	if (priv->triggering == triggering)
		return;
	priv->triggering = triggering;
	gs_upgrade_banner_refresh (self);
}

GsApp *
gs_upgrade_banner_get_app (GsUpgradeBanner *self)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	g_return_val_if_fail (GS_IS_UPGRADE_BANNER (self), NULL);

	return priv->app;
}

static void
gs_upgrade_banner_dispose (GObject *object)
{
	GsUpgradeBanner *self = GS_UPGRADE_BANNER (object);
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	stop_progress_pulsing (self);

	gs_upgrade_banner_clear_handle (self);
	g_clear_object (&priv->app);
	g_clear_object (&priv->store);
	g_clear_object (&priv->banner_provider);

	G_OBJECT_CLASS (gs_upgrade_banner_parent_class)->dispose (object);
}

static void
gs_upgrade_banner_map (GtkWidget *widget)
{
	GsUpgradeBanner *self = GS_UPGRADE_BANNER (widget);

	GTK_WIDGET_CLASS (gs_upgrade_banner_parent_class)->map (widget);

	schedule_app_refresh (self);
}

static void
gs_upgrade_banner_unmap (GtkWidget *widget)
{
	GsUpgradeBanner *self = GS_UPGRADE_BANNER (widget);

	stop_progress_pulsing (self);

	GTK_WIDGET_CLASS (gs_upgrade_banner_parent_class)->unmap (widget);
}

static void
gs_upgrade_banner_init (GsUpgradeBanner *self)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	gtk_widget_init_template (GTK_WIDGET (self));

	g_signal_connect (priv->button_upgrades_download, "clicked",
	                  G_CALLBACK (download_button_cb),
	                  self);
	g_signal_connect (priv->button_upgrades_install, "clicked",
	                  G_CALLBACK (install_button_cb),
	                  self);
	g_signal_connect (priv->button_upgrades_cancel, "clicked",
	                  G_CALLBACK (cancel_button_cb),
	                  self);
	g_signal_connect (priv->button_upgrades_install_cancel, "clicked",
	                  G_CALLBACK (cancel_button_cb),
	                  self);
}

static void
gs_upgrade_banner_class_init (GsUpgradeBannerClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->dispose = gs_upgrade_banner_dispose;

	widget_class->map = gs_upgrade_banner_map;
	widget_class->unmap = gs_upgrade_banner_unmap;

	signals [SIGNAL_DOWNLOAD_CLICKED] =
		g_signal_new ("download-clicked",
		              G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
		              G_STRUCT_OFFSET (GsUpgradeBannerClass, download_clicked),
		              NULL, NULL, g_cclosure_marshal_VOID__VOID,
		              G_TYPE_NONE, 0);

	signals [SIGNAL_INSTALL_CLICKED] =
		g_signal_new ("install-clicked",
		              G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
		              G_STRUCT_OFFSET (GsUpgradeBannerClass, install_clicked),
		              NULL, NULL, g_cclosure_marshal_VOID__VOID,
		              G_TYPE_NONE, 0);

	signals [SIGNAL_CANCEL_CLICKED] =
		g_signal_new ("cancel-clicked",
		              G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
		              G_STRUCT_OFFSET (GsUpgradeBannerClass, cancel_clicked),
		              NULL, NULL, g_cclosure_marshal_VOID__VOID,
		              G_TYPE_NONE, 0);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-upgrade-banner.ui");

	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, box_upgrades_info);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, box_upgrades_download);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, box_upgrades_downloading);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, box_upgrades_install);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, button_upgrades_download);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, button_upgrades_install);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, button_upgrades_cancel);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, button_upgrades_install_cancel);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, label_upgrades_summary);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, label_upgrades_title);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, label_download_info);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, label_upgrades_downloading);
	gtk_widget_class_bind_template_child_private (widget_class, GsUpgradeBanner, progressbar);
}

GtkWidget *
gs_upgrade_banner_new (void)
{
	GsUpgradeBanner *self;
	self = g_object_new (GS_TYPE_UPGRADE_BANNER,
			     "vexpand", FALSE,
			     NULL);
	return GTK_WIDGET (self);
}

#ifdef ENABLE_UI_TRACE
/* What the banner shows, for the UI trace of the flow tests: whether it is
 * visible, which of its boxes (download, downloading, install, pending)
 * and the progress of a download, none, unknown or a percentage */
void
gs_upgrade_banner_describe_ui (GsUpgradeBanner *self,
			       JsonBuilder     *builder)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);
	const gchar *box = "none";
	g_autofree gchar *progress = NULL;

	if (gtk_widget_get_visible (priv->box_upgrades_download))
		box = "download";
	else if (gtk_widget_get_visible (priv->box_upgrades_downloading))
		box = "downloading";
	else if (gtk_widget_get_visible (priv->box_upgrades_install))
		box = gtk_widget_get_visible (priv->button_upgrades_install) ? "install" : "pending";

	if (g_str_equal (box, "downloading"))
		progress = (priv->progress_pulse_id != 0) ? g_strdup ("unknown") :
			   g_strdup_printf ("%.0f", 100 * gtk_progress_bar_get_fraction (GTK_PROGRESS_BAR (priv->progressbar)));
	else
		progress = g_strdup ("none");

	json_builder_set_member_name (builder, "visible");
	json_builder_add_boolean_value (builder, gtk_widget_get_visible (GTK_WIDGET (self)) && priv->app != NULL);
	json_builder_set_member_name (builder, "box");
	json_builder_add_string_value (builder, box);
	json_builder_set_member_name (builder, "progress");
	json_builder_add_string_value (builder, progress);
}

/* Presses the Download or the Cancel button of the banner, as a user does */
gboolean
gs_upgrade_banner_click_ui (GsUpgradeBanner *self,
			    const gchar     *button)
{
	GsUpgradeBannerPrivate *priv = gs_upgrade_banner_get_instance_private (self);

	if (g_strcmp0 (button, "download") == 0)
		return gs_ui_trace_click (priv->button_upgrades_download);
	if (g_strcmp0 (button, "cancel") == 0)
		return gs_ui_trace_click (priv->button_upgrades_cancel);
	return FALSE;
}
#endif  /* ENABLE_UI_TRACE */
