/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * The UI trace of the flow tests, see tests/flows/README.md.
 *
 * With GS_UI_TRACE=<file> set, this writes one JSON object per line to the
 * file:
 *
 *  - "frame": the visible state of the UI, from a tick callback of the main
 *    window, whenever it differs from the previous frame; so every state in
 *    the trace was on screen for at least one frame;
 *  - "event": jobs added to and removed from the job manager, the reload
 *    and updates-changed signals of the plugins, and what the pages report
 *    through GS_UI_TRACE_EVENT();
 *  - "step", "checkpoint" and "end": the progress of the flow script;
 *  - "gap": a frame which came more than GAP_MS after the previous one,
 *    which means the main loop was blocked, or took long to lay out and
 *    draw the window.
 *
 * With GS_UI_TRACE_BENCH=1 set as well, for measuring rather than testing,
 * the trace costs as little as it can: the UI is described only while a
 * "wait" step checks its predicate, there are no "commit" lines, and each
 * frame writes a "paint" line with the time from the frame clock's
 * before-paint phase to its after-paint phase, which covers the layout and
 * the drawing, without the time the trace itself took in the frame.
 *
 * With GS_UI_SCRIPT=<file> set as well, it runs the steps of a flow script
 * inside the main loop once the shell is loaded, and quits the application
 * at the end. The script also replaces the default network monitor, so a
 * step can take the network away.
 *
 * None of this is built without the meson option ui_trace.
 */

#include "config.h"

#include <stdio.h>
#include <string.h>

#include "gs-shell.h"
#include "gs-store.h"
#include "gs-app-key.h"
#include "gs-app-row.h"
#include "gs-app-tile.h"
#include "gs-screenshot-image.h"
#include "gs-progress-button.h"
#include "gs-ui-trace.h"

/* A network monitor the script can switch off and on. */

#define GS_TYPE_UI_TRACE_NETWORK_MONITOR (gs_ui_trace_network_monitor_get_type ())

typedef struct {
	GObject		 parent_instance;
	gboolean	 available;
} GsUiTraceNetworkMonitor;

typedef struct {
	GObjectClass	 parent_class;
} GsUiTraceNetworkMonitorClass;

typedef enum {
	PROP_NETWORK_AVAILABLE = 1,
	PROP_NETWORK_METERED,
	PROP_CONNECTIVITY,
} GsUiTraceNetworkMonitorProperty;

GType gs_ui_trace_network_monitor_get_type (void);
static void gs_ui_trace_network_monitor_iface_init (GNetworkMonitorInterface *iface);
static void gs_ui_trace_network_monitor_initable_iface_init (GInitableIface *iface);

G_DEFINE_TYPE_WITH_CODE (GsUiTraceNetworkMonitor, gs_ui_trace_network_monitor, G_TYPE_OBJECT,
			 G_IMPLEMENT_INTERFACE (G_TYPE_INITABLE,
						gs_ui_trace_network_monitor_initable_iface_init)
			 G_IMPLEMENT_INTERFACE (G_TYPE_NETWORK_MONITOR,
						gs_ui_trace_network_monitor_iface_init))

static void
gs_ui_trace_network_monitor_set_online (GsUiTraceNetworkMonitor *self,
                                        gboolean                 online)
{
	if (self->available == online)
		return;

	self->available = online;
	g_object_notify (G_OBJECT (self), "network-available");
	g_object_notify (G_OBJECT (self), "connectivity");
	g_signal_emit_by_name (self, "network-changed", online);
}

static gboolean
gs_ui_trace_network_monitor_can_reach (GNetworkMonitor     *monitor,
                                       GSocketConnectable  *connectable,
                                       GCancellable        *cancellable,
                                       GError             **error)
{
	GsUiTraceNetworkMonitor *self = (GsUiTraceNetworkMonitor *) monitor;

	if (self->available)
		return TRUE;

	g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE,
			     "The flow script took the network away");
	return FALSE;
}

static gboolean
gs_ui_trace_network_monitor_initable_init (GInitable     *initable,
                                           GCancellable  *cancellable,
                                           GError       **error)
{
	return TRUE;
}

