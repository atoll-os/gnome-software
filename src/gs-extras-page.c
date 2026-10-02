/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2015-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-extras-page.h"

#include "gs-app-row.h"
#include "gs-application.h"
#include "gs-language.h"
#include "gs-shell.h"
#include "gs-common.h"
#include "gs-query-view.h"
#include "gs-store.h"
#include "gs-utils.h"
#include "gs-vendor.h"
#include "gs-ui-trace.h"

#include <glib/gi18n.h>
#include <string.h>

typedef enum {
	GS_EXTRAS_PAGE_STATE_LOADING,
	GS_EXTRAS_PAGE_STATE_READY,
	GS_EXTRAS_PAGE_STATE_NO_RESULTS,
	GS_EXTRAS_PAGE_STATE_FAILED
} GsExtrasPageState;

typedef struct {
	gchar		*title;
	gchar		*search;
	GsAppQueryProvidesType search_provides_type;
	gchar		*search_filename;
	gchar		*package_filename;
	gchar		*url_not_found;
	GsExtrasPage	*self;

	GsQueryView	*view;		/* (owned) (nullable): the watched query
					 * (ARCHITECTURE.md, 3.2), for a provides-based search */
	GPtrArray	*shown_keys;	/* (owned) (nullable): the keys of the result
					 * the page last showed */
	gboolean	 shown_failed;	/* whether that result's last load failed */
	GsApp		*resolved_app;	/* (owned) (nullable): the file_to_app result, real
					 * app or the placeholder */
	GsApp		*missing_app;	/* (owned) (nullable): the page-local "not found"
					 * placeholder, made once, lazily */
	gboolean	 file_failed;	/* the file_to_app job itself failed */
} SearchData;

/* What the page shows for one entry of its combined list: a row bound to a
 * real key of a watched result (ARCHITECTURE.md, 9.3), or to a page-local
 * placeholder keyed by the SearchData which has no result (9.5's rule that
 * placeholders are not app state stays: they are never a store key). */
typedef struct {
	GsExtrasPage	*page;		/* (unowned): owns the entry */
	GRefString	*ref_key;	/* (owned) (nullable): the store's key, of a real row */
	GsApp		*app;		/* (owned) (nullable): the object a row of no store
					 * key shows; a real row follows its key's object
					 * itself (GsAppRow) */
	GsAppHandle	*handle;	/* (owned) (nullable): of the row's app, whose
					 * state the Install All button follows */
	gulong		 handle_notify_id;
	GtkWidget	*row;		/* (owned) */
} Entry;

/* One search_data's contribution to the combined list, for the refresh's
 * diff against the entries already shown. */
typedef struct {
	GsApp		*app;		/* (owned) (nullable): unset for a store key,
					 * whose object is taken when its row is made */
	gboolean	 is_store_key;	/* the hashtable key is the store's GRefString,
					 * not a SearchData pointer */
	const gchar	*missing_title;	/* (nullable) (unowned): set for a placeholder */
} WantedItem;

struct _GsExtrasPage
{
	GsPage			  parent_instance;

	GsPluginLoader		 *plugin_loader;
	GsStore			 *store;
	GCancellable		 *search_cancellable;
	GsShell			 *shell;
	GsExtrasPageState	  state;
	GtkSizeGroup		 *sizegroup_name;
	GtkSizeGroup		 *sizegroup_button_label;
	GtkSizeGroup		 *sizegroup_button_image;
	GPtrArray		 *array_search_data;
	GHashTable		 *entries;	/* (owned) gpointer (a GRefString or a
						 * SearchData) → (owned) Entry */
	GsExtrasPageMode	  mode;
	GsLanguage		 *language;
	GsVendor		 *vendor;
	gchar			 *caller_app_name;
	gchar			 *install_resources_ident;

	AdwStatusPage		 *failed_page;
	AdwStatusPage		 *no_results_page;
	GtkWidget		 *list_box_results;
	GtkWidget		 *scrolledwindow;
	GtkWidget		 *stack;
	GtkWidget		 *button_install_all;
};

G_DEFINE_TYPE (GsExtrasPage, gs_extras_page, GS_TYPE_PAGE)

typedef enum {
	PROP_VADJUSTMENT = 1,
	PROP_TITLE,
} GsExtrasPageProperty;

static void gs_extras_page_refresh (GsExtrasPage *self);
static void gs_extras_page_handle_notify_cb (GObject *object, GParamSpec *param, gpointer user_data);

static void
search_data_free (SearchData *search_data)
{
	if (search_data->self != NULL)
		g_object_unref (search_data->self);
	g_free (search_data->title);
	g_free (search_data->search);
	g_free (search_data->search_filename);
	g_free (search_data->package_filename);
	g_free (search_data->url_not_found);
	if (search_data->view != NULL)
		g_signal_handlers_disconnect_matched (search_data->view, G_SIGNAL_MATCH_DATA,
						      0, 0, NULL, NULL, search_data);
	g_clear_object (&search_data->view);
	g_clear_pointer (&search_data->shown_keys, g_ptr_array_unref);
	g_clear_object (&search_data->resolved_app);
	g_clear_object (&search_data->missing_app);
	g_slice_free (SearchData, search_data);
}

static void
entry_free (Entry *entry)
{
	if (entry->ref_key != NULL)
		g_ref_string_release (entry->ref_key);
	g_clear_object (&entry->app);
	if (entry->handle != NULL)
		g_clear_signal_handler (&entry->handle_notify_id, entry->handle);
	g_clear_object (&entry->handle);
	g_clear_object (&entry->row);
	g_free (entry);
}

static void
wanted_item_free (WantedItem *item)
{
	g_clear_object (&item->app);
	g_free (item);
}

/* @app: (transfer full) (nullable) */
static void
wanted_add (GHashTable  *wanted,
	   gpointer     key,
	   GsApp       *app,
	   gboolean     is_store_key,
	   const gchar *missing_title)
{
	WantedItem *item = g_new0 (WantedItem, 1);

	item->app = app;
	item->is_store_key = is_store_key;
	item->missing_title = missing_title;
	g_hash_table_insert (wanted, key, item);
}

