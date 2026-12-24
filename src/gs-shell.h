/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2014-2017 Kalev Lember <klember@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <adwaita.h>
#include <gtk/gtk.h>

#include "gnome-software-private.h"

#ifdef ENABLE_UI_TRACE
#include <json-glib/json-glib.h>
#endif

G_BEGIN_DECLS

#define GS_TYPE_SHELL (gs_shell_get_type ())

G_DECLARE_FINAL_TYPE (GsShell, gs_shell, GS, SHELL, AdwApplicationWindow)

typedef enum {
	GS_SHELL_MODE_UNKNOWN,
	GS_SHELL_MODE_OVERVIEW,
	GS_SHELL_MODE_INSTALLED,
	GS_SHELL_MODE_SEARCH,
	GS_SHELL_MODE_UPDATES,
	GS_SHELL_MODE_DETAILS,
	GS_SHELL_MODE_CATEGORY,
	GS_SHELL_MODE_EXTRAS,
	GS_SHELL_MODE_LOADING,
	GS_SHELL_MODE_LAST
} GsShellMode;

typedef enum {
	GS_SHELL_INTERACTION_NONE	= (0u),
	GS_SHELL_INTERACTION_NOTIFY	= (1u << 0),
	GS_SHELL_INTERACTION_FULL	= (1u << 1) | GS_SHELL_INTERACTION_NOTIFY,
	GS_SHELL_INTERACTION_LAST
} GsShellInteraction;

GsShell		*gs_shell_new			(void);
void		 gs_shell_activate		(GsShell	*shell);
void		 gs_shell_change_mode		(GsShell	*shell,
						 GsShellMode	 mode,
						 gpointer	 data,
						 gboolean	 scroll_up);
void		 gs_shell_reset_state		(GsShell	*shell);
void		 gs_shell_set_mode		(GsShell	*shell,
						 GsShellMode	 mode);
GsShellMode	 gs_shell_get_mode		(GsShell	*shell);
const gchar	*gs_shell_get_mode_string	(GsShell	*shell);
void		 gs_shell_install		(GsShell		*shell,
						 GsApp			*app,
						 GsShellInteraction	interaction);
void		 gs_shell_uninstall		(GsShell	*shell,
						 GsApp		*app);
void		 gs_shell_refresh_updates	(GsShell	*shell);
void		 gs_shell_show_installed_updates(GsShell	*shell);
void		 gs_shell_show_repositories	(GsShell	*shell);
void		 gs_shell_show_prefs		(GsShell	*shell);
void		 gs_shell_show_app		(GsShell	*shell,
						 GsApp		*app);
void		 gs_shell_show_key		(GsShell	*shell,
						 const gchar	*key);
void		 gs_shell_show_category		(GsShell	*shell,
						 GsCategory	*category);
void		 gs_shell_show_search		(GsShell	*shell,
						 const gchar	*search);
void		 gs_shell_show_screenshot_viewer(GsShell	*shell,
						 GtkWidget	*viewer);
GtkWidget	*gs_shell_get_screenshot_viewer	(GsShell	*shell);
void		 gs_shell_show_local_file	(GsShell	*shell,
						 GFile		*file);
void		 gs_shell_show_search_result	(GsShell	*shell,
						 const gchar	*id,
						 const gchar    *search);
void		 gs_shell_show_extras_search	(GsShell	*shell,
						 const gchar	*mode,
						 gchar		**resources,
						 const gchar    *desktop_id,
						 const gchar	*ident);
void		 gs_shell_show_uri		(GsShell	*shell,
						 const gchar	*url);
gboolean	 gs_shell_is_running		(GsShell	*self);
void		 gs_shell_setup			(GsShell	*shell,
						 GsPluginLoader	*plugin_loader,
						 GCancellable	*cancellable);
void		 gs_shell_show_notification	(GsShell	*shell,
						 const gchar	*title);
void		 gs_shell_show_toast		(GsShell *shell,
						 AdwToast *toast);
gboolean	 gs_shell_get_is_narrow		(GsShell	*shell);
gboolean	 gs_shell_get_transition_running	(GsShell	*shell);
void		 gs_shell_show_metainfo		(GsShell	*shell,
						 GFile		*file);
GsAppQueryLicenseType gs_shell_get_query_license_type (GsShell	*self);
GsAppQueryDeveloperVerifiedType
		 gs_shell_get_query_developer_verified_type
						(GsShell	*self);
void		 gs_shell_set_restore_after_restart
						(GsShell	*shell,
						 gboolean	 restore);
gboolean	 gs_shell_get_and_clear_restore_after_restart
						(GsShell	*shell);

#ifdef ENABLE_UI_TRACE
void		 gs_shell_describe_ui		(GsShell	*shell,
						 JsonBuilder	*builder);
void		 gs_shell_describe_all_ui	(GsShell	*shell,
						 JsonBuilder	*builder);
gboolean	 gs_shell_click_ui		(GsShell	*shell,
						 const gchar	*page,
						 const gchar	*button);
gboolean	 gs_shell_press_tab_ui	(GsShell	*self,
					 const gchar	*page);
gboolean	 gs_shell_scroll_ui		(GsShell	*shell,
						 const gchar	*page,
						 gdouble	 value);
gboolean	 gs_shell_focus_ui		(GsShell	*shell,
						 const gchar	*page);
GsApp		*gs_shell_find_app_ui		(GsShell	*shell,
						 const gchar	*id);
gboolean	 gs_shell_show_category_ui	(GsShell	*shell,
						 const gchar	*id);
void		 gs_shell_type_search_ui	(GsShell	*shell,
						 const gchar	*text);
void		 gs_shell_show_extras_ui	(GsShell	*shell,
						 const gchar	*mode,
						 gchar		**resources);
void		 gs_shell_back_ui		(GsShell	*shell);
#endif  /* ENABLE_UI_TRACE */

G_END_DECLS
