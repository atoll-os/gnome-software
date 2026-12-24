/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 The Atoll authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * SECTION:
 * Shows the system updates of Atoll, as one entry for the whole system.
 *
 * The updates themselves are the work of atoll-updates
 * (https://github.com/atoll-os/atoll/tree/main/atoll/updates): it decides
 * when to look, what is waiting, and whether battery, network and calls allow
 * an installation. This plugin is only a surface for it. It reads what
 * atoll-updates writes to its state file, and starts a look or an installation
 * through pkexec with two helpers which take no argument. It never says which
 * packages: there is nothing to choose from here.
 *
 * A helper only starts a systemd unit and returns, so the end of a look and of
 * an installation is seen in the state file, which is watched.
 *
 * The entry carries the metadata `GnomeSoftware::notified-elsewhere`, which
 * keeps the update monitor from notifying about it: atoll-updates has its own
 * notifications, which also come while Software does not run.
 *
 * Without atoll-updates on the system, the plugin disables itself.
 *
 * This plugin runs entirely in the main thread and requires no locking.
 */

#include "config.h"

#include <glib/gi18n-lib.h>
#include <gnome-software.h>
#include <json-glib/json-glib.h>

#include "gs-plugin-atoll-updates.h"

#define STATE_FILE		"/var/lib/atoll-updates/state.json"
#define LOOK_HELPER		"/usr/libexec/atoll-updates-look"
#define INSTALL_HELPER		"/usr/libexec/atoll-updates-start"
#define BOOT_ID_FILE		"/proc/sys/kernel/random/boot_id"

#define UPDATE_ID		"org.atoll.SystemUpdate"
#define RESTART_ID		"org.atoll.SystemRestart"

/* How long atoll-updates may show no sign of work after it was started */
#define SILENCE_SECS		60

/* What atoll-updates says, as far as it is shown here. The keys are described
 * in its README. */
typedef struct {
	gchar		**security;	/* (owned), waiting, as the next two */
	gchar		**atoll;	/* (owned) */
	gchar		**debian;	/* (owned) */
	gchar		**held;		/* (owned) */
	gchar		**undownloaded;	/* (owned) */
	gchar		**unfixed;	/* (owned) */
	gchar		 *problem;	/* (owned) (nullable), why the last look was none */
	gchar		 *last_result;	/* (owned) (nullable), of the last installation */
	gdouble		  last_time;
	gdouble		  checked;
	gboolean	  looking;
	gboolean	  installing;
	gboolean	  restart;
} AtollState;

static void
atoll_state_free (AtollState *state)
{
	g_strfreev (state->security);
	g_strfreev (state->atoll);
	g_strfreev (state->debian);
	g_strfreev (state->held);
	g_strfreev (state->undownloaded);
	g_strfreev (state->unfixed);
	g_free (state->problem);
	g_free (state->last_result);
	g_free (state);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (AtollState, atoll_state_free)

struct _GsPluginAtollUpdates
{
	GsPlugin	 parent;

	gchar		*state_path;		/* (owned) */
	gchar		*look_helper;		/* (owned) */
	gchar		*install_helper;	/* (owned) */
	gboolean	 use_pkexec;
	gchar		*boot_id;		/* (owned) (nullable) */

	GFileMonitor	*monitor;		/* (owned) (nullable) */
	GCancellable	*load_cancellable;	/* (owned) (nullable), of the running load */
	AtollState	*state;			/* (owned) (nullable), without a readable file */
	guint		 n_loads;
	gboolean	 refused;		/* the last look a person asked for here was none */

	GPtrArray	*operations;		/* (owned) (element-type GTask), the ones running */
};

G_DEFINE_TYPE (GsPluginAtollUpdates, gs_plugin_atoll_updates, GS_TYPE_PLUGIN)

static void operations_check (GsPluginAtollUpdates *self);

/* ---- the state file */

static gchar **
json_dup_names (JsonObject  *object,
		const gchar *member)
{
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new ();
	JsonNode *node = (object != NULL) ? json_object_get_member (object, member) : NULL;

	if (node != NULL && JSON_NODE_HOLDS_ARRAY (node)) {
		JsonArray *array = json_node_get_array (node);

		for (guint i = 0; i < json_array_get_length (array); i++) {
			JsonNode *element = json_array_get_element (array, i);

			if (JSON_NODE_HOLDS_VALUE (element) &&
			    json_node_get_value_type (element) == G_TYPE_STRING)
				g_strv_builder_add (builder, json_node_get_string (element));
		}
	}
	return g_strv_builder_end (builder);
}

static JsonObject *
json_get_object (JsonObject  *object,
		 const gchar *member)
{
	JsonNode *node = json_object_get_member (object, member);

	return (node != NULL && JSON_NODE_HOLDS_OBJECT (node)) ? json_node_get_object (node) : NULL;
}

/* A string, or %NULL for null, for another type and without the member */
static const gchar *
json_get_string (JsonObject  *object,
		 const gchar *member)
{
	JsonNode *node = (object != NULL) ? json_object_get_member (object, member) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
	    json_node_get_value_type (node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string (node);
}

static gdouble
json_get_number (JsonObject  *object,
		 const gchar *member)
{
	JsonNode *node = (object != NULL) ? json_object_get_member (object, member) : NULL;

	return (node != NULL && JSON_NODE_HOLDS_VALUE (node)) ? json_node_get_double (node) : 0;
}

static AtollState *
atoll_state_new_from_data (const gchar  *data,
			   gsize         length,
			   const gchar  *boot_id,
			   GError      **error)
{
	g_autoptr(JsonParser) parser = json_parser_new ();
	g_autoptr(AtollState) state = NULL;
	JsonNode *root, *installing;
	JsonObject *object, *waiting, *last;

	if (!json_parser_load_from_data (parser, data, length, error))
		return NULL;
	root = json_parser_get_root (parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root)) {
		g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
				     "The state is no JSON object");
		return NULL;
	}

	object = json_node_get_object (root);
	waiting = json_get_object (object, "waiting");
	last = json_get_object (object, "last");
	installing = json_object_get_member (object, "installing");

	state = g_new0 (AtollState, 1);
	state->security = json_dup_names (waiting, "security");
	state->atoll = json_dup_names (waiting, "atoll");
	state->debian = json_dup_names (waiting, "debian");
	state->held = json_dup_names (object, "held");
	state->undownloaded = json_dup_names (object, "undownloaded");
	state->unfixed = json_dup_names (object, "unfixed");
	state->problem = g_strdup (json_get_string (object, "problem"));
	state->last_result = g_strdup (json_get_string (last, "result"));
	state->last_time = json_get_number (last, "time");
	state->checked = json_get_number (object, "checked");
	/* these two hold the boot they were true in: a phone which was
	 * switched off meanwhile neither looks nor needs a restart */
	state->looking = boot_id != NULL &&
			 g_strcmp0 (json_get_string (object, "looking"), boot_id) == 0;
	state->restart = boot_id != NULL &&
			 g_strcmp0 (json_get_string (object, "restart"), boot_id) == 0;
	state->installing = installing != NULL && JSON_NODE_HOLDS_VALUE (installing) &&
			    json_node_get_boolean (installing);

	return g_steal_pointer (&state);
}

static guint
atoll_state_count_waiting (const AtollState *state)
{
	if (state == NULL)
		return 0;
	return g_strv_length (state->security) +
	       g_strv_length (state->atoll) +
	       g_strv_length (state->debian);
}

static guint
atoll_state_count_undownloaded (const AtollState *state)
{
	return (state != NULL) ? g_strv_length (state->undownloaded) : 0;
}

static void
state_loaded_cb (GObject      *source_object,
		 GAsyncResult *result,
		 gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	GsPluginAtollUpdates *self = g_task_get_source_object (task);
	g_autofree gchar *data = NULL;
	gsize length = 0;
	g_autoptr(AtollState) state = NULL;
	g_autoptr(GError) local_error = NULL;

	if (g_file_load_contents_finish (G_FILE (source_object), result, &data, &length, NULL, &local_error))
		state = atoll_state_new_from_data (data, length, self->boot_id, &local_error);

	/* a newer load is on its way, or the plugin is going */
	if (g_task_return_error_if_cancelled (task))
		return;

	/* before the first look there is no file: nothing is known, which is
	 * no error. A file which cannot be read is taken the same way, as it
	 * is replaced as a whole and so is complete the next time. */
	if (local_error != NULL)
		g_debug ("No state of atoll-updates: %s", local_error->message);

	g_clear_pointer (&self->state, atoll_state_free);
	self->state = g_steal_pointer (&state);
	self->n_loads++;
	if (self->state == NULL || self->state->problem == NULL)
		self->refused = FALSE;

	g_task_return_boolean (task, TRUE);
}

/* Reads the state file, in place of a load which still runs */
static void
load_state_async (GsPluginAtollUpdates *self,
		  GAsyncReadyCallback   callback,
		  gpointer              user_data)
{
	g_autoptr(GTask) task = NULL;
	g_autoptr(GFile) file = g_file_new_for_path (self->state_path);

	g_cancellable_cancel (self->load_cancellable);
	g_clear_object (&self->load_cancellable);
	self->load_cancellable = g_cancellable_new ();

	task = g_task_new (self, self->load_cancellable, callback, user_data);
	g_task_set_source_tag (task, load_state_async);
	g_file_load_contents_async (file, self->load_cancellable, state_loaded_cb, g_steal_pointer (&task));
}

static void
state_reloaded_cb (GObject      *source_object,
		   GAsyncResult *result,
		   gpointer      user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (source_object);

	if (!g_task_propagate_boolean (G_TASK (result), NULL))
		return;

	operations_check (self);
	gs_plugin_updates_changed (GS_PLUGIN (self));
}

static void
state_file_changed_cb (GFileMonitor      *monitor,
		       GFile             *file,
		       GFile             *other_file,
		       GFileMonitorEvent  event_type,
		       gpointer           user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (user_data);

	load_state_async (self, state_reloaded_cb, NULL);
}

/* ---- what is shown */

/* Why the last look was none, or %NULL */
static const gchar *
describe_problem (const AtollState *state)
{
	if (g_strcmp0 (state->problem, "metered") == 0)
		/* TRANSLATORS: why the system did not look for updates */
		return _("This network is metered. System updates are only looked for on a network without a data limit, such as Wi-Fi.");
	if (g_strcmp0 (state->problem, "battery") == 0)
		/* TRANSLATORS: why the system did not look for updates */
		return _("The battery is low. Connect the charger to look for system updates.");
	if (g_strcmp0 (state->problem, "busy") == 0)
		/* TRANSLATORS: why the system did not look for updates */
		return _("Another program is installing software. Look for system updates again after it.");
	if (state->problem != NULL)
		/* TRANSLATORS: why the system did not find all updates */
		return _("A source of system updates does not answer or failed its check. Its updates come with a later look.");
	return NULL;
}

/* Why the last installation did not do everything, or %NULL. A look after it
 * makes that old news. */
static const gchar *
describe_failure (const AtollState *state)
{
	if (state->last_result == NULL || state->last_time < state->checked)
		return NULL;
	if (g_str_equal (state->last_result, "battery"))
		/* TRANSLATORS: why the system updates were not installed */
		return _("Not installed: the battery is low. Connect the charger, then update.");
	if (g_str_equal (state->last_result, "call"))
		/* TRANSLATORS: why the system updates were not installed */
		return _("Not installed because of a call. Update after it.");
	if (g_str_equal (state->last_result, "busy"))
		/* TRANSLATORS: why the system updates were not installed */
		return _("Not installed: another program is installing software.");
	if (g_str_equal (state->last_result, "space"))
		/* TRANSLATORS: why the system updates were not installed */
		return _("Not installed: free some storage, then update.");
	if (g_str_equal (state->last_result, "stopped"))
		/* TRANSLATORS: why the system updates were not all installed */
		return _("The last update was interrupted. The rest is still waiting.");
	if (g_str_equal (state->last_result, "failed"))
		/* TRANSLATORS: why the system updates were not all installed */
		return _("The last update did not finish. Nothing is left half done.");
	if (g_str_equal (state->last_result, "broken"))
		/* TRANSLATORS: why the system updates were not all installed */
		return _("Some packages are not set up completely. The next start tries again.");
	return NULL;
}

/* What is waiting, in numbers */
static gchar *
describe_waiting (const AtollState *state)
{
	g_autoptr(GPtrArray) parts = g_ptr_array_new_null_terminated (4, g_free, TRUE);
	guint n_security = g_strv_length (state->security);
	guint n_atoll = g_strv_length (state->atoll);
	guint n_debian = g_strv_length (state->debian);

	if (n_security > 0)
		/* TRANSLATORS: a part of a list, as in "2 security updates, 3 from Atoll, 12 from Debian" */
		g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u security update",
								   "%u security updates", n_security), n_security));
	if (n_atoll > 0)
		/* TRANSLATORS: a part of a list, as in "2 security updates, 3 from Atoll, 12 from Debian" */
		g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u from Atoll",
								   "%u from Atoll", n_atoll), n_atoll));
	if (n_debian > 0)
		/* TRANSLATORS: a part of a list, as in "2 security updates, 3 from Atoll, 12 from Debian" */
		g_ptr_array_add (parts, g_strdup_printf (ngettext ("%u from Debian",
								   "%u from Debian", n_debian), n_debian));

	/* TRANSLATORS: this separates the parts of a list */
	return g_strjoinv (_(", "), (gchar **) parts->pdata);
}

