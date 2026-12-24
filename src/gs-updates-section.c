/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013-2017 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2018 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib/gi18n.h>
#include <gio/gio.h>

#include "gs-app-row.h"
#include "gs-app-update-details-dialog.h"
#include "gs-application.h"
#include "gs-page.h"
#include "gs-common.h"
#include "gs-progress-button.h"
#include "gs-result-model.h"
#include "gs-section-keys.h"
#include "gs-store.h"
#include "gs-updates-section.h"
#include "gs-utils.h"
#include "gs-ui-trace.h"

struct _GsUpdatesSection
{
	GtkBox			 parent_instance;

	GtkWidget		*button_cancel;
	GtkWidget		*button_download;
	GtkWidget		*button_stack;
	GtkWidget		*button_update;
	GtkWidget		*description;
	GtkWidget		*listbox;
	GtkWidget		*listbox_box;
	GtkWidget		*section_header;
	GtkWidget		*title;

	GsResultModel		*model;		/* (owned), the keys shown */
	GHashTable		*handles;	/* (owned) GRefString key → (owned) HandleEntry, of @keys */
	gulong			 committed_id;
	gboolean		 states_changed;	/* a handle notified "state" since the last commit */
	gboolean		 progress_changed;	/* or "progress" */
	GHashTable		*apps;		/* (owned) GRefString key → (owned) GsApp, of the keys shown */
	GsSectionKeys		*section_keys;	/* (owned), the section's keys and the leaving ones (9.6) */
	GsStore			*store;		/* (owned) */
	guint64			 update_job;	/* the job of the section's Update All, or 0 */
	GArray			*download_jobs;	/* (owned) (element-type guint64), of the
						 * section's downloads, of all its apps or of
						 * one row's */
	gboolean		 update_do_reboot;
	gboolean		 update_do_reboot_notification;

	GsUpdatesSectionKind	 kind;
	GCancellable		*cancellable;
	GsPage			*page; /* (transfer none) */
	GsPluginLoader		*plugin_loader;
	GtkSizeGroup		*sizegroup_name;
	GtkSizeGroup		*sizegroup_button_label;
	GtkSizeGroup		*sizegroup_button_image;
	GtkSizeGroup		*sizegroup_header;
	gboolean		 is_narrow;
	gboolean		 buttons_grouped;
};

G_DEFINE_TYPE (GsUpdatesSection, gs_updates_section, GTK_TYPE_BOX)

/* The section's handle of one of its keys, and its handler */
typedef struct {
	GsAppHandle	*handle;  /* (owned) */
	gulong		 notify_id;
} HandleEntry;

static void
handle_entry_free (HandleEntry *entry)
{
	g_clear_signal_handler (&entry->notify_id, entry->handle);
	g_object_unref (entry->handle);
	g_free (entry);
}

typedef enum {
	PROP_IS_NARROW = 1,
	PROP_COUNTER,
} GsUpdatesSectionProperty;

static GParamSpec *obj_props[PROP_COUNTER + 1] = { NULL, };

static gboolean
_listbox_keynav_failed_cb (GsUpdatesSection *self, GtkDirectionType direction, GtkListBox *listbox)
{
	GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (listbox));

	if (!root)
		return FALSE;

	if (direction != GTK_DIR_UP && direction != GTK_DIR_DOWN)
		return FALSE;

	return gtk_widget_child_focus (GTK_WIDGET (root), direction == GTK_DIR_UP ? GTK_DIR_TAB_BACKWARD : GTK_DIR_TAB_FORWARD);
}

static void
gs_updates_section_run_download (GsUpdatesSection *self,
				 GsApp *only_app);

static void
_app_row_button_clicked_cb (GsAppRow *app_row, GsUpdatesSection *self)
{
	GsApp *app = gs_app_row_get_app (app_row);
	g_autoptr(GCancellable) cancellable = NULL;

	if (gs_app_row_get_state (app_row) != GS_APP_STATE_UPDATABLE_LIVE)
		return;
	if (gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT) &&
	    !gs_app_is_downloaded (app)) {
		gs_updates_section_run_download (self, app);
		return;
	}
	/* this one app's own, not the section's Update All cancellable
	 * (6.10): it must not cancel the rest of the section's updates */
	cancellable = g_cancellable_new ();
	gs_page_update_app (GS_PAGE (self->page), app, cancellable);
}

static void gs_updates_section_states_changed (GsUpdatesSection *self);
static void gs_updates_section_sync_handles (GsUpdatesSection *self);

static void _row_unrevealed_cb (GsAppRow         *app_row,
				GsUpdatesSection *self);

/* Makes the row of an app entering the section */
static GtkWidget *
_create_row_cb (gpointer item,
		gpointer user_data)
{
	GsUpdatesSection *self = GS_UPDATES_SECTION (user_data);
	GRefString *key = gs_app_handle_get_key (GS_APP_HANDLE (item));
	GsApp *app = g_hash_table_lookup (self->apps, key);
	GtkWidget *app_row;

	g_assert (app != NULL);
	GS_UI_TRACE_EVENT ("row-created", "updates");

	app_row = gs_app_row_new (app);
	g_object_set_data_full (G_OBJECT (app_row), "gs-updates-section-key",
				g_ref_string_acquire (key), (GDestroyNotify) g_ref_string_release);
	gs_app_row_set_store (GS_APP_ROW (app_row), self->store);
	gs_app_row_set_show_description (GS_APP_ROW (app_row), FALSE);
	gs_app_row_set_show_update (GS_APP_ROW (app_row), TRUE);
	gs_app_row_set_show_buttons (GS_APP_ROW (app_row), TRUE);
	g_signal_connect (app_row, "button-clicked",
			  G_CALLBACK (_app_row_button_clicked_cb),
			  self);
	g_signal_connect_object (app_row, "unrevealed",
				 G_CALLBACK (_row_unrevealed_cb), self, 0);
	gs_app_row_set_size_groups (GS_APP_ROW (app_row),
				    self->sizegroup_name,
				    self->sizegroup_button_label,
				    self->sizegroup_button_image);
	g_object_bind_property (G_OBJECT (self), "is-narrow",
				app_row, "is-narrow",
				G_BINDING_SYNC_CREATE);
	return app_row;
}