static void
gs_ui_trace_network_monitor_get_property (GObject    *object,
                                          guint       prop_id,
                                          GValue     *value,
                                          GParamSpec *pspec)
{
	GsUiTraceNetworkMonitor *self = (GsUiTraceNetworkMonitor *) object;

	switch ((GsUiTraceNetworkMonitorProperty) prop_id) {
	case PROP_NETWORK_AVAILABLE:
		g_value_set_boolean (value, self->available);
		break;
	case PROP_NETWORK_METERED:
		g_value_set_boolean (value, FALSE);
		break;
	case PROP_CONNECTIVITY:
		g_value_set_enum (value, self->available ? G_NETWORK_CONNECTIVITY_FULL : G_NETWORK_CONNECTIVITY_LOCAL);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_ui_trace_network_monitor_class_init (GsUiTraceNetworkMonitorClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->get_property = gs_ui_trace_network_monitor_get_property;
	g_object_class_override_property (object_class, PROP_NETWORK_AVAILABLE, "network-available");
	g_object_class_override_property (object_class, PROP_NETWORK_METERED, "network-metered");
	g_object_class_override_property (object_class, PROP_CONNECTIVITY, "connectivity");
}

static void
gs_ui_trace_network_monitor_iface_init (GNetworkMonitorInterface *iface)
{
	iface->can_reach = gs_ui_trace_network_monitor_can_reach;
}

static void
gs_ui_trace_network_monitor_initable_iface_init (GInitableIface *iface)
{
	iface->init = gs_ui_trace_network_monitor_initable_init;
}

static void
gs_ui_trace_network_monitor_init (GsUiTraceNetworkMonitor *self)
{
	self->available = TRUE;
}

/* The trace itself */

typedef enum {
	STEP_DONE,
	STEP_PENDING,
	STEP_FAILED,
} StepResult;

typedef struct {
	guint		 line;
	gchar		*cmd;
	gchar		*arg;  /* (nullable) */
} Step;

typedef struct {
	FILE		*out;
	gint64		 t0;
	gchar		*mark;
	gchar		*last_frame;
	gint64		 last_tick;
	JsonNode	*state;
	GsShell		*shell;  /* (unowned) */
	GsPluginLoader	*plugin_loader;
	GHashTable	*jobs;  /* (element-type GsPluginJob) */
	guint		 n_ops;
	gboolean	 confirm_once;
	gboolean	 confirm_always;

	/* GS_UI_TRACE_BENCH */
	gboolean	 bench;
	GdkFrameClock	*paint_clock;  /* (unowned) (nullable) */
	gint64		 paint_start;
	gint64		 trace_us;  /* the trace's own time in the frame */

	/* the script */
	GPtrArray	*steps;  /* (element-type Step) (nullable) */
	guint		 step_index;
	gboolean	 script_started;
	gboolean	 script_finished;
	gboolean	 failed;
	gdouble		 time_scale;
	gchar		*wait_predicate;  /* (nullable) */
	gint64		 wait_deadline;
	GCancellable	*cancellable;
} GsUiTrace;

static GsUiTrace *trace = NULL;

/* Frames further apart than this are written as a gap; at 60 Hz a frame
 * takes 17 ms */
#define GAP_MS 50

static void script_step_done (StepResult result, const gchar *message);

static void
step_free (Step *step)
{
	g_free (step->cmd);
	g_free (step->arg);
	g_free (step);
}

static gdouble
trace_ms (void)
{
	return (g_get_monotonic_time () - trace->t0) / 1000.0;
}

static gchar *
json_quote (const gchar *str)
{
	g_autoptr(JsonNode) node = json_node_new (JSON_NODE_VALUE);

	if (str == NULL)
		return g_strdup ("null");
	json_node_set_string (node, str);
	return json_to_string (node, FALSE);
}

static void
write_raw_line (const gchar *line)
{
	fputs (line, trace->out);
	fputc ('\n', trace->out);
	fflush (trace->out);
}

static JsonBuilder *
line_begin (const gchar *kind)
{
	JsonBuilder *builder = json_builder_new ();

	json_builder_begin_object (builder);
	json_builder_set_member_name (builder, "k");
	json_builder_add_string_value (builder, kind);
	json_builder_set_member_name (builder, "t");
	json_builder_add_double_value (builder, trace_ms ());
	json_builder_set_member_name (builder, "mark");
	json_builder_add_string_value (builder, trace->mark);
	return builder;
}

static void
line_end (JsonBuilder *builder)
{
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *line = NULL;

	json_builder_end_object (builder);
	root = json_builder_get_root (builder);
	line = json_to_string (root, FALSE);
	write_raw_line (line);
	g_object_unref (builder);
}

void
gs_ui_trace_event (const gchar *event,
                   const gchar *detail)
{
	JsonBuilder *builder;

	if (trace == NULL)
		return;

	builder = line_begin ("event");
	json_builder_set_member_name (builder, "e");
	json_builder_add_string_value (builder, event);
	json_builder_set_member_name (builder, "detail");
	json_builder_add_string_value (builder, detail);
	line_end (builder);
}

gboolean
gs_ui_trace_take_confirmation (void)
{
	gboolean confirm;

	if (trace == NULL)
		return FALSE;

	confirm = trace->confirm_once || trace->confirm_always;
	trace->confirm_once = FALSE;
	return confirm;
}

static void
add_progress (JsonBuilder *builder,
              guint        progress)
{
	if (progress == GS_APP_PROGRESS_UNKNOWN) {
		json_builder_add_null_value (builder);
		return;
	}

	json_builder_add_int_value (builder, progress);
}

void
gs_ui_trace_add_app (JsonBuilder *builder,
                     const gchar *member,
                     GsApp       *app)
{
	if (app == NULL) {
		json_builder_set_member_name (builder, member);
		json_builder_add_null_value (builder);
		return;
	}
	gs_ui_trace_add_app_as_shown (builder, member, app,
				      gs_app_get_state (app), gs_app_get_progress (app));
}

/* Adds @app as a page shows it, with the state and progress it shows,
 * which the store derives, rather than its object's */
void
gs_ui_trace_add_app_as_shown (JsonBuilder *builder,
                              const gchar *member,
                              GsApp       *app,
                              GsAppState   state,
                              guint        progress)
{
	g_autofree gchar *ptr = NULL;

	json_builder_set_member_name (builder, member);
	if (app == NULL) {
		json_builder_add_null_value (builder);
		return;
	}

	ptr = g_strdup_printf ("%p", (void *) app);
	json_builder_begin_object (builder);
	json_builder_set_member_name (builder, "id");
	json_builder_add_string_value (builder, gs_app_get_id (app));
	json_builder_set_member_name (builder, "ptr");
	json_builder_add_string_value (builder, ptr);
	json_builder_set_member_name (builder, "state");
	json_builder_add_string_value (builder, gs_app_state_to_string (state));
	json_builder_set_member_name (builder, "progress");
	add_progress (builder, progress);
	json_builder_end_object (builder);
}

static GtkWidget *
find_progress_button (GtkWidget *widget)
{
	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		GtkWidget *found;

		if (GS_IS_PROGRESS_BUTTON (child))
			return child;
		found = find_progress_button (child);
		if (found != NULL)
			return found;
	}

	return NULL;
}

static const gchar *
describe_button (GtkWidget *button)
{
	if (button == NULL)
		return "none";
	if (!gtk_widget_get_visible (button))
		return "hidden";
	if (!gtk_widget_get_sensitive (button))
		return "off";
	return "on";
}

void
gs_ui_trace_add_app_row (JsonBuilder *builder,
                         GtkWidget   *row)
{
	g_autofree gchar *row_ptr = NULL;

	if (!GS_IS_APP_ROW (row))
		return;

	row_ptr = g_strdup_printf ("%p", (void *) row);
	json_builder_begin_object (builder);
	json_builder_set_member_name (builder, "row");
	json_builder_add_string_value (builder, row_ptr);
	gs_ui_trace_add_app (builder, "app", gs_app_row_get_app (GS_APP_ROW (row)));
	/* the state the row shows, which the store derives, next to the
	 * object's own in app.state */
	json_builder_set_member_name (builder, "state");
	json_builder_add_string_value (builder, gs_app_state_to_string (gs_app_row_get_state (GS_APP_ROW (row))));
	json_builder_set_member_name (builder, "progress");
	gs_ui_trace_add_progress (builder, gs_app_row_get_state (GS_APP_ROW (row)) == GS_APP_STATE_INSTALLING ||
				  gs_app_row_get_state (GS_APP_ROW (row)) == GS_APP_STATE_DOWNLOADING,
				  gs_app_row_get_progress (GS_APP_ROW (row)));
	json_builder_set_member_name (builder, "visible");
	json_builder_add_boolean_value (builder, gtk_widget_get_visible (row) && gtk_widget_get_child_visible (row));
	/* the store key of the row's object, which a list shows once (I6) */
	{
		g_autoptr(GRefString) key = gs_app_key_for_app (gs_app_row_get_app (GS_APP_ROW (row)));

		json_builder_set_member_name (builder, "key");
		json_builder_add_string_value (builder, key);
	}
	/* sliding shut, or shut and waiting to be removed (I6) */
	json_builder_set_member_name (builder, "unrevealing");
	json_builder_add_boolean_value (builder, gs_app_row_is_unrevealing (GS_APP_ROW (row)));
	json_builder_set_member_name (builder, "button");
	json_builder_add_string_value (builder, describe_button (find_progress_button (row)));
	json_builder_end_object (builder);
}

/* Adds a progress as a widget shows it: "none" when it shows none,
 * "unknown" while it pulses, or the percentage */
void
gs_ui_trace_add_progress (JsonBuilder *builder,
                          gboolean     shown,
                          guint        progress)
{
	g_autofree gchar *text = NULL;

	if (!shown) {
		json_builder_add_string_value (builder, "none");
		return;
	}
	if (progress == GS_APP_PROGRESS_UNKNOWN) {
		json_builder_add_string_value (builder, "unknown");
		return;
	}

	text = g_strdup_printf ("%u%%", MIN (progress, 100));
	json_builder_add_string_value (builder, text);
}

void
gs_ui_trace_add_button (JsonBuilder *builder,
                        GtkWidget   *button,
                        const gchar *name)
{
	g_autofree gchar *off = NULL;

	if (!gtk_widget_get_visible (button))
		return;
	if (gtk_widget_get_sensitive (button)) {
		json_builder_add_string_value (builder, name);
		return;
	}

	off = g_strconcat (name, "(off)", NULL);
	json_builder_add_string_value (builder, off);
}

static void
count_visible_tiles (GtkWidget             *widget,
                     GtkWidget             *scrolled_window,
                     const graphene_rect_t *view,
                     guint                 *n_visible,
                     guint                 *n_icons_pending)
{
	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		graphene_rect_t bounds;
		GsApp *app;

		if (!gtk_widget_is_drawable (child))
			continue;
		if (!GS_IS_APP_TILE (child)) {
			count_visible_tiles (child, scrolled_window, view, n_visible, n_icons_pending);
			continue;
		}
		app = gs_app_tile_get_app (GS_APP_TILE (child));
		if (app == NULL ||
		    !gtk_widget_compute_bounds (child, scrolled_window, &bounds) ||
		    !graphene_rect_intersection (&bounds, view, NULL))
			continue;
		(*n_visible)++;
		if (gs_app_get_icons_state (app) == GS_APP_ICONS_STATE_PENDING_DOWNLOAD ||
		    gs_app_get_icons_state (app) == GS_APP_ICONS_STATE_DOWNLOADING)
			(*n_icons_pending)++;
	}
}