/* The text of the row. With @refused it answers a person who asked for a look
 * and got none. */
static gchar *
dup_summary (const AtollState *state,
	     gboolean          refused)
{
	const gchar *failure = describe_failure (state);
	const gchar *problem = describe_problem (state);
	guint n_undownloaded = atoll_state_count_undownloaded (state);

	if (state->installing)
		/* TRANSLATORS: the system updates are being installed */
		return g_strdup (_("Being installed. The device stays on until this is done."));
	if (failure != NULL)
		return g_strdup (failure);
	if (refused && problem != NULL) {
		g_autofree gchar *waiting = describe_waiting (state);

		return (*waiting != '\0') ? g_strdup_printf ("%s\n%s", waiting, problem) : g_strdup (problem);
	}
	if (atoll_state_count_waiting (state) > 0)
		return describe_waiting (state);
	if (g_strcmp0 (state->problem, "metered") == 0)
		return g_strdup_printf (ngettext ("%u update waits for a network without a data limit, such as Wi-Fi",
						  "%u updates wait for a network without a data limit, such as Wi-Fi",
						  n_undownloaded), n_undownloaded);
	if (g_strcmp0 (state->problem, "battery") == 0)
		return g_strdup_printf (ngettext ("%u update waits for the charger",
						  "%u updates wait for the charger",
						  n_undownloaded), n_undownloaded);
	return g_strdup_printf (ngettext ("%u update is not downloaded yet",
					  "%u updates are not downloaded yet",
					  n_undownloaded), n_undownloaded);
}

