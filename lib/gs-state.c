/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include "gs-state.h"

struct _GsState {
	GHashTable	*records;	/* (owned) GRefString key → (owned) GsAppRecord */
	GHashTable	*results;	/* (owned) utf8 query → (owned) GsResultSet */
	GArray		*sources;	/* (owned) (element-type GsGens), indexed by GsSourceId */
	guint64		 version;	/* increases with every commit */
};

struct _GsPatch {
	GHashTable	*records;	/* (owned) GRefString key → (owned) GsAppRecord */
	GHashTable	*results;	/* (owned) utf8 query → (owned) GsResultSet */
	GHashTable	*gens;		/* (owned) GsSourceId → (owned) GsGens */
	GPtrArray	*commands;	/* (owned) (element-type GsCommand) */
};

/* ------------------------------------------------------------------------ */
/* result sets and commands */

GsResultSet *
gs_result_set_ref (GsResultSet *result)
{
	g_atomic_ref_count_inc (&result->ref_count);
	return result;
}

void
gs_result_set_unref (GsResultSet *result)
{
	if (!g_atomic_ref_count_dec (&result->ref_count))
		return;
	g_free (result->query);
	g_ptr_array_unref (result->keys);
	g_free (result);
}

static void
command_free (GsCommand *command)
{
	g_ref_string_release (command->key);
	g_free (command);
}

/* ------------------------------------------------------------------------ */
/* the state */

GsState *
gs_state_new (void)
{
	GsState *state = g_new0 (GsState, 1);

	state->records = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						(GDestroyNotify) g_ref_string_release,
						(GDestroyNotify) gs_app_record_unref);
	state->results = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
						(GDestroyNotify) gs_result_set_unref);
	state->sources = g_array_new (FALSE, TRUE, sizeof (GsGens));
	return state;
}

void
gs_state_free (GsState *state)
{
	g_hash_table_unref (state->records);
	g_hash_table_unref (state->results);
	g_array_unref (state->sources);
	g_free (state);
}

const GsAppRecord *
gs_state_lookup_record (const GsState *state,
			GRefString    *key)
{
	return g_hash_table_lookup (state->records, key);
}

const GsResultSet *
gs_state_lookup_result (const GsState *state,
			const gchar   *query)
{
	return g_hash_table_lookup (state->results, query);
}

void
gs_state_get_gens (const GsState *state,
		   GsSourceId     source,
		   GsGens        *out_gens)
{
	if (source >= state->sources->len) {
		out_gens->meta = 0;
		out_gens->install = 0;
		return;
	}
	*out_gens = g_array_index (state->sources, GsGens, source);
}

/**
 * gs_state_dup_gens:
 * @state: the state
 *
 * Returns: (transfer full) (element-type GsGens): a copy of every source's
 *   generations, indexed by #GsSourceId; read it with gs_gens_array_get()
 */
GArray *
gs_state_dup_gens (const GsState *state)
{
	return g_array_copy (state->sources);
}

/**
 * gs_gens_array_get:
 * @gens_array: (element-type GsGens): generations indexed by #GsSourceId
 * @source: a source
 * @out_gens: (out caller-allocates): the source's generations
 *
 * Gets a source's generations from @gens_array; a source it does not
 * have is at generation 0.
 */
void
gs_gens_array_get (GArray     *gens_array,
		   GsSourceId  source,
		   GsGens     *out_gens)
{
	if (gens_array == NULL || source >= gens_array->len) {
		out_gens->meta = 0;
		out_gens->install = 0;
		return;
	}
	*out_gens = g_array_index (gens_array, GsGens, source);
}

guint64
gs_state_get_version (const GsState *state)
{
	return state->version;
}

guint
gs_state_get_n_records (const GsState *state)
{
	return g_hash_table_size (state->records);
}

void
gs_state_foreach_record (const GsState *state,
			 GHFunc         func,
			 gpointer       user_data)
{
	g_hash_table_foreach (state->records, func, user_data);
}

/**
 * gs_state_apply:
 * @state: the state
 * @patch: a patch gs_reduce() wrote
 *
 * Commits @patch to @state. The patch is emptied; its commands stay in it.
 *
 * Returns: (transfer full): what changed
 */
