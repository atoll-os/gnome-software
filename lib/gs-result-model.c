/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-key-diff.h"
#include "gs-result-model.h"

struct _GsResultModel {
	GObject			 parent_instance;

	GType			 item_type;
	GsResultModelItemFunc	 item_func;
	gpointer		 user_data;
	GDestroyNotify		 user_data_free;
	GPtrArray		*keys;		/* (owned) (element-type GRefString) */
};

static void gs_result_model_list_model_init (GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (GsResultModel, gs_result_model, G_TYPE_OBJECT,
			       G_IMPLEMENT_INTERFACE (G_TYPE_LIST_MODEL,
						      gs_result_model_list_model_init))

static GType
gs_result_model_get_item_type (GListModel *list)
{
	GsResultModel *self = GS_RESULT_MODEL (list);

	return self->item_type;
}

static guint
gs_result_model_get_n_items (GListModel *list)
{
	GsResultModel *self = GS_RESULT_MODEL (list);

	return self->keys->len;
}

static gpointer
gs_result_model_get_item (GListModel *list,
			  guint       position)
{
	GsResultModel *self = GS_RESULT_MODEL (list);

	if (position >= self->keys->len)
		return NULL;
	return self->item_func (g_ptr_array_index (self->keys, position), self->user_data);
}

static void
gs_result_model_list_model_init (GListModelInterface *iface)
{
	iface->get_item_type = gs_result_model_get_item_type;
	iface->get_n_items = gs_result_model_get_n_items;
	iface->get_item = gs_result_model_get_item;
}

static void
gs_result_model_finalize (GObject *object)
{
	GsResultModel *self = GS_RESULT_MODEL (object);

	g_ptr_array_unref (self->keys);
	if (self->user_data_free != NULL)
		self->user_data_free (self->user_data);

	G_OBJECT_CLASS (gs_result_model_parent_class)->finalize (object);
}

static void
gs_result_model_class_init (GsResultModelClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);

	object_class->finalize = gs_result_model_finalize;
}

static void
gs_result_model_init (GsResultModel *self)
{
	self->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
}

/**
 * gs_result_model_new:
 * @item_type: the #GType of the items, a subtype of #GObject
 * @item_func: (scope notified): makes the item for a key
 * @user_data: data for @item_func
 * @user_data_free: (nullable): frees @user_data with the model
 *
 * Creates an empty model. Items are made by @item_func, on the thread the
 * model is used on, and only for the positions asked for.
 *
 * Returns: (transfer full): a new #GsResultModel
 */
GsResultModel *
gs_result_model_new (GType                  item_type,
		     GsResultModelItemFunc  item_func,
		     gpointer               user_data,
		     GDestroyNotify         user_data_free)
{
	GsResultModel *self;

	g_return_val_if_fail (g_type_is_a (item_type, G_TYPE_OBJECT), NULL);
	g_return_val_if_fail (item_func != NULL, NULL);

	self = g_object_new (GS_TYPE_RESULT_MODEL, NULL);
	self->item_type = item_type;
	self->item_func = item_func;
	self->user_data = user_data;
	self->user_data_free = user_data_free;
	return self;
}

/**
 * gs_result_model_set_keys:
 * @self: a #GsResultModel
 * @keys: (array length=n_keys) (transfer none): the new keys, unique and
 *   interned
 * @n_keys: the number of @keys
 *
 * Changes the model's keys to @keys. The change is made one splice of
 * gs_key_diff() at a time, each followed by its #GListModel::items-changed,
 * so keys that stay in order keep their positions and their rows.
 *
 * A key given twice is a bug of the caller: it is reported, and shown once,
 * at its first place, so a list never shows a key in two rows.
 */
void
gs_result_model_set_keys (GsResultModel  *self,
			  GRefString    **keys,
			  guint           n_keys)
{
	g_autoptr(GArray) splices = g_array_new (FALSE, FALSE, sizeof (GsSplice));
	g_autoptr(GHashTable) seen = g_hash_table_new (g_direct_hash, g_direct_equal);
	g_autoptr(GPtrArray) unique = NULL;

	g_return_if_fail (GS_IS_RESULT_MODEL (self));
	g_return_if_fail (keys != NULL || n_keys == 0);

	for (guint i = 0; i < n_keys; i++) {
		if (g_hash_table_add (seen, keys[i])) {
			if (unique != NULL)
				g_ptr_array_add (unique, keys[i]);
			continue;
		}
		if (unique == NULL) {
			g_critical ("%s: key %s given twice", G_STRFUNC, (const gchar *) keys[i]);
			unique = g_ptr_array_new ();
			for (guint j = 0; j < i; j++)
				g_ptr_array_add (unique, keys[j]);
		}
	}
	if (unique != NULL) {
		keys = (GRefString **) unique->pdata;
		n_keys = unique->len;
	}

	gs_key_diff ((GRefString **) self->keys->pdata, self->keys->len, keys, n_keys, splices);

	for (guint i = 0; i < splices->len; i++) {
		const GsSplice *splice = &g_array_index (splices, GsSplice, i);

		g_ptr_array_remove_range (self->keys, splice->position, splice->removed);
		for (guint j = 0; j < splice->added; j++)
			g_ptr_array_insert (self->keys, (gint) (splice->position + j),
					    g_ref_string_acquire (keys[splice->new_index + j]));
		g_list_model_items_changed (G_LIST_MODEL (self), splice->position,
					    splice->removed, splice->added);
	}
}

/**
 * gs_result_model_get_key:
 * @self: a #GsResultModel
 * @position: a position in the model
 *
 * Gets the key at @position without making its item.
 *
 * Returns: (transfer none) (nullable): the key, or %NULL if @position is
 *   past the end
 */
GRefString *
gs_result_model_get_key (GsResultModel *self,
			 guint          position)
{
	g_return_val_if_fail (GS_IS_RESULT_MODEL (self), NULL);

	if (position >= self->keys->len)
		return NULL;
	return g_ptr_array_index (self->keys, position);
}