static void
add_names (GPtrArray    *paragraphs,
	   const gchar  *heading,
	   gchar       **names)
{
	g_autofree gchar *joined = NULL;

	if (names[0] == NULL)
		return;
	/* TRANSLATORS: this separates the parts of a list */
	joined = g_strjoinv (_(", "), names);
	g_ptr_array_add (paragraphs, g_strdup_printf ("%s\n%s", heading, joined));
}

/* The text above the list of packages: everything which is not a package
 * waiting */
static gchar *
dup_description (const AtollState *state)
{
	g_autoptr(GPtrArray) paragraphs = g_ptr_array_new_null_terminated (8, g_free, TRUE);
	const gchar *failure = describe_failure (state);
	const gchar *problem = describe_problem (state);

	if (atoll_state_count_waiting (state) > 0)
		g_ptr_array_add (paragraphs, describe_waiting (state));
	if (failure != NULL)
		g_ptr_array_add (paragraphs, g_strdup (failure));
	if (problem != NULL)
		g_ptr_array_add (paragraphs, g_strdup (problem));
	if (state->checked > 0) {
		g_autoptr(GDateTime) checked = g_date_time_new_from_unix_local ((gint64) state->checked);
		/* TRANSLATORS: a date and a time, see the manual of strftime */
		g_autofree gchar *when = (checked != NULL) ? g_date_time_format (checked, _("%x, %R")) : NULL;

		if (when != NULL)
			/* TRANSLATORS: This is the time when we last checked for updates */
			g_ptr_array_add (paragraphs, g_strdup_printf (_("Last checked: %s"), when));
	}
	add_names (paragraphs,
		   /* TRANSLATORS: above a list of package names */
		   _("Not downloaded yet:"), state->undownloaded);
	add_names (paragraphs,
		   /* TRANSLATORS: above a list of package names */
		   _("Held back, because they do not fit the other packages yet. They come by themselves later:"),
		   state->held);
	add_names (paragraphs,
		   /* TRANSLATORS: above a list of package names */
		   _("Without their security fix for now:"), state->unfixed);

	return g_strjoinv ("\n\n", (gchar **) paragraphs->pdata);
}