static GsExtrasPageMode
gs_extras_page_mode_from_string (const gchar *str)
{
	if (g_strcmp0 (str, "install-package-files") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_FILES;
	if (g_strcmp0 (str, "install-provide-files") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_PROVIDE_FILES;
	if (g_strcmp0 (str, "install-package-names") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_NAMES;
	if (g_strcmp0 (str, "install-mime-types") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_MIME_TYPES;
	if (g_strcmp0 (str, "install-fontconfig-resources") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_FONTCONFIG_RESOURCES;
	if (g_strcmp0 (str, "install-gstreamer-resources") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_GSTREAMER_RESOURCES;
	if (g_strcmp0 (str, "install-plasma-resources") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_PLASMA_RESOURCES;
	if (g_strcmp0 (str, "install-printer-drivers") == 0)
		return GS_EXTRAS_PAGE_MODE_INSTALL_PRINTER_DRIVERS;

	g_assert_not_reached ();
}

const gchar *
gs_extras_page_mode_to_string (GsExtrasPageMode mode)
{
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_FILES)
		return "install-package-files";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_PROVIDE_FILES)
		return "install-provide-files";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_NAMES)
		return "install-package-names";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_MIME_TYPES)
		return "install-mime-types";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_FONTCONFIG_RESOURCES)
		return "install-fontconfig-resources";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_GSTREAMER_RESOURCES)
		return "install-gstreamer-resources";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_PLASMA_RESOURCES)
		return "install-plasma-resources";
	if (mode == GS_EXTRAS_PAGE_MODE_INSTALL_PRINTER_DRIVERS)
		return "install-printer-drivers";

	g_assert_not_reached ();
}

static gchar *
build_comma_separated_list (gchar **items)
{
	guint len;

	len = g_strv_length (items);
	if (len == 2) {
		/* TRANSLATORS: separator for a list of items */
		return g_strjoinv (_(" and "), items);
	} else {
		/* TRANSLATORS: separator for a list of items */
		return g_strjoinv (_(", "), items);
	}
}

static gchar *
build_title (GsExtrasPage *self)
{
	guint i;
	g_autofree gchar *titles = NULL;
	g_autoptr(GPtrArray) title_array = NULL;

	title_array = g_ptr_array_new ();
	for (i = 0; i < self->array_search_data->len; i++) {
		SearchData *search_data;

		search_data = g_ptr_array_index (self->array_search_data, i);
		g_ptr_array_add (title_array, search_data->title);
	}
	g_ptr_array_add (title_array, NULL);

	titles = build_comma_separated_list ((gchar **) title_array->pdata);

	switch (self->mode) {
	case GS_EXTRAS_PAGE_MODE_INSTALL_FONTCONFIG_RESOURCES:
		/* TRANSLATORS: App window title for fonts installation.
		   %s will be replaced by name of the script we're searching for. */
		return g_strdup_printf (ngettext ("Available fonts for the %s script",
		                                  "Available fonts for the %s scripts",
		                                  self->array_search_data->len),
		                        titles);
		break;
	default:
		/* TRANSLATORS: App window title for codec installation.
		   %s will be replaced by actual codec name(s) */
		return g_strdup_printf (ngettext ("Available software for %s",
		                                  "Available software for %s",
		                                  self->array_search_data->len),
		                        titles);
		break;
	}
}

static void
gs_extras_page_update_ui_state (GsExtrasPage *self)
{
	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_EXTRAS)
		return;

	/* stack */
	switch (self->state) {
	case GS_EXTRAS_PAGE_STATE_LOADING:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "spinner");
		break;
	case GS_EXTRAS_PAGE_STATE_READY:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "results");
		break;
	case GS_EXTRAS_PAGE_STATE_NO_RESULTS:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "no-results");
		break;
	case GS_EXTRAS_PAGE_STATE_FAILED:
		gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "failed");
		break;
	default:
		g_assert_not_reached ();
		break;
	}
}

static void
gs_extras_page_maybe_emit_installed_resources_done (GsExtrasPage *self)
{
	if (self->install_resources_ident && (
	    self->state == GS_EXTRAS_PAGE_STATE_LOADING ||
	    self->state == GS_EXTRAS_PAGE_STATE_NO_RESULTS ||
	    self->state == GS_EXTRAS_PAGE_STATE_FAILED)) {
		GsApplication *application;
		GError *op_error = NULL;

		/* When called during the LOADING state, it means the package is already installed */
		if (self->state == GS_EXTRAS_PAGE_STATE_NO_RESULTS) {
			g_set_error_literal (&op_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("Requested software not found"));
		} else if (self->state == GS_EXTRAS_PAGE_STATE_FAILED) {
			g_set_error_literal (&op_error, G_IO_ERROR, G_IO_ERROR_FAILED, _("Failed to find requested software"));
		}

		application = GS_APPLICATION (g_application_get_default ());
		gs_application_emit_install_resources_done (application, self->install_resources_ident, op_error);

		g_clear_pointer (&self->install_resources_ident, g_free);
		g_clear_error (&op_error);
	}
}

static void
gs_extras_page_set_state (GsExtrasPage *self,
                          GsExtrasPageState state)
{
	if (self->state == state)
		return;

	self->state = state;

	g_object_notify (G_OBJECT (self), "title");
	gs_extras_page_update_ui_state (self);
	gs_extras_page_maybe_emit_installed_resources_done (self);
}

/* A generic failure: the store's result set does not carry the error text
 * (ARCHITECTURE.md, 9.5 keeps only a `failed` bit), so unlike the old
 * per-callback message this cannot quote the plugin's own words. */
static void
gs_extras_page_show_failed (GsExtrasPage *self)
{
	adw_status_page_set_description (self->failed_page,
	                                 _("Failed to find any search results."));
	gs_extras_page_set_state (self, GS_EXTRAS_PAGE_STATE_FAILED);
}

static gboolean
gs_extras_page_can_install_app (GsApp      *app,
                                GsAppState  state)
{
	return state == GS_APP_STATE_AVAILABLE ||
	       state == GS_APP_STATE_AVAILABLE_LOCAL ||
	      (state == GS_APP_STATE_UNAVAILABLE && gs_app_get_url_missing (app) == NULL);
}

static void
app_row_button_clicked_cb (GsAppRow *app_row,
                           GsExtrasPage *self)
{
	GsApp *app = gs_app_row_get_app (app_row);
	/* act on what the row shows: the store's derived state (9.3) */
	GsAppState state = gs_app_row_get_state (app_row);

	if (state == GS_APP_STATE_UNAVAILABLE &&
	    gs_app_get_url_missing (app) != NULL) {
		gs_shell_show_uri (self->shell,
	                           gs_app_get_url_missing (app));
	} else if (gs_extras_page_can_install_app (app, state)) {
		gs_page_install_app (GS_PAGE (self), app, GS_SHELL_INTERACTION_FULL,
				     self->search_cancellable);
	} else if (state == GS_APP_STATE_INSTALLED) {
		gs_page_remove_app (GS_PAGE (self), app, self->search_cancellable);
	} else {
		g_critical ("extras: app in unexpected state %u", state);
	}
}

/* Recomputes the "Install All" button's visibility and sensitivity from the
 * rows currently shown, reading each row's handle-derived state (9.3)
 * rather than the object's own, which can lag behind an operation's
 * precedence (5.3, 8.4). */
