/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 The Atoll authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* The plugin against a state file and two helpers of the test, which stand in
 * for atoll-updates: each is a shell script which writes the states
 * atoll-updates would write. */

#include "config.h"

#include <glib/gstdio.h>
#include <locale.h>

#include "gnome-software-private.h"
#include "gs-plugin-job-private.h"
#include "gs-test.h"

static const gchar * const allowlist[] = {
	"atoll-updates",
	"generic-updates",
	NULL
};

typedef struct {
	gchar		*dir;		/* (owned) */
	gchar		*boot_id;	/* (owned) */
	GsPluginLoader	*plugin_loader;	/* (owned) */
	GPtrArray	*events;	/* (owned) (element-type utf8), the messages */
} Fixture;

static void
write_file (Fixture     *fixture,
	    const gchar *name,
	    const gchar *text,
	    gint         mode)
{
	g_autofree gchar *path = g_build_filename (fixture->dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents_full (path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, mode, &error);
	g_assert_no_error (error);
}

/* @text with the name of this boot for BOOT and the time for NOW */
static void
write_state (Fixture     *fixture,
	     const gchar *text)
{
	g_autoptr(GString) state = g_string_new (text);
	g_autofree gchar *now = g_strdup_printf ("%" G_GINT64_FORMAT, g_get_real_time () / G_USEC_PER_SEC);

	g_string_replace (state, "BOOT", fixture->boot_id, 0);
	g_string_replace (state, "NOW", now, 0);
	write_file (fixture, "state.json", state->str, 0644);
}

/* A helper which returns at once and lets its unit work, as systemctl start
 * --no-block does. @work is shell; say writes a state */
static void
write_helper (Fixture     *fixture,
	      const gchar *name,
	      const gchar *work)
{
	g_autofree gchar *script = NULL;

	script = g_strdup_printf ("#!/bin/sh\n"
				  "[ $# = 0 ] || exit 2\n"
				  "cd '%s'; echo %s >> calls\n"
				  "say () { echo \"$1\" > new; mv new state.json; }\n"
				  "boot=%s\n"
				  "( %s ) > /dev/null 2>&1 &\n",
				  fixture->dir, name, fixture->boot_id, work);
	write_file (fixture, name, script, 0755);
}

static gchar *
dup_calls (Fixture *fixture)
{
	g_autofree gchar *path = g_build_filename (fixture->dir, "calls", NULL);
	gchar *calls = NULL;

	if (!g_file_get_contents (path, &calls, NULL, NULL))
		return g_strdup ("");
	g_strdelimit (calls, "\n", ' ');
	return g_strchomp (calls);
}

static void
start (Fixture *fixture)
{
	const gchar *plugin_dirs[] = { LOCALPLUGINDIR, LOCALPLUGINDIR_CORE, NULL };
	g_autoptr(GError) error = NULL;

	fixture->plugin_loader = gs_plugin_loader_new (NULL, NULL);
	for (guint i = 0; plugin_dirs[i] != NULL; i++)
		gs_plugin_loader_add_location (fixture->plugin_loader, plugin_dirs[i]);
	gs_plugin_loader_setup (fixture->plugin_loader, allowlist, NULL, NULL, &error);
	g_assert_no_error (error);
}

static void
set_up (Fixture       *fixture,
	gconstpointer  data)
{
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp ("gs-atoll-updates-XXXXXX", &error);
	g_assert_no_error (error);
	g_file_get_contents ("/proc/sys/kernel/random/boot_id", &fixture->boot_id, NULL, &error);
	g_assert_no_error (error);
	g_strstrip (fixture->boot_id);
	fixture->events = g_ptr_array_new_with_free_func (g_free);
	g_setenv ("GS_TEST_ATOLL_UPDATES_DIR", fixture->dir, TRUE);

	if (data == NULL) {
		write_helper (fixture, "look", "true");
		write_helper (fixture, "install", "true");
	}
}

static void
tear_down (Fixture       *fixture,
	   gconstpointer  data)
{
	const gchar *names[] = { "state.json", "look", "install", "calls", "new", NULL };

	g_clear_object (&fixture->plugin_loader);
	gs_test_flush_main_context ();
	for (guint i = 0; names[i] != NULL; i++) {
		g_autofree gchar *path = g_build_filename (fixture->dir, names[i], NULL);
		g_unlink (path);
	}
	g_rmdir (fixture->dir);
	g_free (fixture->dir);
	g_free (fixture->boot_id);
	g_ptr_array_unref (fixture->events);
}

static void
event_cb (GsPluginJob   *job,
	  GsPlugin      *plugin,
	  GsPluginEvent *event,
	  Fixture       *fixture)
{
	g_assert_true (gs_plugin_event_has_flag (event, GS_PLUGIN_EVENT_FLAG_INTERACTIVE));
	g_ptr_array_add (fixture->events, g_strdup (gs_plugin_event_get_error (event)->message));
}

static void
processed_cb (GObject      *source_object,
	      GAsyncResult *result,
	      gpointer      user_data)
{
	*((GAsyncResult **) user_data) = g_object_ref (result);
}

/* Runs @job as the application does, on the main context, on which the
 * plugin watches the state. gs_plugin_loader_job_process() has a context of
 * its own, on which it would not see the file change. */
static gboolean
process (Fixture       *fixture,
	 GsPluginJob   *job,
	 GCancellable  *cancellable,
	 GError       **error)
{
	g_autoptr(GAsyncResult) result = NULL;

	gs_plugin_loader_job_process_async (fixture->plugin_loader, job, cancellable, processed_cb, &result);
	while (result == NULL)
		g_main_context_iteration (NULL, TRUE);
	return gs_plugin_loader_job_process_finish (fixture->plugin_loader, result, NULL, error);
}

static GsAppList *
list_updates (Fixture *fixture)
{
	g_autoptr(GsAppQuery) query = gs_app_query_new ("is-for-update", GS_APP_QUERY_TRISTATE_TRUE, NULL);
	g_autoptr(GsPluginJob) job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_NONE);
	g_autoptr(GError) error = NULL;

	process (fixture, job, NULL, &error);
	g_assert_no_error (error);
	return g_object_ref (gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (job)));
}