/**
 * gs_ui_trace_count_visible_tiles:
 * @scrolled_window: the scrolled window of a page
 * @n_visible: (out): the tiles with an app inside its visible area
 * @n_icons_pending: (out): those of them whose icons are still to be
 *   downloaded
 *
 * Counts the app tiles a user sees in a page, and those still waiting for
 * their icons, as the benchmarks measure when the icons are shown.
 */
void
gs_ui_trace_count_visible_tiles (GtkWidget *scrolled_window,
                                 guint     *n_visible,
                                 guint     *n_icons_pending)
{
	graphene_rect_t view;

	*n_visible = 0;
	*n_icons_pending = 0;
	graphene_rect_init (&view, 0, 0,
			    gtk_widget_get_width (scrolled_window),
			    gtk_widget_get_height (scrolled_window));
	count_visible_tiles (scrolled_window, scrolled_window, &view, n_visible, n_icons_pending);
}

/**
 * gs_ui_trace_screenshot_shown:
 * @widget: a widget holding screenshots, such as the carousel of the
 *   details page
 *
 * Returns: whether a screenshot in @widget shows its image rather than a
 *   spinner or a placeholder
 */
gboolean
gs_ui_trace_screenshot_shown (GtkWidget *widget)
{
	if (GS_IS_SCREENSHOT_IMAGE (widget))
		return gs_screenshot_image_is_showing (GS_SCREENSHOT_IMAGE (widget));
	for (GtkWidget *child = gtk_widget_get_first_child (widget);
	     child != NULL;
	     child = gtk_widget_get_next_sibling (child)) {
		if (gs_ui_trace_screenshot_shown (child))
			return TRUE;
	}
	return FALSE;
}

gboolean
gs_ui_trace_click (GtkWidget *button)
{
	if (!gtk_widget_get_visible (button) ||
	    !gtk_widget_get_sensitive (button))
		return FALSE;

	g_signal_emit_by_name (button, "clicked");
	return TRUE;
}

/* Presses the button of an app row, the way a user does */
gboolean
gs_ui_trace_click_row_button (GtkWidget *row)
{
	GtkWidget *button = find_progress_button (row);

	if (button == NULL)
		return FALSE;
	return gs_ui_trace_click (button);
}

/* Events from the job manager and the plugin loader */

static gboolean
job_is_operation (GsPluginJob *job)
{
	return GS_IS_PLUGIN_JOB_INSTALL_APPS (job) ||
	       GS_IS_PLUGIN_JOB_UNINSTALL_APPS (job) ||
	       GS_IS_PLUGIN_JOB_UPDATE_APPS (job) ||
	       GS_IS_PLUGIN_JOB_DOWNLOAD_UPGRADE (job);
}

static GsAppList *
job_get_apps (GsPluginJob *job)
{
	if (GS_IS_PLUGIN_JOB_INSTALL_APPS (job))
		return gs_plugin_job_install_apps_get_apps (GS_PLUGIN_JOB_INSTALL_APPS (job));
	if (GS_IS_PLUGIN_JOB_UNINSTALL_APPS (job))
		return gs_plugin_job_uninstall_apps_get_apps (GS_PLUGIN_JOB_UNINSTALL_APPS (job));
	if (GS_IS_PLUGIN_JOB_UPDATE_APPS (job))
		return gs_plugin_job_update_apps_get_apps (GS_PLUGIN_JOB_UPDATE_APPS (job));
	if (GS_IS_PLUGIN_JOB_REFINE (job))
		return gs_plugin_job_refine_get_app_list (GS_PLUGIN_JOB_REFINE (job));
	return NULL;
}

/* Adds the flags property @property of @job as @member, an array of the
 * nicks of the bits set */
static void
add_flags_member (JsonBuilder *builder,
                  const gchar *member,
                  GsPluginJob *job,
                  const gchar *property)
{
	GParamSpec *pspec = g_object_class_find_property (G_OBJECT_GET_CLASS (job), property);
	GFlagsClass *flags_class;
	guint value = 0;

	if (pspec == NULL || !G_IS_PARAM_SPEC_FLAGS (pspec))
		return;
	flags_class = G_PARAM_SPEC_FLAGS (pspec)->flags_class;
	g_object_get (job, property, &value, NULL);

	json_builder_set_member_name (builder, member);
	json_builder_begin_array (builder);
	for (guint i = 0; i < flags_class->n_values; i++) {
		const GFlagsValue *flag = &flags_class->values[i];

		if (flag->value != 0 && (value & flag->value) == flag->value)
			json_builder_add_string_value (builder, flag->value_nick);
	}
	json_builder_end_array (builder);
}

/* What a refine job asks for: its job flags and the fields to read, so
 * the refines of one opening of a page can be told apart and counted */
static void
add_refine_flags (JsonBuilder *builder,
                  GsPluginJob *job)
{
	if (!GS_IS_PLUGIN_JOB_REFINE (job))
		return;
	add_flags_member (builder, "flags", job, "job-flags");
	add_flags_member (builder, "require", job, "require-flags");
}

static void
write_job_event (const gchar *event,
                 GsPluginJob *job)
{
	JsonBuilder *builder = line_begin ("event");
	GsAppList *apps = job_get_apps (job);
	g_autofree gchar *ptr = g_strdup_printf ("%p", (void *) job);

	json_builder_set_member_name (builder, "e");
	json_builder_add_string_value (builder, event);
	json_builder_set_member_name (builder, "job");
	json_builder_add_string_value (builder, G_OBJECT_TYPE_NAME (job));
	json_builder_set_member_name (builder, "ptr");
	json_builder_add_string_value (builder, ptr);
	json_builder_set_member_name (builder, "apps");
	json_builder_begin_array (builder);
	for (guint i = 0; apps != NULL && i < gs_app_list_length (apps); i++) {
		GsApp *app = gs_app_list_index (apps, i);
		g_autofree gchar *app_ptr = g_strdup_printf ("%p", (void *) app);

		json_builder_begin_object (builder);
		json_builder_set_member_name (builder, "id");
		json_builder_add_string_value (builder, gs_app_get_id (app));
		json_builder_set_member_name (builder, "ptr");
		json_builder_add_string_value (builder, app_ptr);
		json_builder_end_object (builder);
	}
	json_builder_end_array (builder);
	add_refine_flags (builder, job);
	json_builder_set_member_name (builder, "jobs");
	json_builder_add_int_value (builder, g_hash_table_size (trace->jobs));
	json_builder_set_member_name (builder, "ops");
	json_builder_add_int_value (builder, trace->n_ops);
	line_end (builder);
}

static void
job_added_cb (GsPluginLoader *plugin_loader,
              GsPluginJob    *job,
              gpointer        user_data)
{
	if (!g_hash_table_add (trace->jobs, g_object_ref (job)))
		return;
	if (job_is_operation (job))
		trace->n_ops++;
	write_job_event ("job-added", job);
}

static void
job_removed_cb (GsPluginLoader *plugin_loader,
                GsPluginJob    *job,
                gpointer        user_data)
{
	/* a job added before the trace started */
	if (!g_hash_table_contains (trace->jobs, job))
		return;
	if (job_is_operation (job))
		trace->n_ops--;
	g_hash_table_remove (trace->jobs, job);
	write_job_event ("job-removed", job);
}