static void
gs_extras_page_update_install_all (GsExtrasPage *self)
{
	guint n_can_install = 0;
	guint n_codecs = 0;

	for (GtkWidget *child = gtk_widget_get_first_child (self->list_box_results);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsApp *app;
		GsAppState state;

		if (!GS_IS_APP_ROW (child))
			continue;

		app = gs_app_row_get_app (GS_APP_ROW (child));
		state = gs_app_row_get_state (GS_APP_ROW (child));
		if (gs_extras_page_can_install_app (app, state))
			n_can_install++;
		if (gs_app_get_kind (app) == AS_COMPONENT_KIND_CODEC)
			n_codecs++;
	}

	gtk_widget_set_sensitive (self->button_install_all, TRUE);
	/* let install in bulk only codecs */
	gtk_widget_set_visible (self->button_install_all, n_can_install > 1 && n_can_install == n_codecs);
}

static void
gs_extras_page_button_install_all_cb (GtkWidget *button,
				      GsExtrasPage *self)
{
	for (GtkWidget *child = gtk_widget_get_first_child (self->list_box_results);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsApp *app;
		GsAppState state;

		if (!GS_IS_APP_ROW (child))
			continue;

		app = gs_app_row_get_app (GS_APP_ROW (child));
		state = gs_app_row_get_state (GS_APP_ROW (child));
		if (gs_extras_page_can_install_app (app, state)) {
			gs_page_install_app (GS_PAGE (self), app, GS_SHELL_INTERACTION_FULL,
					     self->search_cancellable);
		}
	}
}

/* Reads the store's derived state (9.3), not the object's own: an
 * operation's transient state is on the job table, and a row's button must
 * disable the moment ANY row starts one, not only its own. */
static void
gs_extras_page_handle_notify_cb (GObject    *object,
				 GParamSpec *param,
				 gpointer    user_data)
{
	Entry *entry = user_data;
	GsExtrasPage *self = entry->page;
	guint n_can_install = 0;
	gboolean any_busy = FALSE;

	/* the store saw the app move to another key: follow it, then
	 * recompute from the new key's record */
	if (g_strcmp0 (param->name, "moved-to") == 0)
		gs_store_bind_handle (self->store, gs_app_row_get_app (GS_APP_ROW (entry->row)),
				      &entry->handle, &entry->handle_notify_id,
				      G_CALLBACK (gs_extras_page_handle_notify_cb), entry);
	else if (g_strcmp0 (param->name, "state") != 0)
		return;

	/* No need to insensitive the button, when it's not visible */
	if (!gtk_widget_get_visible (self->button_install_all))
		return;

	for (GtkWidget *child = gtk_widget_get_first_child (self->list_box_results);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GsAppState state;

		if (!GS_IS_APP_ROW (child))
			continue;

		state = gs_app_row_get_state (GS_APP_ROW (child));
		if (state == GS_APP_STATE_INSTALLING ||
		    state == GS_APP_STATE_REMOVING ||
		    state == GS_APP_STATE_DOWNLOADING) {
			any_busy = TRUE;
			break;
		}
		if (gs_extras_page_can_install_app (gs_app_row_get_app (GS_APP_ROW (child)), state)) {
			n_can_install++;
			if (n_can_install > 1)
				break;
		}
	}

	gtk_widget_set_sensitive (self->button_install_all, !any_busy && n_can_install > 1);
}

static GsApp *
create_missing_app (SearchData *search_data)
{
	GsExtrasPage *self = search_data->self;
	GsApp *app;
	GString *summary_missing;
	g_autofree gchar *name = NULL;
	g_autofree gchar *url = NULL;

	app = gs_app_new ("missing-codec");

	/* TRANSLATORS: This string is used for codecs that weren't found */
	name = g_strdup_printf (_("%s not found"), search_data->title);
	gs_app_set_name (app, GS_APP_QUALITY_HIGHEST, name);

	/* TRANSLATORS: hyperlink title */
	url = g_strdup_printf ("<a href=\"%s\">%s</a>", search_data->url_not_found, _("on the website"));

	summary_missing = g_string_new ("");
	switch (self->mode) {
	case GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_FILES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No apps are available that provide the file %s."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get missing apps "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PROVIDE_FILES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No apps are available for %s support."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get missing apps "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_NAMES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("%s is not available."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get missing apps "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_MIME_TYPES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No apps are available for %s support."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get an app that can support this format "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_FONTCONFIG_RESOURCES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No fonts are available for the %s script support."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get additional fonts "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_GSTREAMER_RESOURCES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No addon codecs are available for the %s format."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get a codec that can play this format "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PLASMA_RESOURCES:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No Plasma resources are available for %s support."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
                 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get additional Plasma resources "
					"might be found %s."), search_data->title, url);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PRINTER_DRIVERS:
		/* TRANSLATORS: this is when we know about an app or
		 * addon, but it can't be listed for some reason */
		g_string_append_printf (summary_missing, _("No printer drivers are available for %s."), search_data->title);
		g_string_append (summary_missing, "\n");
		/* TRANSLATORS: first %s is the codec name, and second %s is a
		 * hyperlink with the "on the website" text */
		g_string_append_printf (summary_missing, _("Information about %s, as well as options "
					"for how to get a driver that supports this printer "
					"might be found %s."), search_data->title, url);

		break;
	default:
		g_assert_not_reached ();
		break;
	}
	gs_app_set_summary_missing (app, g_string_free (summary_missing, FALSE));

	gs_app_set_kind (app, AS_COMPONENT_KIND_GENERIC);
	gs_app_set_state (app, GS_APP_STATE_UNAVAILABLE);
	gs_app_set_url_missing (app, search_data->url_not_found);

	return app;
}

static gchar *
build_no_results_label (GsExtrasPage *self)
{
	GsApp *app = NULL;
	guint num = 0;
	g_autofree gchar *codec_titles = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(GPtrArray) array = NULL;
	GtkWidget *child;

	array = g_ptr_array_new ();
	for (child = gtk_widget_get_first_child (self->list_box_results);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		/* Might be a separator from list_header_func(). */
		if (!GS_IS_APP_ROW (child))
			continue;

		app = gs_app_row_get_app (GS_APP_ROW (child));
		g_ptr_array_add (array,
		                 g_object_get_data (G_OBJECT (child), "missing-title"));
		num++;
	}
	g_ptr_array_add (array, NULL);

	url = g_strdup_printf ("<a href=\"%s\">%s</a>",
	                       gs_app_get_url_missing (app),
                               /* TRANSLATORS: hyperlink title */
                               _("the documentation"));

	codec_titles = build_comma_separated_list ((gchar **) array->pdata);
	if (self->caller_app_name) {
		/* TRANSLATORS: no codecs were found. The first %s will be replaced by actual codec name(s),
		   the second %s is the app name, which requested the codecs, the third %s is a link titled "the documentation" */
		return g_strdup_printf (ngettext ("Unable to find the %s requested by %s. Please see %s for more information.",
						  "Unable to find the %s requested by %s. Please see %s for more information.",
						  num),
					codec_titles,
					self->caller_app_name,
					url);
	}

	/* TRANSLATORS: no codecs were found. First %s will be replaced by actual codec name(s), second %s is a link titled "the documentation" */
	return g_strdup_printf (ngettext ("Unable to find the %s you were searching for. Please see %s for more information.",
	                                  "Unable to find the %s you were searching for. Please see %s for more information.",
	                                  num),
	                        codec_titles,
	                        url);
}