static GsApp *
create_app (GsPluginAtollUpdates *self,
	    const gchar          *id,
	    const gchar          *name,
	    const gchar          *summary,
	    const gchar          *description)
{
	g_autoptr(GsApp) app = gs_app_new (id);
	g_autoptr(GIcon) icon = g_themed_icon_new ("system-component-os-updates");

	gs_app_set_management_plugin (app, GS_PLUGIN (self));
	gs_app_set_kind (app, AS_COMPONENT_KIND_GENERIC);
	gs_app_set_special_kind (app, GS_APP_SPECIAL_KIND_OS_UPDATE);
	gs_app_set_scope (app, AS_COMPONENT_SCOPE_SYSTEM);
	gs_app_set_name (app, GS_APP_QUALITY_NORMAL, name);
	gs_app_set_summary (app, GS_APP_QUALITY_NORMAL, summary);
	gs_app_set_description (app, GS_APP_QUALITY_NORMAL, description);
	gs_app_add_icon (app, icon);
	/* it is not removable, and only a person starts it */
	gs_app_add_quirk (app, GS_APP_QUIRK_COMPULSORY);
	gs_app_add_quirk (app, GS_APP_QUIRK_DO_NOT_AUTO_UPDATE);
	gs_app_set_metadata (app, "GnomeSoftware::notified-elsewhere", "True");

	return g_steal_pointer (&app);
}

static void
add_packages (GsApp          *app,
	      gchar         **names,
	      AsUrgencyKind   urgency)
{
	for (guint i = 0; names[i] != NULL; i++) {
		g_autoptr(GsApp) package = gs_app_new (names[i]);

		/* no management plugin: a package alone cannot be updated */
		gs_app_set_kind (package, AS_COMPONENT_KIND_GENERIC);
		gs_app_set_scope (package, AS_COMPONENT_SCOPE_SYSTEM);
		gs_app_set_state (package, GS_APP_STATE_UPDATABLE_LIVE);
		gs_app_set_name (package, GS_APP_QUALITY_NORMAL, names[i]);
		gs_app_add_source (package, names[i]);
		gs_app_set_update_urgency (package, urgency);
		/* there are none, so the row has no page to open */
		gs_app_set_update_details_text (package, NULL);
		gs_app_add_related (app, package);
	}
}

static GsApp *
create_update_app (GsPluginAtollUpdates *self)
{
	const AtollState *state = self->state;
	g_autofree gchar *summary = dup_summary (state, self->refused);
	g_autofree gchar *description = dup_description (state);
	g_autoptr(GsApp) app = NULL;

	app = create_app (self, UPDATE_ID, _("System Updates"), summary, description);
	gs_app_set_state (app, GS_APP_STATE_UPDATABLE_LIVE);
	if (atoll_state_count_waiting (state) > 0)
		gs_app_set_size_download (app, GS_SIZE_TYPE_VALID, 0);
	else
		gs_app_set_size_download (app, GS_SIZE_TYPE_UNKNOWABLE, 0);
	if (state->security[0] != NULL)
		gs_app_set_update_urgency (app, AS_URGENCY_KIND_CRITICAL);

	add_packages (app, state->security, AS_URGENCY_KIND_CRITICAL);
	add_packages (app, state->atoll, AS_URGENCY_KIND_UNKNOWN);
	add_packages (app, state->debian, AS_URGENCY_KIND_UNKNOWN);

	return g_steal_pointer (&app);
}

/* The updates are installed and only the restart is left, which is what the
 * "Requires Restart" section of the Updates page offers */
