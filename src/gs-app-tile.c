/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * Copyright (C) 2013 Matthias Clasen <mclasen@redhat.com>
 * Copyright (C) 2019 Richard Hughes <richard@hughsie.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-app-tile.h"
#include "gs-app-handle.h"
#include "gs-common.h"

typedef struct {
	GsApp				*app;
	guint				 app_notify_idle_id;
	GsStore				*store;  /* (owned) (nullable) */
	GsAppHandle			*handle;  /* (owned) (nullable), of app's key in store */
	gulong				 handle_notify_id;
	gboolean			 following_app;  /* reads the object, not the handle */
} GsAppTilePrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE (GsAppTile, gs_app_tile, GTK_TYPE_FLOW_BOX_CHILD)

typedef enum {
	PROP_APP = 1,
} GsAppTileProperty;

static GParamSpec *obj_props[PROP_APP + 1] = { NULL, };

static void
gs_app_tile_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	GsAppTile *self = GS_APP_TILE (object);
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	switch ((GsAppTileProperty) prop_id) {
	case PROP_APP:
		g_value_set_object (value, priv->app);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_app_tile_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	GsAppTile *self = GS_APP_TILE (object);

	switch ((GsAppTileProperty) prop_id) {
	case PROP_APP:
		gs_app_tile_set_app (self, g_value_get_object (value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_app_tile_dispose (GObject *object)
{
	GsAppTile *self = GS_APP_TILE (object);
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	gs_app_tile_set_app (self, NULL);
	g_clear_object (&priv->store);

	G_OBJECT_CLASS (gs_app_tile_parent_class)->dispose (object);
}

/**
 * gs_app_tile_get_app:
 * @self: a #GsAppTile
 *
 * Get the value of #GsAppTile:app.
 *
 * Returns: (nullable) (transfer none): the #GsAppTile:app property
 */
GsApp *
gs_app_tile_get_app (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);
	g_return_val_if_fail (GS_IS_APP_TILE (self), NULL);
	return priv->app;
}

static gboolean
gs_app_tile_app_notify_idle_cb (gpointer user_data)
{
	GsAppTile *self = GS_APP_TILE (user_data);
	GsAppTileClass *klass = GS_APP_TILE_GET_CLASS (self);
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	priv->app_notify_idle_id = 0;
	klass->refresh (self);

	return G_SOURCE_REMOVE;
}

static void
gs_app_tile_schedule_refresh (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	/* Already pending, or nothing to refresh */
	if (priv->app_notify_idle_id != 0 || GS_APP_TILE_GET_CLASS (self)->refresh == NULL)
		return;

	priv->app_notify_idle_id = g_idle_add (gs_app_tile_app_notify_idle_cb, self);
}

static void gs_app_tile_app_notify_cb (GsApp      *app,
				       GParamSpec *pspec,
				       GsAppTile  *self);

/* A tile hears of its app's state and record from the handle once the
 * store knows the app (ARCHITECTURE.md, 9.3), and of the app moving to
 * another key. From the object it hears of its icons being downloaded,
 * which no record says, and, while the store does not know the app, of
 * what the tile shows of it then. */
static void
gs_app_tile_connect_app (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	if (priv->app == NULL)
		return;

	g_signal_handlers_disconnect_by_func (priv->app, gs_app_tile_app_notify_cb, self);
	g_signal_connect (priv->app, "notify::icons-state",
			  G_CALLBACK (gs_app_tile_app_notify_cb), self);
	if (!priv->following_app)
		return;

	g_signal_connect (priv->app, "notify::state",
			  G_CALLBACK (gs_app_tile_app_notify_cb), self);
	g_signal_connect (priv->app, "notify::name",
			  G_CALLBACK (gs_app_tile_app_notify_cb), self);
	g_signal_connect (priv->app, "notify::summary",
			  G_CALLBACK (gs_app_tile_app_notify_cb), self);
}

/* Whether the tile reads its app's state off the object rather than the
 * handle, as the gs_app_handle_*_or_app() readers do while the store does
 * not know the app; returns whether that changed. */
static gboolean
gs_app_tile_follow_app (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);
	gboolean follow = !gs_app_handle_is_known (priv->handle);

	if (follow == priv->following_app)
		return FALSE;
	priv->following_app = follow;
	gs_app_tile_connect_app (self);
	return TRUE;
}

static void gs_app_tile_show_app (GsAppTile *self,
				  GsApp     *app,
				  gboolean   update_handle);
static gboolean gs_app_tile_update_handle (GsAppTile *self);

/* gs_app_tile_get_state() is the only thing a tile reads off the handle;
 * progress and actions are filtered to spare a refresh for a property
 * change nothing here shows, unless they made the store know the app.
 *
 * When the app moved to another key, the tile takes the handle of that
 * key. A tile bound to a key the store had no object for takes the object
 * once the store has one, wherever it moved. */
static void
gs_app_tile_handle_notify_cb (GObject *object, GParamSpec *pspec, gpointer user_data)
{
	GsAppTile *self = GS_APP_TILE (user_data);
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);
	gboolean moved = g_strcmp0 (pspec->name, "moved-to") == 0;

	if (priv->app == NULL) {
		g_autoptr(GsApp) app = NULL;

		if (moved)
			gs_store_follow_handle (priv->store, &priv->handle, &priv->handle_notify_id,
						G_CALLBACK (gs_app_tile_handle_notify_cb), self);
		app = gs_store_dup_object (priv->store, gs_app_handle_get_key (priv->handle));
		if (app != NULL)
			gs_app_tile_show_app (self, app, FALSE);
		return;
	}

	if (moved) {
		if (gs_app_tile_update_handle (self))
			gs_app_tile_schedule_refresh (self);
		return;
	}

	if (gs_app_tile_follow_app (self)) {
		gs_app_tile_schedule_refresh (self);
		return;
	}

	if (g_strcmp0 (pspec->name, "progress") == 0 ||
	    g_strcmp0 (pspec->name, "actions") == 0)
		return;

	gs_app_tile_schedule_refresh (self);
}

/* Takes the store's handle for the key of the app; the key can change while
 * the plugins learn more about the app, such as its origin. Returns whether
 * the handle changed. */
static gboolean
gs_app_tile_update_handle (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	if (!gs_store_bind_handle (priv->store, priv->app, &priv->handle, &priv->handle_notify_id,
				   G_CALLBACK (gs_app_tile_handle_notify_cb), self))
		return FALSE;
	gs_app_tile_follow_app (self);
	return TRUE;
}

static void
gs_app_tile_app_notify_cb (GsApp *app, GParamSpec *pspec, GsAppTile *self)
{
	/* a store which does not know the app yet may know its new key */
	if (g_strcmp0 (pspec->name, "state") == 0)
		gs_app_tile_update_handle (self);
	gs_app_tile_schedule_refresh (self);
}

/**
 * gs_app_tile_get_state:
 * @self: a #GsAppTile
 *
 * The state the tile shows: the store's derived state once it knows the
 * app (ARCHITECTURE.md, 8.4), else the object's.
 *
 * Returns: a #GsAppState
 */
GsAppState
gs_app_tile_get_state (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	g_return_val_if_fail (GS_IS_APP_TILE (self), GS_APP_STATE_UNKNOWN);

	if (priv->app == NULL)
		return GS_APP_STATE_UNKNOWN;
	return gs_app_handle_state_to_show (priv->handle, priv->app);
}

/**
 * gs_app_tile_get_key:
 * @self: a #GsAppTile
 *
 * The key of the app the tile shows, for gs_shell_show_key().
 *
 * Returns: (transfer none) (nullable): the key of the tile's handle, or
 *   %NULL for a tile without a store or an app
 */
GRefString *
gs_app_tile_get_key (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	g_return_val_if_fail (GS_IS_APP_TILE (self), NULL);

	/* a tile still waiting for the store's object is a placeholder */
	if (priv->app == NULL || priv->handle == NULL)
		return NULL;
	return gs_app_handle_get_key (priv->handle);
}

/**
 * gs_app_tile_get_handle:
 * @self: a #GsAppTile
 *
 * For the subclasses' refresh: the handle to read the record and the state
 * from, with the gs_app_handle_*_or_app() readers.
 *
 * Returns: (transfer none) (nullable): the tile's handle
 */
GsAppHandle *
gs_app_tile_get_handle (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	g_return_val_if_fail (GS_IS_APP_TILE (self), NULL);

	return priv->handle;
}

/**
 * gs_app_tile_set_store:
 * @self: a #GsAppTile
 * @store: (nullable): the #GsStore to take the app's state from
 *
 * Makes the tile show the state the store derives for its app
 * (ARCHITECTURE.md, 9.3) rather than the app object's own.
 */
void
gs_app_tile_set_store (GsAppTile *self, GsStore *store)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	g_return_if_fail (GS_IS_APP_TILE (self));

	if (!g_set_object (&priv->store, store))
		return;
	gs_app_tile_update_handle (self);
	gs_app_tile_schedule_refresh (self);
}