static void
show_search_results (GsExtrasPage *self)
{
	GtkWidget *first_child, *child;
	GsApp *app;
	guint n_children;
	guint n_missing;

	/* count the number of rows with missing codecs */
	n_children = n_missing = 0;
	first_child = gtk_widget_get_first_child (self->list_box_results);
	for (child = first_child;
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		/* Might be a separator from list_header_func(). */
		if (!GS_IS_APP_ROW (child))
			continue;

		app = gs_app_row_get_app (GS_APP_ROW (child));
		if (g_strcmp0 (gs_app_get_id (app), "missing-codec") == 0) {
			n_missing++;
		}
		n_children++;
	}

	if (n_children == 0 || n_children == n_missing) {
		g_autofree gchar *str = NULL;

		/* no results */
		g_debug ("extras: failed to find any results, %u", n_missing);
		str = build_no_results_label (self);
		adw_status_page_set_description (self->no_results_page, str);
		gs_extras_page_set_state (self, GS_EXTRAS_PAGE_STATE_NO_RESULTS);
	} else {
		/* show what we got */
		g_debug ("extras: got %u search results, showing", n_children);
		gs_extras_page_set_state (self, GS_EXTRAS_PAGE_STATE_READY);

		if (n_children == 1) {
			/* switch directly to details view */
			g_debug ("extras: found one result, showing in details view");
			g_assert (first_child != NULL);
			app = gs_app_row_get_app (GS_APP_ROW (first_child));
			gs_shell_show_app (self->shell, app);
			if (gs_app_is_installed (app))
				gs_extras_page_maybe_emit_installed_resources_done (self);
		}
	}
}

static GtkWidget *
gs_extras_page_create_row (GsExtrasPage *self,
                          GsApp        *app,
                          const gchar  *missing_title)
{
	GtkWidget *app_row = gs_app_row_new (app);

	gs_app_row_set_store (GS_APP_ROW (app_row), self->store);
	gs_app_row_set_colorful (GS_APP_ROW (app_row), TRUE);
	gs_app_row_set_show_buttons (GS_APP_ROW (app_row), TRUE);

	if (missing_title != NULL)
		g_object_set_data_full (G_OBJECT (app_row), "missing-title", g_strdup (missing_title), g_free);

	g_signal_connect (app_row, "button-clicked",
	                  G_CALLBACK (app_row_button_clicked_cb),
	                  self);

	gs_app_row_set_size_groups (GS_APP_ROW (app_row),
				    self->sizegroup_name,
				    self->sizegroup_button_label,
				    self->sizegroup_button_image);

	return app_row;
}

static GsPluginRefineRequireFlags
gs_extras_page_get_search_require_flags (void)
{
	return GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_VERSION |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_HISTORY |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_ORIGIN_HOSTNAME |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_SETUP_ACTION |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_DESCRIPTION |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_LICENSE |
	       GS_PLUGIN_REFINE_REQUIRE_FLAGS_RATING;
}

/* A result replaced without new keys, as a watch or the start of a load
 * changed it, shows what it showed; only the failure of its first load
 * changes what the page shows without new keys */
static void
gs_extras_page_view_changed_cb (GsQueryView *view,
				SearchData  *search_data)
{
	const GsResultSet *result = gs_query_view_get_result (view);

	if (search_data->self == NULL || search_data->self->array_search_data == NULL)
		return;
	if (result != NULL &&
	    result->keys == search_data->shown_keys &&
	    (gs_result_set_get_status (result) == GS_RESULT_STATUS_FAILED) == search_data->shown_failed)
		return;
	gs_extras_page_refresh (search_data->self);
}

/* The query of @search_data, with the page's filters of now */
static GsAppQuery *
gs_extras_page_new_query (GsExtrasPage *self,
			  SearchData   *search_data)
{
	GsPluginRefineRequireFlags require_flags = gs_extras_page_get_search_require_flags ();

	if (search_data->search_filename != NULL) {
		const gchar *provides_files[2] = { search_data->search_filename, NULL };

		return gs_app_query_new ("provides-files", provides_files,
					 "refine-flags", GS_PLUGIN_REFINE_FLAGS_ALLOW_PACKAGES,
					 "refine-require-flags", require_flags,
					 "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
					 "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
					 NULL);
	}

	return gs_app_query_new ("provides-tag", search_data->search,
				 "provides-type", search_data->search_provides_type,
				 "refine-flags", GS_PLUGIN_REFINE_FLAGS_ALLOW_PACKAGES,
				 "refine-require-flags", require_flags,
				 "license-type", gs_page_get_query_license_type (GS_PAGE (self)),
				 "developer-verified-type", gs_page_get_query_developer_verified_type (GS_PAGE (self)),
				 NULL);
}

/* Watches @search_data's query, once (ARCHITECTURE.md, 3.2): the store's
 * result set is what the refresh reads from then on, and the runner
 * dispatches and re-dispatches the list job on its own. The query is
 * watched only while the page is shown; the shell searches before it
 * switches to the page, which then watches it (gs_extras_page_switch_to()). */
static void
gs_extras_page_ensure_watch (GsExtrasPage *self,
                            SearchData   *search_data)
{
	g_autoptr(GsAppQuery) query = NULL;

	if (search_data->view != NULL || search_data->package_filename != NULL)
		return;

	query = gs_extras_page_new_query (self, search_data);

	g_debug ("extras: watching query for '%s'", search_data->title);
	search_data->view = gs_query_view_new (self->store, NULL, GS_QUERY_PRIORITY_FOCUS);
	g_signal_connect (search_data->view, "changed",
			  G_CALLBACK (gs_extras_page_view_changed_cb), search_data);
	gs_query_view_set_query (search_data->view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL);
	gs_query_view_set_active (search_data->view, gs_page_is_active (GS_PAGE (self)));
}

/* Watches the queries of every search_data while the page is shown, and
 * stops watching them when it is left, so they are not kept at
 * %GS_QUERY_PRIORITY_FOCUS for the rest of the session; an unwatched
 * result keeps its keys, which the views show again at once */
static void
gs_extras_page_set_watching (GsExtrasPage *self,
			     gboolean      watching)
{
	if (self->array_search_data == NULL)
		return;

	for (guint i = 0; i < self->array_search_data->len; i++) {
		SearchData *search_data = g_ptr_array_index (self->array_search_data, i);

		if (search_data->view != NULL)
			gs_query_view_set_active (search_data->view, watching);
	}
}

/* Adds what @search_data's watched query shows to @wanted: its apps, or
 * the placeholder when it found none; and remembers the result shown, for
 * gs_extras_page_view_changed_cb() */