static GsApp *
create_restart_app (GsPluginAtollUpdates *self)
{
	g_autoptr(GsApp) app = NULL;

	app = create_app (self, RESTART_ID,
			  /* TRANSLATORS: the name of an entry in the list of updates */
			  _("System Restart"),
			  /* TRANSLATORS: system updates were installed, and running programs still use the old versions */
			  _("System updates are installed. Restart to use the new versions."),
			  _("System updates are installed. Restart to use the new versions."));
	gs_app_add_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT);
	gs_app_set_metadata (app, "GnomeSoftware::only-restart", "True");
	gs_app_set_state (app, GS_APP_STATE_UPDATABLE);
	gs_app_set_size_download (app, GS_SIZE_TYPE_VALID, 0);

	return g_steal_pointer (&app);
}

static void
gs_plugin_atoll_updates_list_apps_async (GsPlugin              *plugin,
					 GsAppQuery            *query,
					 GsPluginListAppsFlags  flags,
					 GsPluginEventCallback  event_callback,
					 void                  *event_user_data,
					 GCancellable          *cancellable,
					 GAsyncReadyCallback    callback,
					 gpointer               user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (plugin);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GsAppList) list = gs_app_list_new ();

	task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_atoll_updates_list_apps_async);

	if (query == NULL ||
	    gs_app_query_get_is_for_update (query) != GS_APP_QUERY_TRISTATE_TRUE ||
	    gs_app_query_get_n_properties_set (query) != 1) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
					 "Unsupported query");
		return;
	}

	/* Packages which are only held back make no entry: there is nothing to
	 * do about them, and the page would never be up to date. Nor does a
	 * problem of the daily look, which is made up for: only a person who
	 * asked here is told at once, instead of "Up to Date". */
	if (self->state != NULL) {
		if (self->state->installing || self->refused ||
		    atoll_state_count_waiting (self->state) > 0 ||
		    atoll_state_count_undownloaded (self->state) > 0) {
			g_autoptr(GsApp) app = create_update_app (self);
			gs_app_list_add (list, app);
		}
		if (self->state->restart && !self->state->installing) {
			g_autoptr(GsApp) app = create_restart_app (self);
			gs_app_list_add (list, app);
		}
	}

	g_task_return_pointer (task, g_steal_pointer (&list), g_object_unref);
}

static GsAppList *
gs_plugin_atoll_updates_list_apps_finish (GsPlugin      *plugin,
					  GAsyncResult  *result,
					  GError       **error)
{
	return g_task_propagate_pointer (G_TASK (result), error);
}

/* ---- looking and installing */

typedef enum {
	WORK_LOOK,
	WORK_INSTALL,
} Work;

typedef struct {
	Work			 work;		/* what runs now */
	gboolean		 then_install;	/* an update whose packages have to be downloaded first */
	gdouble			 started;	/* seconds since the epoch */
	guint			 started_loads;	/* the plugin's n_loads then */
	gboolean		 helper_done;
	gboolean		 seen_working;
	GSource			*silence_source;	/* (owned) (nullable) */
	GSource			*cancelled_source;	/* (owned) (nullable) */
	GsPluginEventCallback	 event_callback;	/* (nullable) */
	void			*event_user_data;
} Operation;

static void
operation_clear_sources (Operation *operation)
{
	if (operation->silence_source != NULL)
		g_source_destroy (operation->silence_source);
	g_clear_pointer (&operation->silence_source, g_source_unref);
	if (operation->cancelled_source != NULL)
		g_source_destroy (operation->cancelled_source);
	g_clear_pointer (&operation->cancelled_source, g_source_unref);
}

static void
operation_free (Operation *operation)
{
	operation_clear_sources (operation);
	g_free (operation);
}

/* Takes @task out of the running operations; returns %FALSE if it ended
 * already. The caller keeps a reference. */
static gboolean
operation_end (GTask *task)
{
	GsPluginAtollUpdates *self = g_task_get_source_object (task);

	operation_clear_sources (g_task_get_task_data (task));
	return g_ptr_array_remove (self->operations, task);
}

static void
operation_report (GTask       *task,
		  const gchar *message)
{
	GsPluginAtollUpdates *self = g_task_get_source_object (task);
	Operation *operation = g_task_get_task_data (task);
	g_autoptr(GsPluginEvent) event = NULL;
	g_autoptr(GError) event_error = NULL;

	if (operation->event_callback == NULL)
		return;
	event_error = g_error_new_literal (GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED, message);
	event = gs_plugin_event_new ("error", event_error, NULL);
	/* only a person starts an operation */
	gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE);
	gs_plugin_event_add_flag (event, GS_PLUGIN_EVENT_FLAG_WARNING);
	operation->event_callback (GS_PLUGIN (self), event, operation->event_user_data);
}

/* Ends an operation which atoll-updates did not carry out, and says so */
static void
operation_fail (GTask       *task,
		const gchar *message)
{
	g_autoptr(GTask) owned = g_object_ref (task);

	if (!operation_end (task))
		return;
	operation_report (task, message);
	g_task_return_new_error (task, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED, "%s", message);
}

static gboolean
operation_silence_cb (gpointer user_data)
{
	GTask *task = G_TASK (user_data);
	GsPluginAtollUpdates *self = g_task_get_source_object (task);

	/* it works for this operation, or for something before it */
	if (self->state != NULL && (self->state->looking || self->state->installing))
		return G_SOURCE_CONTINUE;

	/* TRANSLATORS: the program which looks for system updates did not start */
	operation_fail (task, _("The system’s update service does not answer."));
	return G_SOURCE_REMOVE;
}