static const gchar *
msg_type_to_string (GsMsgType type)
{
	switch (type) {
	case GS_MSG_FACTS:
		return "facts";
	case GS_MSG_RESULT:
		return "result";
	case GS_MSG_RESULT_STARTED:
		return "result-started";
	case GS_MSG_RESULT_FAILED:
		return "result-failed";
	case GS_MSG_SOURCE_CHANGED:
		return "source-changed";
	case GS_MSG_INTENT:
		return "intent";
	case GS_MSG_JOB_OP_STARTED:
		return "job-op-started";
	case GS_MSG_JOB_PROGRESS:
		return "job-progress";
	case GS_MSG_JOB_OP_DONE:
		return "job-op-done";
	case GS_MSG_JOB_OP_FAILED:
		return "job-op-failed";
	case GS_MSG_JOB_FINISHED:
		return "job-finished";
	case GS_MSG_REFRESH_STARTED:
		return "refresh-started";
	case GS_MSG_ENVIRONMENT:
		return "environment";
	case GS_MSG_NEED:
		return "need";
	case GS_MSG_WATCH:
		return "watch";
	case GS_MSG_UNWATCH:
		return "unwatch";
	case GS_MSG_LOAD:
		return "load";
	case GS_MSG_ICON_READY:
		return "icon-ready";
	case GS_MSG_SHOWN:
		return "shown";
	case GS_MSG_FORGET:
		return "forget";
	default:
		return "unknown";
	}
}

/* The message log (ARCHITECTURE.md, stage 2): every commit of the store with
 * what a replay through gs_reduce() needs, and audit 01's A0 metric for the
 * keys the commit changed: how many distinct objects the plugins returned
 * for a key are alive, and whether their states differ from the record. */
static void
store_committed_cb (GsStore  *store,
		    GsCommit *commit,
		    gpointer  user_data)
{
	JsonBuilder *builder = line_begin ("commit");
	const GsState *state = gs_store_get_state (store);
	guint max_objects = 0, n_multi = 0, n_differ = 0;

	json_builder_set_member_name (builder, "version");
	json_builder_add_int_value (builder, gs_state_get_version (state));
	json_builder_set_member_name (builder, "msgs");
	json_builder_begin_array (builder);
	for (guint i = 0; i < commit->msgs->len; i++) {
		const GsMsg *msg = g_ptr_array_index (commit->msgs, i);

		json_builder_begin_object (builder);
		json_builder_set_member_name (builder, "type");
		json_builder_add_string_value (builder, msg_type_to_string (msg->type));
		json_builder_set_member_name (builder, "source");
		json_builder_add_int_value (builder, msg->source);
		json_builder_set_member_name (builder, "gens");
		json_builder_begin_array (builder);
		json_builder_add_int_value (builder, msg->gens.meta);
		json_builder_add_int_value (builder, msg->gens.install);
		json_builder_end_array (builder);

		switch (msg->type) {
		case GS_MSG_FACTS:
			json_builder_set_member_name (builder, "facts");
			json_builder_begin_array (builder);
			for (guint j = 0; j < msg->facts.facts->len; j++) {
				const GsAppFacts *facts = g_ptr_array_index (msg->facts.facts, j);

				json_builder_begin_object (builder);
				json_builder_set_member_name (builder, "key");
				json_builder_add_string_value (builder, facts->key);
				if (facts->install != NULL) {
					json_builder_set_member_name (builder, "presence");
					json_builder_add_string_value (builder, gs_app_state_to_string (facts->install->presence));
					json_builder_set_member_name (builder, "provenance");
					json_builder_add_int_value (builder, facts->install->provenance);
					json_builder_set_member_name (builder, "gen");
					json_builder_add_int_value (builder, facts->install->gen);
				}
				if (facts->meta != NULL) {
					json_builder_set_member_name (builder, "meta_gen");
					json_builder_add_int_value (builder, facts->meta->gen);
				}
				json_builder_end_object (builder);
			}
			json_builder_end_array (builder);
			break;
		case GS_MSG_RESULT:
			json_builder_set_member_name (builder, "query");
			json_builder_add_string_value (builder, msg->result.query);
			json_builder_set_member_name (builder, "installed");
			json_builder_add_boolean_value (builder, msg->result.installed);
			if (msg->result.truncated) {
				json_builder_set_member_name (builder, "size_peak");
				json_builder_add_int_value (builder, msg->result.size_peak);
			}
			json_builder_set_member_name (builder, "keys");
			json_builder_begin_array (builder);
			for (guint j = 0; j < msg->result.keys->len; j++)
				json_builder_add_string_value (builder, g_ptr_array_index (msg->result.keys, j));
			json_builder_end_array (builder);
			break;
		case GS_MSG_RESULT_STARTED:
		case GS_MSG_RESULT_FAILED:
			json_builder_set_member_name (builder, "query");
			json_builder_add_string_value (builder, msg->result.query);
			json_builder_set_member_name (builder, "installed");
			json_builder_add_boolean_value (builder, msg->result.installed);
			break;
		case GS_MSG_SOURCE_CHANGED:
			json_builder_set_member_name (builder, "what");
			json_builder_add_int_value (builder, msg->source_changed.what);
			json_builder_set_member_name (builder, "cause");
			json_builder_add_int_value (builder, msg->source_changed.cause);
			json_builder_set_member_name (builder, "serial");
			json_builder_add_int_value (builder, msg->source_changed.serial);
			break;
		case GS_MSG_INTENT:
			json_builder_set_member_name (builder, "kind");
			json_builder_add_int_value (builder, msg->intent.kind);
			json_builder_set_member_name (builder, "job");
			json_builder_add_int_value (builder, (gint64) msg->intent.job_id);
			json_builder_set_member_name (builder, "keys");
			json_builder_begin_array (builder);
			for (guint j = 0; msg->intent.keys != NULL && j < msg->intent.keys->len; j++)
				json_builder_add_string_value (builder, g_ptr_array_index (msg->intent.keys, j));
			json_builder_end_array (builder);
			break;
		case GS_MSG_JOB_OP_STARTED:
		case GS_MSG_JOB_PROGRESS:
		case GS_MSG_JOB_OP_DONE:
		case GS_MSG_JOB_OP_FAILED:
		case GS_MSG_JOB_FINISHED:
			json_builder_set_member_name (builder, "job");
			json_builder_add_int_value (builder, (gint64) msg->job.job_id);
			if (msg->job.key != NULL) {
				json_builder_set_member_name (builder, "key");
				json_builder_add_string_value (builder, msg->job.key);
			}
			json_builder_set_member_name (builder, "op_type");
			json_builder_add_int_value (builder, msg->job.op_type);
			json_builder_set_member_name (builder, "progress");
			json_builder_add_int_value (builder, (gint64) msg->job.progress);
			json_builder_set_member_name (builder, "allow_cancel");
			json_builder_add_boolean_value (builder, msg->job.allow_cancel);
			if (msg->job.facts != NULL && msg->job.facts->install != NULL) {
				json_builder_set_member_name (builder, "presence");
				json_builder_add_string_value (builder, gs_app_state_to_string (msg->job.facts->install->presence));
			}
			if (msg->type == GS_MSG_JOB_FINISHED) {
				json_builder_set_member_name (builder, "serial");
				json_builder_add_int_value (builder, msg->job.serial);
			}
			break;
		case GS_MSG_SHOWN:
			json_builder_set_member_name (builder, "shown");
			json_builder_add_boolean_value (builder, msg->shown.shown);
			break;
		case GS_MSG_FORGET:
			json_builder_set_member_name (builder, "keys");
			json_builder_begin_array (builder);
			for (guint j = 0; j < msg->forget.keys->len; j++)
				json_builder_add_string_value (builder, g_ptr_array_index (msg->forget.keys, j));
			json_builder_end_array (builder);
			break;
		case GS_MSG_ENVIRONMENT:
			json_builder_set_member_name (builder, "online");
			json_builder_add_boolean_value (builder, msg->environment.online);
			json_builder_set_member_name (builder, "metered");
			json_builder_add_boolean_value (builder, msg->environment.metered);
			break;
		case GS_MSG_NEED:
			json_builder_set_member_name (builder, "key");
			json_builder_add_string_value (builder, msg->need.key);
			json_builder_set_member_name (builder, "flags");
			json_builder_add_int_value (builder, (gint64) msg->need.flags);
			json_builder_set_member_name (builder, "op");
			json_builder_add_int_value (builder, msg->need.op);
			if (msg->need.op == GS_NEED_OP_DONE) {
				json_builder_set_member_name (builder, "serial");
				json_builder_add_int_value (builder, (gint64) msg->need.serial);
				json_builder_set_member_name (builder, "ok");
				json_builder_add_boolean_value (builder, msg->need.ok);
			}
			break;
		case GS_MSG_WATCH:
		case GS_MSG_UNWATCH:
			json_builder_set_member_name (builder, "query");
			json_builder_add_string_value (builder, msg->watch.query);
			json_builder_set_member_name (builder, "installed");
			json_builder_add_boolean_value (builder, msg->watch.installed);
			json_builder_set_member_name (builder, "priority");
			json_builder_add_int_value (builder, msg->watch.priority);
			break;
		case GS_MSG_LOAD:
			json_builder_set_member_name (builder, "key");
			json_builder_add_string_value (builder, msg->load.key);
			json_builder_set_member_name (builder, "op");
			json_builder_add_int_value (builder, msg->load.op);
			json_builder_set_member_name (builder, "deps");
			json_builder_add_int_value (builder, msg->load.deps);
			if (msg->load.subject != NULL) {
				json_builder_set_member_name (builder, "subject");
				json_builder_add_string_value (builder, msg->load.subject);
			}
			json_builder_set_member_name (builder, "flag");
			json_builder_add_boolean_value (builder, msg->load.flag);
			break;
		case GS_MSG_ICON_READY:
			json_builder_set_member_name (builder, "key");
			json_builder_add_string_value (builder, msg->icon.key);
			break;
		default:
			break;
		}
		json_builder_end_object (builder);
	}
	json_builder_end_array (builder);

	for (guint i = 0; i < commit->changes->keys->len; i++) {
		GRefString *key = g_ptr_array_index (commit->changes->keys, i);
		gboolean differ = FALSE;
		guint n = gs_store_count_objects (store, key, gs_state_lookup_record (state, key), &differ);

		max_objects = MAX (max_objects, n);
		if (n > 1)
			n_multi++;
		if (differ)
			n_differ++;
	}
	json_builder_set_member_name (builder, "changed");
	json_builder_add_int_value (builder, commit->changes->keys->len);
	json_builder_set_member_name (builder, "commands");
	json_builder_add_int_value (builder, commit->commands->len);
	/* the loads of watched queries the commit asked for */
	json_builder_set_member_name (builder, "run_queries");
	json_builder_begin_array (builder);
	for (guint i = 0; i < commit->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (commit->commands, i);

		if (command->type == GS_COMMAND_RUN_QUERY)
			json_builder_add_string_value (builder, command->key);
	}
	json_builder_end_array (builder);
	json_builder_set_member_name (builder, "a0");
	json_builder_begin_object (builder);
	json_builder_set_member_name (builder, "max_objects");
	json_builder_add_int_value (builder, max_objects);
	json_builder_set_member_name (builder, "keys_with_several");
	json_builder_add_int_value (builder, n_multi);
	json_builder_set_member_name (builder, "keys_differing");
	json_builder_add_int_value (builder, n_differ);
	json_builder_end_object (builder);
	line_end (builder);
}