GsChangeset *
gs_state_apply (GsState *state,
		GsPatch *patch)
{
	GsChangeset *changes = g_new0 (GsChangeset, 1);
	GHashTableIter iter;
	gpointer k, v;

	changes->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	changes->queries = g_ptr_array_new_with_free_func (g_free);
	changes->sources = g_array_new (FALSE, FALSE, sizeof (GsSourceId));

	g_hash_table_iter_init (&iter, patch->records);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		g_hash_table_replace (state->records, g_ref_string_acquire (k), gs_app_record_ref (v));
		g_ptr_array_add (changes->keys, g_ref_string_acquire (k));
	}
	g_hash_table_remove_all (patch->records);

	g_hash_table_iter_init (&iter, patch->results);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		g_hash_table_replace (state->results, g_strdup (k), gs_result_set_ref (v));
		g_ptr_array_add (changes->queries, g_strdup (k));
	}
	g_hash_table_remove_all (patch->results);

	g_hash_table_iter_init (&iter, patch->gens);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		GsSourceId source = GPOINTER_TO_UINT (k);

		if (source >= state->sources->len)
			g_array_set_size (state->sources, source + 1);
		g_array_index (state->sources, GsGens, source) = *(GsGens *) v;
		g_array_append_val (changes->sources, source);
	}
	g_hash_table_remove_all (patch->gens);

	state->version++;
	return changes;
}

void
gs_changeset_free (GsChangeset *changes)
{
	g_ptr_array_unref (changes->keys);
	g_ptr_array_unref (changes->queries);
	g_array_unref (changes->sources);
	g_free (changes);
}

/* ------------------------------------------------------------------------ */
/* the patch */

GsPatch *
gs_patch_new (void)
{
	GsPatch *patch = g_new0 (GsPatch, 1);

	patch->records = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						(GDestroyNotify) g_ref_string_release,
						(GDestroyNotify) gs_app_record_unref);
	patch->results = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
						(GDestroyNotify) gs_result_set_unref);
	patch->gens = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
	patch->commands = g_ptr_array_new_with_free_func ((GDestroyNotify) command_free);
	return patch;
}

void
gs_patch_free (GsPatch *patch)
{
	g_hash_table_unref (patch->records);
	g_hash_table_unref (patch->results);
	g_hash_table_unref (patch->gens);
	g_ptr_array_unref (patch->commands);
	g_free (patch);
}

gboolean
gs_patch_is_empty (const GsPatch *patch)
{
	return g_hash_table_size (patch->records) == 0 &&
	       g_hash_table_size (patch->results) == 0 &&
	       g_hash_table_size (patch->gens) == 0 &&
	       patch->commands->len == 0;
}

const GsAppRecord *
gs_patch_lookup_record (const GsPatch *patch,
			const GsState *state,
			GRefString    *key)
{
	const GsAppRecord *record = g_hash_table_lookup (patch->records, key);

	return (record != NULL) ? record : gs_state_lookup_record (state, key);
}

static const GsResultSet *
patch_lookup_result (const GsPatch *patch,
		     const GsState *state,
		     const gchar   *query)
{
	const GsResultSet *result = g_hash_table_lookup (patch->results, query);

	return (result != NULL) ? result : gs_state_lookup_result (state, query);
}

void
gs_patch_get_gens (const GsPatch *patch,
		   const GsState *state,
		   GsSourceId     source,
		   GsGens        *out_gens)
{
	const GsGens *gens = g_hash_table_lookup (patch->gens, GUINT_TO_POINTER (source));

	if (gens != NULL)
		*out_gens = *gens;
	else
		gs_state_get_gens (state, source, out_gens);
}

GPtrArray *
gs_patch_get_commands (const GsPatch *patch)
{
	return patch->commands;
}

static void
patch_set_record (GsPatch     *patch,
		  GsAppRecord *record)
{
	g_hash_table_replace (patch->records, g_ref_string_acquire (record->key), record);
}

static void
patch_add_lookup (GsPatch    *patch,
		  GsSourceId  source,
		  GRefString *key)
{
	GsCommand *command = g_new0 (GsCommand, 1);

	command->type = GS_COMMAND_LOOKUP_STATE;
	command->source = source;
	command->key = g_ref_string_acquire (key);
	g_ptr_array_add (patch->commands, command);
}

/* ------------------------------------------------------------------------ */
/* the reducer */