static GsApp *
find_app (GsAppList   *list,
	  const gchar *id)
{
	for (guint i = 0; i < gs_app_list_length (list); i++) {
		if (g_strcmp0 (gs_app_get_id (gs_app_list_index (list, i)), id) == 0)
			return gs_app_list_index (list, i);
	}
	return NULL;
}

static void
refresh (Fixture                      *fixture,
	 GsPluginRefreshMetadataFlags  flags)
{
	g_autoptr(GsPluginJob) job = gs_plugin_job_refresh_metadata_new (1, flags);
	g_autoptr(GError) error = NULL;

	g_signal_connect (job, "event", G_CALLBACK (event_cb), fixture);
	process (fixture, job, NULL, &error);
	g_assert_no_error (error);
}

static void
update (Fixture                 *fixture,
	GsApp                   *app,
	GsPluginUpdateAppsFlags  flags)
{
	g_autoptr(GsAppList) list = gs_app_list_new ();
	g_autoptr(GsPluginJob) job = NULL;
	g_autoptr(GError) error = NULL;

	gs_app_list_add (list, app);
	job = gs_plugin_job_update_apps_new (list, flags);
	g_signal_connect (job, "event", G_CALLBACK (event_cb), fixture);
	process (fixture, job, NULL, &error);
	g_assert_no_error (error);
}

#define assert_contains(text, part) \
	g_assert_cmpstr (g_strstr_len (text, -1, part), !=, NULL)

#define WAITING "\"waiting\": {\"security\": [\"libssl3\"], \"atoll\": [\"atoll-session\", \"gnome-calendar\"], \"debian\": []}"
#define NOTHING "\"waiting\": {\"security\": [], \"atoll\": [], \"debian\": []}, \"held\": [], \"undownloaded\": []"

