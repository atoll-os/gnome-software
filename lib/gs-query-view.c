/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-query-view.h"

struct _GsQueryView {
	GObject			 parent_instance;

	GsStore			*store;		/* (owned) */
	gulong			 committed_id;
	GsResultModel		*model;		/* (owned) (nullable) */
	GPtrArray		*applied_keys;	/* (owned) (nullable), the result's keys @model shows */

	GsAppQuery		*query;		/* (owned) (nullable) */
	gchar			*key;		/* (owned) (nullable), the key of @query */
	GsPluginListAppsFlags	 flags;
	GsAppListSortFunc	 presort_func;
	gpointer		 presort_data;
	GsQueryPriority		 priority;
	gboolean		 active;	/* whether @query is watched */
	GsResultStatus		 status;	/* the status last notified */
};

G_DEFINE_FINAL_TYPE (GsQueryView, gs_query_view, G_TYPE_OBJECT)

typedef enum {
	PROP_STATUS = 1,
} GsQueryViewProperty;

static GParamSpec *obj_props[PROP_STATUS + 1] = { NULL, };

enum {
	SIGNAL_CHANGED,
	SIGNAL_LAST
};

static guint signals[SIGNAL_LAST] = { 0 };

/* Changes the model's keys to those of the result, once it has any or
 * failed; while a new query loads for the first time, the model keeps the
 * keys of the one before. Without a query, the model is empty. */
static void
apply_keys (GsQueryView *self)
{
	const GsResultSet *result;

	if (self->model == NULL)
		return;
	if (self->key == NULL) {
		g_clear_pointer (&self->applied_keys, g_ptr_array_unref);
		gs_result_model_set_keys (self->model, NULL, 0);
		return;
	}

	result = gs_query_view_get_result (self);
	if (result == NULL || gs_result_set_get_status (result) == GS_RESULT_STATUS_LOADING)
		return;
	/* a result's keys are never modified: the same array, the same keys;
	 * a result replaced by a watch keeps its array */
	if (result->keys == self->applied_keys)
		return;
	g_clear_pointer (&self->applied_keys, g_ptr_array_unref);
	self->applied_keys = g_ptr_array_ref (result->keys);
	gs_result_model_set_keys (self->model, (GRefString **) result->keys->pdata, result->keys->len);
}

static void
update_status (GsQueryView *self)
{
	GsResultStatus status = gs_query_view_get_status (self);

	if (status == self->status)
		return;
	self->status = status;
	g_object_notify_by_pspec (G_OBJECT (self), obj_props[PROP_STATUS]);
}

static void
store_committed_cb (GsStore     *store,
		    GsCommit    *commit,
		    GsQueryView *self)
{
	if (!gs_changeset_has_query (commit->changes, self->key))
		return;

	apply_keys (self);
	update_status (self);
	g_signal_emit (self, signals[SIGNAL_CHANGED], 0);
}

