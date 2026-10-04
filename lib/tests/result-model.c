/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <gio/gio.h>

#include "gs-result-model.h"

typedef struct {
	guint		 n_calls;
	GPtrArray	*asked;		/* (element-type GRefString) (not owned), keys asked for */
} Provider;

typedef struct {
	guint	position;
	guint	removed;
	guint	added;
	guint	n_items;	/* the model's length when the signal was emitted */
} Change;

static GQuark
key_quark (void)
{
	return g_quark_from_static_string ("gs-result-model-test-key");
}

static GObject *
make_item (GRefString *key,
	   gpointer    user_data)
{
	Provider *provider = user_data;
	GObject *item = g_object_new (G_TYPE_OBJECT, NULL);

	provider->n_calls++;
	g_ptr_array_add (provider->asked, key);
	g_object_set_qdata_full (item, key_quark (), g_ref_string_acquire (key),
				 (GDestroyNotify) g_ref_string_release);
	return item;
}

static void
items_changed_cb (GListModel *model,
		  guint       position,
		  guint       removed,
		  guint       added,
		  gpointer    user_data)
{
	GArray *changes = user_data;
	Change change = { position, removed, added, g_list_model_get_n_items (model) };

	g_array_append_val (changes, change);
}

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

static void
set_keys (GsResultModel *model,
	  const gchar   *spelling)
{
	g_autoptr(GPtrArray) keys = keys_from_string (spelling);

	gs_result_model_set_keys (model, (GRefString **) keys->pdata, keys->len);
}

static void
assert_keys (GsResultModel *model,
	     const gchar   *spelling)
{
	g_autoptr(GString) got = g_string_new (NULL);
	guint n = g_list_model_get_n_items (G_LIST_MODEL (model));

	for (guint i = 0; i < n; i++)
		g_string_append (got, gs_result_model_get_key (model, i));
	g_assert_null (gs_result_model_get_key (model, n));
	g_assert_cmpstr (got->str, ==, spelling);
}

/* Asserts the changes since the last call, and that the model already had
 * the length each of them implies when it was emitted, starting from
 * @n_before items. */
static void
assert_changes (GArray      *changes,
		guint        n_before,
		const gchar *expected)
{
	g_autoptr(GString) got = g_string_new (NULL);
	guint n = n_before;

	for (guint i = 0; i < changes->len; i++) {
		const Change *c = &g_array_index (changes, Change, i);

		g_assert_cmpuint (c->position + c->removed, <=, n);
		n = n - c->removed + c->added;
		g_assert_cmpuint (c->n_items, ==, n);
		g_string_append_printf (got, "%s%u:%u:%u", i > 0 ? " " : "",
					c->position, c->removed, c->added);
	}
	g_assert_cmpstr (got->str, ==, expected);
	g_array_set_size (changes, 0);
}

static void
test_model_items_changed (void)
{
	Provider provider = { 0, NULL };
	g_autoptr(GPtrArray) asked = g_ptr_array_new ();
	g_autoptr(GsResultModel) model = NULL;
	g_autoptr(GArray) changes = g_array_new (FALSE, FALSE, sizeof (Change));

	provider.asked = asked;
	model = gs_result_model_new (G_TYPE_OBJECT, make_item, &provider, NULL);
	g_signal_connect (model, "items-changed", G_CALLBACK (items_changed_cb), changes);

	g_assert_true (g_list_model_get_item_type (G_LIST_MODEL (model)) == G_TYPE_OBJECT);
	g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (model)), ==, 0);

	set_keys (model, "");
	assert_changes (changes, 0, "");

	set_keys (model, "abcdefgh");
	assert_changes (changes, 0, "0:0:8");
	assert_keys (model, "abcdefgh");

	set_keys (model, "abcdefgh");
	assert_changes (changes, 8, "");

	/* one replacement, one removal, one move to the end */
	set_keys (model, "abxdfghe");
	assert_changes (changes, 8, "2:1:1 4:1:0 7:0:1");
	assert_keys (model, "abxdfghe");

	/* a new result that shares nothing */
	set_keys (model, "uvw");
	assert_changes (changes, 8, "0:8:3");
	assert_keys (model, "uvw");

	set_keys (model, "");
	assert_changes (changes, 3, "0:3:0");
	assert_keys (model, "");

	/* changing the keys made no items */
	g_assert_cmpuint (provider.n_calls, ==, 0);
}

static void
test_model_get_item (void)
{
	Provider provider = { 0, NULL };
	g_autoptr(GPtrArray) asked = g_ptr_array_new ();
	g_autoptr(GsResultModel) model = NULL;
	g_autoptr(GObject) item = NULL;
	g_autoptr(GObject) past_end = NULL;

	provider.asked = asked;
	model = gs_result_model_new (G_TYPE_OBJECT, make_item, &provider, NULL);
	set_keys (model, "abcdef");
	g_assert_cmpuint (provider.n_calls, ==, 0);

	item = g_list_model_get_item (G_LIST_MODEL (model), 3);
	g_assert_nonnull (item);
	g_assert_cmpstr (g_object_get_qdata (item, key_quark ()), ==, "d");
	g_assert_cmpuint (provider.n_calls, ==, 1);
	g_assert_true (g_ptr_array_index (asked, 0) == gs_result_model_get_key (model, 3));

	past_end = g_list_model_get_item (G_LIST_MODEL (model), 6);
	g_assert_null (past_end);
	g_assert_cmpuint (provider.n_calls, ==, 1);
}

static void
count_free (gpointer user_data)
{
	guint *n_freed = user_data;

	(*n_freed)++;
}

static GObject *
unused_item (GRefString *key,
	     gpointer    user_data)
{
	g_assert_not_reached ();
	return NULL;
}

static void
test_model_destroy_notify (void)
{
	guint n_freed = 0;
	GsResultModel *model = gs_result_model_new (G_TYPE_OBJECT, unused_item, &n_freed, count_free);

	set_keys (model, "ab");
	g_assert_cmpuint (n_freed, ==, 0);
	g_object_unref (model);
	g_assert_cmpuint (n_freed, ==, 1);
}

/* A key given twice is shown once, at its first place, and reported:
 * the model never makes two rows of one key */
static void
test_model_duplicate_keys (void)
{
	Provider provider = { 0, NULL };
	g_autoptr(GPtrArray) asked = g_ptr_array_new ();
	g_autoptr(GsResultModel) model = NULL;

	provider.asked = asked;
	model = gs_result_model_new (G_TYPE_OBJECT, make_item, &provider, NULL);

	set_keys (model, "abc");
	g_test_expect_message ("Gs", G_LOG_LEVEL_CRITICAL, "*key b given twice*");
	set_keys (model, "abcbab");
	g_test_assert_expected_messages ();
	assert_keys (model, "abc");

	g_test_expect_message ("Gs", G_LOG_LEVEL_CRITICAL, "*key a given twice*");
	set_keys (model, "daa");
	g_test_assert_expected_messages ();
	assert_keys (model, "da");
}

int
main (int argc, char **argv)
{
	g_test_init (&argc, &argv, NULL);

	g_test_add_func ("/gnome-software/lib/result-model/items-changed", test_model_items_changed);
	g_test_add_func ("/gnome-software/lib/result-model/get-item", test_model_get_item);
	g_test_add_func ("/gnome-software/lib/result-model/destroy-notify", test_model_destroy_notify);
	g_test_add_func ("/gnome-software/lib/result-model/duplicate-keys", test_model_duplicate_keys);

	return g_test_run ();
}
