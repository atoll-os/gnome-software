/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <glib.h>

#include "gs-key-diff.h"
#include "gs-section-keys.h"

/* The rows a GtkListBox bound to the shown keys has, as a section drives
 * them: the model changes by the keyed diff, which destroys the row of a
 * removed key and makes a new one for an added key; a leaving key's row
 * slides shut, and when it is shut the section calls row_gone(). */
typedef struct {
	GRefString	*key;
	guint		 id;
	gboolean	 sliding;
} Row;

typedef struct {
	GsSectionKeys	*keys;
	GArray		*rows;		/* (element-type Row) */
	guint		 next_id;
	GString		*log;		/* the events so far, for a failure */
} Section;

static void
section_init (Section *s)
{
	s->keys = gs_section_keys_new ();
	s->rows = g_array_new (FALSE, FALSE, sizeof (Row));
	s->next_id = 1;
	s->log = g_string_new (NULL);
}

static void
section_clear (Section *s)
{
	gs_section_keys_free (s->keys);
	g_array_unref (s->rows);
	g_string_free (s->log, TRUE);
}

static G_NORETURN void
fail (Section     *s,
      const gchar *problem)
{
	g_error ("after %s: %s", s->log->str, problem);
}

static GPtrArray *
current_keys (Section *s)
{
	static GPtrArray *keys = NULL;
	GRefString **current;
	guint n_current;

	if (keys == NULL)
		keys = g_ptr_array_new ();
	g_ptr_array_set_size (keys, 0);
	current = gs_section_keys_get_current (s->keys, &n_current);
	for (guint i = 0; i < n_current; i++)
		g_ptr_array_add (keys, current[i]);
	return keys;
}

static gint
row_index (Section    *s,
	   GRefString *key)
{
	for (guint i = 0; i < s->rows->len; i++) {
		if (g_array_index (s->rows, Row, i).key == key)
			return (gint) i;
	}
	return -1;
}

/* Shows @keys as the list box does, by the splices of the keyed diff,
 * which destroys the row of a key that moved, sliding or not */
static void
show (Section     *s,
      GRefString **keys,
      guint        n_keys)
{
	g_autoptr(GPtrArray) old = g_ptr_array_new ();
	g_autoptr(GArray) splices = g_array_new (FALSE, FALSE, sizeof (GsSplice));

	for (guint i = 0; i < s->rows->len; i++)
		g_ptr_array_add (old, g_array_index (s->rows, Row, i).key);
	gs_key_diff ((GRefString **) old->pdata, old->len, keys, n_keys, splices);

	for (guint i = 0; i < splices->len; i++) {
		const GsSplice *sp = &g_array_index (splices, GsSplice, i);

		g_array_remove_range (s->rows, sp->position, sp->removed);
		for (guint j = 0; j < sp->added; j++) {
			Row row = { keys[sp->new_index + j], s->next_id++, FALSE };

			g_array_insert_val (s->rows, sp->position + j, row);
		}
	}
}

/* What the section does after every change of the model, once the rows
 * of the keys which started leaving slide: a leaving key whose row is new,
 * as the diff replaced the sliding one (the key moved), stops leaving if it
 * is current, as it has its new row already; else the new row slides shut
 * in turn. Neither changes the shown keys. */
static void
settle (Section *s)
{
	for (guint i = 0; i < s->rows->len; i++) {
		Row *row = &g_array_index (s->rows, Row, i);
		g_autoptr(GPtrArray) before = NULL;
		GRefString **shown;
		guint n_shown, n_after;
		GRefString **after;

		if (row->sliding || !gs_section_keys_is_leaving (s->keys, row->key))
			continue;
		if (!g_ptr_array_find (current_keys (s), row->key, NULL)) {
			row->sliding = TRUE;
			continue;
		}
		shown = gs_section_keys_get_shown (s->keys, &n_shown);
		before = g_ptr_array_new ();
		for (guint j = 0; j < n_shown; j++)
			g_ptr_array_add (before, shown[j]);
		if (!gs_section_keys_row_gone (s->keys, row->key, NULL))
			fail (s, "a current leaving key was not taken as back");
		after = gs_section_keys_get_shown (s->keys, &n_after);
		if (!gs_keys_equal ((GRefString **) before->pdata, before->len, after, n_after))
			fail (s, "settling a key which came back changed the shown keys");
	}
}