static void
gs_query_view_get_property (GObject    *object,
			    guint       prop_id,
			    GValue     *value,
			    GParamSpec *pspec)
{
	GsQueryView *self = GS_QUERY_VIEW (object);

	switch ((GsQueryViewProperty) prop_id) {
	case PROP_STATUS:
		g_value_set_uint (value, self->status);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

static void
gs_query_view_dispose (GObject *object)
{
	GsQueryView *self = GS_QUERY_VIEW (object);

	if (self->store != NULL) {
		if (self->active && self->key != NULL)
			gs_store_unwatch_query (self->store, self->key, self->priority);
		self->active = FALSE;
		g_clear_signal_handler (&self->committed_id, self->store);
	}
	g_clear_object (&self->store);
	g_clear_object (&self->model);
	g_clear_object (&self->query);

	G_OBJECT_CLASS (gs_query_view_parent_class)->dispose (object);
}

static void
gs_query_view_finalize (GObject *object)
{
	GsQueryView *self = GS_QUERY_VIEW (object);

	g_free (self->key);
	g_clear_pointer (&self->applied_keys, g_ptr_array_unref);

	G_OBJECT_CLASS (gs_query_view_parent_class)->finalize (object);
}

static void
gs_query_view_class_init (GsQueryViewClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->get_property = gs_query_view_get_property;
	object_class->dispose = gs_query_view_dispose;
	object_class->finalize = gs_query_view_finalize;

	/**
	 * GsQueryView:status:
	 *
	 * The #GsResultStatus of the view's result set. It is
	 * %GS_RESULT_STATUS_LOADING while the store has none, and without a
	 * query.
	 */
	obj_props[PROP_STATUS] =
		g_param_spec_uint ("status", NULL, NULL,
				   0, G_MAXUINT, GS_RESULT_STATUS_LOADING,
				   G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	g_object_class_install_properties (object_class, G_N_ELEMENTS (obj_props), obj_props);

	/**
	 * GsQueryView::changed:
	 *
	 * Emitted when a commit replaced the view's result set: its keys, its
	 * status or its watchers changed. The model has the new keys by then.
	 * A result replaced only by a watch keeps its keys array, which a
	 * page can compare to the one it showed last.
	 */
	signals[SIGNAL_CHANGED] =
		g_signal_new ("changed",
			      G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
			      0, NULL, NULL, NULL,
			      G_TYPE_NONE, 0);
}

static void
gs_query_view_init (GsQueryView *self)
{
	self->status = GS_RESULT_STATUS_LOADING;
}

/**
 * gs_query_view_new:
 * @store: the store
 * @model: (nullable): a model to show the result's keys in
 * @priority: the priority to watch the query at
 *
 * Creates a view without a query; it is inactive, so it watches nothing
 * until gs_query_view_set_active(). The view changes the keys of @model,
 * which must not be changed otherwise.
 *
 * Returns: (transfer full): a new #GsQueryView
 */
GsQueryView *
gs_query_view_new (GsStore         *store,
		   GsResultModel   *model,
		   GsQueryPriority  priority)
{
	GsQueryView *self;

	g_return_val_if_fail (GS_IS_STORE (store), NULL);
	g_return_val_if_fail (model == NULL || GS_IS_RESULT_MODEL (model), NULL);
	g_return_val_if_fail (priority < GS_QUERY_PRIORITY_LAST, NULL);

	self = g_object_new (GS_TYPE_QUERY_VIEW, NULL);
	self->store = g_object_ref (store);
	self->model = (model != NULL) ? g_object_ref (model) : NULL;
	self->priority = priority;
	self->committed_id = g_signal_connect (store, "committed",
					       G_CALLBACK (store_committed_cb), self);
	return self;
}

/**
 * gs_query_view_set_query:
 * @self: a #GsQueryView
 * @query: (nullable): the query to show, or %NULL for none
 * @flags: the flags of its list job
 * @presort_func: (nullable): sorts the apps before they are refined
 * @presort_data: data for @presort_func
 *
 * Shows @query instead of the view's query. When the view is active, the
 * new query is watched before the old one is unwatched, so a result which
 * both share keeps a watcher, and is loaded again only if it is not
 * current. A query of the same key changes nothing.
 *
 * The model shows the keys of the new result at once if the store has
 * them, and keeps those of the old one while it loads for the first time.
 *
 * Returns: whether the key changed
 */
gboolean
gs_query_view_set_query (GsQueryView           *self,
			 GsAppQuery            *query,
			 GsPluginListAppsFlags  flags,
			 GsAppListSortFunc      presort_func,
			 gpointer               presort_data)
{
	g_autofree gchar *new_key = NULL;
	g_autofree gchar *old_key = NULL;

	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), FALSE);
	g_return_val_if_fail (query == NULL || GS_IS_APP_QUERY (query), FALSE);

	new_key = (query != NULL) ? gs_app_query_dup_key (query) : NULL;
	g_set_object (&self->query, query);
	self->flags = flags;
	self->presort_func = presort_func;
	self->presort_data = presort_data;
	if (g_strcmp0 (new_key, self->key) == 0)
		return FALSE;

	old_key = g_steal_pointer (&self->key);
	self->key = g_steal_pointer (&new_key);
	if (self->active && self->query != NULL)
		g_free (gs_store_watch_query (self->store, self->query, self->flags,
					      self->presort_func, self->presort_data,
					      self->priority));
	if (self->active && old_key != NULL)
		gs_store_unwatch_query (self->store, old_key, self->priority);

	apply_keys (self);
	update_status (self);
	return TRUE;
}

/**
 * gs_query_view_get_query:
 * @self: a #GsQueryView
 *
 * Returns: (transfer none) (nullable): the view's query
 */
GsAppQuery *
gs_query_view_get_query (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), NULL);

	return self->query;
}

