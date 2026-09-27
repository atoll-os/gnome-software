/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-key-diff.h"

#define NOT_IN_NEW G_MAXUINT

/* For each old key, its index in @new, or NOT_IN_NEW. Keys are interned,
 * so they compare by pointer. */
static guint *
new_positions (GRefString **old,
	       guint        n_old,
	       GRefString **new,
	       guint        n_new)
{
	g_autoptr(GHashTable) index = g_hash_table_new (g_direct_hash, g_direct_equal);
	guint *positions = g_new (guint, n_old);

	for (guint i = 0; i < n_new; i++)
		g_hash_table_insert (index, new[i], GUINT_TO_POINTER (i + 1));

	for (guint i = 0; i < n_old; i++) {
		guint found = GPOINTER_TO_UINT (g_hash_table_lookup (index, old[i]));

		positions[i] = found > 0 ? found - 1 : NOT_IN_NEW;
	}
	return positions;
}

/* The old indices of a longest strictly increasing subsequence of
 * @positions, skipping NOT_IN_NEW, in old order. O(n log n): tails[l] is
 * the old index ending the smallest-ending increasing run of length l + 1
 * found so far, and prev links each index to the one before it in its run. */
static GArray *
longest_increasing_run (const guint *positions,
			guint        n)
{
	g_autofree guint *tails = g_new (guint, MAX (n, 1));
	g_autofree guint *prev = g_new (guint, MAX (n, 1));
	GArray *kept;
	guint len = 0;

	for (guint i = 0; i < n; i++) {
		guint lo = 0;
		guint hi = len;

		if (positions[i] == NOT_IN_NEW)
			continue;

		while (lo < hi) {
			guint mid = lo + (hi - lo) / 2;

			if (positions[tails[mid]] < positions[i])
				lo = mid + 1;
			else
				hi = mid;
		}
		prev[i] = lo > 0 ? tails[lo - 1] : NOT_IN_NEW;
		tails[lo] = i;
		if (lo == len)
			len++;
	}

	kept = g_array_sized_new (FALSE, FALSE, sizeof (guint), len);
	g_array_set_size (kept, len);
	if (len == 0)
		return kept;

	for (guint i = tails[len - 1], l = len; l > 0; i = prev[i], l--)
		g_array_index (kept, guint, l - 1) = i;
	return kept;
}

/**
 * gs_key_diff:
 * @old: (array length=n_old): the current keys, unique and interned
 * @n_old: the number of @old keys
 * @new: (array length=n_new): the keys to change to, unique and interned
 * @n_new: the number of @new keys
 * @splices: (element-type GsSplice): an array to append the splices to
 *
 * Appends to @splices the splices that transform @old into @new.
 *
 * The keys in both lists that keep their relative order stay: those of a
 * longest increasing subsequence of their new positions, taken in old
 * order. Every other old key is removed and every other new key added, so
 * a key that moved is removed and added again. Between two kept keys the
 * removed keys are one contiguous run in @old and the added keys one
 * contiguous run in @new, and both happen at the same position, so each
 * gap between kept keys becomes one splice, and a gap without changes none.
 * That is the fewest splices that keep every kept key in place, which
 * matters for GtkListBox: it rebuilds every row of a changed range.
 *
 * The result is always correct; with duplicate keys it is not minimal.
 * O(n log n) in the total number of keys.
 */
void
gs_key_diff (GRefString **old,
	     guint        n_old,
	     GRefString **new,
	     guint        n_new,
	     GArray      *splices)
{
	g_autofree guint *positions = NULL;
	g_autoptr(GArray) kept = NULL;
	guint old_next = 0;	/* the first old index not yet accounted for */
	guint new_next = 0;	/* the first new index not yet accounted for */

	g_return_if_fail (old != NULL || n_old == 0);
	g_return_if_fail (new != NULL || n_new == 0);
	g_return_if_fail (splices != NULL);
	g_return_if_fail (g_array_get_element_size (splices) == sizeof (GsSplice));

	positions = new_positions (old, n_old, new, n_new);
	kept = longest_increasing_run (positions, n_old);

	/* Walk the kept keys, plus a sentinel past both ends. Before each, the
	 * list reads new[0 .. new_next), so the gap's splice is at new_next. */
	for (guint k = 0; k <= kept->len; k++) {
		guint old_index = k < kept->len ? g_array_index (kept, guint, k) : n_old;
		guint new_index = k < kept->len ? positions[old_index] : n_new;
		GsSplice splice = {
			.position = new_next,
			.removed = old_index - old_next,
			.new_index = new_next,
			.added = new_index - new_next,
		};

		if (splice.removed > 0 || splice.added > 0)
			g_array_append_val (splices, splice);
		old_next = old_index + 1;
		new_next = new_index + 1;
	}
}

/**
 * gs_keys_equal:
 * @a: (array length=n_a): interned keys
 * @n_a: the length of @a
 * @b: (array length=n_b): interned keys
 * @n_b: the length of @b
 *
 * Returns: whether @a and @b hold the same keys in the same order; keys
 *   are interned, so they compare by pointer
 */
gboolean
gs_keys_equal (GRefString **a,
	       guint        n_a,
	       GRefString **b,
	       guint        n_b)
{
	if (n_a != n_b)
		return FALSE;
	for (guint i = 0; i < n_a; i++) {
		if (a[i] != b[i])
			return FALSE;
	}
	return TRUE;
}
