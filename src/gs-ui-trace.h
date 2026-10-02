/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2026 Jake White
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

#include "gnome-software-private.h"
#include "gs-shell.h"

G_BEGIN_DECLS

/* The UI trace of the flow tests in tests/flows, built only with the meson
 * option ui_trace and active only when GS_UI_TRACE names the file to write
 * to. Without the option, GS_UI_TRACE_EVENT() compiles to nothing. */

#ifdef ENABLE_UI_TRACE

void		 gs_ui_trace_early_init		(void);
void		 gs_ui_trace_start		(GsShell	*shell,
						 GsPluginLoader	*plugin_loader);
gboolean	 gs_ui_trace_is_active		(void);
void		 gs_ui_trace_event		(const gchar	*event,
						 const gchar	*detail);
gboolean	 gs_ui_trace_take_confirmation	(void);

void		 gs_ui_trace_add_app		(JsonBuilder	*builder,
						 const gchar	*member,
						 GsApp		*app);
void		 gs_ui_trace_add_app_as_shown	(JsonBuilder	*builder,
						 const gchar	*member,
						 GsApp		*app,
						 GsAppState	 state,
						 guint		 progress);
void		 gs_ui_trace_add_progress	(JsonBuilder	*builder,
						 gboolean	 shown,
						 guint		 progress);
void		 gs_ui_trace_add_app_row	(JsonBuilder	*builder,
						 GtkWidget	*row);
void		 gs_ui_trace_add_button		(JsonBuilder	*builder,
						 GtkWidget	*button,
						 const gchar	*name);
void		 gs_ui_trace_count_visible_tiles (GtkWidget	*scrolled_window,
						 guint		*n_visible,
						 guint		*n_icons_pending);
gboolean	 gs_ui_trace_screenshot_shown	(GtkWidget	*widget);
gboolean	 gs_ui_trace_click		(GtkWidget	*button);
gboolean	 gs_ui_trace_click_row_button	(GtkWidget	*row);

#define GS_UI_TRACE_EVENT(event, detail) gs_ui_trace_event ((event), (detail))

#else

#define GS_UI_TRACE_EVENT(event, detail) G_STMT_START { } G_STMT_END

#endif  /* ENABLE_UI_TRACE */

G_END_DECLS