/* Shows @app, refreshing the tile once; @update_handle is %FALSE when the
 * caller set the handle of its key */
static void
gs_app_tile_show_app (GsAppTile *self,
		      GsApp     *app,
		      gboolean   update_handle)
{
	GsAppTileClass *klass = GS_APP_TILE_GET_CLASS (self);
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	/* cancel pending refresh */
	g_clear_handle_id (&priv->app_notify_idle_id, g_source_remove);

	/* disconnect old app */
	if (priv->app != NULL)
		g_signal_handlers_disconnect_by_func (priv->app, gs_app_tile_app_notify_cb, self);
	g_set_object (&priv->app, app);
	if (update_handle)
		gs_app_tile_update_handle (self);
	gs_app_tile_follow_app (self);

	if (priv->app != NULL) {
		gs_app_tile_connect_app (self);

		/* optional refresh */
		if (klass->refresh != NULL)
			klass->refresh (self);
	}

	if (app)
		gtk_widget_add_css_class (GTK_WIDGET (self), "activatable");
	else
		gtk_widget_remove_css_class (GTK_WIDGET (self), "activatable");

	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_APP]);
}

/**
 * gs_app_tile_set_app:
 * @self: a #GsAppTile
 * @app: (transfer none) (nullable): the new value for #GsAppTile:app
 *
 * Set the value of #GsAppTile:app.
 */
