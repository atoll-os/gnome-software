/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib.h>

#include "gs-key-diff.h"

#define N_RANDOM_RUNS 200
#define N_RANDOM_KEYS 300

/* One interned key per character of @spelling, so "abc" is three keys. */
static GPtrArray *
keys_from_string (const gchar *spelling)
{
	GPtrArray *keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

	for (const gchar *c = spelling; *c != '\0'; c++) {
		gchar name[2] = { *c, '\0' };

		g_ptr_array_add (keys, g_ref_string_new_intern (name));
	}
	return keys;
}

static GArray *
diff (GPtrArray *old,
      GPtrArray *new)
{
	GArray *splices = g_array_new (FALSE, FALSE, sizeof (GsSplice));

	gs_key_diff ((GRefString **) old->pdata, old->len,
		     (GRefString **) new->pdata, new->len, splices);
	return splices;
}

/* Applies @splices to a copy of @old, checking each position on the way,
 * and asserts that the result is @new. Returns the number of keys kept. */
static guint
assert_splices_transform (GPtrArray *old,
			  GPtrArray *new,
			  GArray    *splices)
{
	g_autoptr(GPtrArray) list = g_ptr_array_copy (old, NULL, NULL);
	guint n_removed = 0;

	/* the copy borrows the keys of @old */
	g_ptr_array_set_free_func (list, NULL);

	for (guint i = 0; i < splices->len; i++) {
		const GsSplice *splice = &g_array_index (splices, GsSplice, i);

		g_assert_cmpuint (splice->removed + splice->added, >, 0);
		g_assert_cmpuint (splice->position + splice->removed, <=, list->len);
		g_assert_cmpuint (splice->new_index + splice->added, <=, new->len);

		/* Minimal: a kept key separates this splice from the last. */
		if (i > 0) {
			const GsSplice *last = &g_array_index (splices, GsSplice, i - 1);

			g_assert_cmpuint (splice->position, >, last->position + last->added);
		}

		g_ptr_array_remove_range (list, splice->position, splice->removed);
		for (guint j = 0; j < splice->added; j++)
			g_ptr_array_insert (list, (gint) (splice->position + j),
					    g_ptr_array_index (new, splice->new_index + j));
		n_removed += splice->removed;
	}

	g_assert_cmpuint (list->len, ==, new->len);
	for (guint i = 0; i < list->len; i++)
		g_assert_true (g_ptr_array_index (list, i) == g_ptr_array_index (new, i));

	return old->len - n_removed;
}

typedef struct {
	const gchar	*old;
	const gchar	*new;
	const gchar	*splices;	/* "position:removed:new_index:added" joined by spaces */
} DiffCase;

static const DiffCase diff_cases[] = {
	{ "", "", "" },
	{ "abc", "abc", "" },
	{ "abc", "", "0:3:0:0" },
	{ "", "abc", "0:0:0:3" },
	{ "abcd", "abxd", "2:1:2:1" },
	{ "abcde", "abde", "2:1:2:0" },
	{ "abde", "abcde", "2:0:2:1" },
	/* a move is a removal and an addition */
	{ "abcde", "bcdea", "0:1:0:0 4:0:4:1" },
	{ "abcde", "eabcd", "0:0:0:1 5:1:5:0" },
	{ "abcde", "adbce", "1:0:1:1 4:1:4:0" },
	/* interleaved changes */
	{ "abcdefgh", "axcdyzgh", "1:1:1:1 4:2:4:2" },
	{ "abcdef", "xbydfz", "0:1:0:1 2:1:2:1 4:1:4:0 5:0:5:1" },
	{ "abc", "xyz", "0:3:0:3" },
	{ "abcdef", "fedcba", "0:5:0:0 1:0:1:5" },
};

static void
test_diff_table (void)
{
	for (gsize c = 0; c < G_N_ELEMENTS (diff_cases); c++) {
		const DiffCase *dc = &diff_cases[c];
		g_autoptr(GPtrArray) old = keys_from_string (dc->old);
		g_autoptr(GPtrArray) new = keys_from_string (dc->new);
		g_autoptr(GArray) splices = diff (old, new);
		g_autoptr(GString) got = g_string_new (NULL);

		for (guint i = 0; i < splices->len; i++) {
			const GsSplice *s = &g_array_index (splices, GsSplice, i);

			g_string_append_printf (got, "%s%u:%u:%u:%u", i > 0 ? " " : "",
						s->position, s->removed, s->new_index, s->added);
		}
		g_test_message ("\"%s\" -> \"%s\": %s", dc->old, dc->new, got->str);
		g_assert_cmpstr (got->str, ==, dc->splices);
		assert_splices_transform (old, new, splices);
	}
}