/* Without atoll-updates the plugin is off, whatever a state file says */
static void
test_absent (Fixture       *fixture,
	     gconstpointer  data)
{
	write_state (fixture, "{" WAITING "}");
	start (fixture);
	g_assert_false (gs_plugin_loader_get_enabled (fixture->plugin_loader, "atoll-updates"));
}

static void
test_waiting (Fixture       *fixture,
	      gconstpointer  data)
{
	g_autoptr(GsAppList) list = NULL;
	GsApp *app;
	GsAppList *related;

	write_state (fixture, "{" WAITING ", \"held\": [\"gimp\"], \"undownloaded\": [\"nano\"],"
			      " \"unfixed\": [\"curl\"], \"checked\": NOW}");
	start (fixture);
	g_assert_true (gs_plugin_loader_get_enabled (fixture->plugin_loader, "atoll-updates"));
	list = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.atoll.SystemUpdate");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE_LIVE);
	g_assert_cmpint (gs_app_get_special_kind (app), ==, GS_APP_SPECIAL_KIND_OS_UPDATE);
	g_assert_cmpstr (gs_app_get_summary (app), ==, "1 security update, 2 from Atoll");
	g_assert_cmpint (gs_app_get_update_urgency (app), ==, AS_URGENCY_KIND_CRITICAL);
	/* nobody but a person starts it, and Software does not notify of it */
	g_assert_true (gs_app_has_quirk (app, GS_APP_QUIRK_DO_NOT_AUTO_UPDATE));
	g_assert_false (gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT));
	g_assert_cmpstr (gs_app_get_metadata_item (app, "GnomeSoftware::notified-elsewhere"), ==, "True");

	/* the list has what is waiting, the text what is not */
	related = gs_app_get_related (app);
	g_assert_cmpuint (gs_app_list_length (related), ==, 3);
	g_assert_nonnull (find_app (related, "gnome-calendar"));
	g_assert_null (find_app (related, "gimp"));
	assert_contains (gs_app_get_description (app), "yet:\nnano");
	assert_contains (gs_app_get_description (app), "later:\ngimp");
	assert_contains (gs_app_get_description (app), "now:\ncurl");
	assert_contains (gs_app_get_description (app), "Last checked:");
}

/* What makes no entry: nothing waiting, packages held back, a restart of
 * another boot, and a file which is no state */
static void
test_nothing (Fixture       *fixture,
	      gconstpointer  data)
{
	const gchar *states[] = {
		"{" NOTHING "}",
		"{\"waiting\": {}, \"held\": [\"gimp\"], \"unfixed\": [\"gimp\"], \"problem\": \"metered\"}",
		"{" NOTHING ", \"restart\": \"another\", \"looking\": \"another\"}",
		"{\"waiting\": null, \"held\": 3, \"last\": [], \"installing\": null, \"problem\": 1}",
		"[]",
		"{",
		"",
	};

	for (guint i = 0; i < G_N_ELEMENTS (states); i++) {
		g_autoptr(GsAppList) list = NULL;

		write_state (fixture, states[i]);
		start (fixture);
		list = list_updates (fixture);
		g_assert_cmpuint (gs_app_list_length (list), ==, 0);
		g_clear_object (&fixture->plugin_loader);
	}
}

