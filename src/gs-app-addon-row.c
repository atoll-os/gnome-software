/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2012-2013 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2014-2016 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gi18n.h>

#include "gs-app-addon-row.h"

#include "gs-app-handle.h"
#include "gs-page.h"
#include "gs-progress-button.h"
#include "gs-ui-trace.h"

struct _GsAppAddonRow
{
	AdwActionRow	 parent_instance;

	GsApp		*app;
	GsStore		*store;  /* (owned) (nullable) */
	GsAppHandle	*handle;  /* (owned) (nullable), of app's key in store */
	gulong		 handle_notify_id;
	gboolean	 following_app;  /* reads the object, not the handle */
	guint		 refresh_id;
	GtkWidget	*label;
	GtkWidget	*buttons_stack;
	GtkWidget	*button_install;
	GtkWidget	*button_remove;

	/* the progress the active button shows, for the UI trace */
	gboolean	 shows_progress;
	guint		 shown_progress;
};

G_DEFINE_TYPE (GsAppAddonRow, gs_app_addon_row, ADW_TYPE_ACTION_ROW)

enum {
	SIGNAL_INSTALL_BUTTON_CLICKED,
	SIGNAL_REMOVE_BUTTON_CLICKED,
	SIGNAL_LAST
};

static guint signals [SIGNAL_LAST] = { 0 };

static void
app_addon_install_button_cb (GtkWidget *widget, GsAppAddonRow *row)
{
	g_signal_emit (row, signals[SIGNAL_INSTALL_BUTTON_CLICKED], 0);
}

static void
app_addon_remove_button_cb (GtkWidget *widget, GsAppAddonRow *row)
{
	g_signal_emit (row, signals[SIGNAL_REMOVE_BUTTON_CLICKED], 0);
}

/**
 * gs_app_addon_row_get_summary:
 *
 * Return value: PangoMarkup
 **/
static GString *
gs_app_addon_row_get_summary (GsAppAddonRow *row)
{
	const gchar *tmp = NULL;
	g_autofree gchar *escaped = NULL;

	/* try all these things in order */
	if (gs_app_handle_state_to_show (row->handle, row->app) == GS_APP_STATE_UNAVAILABLE)
		tmp = gs_app_get_summary_missing (row->app);
	if (tmp == NULL || (tmp != NULL && tmp[0] == '\0'))
		tmp = gs_app_get_summary (row->app);
	if (tmp == NULL || (tmp != NULL && tmp[0] == '\0'))
		tmp = gs_app_get_description (row->app);

	escaped = g_markup_escape_text (tmp, -1);
	return g_string_new (escaped);
}