static GObject *
_model_item_cb (GRefString *key,
		gpointer    user_data)
{
	GsUpdatesSection *self = GS_UPDATES_SECTION (user_data);

	return G_OBJECT (gs_store_get_handle (self->store, key));
}

/* The section's current keys */
static GRefString **
_current_keys (GsUpdatesSection *self,
	       guint            *out_n_keys)
{
	return gs_section_keys_get_current (self->section_keys, out_n_keys);
}

/* The row which shows @key, or %NULL */
static GsAppRow *
_row_for_key (GsUpdatesSection *self,
	      GRefString       *key)
{
	guint n = g_list_model_get_n_items (G_LIST_MODEL (self->model));

	for (guint i = 0; i < n; i++) {
		if (gs_result_model_get_key (self->model, i) == key) {
			GtkListBoxRow *row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (self->listbox), (gint) i);

			return GS_IS_APP_ROW (row) ? GS_APP_ROW (row) : NULL;
		}
	}
	return NULL;
}

static void
_show_keys (GsUpdatesSection  *self,
	    GRefString       **keys,
	    guint              n_keys)
{
	gs_result_model_set_keys (self->model, keys, n_keys);
	gtk_widget_set_visible (GTK_WIDGET (self), n_keys > 0);
}

/* Shows the keys of @section_keys (ARCHITECTURE.md, 9.6). The row of every
 * leaving key slides shut: a key which just left, and one whose sliding
 * row the diff replaced as it moved. Such a key stops leaving instead if
 * it is current again, as its new row shows it. Neither changes the keys
 * shown. Then the objects of the keys no longer shown go. */
static void
_sync_rows (GsUpdatesSection *self)
{
	g_autoptr(GPtrArray) settle = g_ptr_array_new ();
	GRefString **shown;
	guint n_shown;
	GHashTableIter iter;
	gpointer key;

	shown = gs_section_keys_get_shown (self->section_keys, &n_shown);
	_show_keys (self, shown, n_shown);

	for (guint i = 0; i < n_shown; i++) {
		if (gs_section_keys_is_leaving (self->section_keys, shown[i]))
			g_ptr_array_add (settle, shown[i]);
	}
	for (guint i = 0; i < settle->len; i++) {
		GRefString *leaving = g_ptr_array_index (settle, i);
		GsAppRow *row = _row_for_key (self, leaving);

		if (row != NULL && gs_app_row_is_unrevealing (row))
			continue;
		if (row != NULL && !gs_section_keys_is_current (self->section_keys, leaving))
			gs_app_row_unreveal (row);
		else
			gs_section_keys_row_gone (self->section_keys, leaving, NULL);
	}

	/* a leaving key without a row is gone at once */
	shown = gs_section_keys_get_shown (self->section_keys, &n_shown);
	_show_keys (self, shown, n_shown);

	g_hash_table_iter_init (&iter, self->apps);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		if (!gs_section_keys_is_shown (self->section_keys, key))
			g_hash_table_iter_remove (&iter);
	}

#ifdef ENABLE_UI_TRACE
	{
		g_autofree gchar *problem = NULL;

		if (!gs_section_keys_check (self->section_keys, &problem))
			g_critical ("Updates section keys: %s", problem);
	}
#endif
}

/* A row slid shut: its key leaves the model, and an app which came back
 * meanwhile gets a new row, as its old one is hidden */
static void
_row_unrevealed_cb (GsAppRow         *app_row,
		    GsUpdatesSection *self)
{
	GRefString *key = g_object_get_data (G_OBJECT (app_row), "gs-updates-section-key");
	g_autoptr(GPtrArray) without = g_ptr_array_new ();

	/* only the row which shows the key: a row the model dropped is gone */
	if (key == NULL || self->section_keys == NULL || _row_for_key (self, key) != app_row)
		return;

	if (gs_section_keys_row_gone (self->section_keys, key, without))
		_show_keys (self, (GRefString **) without->pdata, without->len);
	_sync_rows (self);

	/* the rows shown changed */
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_COUNTER]);
}

/**
 * gs_updates_section_set_keys:
 * @self: a #GsUpdatesSection
 * @keys: (array length=n_keys): the keys of the updates the section shows,
 *   in order
 * @apps: (array length=n_keys): the object of each key, which a new row
 *   shows first and the section's operations run on
 * @n_keys: the number of @keys
 *
 * Shows the updates of @keys. The section's model changes by a keyed diff
 * (ARCHITECTURE.md, 9.2), so the rows of the updates which stay are kept,
 * and a row is made only for an update which entered. The row of an update
 * which left slides shut before its key leaves the model (9.6).
 */
void
gs_updates_section_set_keys (GsUpdatesSection  *self,
			     GRefString       **keys,
			     GsApp            **apps,
			     guint              n_keys)
{
	g_autoptr(GPtrArray) leaving = g_ptr_array_new ();

	g_return_if_fail (GS_IS_UPDATES_SECTION (self));

	/* the objects are needed by the rows made in the diff */
	for (guint i = 0; i < n_keys; i++)
		g_hash_table_replace (self->apps, g_ref_string_acquire (keys[i]), g_object_ref (apps[i]));

	/* a row which stays follows its key's object itself (GsAppRow); the
	 * rows of the keys which left slide shut */
	gs_section_keys_set (self->section_keys, keys, n_keys, leaving);
	_sync_rows (self);

	/* the updates of a system which updates live are no app updates */
	if (self->kind == GS_UPDATES_SECTION_KIND_ONLINE) {
		gboolean has_system = FALSE;

		for (guint i = 0; i < n_keys && !has_system; i++)
			has_system = gs_app_get_special_kind (apps[i]) == GS_APP_SPECIAL_KIND_OS_UPDATE;
		gtk_label_set_label (GTK_LABEL (self->title),
				     has_system ? C_("Apps to be updated", "Updates") : _("App Updates"));
	}

	/* the buttons and the counter follow the apps, as when a state
	 * changes; this also clears a Cancel whose apps all left */
	gs_updates_section_sync_handles (self);
	gs_updates_section_states_changed (self);
}