static void
check (Section *s)
{
	g_autofree gchar *problem = NULL;
	GRefString **shown;
	guint n_shown;

	if (!gs_section_keys_check (s->keys, &problem))
		fail (s, problem);

	shown = gs_section_keys_get_shown (s->keys, &n_shown);
	if (n_shown != s->rows->len)
		fail (s, "the rows are not the shown keys");
	for (guint i = 0; i < n_shown; i++) {
		const Row *row = &g_array_index (s->rows, Row, i);

		if (row->key != shown[i])
			fail (s, "the rows are not the shown keys");
		/* a row slides exactly while its key is leaving: no current
		 * key is shown by a row which is shut or shutting */
		if (row->sliding != gs_section_keys_is_leaving (s->keys, row->key))
			fail (s, "a row slides but its key is not leaving, or the other way round");
	}
}

static void
do_set (Section    *s,
	GPtrArray  *keys)
{
	g_autoptr(GPtrArray) leaving = g_ptr_array_new ();
	GRefString **shown;
	guint n_shown;

	g_string_append (s->log, " set:");
	for (guint i = 0; i < keys->len; i++)
		g_string_append (s->log, g_ptr_array_index (keys, i));

	gs_section_keys_set (s->keys, (GRefString **) keys->pdata, keys->len, leaving);
	for (guint i = 0; i < leaving->len; i++) {
		gint index = row_index (s, g_ptr_array_index (leaving, i));

		if (index < 0)
			fail (s, "a key started leaving without a row");
		if (g_array_index (s->rows, Row, index).sliding)
			fail (s, "a key started leaving twice");
	}
	shown = gs_section_keys_get_shown (s->keys, &n_shown);
	show (s, shown, n_shown);
	for (guint i = 0; i < leaving->len; i++)
		g_array_index (s->rows, Row, row_index (s, g_ptr_array_index (leaving, i))).sliding = TRUE;
	settle (s);
	check (s);
}

/* The row of @key is shut, or a stale signal names a key whose row is not
 * sliding: that must change nothing */
static void
do_gone (Section    *s,
	 GRefString *key)
{
	g_autoptr(GPtrArray) without = g_ptr_array_new ();
	gint index = row_index (s, key);
	gboolean sliding = index >= 0 && g_array_index (s->rows, Row, index).sliding;
	guint old_id = (index >= 0) ? g_array_index (s->rows, Row, index).id : 0;
	gboolean back;
	GRefString **shown;
	guint n_shown;

	g_string_append_printf (s->log, " gone:%s", (const gchar *) key);

	back = gs_section_keys_row_gone (s->keys, key, without);
	if (!sliding) {
		if (back || without->len > 0 || gs_section_keys_is_leaving (s->keys, key))
			fail (s, "a key whose row does not slide was taken as gone");
		check (s);
		return;
	}

	if (back)
		show (s, (GRefString **) without->pdata, without->len);
	shown = gs_section_keys_get_shown (s->keys, &n_shown);
	show (s, shown, n_shown);
	settle (s);
	check (s);

	/* the shut row is gone; a key which came back has a new row */
	index = row_index (s, key);
	if (back && (index < 0 || g_array_index (s->rows, Row, index).id == old_id))
		fail (s, "a key which came back has no new row");
	if (!back && index >= 0)
		fail (s, "a key which left is still shown after its row shut");
}

/* Once nothing changes any more, every sliding row shuts in turn, and then
 * the shown keys are the current keys */
static void
drain (Section *s)
{
	GRefString **current;
	GRefString **shown;
	guint n_current, n_shown;

	for (;;) {
		GRefString *sliding = NULL;

		for (guint i = 0; i < s->rows->len && sliding == NULL; i++) {
			if (g_array_index (s->rows, Row, i).sliding)
				sliding = g_array_index (s->rows, Row, i).key;
		}
		if (sliding == NULL)
			break;
		do_gone (s, sliding);
	}

	current = gs_section_keys_get_current (s->keys, &n_current);
	shown = gs_section_keys_get_shown (s->keys, &n_shown);
	if (!gs_keys_equal (current, n_current, shown, n_shown))
		fail (s, "the shown keys are not the current keys once every row is shut");
}

static GPtrArray *universe;	/* (element-type GRefString) */
static GPtrArray *sets;		/* (element-type GPtrArray): every ordered subset */