static void
test_reasons (Fixture       *fixture,
	      gconstpointer  data)
{
	const struct {
		const gchar *state;
		const gchar *summary;
	} cases[] = {
		{ "{" WAITING ", \"installing\": true}", "Being installed" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"battery\"}}", "battery is low" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"call\"}}", "call" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"busy\"}}", "another program" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"space\"}}", "storage" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"failed\"}}", "did not finish" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"broken\"}}", "not set up" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"stopped\"}}", "interrupted" },
		{ "{" WAITING ", \"checked\": 10, \"last\": {\"time\": 20, \"result\": \"done\"}}", "1 security update, 2 from Atoll" },
		/* old news after a newer look */
		{ "{" WAITING ", \"checked\": 30, \"last\": {\"time\": 20, \"result\": \"battery\"}}", "1 security update, 2 from Atoll" },
		{ "{\"undownloaded\": [\"nano\", \"vim\"]}", "2 updates are not downloaded yet" },
		{ "{\"undownloaded\": [\"nano\", \"vim\"], \"problem\": \"metered\"}", "2 updates wait for a network" },
		{ "{\"undownloaded\": [\"nano\"], \"problem\": \"battery\"}", "1 update waits for the charger" },
	};

	for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
		g_autoptr(GsAppList) list = NULL;

		write_state (fixture, cases[i].state);
		start (fixture);
		list = list_updates (fixture);
		g_assert_cmpuint (gs_app_list_length (list), ==, 1);
		assert_contains (gs_app_get_summary (gs_app_list_index (list, 0)), cases[i].summary);
		g_clear_object (&fixture->plugin_loader);
	}
}

static void
test_restart (Fixture       *fixture,
	      gconstpointer  data)
{
	g_autoptr(GsAppList) list = NULL;
	g_autofree gchar *calls = NULL;
	GsApp *app;

	write_state (fixture, "{" NOTHING ", \"restart\": \"BOOT\"}");
	start (fixture);
	list = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	app = gs_app_list_index (list, 0);
	g_assert_cmpstr (gs_app_get_id (app), ==, "org.atoll.SystemRestart");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE);
	g_assert_true (gs_app_has_quirk (app, GS_APP_QUIRK_NEEDS_REBOOT));
	g_assert_true (gs_app_is_downloaded (app));

	/* the page restarts after it: nothing is installed for that */
	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "");
}

static void
updates_changed_cb (GsPlugin *plugin,
		    guint    *n_changed)
{
	(*n_changed)++;
}

/* A state written by somebody else is seen without asking */
static void
test_watched (Fixture       *fixture,
	      gconstpointer  data)
{
	g_autoptr(GsAppList) before = NULL;
	g_autoptr(GsAppList) after = NULL;
	guint n_changed = 0;

	/* before the first look there is no file */
	start (fixture);
	g_signal_connect (gs_plugin_loader_find_plugin (fixture->plugin_loader, "atoll-updates"), "updates-changed", G_CALLBACK (updates_changed_cb), &n_changed);
	before = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (before), ==, 0);
	gs_test_flush_main_context ();
	n_changed = 0;

	write_state (fixture, "{" WAITING "}");
	while (n_changed == 0)
		g_main_context_iteration (NULL, TRUE);
	after = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (after), ==, 1);
}

/* The refresh ends when the look has, not when the helper has */
static void
test_look (Fixture       *fixture,
	   gconstpointer  data)
{
	g_autoptr(GsAppList) list = NULL;
	g_autofree gchar *calls = NULL;

	write_state (fixture, "{" NOTHING ", \"checked\": 1}");
	write_helper (fixture, "look",
		      "sleep 0.3; say '{\"looking\": \"'$boot'\", \"checked\": 1}'; sleep 0.7;"
		      " say '{" WAITING ", \"checked\": '$(date +%s.%N)'}'");
	start (fixture);

	/* atoll-updates looks by itself: the background check adds nothing */
	refresh (fixture, GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "");

	refresh (fixture, GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE);
	list = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (list), ==, 1);
	g_assert_cmpuint (fixture->events->len, ==, 0);
	g_free (calls);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "look");
}