/**
 * gs_updates_section_shows_key:
 * @self: a #GsUpdatesSection
 * @key: a key
 *
 * Returns: whether a row of the section shows @key, including a row which
 *   slides shut
 */
gboolean
gs_updates_section_shows_key (GsUpdatesSection *self,
			      GRefString       *key)
{
	g_return_val_if_fail (GS_IS_UPDATES_SECTION (self), FALSE);

	return gs_section_keys_is_shown (self->section_keys, key);
}

/**
 * gs_updates_section_get_n_rows:
 * @self: a #GsUpdatesSection
 *
 * Returns: the rows shown, including those being unrevealed
 */
guint
gs_updates_section_get_n_rows (GsUpdatesSection *self)
{
	g_return_val_if_fail (GS_IS_UPDATES_SECTION (self), 0);

	return g_list_model_get_n_items (G_LIST_MODEL (self->model));
}
static void
_cancel_trigger_failed_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	g_autoptr(GsUpdatesSection) self = GS_UPDATES_SECTION (g_steal_pointer (&user_data));
	g_autoptr(GError) error = NULL;

	if (!gs_plugin_loader_job_process_finish (self->plugin_loader, res, NULL, &error)) {
		g_warning ("failed to cancel trigger: %s", error->message);
		return;
	}
}

static void
_reboot_failed_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
	g_autoptr(GsUpdatesSection) self = GS_UPDATES_SECTION (g_steal_pointer (&user_data));
	g_autoptr(GError) error = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	guint n_keys = 0;

	/* get result */
	if (gs_utils_invoke_reboot_finish (source, res, &error))
		return;

	if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug ("Calling reboot had been cancelled");
	else if (error != NULL)
		g_warning ("Calling reboot failed: %s", error->message);

	/* Cancel trigger. The app list might have changed while this async
	 * function was in flight. If so, ignore it. */
	if (self->section_keys != NULL && (_current_keys (self, &n_keys), n_keys > 0)) {
		plugin_job = gs_plugin_job_cancel_offline_update_new (GS_PLUGIN_CANCEL_OFFLINE_UPDATE_FLAGS_INTERACTIVE);
		gs_plugin_loader_job_process_async (self->plugin_loader, plugin_job,
						    NULL,
						    _cancel_trigger_failed_cb,
						    g_object_ref (self));
	} else {
		g_debug ("App list changed while waiting for reboot; not cancelling reboot trigger.");
	}
}

static gboolean
_all_offline_updates_downloaded (GsUpdatesSection *self)
{
	guint n_keys;
	GRefString **keys = _current_keys (self, &n_keys);

	/* use the download size to figure out what is downloaded and what not */
	for (guint i = 0; i < n_keys; i++) {
		GsApp *app = g_hash_table_lookup (self->apps, keys[i]);
		if (!gs_app_is_downloaded (app))
			return FALSE;
	}

	return TRUE;
}

/* The state the section takes the update of @key to be in: the one the
 * store derives, as its row shows it (ARCHITECTURE.md, 8.4) */
static GsAppState
gs_updates_section_get_state (GsUpdatesSection *self,
			      GRefString       *key)
{
	HandleEntry *entry = g_hash_table_lookup (self->handles, key);

	return gs_app_handle_state_to_show (entry != NULL ? entry->handle : NULL,
					    g_hash_table_lookup (self->apps, key));
}

static guint
gs_updates_section_count_busy_apps (GsUpdatesSection *self)
{
	guint busy = 0;
	guint n_keys;
	GRefString **keys = _current_keys (self, &n_keys);

	for (guint i = 0; i < n_keys; i++) {
		GsAppState state = gs_updates_section_get_state (self, keys[i]);

		if (state == GS_APP_STATE_INSTALLING ||
		    state == GS_APP_STATE_REMOVING ||
		    state == GS_APP_STATE_DOWNLOADING) {
			busy++;
		}
	}

	return busy;
}

/* Hide progress buttons in the stack pages, to avoid gdk_frame_clock_paint_idle()
 * being called even when the button is not visible.
 *
 * FIXME: This is a workaround for https://gitlab.gnome.org/GNOME/gtk/-/issues/1025 */
static void
_set_button_stack_visible_child (GsUpdatesSection *self,
				 const gchar *child_name)
{
	if (self->button_cancel != NULL)
		gtk_widget_set_visible (self->button_cancel, g_strcmp0 (child_name, "cancel") == 0);
	if (self->button_download != NULL)
		gtk_widget_set_visible (self->button_download, g_strcmp0 (child_name, "download") == 0);
	if (self->button_update != NULL)
		gtk_widget_set_visible (self->button_update, g_strcmp0 (child_name, "update") == 0);

	gtk_stack_set_visible_child_name (GTK_STACK (self->button_stack), child_name);
}

/* Whether everything in the section is installed already, by a plugin whose
 * updates only want a restart after it */
static gboolean
_only_restart_is_left (GsUpdatesSection *self)
{
	guint n_keys;
	GRefString **keys = _current_keys (self, &n_keys);

	for (guint i = 0; i < n_keys; i++) {
		GsApp *app = g_hash_table_lookup (self->apps, keys[i]);

		if (g_strcmp0 (gs_app_get_metadata_item (app, "GnomeSoftware::only-restart"), "True") != 0)
			return FALSE;
	}
	return n_keys > 0;
}

