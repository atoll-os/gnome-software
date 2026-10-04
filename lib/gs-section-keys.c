/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-section-keys.h"

struct _GsSectionKeys {
	GPtrArray	*current;	/* (owned) (element-type GRefString), unique */
	GPtrArray	*shown;		/* (owned) (element-type GRefString), unique */
	GHashTable	*leaving;	/* (owned) (element-type GRefString), a subset of @shown */
};

/**
 * gs_section_keys_new:
 *
 * Returns: (transfer full): keys which show nothing yet
 */
GsSectionKeys *
gs_section_keys_new (void)
{
	GsSectionKeys *self = g_new0 (GsSectionKeys, 1);

	self->current = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	self->shown = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	self->leaving = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       (GDestroyNotify) g_ref_string_release, NULL);
	return self;
}

void
gs_section_keys_free (GsSectionKeys *self)
{
	if (self == NULL)
		return;
	g_ptr_array_unref (self->current);
	g_ptr_array_unref (self->shown);
	g_hash_table_unref (self->leaving);
	g_free (self);
}

/* The shown keys: the current keys, and each leaving key of @before which
 * is not current again, after the key it followed there */
static void
merge (GsSectionKeys *self,
       GPtrArray     *before)
{
	g_autoptr(GPtrArray) merged = g_ptr_array_new_full (self->current->len + g_hash_table_size (self->leaving),
							    (GDestroyNotify) g_ref_string_release);
	g_autoptr(GHashTable) in_merged = g_hash_table_new (g_direct_hash, g_direct_equal);
	GRefString *previous = NULL;

	for (guint i = 0; i < self->current->len; i++) {
		GRefString *key = g_ptr_array_index (self->current, i);

		g_ptr_array_add (merged, g_ref_string_acquire (key));
		g_hash_table_add (in_merged, key);
	}
	for (guint i = 0; i < before->len; i++) {
		GRefString *key = g_ptr_array_index (before, i);
		guint at = 0;

		if (g_hash_table_contains (in_merged, key)) {
			previous = key;
			continue;
		}
		if (!g_hash_table_contains (self->leaving, key))
			continue;
		if (previous != NULL && g_ptr_array_find (merged, previous, &at))
			at++;
		g_ptr_array_insert (merged, (gint) at, g_ref_string_acquire (key));
		g_hash_table_add (in_merged, key);
		previous = key;
	}

	g_ptr_array_unref (self->shown);
	self->shown = g_steal_pointer (&merged);
}

/**
 * gs_section_keys_set:
 * @self: a #GsSectionKeys
 * @keys: (array length=n_keys): the current keys, unique and interned
 * @n_keys: the number of @keys
 * @out_leaving: (element-type GRefString): an array the keys which start
 *   leaving are added to, borrowed from @self; their rows must slide shut
 *   and then call gs_section_keys_row_gone()
 *
 * Makes @keys the current keys. A shown key which is no longer current
 * starts leaving, unless it is leaving already.
 */
void
gs_section_keys_set (GsSectionKeys  *self,
		     GRefString    **keys,
		     guint           n_keys,
		     GPtrArray      *out_leaving)
{
	g_autoptr(GHashTable) wanted = g_hash_table_new (g_direct_hash, g_direct_equal);
	g_autoptr(GPtrArray) before = g_ptr_array_ref (self->shown);

	g_return_if_fail (keys != NULL || n_keys == 0);
	g_return_if_fail (out_leaving != NULL);

	for (guint i = 0; i < n_keys; i++)
		g_hash_table_add (wanted, keys[i]);

	for (guint i = 0; i < before->len; i++) {
		GRefString *key = g_ptr_array_index (before, i);

		if (g_hash_table_contains (wanted, key) || g_hash_table_contains (self->leaving, key))
			continue;
		g_hash_table_add (self->leaving, g_ref_string_acquire (key));
		g_ptr_array_add (out_leaving, key);
	}

	g_ptr_array_set_size (self->current, 0);
	for (guint i = 0; i < n_keys; i++)
		g_ptr_array_add (self->current, g_ref_string_acquire (keys[i]));

	merge (self, before);
}

/**
 * gs_section_keys_row_gone:
 * @self: a #GsSectionKeys
 * @key: a leaving key whose row slid shut
 * @out_without: (element-type GRefString) (nullable): an array the
 *   shown keys without @key are added to if it is current again, borrowed
 *   from @self; %NULL if the row is gone already and the key has a new one
 *
 * @key leaves the shown keys. If it is current again, it is shown again
 * at once, with a new row: the caller first shows @out_without, which drops
 * the old row, then the shown keys. A key which is not leaving is ignored.
 *
 * Returns: whether @key came back, and @out_without was filled
 */