static void
plugin_signal_cb (GsPlugin *plugin,
                  gpointer  user_data)
{
	gs_ui_trace_event (user_data, gs_plugin_get_name (plugin));
}

/* Frames */

static void
write_frame (void)
{
	g_autoptr(JsonBuilder) builder = json_builder_new ();
	g_autofree gchar *frame = NULL;
	g_autofree gchar *mark = NULL;
	g_autofree gchar *line = NULL;

	json_builder_begin_object (builder);
	gs_shell_describe_ui (trace->shell, builder);
	json_builder_end_object (builder);

	g_clear_pointer (&trace->state, json_node_unref);
	trace->state = json_builder_get_root (builder);
	frame = json_to_string (trace->state, FALSE);
	if (g_strcmp0 (frame, trace->last_frame) == 0)
		return;

	/* the state always has a mode, so it is never empty */
	mark = json_quote (trace->mark);
	line = g_strdup_printf ("{\"k\":\"frame\",\"t\":%.1f,\"mark\":%s,%s",
				trace_ms (), mark, frame + 1);
	write_raw_line (line);
	g_free (trace->last_frame);
	trace->last_frame = g_steal_pointer (&frame);
}

/* The script */

static gchar *
node_to_value (JsonNode *node)
{
	g_autoptr(GString) str = NULL;
	JsonArray *array;

	if (node == NULL)
		return g_strdup ("");
	if (JSON_NODE_HOLDS_NULL (node))
		return g_strdup ("null");
	if (JSON_NODE_HOLDS_OBJECT (node))
		return g_strdup ("object");
	if (JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING)
		return g_strdup (json_node_get_string (node));
	if (JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_BOOLEAN)
		return g_strdup (json_node_get_boolean (node) ? "true" : "false");
	if (JSON_NODE_HOLDS_VALUE (node))
		return g_strdup_printf ("%" G_GINT64_FORMAT, json_node_get_int (node));

	/* an array of strings, joined with commas */
	str = g_string_new (NULL);
	array = json_node_get_array (node);
	for (guint i = 0; i < json_array_get_length (array); i++) {
		g_autofree gchar *value = node_to_value (json_array_get_element (array, i));
		if (i > 0)
			g_string_append_c (str, ',');
		g_string_append (str, value);
	}
	return g_string_free (g_steal_pointer (&str), FALSE);
}

static gchar *
state_lookup (const gchar *path)
{
	g_auto(GStrv) parts = NULL;
	JsonNode *node = trace->state;

	if (g_str_equal (path, "jobs"))
		return g_strdup_printf ("%u", g_hash_table_size (trace->jobs));
	if (g_str_equal (path, "ops"))
		return g_strdup_printf ("%u", trace->n_ops);
	if (g_str_equal (path, "network"))
		return g_strdup (gs_plugin_loader_get_network_available (trace->plugin_loader) ? "on" : "off");

	parts = g_strsplit (path, ".", -1);
	for (guint i = 0; parts[i] != NULL; i++) {
		JsonObject *object;

		/* a number is an index into a list, as in check.py */
		if (node != NULL && JSON_NODE_HOLDS_ARRAY (node) &&
		    g_ascii_isdigit (parts[i][0])) {
			JsonArray *array = json_node_get_array (node);
			guint64 index = g_ascii_strtoull (parts[i], NULL, 10);

			if (index >= json_array_get_length (array))
				return g_strdup ("");
			node = json_array_get_element (array, (guint) index);
			continue;
		}
		if (node == NULL || !JSON_NODE_HOLDS_OBJECT (node))
			return g_strdup ("");
		object = json_node_get_object (node);
		node = json_object_get_member (object, parts[i]);
	}

	return node_to_value (node);
}

/* A predicate is <path>=<value>, <path>!=<value> or <path>~<value> (the
 * value contains the text). */
static gboolean
predicate_holds (const gchar *predicate)
{
	const gchar *op;
	g_autofree gchar *path = NULL;
	g_autofree gchar *value = NULL;
	const gchar *expected;

	op = strpbrk (predicate, "!=~");
	if (op == NULL)
		return FALSE;

	path = g_strndup (predicate, op - predicate);
	value = state_lookup (path);

	if (g_str_has_prefix (op, "!=")) {
		expected = op + 2;
		return g_strcmp0 (value, expected) != 0;
	}

	expected = op + 1;
	if (*op == '~')
		return strstr (value, expected) != NULL;
	return g_strcmp0 (value, expected) == 0;
}

static GsShellMode
mode_from_string (const gchar *mode)
{
	if (g_strcmp0 (mode, "overview") == 0)
		return GS_SHELL_MODE_OVERVIEW;
	if (g_strcmp0 (mode, "installed") == 0)
		return GS_SHELL_MODE_INSTALLED;
	if (g_strcmp0 (mode, "updates") == 0)
		return GS_SHELL_MODE_UPDATES;
	return GS_SHELL_MODE_UNKNOWN;
}