/* Every ordered subset of @universe, of every size */
static void
add_ordered_subsets (GPtrArray *prefix,
		     guint      used)
{
	g_ptr_array_add (sets, g_ptr_array_copy (prefix, NULL, NULL));
	for (guint i = 0; i < universe->len; i++) {
		if (used & (1u << i))
			continue;
		g_ptr_array_add (prefix, g_ptr_array_index (universe, i));
		add_ordered_subsets (prefix, used | (1u << i));
		g_ptr_array_remove_index (prefix, prefix->len - 1);
	}
}

static void
setup_universe (const gchar *names)
{
	g_autoptr(GPtrArray) prefix = g_ptr_array_new ();

	universe = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	for (const gchar *c = names; *c != '\0'; c++) {
		gchar name[2] = { *c, '\0' };

		g_ptr_array_add (universe, g_ref_string_new_intern (name));
	}
	sets = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ptr_array_unref);
	add_ordered_subsets (prefix, 0);
}

static void
teardown_universe (void)
{
	g_clear_pointer (&sets, g_ptr_array_unref);
	g_clear_pointer (&universe, g_ptr_array_unref);
}

/* event @e: a set of one of @sets, or else the row of one key is gone */
static void
do_event (Section *s,
	  guint    e)
{
	if (e < sets->len)
		do_set (s, g_ptr_array_index (sets, e));
	else
		do_gone (s, g_ptr_array_index (universe, e - sets->len));
}

/* Every sequence of @depth events over three keys, from an empty section */
static void
test_exhaustive (void)
{
	const guint depth = g_test_slow () ? 5 : 4;
	guint n_events;
	guint64 n_sequences = 1;
	g_autofree guint *seq = g_new0 (guint, depth);

	setup_universe ("abc");
	n_events = sets->len + universe->len;
	for (guint i = 0; i < depth; i++)
		n_sequences *= n_events;

	for (guint64 n = 0; n < n_sequences; n++) {
		Section s;
		guint64 rest = n;

		for (guint i = 0; i < depth; i++) {
			seq[i] = rest % n_events;
			rest /= n_events;
		}
		section_init (&s);
		for (guint i = 0; i < depth; i++)
			do_event (&s, seq[i]);
		drain (&s);
		section_clear (&s);
	}
	g_test_message ("%" G_GUINT64_FORMAT " sequences of %u events", n_sequences, depth);
	teardown_universe ();
}

/* Long random sequences over more keys, with the sets biased towards small
 * changes as real refreshes make, and the rows shutting in random order */
static void
test_random (void)
{
	setup_universe ("abcdef");

	for (guint run = 0; run < 300; run++) {
		Section s;

		section_init (&s);
		for (guint i = 0; i < 300; i++) {
			if (g_test_rand_bit ())
				do_event (&s, (guint) g_test_rand_int_range (0, (gint32) sets->len));
			else
				do_gone (&s, g_ptr_array_index (universe, g_test_rand_int_range (0, (gint32) universe->len)));
		}
		drain (&s);
		section_clear (&s);
	}
	teardown_universe ();
}

/* The case seen on a real system: an update leaves and comes back while
 * its row slides shut, and refreshes go on. It is shown once, by its
 * sliding row, and gets a new row when that one is shut. */
static void
test_leave_and_come_back (void)
{
	Section s;
	g_autoptr(GPtrArray) a = NULL;
	g_autoptr(GPtrArray) none = g_ptr_array_new ();
	GRefString **shown;
	guint n_shown;

	setup_universe ("a");
	a = g_ptr_array_copy (sets->pdata[1], NULL, NULL);
	section_init (&s);

	do_set (&s, a);
	do_set (&s, none);
	do_set (&s, a);
	for (guint i = 0; i < 5; i++)
		do_set (&s, a);
	shown = gs_section_keys_get_shown (s.keys, &n_shown);
	g_assert_cmpuint (n_shown, ==, 1);
	g_assert_true (gs_section_keys_is_leaving (s.keys, shown[0]));

	do_gone (&s, shown[0]);
	shown = gs_section_keys_get_shown (s.keys, &n_shown);
	g_assert_cmpuint (n_shown, ==, 1);
	g_assert_false (gs_section_keys_is_leaving (s.keys, shown[0]));
	g_assert_false (g_array_index (s.rows, Row, 0).sliding);

	section_clear (&s);
	teardown_universe ();
}

int
main (int    argc,
      char **argv)
{
	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/section-keys/leave-and-come-back", test_leave_and_come_back);
	g_test_add_func ("/section-keys/exhaustive", test_exhaustive);
	g_test_add_func ("/section-keys/random", test_random);

	return g_test_run ();
}