static void
gs_extras_page_add_query_result (GsExtrasPage  *self,
				 const GsState *state,
				 SearchData    *search_data,
				 GHashTable    *wanted,
				 gboolean      *any_loading,
				 gboolean      *any_failed)
{
	const GsResultSet *result = (search_data->view != NULL) ?
		gs_query_view_get_result (search_data->view) : NULL;

	g_clear_pointer (&search_data->shown_keys, g_ptr_array_unref);
	if (result != NULL)
		search_data->shown_keys = g_ptr_array_ref (result->keys);
	search_data->shown_failed = search_data->view != NULL &&
				    gs_query_view_get_status (search_data->view) == GS_RESULT_STATUS_FAILED;

	if (result == NULL || !result->loaded) {
		if (search_data->shown_failed)
			*any_failed = TRUE;
		else
			*any_loading = TRUE;
		return;
	}

	if (result->keys->len == 0) {
		if (search_data->missing_app == NULL)
			search_data->missing_app = create_missing_app (search_data);
		wanted_add (wanted, search_data, g_object_ref (search_data->missing_app), FALSE,
			   search_data->title);
		return;
	}

	for (guint i = 0; i < result->keys->len; i++)
		wanted_add (wanted, g_ptr_array_index (result->keys, i), NULL, TRUE, NULL);
}

/* Shows the store's combined result of every search_data (ARCHITECTURE.md,
 * 9.5): each one's watched query, or its one-shot file_to_app result, is
 * diffed against the rows already shown so an app which stays keeps its
 * row (9.2) — which is also what lets it keep showing while its own state
 * changes through the row's handle (9.3), with no reload at all. */
static void
gs_extras_page_refresh (GsExtrasPage *self)
{
	const GsState *state;
	g_autoptr(GHashTable) wanted = NULL;
	gboolean any_loading = FALSE;
	gboolean any_failed = FALSE;
	GHashTableIter iter;
	gpointer key, value;

	if (self->array_search_data == NULL)
		return;

	state = gs_store_get_state (self->store);
	wanted = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, (GDestroyNotify) wanted_item_free);

	for (guint i = 0; i < self->array_search_data->len; i++) {
		SearchData *search_data = g_ptr_array_index (self->array_search_data, i);

		if (search_data->package_filename != NULL) {
			if (search_data->file_failed) {
				any_failed = TRUE;
				continue;
			}
			if (search_data->resolved_app == NULL) {
				any_loading = TRUE;
				continue;
			}
			wanted_add (wanted, search_data, g_object_ref (search_data->resolved_app), FALSE,
				   (search_data->resolved_app == search_data->missing_app) ? search_data->title : NULL);
			continue;
		}

		gs_extras_page_add_query_result (self, state, search_data, wanted,
						 &any_loading, &any_failed);
	}

	/* rows no longer wanted leave; ARCHITECTURE.md 9.2's keyed diff is
	 * trivial here (add/remove only, GtkListBox does its own sorting) */
	g_hash_table_iter_init (&iter, self->entries);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		Entry *entry = value;

		if (g_hash_table_contains (wanted, key))
			continue;
		gtk_list_box_remove (GTK_LIST_BOX (self->list_box_results), entry->row);
		g_hash_table_iter_remove (&iter);
	}

	/* new keys get a row, made with the key's object; the row follows a
	 * new object of its key itself, so only a row of no store key is
	 * given one here. The Install All button follows the rows' states
	 * through their handles (ARCHITECTURE.md, 9.3), not the objects. */
	g_hash_table_iter_init (&iter, wanted);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		WantedItem *item = value;
		Entry *entry = g_hash_table_lookup (self->entries, key);
		g_autoptr(GsApp) app = NULL;

		if (entry != NULL) {
			if (item->is_store_key || entry->app == item->app)
				continue;
			g_set_object (&entry->app, item->app);
			gs_app_row_set_app (GS_APP_ROW (entry->row), entry->app);
			gs_store_bind_handle (self->store, entry->app, &entry->handle, &entry->handle_notify_id,
					      G_CALLBACK (gs_extras_page_handle_notify_cb), entry);
			continue;
		}

		app = item->is_store_key ? gs_store_dup_object (self->store, key) : g_object_ref (item->app);
		/* not reached: the store keeps the object of every key it
		 * was sent */
		if (app == NULL)
			continue;

		entry = g_new0 (Entry, 1);
		entry->page = self;
		if (item->is_store_key)
			entry->ref_key = g_ref_string_acquire (key);
		else
			entry->app = g_object_ref (app);
		entry->row = g_object_ref_sink (gs_extras_page_create_row (self, app, item->missing_title));
		gtk_list_box_append (GTK_LIST_BOX (self->list_box_results), entry->row);
		gs_store_bind_handle (self->store, app, &entry->handle, &entry->handle_notify_id,
				      G_CALLBACK (gs_extras_page_handle_notify_cb), entry);
		g_hash_table_insert (self->entries, key, entry);
	}

	if (any_failed)
		gs_extras_page_show_failed (self);
	else if (any_loading)
		gs_extras_page_set_state (self, GS_EXTRAS_PAGE_STATE_LOADING);
	else
		show_search_results (self);

	gs_extras_page_update_install_all (self);
}

static void
gs_extras_page_unwatch_all (GsExtrasPage *self)
{
	if (self->array_search_data == NULL)
		return;

	for (guint i = 0; i < self->array_search_data->len; i++) {
		SearchData *search_data = g_ptr_array_index (self->array_search_data, i);

		if (search_data->view != NULL) {
			g_signal_handlers_disconnect_by_func (search_data->view,
							      gs_extras_page_view_changed_cb, search_data);
			g_clear_object (&search_data->view);
			g_clear_pointer (&search_data->shown_keys, g_ptr_array_unref);
		}
	}
}

static void
file_to_app_cb (GObject *source_object,
                GAsyncResult *res,
                gpointer user_data)
{
	SearchData *search_data = (SearchData *) user_data;
	GsExtrasPage *self = search_data->self;
	GsPluginLoader *plugin_loader = GS_PLUGIN_LOADER (source_object);
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJobFileToApp) file_to_app_job = NULL;

	if (!gs_plugin_loader_job_process_finish (plugin_loader, res, (GsPluginJob **) &file_to_app_job, &error)) {
		if (g_error_matches (error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_CANCELLED) ||
		    g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			g_debug ("extras: search what provides cancelled");
			return;
		}
		if (g_error_matches (error,
				     GS_PLUGIN_ERROR,
				     GS_PLUGIN_ERROR_FAILED)) {
			g_debug ("extras: no search result for %s, showing as missing", search_data->title);
			if (search_data->missing_app == NULL)
				search_data->missing_app = create_missing_app (search_data);
			search_data->resolved_app = g_object_ref (search_data->missing_app);
		} else {
			g_warning ("failed to find any search results: %s", error->message);
			search_data->file_failed = TRUE;
		}
	} else {
		search_data->resolved_app = g_object_ref (gs_app_list_index (gs_plugin_job_file_to_app_get_result_list (file_to_app_job), 0));
	}

	gs_extras_page_refresh (self);
}