static gboolean
operation_cancelled_cb (GCancellable *cancellable,
			gpointer      user_data)
{
	g_autoptr(GTask) task = g_object_ref (G_TASK (user_data));

	/* Only the waiting ends. atoll-updates goes on, as what it began must
	 * not be cut, and its result is shown when it is there. */
	if (operation_end (task))
		g_task_return_error_if_cancelled (task);
	return G_SOURCE_REMOVE;
}

static void operation_check (GTask *task);

static void
helper_done_cb (GObject      *source_object,
		GAsyncResult *result,
		gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);
	Operation *operation = g_task_get_task_data (task);
	g_autoptr(GError) local_error = NULL;

	if (!g_subprocess_wait_check_finish (G_SUBPROCESS (source_object), result, &local_error)) {
		g_debug ("The helper of atoll-updates failed: %s", local_error->message);
		/* TRANSLATORS: polkit refused, for example because Software runs in a remote session */
		operation_fail (task, _("Only a person using the device itself can look for system updates and install them."));
		return;
	}
	operation->helper_done = TRUE;
	operation_check (task);
}

static void
operation_run (GTask *task,
	       Work   work)
{
	GsPluginAtollUpdates *self = g_task_get_source_object (task);
	Operation *operation = g_task_get_task_data (task);
	const gchar *helper = (work == WORK_LOOK) ? self->look_helper : self->install_helper;
	g_autoptr(GSubprocess) subprocess = NULL;
	g_autoptr(GError) local_error = NULL;

	operation->work = work;
	operation->started = (gdouble) g_get_real_time () / G_USEC_PER_SEC;
	operation->started_loads = self->n_loads;
	operation->helper_done = FALSE;
	operation->seen_working = FALSE;

	if (self->use_pkexec)
		subprocess = g_subprocess_new (G_SUBPROCESS_FLAGS_NONE, &local_error, "pkexec", helper, NULL);
	else
		subprocess = g_subprocess_new (G_SUBPROCESS_FLAGS_NONE, &local_error, helper, NULL);
	if (subprocess == NULL) {
		operation_fail (task, local_error->message);
		return;
	}
	g_subprocess_wait_check_async (subprocess, NULL, helper_done_cb, g_object_ref (task));
}

/* Starts @work for @task, which is taken over */
static void
operation_start (GTask                 *task,
		 Work                   work,
		 gboolean               then_install,
		 GsPluginEventCallback  event_callback,
		 void                  *event_user_data)
{
	g_autoptr(GTask) owned = task;
	GsPluginAtollUpdates *self = g_task_get_source_object (task);
	Operation *operation = g_new0 (Operation, 1);

	operation->then_install = then_install;
	operation->event_callback = event_callback;
	operation->event_user_data = event_user_data;
	g_task_set_task_data (task, operation, (GDestroyNotify) operation_free);

	if (g_task_return_error_if_cancelled (task))
		return;

	g_ptr_array_add (self->operations, g_object_ref (task));

	operation->silence_source = g_timeout_source_new_seconds (SILENCE_SECS);
	g_source_set_callback (operation->silence_source, operation_silence_cb, task, NULL);
	g_source_attach (operation->silence_source, g_task_get_context (task));
	if (g_task_get_cancellable (task) != NULL) {
		operation->cancelled_source = g_cancellable_source_new (g_task_get_cancellable (task));
		g_source_set_callback (operation->cancelled_source, G_SOURCE_FUNC (operation_cancelled_cb), task, NULL);
		g_source_attach (operation->cancelled_source, g_task_get_context (task));
	}

	operation_run (task, work);
}

/* Whether atoll-updates came to the end of what @operation started, by the
 * state it wrote since */
static gboolean
operation_is_over (GsPluginAtollUpdates *self,
		   const Operation      *operation)
{
	const AtollState *state = self->state;

	if (!operation->helper_done || state == NULL || state->installing || state->looking)
		return FALSE;
	if (operation->work == WORK_INSTALL)
		return state->last_time >= operation->started;
	/* A look which came to its end says when it began, one which was
	 * refused only says why */
	return state->checked >= operation->started ||
	       operation->seen_working ||
	       (state->problem != NULL && self->n_loads != operation->started_loads);
}

static void
operation_check (GTask *task)
{
	GsPluginAtollUpdates *self = g_task_get_source_object (task);
	Operation *operation = g_task_get_task_data (task);
	g_autoptr(GTask) owned = g_object_ref (task);

	/* it may have ended while its helper still ran */
	if (!g_ptr_array_find (self->operations, task, NULL))
		return;

	if (self->state != NULL && operation->work == WORK_LOOK && self->state->looking)
		operation->seen_working = TRUE;
	if (!operation_is_over (self, operation))
		return;

	if (operation->work == WORK_LOOK && operation->then_install) {
		operation->then_install = FALSE;
		if (atoll_state_count_waiting (self->state) > 0) {
			operation_run (task, WORK_INSTALL);
			return;
		}
	}

	if (!operation_end (task))
		return;
	if (operation->work == WORK_LOOK)
		self->refused = (self->state->problem != NULL);
	g_task_return_boolean (task, TRUE);
}