static void
_update_buttons (GsUpdatesSection *self)
{
	guint busy, len;

	/* operation in progress */
	if (self->cancellable != NULL) {
		gtk_widget_set_sensitive (self->button_cancel,
					  !g_cancellable_is_cancelled (self->cancellable));
		_set_button_stack_visible_child (self, "cancel");
		gtk_widget_set_visible (GTK_WIDGET (self->button_stack), TRUE);
		return;
	}

	_current_keys (self, &len);
	busy = gs_updates_section_count_busy_apps (self);

	gtk_widget_set_sensitive (self->button_update, busy == 0 || busy < len);

	if (self->kind == GS_UPDATES_SECTION_KIND_OFFLINE_FIRMWARE ||
	    self->kind == GS_UPDATES_SECTION_KIND_OFFLINE) {
		if (_all_offline_updates_downloaded (self))
			_set_button_stack_visible_child (self, "update");
		else
			_set_button_stack_visible_child (self, "download");

		gtk_widget_set_visible (GTK_WIDGET (self->button_stack), TRUE);
		if (_only_restart_is_left (self))
			gs_progress_button_set_label (GS_PROGRESS_BUTTON (self->button_update), _("_Restart"));
		else
			/* TRANSLATORS: This is the button for installing all
			 * offline updates */
			gs_progress_button_set_label (GS_PROGRESS_BUTTON (self->button_update), _("_Restart & Update…"));
	} else if (self->kind == GS_UPDATES_SECTION_KIND_ONLINE) {
		_set_button_stack_visible_child (self, "update");
		gtk_widget_set_visible (GTK_WIDGET (self->button_stack), TRUE);
		/* TRANSLATORS: This is the button for upgrading all
		 * online-updatable apps */
		gs_progress_button_set_label (GS_PROGRESS_BUTTON (self->button_update), _("U_pdate All"));
	} else {
		gtk_widget_set_visible (GTK_WIDGET (self->button_stack), FALSE);
	}

}

/* If reporting an error, we want to highlight the app from the job if (and only
 * if) the job was explicitly constructed for a single app. */
static GsApp *
get_app_from_job (GsPluginJob *job)
{
	GsAppList *list;

	if (!GS_IS_PLUGIN_JOB_UPDATE_APPS (job))
		return NULL;

	list = gs_plugin_job_update_apps_get_apps (GS_PLUGIN_JOB_UPDATE_APPS (job));
	if (list != NULL && gs_app_list_length (list) == 1)
		return gs_app_list_index (list, 0);

	return NULL;
}

static void _update_progress (GsUpdatesSection *self);

/* The Update All of the section ended: what the store ran for its intent */
static void
_update_all_finished (GsUpdatesSection *self,
		      const GsJobEnd   *end)
{
	GsPluginJob *plugin_job = (end->plugin_job != NULL) ? GS_PLUGIN_JOB (end->plugin_job) : NULL;
	gboolean do_reboot = self->update_do_reboot;
	gboolean do_reboot_notification = self->update_do_reboot_notification;

	self->update_job = 0;

	if (end->outcome != GS_JOB_OUTCOME_OK) {
		if (end->error != NULL && plugin_job != NULL)
			gs_plugin_loader_claim_job_error (self->plugin_loader,
							  plugin_job,
							  get_app_from_job (plugin_job),
							  end->error);
		goto out;
	}

	/* trigger reboot if any app was not updatable live */
	if (do_reboot) {
		gs_utils_invoke_reboot_async (NULL, _reboot_failed_cb, g_object_ref (self));

	/* when we are not doing an offline update, show a notification
	 * if any app requires a reboot */
	} else if (do_reboot_notification && plugin_job != NULL) {
		gs_utils_reboot_notify (gs_plugin_job_update_apps_get_apps (GS_PLUGIN_JOB_UPDATE_APPS (plugin_job)), TRUE);
	}

out:
	if (self->download_jobs->len == 0)
		g_clear_object (&self->cancellable);
	_update_buttons (self);
}

/* The download of the section ended: what the store ran for its intent */
static void
_download_finished (GsUpdatesSection *self,
		    const GsJobEnd   *end)
{
	GsPluginJob *plugin_job = (end->plugin_job != NULL) ? GS_PLUGIN_JOB (end->plugin_job) : NULL;

	if (end->outcome != GS_JOB_OUTCOME_OK) {
		if (end->error != NULL && plugin_job != NULL)
			gs_plugin_loader_claim_job_error (self->plugin_loader,
							  plugin_job,
							  get_app_from_job (plugin_job),
							  end->error);
	} else if (!gs_page_is_active_and_focused (self->page)) {
		g_autoptr(GNotification) notif = NULL;

		notif = g_notification_new (_("Software Updates Downloaded"));
		g_notification_set_body (notif, _("Updates are ready to be installed"));
		g_notification_set_default_action_and_target (notif, "app.set-mode", "s", "updates");
		/* last the notification for an hour */
		gs_application_send_notification (GS_APPLICATION (g_application_get_default ()), "updates-downloaded", notif, 60);
	}

	/* the Cancel stays while another of the section's jobs runs */
	if (self->download_jobs->len == 0 && self->update_job == 0)
		g_clear_object (&self->cancellable);
	_update_buttons (self);
	_update_progress (self);
}

/* Removes @job from @jobs; returns whether it was there */
static gboolean
_take_job (GArray  *jobs,
	   guint64  job)
{
	for (guint i = 0; i < jobs->len; i++) {
		if (g_array_index (jobs, guint64, i) != job)
			continue;
		g_array_remove_index_fast (jobs, i);
		return TRUE;
	}
	return FALSE;
}

/* The jobs which ended in a commit: the section follows the end of the
 * Update All and of the downloads the store ran for it, by their jobs */
static void
_jobs_ended (GsUpdatesSection *self,
	     GPtrArray        *ended)
{
	for (guint i = 0; ended != NULL && i < ended->len; i++) {
		const GsJobEnd *end = g_ptr_array_index (ended, i);

		if (self->update_job != 0 && end->id == self->update_job)
			_update_all_finished (self, end);
		else if (_take_job (self->download_jobs, end->id))
			_download_finished (self, end);
	}
}

/* The intents of a commit which made no job, as every app had one already:
 * the section follows nothing for them */