static void
gs_extras_page_load (GsExtrasPage *self, GPtrArray *array_search_data)
{
	GtkWidget *child;

	/* cancel any pending file_to_app searches */
	g_cancellable_cancel (self->search_cancellable);
	g_clear_object (&self->search_cancellable);
	self->search_cancellable = g_cancellable_new ();

	gtk_widget_set_visible (self->button_install_all, FALSE);

	gs_extras_page_unwatch_all (self);
	if (self->array_search_data != NULL)
		g_ptr_array_unref (self->array_search_data);
	self->array_search_data = g_ptr_array_ref (array_search_data);

	/* remove the previous search's rows */
	g_hash_table_remove_all (self->entries);
	while ((child = gtk_widget_get_first_child (self->list_box_results)) != NULL)
		gtk_list_box_remove (GTK_LIST_BOX (self->list_box_results), child);

	/* start new searches, separate one for each codec */
	for (guint i = 0; i < self->array_search_data->len; i++) {
		SearchData *search_data = g_ptr_array_index (self->array_search_data, i);

		if (search_data->package_filename != NULL) {
			g_autoptr (GFile) file = NULL;
			g_autoptr(GsPluginJob) plugin_job = NULL;

			file = g_file_new_for_path (search_data->package_filename);
			plugin_job = gs_plugin_job_file_to_app_new (file, GS_PLUGIN_FILE_TO_APP_FLAGS_INTERACTIVE,
								    gs_extras_page_get_search_require_flags ());
			g_debug ("resolving filename to app: '%s'", search_data->package_filename);
			gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
							    self->search_cancellable,
							    file_to_app_cb,
							    search_data);
		} else {
			g_debug ("searching what provides: '%s'", search_data->title);
			gs_extras_page_ensure_watch (self, search_data);
		}
	}

	gs_extras_page_refresh (self);

	/* the page title will have changed */
	g_object_notify (G_OBJECT (self), "title");
}

static void
gs_extras_page_search_package_files (GsExtrasPage *self, gchar **files)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; files[i] != NULL; i++) {
		SearchData *search_data;

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup (files[i]);
		search_data->package_filename = g_strdup (files[i]);
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_DEFAULT);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static void
gs_extras_page_search_provide_files (GsExtrasPage *self, gchar **files)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; files[i] != NULL; i++) {
		SearchData *search_data;

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup (files[i]);
		search_data->search_filename = g_strdup (files[i]);
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_DEFAULT);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static void
gs_extras_page_search_package_names (GsExtrasPage *self, gchar **package_names)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; package_names[i] != NULL; i++) {
		SearchData *search_data;

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup (package_names[i]);
		search_data->search = g_strdup (package_names[i]);
		search_data->search_provides_type = GS_APP_QUERY_PROVIDES_PACKAGE_NAME;
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_DEFAULT);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static void
gs_extras_page_search_mime_types (GsExtrasPage *self, gchar **mime_types)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; mime_types[i] != NULL; i++) {
		SearchData *search_data;

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup_printf (_("%s file format"), mime_types[i]);
		search_data->search = g_strdup (mime_types[i]);
		search_data->search_provides_type = GS_APP_QUERY_PROVIDES_MIME_HANDLER;
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_MIME);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static gchar *
font_tag_to_lang (const gchar *tag)
{
	if (g_str_has_prefix (tag, ":lang="))
		return g_strdup (tag + 6);

	return NULL;
}

static gchar *
gs_extras_page_font_tag_to_localised_name (GsExtrasPage *self, const gchar *tag)
{
	gchar *name;
	g_autofree gchar *lang = NULL;
	g_autofree gchar *language = NULL;

	/* use fontconfig to get the language code */
	lang = font_tag_to_lang (tag);
	if (lang == NULL) {
		g_warning ("Could not parse language tag '%s'", tag);
		return NULL;
	}

	/* convert to localisable name */
	language = gs_language_iso639_to_language (self->language, lang);
	if (language == NULL) {
		g_warning ("Could not match language code '%s' to an ISO639 language", lang);
		return NULL;
	}

	/* get translation, or return untranslated string */
	name = g_strdup (dgettext("iso_639", language));
	if (name == NULL)
		name = g_strdup (language);

	return name;
}

static void
gs_extras_page_search_fontconfig_resources (GsExtrasPage *self, gchar **resources)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; resources[i] != NULL; i++) {
		SearchData *search_data;

		search_data = g_slice_new0 (SearchData);
		search_data->title = gs_extras_page_font_tag_to_localised_name (self, resources[i]);
		search_data->search = g_strdup (resources[i]);
		search_data->search_provides_type = GS_APP_QUERY_PROVIDES_FONT;
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_FONT);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static void
gs_extras_page_search_gstreamer_resources (GsExtrasPage *self, gchar **resources)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; resources[i] != NULL; i++) {
		SearchData *search_data;
		g_auto(GStrv) parts = NULL;

		parts = g_strsplit (resources[i], "|", 2);

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup (parts[0]);
		search_data->search = g_strdup (parts[1]);
		search_data->search_provides_type = GS_APP_QUERY_PROVIDES_GSTREAMER;
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_CODEC);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static void
gs_extras_page_search_plasma_resources (GsExtrasPage *self, gchar **resources)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i;

	for (i = 0; resources[i] != NULL; i++) {
		SearchData *search_data;

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup (resources[i]);
		search_data->search = g_strdup (resources[i]);
		search_data->search_provides_type = GS_APP_QUERY_PROVIDES_PLASMA;
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_DEFAULT);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static void
gs_extras_page_search_printer_drivers (GsExtrasPage *self, gchar **device_ids)
{
	g_autoptr(GPtrArray) array_search_data = g_ptr_array_new_with_free_func ((GDestroyNotify) search_data_free);
	guint i, j;
	guint len;

	len = g_strv_length (device_ids);
	if (len > 1)
		/* hardcode for now as we only support one at a time */
		len = 1;

	/* make a list of provides tags */
	for (i = 0; i < len; i++) {
		SearchData *search_data;
		gchar *p;
		g_autofree gchar *tag = NULL;
		g_autofree gchar *mfg = NULL;
		g_autofree gchar *mdl = NULL;
		g_auto(GStrv) fields = NULL;

		fields = g_strsplit (device_ids[i], ";", 0);
		for (j = 0; fields != NULL && fields[j] != NULL && (mfg == NULL || mdl == NULL); j++) {
			if (mfg == NULL && g_str_has_prefix (fields[j], "MFG:"))
				mfg = g_strdup (fields[j] + 4);
			else if (mdl == NULL && g_str_has_prefix (fields[j], "MDL:"))
				mdl = g_strdup (fields[j] + 4);
		}

		if (!mfg || !mdl) {
			g_warning("invalid line '%s', missing field",
				    device_ids[i]);
			continue;
		}

		tag = g_strdup_printf ("%s;%s;", mfg, mdl);

		/* Replace spaces with underscores */
		for (p = tag; *p != '\0'; p++)
			if (*p == ' ')
				*p = '_';

		search_data = g_slice_new0 (SearchData);
		search_data->title = g_strdup_printf ("%s %s", mfg, mdl);
		search_data->search = g_ascii_strdown (tag, -1);
		search_data->search_provides_type = GS_APP_QUERY_PROVIDES_PS_DRIVER;
		search_data->url_not_found = gs_vendor_get_not_found_url (self->vendor, GS_VENDOR_URL_TYPE_HARDWARE);
		search_data->self = g_object_ref (self);
		g_ptr_array_add (array_search_data, search_data);
	}

	gs_extras_page_load (self, array_search_data);
}