static void
test_look_refused (Fixture       *fixture,
		   gconstpointer  data)
{
	const struct {
		const gchar *problem;
		const gchar *message;
	} cases[] = {
		{ "metered", "This network is metered" },
		{ "battery", "Connect the charger" },
		{ "busy", "Another program" },
		{ "sources", "does not answer" },
	};

	for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
		gint64 deadline;
		g_autoptr(GsAppList) list = NULL;
		g_autofree gchar *work = g_strdup_printf ("sleep 0.2; say '{\"checked\": 1, \"problem\": \"%s\"}'",
							  cases[i].problem);

		write_state (fixture, "{" NOTHING ", \"checked\": 1}");
		write_helper (fixture, "look", work);
		start (fixture);
		refresh (fixture, GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE);
		list = list_updates (fixture);
		g_assert_cmpuint (gs_app_list_length (list), ==, 1);
		assert_contains (gs_app_get_summary (gs_app_list_index (list, 0)), cases[i].message);
		g_clear_object (&list);

		/* a look of the timer which worked takes it back */
		write_state (fixture, "{" NOTHING ", \"checked\": NOW}");
		deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
		do {
			g_clear_object (&list);
			g_main_context_iteration (NULL, FALSE);
			list = list_updates (fixture);
		} while (gs_app_list_length (list) > 0 && g_get_monotonic_time () < deadline);
		g_assert_cmpuint (gs_app_list_length (list), ==, 0);
		g_clear_object (&fixture->plugin_loader);
	}
}

/* polkit says no: the page is told, and the refresh of the others goes on */
static void
test_look_not_allowed (Fixture       *fixture,
		       gconstpointer  data)
{
	write_file (fixture, "look", "#!/bin/sh\nexit 127\n", 0755);
	start (fixture);
	refresh (fixture, GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE);
	g_assert_cmpuint (fixture->events->len, ==, 1);
	assert_contains (g_ptr_array_index (fixture->events, 0), "Only a person using the device itself");
}

static void
test_install (Fixture       *fixture,
	      gconstpointer  data)
{
	g_autoptr(GsAppList) list = NULL;
	g_autoptr(GsAppList) after = NULL;
	g_autofree gchar *calls = NULL;
	GsApp *app;

	write_state (fixture, "{" WAITING ", \"checked\": 1, \"last\": {\"time\": 2, \"result\": \"done\"}}");
	write_helper (fixture, "install",
		      "sleep 0.3; say '{" WAITING ", \"installing\": true, \"last\": {\"time\": 2, \"result\": \"done\"}}'; sleep 0.7;"
		      " say '{" NOTHING ", \"installing\": false, \"last\": {\"time\": '$(date +%s.%N)', \"result\": \"done\"}}'");
	start (fixture);
	list = list_updates (fixture);
	app = gs_app_list_index (list, 0);

	/* only for a person, and only to install */
	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_NONE);
	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE | GS_PLUGIN_UPDATE_APPS_FLAGS_NO_APPLY);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "");
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE_LIVE);

	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	after = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (after), ==, 0);
	g_free (calls);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "install");
}

/* What atoll-updates did not install is still offered, with the reason */
static void
test_install_refused (Fixture       *fixture,
		      gconstpointer  data)
{
	g_autoptr(GsAppList) list = NULL;
	g_autoptr(GsAppList) after = NULL;
	GsApp *app;

	write_state (fixture, "{" WAITING ", \"checked\": 1}");
	write_helper (fixture, "install",
		      "say '{" WAITING ", \"checked\": 1, \"last\": {\"time\": '$(date +%s.%N)', \"result\": \"battery\"}}'");
	start (fixture);
	list = list_updates (fixture);
	app = gs_app_list_index (list, 0);
	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE_LIVE);
	after = list_updates (fixture);
	g_assert_cmpuint (gs_app_list_length (after), ==, 1);
	assert_contains (gs_app_get_summary (gs_app_list_index (after, 0)), "Connect the charger");
}