gboolean
gs_section_keys_row_gone (GsSectionKeys *self,
			  GRefString    *key,
			  GPtrArray     *out_without)
{
	g_autoptr(GPtrArray) before = NULL;
	gboolean back;

	g_return_val_if_fail (key != NULL, FALSE);

	if (!g_hash_table_contains (self->leaving, key))
		return FALSE;

	/* the key is held by @shown while it is removed from @leaving */
	before = g_ptr_array_ref (self->shown);
	g_hash_table_remove (self->leaving, key);
	back = g_ptr_array_find (self->current, key, NULL);
	if (back && out_without != NULL) {
		for (guint i = 0; i < before->len; i++) {
			if (g_ptr_array_index (before, i) != key)
				g_ptr_array_add (out_without, g_ptr_array_index (before, i));
		}
	}
	merge (self, before);
	return back;
}

/**
 * gs_section_keys_get_shown:
 * @self: a #GsSectionKeys
 * @out_n_keys: (out): the number of keys
 *
 * Returns: (array length=out_n_keys) (transfer none): the keys shown
 */
GRefString **
gs_section_keys_get_shown (GsSectionKeys *self,
			   guint         *out_n_keys)
{
	*out_n_keys = self->shown->len;
	return (GRefString **) self->shown->pdata;
}

/**
 * gs_section_keys_get_current:
 * @self: a #GsSectionKeys
 * @out_n_keys: (out): the number of keys
 *
 * Returns: (array length=out_n_keys) (transfer none): the current keys
 */
GRefString **
gs_section_keys_get_current (GsSectionKeys *self,
			     guint         *out_n_keys)
{
	*out_n_keys = self->current->len;
	return (GRefString **) self->current->pdata;
}

gboolean
gs_section_keys_is_current (GsSectionKeys *self,
			    GRefString    *key)
{
	return g_ptr_array_find (self->current, key, NULL);
}

gboolean
gs_section_keys_is_shown (GsSectionKeys *self,
			  GRefString    *key)
{
	return g_ptr_array_find (self->shown, key, NULL);
}

gboolean
gs_section_keys_is_leaving (GsSectionKeys *self,
			    GRefString    *key)
{
	return g_hash_table_contains (self->leaving, key);
}

/**
 * gs_section_keys_check:
 * @self: a #GsSectionKeys
 * @out_problem: (out) (optional) (transfer full): the first invariant
 *   which does not hold
 *
 * Checks the invariants: the shown keys are unique, they are exactly the
 * current keys and the leaving keys, and the current keys are shown in
 * their order.
 *
 * Returns: whether they all hold
 */
gboolean
gs_section_keys_check (GsSectionKeys  *self,
		       gchar         **out_problem)
{
	g_autoptr(GHashTable) seen = g_hash_table_new (g_direct_hash, g_direct_equal);
	g_autofree gchar *problem = NULL;
	GHashTableIter iter;
	gpointer key;
	guint next = 0;

	for (guint i = 0; i < self->shown->len && problem == NULL; i++) {
		GRefString *k = g_ptr_array_index (self->shown, i);

		if (!g_hash_table_add (seen, k))
			problem = g_strdup_printf ("%s is shown twice", (const gchar *) k);
		else if (!g_ptr_array_find (self->current, k, NULL) && !g_hash_table_contains (self->leaving, k))
			problem = g_strdup_printf ("%s is shown but neither current nor leaving", (const gchar *) k);
		else if (next < self->current->len && g_ptr_array_index (self->current, next) == k)
			next++;
	}
	if (problem == NULL && next != self->current->len)
		problem = g_strdup_printf ("the current keys are not all shown in their order (%u of %u)",
					   next, self->current->len);
	g_hash_table_iter_init (&iter, self->leaving);
	while (problem == NULL && g_hash_table_iter_next (&iter, &key, NULL)) {
		if (!g_hash_table_contains (seen, key))
			problem = g_strdup_printf ("%s is leaving but not shown", (const gchar *) key);
	}

	if (problem == NULL)
		return TRUE;
	if (out_problem != NULL)
		*out_problem = g_steal_pointer (&problem);
	return FALSE;
}