/**
 * gs_query_view_get_key:
 * @self: a #GsQueryView
 *
 * Gets the key of the view's query, the key of its result set; it is the
 * same whether the view is active or not.
 *
 * Returns: (nullable): the key, or %NULL without a query
 */
const gchar *
gs_query_view_get_key (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), NULL);

	return self->key;
}

/**
 * gs_query_view_set_active:
 * @self: a #GsQueryView
 * @active: whether the view is shown
 *
 * Watches the view's query, or stops watching it. The store loads a
 * watched query when it is not current, and again when its sources change;
 * an unwatched one keeps its keys, which the view shows at once when it is
 * active again. An active view without a query watches the next one it is
 * given.
 */
void
gs_query_view_set_active (GsQueryView *self,
			  gboolean     active)
{
	g_return_if_fail (GS_IS_QUERY_VIEW (self));

	active = !!active;
	if (self->active == active)
		return;
	self->active = active;
	if (self->query == NULL)
		return;
	if (active)
		g_free (gs_store_watch_query (self->store, self->query, self->flags,
					      self->presort_func, self->presort_data,
					      self->priority));
	else
		gs_store_unwatch_query (self->store, self->key, self->priority);
}

/**
 * gs_query_view_get_active:
 * @self: a #GsQueryView
 *
 * Returns: whether the view watches its query, or would watch one
 */
gboolean
gs_query_view_get_active (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), FALSE);

	return self->active;
}

/**
 * gs_query_view_set_priority:
 * @self: a #GsQueryView
 * @priority: the priority to watch the query at
 *
 * Changes the priority of the view's watch, such as for a page which keeps
 * its query live at %GS_QUERY_PRIORITY_BACKGROUND and raises it to
 * %GS_QUERY_PRIORITY_FOCUS while it is shown. An active view watches at
 * the new priority before it unwatches at the old one.
 */
void
gs_query_view_set_priority (GsQueryView     *self,
			    GsQueryPriority  priority)
{
	GsQueryPriority old_priority;

	g_return_if_fail (GS_IS_QUERY_VIEW (self));
	g_return_if_fail (priority < GS_QUERY_PRIORITY_LAST);

	if (self->priority == priority)
		return;
	old_priority = self->priority;
	self->priority = priority;
	if (!self->active || self->query == NULL)
		return;
	g_free (gs_store_watch_query (self->store, self->query, self->flags,
				      self->presort_func, self->presort_data,
				      priority));
	gs_store_unwatch_query (self->store, self->key, old_priority);
}

/**
 * gs_query_view_get_priority:
 * @self: a #GsQueryView
 *
 * Returns: the priority the view watches its query at
 */
GsQueryPriority
gs_query_view_get_priority (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), GS_QUERY_PRIORITY_BACKGROUND);

	return self->priority;
}

/**
 * gs_query_view_get_model:
 * @self: a #GsQueryView
 *
 * Returns: (transfer none) (nullable): the model the view shows the keys in
 */
GsResultModel *
gs_query_view_get_model (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), NULL);

	return self->model;
}

/**
 * gs_query_view_get_result:
 * @self: a #GsQueryView
 *
 * Gets the result set of the view's query as the store has it now, with its
 * keys, whether it was truncated and its peak size.
 *
 * Returns: (transfer none) (nullable): the result set, or %NULL without a
 *   query or if the store has none
 */
const GsResultSet *
gs_query_view_get_result (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), NULL);

	if (self->key == NULL)
		return NULL;
	return gs_state_lookup_result (gs_store_get_state (self->store), self->key);
}

/**
 * gs_query_view_get_status:
 * @self: a #GsQueryView
 *
 * Gets the status of the view's result set as the store has it now
 * (ARCHITECTURE.md, 9.5); %GS_RESULT_STATUS_LOADING while the store has
 * none, and without a query.
 *
 * Returns: the status
 */
GsResultStatus
gs_query_view_get_status (GsQueryView *self)
{
	g_return_val_if_fail (GS_IS_QUERY_VIEW (self), GS_RESULT_STATUS_LOADING);

	return gs_state_get_result_status (gs_store_get_state (self->store), self->key);
}