static void
_jobs_refused (GsUpdatesSection *self,
	       GArray           *refused)
{
	gboolean followed = FALSE;

	for (guint i = 0; refused != NULL && i < refused->len; i++) {
		guint64 job = g_array_index (refused, guint64, i);

		if (self->update_job != 0 && job == self->update_job) {
			self->update_job = 0;
			followed = TRUE;
		} else if (_take_job (self->download_jobs, job)) {
			followed = TRUE;
		}
	}
	if (!followed)
		return;
	if (self->download_jobs->len == 0 && self->update_job == 0)
		g_clear_object (&self->cancellable);
	_update_buttons (self);
	_update_progress (self);
}

/* Posts @intent for the apps of the section and returns the id of the job
 * it makes (ARCHITECTURE.md, 8.2), or 0 if no app has a key; the commit
 * refuses it if every app has a job already (_jobs_refused()) */
static guint64
_post_intent_for_all (GsUpdatesSection *self,
		      GsIntentKind      intent)
{
	guint n_keys;
	GRefString **keys = _current_keys (self, &n_keys);
	g_autoptr(GPtrArray) apps = g_ptr_array_sized_new (n_keys);

	for (guint i = 0; i < n_keys; i++)
		g_ptr_array_add (apps, g_hash_table_lookup (self->apps, keys[i]));
	return gs_store_post_intent_for_apps (self->store, intent, (GsApp * const *) apps->pdata, apps->len);
}

static void
_button_cancel_clicked_cb (GsUpdatesSection *self)
{
	/* an Update All and the downloads are cancelled by their jobs */
	if (self->update_job != 0)
		gs_store_post (self->store, gs_msg_new_intent (GS_INTENT_CANCEL, NULL, self->update_job));
	for (guint i = 0; i < self->download_jobs->len; i++)
		gs_store_post (self->store, gs_msg_new_intent (GS_INTENT_CANCEL, NULL,
							       g_array_index (self->download_jobs, guint64, i)));
	g_cancellable_cancel (self->cancellable);
	_update_buttons (self);
}

/* Downloads the updates of the section, or of @only_app, for a later
 * install: an intent, as an Update All (ARCHITECTURE.md, 8.2), so the
 * store shows the progress of its apps and the section the progress of
 * the job */
static void
gs_updates_section_run_download (GsUpdatesSection *self,
				 GsApp *only_app) /* (nullable) */
{
	guint64 job;

	g_application_withdraw_notification (g_application_get_default (), "updates-downloaded");

	/* every app may be downloading already, in which case the commit
	 * refuses the job */
	if (only_app != NULL)
		job = gs_store_post_intent_for_apps (self->store, GS_INTENT_DOWNLOAD_UPDATES, &only_app, 1);
	else
		job = _post_intent_for_all (self, GS_INTENT_DOWNLOAD_UPDATES);
	if (job == 0)
		return;

	g_array_append_val (self->download_jobs, job);
	if (self->cancellable == NULL)
		self->cancellable = g_cancellable_new ();
	_update_buttons (self);
	_update_progress (self);
}

static void
_button_download_clicked_cb (GsUpdatesSection *self)
{
	gs_updates_section_run_download (self, NULL);
}

static void
_button_update_all_clicked_cb (GsUpdatesSection *self)
{
	gboolean do_reboot = FALSE;
	gboolean do_reboot_notification = FALSE;
	GRefString **keys;
	guint n_keys;

	if (self->kind == GS_UPDATES_SECTION_KIND_OFFLINE_FIRMWARE ||
	    self->kind == GS_UPDATES_SECTION_KIND_OFFLINE) {
		do_reboot = TRUE;
	}

	/* look at each app in turn */
	keys = _current_keys (self, &n_keys);
	for (guint i = 0; i < n_keys; i++) {
		GsApp *app = g_hash_table_lookup (self->apps, keys[i]);

		if (!do_reboot && gs_app_get_state (app) == GS_APP_STATE_UPDATABLE)
			do_reboot = TRUE;
		if (!do_reboot_notification && gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT))
			do_reboot_notification = TRUE;
	}

	/* the update is an intent, as for one app (ARCHITECTURE.md, 8.2), so
	 * the store observes it and every page shows it; every app may be
	 * updated already, in which case the commit refuses the job */
	self->update_do_reboot = do_reboot;
	self->update_do_reboot_notification = do_reboot_notification;
	self->update_job = _post_intent_for_all (self, GS_INTENT_UPDATE);
	if (self->update_job != 0 && self->cancellable == NULL)
		self->cancellable = g_cancellable_new ();
	_update_buttons (self);
}

static void
_setup_section_header (GsUpdatesSection *self)
{
	/* get labels and buttons for everything */
	switch (self->kind) {
	case GS_UPDATES_SECTION_KIND_OFFLINE_FIRMWARE:
		/* TRANSLATORS: This is the header for system firmware that
		 * requires a reboot to apply */
		gtk_label_set_label (GTK_LABEL (self->title), _("Integrated Firmware"));
		break;
	case GS_UPDATES_SECTION_KIND_OFFLINE:
		/* TRANSLATORS: This is the header for offline OS and offline
		 * app updates that require a reboot to apply */
		gtk_label_set_label (GTK_LABEL (self->title), _("Requires Restart"));
		break;
	case GS_UPDATES_SECTION_KIND_ONLINE:
		/* TRANSLATORS: This is the header for online runtime and
		 * app updates, typically flatpaks or snaps */
		gtk_label_set_label (GTK_LABEL (self->title), _("App Updates"));
		break;
	case GS_UPDATES_SECTION_KIND_ONLINE_FIRMWARE:
		/* TRANSLATORS: This is the header for device firmware that can
		 * be installed online */
		gtk_label_set_label (GTK_LABEL (self->title), _("Device Firmware"));
		break;
	default:
		g_assert_not_reached ();
	}
}

static void
_app_row_activated_cb (GsUpdatesSection *self, GtkListBoxRow *row)
{
	GsApp *app = gs_app_row_get_app (GS_APP_ROW (row));
	GtkWidget *dialog;
	g_autofree gchar *str = NULL;

	/* debug */
	str = gs_app_to_string (app);
	g_debug ("%s", str);

	dialog = gs_app_update_details_dialog_new (self->plugin_loader, app);
	adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (gs_page_get_shell (self->page)));
}