static void
details_list_apps_cb (GObject      *source_object,
                      GAsyncResult *result,
                      gpointer      user_data)
{
	g_autofree gchar *id = user_data;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	g_autoptr(GError) local_error = NULL;
	GsAppList *list;

	if (!gs_plugin_loader_job_process_finish (GS_PLUGIN_LOADER (source_object), result,
						  &plugin_job, &local_error)) {
		script_step_done (STEP_FAILED, local_error->message);
		return;
	}

	list = gs_plugin_job_list_apps_get_result_list (GS_PLUGIN_JOB_LIST_APPS (plugin_job));
	for (guint i = 0; list != NULL && i < gs_app_list_length (list); i++) {
		GsApp *app = gs_app_list_index (list, i);

		if (g_strcmp0 (gs_app_get_id (app), id) != 0)
			continue;

		gs_shell_show_app (trace->shell, app);
		script_step_done (STEP_DONE, NULL);
		return;
	}

	script_step_done (STEP_FAILED, "no such app");
}

/* Open the details page of an app the way a user does: from its row when
 * the search page shows it, otherwise from what a search for its ID finds. */
static StepResult
step_details (const gchar *id)
{
	const gchar *keywords[] = { id, NULL };
	g_autoptr(GsAppQuery) query = NULL;
	g_autoptr(GsPluginJob) plugin_job = NULL;
	GsApp *app = gs_shell_find_app_ui (trace->shell, id);

	if (app != NULL) {
		gs_shell_show_app (trace->shell, app);
		return STEP_DONE;
	}

	query = gs_app_query_new ("keywords", keywords,
				  "refine-require-flags", GS_PLUGIN_REFINE_REQUIRE_FLAGS_ICON,
				  NULL);
	plugin_job = gs_plugin_job_list_apps_new (query, GS_PLUGIN_LIST_APPS_FLAGS_INTERACTIVE);
	gs_plugin_loader_job_process_async (trace->plugin_loader, plugin_job,
					    trace->cancellable,
					    details_list_apps_cb,
					    g_strdup (id));
	return STEP_PENDING;
}

static void
refresh_metadata_cb (GObject      *source_object,
                     GAsyncResult *result,
                     gpointer      user_data)
{
	g_autoptr(GError) local_error = NULL;

	if (!gs_plugin_loader_job_process_finish (GS_PLUGIN_LOADER (source_object), result,
						  NULL, &local_error)) {
		gs_ui_trace_event ("refresh-failed", local_error->message);
		return;
	}

	gs_ui_trace_event ("refresh-done", NULL);
}

static StepResult
step_fake (const gchar *what)
{
	GNetworkMonitor *network_monitor = g_network_monitor_get_default ();
	GActionGroup *actions;
	GsPlugin *plugin;

	/* as a real plugin says its data or its list of updates changed: the
	 * plugin loader posts the source change, which is all a page sees */
	if (g_strcmp0 (what, "updates-changed") == 0 ||
	    g_strcmp0 (what, "reload") == 0) {
		plugin = gs_plugin_loader_find_plugin (trace->plugin_loader, "dummy-catalog");
		if (plugin == NULL)
			return STEP_FAILED;
		if (g_str_equal (what, "reload"))
			gs_plugin_reload (plugin);
		else
			gs_plugin_updates_changed (plugin);
		return STEP_DONE;
	}
	if (g_strcmp0 (what, "network off") == 0 || g_strcmp0 (what, "network on") == 0) {
		if (!G_TYPE_CHECK_INSTANCE_TYPE (network_monitor, GS_TYPE_UI_TRACE_NETWORK_MONITOR))
			return STEP_FAILED;
		gs_ui_trace_network_monitor_set_online ((GsUiTraceNetworkMonitor *) network_monitor,
							g_str_equal (what, "network on"));
		return STEP_DONE;
	}
	if (g_strcmp0 (what, "refresh") == 0) {
		g_autoptr(GsPluginJob) plugin_job = NULL;

		/* a background check, as GsUpdateMonitor runs it */
		plugin_job = gs_plugin_job_refresh_metadata_new (0, GS_PLUGIN_REFRESH_METADATA_FLAGS_NONE);
		gs_plugin_loader_job_process_async (trace->plugin_loader, plugin_job,
						    trace->cancellable,
						    refresh_metadata_cb, NULL);
		return STEP_DONE;
	}

	/* everything else is for the dummy-catalog plugin */
	plugin = gs_plugin_loader_find_plugin (trace->plugin_loader, "dummy-catalog");
	actions = (plugin != NULL) ? g_object_get_data (G_OBJECT (plugin), "gs-ui-trace-fake") : NULL;
	if (actions == NULL)
		return STEP_FAILED;

	g_action_group_activate_action (actions, "fake", g_variant_new_string (what));

	/* as the icon downloader does when an icon has arrived */
	if (g_str_has_prefix (what, "icon ")) {
		g_autoptr(GsApp) app = gs_plugin_cache_lookup (plugin, what + strlen ("icon "));
		g_autoptr(GRefString) key = (app != NULL) ? gs_app_key_for_app (app) : NULL;

		if (key == NULL)
			return STEP_FAILED;
		gs_store_post (gs_plugin_loader_get_store (trace->plugin_loader), gs_msg_new_icon_ready (key));
	}
	return STEP_DONE;
}

static StepResult
step_scroll (const gchar *arg)
{
	g_auto(GStrv) args = g_strsplit (arg, " ", 2);
	gdouble value;

	if (args[0] == NULL || args[1] == NULL)
		return STEP_FAILED;
	/* the adjustment clamps "end" to the end of the page */
	value = g_str_equal (args[1], "end") ? G_MAXDOUBLE : g_ascii_strtod (args[1], NULL);
	if (!gs_shell_scroll_ui (trace->shell, args[0], value))
		return STEP_FAILED;
	return STEP_DONE;
}

/* Runs a second gnome-software with @arg, in the directory of the flow
 * file, so a file the flow names is found relative to it. It is this
 * program, also when it runs from a prefix which is not in PATH. */
static StepResult
step_remote (const gchar *arg)
{
	g_autofree gchar *self_exe = g_file_read_link ("/proc/self/exe", NULL);
	g_autofree gchar *quoted = g_shell_quote ((self_exe != NULL) ? self_exe : "gnome-software");
	g_autofree gchar *command = g_strconcat (quoted, " ", arg, NULL);
	g_autofree gchar *dir = NULL;
	g_auto(GStrv) argv = NULL;
	const gchar *script = g_getenv ("GS_UI_SCRIPT");

	if (!g_shell_parse_argv (command, NULL, &argv, NULL))
		return STEP_FAILED;
	if (script != NULL)
		dir = g_path_get_dirname (script);
	if (!g_spawn_async (dir, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL))
		return STEP_FAILED;
	return STEP_DONE;
}

static StepResult
step_wait (const gchar *arg)
{
	g_auto(GStrv) args = g_strsplit (arg, " ", 2);
	gdouble timeout_s = 10.0;

	if (args[0] == NULL)
		return STEP_FAILED;
	if (args[1] != NULL)
		timeout_s = g_ascii_strtod (args[1], NULL);

	g_free (trace->wait_predicate);
	trace->wait_predicate = g_strdup (args[0]);
	trace->wait_deadline = g_get_monotonic_time () +
			       (gint64) (timeout_s * trace->time_scale * G_USEC_PER_SEC);
	return STEP_PENDING;
}

static gboolean
sleep_done_cb (gpointer user_data)
{
	script_step_done (STEP_DONE, NULL);
	return G_SOURCE_REMOVE;
}

/* Describes every page with apps, so the checker can compare the objects
 * of @pages (space separated page names), or of the visible page and the
 * details page when NULL */