void
gs_app_tile_set_app (GsAppTile *self, GsApp *app)
{
	g_return_if_fail (GS_IS_APP_TILE (self));
	g_return_if_fail (!app || GS_IS_APP (app));

	gs_app_tile_show_app (self, app, TRUE);
}

/**
 * gs_app_tile_bind_handle:
 * @self: a #GsAppTile without a store or an app
 * @store: the #GsStore @handle belongs to
 * @handle: the handle of the app to show
 * @app: (nullable): @store's object for the key of @handle
 *
 * Sets the tile's store, handle and app at once, as
 * gs_app_tile_set_store() and gs_app_tile_set_app() would, but takes
 * @handle rather than looking up the handle of @app's key again, and
 * refreshes the tile once. Without @app the tile shows as loading until
 * @store has an object for the key of @handle.
 */
void
gs_app_tile_bind_handle (GsAppTile   *self,
			 GsStore     *store,
			 GsAppHandle *handle,
			 GsApp       *app)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);

	g_return_if_fail (GS_IS_APP_TILE (self));
	g_return_if_fail (GS_IS_STORE (store));
	g_return_if_fail (GS_IS_APP_HANDLE (handle));
	g_return_if_fail (!app || GS_IS_APP (app));
	g_return_if_fail (priv->store == NULL && priv->app == NULL && priv->handle == NULL);

	/* without an object, the handle is kept to hear of the store getting
	 * one; the tile is a placeholder until then */
	priv->store = g_object_ref (store);
	priv->handle = g_object_ref (handle);
	priv->handle_notify_id = g_signal_connect (handle, "notify",
						   G_CALLBACK (gs_app_tile_handle_notify_cb), self);
	gs_app_tile_show_app (self, app, FALSE);
}

void
gs_app_tile_class_init (GsAppTileClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->get_property = gs_app_tile_get_property;
	object_class->set_property = gs_app_tile_set_property;
	object_class->dispose = gs_app_tile_dispose;

	/**
	 * GsAppTile:app: (nullable)
	 *
	 * The app to display in this tile.
	 *
	 * Set this to %NULL to display a loading/empty tile.
	 *
	 * Since: 41
	 */
	obj_props[PROP_APP] =
		g_param_spec_object ("app", "App",
				     "The app to display in this tile.",
				     GS_TYPE_APP,
				     G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);
}

void
gs_app_tile_init (GsAppTile *self)
{
	GsAppTilePrivate *priv = gs_app_tile_get_instance_private (self);
	priv->app_notify_idle_id = 0;

	gtk_widget_add_css_class (GTK_WIDGET (self), "card");
}