static void
reduce_facts (const GsState *state,
	      const GsMsg   *msg,
	      GsPatch       *patch)
{
	GsGens current;

	gs_patch_get_gens (patch, state, msg->source, &current);

	for (guint i = 0; i < msg->facts.facts->len; i++) {
		const GsAppFacts *facts = g_ptr_array_index (msg->facts.facts, i);
		const GsAppRecord *old = gs_patch_lookup_record (patch, state, facts->key);
		g_autoptr(GsAppRecord) merged = gs_app_record_merge (old, facts, &current);

		if (merged == old)
			continue;
		patch_set_record (patch, g_steal_pointer (&merged));
	}
}

static GHashTable *
key_set (GPtrArray *keys)
{
	GHashTable *set = g_hash_table_new (g_direct_hash, g_direct_equal);

	for (guint i = 0; i < keys->len; i++)
		g_hash_table_add (set, g_ptr_array_index (keys, i));
	return set;
}

/* A key which enters or leaves an installed result at a newer generation
 * gets a state lookup (ARCHITECTURE.md, 5.3): the list carries the state a
 * plugin left on its object, which may be stale. */
static void
add_lookups_for_moved_keys (GsPatch           *patch,
			    const GsResultSet *old,
			    const GsMsg       *msg)
{
	GPtrArray *keys = msg->result.keys;
	g_autoptr(GHashTable) old_set = key_set (old->keys);
	g_autoptr(GHashTable) new_set = key_set (keys);

	for (guint i = 0; i < keys->len; i++) {
		GRefString *key = g_ptr_array_index (keys, i);

		if (!g_hash_table_contains (old_set, key))
			patch_add_lookup (patch, msg->source, key);
	}
	for (guint i = 0; i < old->keys->len; i++) {
		GRefString *key = g_ptr_array_index (old->keys, i);

		if (!g_hash_table_contains (new_set, key))
			patch_add_lookup (patch, msg->source, key);
	}
}

static void
reduce_result (const GsState *state,
	       const GsMsg   *msg,
	       GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_result (patch, state, msg->result.query);
	GsResultSet *result;

	/* a result read before the one there is not newer */
	if (old != NULL &&
	    (msg->gens.meta < old->gens.meta || msg->gens.install < old->gens.install))
		return;

	if (old != NULL && msg->result.installed && msg->gens.install > old->gens.install)
		add_lookups_for_moved_keys (patch, old, msg);

	result = g_new0 (GsResultSet, 1);
	g_atomic_ref_count_init (&result->ref_count);
	result->query = g_strdup (msg->result.query);
	result->source = msg->source;
	result->gens = msg->gens;
	result->installed = msg->result.installed;
	result->keys = g_ptr_array_ref (msg->result.keys);
	g_hash_table_replace (patch->results, g_strdup (result->query), result);
}

static void
reduce_source_changed (const GsState *state,
		       const GsMsg   *msg,
		       GsPatch       *patch)
{
	GsGens *gens = g_new0 (GsGens, 1);

	gs_patch_get_gens (patch, state, msg->source, gens);
	if (msg->source_changed.what & GS_SOURCE_CHANGED_META)
		gens->meta++;
	if (msg->source_changed.what & GS_SOURCE_CHANGED_INSTALL)
		gens->install++;
	g_hash_table_replace (patch->gens, GUINT_TO_POINTER (msg->source), gens);
}

/**
 * gs_reduce:
 * @state: the state
 * @msg: a message
 * @patch: the patch of the batch @msg is part of
 *
 * Reduces @msg into @patch. Pure: reads @state, @msg and @patch, writes
 * @patch; no I/O, no plugin, no signals.
 */
void
gs_reduce (const GsState *state,
	   const GsMsg   *msg,
	   GsPatch       *patch)
{
	g_return_if_fail (state != NULL);
	g_return_if_fail (msg != NULL);
	g_return_if_fail (patch != NULL);

	switch (msg->type) {
	case GS_MSG_FACTS:
		reduce_facts (state, msg, patch);
		break;
	case GS_MSG_RESULT:
		reduce_result (state, msg, patch);
		break;
	case GS_MSG_SOURCE_CHANGED:
		reduce_source_changed (state, msg, patch);
		break;
	default:
		g_assert_not_reached ();
	}
}