static void
write_checkpoint (const gchar *pages)
{
	JsonBuilder *builder = line_begin ("checkpoint");

	json_builder_set_member_name (builder, "check");
	json_builder_add_string_value (builder, pages);

	json_builder_set_member_name (builder, "pages");
	json_builder_begin_object (builder);
	gs_shell_describe_all_ui (trace->shell, builder);
	json_builder_end_object (builder);
	line_end (builder);
}

static void
script_finish (void)
{
	JsonBuilder *builder;
	GApplication *application = g_application_get_default ();

	if (trace->script_finished)
		return;
	trace->script_finished = TRUE;

	write_checkpoint (NULL);
	builder = line_begin ("end");
	json_builder_set_member_name (builder, "result");
	json_builder_add_string_value (builder, trace->failed ? "fail" : "ok");
	line_end (builder);

	g_action_group_activate_action (G_ACTION_GROUP (application), "quit", NULL);
}

/* Records when the compositor suspends the window, which stops its frame
 * clock: a hidden window gets no frames. */
static void
toplevel_state_notify_cb (GObject    *object,
                          GParamSpec *pspec,
                          gpointer    user_data)
{
	GdkToplevelState state = gdk_toplevel_get_state (GDK_TOPLEVEL (object));

	gs_ui_trace_event ("toplevel-state",
			   (state & GDK_TOPLEVEL_STATE_SUSPENDED) ? "suspended" : "not-suspended");
}

/* "window minimize" or "window present": hides the window from the flow,
 * as the user does by switching to another app, and shows it again. The
 * flow's waits are checked on the frame clock, which stops while the window
 * is hidden: use sleep meanwhile. "window 900x780" gives it another size, as
 * a phone does which is turned. */
static StepResult
step_window (const gchar *arg)
{
	GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (trace->shell));
	gint width, height;

	if (surface != NULL && GDK_IS_TOPLEVEL (surface) &&
	    g_object_get_data (G_OBJECT (surface), "gs-ui-trace-state") == NULL) {
		g_signal_connect (surface, "notify::state",
				  G_CALLBACK (toplevel_state_notify_cb), NULL);
		g_object_set_data (G_OBJECT (surface), "gs-ui-trace-state", GINT_TO_POINTER (1));
	}

	if (g_strcmp0 (arg, "minimize") == 0)
		gtk_window_minimize (GTK_WINDOW (trace->shell));
	else if (g_strcmp0 (arg, "present") == 0)
		gtk_window_present (GTK_WINDOW (trace->shell));
	else if (arg != NULL && sscanf (arg, "%dx%d", &width, &height) == 2)
		gtk_window_set_default_size (GTK_WINDOW (trace->shell), width, height);
	else
		return STEP_FAILED;
	return STEP_DONE;
}

static StepResult
script_run_step (Step *step)
{
	if (g_str_equal (step->cmd, "mark")) {
		g_free (trace->mark);
		trace->mark = g_strdup (step->arg);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "mode")) {
		GsShellMode mode = mode_from_string (step->arg);
		if (mode == GS_SHELL_MODE_UNKNOWN)
			return STEP_FAILED;
		gs_shell_reset_state (trace->shell);
		gs_shell_set_mode (trace->shell, mode);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "action")) {
		if (!g_action_group_has_action (G_ACTION_GROUP (g_application_get_default ()), step->arg))
			return STEP_FAILED;
		g_action_group_activate_action (G_ACTION_GROUP (g_application_get_default ()), step->arg, NULL);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "tab"))
		return gs_shell_press_tab_ui (trace->shell, step->arg) ? STEP_DONE : STEP_FAILED;
	if (g_str_equal (step->cmd, "search")) {
		gs_shell_reset_state (trace->shell);
		gs_shell_show_search (trace->shell, step->arg);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "details"))
		return step_details (step->arg);
	if (g_str_equal (step->cmd, "category")) {
		gs_shell_reset_state (trace->shell);
		return gs_shell_show_category_ui (trace->shell, step->arg) ? STEP_DONE : STEP_FAILED;
	}
	if (g_str_equal (step->cmd, "extras")) {
		g_auto(GStrv) args = g_strsplit (step->arg != NULL ? step->arg : "", " ", -1);
		/* the page asserts that it knows the mode */
		if (args[0] == NULL || args[1] == NULL || !g_str_has_prefix (args[0], "install-"))
			return STEP_FAILED;
		gs_shell_show_extras_ui (trace->shell, args[0], args + 1);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "type")) {
		gs_shell_type_search_ui (trace->shell, step->arg);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "back")) {
		gs_shell_back_ui (trace->shell);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "click")) {
		g_auto(GStrv) parts = g_strsplit (step->arg, ".", 2);
		if (parts[0] == NULL || parts[1] == NULL)
			return STEP_FAILED;
		return gs_shell_click_ui (trace->shell, parts[0], parts[1]) ? STEP_DONE : STEP_FAILED;
	}
	if (g_str_equal (step->cmd, "confirm")) {
		trace->confirm_once = TRUE;
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "auto-confirm")) {
		trace->confirm_always = g_strcmp0 (step->arg, "off") != 0;
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "wait"))
		return step_wait (step->arg);
	if (g_str_equal (step->cmd, "sleep")) {
		g_timeout_add ((guint) g_ascii_strtoull (step->arg, NULL, 10), sleep_done_cb, NULL);
		return STEP_PENDING;
	}
	if (g_str_equal (step->cmd, "window"))
		return step_window (step->arg);
	if (g_str_equal (step->cmd, "fake"))
		return step_fake (step->arg);
	if (g_str_equal (step->cmd, "scroll"))
		return step_scroll (step->arg);
	if (g_str_equal (step->cmd, "focus"))
		return gs_shell_focus_ui (trace->shell, step->arg) ? STEP_DONE : STEP_FAILED;
	if (g_str_equal (step->cmd, "remote"))
		return step_remote (step->arg);
	if (g_str_equal (step->cmd, "checkpoint")) {
		write_checkpoint (step->arg);
		return STEP_DONE;
	}
	if (g_str_equal (step->cmd, "quit")) {
		script_finish ();
		return STEP_PENDING;
	}

	return STEP_FAILED;
}

static void
write_step (Step        *step,
            const gchar *result,
            const gchar *message)
{
	JsonBuilder *builder = line_begin ("step");

	json_builder_set_member_name (builder, "i");
	json_builder_add_int_value (builder, trace->step_index);
	json_builder_set_member_name (builder, "line");
	json_builder_add_int_value (builder, step->line);
	json_builder_set_member_name (builder, "cmd");
	json_builder_add_string_value (builder, step->cmd);
	json_builder_set_member_name (builder, "arg");
	json_builder_add_string_value (builder, step->arg);
	json_builder_set_member_name (builder, "result");
	json_builder_add_string_value (builder, result);
	if (message != NULL) {
		json_builder_set_member_name (builder, "message");
		json_builder_add_string_value (builder, message);
	}
	line_end (builder);
}

static gboolean
script_next_cb (gpointer user_data)
{
	Step *step;
	StepResult result;

	if (trace->script_finished)
		return G_SOURCE_REMOVE;
	if (trace->step_index >= trace->steps->len) {
		script_finish ();
		return G_SOURCE_REMOVE;
	}

	step = g_ptr_array_index (trace->steps, trace->step_index);
	write_step (step, "start", NULL);
	result = script_run_step (step);
	if (result != STEP_PENDING)
		script_step_done (result, result == STEP_FAILED ? "cannot run the step" : NULL);

	return G_SOURCE_REMOVE;
}

static void
script_step_done (StepResult   result,
                  const gchar *message)
{
	Step *step = g_ptr_array_index (trace->steps, trace->step_index);

	g_clear_pointer (&trace->wait_predicate, g_free);

	if (result == STEP_FAILED) {
		write_step (step, "fail", message);
		trace->failed = TRUE;
		script_finish ();
		return;
	}

	write_step (step, "ok", NULL);
	trace->step_index++;
	g_idle_add (script_next_cb, NULL);
}