void
gs_app_addon_row_refresh (GsAppAddonRow *row)
{
	g_autoptr(GString) str = NULL;
	gboolean show_install = FALSE, show_remove = FALSE;
	GtkWidget *active_button = NULL;
	GsAppState state;

	if (row->app == NULL)
		return;

	/* the state the store derives once it knows the addon, so an
	 * operation shows wherever it was asked for (ARCHITECTURE.md, 8.4) */
	state = gs_app_handle_state_to_show (row->handle, row->app);

	/* join the lines */
	str = gs_app_addon_row_get_summary (row);
	gs_utils_gstring_replace (str, "\n", " ");
	adw_action_row_set_subtitle (ADW_ACTION_ROW (row), str->str);
	adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row),
				       gs_app_get_name (row->app));

	/* update the state label */
	switch (state) {
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
		gtk_widget_set_visible (row->label, TRUE);
		gtk_label_set_label (GTK_LABEL (row->label), _("Pending"));
		break;
	case GS_APP_STATE_PENDING_INSTALL:
		gtk_widget_set_visible (row->label, TRUE);
		gtk_label_set_label (GTK_LABEL (row->label), _("Pending install"));
		break;
	case GS_APP_STATE_PENDING_REMOVE:
		gtk_widget_set_visible (row->label, TRUE);
		gtk_label_set_label (GTK_LABEL (row->label), _("Pending remove"));
		break;
	case GS_APP_STATE_INSTALLING:
		gtk_widget_set_visible (row->label, TRUE);
		gtk_label_set_label (GTK_LABEL (row->label), _("Installing"));
		break;
	case GS_APP_STATE_REMOVING:
		gtk_widget_set_visible (row->label, TRUE);
		gtk_label_set_label (GTK_LABEL (row->label), _("Removing"));
		break;
	case GS_APP_STATE_DOWNLOADING:
		gtk_widget_set_visible (row->label, TRUE);
		gtk_label_set_label (GTK_LABEL (row->label), _("Downloading"));
		break;
	default:
		gtk_widget_set_visible (row->label, FALSE);
		break;
	}

	/* update the checkbox, remove button, and activatable state */
	switch (state) {
	case GS_APP_STATE_QUEUED_FOR_INSTALL:
		show_install = FALSE;
		show_remove = !gs_app_has_quirk (row->app, GS_APP_QUIRK_COMPULSORY);
		gtk_widget_set_sensitive (row->button_remove, !gs_app_has_quirk (row->app, GS_APP_QUIRK_COMPULSORY));
		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
		break;
	case GS_APP_STATE_AVAILABLE:
	case GS_APP_STATE_AVAILABLE_LOCAL:
		show_install = TRUE;
		show_remove = FALSE;
		gtk_widget_set_sensitive (row->button_install, TRUE);
		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
		break;
	case GS_APP_STATE_UPDATABLE:
	case GS_APP_STATE_UPDATABLE_LIVE:
	case GS_APP_STATE_INSTALLED:
		show_install = FALSE;
		show_remove = !gs_app_has_quirk (row->app, GS_APP_QUIRK_COMPULSORY);
		gtk_widget_set_sensitive (row->button_remove, !gs_app_has_quirk (row->app, GS_APP_QUIRK_COMPULSORY));
		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
		break;
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_REMOVING:
	case GS_APP_STATE_DOWNLOADING:
		show_install = FALSE;
		show_remove = TRUE;
		gtk_widget_set_sensitive (row->button_remove, FALSE);
		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
		break;
	default:
		show_install = TRUE;
		show_remove = FALSE;
		gtk_widget_set_sensitive (row->button_install, FALSE);
		gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
		break;
	}

	g_assert (!(show_install && show_remove));
	active_button = show_install ? row->button_install : row->button_remove;

	/* do a fill bar for the current progress */
	switch (state) {
	case GS_APP_STATE_INSTALLING:
	case GS_APP_STATE_DOWNLOADING:
	case GS_APP_STATE_REMOVING:
		if (show_install || show_remove) {
			row->shown_progress = gs_app_handle_progress_to_show (row->handle, row->app);
			row->shows_progress = TRUE;
			gs_progress_button_set_progress (GS_PROGRESS_BUTTON (active_button),
			                                 row->shown_progress);
			gs_progress_button_set_show_progress (GS_PROGRESS_BUTTON (active_button), TRUE);
		}
		break;
	default:
		row->shows_progress = FALSE;
		gs_progress_button_set_show_progress (GS_PROGRESS_BUTTON (row->button_install), FALSE);
		gs_progress_button_set_show_progress (GS_PROGRESS_BUTTON (row->button_remove), FALSE);
		break;
	}

	gtk_widget_set_visible (row->buttons_stack, show_install || show_remove);
	gtk_stack_set_visible_child (GTK_STACK (row->buttons_stack), active_button);
}

GsApp *
gs_app_addon_row_get_addon (GsAppAddonRow *row)
{
	g_return_val_if_fail (GS_IS_APP_ADDON_ROW (row), NULL);
	return row->app;
}

static gboolean
gs_app_addon_row_refresh_idle (gpointer user_data)
{
	GsAppAddonRow *row = GS_APP_ADDON_ROW (user_data);

	row->refresh_id = 0;
	gs_app_addon_row_refresh (row);
	return G_SOURCE_REMOVE;
}

static void
gs_app_addon_row_schedule_refresh (GsAppAddonRow *row)
{
	if (row->refresh_id != 0)
		return;
	row->refresh_id = g_idle_add (gs_app_addon_row_refresh_idle, row);
}

static gboolean gs_app_addon_row_update_handle (GsAppAddonRow *row);

static void
gs_app_addon_row_notify_props_changed_cb (GsApp *app,
					  GParamSpec *pspec,
					  GsAppAddonRow *row)
{
	/* a store which does not know the addon yet may know its new key */
	if (g_strcmp0 (pspec->name, "state") == 0)
		gs_app_addon_row_update_handle (row);
	gs_app_addon_row_schedule_refresh (row);
}

/* Whether the row reads its addon's state and progress off the object
 * rather than the handle, as gs_app_handle_state_to_show() does while the
 * store does not know the addon, which is until its first operation: only
 * then does the row listen to the object. Returns whether that changed. */