static void
operations_check (GsPluginAtollUpdates *self)
{
	/* an operation which ends leaves the array */
	g_autoptr(GPtrArray) operations = g_ptr_array_new_with_free_func (g_object_unref);

	for (guint i = 0; i < self->operations->len; i++)
		g_ptr_array_add (operations, g_object_ref (g_ptr_array_index (self->operations, i)));
	for (guint i = 0; i < operations->len; i++)
		operation_check (g_ptr_array_index (operations, i));
}

static void
gs_plugin_atoll_updates_refresh_metadata_async (GsPlugin                     *plugin,
						guint64                       cache_age_secs,
						GsPluginRefreshMetadataFlags  flags,
						GsPluginEventCallback         event_callback,
						void                         *event_user_data,
						GCancellable                 *cancellable,
						GAsyncReadyCallback           callback,
						gpointer                      user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (plugin);
	g_autoptr(GTask) task = NULL;

	task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_atoll_updates_refresh_metadata_async);

	/* atoll-updates looks once a day by itself. While it installs there is
	 * nothing to look for, and the look would only wait for the end. */
	if (!(flags & GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE) ||
	    (self->state != NULL && self->state->installing)) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	operation_start (g_steal_pointer (&task), WORK_LOOK, FALSE, event_callback, event_user_data);
}

static gboolean
gs_plugin_atoll_updates_refresh_metadata_finish (GsPlugin      *plugin,
						 GAsyncResult  *result,
						 GError       **error)
{
	g_autoptr(GError) local_error = NULL;

	if (g_task_propagate_boolean (G_TASK (result), &local_error))
		return TRUE;
	/* It was reported as an event. As an error of the refresh it would put
	 * the whole Updates page in its failed state, Flatpak updates too. */
	if (g_error_matches (local_error, GS_PLUGIN_ERROR, GS_PLUGIN_ERROR_FAILED))
		return TRUE;
	g_propagate_error (error, g_steal_pointer (&local_error));
	return FALSE;
}

static void
update_done_cb (GObject      *source_object,
		GAsyncResult *result,
		gpointer      user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (source_object);
	g_autoptr(GTask) task = G_TASK (user_data);
	GsApp *app = g_task_get_task_data (task);
	g_autoptr(GError) local_error = NULL;

	if (!g_task_propagate_boolean (G_TASK (result), &local_error)) {
		gs_app_set_state_recover (app);
		g_task_return_error (task, g_steal_pointer (&local_error));
	} else if (self->refused ||
		   atoll_state_count_waiting (self->state) > 0 ||
		   atoll_state_count_undownloaded (self->state) > 0) {
		/* some are left; the entry says why, once it is listed again */
		gs_app_set_state_recover (app);
		g_task_return_boolean (task, TRUE);
	} else {
		gs_app_set_state (app, GS_APP_STATE_INSTALLED);
		g_task_return_boolean (task, TRUE);
	}
	gs_plugin_updates_changed (GS_PLUGIN (self));
}

static void
gs_plugin_atoll_updates_update_apps_async (GsPlugin                           *plugin,
					   GsAppList                          *apps,
					   GsPluginUpdateAppsFlags             flags,
					   GsPluginProgressCallback            progress_callback,
					   gpointer                            progress_user_data,
					   GsPluginEventCallback               event_callback,
					   void                               *event_user_data,
					   GsPluginAppNeedsUserActionCallback  app_needs_user_action_callback,
					   gpointer                            app_needs_user_action_data,
					   GCancellable                       *cancellable,
					   GAsyncReadyCallback                 callback,
					   gpointer                            user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (plugin);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) operation_task = NULL;
	GsApp *update_app = NULL;
	gboolean look_first;

	task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_atoll_updates_update_apps_async);

	for (guint i = 0; i < gs_app_list_length (apps); i++) {
		GsApp *app = gs_app_list_index (apps, i);

		if (g_strcmp0 (gs_app_get_id (app), UPDATE_ID) == 0)
			update_app = app;
	}

	/* Only a person installs from here: automatic installation is a
	 * setting of atoll-updates. The download is its own business, too, and
	 * for the restart the caller does all there is to do. */
	if (update_app == NULL ||
	    !(flags & GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE) ||
	    (flags & GS_PLUGIN_UPDATE_APPS_FLAGS_NO_APPLY)) {
		g_task_return_boolean (task, TRUE);
		return;
	}

	g_task_set_task_data (task, g_object_ref (update_app), g_object_unref);
	gs_app_set_progress (update_app, GS_APP_PROGRESS_UNKNOWN);
	gs_app_set_state (update_app, GS_APP_STATE_INSTALLING);

	look_first = self->state != NULL && !self->state->installing &&
		     atoll_state_count_waiting (self->state) == 0;
	operation_task = g_task_new (plugin, cancellable, update_done_cb, g_steal_pointer (&task));
	g_task_set_source_tag (operation_task, gs_plugin_atoll_updates_update_apps_async);
	operation_start (g_steal_pointer (&operation_task),
			 look_first ? WORK_LOOK : WORK_INSTALL, look_first,
			 event_callback, event_user_data);
}