static void
test_diff_appends (void)
{
	g_autoptr(GPtrArray) old = keys_from_string ("ab");
	g_autoptr(GPtrArray) new = keys_from_string ("ba");
	g_autoptr(GArray) splices = g_array_new (FALSE, FALSE, sizeof (GsSplice));
	GsSplice existing = { 7, 7, 7, 7 };

	g_array_append_val (splices, existing);
	gs_key_diff ((GRefString **) old->pdata, old->len,
		     (GRefString **) new->pdata, new->len, splices);
	g_assert_cmpuint (splices->len, ==, 3);
	g_assert_cmpuint (g_array_index (splices, GsSplice, 0).position, ==, 7);
}

/* O(n²) reference: the length of the longest increasing subsequence of
 * the new positions of the old keys. */
static guint
reference_lis (GPtrArray *old,
	       GPtrArray *new)
{
	g_autofree gint *positions = g_new (gint, MAX (old->len, 1));
	g_autofree guint *best = g_new0 (guint, MAX (old->len, 1));
	guint result = 0;

	for (guint i = 0; i < old->len; i++) {
		guint index;

		positions[i] = g_ptr_array_find (new, g_ptr_array_index (old, i), &index) ? (gint) index : -1;
	}

	for (guint i = 0; i < old->len; i++) {
		if (positions[i] < 0)
			continue;
		best[i] = 1;
		for (guint j = 0; j < i; j++) {
			if (positions[j] >= 0 && positions[j] < positions[i])
				best[i] = MAX (best[i], best[j] + 1);
		}
		result = MAX (result, best[i]);
	}
	return result;
}

/* A random selection of the keys in @universe, in random order. */
static GPtrArray *
random_keys (GPtrArray *universe)
{
	GPtrArray *keys = g_ptr_array_new ();
	guint keep = (guint) g_test_rand_int_range (0, 101);

	for (guint i = 0; i < universe->len; i++) {
		if ((guint) g_test_rand_int_range (0, 100) < keep)
			g_ptr_array_add (keys, g_ptr_array_index (universe, i));
	}
	for (guint i = keys->len; i > 1; i--) {
		guint j = (guint) g_test_rand_int_range (0, (gint32) i);
		gpointer tmp = keys->pdata[i - 1];

		keys->pdata[i - 1] = keys->pdata[j];
		keys->pdata[j] = tmp;
	}
	return keys;
}

/* Like random_keys(), but keeps most of @old in order, as real result
 * updates do: a few keys leave, a few enter, a few move. */
static GPtrArray *
nudged_keys (GPtrArray *old,
	     GPtrArray *universe)
{
	GPtrArray *keys = g_ptr_array_new ();

	for (guint i = 0; i < old->len; i++) {
		if (g_test_rand_int_range (0, 10) > 0)
			g_ptr_array_add (keys, g_ptr_array_index (old, i));
	}
	for (guint i = 0; i < universe->len; i++) {
		gpointer key = g_ptr_array_index (universe, i);

		if (g_ptr_array_find (old, key, NULL) || g_test_rand_int_range (0, 20) > 0)
			continue;
		g_ptr_array_insert (keys, g_test_rand_int_range (0, (gint32) keys->len + 1), key);
	}
	for (guint n = 0; keys->len > 1 && n < 3; n++) {
		gpointer key = g_ptr_array_steal_index (keys, (guint) g_test_rand_int_range (0, (gint32) keys->len));

		g_ptr_array_insert (keys, g_test_rand_int_range (0, (gint32) keys->len + 1), key);
	}
	return keys;
}

static void
test_diff_random (void)
{
	g_autoptr(GPtrArray) universe = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

	for (guint i = 0; i < N_RANDOM_KEYS; i++) {
		g_autofree gchar *name = g_strdup_printf ("key-diff-%u", i);

		g_ptr_array_add (universe, g_ref_string_new_intern (name));
	}

	for (guint run = 0; run < N_RANDOM_RUNS; run++) {
		g_autoptr(GPtrArray) old = random_keys (universe);
		g_autoptr(GPtrArray) new = (run % 2 == 0) ? random_keys (universe) : nudged_keys (old, universe);
		g_autoptr(GArray) splices = diff (old, new);
		guint n_kept = assert_splices_transform (old, new, splices);

		g_assert_cmpuint (n_kept, ==, reference_lis (old, new));
	}
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/gnome-software/lib/key-diff/table", test_diff_table);
	g_test_add_func ("/gnome-software/lib/key-diff/appends", test_diff_appends);
	g_test_add_func ("/gnome-software/lib/key-diff/random", test_diff_random);

	return g_test_run ();
}