static gboolean
gs_app_addon_row_follow_app (GsAppAddonRow *row)
{
	gboolean follow = !gs_app_handle_is_known (row->handle);

	if (follow == row->following_app)
		return FALSE;
	row->following_app = follow;

	g_signal_handlers_disconnect_by_func (row->app, gs_app_addon_row_notify_props_changed_cb, row);
	if (!follow)
		return TRUE;
	g_signal_connect_object (row->app, "notify::state",
				 G_CALLBACK (gs_app_addon_row_notify_props_changed_cb),
				 row, 0);
	g_signal_connect_object (row->app, "notify::progress",
				 G_CALLBACK (gs_app_addon_row_notify_props_changed_cb),
				 row, 0);
	return TRUE;
}

/* The row reads "state" and "progress" off the handle; when the addon
 * moved to another key, it takes the handle of that key. */
static void
gs_app_addon_row_handle_notify_cb (GObject    *object,
				   GParamSpec *pspec,
				   gpointer    user_data)
{
	GsAppAddonRow *row = GS_APP_ADDON_ROW (user_data);

	if (g_strcmp0 (pspec->name, "moved-to") == 0) {
		if (gs_app_addon_row_update_handle (row))
			gs_app_addon_row_schedule_refresh (row);
		return;
	}

	if (gs_app_addon_row_follow_app (row)) {
		gs_app_addon_row_schedule_refresh (row);
		return;
	}

	if (g_strcmp0 (pspec->name, "state") != 0 &&
	    g_strcmp0 (pspec->name, "progress") != 0)
		return;

	gs_app_addon_row_schedule_refresh (row);
}

/* Takes the store's handle for the key of the addon (ARCHITECTURE.md, 9.3);
 * the key can change while the plugins learn more about the addon.
 * Returns whether the handle changed. */
static gboolean
gs_app_addon_row_update_handle (GsAppAddonRow *row)
{
	if (!gs_store_bind_handle (row->store, row->app, &row->handle, &row->handle_notify_id,
				   G_CALLBACK (gs_app_addon_row_handle_notify_cb), row))
		return FALSE;
	gs_app_addon_row_follow_app (row);
	return TRUE;
}

static void
gs_app_addon_row_set_addon (GsAppAddonRow *row, GsApp *app)
{
	row->app = g_object_ref (app);

	/* without a handle yet, the row follows the object */
	gs_app_addon_row_follow_app (row);
	gs_app_addon_row_refresh (row);
}

/**
 * gs_app_addon_row_set_store:
 * @row: a #GsAppAddonRow
 * @store: (nullable): the #GsStore to take the addon's state from
 *
 * Makes the row show the state and progress the store derives for its
 * addon (ARCHITECTURE.md, 9.3), once the store knows the addon, rather
 * than the object's own. A row without a store takes the one of the page
 * it is shown on.
 */
void
gs_app_addon_row_set_store (GsAppAddonRow *row,
			    GsStore       *store)
{
	g_return_if_fail (GS_IS_APP_ADDON_ROW (row));

	if (!g_set_object (&row->store, store))
		return;
	if (gs_app_addon_row_update_handle (row))
		gs_app_addon_row_schedule_refresh (row);
}

static void
gs_app_addon_row_root (GtkWidget *widget)
{
	GsAppAddonRow *row = GS_APP_ADDON_ROW (widget);
	GtkWidget *page;

	GTK_WIDGET_CLASS (gs_app_addon_row_parent_class)->root (widget);

	if (row->store != NULL)
		return;
	page = gtk_widget_get_ancestor (widget, GS_TYPE_PAGE);
	if (page != NULL)
		gs_app_addon_row_set_store (row, gs_page_get_store (GS_PAGE (page)));
}

static void
gs_app_addon_row_dispose (GObject *object)
{
	GsAppAddonRow *row = GS_APP_ADDON_ROW (object);

	if (row->app)
		g_signal_handlers_disconnect_by_func (row->app, gs_app_addon_row_notify_props_changed_cb, row);
	if (row->handle != NULL)
		g_clear_signal_handler (&row->handle_notify_id, row->handle);
	g_clear_object (&row->handle);
	g_clear_object (&row->store);
	g_clear_handle_id (&row->refresh_id, g_source_remove);

	g_clear_object (&row->app);

	G_OBJECT_CLASS (gs_app_addon_row_parent_class)->dispose (object);
}