static gboolean
gs_plugin_atoll_updates_update_apps_finish (GsPlugin      *plugin,
					    GAsyncResult  *result,
					    GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

/* ---- the plugin */

static void
setup_loaded_cb (GObject      *source_object,
		 GAsyncResult *result,
		 gpointer      user_data)
{
	g_autoptr(GTask) task = G_TASK (user_data);

	/* a change meanwhile started another load, which tells of itself */
	g_task_propagate_boolean (G_TASK (result), NULL);
	g_task_return_boolean (task, TRUE);
}

static void
gs_plugin_atoll_updates_setup_async (GsPlugin            *plugin,
				     GCancellable        *cancellable,
				     GAsyncReadyCallback  callback,
				     gpointer             user_data)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (plugin);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GError) local_error = NULL;

	task = g_task_new (plugin, cancellable, callback, user_data);
	g_task_set_source_tag (task, gs_plugin_atoll_updates_setup_async);

	if (!g_file_test (self->look_helper, G_FILE_TEST_IS_EXECUTABLE) ||
	    !g_file_test (self->install_helper, G_FILE_TEST_IS_EXECUTABLE)) {
		g_debug ("Disabling plugin, because atoll-updates is not installed");
		gs_plugin_set_enabled (plugin, FALSE);
		g_task_return_boolean (task, TRUE);
		return;
	}

	if (g_file_get_contents (BOOT_ID_FILE, &self->boot_id, NULL, NULL))
		g_strstrip (self->boot_id);

	file = g_file_new_for_path (self->state_path);
	self->monitor = g_file_monitor_file (file, G_FILE_MONITOR_NONE, NULL, &local_error);
	if (self->monitor != NULL)
		g_signal_connect (self->monitor, "changed", G_CALLBACK (state_file_changed_cb), self);
	else
		g_warning ("Cannot watch the state of atoll-updates: %s", local_error->message);

	load_state_async (self, setup_loaded_cb, g_steal_pointer (&task));
}

static gboolean
gs_plugin_atoll_updates_setup_finish (GsPlugin      *plugin,
				      GAsyncResult  *result,
				      GError       **error)
{
	return g_task_propagate_boolean (G_TASK (result), error);
}

static void
gs_plugin_atoll_updates_init (GsPluginAtollUpdates *self)
{
	/* a directory with state.json, look and install, for the tests */
	const gchar *test_dir = g_getenv ("GS_TEST_ATOLL_UPDATES_DIR");

	if (test_dir != NULL) {
		self->state_path = g_build_filename (test_dir, "state.json", NULL);
		self->look_helper = g_build_filename (test_dir, "look", NULL);
		self->install_helper = g_build_filename (test_dir, "install", NULL);
	} else {
		self->state_path = g_strdup (STATE_FILE);
		self->look_helper = g_strdup (LOOK_HELPER);
		self->install_helper = g_strdup (INSTALL_HELPER);
	}
	self->use_pkexec = (test_dir == NULL);
	self->operations = g_ptr_array_new_with_free_func (g_object_unref);

	gs_plugin_add_rule (GS_PLUGIN (self), GS_PLUGIN_RULE_RUN_BEFORE, "icons");
}

static void
gs_plugin_atoll_updates_dispose (GObject *object)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (object);

	g_cancellable_cancel (self->load_cancellable);
	g_clear_object (&self->load_cancellable);
	if (self->monitor != NULL)
		g_signal_handlers_disconnect_by_data (self->monitor, self);
	g_clear_object (&self->monitor);

	G_OBJECT_CLASS (gs_plugin_atoll_updates_parent_class)->dispose (object);
}

static void
gs_plugin_atoll_updates_finalize (GObject *object)
{
	GsPluginAtollUpdates *self = GS_PLUGIN_ATOLL_UPDATES (object);

	g_clear_pointer (&self->state, atoll_state_free);
	g_clear_pointer (&self->operations, g_ptr_array_unref);
	g_free (self->state_path);
	g_free (self->look_helper);
	g_free (self->install_helper);
	g_free (self->boot_id);

	G_OBJECT_CLASS (gs_plugin_atoll_updates_parent_class)->finalize (object);
}

static void
gs_plugin_atoll_updates_class_init (GsPluginAtollUpdatesClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	GsPluginClass *plugin_class = GS_PLUGIN_CLASS (klass);

	object_class->dispose = gs_plugin_atoll_updates_dispose;
	object_class->finalize = gs_plugin_atoll_updates_finalize;

	plugin_class->setup_async = gs_plugin_atoll_updates_setup_async;
	plugin_class->setup_finish = gs_plugin_atoll_updates_setup_finish;
	plugin_class->list_apps_async = gs_plugin_atoll_updates_list_apps_async;
	plugin_class->list_apps_finish = gs_plugin_atoll_updates_list_apps_finish;
	plugin_class->refresh_metadata_async = gs_plugin_atoll_updates_refresh_metadata_async;
	plugin_class->refresh_metadata_finish = gs_plugin_atoll_updates_refresh_metadata_finish;
	plugin_class->update_apps_async = gs_plugin_atoll_updates_update_apps_async;
	plugin_class->update_apps_finish = gs_plugin_atoll_updates_update_apps_finish;
}

GType
gs_plugin_query_type (void)
{
	return GS_TYPE_PLUGIN_ATOLL_UPDATES;
}