static void
gs_updates_section_show (GtkWidget *widget)
{
	_update_buttons (GS_UPDATES_SECTION (widget));

	GTK_WIDGET_CLASS (gs_updates_section_parent_class)->show (widget);
}

static void
gs_updates_section_get_property (GObject    *object,
                                 guint       prop_id,
                                 GValue     *value,
                                 GParamSpec *pspec)
{
	GsUpdatesSection *self = GS_UPDATES_SECTION (object);

	switch ((GsUpdatesSectionProperty) prop_id) {
	case PROP_IS_NARROW:
		g_value_set_boolean (value, gs_updates_section_get_is_narrow (self));
		break;
	case PROP_COUNTER:
		g_value_set_uint (value, gs_updates_section_get_counter (self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_updates_section_set_property (GObject      *object,
                                 guint         prop_id,
                                 const GValue *value,
                                 GParamSpec   *pspec)
{
	GsUpdatesSection *self = GS_UPDATES_SECTION (object);

	switch ((GsUpdatesSectionProperty) prop_id) {
	case PROP_IS_NARROW:
		gs_updates_section_set_is_narrow (self, g_value_get_boolean (value));
		break;
	case PROP_COUNTER:
		/* Read only */
		g_assert_not_reached ();
		return;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_updates_section_dispose (GObject *object)
{
	GsUpdatesSection *self = GS_UPDATES_SECTION (object);

	g_clear_object (&self->cancellable);
	if (self->store != NULL)
		g_clear_signal_handler (&self->committed_id, self->store);
	g_clear_pointer (&self->handles, g_hash_table_unref);
	g_clear_object (&self->model);
	g_clear_pointer (&self->apps, g_hash_table_unref);
	g_clear_pointer (&self->section_keys, gs_section_keys_free);
	g_clear_object (&self->store);
	g_clear_pointer (&self->download_jobs, g_array_unref);
	g_clear_object (&self->plugin_loader);
	g_clear_object (&self->sizegroup_name);
	g_clear_object (&self->sizegroup_button_label);
	g_clear_object (&self->sizegroup_button_image);
	g_clear_object (&self->sizegroup_header);
	self->button_download = NULL;
	self->button_update = NULL;
	self->button_cancel = NULL;
	self->button_stack = NULL;
	self->page = NULL;

	G_OBJECT_CLASS (gs_updates_section_parent_class)->dispose (object);
}

static void
gs_updates_section_class_init (GsUpdatesSectionClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

	object_class->get_property = gs_updates_section_get_property;
	object_class->set_property = gs_updates_section_set_property;
	object_class->dispose = gs_updates_section_dispose;
	widget_class->show = gs_updates_section_show;

	/**
	 * GsUpdatesSection:is-narrow:
	 *
	 * Whether the section is in narrow mode.
	 *
	 * In narrow mode, the section will take up less horizontal space, doing
	 * so by e.g. using icons rather than labels in buttons. This is needed
	 * to keep the UI useable on small form-factors like smartphones.
	 *
	 * Since: 41
	 */
	obj_props[PROP_IS_NARROW] =
		g_param_spec_boolean ("is-narrow", NULL, NULL,
				      FALSE,
				      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * GsUpdatesSection:counter:
	 *
	 * Counter of the number of not-yet-installed updates.
	 *
	 * This is the number of updates in this section which are updateable,
	 * downloading or installing.
	 *
	 * Since: 49
	 */
	obj_props[PROP_COUNTER] =
		g_param_spec_uint ("counter", NULL, NULL,
				   0, G_MAXUINT, 0,
				   G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/Software/gs-updates-section.ui");

	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, button_cancel);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, button_download);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, button_stack);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, button_update);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, description);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, listbox);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, listbox_box);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, section_header);
	gtk_widget_class_bind_template_child (widget_class, GsUpdatesSection, title);
	gtk_widget_class_bind_template_callback (widget_class, _app_row_activated_cb);
	gtk_widget_class_bind_template_callback (widget_class, _button_cancel_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, _button_download_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, _button_update_all_clicked_cb);
	gtk_widget_class_bind_template_callback (widget_class, _listbox_keynav_failed_cb);
}

/* In a wide window the buttons of all sections are as wide as each other. In
 * a narrow one that would make each as wide as the longest label there can
 * be, and leave no room for the title of the section. */
static void
gs_updates_section_update_button_width (GsUpdatesSection *self)
{
	GtkWidget *buttons[] = {
		self->button_cancel,
		self->button_download,
		self->button_update,
	};

	gboolean group = !self->is_narrow && self->sizegroup_button_label != NULL;

	for (gsize i = 0; i < G_N_ELEMENTS (buttons); i++) {
		GsProgressButton *button = GS_PROGRESS_BUTTON (buttons[i]);

		if (group && !self->buttons_grouped)
			gs_progress_button_set_size_groups (button, self->sizegroup_button_label, self->sizegroup_button_image);
		else if (!group && self->buttons_grouped)
			gs_progress_button_unset_size_groups (button, self->sizegroup_button_label, self->sizegroup_button_image);
		gs_progress_button_set_wrap (button, self->is_narrow);
	}
	self->buttons_grouped = group;
	gtk_stack_set_hhomogeneous (GTK_STACK (self->button_stack), !self->is_narrow);
}

void
gs_updates_section_set_size_groups (GsUpdatesSection *self,
				    GtkSizeGroup *name,
				    GtkSizeGroup *button_label,
				    GtkSizeGroup *button_image,
				    GtkSizeGroup *header)
{
	g_return_if_fail (GS_IS_UPDATES_SECTION (self));

	g_set_object (&self->sizegroup_name, name);
	g_set_object (&self->sizegroup_button_label, button_label);
	g_set_object (&self->sizegroup_button_image, button_image);
	g_set_object (&self->sizegroup_header, header);

	gs_updates_section_update_button_width (self);
	gtk_size_group_add_widget (self->sizegroup_header, self->section_header);
}