static void
gs_app_addon_row_class_init (GsAppAddonRowClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->dispose = gs_app_addon_row_dispose;
	widget_class->root = gs_app_addon_row_root;

	g_type_ensure (GS_TYPE_PROGRESS_BUTTON);

	signals [SIGNAL_INSTALL_BUTTON_CLICKED] =
		g_signal_new ("install-button-clicked",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	signals [SIGNAL_REMOVE_BUTTON_CLICKED] =
		g_signal_new ("remove-button-clicked",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, g_cclosure_marshal_VOID__VOID,
			      G_TYPE_NONE, 0);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-app-addon-row.ui");

	gtk_widget_class_bind_template_child (widget_class, GsAppAddonRow, label);
	gtk_widget_class_bind_template_child (widget_class, GsAppAddonRow, buttons_stack);
	gtk_widget_class_bind_template_child (widget_class, GsAppAddonRow, button_install);
	gtk_widget_class_bind_template_child (widget_class, GsAppAddonRow, button_remove);
}

static void
gs_app_addon_row_init (GsAppAddonRow *row)
{
	gtk_widget_init_template (GTK_WIDGET (row));

	g_signal_connect (row->button_install, "clicked",
			  G_CALLBACK (app_addon_install_button_cb), row);
	g_signal_connect (row->button_remove, "clicked",
			  G_CALLBACK (app_addon_remove_button_cb), row);
}

void
gs_app_addon_row_activate (GsAppAddonRow *row)
{
	GtkWidget *button;

	g_return_if_fail (GS_IS_APP_ADDON_ROW (row));

	if (!gtk_widget_get_visible (row->buttons_stack))
		return;

	button = gtk_stack_get_visible_child (GTK_STACK (row->buttons_stack));
	if (gtk_widget_get_sensitive (button))
		gtk_widget_activate (button);
}

GtkWidget *
gs_app_addon_row_new (GsApp *app)
{
	GtkWidget *row;

	g_return_val_if_fail (GS_IS_APP (app), NULL);

	row = g_object_new (GS_TYPE_APP_ADDON_ROW, NULL);
	gs_app_addon_row_set_addon (GS_APP_ADDON_ROW (row), app);
	return row;
}

#ifdef ENABLE_UI_TRACE
/* Adds what the row shows to the object being built, for the UI trace of
 * the flow tests: the addon, the state label, the button and its progress */
void
gs_app_addon_row_describe_ui (GsAppAddonRow *row,
                              JsonBuilder   *builder)
{
	GtkWidget *button = NULL;
	g_autofree gchar *progress = NULL;

	json_builder_set_member_name (builder, "id");
	json_builder_add_string_value (builder, gs_app_get_id (row->app));

	json_builder_set_member_name (builder, "label");
	if (gtk_widget_get_visible (row->label))
		json_builder_add_string_value (builder, gtk_label_get_label (GTK_LABEL (row->label)));
	else
		json_builder_add_null_value (builder);

	json_builder_set_member_name (builder, "button");
	if (gtk_widget_get_visible (row->buttons_stack))
		button = gtk_stack_get_visible_child (GTK_STACK (row->buttons_stack));
	if (button == NULL)
		json_builder_add_string_value (builder, "none");
	else if (gtk_widget_is_sensitive (button))
		json_builder_add_string_value (builder, button == row->button_install ? "install" : "remove");
	else
		json_builder_add_string_value (builder, button == row->button_install ? "install(off)" : "remove(off)");

	/* "none", "unknown" while it pulses, or the percentage */
	json_builder_set_member_name (builder, "progress");
	if (!row->shows_progress)
		progress = g_strdup ("none");
	else if (row->shown_progress == GS_APP_PROGRESS_UNKNOWN)
		progress = g_strdup ("unknown");
	else
		progress = g_strdup_printf ("%u%%", MIN (row->shown_progress, 100));
	json_builder_add_string_value (builder, progress);
}

/* Presses the visible button of the row, as long as a user could */
gboolean
gs_app_addon_row_click_ui (GsAppAddonRow *row)
{
	GtkWidget *button;

	if (!gtk_widget_get_visible (row->buttons_stack))
		return FALSE;
	button = gtk_stack_get_visible_child (GTK_STACK (row->buttons_stack));
	if (button == NULL || !gtk_widget_is_sensitive (button))
		return FALSE;
	return gs_ui_trace_click (button);
}
#endif  /* ENABLE_UI_TRACE */