static gchar *
gs_extras_page_get_app_name (const gchar *desktop_id)
{
	g_autoptr(GDesktopAppInfo) app_info = NULL;

	if (!desktop_id || !*desktop_id)
		return NULL;

	app_info = g_desktop_app_info_new (desktop_id);
	if (!app_info)
		return NULL;

	return g_strdup (g_app_info_get_display_name (G_APP_INFO (app_info)));
}

void
gs_extras_page_search (GsExtrasPage  *self,
                       const gchar   *mode_str,
                       gchar        **resources,
                       const gchar   *desktop_id,
                       const gchar   *ident)
{
	GsExtrasPageMode old_mode;

	old_mode = self->mode;
	self->mode = gs_extras_page_mode_from_string (mode_str);

	if (old_mode != self->mode)
		g_object_notify (G_OBJECT (self), "title");

	g_clear_pointer (&self->caller_app_name, g_free);
	self->caller_app_name = gs_extras_page_get_app_name (desktop_id);
	g_clear_pointer (&self->install_resources_ident, g_free);
	self->install_resources_ident = (ident && *ident) ? g_strdup (ident) : NULL;

	switch (self->mode) {
	case GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_FILES:
		gs_extras_page_search_package_files (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PROVIDE_FILES:
		gs_extras_page_search_provide_files (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PACKAGE_NAMES:
		gs_extras_page_search_package_names (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_MIME_TYPES:
		gs_extras_page_search_mime_types (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_FONTCONFIG_RESOURCES:
		gs_extras_page_search_fontconfig_resources (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_GSTREAMER_RESOURCES:
		gs_extras_page_search_gstreamer_resources (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PLASMA_RESOURCES:
		gs_extras_page_search_plasma_resources (self, resources);
		break;
	case GS_EXTRAS_PAGE_MODE_INSTALL_PRINTER_DRIVERS:
		gs_extras_page_search_printer_drivers (self, resources);
		break;
	default:
		g_assert_not_reached ();
		break;
	}
}

static void
gs_extras_page_switch_to (GsPage *page)
{
	GsExtrasPage *self = GS_EXTRAS_PAGE (page);

	if (gs_shell_get_mode (self->shell) != GS_SHELL_MODE_EXTRAS) {
		g_warning ("Called switch_to(codecs) when in mode %s",
			   gs_shell_get_mode_string (self->shell));
		return;
	}

	gs_extras_page_set_watching (self, TRUE);
	gs_extras_page_update_ui_state (self);
}

static void
gs_extras_page_switch_from (GsPage *page)
{
	GsExtrasPage *self = GS_EXTRAS_PAGE (page);

	gs_extras_page_set_watching (self, FALSE);
}

/* The filters are part of the queries: each search watches the query of
 * the new filters, and the page shows its result once it is there */
static void
gs_extras_page_query_filters_changed (GsPage *page)
{
	GsExtrasPage *self = GS_EXTRAS_PAGE (page);
	gboolean changed = FALSE;

	if (self->array_search_data == NULL)
		return;

	for (guint i = 0; i < self->array_search_data->len; i++) {
		SearchData *search_data = g_ptr_array_index (self->array_search_data, i);
		g_autoptr(GsAppQuery) query = NULL;

		if (search_data->view == NULL)
			continue;

		query = gs_extras_page_new_query (self, search_data);
		if (gs_query_view_set_query (search_data->view, query, GS_PLUGIN_LIST_APPS_FLAGS_NONE, NULL, NULL))
			changed = TRUE;
	}

	if (changed)
		gs_extras_page_refresh (self);
}

static void
row_activated_cb (GtkListBox *list_box,
                  GtkListBoxRow *row,
                  GsExtrasPage *self)
{
	GsApp *app;

	app = gs_app_row_get_app (GS_APP_ROW (row));

	if (gs_app_get_state (app) == GS_APP_STATE_UNAVAILABLE &&
	    gs_app_get_url_missing (app) != NULL) {
		gs_shell_show_uri (self->shell,
		                   gs_app_get_url_missing (app));
	} else {
		gs_shell_show_app (self->shell, app);
	}
}

static gchar *
get_app_sort_key (GsApp *app)
{
	GString *key = NULL;
	g_autofree gchar *sort_name = NULL;

	key = g_string_sized_new (64);

	/* sort missing apps as last */
	switch (gs_app_get_state (app)) {
	case GS_APP_STATE_UNAVAILABLE:
		g_string_append (key, "9:");
		break;
	default:
		g_string_append (key, "1:");
		break;
	}

	/* finally, sort by short name */
	if (gs_app_get_name (app) != NULL) {
		sort_name = gs_utils_sort_key (gs_app_get_name (app));
		g_string_append (key, sort_name);
	}

	return g_string_free (key, FALSE);
}

static gint
list_sort_func (GtkListBoxRow *a,
                GtkListBoxRow *b,
                gpointer user_data)
{
	GsApp *a1 = gs_app_row_get_app (GS_APP_ROW (a));
	GsApp *a2 = gs_app_row_get_app (GS_APP_ROW (b));
	g_autofree gchar *key1 = get_app_sort_key (a1);
	g_autofree gchar *key2 = get_app_sort_key (a2);

	/* compare the keys according to the algorithm above */
	return g_strcmp0 (key1, key2);
}

static void
list_header_func (GtkListBoxRow *row,
                  GtkListBoxRow *before,
                  gpointer user_data)
{
	GtkWidget *header;

	/* first entry */
	header = gtk_list_box_row_get_header (row);
	if (before == NULL) {
		gtk_list_box_row_set_header (row, NULL);
		return;
	}

	/* already set */
	if (header != NULL)
		return;

	/* set new */
	header = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
	gtk_list_box_row_set_header (row, header);
}

static gboolean
gs_extras_page_setup (GsPage *page,
                      GsShell *shell,
                      GsPluginLoader *plugin_loader,
                      GCancellable *cancellable,
                      GError **error)
{
	GsExtrasPage *self = GS_EXTRAS_PAGE (page);
	GtkWidget *box;

	g_return_val_if_fail (GS_IS_EXTRAS_PAGE (self), TRUE);

	self->shell = shell;

	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));

	g_signal_connect (self->list_box_results, "row-activated",
			  G_CALLBACK (row_activated_cb), self);
	gtk_list_box_set_header_func (GTK_LIST_BOX (self->list_box_results),
				      list_header_func,
				      self, NULL);
	gtk_list_box_set_sort_func (GTK_LIST_BOX (self->list_box_results),
				    list_sort_func,
				    self, NULL);

	box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
	gs_page_set_header_end_widget (GS_PAGE (self), box);
	self->button_install_all = gtk_button_new_with_mnemonic (_("Install _All"));
	gtk_widget_set_visible (self->button_install_all, FALSE);
	gtk_box_prepend (GTK_BOX (box), self->button_install_all);
	g_signal_connect (self->button_install_all, "clicked",
			  G_CALLBACK (gs_extras_page_button_install_all_cb),
			  self);

	return TRUE;
}

static void
gs_extras_page_get_property (GObject    *object,
                             guint       prop_id,
                             GValue     *value,
                             GParamSpec *pspec)
{
	GsExtrasPage *self = GS_EXTRAS_PAGE (object);

	switch ((GsExtrasPageProperty) prop_id) {
	case PROP_VADJUSTMENT:
		g_value_set_object (value, gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->scrolledwindow)));
		break;
	case PROP_TITLE:
		switch (self->state) {
		case GS_EXTRAS_PAGE_STATE_LOADING:
		case GS_EXTRAS_PAGE_STATE_READY:
			g_value_take_string (value, build_title (self));
			break;
		case GS_EXTRAS_PAGE_STATE_NO_RESULTS:
		case GS_EXTRAS_PAGE_STATE_FAILED:
			g_value_set_string (value, _("Unable to Find Requested Software"));
			break;
		default:
			g_assert_not_reached ();
			break;
		}
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_extras_page_set_property (GObject      *object,
                             guint         prop_id,
                             const GValue *value,
                             GParamSpec   *pspec)
{
	switch ((GsExtrasPageProperty) prop_id) {
	case PROP_VADJUSTMENT:
	case PROP_TITLE:
		/* Read-only */
		g_assert_not_reached ();
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_extras_page_dispose (GObject *object)
{
	GsExtrasPage *self = GS_EXTRAS_PAGE (object);

	g_cancellable_cancel (self->search_cancellable);
	g_clear_object (&self->search_cancellable);

	gs_extras_page_unwatch_all (self);
	g_clear_pointer (&self->entries, g_hash_table_unref);
	g_clear_object (&self->store);

	g_clear_object (&self->sizegroup_name);
	g_clear_object (&self->sizegroup_button_label);
	g_clear_object (&self->sizegroup_button_image);
	g_clear_object (&self->language);
	g_clear_object (&self->vendor);
	g_clear_object (&self->plugin_loader);

	g_clear_pointer (&self->array_search_data, g_ptr_array_unref);
	g_clear_pointer (&self->caller_app_name, g_free);
	g_clear_pointer (&self->install_resources_ident, g_free);

	G_OBJECT_CLASS (gs_extras_page_parent_class)->dispose (object);
}

static void
gs_extras_page_init (GsExtrasPage *self)
{
	g_autoptr(GError) error = NULL;

	gtk_widget_init_template (GTK_WIDGET (self));

	self->state = GS_EXTRAS_PAGE_STATE_LOADING;
	self->sizegroup_name = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_label = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->sizegroup_button_image = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
	self->vendor = gs_vendor_new ();
	self->entries = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, (GDestroyNotify) entry_free);

	/* map ISO639 to language names */
	self->language = gs_language_new ();
	gs_language_populate (self->language, &error);
	if (error != NULL)
		g_error ("Failed to map ISO639 to language names: %s", error->message);
}

static void
gs_extras_page_class_init (GsExtrasPageClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPageClass *page_class = GS_PAGE_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_extras_page_get_property;
	object_class->set_property = gs_extras_page_set_property;
	object_class->dispose = gs_extras_page_dispose;

	page_class->switch_to = gs_extras_page_switch_to;
	page_class->switch_from = gs_extras_page_switch_from;
	page_class->query_filters_changed = gs_extras_page_query_filters_changed;
	page_class->setup = gs_extras_page_setup;

	g_object_class_override_property (object_class, PROP_VADJUSTMENT, "vadjustment");
	g_object_class_override_property (object_class, PROP_TITLE, "title");

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-extras-page.ui");

	gtk_widget_class_bind_template_child (widget_class, GsExtrasPage, failed_page);
	gtk_widget_class_bind_template_child (widget_class, GsExtrasPage, no_results_page);
	gtk_widget_class_bind_template_child (widget_class, GsExtrasPage, list_box_results);
	gtk_widget_class_bind_template_child (widget_class, GsExtrasPage, scrolledwindow);
	gtk_widget_class_bind_template_child (widget_class, GsExtrasPage, stack);
}

GsExtrasPage *
gs_extras_page_new (void)
{
	GsExtrasPage *self;
	self = g_object_new (GS_TYPE_EXTRAS_PAGE, NULL);
	return GS_EXTRAS_PAGE (self);
}

#ifdef ENABLE_UI_TRACE
/* Adds what the page shows to the object being built, for the UI trace of
 * the flow tests */
void
gs_extras_page_describe_ui (GsExtrasPage *self,
                            JsonBuilder  *builder)
{
	json_builder_set_member_name (builder, "stack");
	json_builder_add_string_value (builder, gtk_stack_get_visible_child_name (GTK_STACK (self->stack)));
	json_builder_set_member_name (builder, "rows");
	json_builder_begin_array (builder);
	for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_results);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row))
		gs_ui_trace_add_app_row (builder, row);
	json_builder_end_array (builder);

	json_builder_set_member_name (builder, "ids");
	json_builder_begin_array (builder);
	for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_results);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row)) {
		if (GS_IS_APP_ROW (row))
			json_builder_add_string_value (builder, gs_app_get_id (gs_app_row_get_app (GS_APP_ROW (row))));
	}
	json_builder_end_array (builder);
}

/* Presses a button of the page: "install <id>" is the button of the row of
 * the app */
gboolean
gs_extras_page_click_ui (GsExtrasPage *self,
                         const gchar  *button)
{
	const gchar *id;

	if (!g_str_has_prefix (button, "install "))
		return FALSE;

	id = button + strlen ("install ");
	for (GtkWidget *row = gtk_widget_get_first_child (self->list_box_results);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row)) {
		if (GS_IS_APP_ROW (row) &&
		    g_strcmp0 (gs_app_get_id (gs_app_row_get_app (GS_APP_ROW (row))), id) == 0)
			return gs_ui_trace_click_row_button (row);
	}

	return FALSE;
}
#endif  /* ENABLE_UI_TRACE */