/* The progress of the section's operation, an Update All or a download:
 * the average of the progress the store derives for its updates, unknown
 * if any is unknown */
static guint
gs_updates_section_get_progress (GsUpdatesSection *self)
{
	guint64 sum = 0;
	guint n_keys;
	GRefString **keys = _current_keys (self, &n_keys);

	if (n_keys == 0)
		return GS_APP_PROGRESS_UNKNOWN;

	for (guint i = 0; i < n_keys; i++) {
		GRefString *key = keys[i];
		HandleEntry *entry = g_hash_table_lookup (self->handles, key);
		guint progress = gs_app_handle_progress_to_show (entry != NULL ? entry->handle : NULL,
								 g_hash_table_lookup (self->apps, key));

		if (progress == GS_APP_PROGRESS_UNKNOWN)
			return GS_APP_PROGRESS_UNKNOWN;
		sum += progress;
	}
	return sum / n_keys;
}

static void
_update_progress (GsUpdatesSection *self)
{
	if (self->button_cancel == NULL)
		return;

	gs_progress_button_set_progress (GS_PROGRESS_BUTTON (self->button_cancel),
					 gs_updates_section_get_progress (self));
}

/* A handle of the section's keys changed: the buttons, the counter and the
 * progress follow once the commit is done, so a commit which changed many
 * updates costs one pass over them */
static void
_handle_notify_cb (GObject          *object,
		   GParamSpec       *pspec,
		   GsUpdatesSection *self)
{
	if (g_strcmp0 (pspec->name, "state") == 0)
		self->states_changed = TRUE;
	else if (g_strcmp0 (pspec->name, "progress") == 0)
		self->progress_changed = TRUE;
}

static void
_store_committed_cb (GsStore          *store,
		     GsCommit         *commit,
		     GsUpdatesSection *self)
{
	_jobs_ended (self, commit->changes->ended);
	_jobs_refused (self, commit->changes->refused);
	if (self->states_changed) {
		self->states_changed = FALSE;
		gs_updates_section_states_changed (self);
	}
	if (self->progress_changed) {
		self->progress_changed = FALSE;
		_update_progress (self);
	}
}

/* Holds the handle of each of the section's keys, and only those; the
 * handles notify the states and progress the store derives
 * (ARCHITECTURE.md, 9.3) */
static void
gs_updates_section_sync_handles (GsUpdatesSection *self)
{
	g_autoptr(GHashTable) handles = g_hash_table_new_full (g_direct_hash, g_direct_equal,
							       (GDestroyNotify) g_ref_string_release,
							       (GDestroyNotify) handle_entry_free);
	guint n_keys;
	GRefString **keys = _current_keys (self, &n_keys);

	for (guint i = 0; i < n_keys; i++) {
		GRefString *key = keys[i];
		gpointer old_key = NULL;
		HandleEntry *entry = NULL;

		if (g_hash_table_steal_extended (self->handles, key, &old_key, (gpointer *) &entry)) {
			g_ref_string_release (old_key);
		} else {
			entry = g_new0 (HandleEntry, 1);
			entry->handle = gs_store_get_handle (self->store, key);
			entry->notify_id = g_signal_connect (entry->handle, "notify",
							     G_CALLBACK (_handle_notify_cb), self);
		}
		g_hash_table_replace (handles, g_ref_string_acquire (key), entry);
	}
	g_clear_pointer (&self->handles, g_hash_table_unref);
	self->handles = g_steal_pointer (&handles);
}

static void
gs_updates_section_states_changed (GsUpdatesSection *self)
{
	if (self->kind == GS_UPDATES_SECTION_KIND_ONLINE) {
		guint busy, len;

		_current_keys (self, &len);
		busy = gs_updates_section_count_busy_apps (self);

		if (busy == len && busy > 0 && self->cancellable == NULL) {
			/* this will show the "Cancel" button, instead of "Update All" */
			self->cancellable = g_cancellable_new ();
		} else if (busy == 0 && self->cancellable != NULL &&
			   self->update_job == 0 && self->download_jobs->len == 0) {
			/* an Update All or a download ends with its job */
			g_clear_object (&self->cancellable);
		}

		_update_buttons (self);
	}

	/* The change in state has probably affected the update count. */
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_COUNTER]);
}

static void
gs_updates_section_init (GsUpdatesSection *self)
{
	g_type_ensure (GS_TYPE_PROGRESS_BUTTON);

	gtk_widget_init_template (GTK_WIDGET (self));

	self->download_jobs = g_array_new (FALSE, FALSE, sizeof (guint64));
	self->handles = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       (GDestroyNotify) g_ref_string_release,
					       (GDestroyNotify) handle_entry_free);

	gtk_list_box_set_selection_mode (GTK_LIST_BOX (self->listbox),
					 GTK_SELECTION_NONE);

	self->apps = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					    (GDestroyNotify) g_ref_string_release, g_object_unref);
	self->section_keys = gs_section_keys_new ();
	self->model =gs_result_model_new (GS_TYPE_APP_HANDLE, _model_item_cb, self, NULL);
	gtk_list_box_bind_model (GTK_LIST_BOX (self->listbox), G_LIST_MODEL (self->model),
				 _create_row_cb, self, NULL);
}

/**
 * gs_updates_section_get_is_narrow:
 * @self: a #GsUpdatesSection
 *
 * Get the value of #GsUpdatesSection:is-narrow.
 *
 * Returns: %TRUE if the section is in narrow mode, %FALSE otherwise
 *
 * Since: 41
 */
gboolean
gs_updates_section_get_is_narrow (GsUpdatesSection *self)
{
	g_return_val_if_fail (GS_IS_UPDATES_SECTION (self), FALSE);

	return self->is_narrow;
}

/**
 * gs_updates_section_set_is_narrow:
 * @self: a #GsUpdatesSection
 * @is_narrow: %TRUE to set the section in narrow mode, %FALSE otherwise
 *
 * Set the value of #GsUpdatesSection:is-narrow.
 *
 * Since: 41
 */