/* "Update" for updates which are not downloaded yet downloads them first */
static void
test_install_undownloaded (Fixture       *fixture,
			   gconstpointer  data)
{
	g_autoptr(GsAppList) list = NULL;
	g_autoptr(GsAppList) after = NULL;
	g_autofree gchar *calls = NULL;
	GsApp *app;

	write_state (fixture, "{\"undownloaded\": [\"nano\"], \"checked\": 1}");
	write_helper (fixture, "look", "say '{" WAITING ", \"checked\": '$(date +%s.%N)'}'");
	write_helper (fixture, "install",
		      "say '{" NOTHING ", \"last\": {\"time\": '$(date +%s.%N)', \"result\": \"done\"}}'");
	start (fixture);
	list = list_updates (fixture);
	app = gs_app_list_index (list, 0);
	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_INSTALLED);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "look install");
	g_clear_object (&fixture->plugin_loader);
	g_clear_object (&list);

	/* on a metered network it ends with the reason, and installs nothing */
	write_state (fixture, "{\"undownloaded\": [\"nano\"], \"checked\": 1}");
	write_helper (fixture, "look", "say '{\"undownloaded\": [\"nano\"], \"checked\": 1, \"problem\": \"metered\"}'");
	start (fixture);
	list = list_updates (fixture);
	app = gs_app_list_index (list, 0);
	update (fixture, app, GS_PLUGIN_UPDATE_APPS_FLAGS_INTERACTIVE);
	g_assert_cmpint (gs_app_get_state (app), ==, GS_APP_STATE_UPDATABLE_LIVE);
	after = list_updates (fixture);
	assert_contains (gs_app_get_summary (gs_app_list_index (after, 0)), "This network is metered");
	g_free (calls);
	calls = dup_calls (fixture);
	g_assert_cmpstr (calls, ==, "look install look");
}

static gboolean
cancel_cb (gpointer user_data)
{
	g_cancellable_cancel (G_CANCELLABLE (user_data));
	return G_SOURCE_REMOVE;
}

/* Cancel ends the waiting at once; nothing is left which waits */
static void
test_cancel (Fixture       *fixture,
	     gconstpointer  data)
{
	g_autoptr(GsPluginJob) job = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new ();
	g_autoptr(GError) error = NULL;

	write_state (fixture, "{" NOTHING ", \"checked\": 1}");
	write_helper (fixture, "look", "say '{\"looking\": \"'$boot'\"}'");
	start (fixture);
	job = gs_plugin_job_refresh_metadata_new (1, GS_PLUGIN_REFRESH_METADATA_FLAGS_INTERACTIVE);
	g_timeout_add (500, cancel_cb, cancellable);
	process (fixture, job, cancellable, &error);
	g_assert_nonnull (error);
}

int
main (int    argc,
      char **argv)
{
	setlocale (LC_ALL, "C.UTF-8");
	gs_test_init (&argc, &argv);

	g_test_add ("/atoll-updates/absent", Fixture, "no helpers", set_up, test_absent, tear_down);
	g_test_add ("/atoll-updates/waiting", Fixture, NULL, set_up, test_waiting, tear_down);
	g_test_add ("/atoll-updates/nothing", Fixture, NULL, set_up, test_nothing, tear_down);
	g_test_add ("/atoll-updates/reasons", Fixture, NULL, set_up, test_reasons, tear_down);
	g_test_add ("/atoll-updates/restart", Fixture, NULL, set_up, test_restart, tear_down);
	g_test_add ("/atoll-updates/watched", Fixture, NULL, set_up, test_watched, tear_down);
	g_test_add ("/atoll-updates/look", Fixture, NULL, set_up, test_look, tear_down);
	g_test_add ("/atoll-updates/look-refused", Fixture, NULL, set_up, test_look_refused, tear_down);
	g_test_add ("/atoll-updates/look-not-allowed", Fixture, NULL, set_up, test_look_not_allowed, tear_down);
	g_test_add ("/atoll-updates/install", Fixture, NULL, set_up, test_install, tear_down);
	g_test_add ("/atoll-updates/install-refused", Fixture, NULL, set_up, test_install_refused, tear_down);
	g_test_add ("/atoll-updates/install-undownloaded", Fixture, NULL, set_up, test_install_undownloaded, tear_down);
	g_test_add ("/atoll-updates/cancel", Fixture, NULL, set_up, test_cancel, tear_down);

	return g_test_run ();
}