static void
script_tick (void)
{
	if (trace->steps == NULL || trace->script_finished)
		return;

	/* start once the shell has loaded and shows a page */
	if (!trace->script_started) {
		GsShellMode mode = gs_shell_get_mode (trace->shell);
		if (mode == GS_SHELL_MODE_UNKNOWN || mode == GS_SHELL_MODE_LOADING)
			return;
		trace->script_started = TRUE;
		g_idle_add (script_next_cb, NULL);
		return;
	}

	if (trace->wait_predicate == NULL)
		return;
	if (predicate_holds (trace->wait_predicate)) {
		script_step_done (STEP_DONE, NULL);
		return;
	}
	if (g_get_monotonic_time () > trace->wait_deadline)
		script_step_done (STEP_FAILED, "timed out");
}

static GPtrArray *
script_load (const gchar  *filename,
             GError      **error)
{
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GPtrArray) steps = g_ptr_array_new_with_free_func ((GDestroyNotify) step_free);

	if (!g_file_get_contents (filename, &contents, NULL, error))
		return NULL;

	lines = g_strsplit (contents, "\n", -1);
	for (guint i = 0; lines[i] != NULL; i++) {
		g_autofree gchar *line = g_strstrip (g_strdup (lines[i]));
		Step *step;
		gchar *space;

		/* the expectations for the checker follow the steps */
		if (g_str_has_prefix (line, "["))
			break;
		if (line[0] == '\0' || line[0] == '#')
			continue;

		step = g_new0 (Step, 1);
		step->line = i + 1;
		space = strchr (line, ' ');
		if (space != NULL) {
			*space = '\0';
			step->arg = g_strstrip (g_strdup (space + 1));
		}
		step->cmd = g_strdup (line);
		g_ptr_array_add (steps, step);
	}

	return g_steal_pointer (&steps);
}

/* The time since the previous tick, which includes what the main loop did
 * in between */
static void
write_gap (void)
{
	gint64 now = g_get_monotonic_time ();
	gint64 gap_ms = (now - trace->last_tick) / 1000;
	JsonBuilder *builder;

	if (trace->last_tick == 0 || gap_ms <= GAP_MS) {
		trace->last_tick = now;
		return;
	}

	builder = line_begin ("gap");
	json_builder_set_member_name (builder, "ms");
	json_builder_add_int_value (builder, gap_ms);
	line_end (builder);
	trace->last_tick = now;
}

static void
before_paint_cb (GdkFrameClock *frame_clock,
                 gpointer       user_data)
{
	trace->paint_start = g_get_monotonic_time ();
}

static void
after_paint_cb (GdkFrameClock *frame_clock,
                gpointer       user_data)
{
	JsonBuilder *builder;

	if (trace->paint_start == 0)
		return;
	builder = line_begin ("paint");
	json_builder_set_member_name (builder, "ms");
	/* without the time the trace itself took in the frame */
	json_builder_add_double_value (builder, (g_get_monotonic_time () - trace->paint_start - trace->trace_us) / 1000.0);
	line_end (builder);
	trace->paint_start = 0;
	trace->trace_us = 0;
}

static gboolean
tick_cb (GtkWidget     *widget,
         GdkFrameClock *frame_clock,
         gpointer       user_data)
{
	gint64 start = g_get_monotonic_time ();

	if (trace->bench && trace->paint_clock != frame_clock) {
		if (trace->paint_clock != NULL) {
			g_signal_handlers_disconnect_by_func (trace->paint_clock, before_paint_cb, NULL);
			g_signal_handlers_disconnect_by_func (trace->paint_clock, after_paint_cb, NULL);
		}
		trace->paint_clock = frame_clock;
		g_signal_connect (frame_clock, "before-paint", G_CALLBACK (before_paint_cb), NULL);
		g_signal_connect (frame_clock, "after-paint", G_CALLBACK (after_paint_cb), NULL);
	}

	write_gap ();
	/* measuring, the UI is described only for the predicate of a wait */
	if (!trace->bench || trace->wait_predicate != NULL)
		write_frame ();
	script_tick ();
	trace->trace_us += g_get_monotonic_time () - start;
	return G_SOURCE_CONTINUE;
}

/**
 * gs_ui_trace_early_init:
 *
 * Replaces the default network monitor when a flow script runs, so its
 * steps can take the network away. Call before anything asks for the
 * default network monitor.
 */
void
gs_ui_trace_early_init (void)
{
	if (g_getenv ("GS_UI_SCRIPT") == NULL)
		return;

	g_io_extension_point_implement (G_NETWORK_MONITOR_EXTENSION_POINT_NAME,
					GS_TYPE_UI_TRACE_NETWORK_MONITOR,
					"gs-ui-trace", 1000);
}

/**
 * gs_ui_trace_start:
 * @shell: the shell, after its setup
 * @plugin_loader: the plugin loader
 *
 * Starts the trace if GS_UI_TRACE is set, and the flow script if
 * GS_UI_SCRIPT is set too.
 */
void
gs_ui_trace_start (GsShell        *shell,
                   GsPluginLoader *plugin_loader)
{
	const gchar *filename = g_getenv ("GS_UI_TRACE");
	const gchar *script = g_getenv ("GS_UI_SCRIPT");
	const gchar *time_scale = g_getenv ("FLOW_TIME_SCALE");
	g_autoptr(GError) local_error = NULL;
	GPtrArray *plugins;
	FILE *out;

	if (filename == NULL || trace != NULL)
		return;

	out = fopen (filename, "w");
	if (out == NULL) {
		g_warning ("Failed to open the UI trace %s", filename);
		return;
	}

	trace = g_new0 (GsUiTrace, 1);
	trace->out = out;
	trace->t0 = g_get_monotonic_time ();
	trace->mark = g_strdup ("start");
	trace->shell = shell;
	trace->plugin_loader = g_object_ref (plugin_loader);
	trace->jobs = g_hash_table_new_full (g_direct_hash, g_direct_equal, g_object_unref, NULL);
	trace->cancellable = g_cancellable_new ();
	trace->bench = g_strcmp0 (g_getenv ("GS_UI_TRACE_BENCH"), "1") == 0;
	trace->time_scale = (time_scale != NULL) ? g_ascii_strtod (time_scale, NULL) : 1.0;
	if (trace->time_scale <= 0.0)
		trace->time_scale = 1.0;

	/* the wall clock at t = 0, so a benchmark can measure from the launch */
	{
		g_autofree gchar *real_time = g_strdup_printf ("%" G_GINT64_FORMAT, g_get_real_time ());
		gs_ui_trace_event ("real-time-us", real_time);
	}
	gs_ui_trace_event ("network-monitor", G_OBJECT_TYPE_NAME (g_network_monitor_get_default ()));

	g_signal_connect (plugin_loader, "job-added",
			  G_CALLBACK (job_added_cb), NULL);
	g_signal_connect (plugin_loader, "job-removed",
			  G_CALLBACK (job_removed_cb), NULL);
	plugins = gs_plugin_loader_get_plugins (plugin_loader);
	for (guint i = 0; i < plugins->len; i++) {
		GsPlugin *plugin = g_ptr_array_index (plugins, i);

		g_signal_connect (plugin, "reload",
				  G_CALLBACK (plugin_signal_cb), (gpointer) "reload");
		g_signal_connect (plugin, "updates-changed",
				  G_CALLBACK (plugin_signal_cb), (gpointer) "updates-changed");
	}
	if (!trace->bench)
		g_signal_connect (gs_plugin_loader_get_store (plugin_loader), "committed",
				  G_CALLBACK (store_committed_cb), NULL);

	if (script != NULL) {
		trace->steps = script_load (script, &local_error);
		if (trace->steps == NULL)
			g_warning ("Failed to load the flow script %s: %s", script, local_error->message);
	}

	gtk_widget_add_tick_callback (GTK_WIDGET (shell), tick_cb, NULL, NULL);
}