void
gs_updates_section_set_is_narrow (GsUpdatesSection *self, gboolean is_narrow)
{
	g_return_if_fail (GS_IS_UPDATES_SECTION (self));

	is_narrow = !!is_narrow;

	if (self->is_narrow == is_narrow)
		return;

	self->is_narrow = is_narrow;
	gs_updates_section_update_button_width (self);
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_IS_NARROW]);
}

/**
 * gs_updates_section_get_counter:
 * @self: a #GsUpdatesSection
 *
 * Get the value of #GsUpdatesSection:counter.
 *
 * Returns: number of not-yet-installed updates in this section
 * Since: 49
 */
unsigned int
gs_updates_section_get_counter (GsUpdatesSection *self)
{
	unsigned int counter = 0;
	GRefString **keys;
	guint n_keys;

	g_return_val_if_fail (GS_IS_UPDATES_SECTION (self), 0);

	keys = _current_keys (self, &n_keys);
	for (guint i = 0; i < n_keys; i++) {
		GRefString *key = keys[i];
		GsApp *app = g_hash_table_lookup (self->apps, key);
		GsAppState state = gs_updates_section_get_state (self, key);

		/* as gs_app_is_updatable(), with the state shown */
		if (gs_app_get_kind (app) == AS_COMPONENT_KIND_OPERATING_SYSTEM ||
		    gs_app_state_is_updatable (state) ||
		    state == GS_APP_STATE_INSTALLING ||
		    state == GS_APP_STATE_DOWNLOADING)
			counter++;
	}

	return counter;
}

GsUpdatesSection *
gs_updates_section_new (GsUpdatesSectionKind kind,
			GsPluginLoader *plugin_loader,
			GsPage *page)
{
	GsUpdatesSection *self;
	self = g_object_new (GS_TYPE_UPDATES_SECTION, NULL);
	self->kind = kind;
	self->plugin_loader = g_object_ref (plugin_loader);
	self->store = g_object_ref (gs_plugin_loader_get_store (plugin_loader));
	self->committed_id = g_signal_connect (self->store, "committed",
					       G_CALLBACK (_store_committed_cb), self);
	self->page = page;
	_setup_section_header (self);

	return self;
}

#ifdef ENABLE_UI_TRACE
static const gchar *
gs_updates_section_get_button_ui (GsUpdatesSection *self)
{
	if (!gtk_widget_get_visible (self->button_stack))
		return NULL;
	if (gtk_widget_get_visible (self->button_cancel))
		return gtk_widget_get_sensitive (self->button_cancel) ? "cancel" : "cancel(off)";
	if (gtk_widget_get_visible (self->button_download))
		return gtk_widget_get_sensitive (self->button_download) ? "download" : "download(off)";
	if (gtk_widget_get_visible (self->button_update))
		return gtk_widget_get_sensitive (self->button_update) ? "update" : "update(off)";
	return NULL;
}

/* Adds what the section shows to the object being built, for the UI trace
 * of the flow tests */
void
gs_updates_section_describe_ui (GsUpdatesSection *self,
                                JsonBuilder      *builder)
{
	const gchar *kinds[] = { "offline-firmware", "offline", "online", "online-firmware" };

	json_builder_set_member_name (builder, "kind");
	json_builder_add_string_value (builder, kinds[self->kind]);
	json_builder_set_member_name (builder, "visible");
	json_builder_add_boolean_value (builder, gtk_widget_get_visible (GTK_WIDGET (self)));
	json_builder_set_member_name (builder, "title");
	json_builder_add_string_value (builder, gtk_label_get_label (GTK_LABEL (self->title)));
	json_builder_set_member_name (builder, "title-cut");
	json_builder_add_boolean_value (builder, pango_layout_is_ellipsized (gtk_label_get_layout (GTK_LABEL (self->title))));
	json_builder_set_member_name (builder, "update-label");
	json_builder_add_string_value (builder, gs_progress_button_get_label (GS_PROGRESS_BUTTON (self->button_update)));
	json_builder_set_member_name (builder, "button");
	json_builder_add_string_value (builder, gs_updates_section_get_button_ui (self));
	json_builder_set_member_name (builder, "progress");
	gs_ui_trace_add_progress (builder,
				  gtk_widget_get_visible (self->button_stack) &&
				  gtk_widget_get_visible (self->button_cancel),
				  gs_updates_section_get_progress (self));
	json_builder_set_member_name (builder, "rows");
	json_builder_begin_array (builder);
	for (GtkWidget *row = gtk_widget_get_first_child (self->listbox);
	     row != NULL;
	     row = gtk_widget_get_next_sibling (row))
		gs_ui_trace_add_app_row (builder, row);
	json_builder_end_array (builder);
}

gboolean
gs_updates_section_click_update_ui (GsUpdatesSection *self)
{
	if (!gtk_widget_get_visible (GTK_WIDGET (self)) ||
	    !gtk_widget_get_visible (self->button_stack))
		return FALSE;

	return gs_ui_trace_click (self->button_update);
}

gboolean
gs_updates_section_click_cancel_ui (GsUpdatesSection *self)
{
	if (!gtk_widget_get_visible (GTK_WIDGET (self)) ||
	    !gtk_widget_get_visible (self->button_stack))
		return FALSE;

	return gs_ui_trace_click (self->button_cancel);
}

gboolean
gs_updates_section_click_download_ui (GsUpdatesSection *self)
{
	if (!gtk_widget_get_visible (GTK_WIDGET (self)) ||
	    !gtk_widget_get_visible (self->button_stack))
		return FALSE;

	return gs_ui_trace_click (self->button_download);
}

/* Opens what the first row says about its update */
gboolean
gs_updates_section_click_details_ui (GsUpdatesSection *self)
{
	GtkWidget *row = gtk_widget_get_first_child (self->listbox);

	if (!gtk_widget_get_mapped (GTK_WIDGET (self)) || row == NULL)
		return FALSE;

	return gtk_widget_activate (row);
}
#endif  /* ENABLE_UI_TRACE */
