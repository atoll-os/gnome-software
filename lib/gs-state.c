/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"

#include <string.h>

#include "gs-state.h"

struct _GsState {
	GHashTable	*records;	/* (owned) GRefString key → (owned) GsAppRecord */
	GHashTable	*results;	/* (owned) utf8 query → (owned) GsResultSet */
	GArray		*sources;	/* (owned) (element-type GsGens), indexed by GsSourceId */
	GHashTable	*jobs;		/* (owned) guint64 id → (owned) GsJobRecord */
	GHashTable	*requests;	/* (owned) GsRequestId → (owned) GsRequest, keyed by
					 * the request's own id */
	GHashTable	*tails;		/* (owned) guint64 id → source + 1, of the operation jobs
					 * whose tail runs (reduce_job_finished()) */
	GHashTable	*loads;		/* (owned) utf8 key → (owned) GsLoad */
	GHashTable	*forwards;	/* (owned) GRefString key → (owned) GRefString, the key
					 * the object of a key moved to (reduce_key_moved()) */
	guint64		 next_job_id;
	guint64		 next_use;	/* the next GsResultSet.last_used */
	guint64		 next_need_serial;	/* the next GsNeedRefine.serial */
	gboolean	 online;
	gboolean	 metered;
	guint64		 version;	/* increases with every commit */
};

struct _GsPatch {
	GHashTable	*records;	/* (owned) GRefString key → (owned) GsAppRecord */
	GHashTable	*results;	/* (owned) utf8 query → (owned) GsResultSet, or result_removed */
	GHashTable	*gens;		/* (owned) GsSourceId → (owned) GsGens */
	GHashTable	*jobs;		/* (owned) guint64 id → (owned) GsJobRecord, or job_removed */
	GHashTable	*requests;	/* (owned) GsRequestId → (owned) GsRequest, or
					 * &request_removed */
	GHashTable	*asked;		/* (owned) GsRequestId → (unowned) GsCommand, what the
					 * batch asks for a request, until it is committed:
					 * a second ask merges into it (patch_find_asked()) */
	GHashTable	*tails;		/* (owned) guint64 id → source + 1, or NULL to remove it */
	GHashTable	*loads;		/* (owned) utf8 key → (owned) GsLoad, or load_removed */
	GHashTable	*forwards;	/* (owned) GRefString key → (owned) GRefString, or
					 * &forward_removed */
	guint64		 next_job_id;	/* 0 if unchanged */
	guint64		 next_use;	/* 0 if unchanged */
	guint64		 next_need_serial;	/* 0 if unchanged */
	gint		 online;	/* -1 if unchanged */
	gint		 metered;	/* -1 if unchanged */
	GPtrArray	*commands;	/* (owned) (element-type GsCommand) */
};

/* The value of a job the patch removes. */
static GsJobRecord job_removed;

/* The value of a result set the patch removes. */
static GsResultSet result_removed;

/* The value of a watched load the patch removes. */
static GsLoad load_removed;

/* The value of a forward the patch removes. */
static gchar forward_removed;

/* The value of a request the patch removes. */
static GsRequest request_removed;

static void
forward_value_free (gpointer value)
{
	if (value != &forward_removed)
		g_ref_string_release (value);
}

static gpointer
job_id_key (guint64 id)
{
	return g_memdup2 (&id, sizeof (id));
}

/* ------------------------------------------------------------------------ */
/* requests (ARCHITECTURE.md, 6.7) */

static guint
request_id_hash (gconstpointer key)
{
	const GsRequestId *id = key;

	return g_str_hash (id->key) + id->kind;
}

static gboolean
request_id_equal (gconstpointer a,
		  gconstpointer b)
{
	const GsRequestId *ia = a, *ib = b;

	return ia->kind == ib->kind && (ia->key == ib->key || g_str_equal (ia->key, ib->key));
}

static GsRequestId *
request_id_new (const GsRequestId *id)
{
	GsRequestId *copy = g_new (GsRequestId, 1);

	copy->kind = id->kind;
	copy->key = g_ref_string_acquire (id->key);
	return copy;
}

static void
request_id_free (gpointer data)
{
	GsRequestId *id = data;

	g_ref_string_release (id->key);
	g_free (id);
}

static void
request_id_clear (gpointer data)
{
	g_ref_string_release (((GsRequestId *) data)->key);
}

static GsRequest *
request_new (GsRequestKind  kind,
	     GRefString    *key)
{
	GsRequest *request = g_new0 (GsRequest, 1);

	g_atomic_ref_count_init (&request->ref_count);
	request->kind = kind;
	request->key = g_ref_string_acquire (key);
	switch (kind) {
	case GS_REQUEST_NEED:
		request->running = g_array_new (FALSE, FALSE, sizeof (GsNeedRefine));
		request->watches = g_array_new (FALSE, FALSE, sizeof (GsNeedWatch));
		break;
	default:
		g_assert_not_reached ();
	}
	return request;
}

/* An unpublished copy of @old, for the reducer to change */
static GsRequest *
request_copy (const GsRequest *old)
{
	GsRequest *request = g_memdup2 (old, sizeof (GsRequest));

	g_atomic_ref_count_init (&request->ref_count);
	g_ref_string_acquire (request->key);
	switch (old->kind) {
	case GS_REQUEST_NEED:
		request->running = g_array_copy (old->running);
		request->watches = g_array_copy (old->watches);
		break;
	default:
		g_assert_not_reached ();
	}
	return request;
}

GsRequest *
gs_request_ref (GsRequest *request)
{
	g_atomic_ref_count_inc (&request->ref_count);
	return request;
}

void
gs_request_unref (GsRequest *request)
{
	if (!g_atomic_ref_count_dec (&request->ref_count))
		return;
	g_ref_string_release (request->key);
	switch (request->kind) {
	case GS_REQUEST_NEED:
		g_array_unref (request->running);
		g_array_unref (request->watches);
		break;
	default:
		g_assert_not_reached ();
	}
	g_free (request);
}

static void
request_value_free (gpointer value)
{
	if (value != &request_removed)
		gs_request_unref (value);
}

/* How many views watch @request, at any priority */
static guint
request_get_n_watchers (const GsRequest *request)
{
	guint n = 0;

	for (guint i = 0; i < GS_QUERY_PRIORITY_LAST; i++)
		n += request->n_watchers[i];
	return n;
}

/* Whether something asked for for @request has not ended */
static gboolean
request_is_busy (const GsRequest *request)
{
	switch (request->kind) {
	case GS_REQUEST_NEED:
		return request->running->len > 0;
	default:
		g_assert_not_reached ();
	}
}

/* Whether the state may drop @request: no view watches it, nothing runs
 * for it, and its kind keeps nothing of it: a need entry keeps a failure,
 * and fields read which are not stale */
static gboolean
request_is_prunable (const GsRequest *request)
{
	if (request_get_n_watchers (request) > 0 || request_is_busy (request))
		return FALSE;
	switch (request->kind) {
	case GS_REQUEST_NEED:
		return request->failed_fields == 0 && (request->stale || request->answered == 0);
	default:
		g_assert_not_reached ();
	}
}

/* How many prunable requests of @kind the state keeps, the least recently
 * used dropped first */
static guint
request_kind_keeps (GsRequestKind kind)
{
	return 0;
}

/**
 * gs_need_entry_get_status:
 * @entry: (nullable): what the needs know of a key
 * @flags: the fields a view needs
 *
 * What a view shows of @flags (ARCHITECTURE.md, 6.6). Pure.
 *
 * Returns: the status of @flags
 */
GsNeedStatus
gs_need_entry_get_status (const GsNeedEntry          *entry,
			  GsPluginRefineRequireFlags  flags)
{
	GsPluginRefineRequireFlags missing;
	GsPluginRefineRequireFlags pending = 0;

	if (entry == NULL)
		return GS_NEED_STATUS_NEVER;

	missing = flags & ~(entry->stale ? 0 : entry->answered);
	if (missing == 0)
		return GS_NEED_STATUS_READY;

	for (guint i = 0; i < entry->running->len; i++)
		pending |= g_array_index (entry->running, GsNeedRefine, i).flags;
	if ((missing & ~pending) == 0)
		return ((entry->ever & flags) == flags) ? GS_NEED_STATUS_REFRESHING : GS_NEED_STATUS_LOADING;

	/* read before it went stale, and not asked for since */
	if ((entry->ever & flags) == flags)
		return GS_NEED_STATUS_READY;
	if (entry->failed_fields & missing)
		return GS_NEED_STATUS_FAILED;
	return GS_NEED_STATUS_NEVER;
}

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
	g_clear_pointer (&result->alternates, g_hash_table_unref);
	g_clear_pointer (&result->candidates, g_ptr_array_unref);
	g_free (result);
}

/* The names of the parts of a query's key (gs_app_query_dup_key()) which
 * select apps by what the catalogues say, not by what is installed. */
static const gchar * const meta_only_parts[] = {
	"keywords", "category", "is-featured", "is-curated", "released-since",
	"deployment-featured", "developers", "is-langpack-for-locale",
	"developer-verified-type", "max-results", "sort", "dedupe", NULL
};

/* Whether the part @name=@value of a query's key selects apps by the
 * catalogues alone */
static gboolean
query_part_is_meta_only (const gchar *name,
			 const gchar *value)
{
	g_auto(GStrv) kinds = NULL;

	if (g_strv_contains (meta_only_parts, name))
		return TRUE;
	if (!g_str_equal (name, "component-kinds"))
		return FALSE;
	/* the sources are listed by what is installed */
	kinds = g_strsplit (value, ",", -1);
	return !g_strv_contains ((const gchar * const *) kinds,
				 as_component_kind_to_string (AS_COMPONENT_KIND_REPOSITORY));
}

/**
 * gs_query_get_deps:
 * @query: the key of a query (gs_app_query_dup_key())
 *
 * Gets the generations the result of @query can change with (ARCHITECTURE.md,
 * 9.1). Every result depends on the metadata. It depends on the install
 * state too if a part of its key selects by it: the live results, the
 * installed, updatable or recently updated apps, the sources, the free
 * apps, which keep installed non-free ones, the alternates and providers
 * of something, which plugins may list from the installation, and any
 * filter function, which may read anything; so does a key with a part
 * this does not know. Which of a group of duplicates the dedupe flags
 * prefer, the installed one, is no such part: the reducer chooses it from
 * the records (#GsResultSet:alternates). Pure.
 *
 * Returns: the generations the result of @query depends on
 */
GsSourceChanged
gs_query_get_deps (const gchar *query)
{
	g_auto(GStrv) parts = NULL;

	g_return_val_if_fail (query != NULL, GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL);

	if (g_str_equal (query, GS_QUERY_INSTALLED) || g_str_equal (query, GS_QUERY_FOR_UPDATE) ||
	    *query == '\0')
		return GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL;
	parts = g_strsplit (query, ";", -1);
	for (guint i = 0; parts[i] != NULL; i++) {
		gchar *eq = strchr (parts[i], '=');

		if (eq == NULL)
			return GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL;
		*eq = '\0';
		if (!query_part_is_meta_only (parts[i], eq + 1))
			return GS_SOURCE_CHANGED_META | GS_SOURCE_CHANGED_INSTALL;
	}
	return GS_SOURCE_CHANGED_META;
}

static GsResultSet *
result_set_new (const gchar *query,
		gboolean     installed)
{
	GsResultSet *result = g_new0 (GsResultSet, 1);

	g_atomic_ref_count_init (&result->ref_count);
	result->query = g_strdup (query);
	result->deps = gs_query_get_deps (query);
	result->installed = installed;
	result->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	return result;
}

/* An unpublished copy of @old, sharing its keys, which are never modified */
static GsResultSet *
result_set_copy (const GsResultSet *old)
{
	GsResultSet *result = g_new0 (GsResultSet, 1);

	g_atomic_ref_count_init (&result->ref_count);
	result->query = g_strdup (old->query);
	result->deps = old->deps;
	result->source = old->source;
	result->gens = old->gens;
	result->installed = old->installed;
	result->keys = g_ptr_array_ref (old->keys);
	if (old->alternates != NULL)
		result->alternates = g_hash_table_ref (old->alternates);
	if (old->candidates != NULL)
		result->candidates = g_ptr_array_ref (old->candidates);
	result->truncated = old->truncated;
	result->size_peak = old->size_peak;
	result->loaded = old->loaded;
	result->keys_only = old->keys_only;
	result->failed = old->failed;
	result->n_loading = old->n_loading;
	result->last_used = old->last_used;
	memcpy (result->n_watchers, old->n_watchers, sizeof (result->n_watchers));
	result->requested = old->requested;
	result->requested_priority = old->requested_priority;
	result->rerun = old->rerun;
	return result;
}

static void
result_value_free (gpointer value)
{
	if (value != &result_removed)
		gs_result_set_unref (value);
}

/**
 * gs_result_set_get_status:
 * @result: a result set
 *
 * Returns: what a view of @result shows (ARCHITECTURE.md, 9.5)
 */
GsResultStatus
gs_result_set_get_status (const GsResultSet *result)
{
	if (result->n_loading > 0 || result->requested)
		return result->loaded ? GS_RESULT_STATUS_REFRESHING : GS_RESULT_STATUS_LOADING;
	return result->failed ? GS_RESULT_STATUS_FAILED : GS_RESULT_STATUS_READY;
}

/**
 * gs_result_set_get_n_watchers:
 * @result: a result set
 *
 * Returns: how many views watch @result, at any priority
 */
guint
gs_result_set_get_n_watchers (const GsResultSet *result)
{
	guint n = 0;

	for (guint i = 0; i < GS_QUERY_PRIORITY_LAST; i++)
		n += result->n_watchers[i];
	return n;
}

/**
 * gs_result_set_is_current:
 * @result: a result set
 * @state: the state
 *
 * Returns: whether @result has keys, read at the current install generation
 *   of every source if it depends on it, so that a load now would read the
 *   same apart from the metadata
 */
gboolean
gs_result_set_is_current (const GsResultSet *result,
			  const GsState     *state)
{
	if (!result->loaded)
		return FALSE;
	return !(result->deps & GS_SOURCE_CHANGED_INSTALL) ||
	       result->gens.install >= gs_gens_array_sum_install (state->sources);
}

/**
 * gs_result_set_is_stale:
 * @result: a result set
 * @state: the state
 *
 * Returns: whether @result has no keys, or keys read before the current
 *   generation of a source which it depends on (#GsResultSet:deps), so
 *   that a load now could read other keys
 */
gboolean
gs_result_set_is_stale (const GsResultSet *result,
			const GsState     *state)
{
	if (!result->loaded)
		return TRUE;
	if (result->gens.meta < gs_gens_array_sum_meta (state->sources))
		return TRUE;
	return (result->deps & GS_SOURCE_CHANGED_INSTALL) &&
	       result->gens.install < gs_gens_array_sum_install (state->sources);
}

/**
 * gs_result_set_get_candidates:
 * @result: a result set
 *
 * Returns: (transfer none) (element-type GRefString): every key @result
 *   may list: its keys and the other keys of its alternates
 */
GPtrArray *
gs_result_set_get_candidates (const GsResultSet *result)
{
	return (result->candidates != NULL) ? result->candidates : result->keys;
}

static void
command_free (GsCommand *command)
{
	g_clear_pointer (&command->key, g_ref_string_release);
	g_free (command->query);
	g_free (command->load);
	g_free (command);
}

static GsLoad *
load_new (const gchar *key)
{
	GsLoad *load = g_new0 (GsLoad, 1);

	load->key = g_strdup (key);
	return load;
}

/* An unpublished copy of @old */
static GsLoad *
load_copy (const GsLoad *old)
{
	GsLoad *load = g_memdup2 (old, sizeof (GsLoad));

	load->key = g_strdup (old->key);
	if (old->subject != NULL)
		load->subject = g_ref_string_acquire (old->subject);
	return load;
}

static void
load_free (GsLoad *load)
{
	g_free (load->key);
	g_clear_pointer (&load->subject, g_ref_string_release);
	g_free (load);
}

static void
load_value_free (gpointer value)
{
	if (value != &load_removed)
		load_free (value);
}

/* Whether a load now could read something else than @load's last one did,
 * at the sums of the generations of every source @sums */
static gboolean
load_is_stale_at (const GsLoad *load,
		  const GsGens *sums)
{
	if (!load->loaded || load->loaded_serial < load->serial)
		return TRUE;
	if ((load->deps & GS_SOURCE_CHANGED_META) && load->gens.meta < sums->meta)
		return TRUE;
	return (load->deps & GS_SOURCE_CHANGED_INSTALL) && load->gens.install < sums->install;
}

/**
 * gs_load_is_stale:
 * @load: a view's watched load
 * @state: the state
 *
 * Returns: whether @load never loaded, or a load now could read something
 *   else than its last one did
 */
gboolean
gs_load_is_stale (const GsLoad  *load,
		  const GsState *state)
{
	GsGens sums;

	gs_state_sum_gens (state, &sums);
	return load_is_stale_at (load, &sums);
}

static void
job_value_free (gpointer value)
{
	if (value != &job_removed)
		gs_job_record_unref (value);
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
	state->jobs = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, job_value_free);
	state->requests = g_hash_table_new_full (request_id_hash, request_id_equal, NULL,
						 (GDestroyNotify) gs_request_unref);
	state->tails = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, NULL);
	state->loads = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) load_free);
	state->forwards = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						 (GDestroyNotify) g_ref_string_release,
						 (GDestroyNotify) g_ref_string_release);
	state->next_job_id = 1;
	state->next_use = 1;
	state->next_need_serial = 1;
	state->online = TRUE;
	return state;
}

void
gs_state_free (GsState *state)
{
	g_hash_table_unref (state->records);
	g_hash_table_unref (state->results);
	g_array_unref (state->sources);
	g_hash_table_unref (state->jobs);
	g_hash_table_unref (state->requests);
	g_hash_table_unref (state->tails);
	g_hash_table_unref (state->loads);
	g_hash_table_unref (state->forwards);
	g_free (state);
}

const GsAppRecord *
gs_state_lookup_record (const GsState *state,
			GRefString    *key)
{
	return g_hash_table_lookup (state->records, key);
}

/**
 * gs_state_lookup_forward:
 * @state: a #GsState
 * @key: a key
 *
 * Returns: (transfer none) (nullable): the key the object of @key moved to
 *   (%GS_MSG_KEY_MOVED), or %NULL if it did not
 */
GRefString *
gs_state_lookup_forward (const GsState *state,
			 GRefString    *key)
{
	return g_hash_table_lookup (state->forwards, key);
}

/**
 * gs_state_resolve_key:
 * @state: a #GsState
 * @key: a key
 *
 * Follows the moves of @key's object to the key it has now: through a
 * chain of them, as when an app gains an origin and then a branch.
 *
 * Returns: (transfer none): the last key the object of @key moved to, or
 *   @key if it never moved
 */
GRefString *
gs_state_resolve_key (const GsState *state,
		      GRefString    *key)
{
	/* reduce_key_moved() keeps the forwards free of cycles, so a chain
	 * holds each forward once at most */
	for (guint i = 0; i <= g_hash_table_size (state->forwards); i++) {
		GRefString *to = g_hash_table_lookup (state->forwards, key);

		if (to == NULL)
			return key;
		key = to;
	}
	g_return_val_if_reached (key);
}

const GsResultSet *
gs_state_lookup_result (const GsState *state,
			const gchar   *query)
{
	return g_hash_table_lookup (state->results, query);
}

/**
 * gs_state_lookup_need:
 * @state: the state
 * @key: a key
 *
 * Returns: (nullable): what the needs of views know of @key, or %NULL if
 *   none asked for it, or nothing it knew is worth keeping
 */
const GsNeedEntry *
gs_state_lookup_need (const GsState *state,
		      GRefString    *key)
{
	return gs_state_lookup_request (state, GS_REQUEST_NEED, key);
}

/**
 * gs_state_lookup_request:
 * @state: the state
 * @kind: the kind of request
 * @key: (nullable): its key
 *
 * Returns: (nullable): the request, or %NULL if none asked for it, or the
 *   state dropped it
 */
const GsRequest *
gs_state_lookup_request (const GsState *state,
			 GsRequestKind  kind,
			 const gchar   *key)
{
	GsRequestId id = { kind, (GRefString *) key };

	if (key == NULL)
		return NULL;
	return g_hash_table_lookup (state->requests, &id);
}

/**
 * gs_state_lookup_load:
 * @state: the state
 * @key: a watched load's key
 *
 * Returns: (nullable): the load, or %NULL if no view added it
 */
const GsLoad *
gs_state_lookup_load (const GsState *state,
		      const gchar   *key)
{
	if (key == NULL)
		return NULL;
	return g_hash_table_lookup (state->loads, key);
}

/**
 * gs_state_load_is_running:
 * @state: the state
 * @key: (nullable): a watched load's key
 *
 * Returns: whether a load of @key was asked for, or begun, and did not end
 */
gboolean
gs_state_load_is_running (const GsState *state,
			  const gchar   *key)
{
	const GsLoad *load = gs_state_lookup_load (state, key);

	return load != NULL && load->running;
}

/**
 * gs_result_set_is_foreground:
 * @result: a result set
 *
 * Returns: whether a view shows @result, at %GS_QUERY_PRIORITY_VISIBLE or
 *   above, rather than only prefetching it
 */
gboolean
gs_result_set_is_foreground (const GsResultSet *result)
{
	return result->n_watchers[GS_QUERY_PRIORITY_VISIBLE] > 0 ||
	       result->n_watchers[GS_QUERY_PRIORITY_FOCUS] > 0;
}

/**
 * gs_state_foreground_busy:
 * @state: the state
 *
 * Whether what is on screen still waits for something: a result a view
 * shows (gs_result_set_is_foreground()), or a watched load, waits for its
 * first load. The runner holds the prefetch meanwhile
 * (%GS_QUERY_PRIORITY_BACKGROUND), whose jobs would otherwise take the CPU
 * and the disk from the foreground's, and queue ahead of them in the
 * plugins which run their jobs one at a time. What failed, or
 * loaded before and loads again, shows what it has and does not wait, so
 * nothing holds the prefetch for longer than a first load takes.
 *
 * Returns: whether the foreground loads
 */
gboolean
gs_state_foreground_busy (const GsState *state)
{
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init (&iter, state->loads);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		const GsLoad *load = value;

		if (load->watched && load->running && !load->loaded)
			return TRUE;
	}

	g_hash_table_iter_init (&iter, state->results);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		const GsResultSet *result = value;

		if (gs_result_set_is_foreground (result) &&
		    gs_result_set_get_status (result) == GS_RESULT_STATUS_LOADING)
			return TRUE;
	}
	return FALSE;
}

/**
 * gs_state_get_result_status:
 * @state: the state
 * @query: (nullable): a query's key
 *
 * Returns: what a view of @query's result set shows; a query without
 *   one is still to be loaded
 */
GsResultStatus
gs_state_get_result_status (const GsState *state,
			    const gchar   *query)
{
	const GsResultSet *result = query != NULL ? gs_state_lookup_result (state, query) : NULL;

	if (result == NULL)
		return GS_RESULT_STATUS_LOADING;
	return gs_result_set_get_status (result);
}

/**
 * gs_state_sum_gens:
 * @state: the state
 * @out_sum: (out caller-allocates): the sums
 *
 * Sums the generations of every source, for a view to tell whether
 * anything changed since it last loaded something which spans sources.
 */
void
gs_state_sum_gens (const GsState *state,
		   GsGens        *out_sum)
{
	out_sum->meta = gs_gens_array_sum_meta (state->sources);
	out_sum->install = gs_gens_array_sum_install (state->sources);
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

/**
 * gs_gens_array_sum_install:
 * @gens_array: (element-type GsGens) (nullable): generations indexed by #GsSourceId
 *
 * The install generation of a result which spans sources: the sum of
 * theirs, which increases whenever any of them changes.
 *
 * Returns: the sum of the install generations in @gens_array
 */
guint32
gs_gens_array_sum_install (GArray *gens_array)
{
	guint32 sum = 0;

	for (guint i = 0; gens_array != NULL && i < gens_array->len; i++)
		sum += g_array_index (gens_array, GsGens, i).install;
	return sum;
}

/**
 * gs_gens_array_sum_meta:
 * @gens_array: (element-type GsGens) (nullable): generations indexed by #GsSourceId
 *
 * The metadata generation of a result which spans sources, as
 * gs_gens_array_sum_install() is its install generation.
 *
 * Returns: the sum of the metadata generations in @gens_array
 */
guint32
gs_gens_array_sum_meta (GArray *gens_array)
{
	guint32 sum = 0;

	for (guint i = 0; gens_array != NULL && i < gens_array->len; i++)
		sum += g_array_index (gens_array, GsGens, i).meta;
	return sum;
}

guint
gs_state_get_n_results (const GsState *state)
{
	return g_hash_table_size (state->results);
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

gboolean
gs_state_get_online (const GsState *state)
{
	return state->online;
}

const GsJobRecord *
gs_state_lookup_job (const GsState *state,
		     guint64        job_id)
{
	return g_hash_table_lookup (state->jobs, &job_id);
}

guint
gs_state_get_n_jobs (const GsState *state)
{
	return g_hash_table_size (state->jobs);
}

/**
 * gs_state_foreach_job:
 * @state: the state
 * @func: called with a job ID pointer and its #GsJobRecord
 * @user_data: data for @func
 */
void
gs_state_foreach_job (const GsState *state,
		      GHFunc         func,
		      gpointer       user_data)
{
	g_hash_table_foreach (state->jobs, func, user_data);
}

/* How much the app shows @op of @job, for picking one of several jobs: 0
 * not at all, 1 an operation which is done, as an uninstall whose job still
 * runs (gs_job_record_op_shows()), 2 one which waits, 3 one which runs. An
 * operation still to come beats one which is done: an install queued while
 * the uninstall before it ends shows as pending, not as the uninstall. */
static guint
op_rank (const GsJobRecord *job,
	 const GsOpState   *op)
{
	if (!gs_job_record_op_shows (job, op))
		return 0;
	if (gs_job_record_op_is_done (op))
		return 1;
	if (job->status == GS_JOB_RUNNING || job->status == GS_JOB_CANCELLING)
		return 3;
	return 2;
}

/* The job whose operation on @key an app shows: the one of the highest
 * op_rank(), the first found of equals. */
static const GsJobRecord *
pick_job_for_key (GHashTable       *jobs,
		  const GsPatch    *patch,
		  GRefString       *key,
		  const GsOpState **out_op)
{
	GHashTableIter iter;
	gpointer id, value;
	const GsJobRecord *best = NULL;
	const GsOpState *best_op = NULL;
	guint best_rank = 0;

	g_hash_table_iter_init (&iter, jobs);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		const GsJobRecord *job = value;
		const GsOpState *op;
		guint rank;

		/* a job the patch changed is read from the patch */
		if (patch != NULL && g_hash_table_contains (patch->jobs, id))
			continue;
		if (job == &job_removed)
			continue;
		op = gs_job_record_get_op (job, key);
		rank = op_rank (job, op);
		if (rank > best_rank) {
			best = job;
			best_op = op;
			best_rank = rank;
		}
	}
	if (out_op != NULL)
		*out_op = best_op;
	return best;
}

/**
 * gs_state_lookup_job_for_key:
 * @state: the state
 * @key: a key
 * @out_op: (out) (optional) (nullable): the job's operation on @key
 *
 * Returns: (nullable): the active job an app shows the operation of
 */
const GsJobRecord *
gs_state_lookup_job_for_key (const GsState    *state,
			     GRefString       *key,
			     const GsOpState **out_op)
{
	return pick_job_for_key (state->jobs, NULL, key, out_op);
}

/**
 * gs_state_collect_job_keys:
 * @state: the state
 * @job_kinds: a bit (1 << GsJobKind) per kind of job to collect
 * @out_keys: (element-type GRefString): the keys of a job of one of
 *   @job_kinds are added to this, if it is the job an app shows the
 *   operation of (gs_state_lookup_job_for_key())
 *
 * Collects the keys an "in progress" section shows even when a fresher
 * query no longer names them (ARCHITECTURE.md, 6.5, 9.1): a running
 * install, uninstall or update stays shown until its job ends.
 */
void
gs_state_collect_job_keys (const GsState *state,
			   guint          job_kinds,
			   GHashTable    *out_keys)
{
	GHashTableIter iter;
	gpointer id, value;

	g_hash_table_iter_init (&iter, state->jobs);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		const GsJobRecord *job = value;

		if ((job_kinds & (1u << job->kind)) == 0)
			continue;
		for (guint i = 0; i < job->keys->len; i++) {
			GRefString *k = g_ptr_array_index (job->keys, i);

			if (gs_state_lookup_job_for_key (state, k, NULL) == job)
				g_hash_table_add (out_keys, k);
		}
	}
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
	changes->loads = g_ptr_array_new_with_free_func (g_free);
	changes->requests = g_array_new (FALSE, FALSE, sizeof (GsRequestId));
	g_array_set_clear_func (changes->requests, request_id_clear);
	changes->moved = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);

	g_hash_table_iter_init (&iter, patch->records);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		g_hash_table_replace (state->records, g_ref_string_acquire (k), gs_app_record_ref (v));
		g_ptr_array_add (changes->keys, g_ref_string_acquire (k));
	}
	g_hash_table_remove_all (patch->records);

	g_hash_table_iter_init (&iter, patch->results);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		if (v == &result_removed)
			g_hash_table_remove (state->results, k);
		else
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

	/* the keys of a changed job show a different operation */
	g_hash_table_iter_init (&iter, patch->jobs);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		const GsJobRecord *job = (v != &job_removed) ? v : g_hash_table_lookup (state->jobs, k);

		for (guint i = 0; job != NULL && i < job->keys->len; i++) {
			GRefString *key = g_ptr_array_index (job->keys, i);

			if (!g_ptr_array_find (changes->keys, key, NULL))
				g_ptr_array_add (changes->keys, g_ref_string_acquire (key));
		}
		if (job != NULL && (v == &job_removed || !g_hash_table_contains (state->jobs, k)))
			changes->job_kinds |= 1u << job->kind;
		if (v == &job_removed)
			g_hash_table_remove (state->jobs, k);
		else
			g_hash_table_replace (state->jobs, job_id_key (*(guint64 *) k), gs_job_record_ref (v));
	}
	g_hash_table_remove_all (patch->jobs);

	g_hash_table_iter_init (&iter, patch->requests);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		const GsRequestId *id = k;
		GsRequestId changed = { id->kind, g_ref_string_acquire (id->key) };

		if (v == &request_removed)
			g_hash_table_remove (state->requests, id);
		else
			g_hash_table_replace (state->requests, &((GsRequest *) v)->id, gs_request_ref (v));
		g_array_append_val (changes->requests, changed);
		/* the handle of a key shows the status of its needs */
		if (id->kind == GS_REQUEST_NEED && !g_ptr_array_find (changes->keys, id->key, NULL))
			g_ptr_array_add (changes->keys, g_ref_string_acquire (id->key));
	}
	g_hash_table_remove_all (patch->requests);
	/* what the batch asked for is handed out with this commit's
	 * commands: a later batch asks for its own */
	g_hash_table_remove_all (patch->asked);

	/* a tail changes nothing a view shows */
	g_hash_table_iter_init (&iter, patch->tails);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		if (v == NULL)
			g_hash_table_remove (state->tails, k);
		else
			g_hash_table_replace (state->tails, job_id_key (*(guint64 *) k), v);
	}
	g_hash_table_remove_all (patch->tails);

	g_hash_table_iter_init (&iter, patch->loads);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		g_ptr_array_add (changes->loads, g_strdup (k));
		if (v == &load_removed) {
			g_hash_table_remove (state->loads, k);
			continue;
		}
		g_hash_table_replace (state->loads, g_strdup (k), v);
		g_hash_table_iter_steal (&iter);
		g_free (k);
	}
	g_hash_table_remove_all (patch->loads);

	/* the handle of a key whose object moved, or whose move was
	 * forgotten, says so; its record did not change */
	g_hash_table_iter_init (&iter, patch->forwards);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		if (v == &forward_removed)
			g_hash_table_remove (state->forwards, k);
		else
			g_hash_table_replace (state->forwards, g_ref_string_acquire (k), g_ref_string_acquire (v));
		g_ptr_array_add (changes->moved, g_ref_string_acquire (k));
	}
	g_hash_table_remove_all (patch->forwards);

	if (patch->next_job_id != 0)
		state->next_job_id = patch->next_job_id;
	patch->next_job_id = 0;
	if (patch->next_use != 0)
		state->next_use = patch->next_use;
	patch->next_use = 0;
	if (patch->next_need_serial != 0)
		state->next_need_serial = patch->next_need_serial;
	patch->next_need_serial = 0;
	if (patch->online >= 0)
		state->online = patch->online;
	patch->online = -1;
	if (patch->metered >= 0)
		state->metered = patch->metered;
	patch->metered = -1;

	state->version++;
	return changes;
}

/**
 * gs_changeset_has_query:
 * @changes: what a commit changed
 * @query: (nullable): a query's key
 *
 * Returns: whether the commit replaced @query's result set
 */
gboolean
gs_changeset_has_query (const GsChangeset *changes,
			const gchar       *query)
{
	if (query == NULL)
		return FALSE;
	for (guint i = 0; i < changes->queries->len; i++) {
		if (g_str_equal (g_ptr_array_index (changes->queries, i), query))
			return TRUE;
	}
	return FALSE;
}

/**
 * gs_changeset_has_load:
 * @changes: what a commit changed
 * @key: (nullable): a watched load's key
 *
 * Returns: whether the commit replaced or removed the load of @key
 */
gboolean
gs_changeset_has_load (const GsChangeset *changes,
		       const gchar       *key)
{
	if (key == NULL)
		return FALSE;
	for (guint i = 0; i < changes->loads->len; i++) {
		if (g_str_equal (g_ptr_array_index (changes->loads, i), key))
			return TRUE;
	}
	return FALSE;
}

void
gs_changeset_free (GsChangeset *changes)
{
	g_ptr_array_unref (changes->loads);
	g_array_unref (changes->requests);
	g_ptr_array_unref (changes->moved);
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
	patch->results = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, result_value_free);
	patch->gens = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
	patch->jobs = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, job_value_free);
	patch->requests = g_hash_table_new_full (request_id_hash, request_id_equal,
						 request_id_free, request_value_free);
	patch->asked = g_hash_table_new_full (request_id_hash, request_id_equal, request_id_free, NULL);
	patch->tails = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, NULL);
	patch->loads = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, load_value_free);
	patch->forwards = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						 (GDestroyNotify) g_ref_string_release,
						 forward_value_free);
	patch->online = -1;
	patch->metered = -1;
	patch->commands = g_ptr_array_new_with_free_func ((GDestroyNotify) command_free);
	return patch;
}

void
gs_patch_free (GsPatch *patch)
{
	g_hash_table_unref (patch->records);
	g_hash_table_unref (patch->results);
	g_hash_table_unref (patch->gens);
	g_hash_table_unref (patch->jobs);
	g_hash_table_unref (patch->requests);
	g_hash_table_unref (patch->asked);
	g_hash_table_unref (patch->tails);
	g_hash_table_unref (patch->loads);
	g_hash_table_unref (patch->forwards);
	g_ptr_array_unref (patch->commands);
	g_free (patch);
}

gboolean
gs_patch_is_empty (const GsPatch *patch)
{
	return g_hash_table_size (patch->records) == 0 &&
	       g_hash_table_size (patch->results) == 0 &&
	       g_hash_table_size (patch->gens) == 0 &&
	       g_hash_table_size (patch->jobs) == 0 &&
	       g_hash_table_size (patch->requests) == 0 &&
	       g_hash_table_size (patch->tails) == 0 &&
	       g_hash_table_size (patch->loads) == 0 &&
	       g_hash_table_size (patch->forwards) == 0 &&
	       patch->next_job_id == 0 &&
	       patch->next_use == 0 &&
	       patch->next_need_serial == 0 &&
	       patch->online < 0 &&
	       patch->metered < 0 &&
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

	if (result == &result_removed)
		return NULL;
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

/* The sums of the generations of every source, as @patch leaves them: the
 * generations of a result read now (gs_gens_array_sum_install()) */
static void
patch_sum_gens (const GsPatch *patch,
		const GsState *state,
		GsGens        *out_sums)
{
	guint n = state->sources->len;
	GHashTableIter iter;
	gpointer source;

	out_sums->meta = 0;
	out_sums->install = 0;
	g_hash_table_iter_init (&iter, patch->gens);
	while (g_hash_table_iter_next (&iter, &source, NULL))
		n = MAX (n, GPOINTER_TO_UINT (source) + 1);
	for (guint i = 0; i < n; i++) {
		GsGens gens;

		gs_patch_get_gens (patch, state, i, &gens);
		out_sums->meta += gens.meta;
		out_sums->install += gens.install;
	}
}

static guint32
patch_sum_install (const GsPatch *patch,
		   const GsState *state)
{
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	return sums.install;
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

static gboolean record_is_installed (const GsAppRecord *record);
static void rechoose_duplicates_of (const GsState *state,
				    GsPatch       *patch,
				    GRefString    *key);

/* Replaces @old, the record of its key, with @record (transfer full): the
 * results listing a duplicate of it follow a change of its install state */
static void
patch_replace_record (const GsState     *state,
		      GsPatch           *patch,
		      const GsAppRecord *old,
		      GsAppRecord       *record)
{
	gboolean was_installed = record_is_installed (old);
	GRefString *key = record->key;

	patch_set_record (patch, record);
	if (record_is_installed (record) != was_installed)
		rechoose_duplicates_of (state, patch, key);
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

static const GsJobRecord *
patch_lookup_job (const GsPatch *patch,
		  const GsState *state,
		  guint64        job_id)
{
	const GsJobRecord *job = g_hash_table_lookup (patch->jobs, &job_id);

	if (job == &job_removed)
		return NULL;
	return (job != NULL) ? job : gs_state_lookup_job (state, job_id);
}

static const GsJobRecord *
patch_lookup_job_for_key (const GsPatch    *patch,
			  const GsState    *state,
			  GRefString       *key,
			  const GsOpState **out_op)
{
	const GsOpState *patch_op = NULL, *state_op = NULL;
	const GsJobRecord *in_patch = pick_job_for_key (patch->jobs, NULL, key, &patch_op);
	const GsJobRecord *in_state = pick_job_for_key (state->jobs, patch, key, &state_op);
	guint patch_rank = (in_patch != NULL) ? op_rank (in_patch, patch_op) : 0;
	guint state_rank = (in_state != NULL) ? op_rank (in_state, state_op) : 0;

	/* as pick_job_for_key(), a running job of the patch before one of
	 * the state */
	if (in_patch != NULL &&
	    (patch_rank > state_rank || (patch_rank == state_rank && patch_rank == 3))) {
		if (out_op != NULL)
			*out_op = patch_op;
		return in_patch;
	}
	if (out_op != NULL)
		*out_op = state_op;
	return in_state;
}

/* Publishes @job (transfer full) in the patch. */
static void
patch_set_job (GsPatch     *patch,
	       GsJobRecord *job)
{
	g_hash_table_replace (patch->jobs, job_id_key (job->id), job);
}

static void
patch_remove_job (GsPatch *patch,
		  guint64  job_id)
{
	g_hash_table_replace (patch->jobs, job_id_key (job_id), &job_removed);
}

static void
patch_add_command (GsPatch       *patch,
		   GsCommandType  type,
		   GsSourceId     source,
		   GRefString    *key,
		   guint64        job_id)
{
	GsCommand *command = g_new0 (GsCommand, 1);

	command->type = type;
	command->source = source;
	command->key = (key != NULL) ? g_ref_string_acquire (key) : NULL;
	command->job_id = job_id;
	g_ptr_array_add (patch->commands, command);
}

static gboolean
patch_get_online (const GsPatch *patch,
		  const GsState *state)
{
	return (patch->online >= 0) ? patch->online : state->online;
}

/* Whether the jobs queued for the network may run: online, and not on a
 * metered connection, as the old install queue was flushed */
static gboolean
patch_get_can_run_queued (const GsPatch *patch,
			  const GsState *state)
{
	gboolean metered = (patch->metered >= 0) ? patch->metered : state->metered;

	return patch_get_online (patch, state) && !metered;
}

static guint64
patch_take_job_id (GsPatch       *patch,
		   const GsState *state)
{
	guint64 id = (patch->next_job_id != 0) ? patch->next_job_id : state->next_job_id;

	patch->next_job_id = id + 1;
	return id;
}

/* Calls @func for every job as the patch leaves it. */
typedef void (*JobFunc) (const GsJobRecord *job, gpointer user_data);

static void
patch_foreach_job (const GsPatch *patch,
		   const GsState *state,
		   JobFunc        func,
		   gpointer       user_data)
{
	GHashTableIter iter;
	gpointer id, value;

	g_hash_table_iter_init (&iter, patch->jobs);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (value != &job_removed)
			func (value, user_data);
	}
	g_hash_table_iter_init (&iter, state->jobs);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (!g_hash_table_contains (patch->jobs, id))
			func (value, user_data);
	}
}

/* ------------------------------------------------------------------------ */
/* the reducer */

/* ------------------------------------------------------------------------ */
/* jobs (ARCHITECTURE.md, section 8) */

static void
collect_offline_cb (const GsJobRecord *job,
		    gpointer           user_data)
{
	GPtrArray *offline = user_data;

	if (job->status == GS_JOB_QUEUED_OFFLINE)
		g_ptr_array_add (offline, gs_job_record_ref ((GsJobRecord *) job));
}

/* Moves the jobs waiting for the network on, once (R3). */
static void
start_offline_jobs (GsPatch       *patch,
		    const GsState *state)
{
	g_autoptr(GPtrArray) offline = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_job_record_unref);

	patch_foreach_job (patch, state, collect_offline_cb, offline);
	for (guint i = 0; i < offline->len; i++) {
		GsJobRecord *job = gs_job_record_copy (g_ptr_array_index (offline, i));

		job->status = GS_JOB_RUNNING;
		patch_add_command (patch, GS_COMMAND_RUN_JOB, job->source, NULL, job->id);
		patch_set_job (patch, job);
	}
	if (offline->len > 0)
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, 0, NULL, 0);
}

/* Removes @key from a job which has not started; returns whether it did. */
static gboolean
remove_unstarted_key (GsPatch       *patch,
		      const GsState *state,
		      GRefString    *key)
{
	const GsOpState *op = NULL;
	const GsJobRecord *queued = patch_lookup_job_for_key (patch, state, key, &op);
	g_autoptr(GPtrArray) keys = NULL;
	GsJobRecord *job;

	if (queued == NULL)
		return FALSE;

	/* a running install of only this app, which the plugin has not
	 * started yet as it runs another operation, is cancelled */
	if (queued->status == GS_JOB_RUNNING && op->status == GS_OP_PENDING &&
	    queued->kind == GS_JOB_KIND_INSTALL && queued->keys->len == 1) {
		job = gs_job_record_copy (queued);
		job->status = GS_JOB_CANCELLING;
		patch_add_command (patch, GS_COMMAND_CANCEL_JOB, queued->source, NULL, queued->id);
		patch_set_job (patch, job);
		return TRUE;
	}

	if (queued->status != GS_JOB_QUEUED_OFFLINE && queued->status != GS_JOB_WAITING)
		return FALSE;

	if (queued->status == GS_JOB_QUEUED_OFFLINE)
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, 0, NULL, 0);

	keys = g_ptr_array_new ();
	for (guint i = 0; i < queued->keys->len; i++) {
		if (g_ptr_array_index (queued->keys, i) != key)
			g_ptr_array_add (keys, g_ptr_array_index (queued->keys, i));
	}
	if (keys->len == 0) {
		patch_remove_job (patch, queued->id);
		return TRUE;
	}

	job = gs_job_record_new (queued->id, queued->kind, queued->status, queued->source, keys);
	job->finished = queued->finished;
	for (guint i = 0; i < keys->len; i++)
		gs_job_record_set_op (job, g_ptr_array_index (keys, i),
				      gs_job_record_get_op (queued, g_ptr_array_index (keys, i)));
	patch_set_job (patch, job);
	return TRUE;
}

static void
reduce_operation_intent (const GsState *state,
			 const GsMsg   *msg,
			 GsPatch       *patch)
{
	GPtrArray *asked = msg->intent.keys;
	g_autoptr(GPtrArray) keys = g_ptr_array_new ();
	GsJobKind kind;
	GsJobStatus status;
	GsSourceId source = 0;
	GsJobRecord *job;

	if (asked == NULL)
		return;

	switch (msg->intent.kind) {
	case GS_INTENT_INSTALL:
		kind = GS_JOB_KIND_INSTALL;
		break;
	case GS_INTENT_UNINSTALL:
		kind = GS_JOB_KIND_UNINSTALL;
		break;
	case GS_INTENT_UPDATE:
	case GS_INTENT_CANCEL:
	default:
		kind = GS_JOB_KIND_UPDATE;
		break;
	}

	for (guint i = 0; i < asked->len; i++) {
		GRefString *key = g_ptr_array_index (asked, i);
		const GsAppRecord *record = gs_patch_lookup_record (patch, state, key);
		const GsJobRecord *active = patch_lookup_job_for_key (patch, state, key, NULL);

		/* uninstalling an app which waits to be installed only takes
		 * it out of the queue (R2) */
		if (kind == GS_JOB_KIND_UNINSTALL && remove_unstarted_key (patch, state, key))
			continue;
		/* at most one install or update per app (R3) */
		if (kind != GS_JOB_KIND_UNINSTALL && active != NULL && active->kind == kind)
			continue;

		g_ptr_array_add (keys, key);
		if (source == 0 && record != NULL)
			source = record->source;
	}
	if (keys->len == 0)
		return;

	/* the plugin runs the operations on one installation one at a time,
	 * as its long running worker always did, while the rest of a job, such
	 * as refining its apps, overlaps the next: so a job runs at once, and
	 * its operation shows as pending until the plugin starts it */
	if (kind == GS_JOB_KIND_INSTALL && !patch_get_online (patch, state))
		status = GS_JOB_QUEUED_OFFLINE;
	else
		status = GS_JOB_RUNNING;

	job = gs_job_record_new (patch_take_job_id (patch, state), kind, status, source, keys);
	if (status == GS_JOB_QUEUED_OFFLINE)
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, 0, NULL, 0);
	else if (status == GS_JOB_RUNNING)
		patch_add_command (patch, GS_COMMAND_RUN_JOB, source, NULL, job->id);
	patch_set_job (patch, job);
}

static void
reduce_cancel_intent (const GsState *state,
		      const GsMsg   *msg,
		      GsPatch       *patch)
{
	const GsJobRecord *old = patch_lookup_job (patch, state, msg->intent.job_id);
	GsJobRecord *job;

	if (old == NULL || old->finished)
		return;

	switch (old->status) {
	case GS_JOB_QUEUED_OFFLINE:
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, 0, NULL, 0);
		patch_remove_job (patch, old->id);
		break;
	case GS_JOB_WAITING:
		patch_remove_job (patch, old->id);
		break;
	case GS_JOB_RUNNING:
		job = gs_job_record_copy (old);
		job->status = GS_JOB_CANCELLING;
		patch_add_command (patch, GS_COMMAND_CANCEL_JOB, old->source, NULL, old->id);
		patch_set_job (patch, job);
		break;
	case GS_JOB_CANCELLING:
	default:
		break;
	}
}

/* An unpublished copy of the job of @msg, with the operation on its key in
 * @out_op, or %NULL if the job or the operation is not known */
static GsJobRecord *
copy_job_for_op (const GsState *state,
		 const GsMsg   *msg,
		 GsPatch       *patch,
		 GsOpState     *out_op)
{
	const GsJobRecord *old = patch_lookup_job (patch, state, msg->job.job_id);
	const GsOpState *op;

	if (old == NULL)
		return NULL;
	op = gs_job_record_get_op (old, msg->job.key);
	if (op == NULL)
		return NULL;
	*out_op = *op;
	return gs_job_record_copy (old);
}

/* Removes @job (transfer full) if nothing of it is still to come, and
 * publishes it otherwise. */
static void
set_or_remove_job (GsPatch     *patch,
		   GsJobRecord *job)
{
	if (gs_job_record_is_settled (job)) {
		patch_remove_job (patch, job->id);
		gs_job_record_unref (job);
		return;
	}
	patch_set_job (patch, job);
}

static void
reduce_job_op (const GsState *state,
	       const GsMsg   *msg,
	       GsPatch       *patch)
{
	g_autoptr(GsJobRecord) job = NULL;
	GsOpState op;

	job = copy_job_for_op (state, msg, patch, &op);
	if (job == NULL)
		return;

	switch (msg->type) {
	case GS_MSG_JOB_OP_STARTED:
		op.status = GS_OP_RUNNING;
		op.type = msg->job.op_type;
		op.progress = GS_OP_PROGRESS_UNKNOWN;
		break;
	case GS_MSG_JOB_PROGRESS:
		/* a cancelled job's progress no longer matters (8.3) */
		if (job->status == GS_JOB_CANCELLING)
			return;
		/* progress never goes down */
		if (msg->job.progress != GS_OP_PROGRESS_UNKNOWN &&
		    (op.progress == GS_OP_PROGRESS_UNKNOWN || msg->job.progress > op.progress))
			op.progress = msg->job.progress;
		op.allow_cancel = msg->job.allow_cancel;
		break;
	case GS_MSG_JOB_OP_FAILED:
		/* only an operation which never started fails so: one which
		 * started ends with its own report, or is looked up at the
		 * end of its job (reduce_job_finished()) */
		if (op.status != GS_OP_PENDING)
			return;
		op.status = GS_OP_FAILED;
		break;
	default:
		return;
	}
	gs_job_record_set_op (job, msg->job.key, &op);
	patch_set_job (patch, g_steal_pointer (&job));
}

static void update_live_results (const GsState     *state,
				 GsPatch           *patch,
				 const GsJobRecord *job,
				 GRefString        *key,
				 GsAppState         presence,
				 const GsGens      *before);
static void update_live_results_for_presence (const GsState *state,
					      GsPatch       *patch,
					      GRefString    *key,
					      GsAppState     presence);
static void keep_live_results_current (const GsState *state,
				       GsPatch       *patch,
				       const GsGens  *before);
static void invalidate_subject_loads (const GsState *state,
				      GsPatch       *patch,
				      GRefString    *subject);
static void run_stale_loads (const GsState *state,
			     GsPatch       *patch);
static void needs_op_ended (const GsState *state,
			    GsPatch       *patch,
			    GRefString    *key);

static void
reduce_job_op_done (const GsState *state,
		    const GsMsg   *msg,
		    GsPatch       *patch)
{
	g_autoptr(GsJobRecord) job = NULL;
	const GsAppFacts *facts = msg->job.facts;
	GsGens *gens;
	GsGens before;
	GsOpState op;

	job = copy_job_for_op (state, msg, patch, &op);
	if (job == NULL)
		return;

	/* the operation changed the installation */
	patch_sum_gens (patch, state, &before);
	gens = g_new0 (GsGens, 1);
	gs_patch_get_gens (patch, state, job->source, gens);
	gens->install++;
	g_hash_table_replace (patch->gens, GUINT_TO_POINTER (job->source), gens);

	if (facts != NULL && facts->install != NULL) {
		/* what the operation reported, at the new generation */
		GsAppInstall *install = gs_app_install_new (gens->install, GS_PROVENANCE_OPERATION,
							    facts->install->presence);
		g_autoptr(GsAppFacts) reported = NULL;
		const GsAppRecord *old = gs_patch_lookup_record (patch, state, msg->job.key);
		g_autoptr(GsAppRecord) merged = NULL;

		if (facts->install->version != NULL)
			install->version = g_ref_string_acquire (facts->install->version);
		if (facts->install->update_version != NULL)
			install->update_version = g_ref_string_acquire (facts->install->update_version);
		install->urgency = facts->install->urgency;
		install->size_installed = facts->install->size_installed;
		install->size_download = facts->install->size_download;
		install->size_user_data = facts->install->size_user_data;
		install->size_cache_data = facts->install->size_cache_data;
		reported = gs_app_facts_new (msg->job.key, facts->kind, 0, NULL, install);
		reported->source = job->source;
		merged = gs_app_record_merge (old, reported, gens);
		if (merged != old)
			patch_replace_record (state, patch, old, g_steal_pointer (&merged));
		op.status = GS_OP_DONE;
		update_live_results (state, patch, job, msg->job.key, facts->install->presence, &before);
	} else {
		/* the lookup below applies the operation to the live results;
		 * until then they hold what they held */
		if (job->kind != GS_JOB_KIND_UNINSTALL)
			keep_live_results_current (state, patch, &before);
		update_live_results (state, patch, job, msg->job.key, GS_APP_STATE_UNKNOWN, &before);

		/* an uninstall does not know whether the app can be installed
		 * again: its state stays until a lookup tells (R7, I2) */
		op.status = GS_OP_DONE_AWAITING_FACTS;
		patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, job->source, msg->job.key, 0);
	}
	gs_job_record_set_op (job, msg->job.key, &op);
	set_or_remove_job (patch, g_steal_pointer (&job));

	invalidate_subject_loads (state, patch, msg->job.key);
	run_stale_loads (state, patch);
	needs_op_ended (state, patch, msg->job.key);
}

/* Whether an operation of @job started: it may have changed the
 * installation, and its plugin may report the change */
static gboolean
job_has_started_op (const GsJobRecord *job)
{
	GHashTableIter iter;
	gpointer op;

	g_hash_table_iter_init (&iter, job->ops);
	while (g_hash_table_iter_next (&iter, NULL, &op)) {
		GsOpStatus status = ((GsOpState *) op)->status;

		if (status == GS_OP_RUNNING || status == GS_OP_DONE ||
		    status == GS_OP_DONE_AWAITING_FACTS)
			return TRUE;
	}
	return FALSE;
}

static void
reduce_job_finished (const GsState *state,
		     const GsMsg   *msg,
		     GsPatch       *patch)
{
	const GsJobRecord *old = patch_lookup_job (patch, state, msg->job.job_id);
	GsJobRecord *job;
	GsSourceId source;
	GsGens before;

	if (old == NULL)
		return;

	job = gs_job_record_copy (old);
	job->finished = TRUE;
	source = job->source;
	patch_sum_gens (patch, state, &before);

	/* an operation which started and reported no result is looked up; one
	 * which never started, as in a cancelled or failed job, is dropped:
	 * it no longer shows, and nothing is looked up. The runner posts the
	 * end of the job after everything the operations reported, so this
	 * sees their last status. An operation which started may have
	 * changed the installation, so the lookup is at a new install
	 * generation: at the old one it could not replace what an earlier
	 * operation reported. */
	for (guint i = 0; i < job->keys->len; i++) {
		GRefString *key = g_ptr_array_index (job->keys, i);
		GsOpState op = *gs_job_record_get_op (job, key);
		GsGens *gens;

		if (op.status == GS_OP_PENDING) {
			op.status = GS_OP_FAILED;
			gs_job_record_set_op (job, key, &op);
			continue;
		}
		if (op.status != GS_OP_RUNNING)
			continue;
		op.status = GS_OP_DONE_AWAITING_FACTS;
		gs_job_record_set_op (job, key, &op);
		patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, source, key, 0);
		invalidate_subject_loads (state, patch, key);
		needs_op_ended (state, patch, key);

		gens = g_new0 (GsGens, 1);
		gs_patch_get_gens (patch, state, source, gens);
		gens->install++;
		g_hash_table_replace (patch->gens, GUINT_TO_POINTER (source), gens);
	}
	/* as after an operation which reported no presence (reduce_job_op_done()) */
	keep_live_results_current (state, patch, &before);

	/* the plugin reports the change the job made after the job ended,
	 * until the runner ends the job's tail */
	if (job_has_started_op (job))
		g_hash_table_replace (patch->tails, job_id_key (job->id), GUINT_TO_POINTER (source + 1));
	set_or_remove_job (patch, job);
	run_stale_loads (state, patch);
}

static void
end_every_tail (const GsState *state,
		GsPatch       *patch)
{
	g_autoptr(GPtrArray) ids = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer id, value;

	g_hash_table_iter_init (&iter, patch->tails);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (value != NULL)
			g_ptr_array_add (ids, id);
	}
	g_hash_table_iter_init (&iter, state->tails);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (!g_hash_table_contains (patch->tails, id))
			g_ptr_array_add (ids, id);
	}
	for (guint i = 0; i < ids->len; i++)
		g_hash_table_replace (patch->tails, job_id_key (*(guint64 *) g_ptr_array_index (ids, i)), NULL);
}

static void
reduce_job_tail_ended (const GsState *state,
		       const GsMsg   *msg,
		       GsPatch       *patch)
{
	guint64 id = msg->job.job_id;

	if (id == 0) {
		end_every_tail (state, patch);
		return;
	}
	if (g_hash_table_lookup (patch->tails, &id) == NULL &&
	    !g_hash_table_contains (state->tails, &id))
		return;
	g_hash_table_replace (patch->tails, job_id_key (id), NULL);
}

/* Facts with an install part settle an operation which waited for them. */
static void
settle_awaiting_ops (const GsState    *state,
		     const GsAppFacts *facts,
		     GsPatch          *patch)
{
	const GsOpState *op = NULL;
	const GsJobRecord *old;
	GsJobRecord *job;
	GsOpState done;
	GHashTableIter iter;
	gpointer id, value;

	if (facts->install == NULL)
		return;

	/* an operation awaiting facts is not active, so look for it in every job */
	g_hash_table_iter_init (&iter, state->jobs);
	old = NULL;
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		const GsJobRecord *candidate = patch_lookup_job (patch, state, *(guint64 *) id);
		const GsOpState *candidate_op;

		if (candidate == NULL)
			continue;
		candidate_op = gs_job_record_get_op (candidate, facts->key);
		if (candidate_op != NULL && candidate_op->status == GS_OP_DONE_AWAITING_FACTS) {
			old = candidate;
			op = candidate_op;
			break;
		}
	}
	if (old == NULL) {
		g_hash_table_iter_init (&iter, patch->jobs);
		while (g_hash_table_iter_next (&iter, &id, &value)) {
			const GsOpState *candidate_op;

			if (value == &job_removed)
				continue;
			candidate_op = gs_job_record_get_op (value, facts->key);
			if (candidate_op != NULL && candidate_op->status == GS_OP_DONE_AWAITING_FACTS) {
				old = value;
				op = candidate_op;
				break;
			}
		}
	}
	if (old == NULL)
		return;

	job = gs_job_record_copy (old);
	done = *op;
	done.status = GS_OP_DONE;
	gs_job_record_set_op (job, facts->key, &done);
	set_or_remove_job (patch, job);
}

static void
reduce_environment (const GsState *state,
		    const GsMsg   *msg,
		    GsPatch       *patch)
{
	gboolean could_run_queued = patch_get_can_run_queued (patch, state);

	patch->online = msg->environment.online;
	patch->metered = msg->environment.metered;
	if (!could_run_queued && patch_get_can_run_queued (patch, state))
		start_offline_jobs (patch, state);
}

/* ------------------------------------------------------------------------ */
/* requests in the patch (ARCHITECTURE.md, 6.7) */

static const GsRequest *
patch_lookup_request (const GsPatch *patch,
		      const GsState *state,
		      GsRequestKind  kind,
		      const gchar   *key)
{
	GsRequestId id = { kind, (GRefString *) key };
	const GsRequest *request = g_hash_table_lookup (patch->requests, &id);

	if (request == &request_removed)
		return NULL;
	return (request != NULL) ? request : gs_state_lookup_request (state, kind, key);
}

/* The request of @kind and @key as the patch publishes it, created if
 * there is none: an unpublished copy, which the reducer may change until
 * the commit */
static GsRequest *
patch_edit_request (GsPatch       *patch,
		    const GsState *state,
		    GsRequestKind  kind,
		    GRefString    *key)
{
	GsRequestId id = { kind, key };
	GsRequest *request = g_hash_table_lookup (patch->requests, &id);
	const GsRequest *old;

	if (request != NULL && request != &request_removed)
		return request;
	old = (request == NULL) ? gs_state_lookup_request (state, kind, key) : NULL;
	request = (old != NULL) ? request_copy (old) : request_new (kind, key);
	g_hash_table_replace (patch->requests, request_id_new (&id), request);
	return request;
}

/* The command the batch asked for for the request @id, if any: what asks
 * for it again in the same batch merges into it */
static GsCommand *
patch_find_asked (const GsPatch     *patch,
		  const GsRequestId *id)
{
	return g_hash_table_lookup (patch->asked, id);
}

/* @command, which the batch asks for for the request @id, is the one
 * patch_find_asked() finds until the commit */
static void
patch_add_asked (GsPatch           *patch,
		 const GsRequestId *id,
		 GsCommand         *command)
{
	g_ptr_array_add (patch->commands, command);
	g_hash_table_replace (patch->asked, request_id_new (id), command);
}

/* The requests of the kinds @kinds (bits 1 << GsRequestKind), as the patch
 * leaves them; the caller may edit each once it read it */
static GPtrArray *
patch_collect_requests (const GsState *state,
			const GsPatch *patch,
			guint          kinds)
{
	GPtrArray *requests = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer id, value;

	g_hash_table_iter_init (&iter, state->requests);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if ((kinds & (1u << ((GsRequest *) value)->kind)) != 0 &&
		    !g_hash_table_contains (patch->requests, id))
			g_ptr_array_add (requests, value);
	}
	g_hash_table_iter_init (&iter, patch->requests);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (value != &request_removed && (kinds & (1u << ((GsRequest *) value)->kind)) != 0)
			g_ptr_array_add (requests, value);
	}
	return requests;
}

static gint
compare_kind_and_use (gconstpointer a,
		      gconstpointer b)
{
	const GsRequest *ra = *(const GsRequest * const *) a;
	const GsRequest *rb = *(const GsRequest * const *) b;

	if (ra->kind != rb->kind)
		return (ra->kind > rb->kind) - (ra->kind < rb->kind);
	return (ra->last_used > rb->last_used) - (ra->last_used < rb->last_used);
}

/* Drops the requests nothing keeps (request_is_prunable()), but as many
 * of each kind as it keeps (request_kind_keeps()), the least recently used
 * first: so that typing a long search term does not grow the state
 * without a bound, nor a need entry outlive what it read. */
static void
prune_requests (const GsState *state,
		GsPatch       *patch)
{
	g_autoptr(GPtrArray) all = patch_collect_requests (state, patch, ~0u);
	g_autoptr(GPtrArray) prunable = g_ptr_array_new ();
	guint start = 0;

	for (guint i = 0; i < all->len; i++) {
		if (request_is_prunable (g_ptr_array_index (all, i)))
			g_ptr_array_add (prunable, g_ptr_array_index (all, i));
	}
	g_ptr_array_sort (prunable, compare_kind_and_use);
	while (start < prunable->len) {
		GsRequestKind kind = ((GsRequest *) g_ptr_array_index (prunable, start))->kind;
		guint end = start;

		while (end < prunable->len && ((GsRequest *) g_ptr_array_index (prunable, end))->kind == kind)
			end++;
		for (guint i = start; i + request_kind_keeps (kind) < end; i++) {
			const GsRequest *request = g_ptr_array_index (prunable, i);

			g_hash_table_replace (patch->requests, request_id_new (&request->id), &request_removed);
		}
		start = end;
	}
}

/* ------------------------------------------------------------------------ */
/* needs (ARCHITECTURE.md, 6.6) */

static guint64
patch_next_need_serial (GsPatch       *patch,
			const GsState *state)
{
	guint64 serial = (patch->next_need_serial != 0) ? patch->next_need_serial : state->next_need_serial;

	patch->next_need_serial = serial + 1;
	return serial;
}

/* The fields @record has, read at @current, and with @lookup_state only
 * if its state was looked up at @current too */
static GsPluginRefineRequireFlags
need_record_has (const GsAppRecord *record,
		 gboolean           lookup_state,
		 const GsGens      *current)
{
	if (record == NULL || record->meta->gen < current->meta)
		return 0;
	if (!lookup_state)
		return record->have;
	if (record->install == NULL ||
	    record->install->provenance < GS_PROVENANCE_LOOKUP ||
	    record->install->gen < current->install)
		return 0;
	return record->have;
}

/* Whether a refine read @flags of @entry's key since it was last stale; a
 * looked-up state is fresh only by the record (need_record_has()) */
static gboolean
need_entry_covers (const GsNeedEntry          *entry,
		   GsPluginRefineRequireFlags  flags,
		   gboolean                    lookup_state)
{
	return entry != NULL && !lookup_state && !entry->stale &&
	       (entry->answered & flags) == flags;
}

/* Whether @refine, of @entry, reads what the sources hold at @sums, and
 * no operation on the key ended since it was asked for */
static gboolean
need_refine_is_current (const GsNeedRefine *refine,
			const GsNeedEntry  *entry,
			const GsGens       *sums,
			gboolean            lookup_state)
{
	return refine->sums.meta >= sums->meta &&
	       refine->serial_at == entry->serial &&
	       (!lookup_state || refine->sums.install >= sums->install);
}

/* Whether a refine of @entry which runs, and reads what the sources hold
 * now, will read @flags */
static gboolean
need_refine_covers (const GsNeedEntry          *entry,
		    GsPluginRefineRequireFlags  flags,
		    gboolean                    lookup_state,
		    const GsGens               *sums)
{
	for (guint i = 0; entry != NULL && i < entry->running->len; i++) {
		const GsNeedRefine *refine = &g_array_index (entry->running, GsNeedRefine, i);

		if (need_refine_is_current (refine, entry, sums, lookup_state) &&
		    (refine->flags & flags) == flags &&
		    (refine->lookup_state || !lookup_state))
			return TRUE;
	}
	return FALSE;
}

/* @flags of @entry, an unpublished copy, were read now */
static void
need_entry_answer (GsNeedEntry                *entry,
		   GsPluginRefineRequireFlags  flags)
{
	if (entry->stale) {
		entry->answered = flags;
		entry->stale = FALSE;
	} else {
		entry->answered |= flags;
	}
	entry->ever |= flags;
	entry->failed_fields &= ~flags;
}

/* Finds the refine @serial of @entry, which runs */
static gboolean
need_entry_find_refine (const GsNeedEntry *entry,
			guint64            serial,
			guint             *out_index)
{
	for (guint i = 0; i < entry->running->len; i++) {
		if (g_array_index (entry->running, GsNeedRefine, i).serial != serial)
			continue;
		*out_index = i;
		return TRUE;
	}
	return FALSE;
}

/* Asks for a refine of @flags of @entry, an unpublished copy. The batch
 * asks for one refine per key: a second need of the key adds its fields
 * to it, and its priority if higher (6.6). The refine runs after the
 * commit, so it reads what the sources hold as the patch leaves them. */
static void
patch_add_need_refine (GsPatch                    *patch,
		       const GsState              *state,
		       GsNeedEntry                *entry,
		       GsSourceId                  source,
		       GsPluginRefineRequireFlags  flags,
		       gboolean                    lookup_state,
		       GsNeedPriority              priority,
		       const GsGens               *sums)
{
	GsCommand *command = patch_find_asked (patch, &entry->id);
	GsNeedRefine added = { 0, };
	guint pos;

	if (command != NULL && need_entry_find_refine (entry, command->need_serial, &pos)) {
		GsNeedRefine *refine = &g_array_index (entry->running, GsNeedRefine, pos);

		command->flags |= flags;
		command->lookup_state = command->lookup_state || lookup_state;
		command->priority = MAX (command->priority, priority);
		refine->flags = command->flags;
		refine->lookup_state = command->lookup_state;
		refine->sums = *sums;
		refine->serial_at = entry->serial;
		return;
	}

	added.serial = patch_next_need_serial (patch, state);
	added.flags = flags;
	added.lookup_state = lookup_state;
	added.sums = *sums;
	added.serial_at = entry->serial;
	g_array_append_val (entry->running, added);

	command = g_new0 (GsCommand, 1);
	command->type = GS_COMMAND_REFINE;
	command->source = source;
	command->key = g_ref_string_acquire (entry->key);
	command->flags = flags;
	command->lookup_state = lookup_state;
	command->priority = priority;
	command->need_serial = added.serial;
	patch_add_asked (patch, &entry->id, command);
}

/* Whether a refine of @entry runs which reads @flags, current or not */
static gboolean
need_refine_runs_for (const GsNeedEntry          *entry,
		      GsPluginRefineRequireFlags  flags,
		      gboolean                    lookup_state)
{
	for (guint i = 0; entry != NULL && i < entry->running->len; i++) {
		const GsNeedRefine *refine = &g_array_index (entry->running, GsNeedRefine, i);

		if ((refine->flags & flags) == flags && (refine->lookup_state || !lookup_state))
			return TRUE;
	}
	return FALSE;
}

/* A view needs @flags of @key: dropped if the record or a refine read them
 * since they were last stale, or a refine which runs reads them now, else
 * refined. A @watched need, which the store asks for again itself as it
 * goes stale, waits for a refine of the same fields which runs to end,
 * however stale it is: its end asks again, so a burst of changes costs one
 * more refine, not one per change. And it is not asked for again after a
 * refine of it failed, until it goes stale again. */
static void
need_ask (const GsState              *state,
	  GsPatch                    *patch,
	  GRefString                 *key,
	  GsPluginRefineRequireFlags  flags,
	  gboolean                    lookup_state,
	  GsNeedPriority              priority,
	  gboolean                    watched)
{
	const GsAppRecord *record = gs_patch_lookup_record (patch, state, key);
	GsSourceId source = (record != NULL) ? record->source : 0;
	const GsNeedEntry *old = patch_lookup_request (patch, state, GS_REQUEST_NEED, key);
	GsPluginRefineRequireFlags have;
	GsNeedEntry *entry;
	GsGens current;
	GsGens sums;

	if (need_entry_covers (old, flags, lookup_state))
		return;
	if (watched && old != NULL && (old->failed_fields & flags) != 0)
		return;

	/* the record and the refines have them between them: read now, as
	 * far as the status says */
	gs_patch_get_gens (patch, state, source, &current);
	have = need_record_has (record, lookup_state, &current);
	if (!lookup_state && old != NULL && !old->stale)
		have |= old->answered;
	if ((flags & ~have) == 0) {
		need_entry_answer (patch_edit_request (patch, state, GS_REQUEST_NEED, key), flags);
		return;
	}

	patch_sum_gens (patch, state, &sums);
	if (need_refine_covers (old, flags, lookup_state, &sums)) {
		GsCommand *command = (old != NULL) ? patch_find_asked (patch, &old->id) : NULL;

		/* a refine this batch asks for runs at the priority of its
		 * most urgent need */
		if (command != NULL)
			command->priority = MAX (command->priority, priority);
		return;
	}
	if (watched && need_refine_runs_for (old, flags, lookup_state))
		return;

	entry = patch_edit_request (patch, state, GS_REQUEST_NEED, key);
	patch_add_need_refine (patch, state, entry, source, flags, lookup_state, priority, &sums);
}

/* Asks for the needs views watch of @key again, as far as they are stale
 * and no refine of them runs */
static void
need_run_watches (const GsState *state,
		  GsPatch       *patch,
		  GRefString    *key)
{
	const GsNeedEntry *entry = patch_lookup_request (patch, state, GS_REQUEST_NEED, key);
	g_autoptr(GArray) watches = NULL;

	if (entry == NULL || entry->watches->len == 0)
		return;

	/* asking changes the entry */
	watches = g_array_copy (entry->watches);
	for (guint i = 0; i < watches->len; i++) {
		const GsNeedWatch *watch = &g_array_index (watches, GsNeedWatch, i);

		need_ask (state, patch, key, watch->flags, watch->lookup_state, watch->priority, TRUE);
	}
}

/* A refine asked for a need ended (GS_NEED_OP_DONE). What it read answers
 * the need if no change it could not see came since it was asked for: a
 * change of the metadata, or the end of an operation on the key. Its end,
 * not facts for the key, takes it off the running ones, so a list which
 * read the key meanwhile does not, and a refine which failed or found no
 * object does. */
static void
reduce_need_done (const GsState *state,
		  const GsMsg   *msg,
		  GsPatch       *patch)
{
	const GsNeedEntry *old = patch_lookup_request (patch, state, GS_REQUEST_NEED, msg->need.key);
	GsNeedEntry *entry;
	GsNeedRefine refine;
	GsGens sums;
	guint pos;

	if (old == NULL || !need_entry_find_refine (old, msg->need.serial, &pos))
		return;

	entry = patch_edit_request (patch, state, GS_REQUEST_NEED, msg->need.key);
	refine = g_array_index (entry->running, GsNeedRefine, pos);
	g_array_remove_index (entry->running, pos);
	patch_sum_gens (patch, state, &sums);

	if (msg->need.outcome != GS_NEED_DONE_OK) {
		/* a refine which failed, or was cancelled, is not asked for
		 * again by a watch until the fields go stale */
		entry->failed_fields |= refine.flags & ~(entry->stale ? 0 : entry->answered);
	} else {
		entry->ever |= refine.flags;
		if (need_refine_is_current (&refine, entry, &sums, FALSE))
			need_entry_answer (entry, refine.flags);
	}

	/* the refine gave the object another key: what it read is the new
	 * key's too, which the view follows the object to */
	if (msg->need.outcome == GS_NEED_DONE_OK &&
	    msg->need.moved_to != NULL && refine.sums.meta >= sums.meta) {
		GsNeedEntry *moved = patch_edit_request (patch, state, GS_REQUEST_NEED, msg->need.moved_to);

		need_entry_answer (moved, refine.flags);
	}

	/* a watched need which went stale while the refine ran, or which
	 * waited for it, is asked for again now */
	if (entry->watches->len > 0) {
		need_run_watches (state, patch, msg->need.key);
		return;
	}
	prune_requests (state, patch);
}

/* What @entry, the patch's, read went stale: the metadata changed, or with
 * @op an operation on the key ended. A refine the patch asks for still
 * reads what the patch leaves, as it runs after the commit. */
static void
need_go_stale (const GsState *state,
	       GsPatch       *patch,
	       GsNeedEntry   *entry,
	       gboolean       op,
	       const GsGens  *sums)
{
	GsCommand *command = patch_find_asked (patch, &entry->id);
	guint pos;

	if (op)
		entry->serial++;
	entry->stale = TRUE;
	entry->failed_fields = 0;
	if (command != NULL && need_entry_find_refine (entry, command->need_serial, &pos)) {
		GsNeedRefine *refine = &g_array_index (entry->running, GsNeedRefine, pos);

		refine->sums = *sums;
		refine->serial_at = entry->serial;
	}
	need_run_watches (state, patch, entry->key);
}

/* An operation on @key ended: what views need of it may have changed,
 * whether or not a generation of its source did */
static void
needs_op_ended (const GsState *state,
		GsPatch       *patch,
		GRefString    *key)
{
	GsGens sums;

	if (patch_lookup_request (patch, state, GS_REQUEST_NEED, key) == NULL)
		return;
	patch_sum_gens (patch, state, &sums);
	need_go_stale (state, patch, patch_edit_request (patch, state, GS_REQUEST_NEED, key), TRUE, &sums);
	prune_requests (state, patch);
}

/* A source's metadata changed: what every need read is stale, as a load
 * which reads any source's metadata is (gs_load_is_stale()) */
static void
needs_meta_changed (const GsState *state,
		    GsPatch       *patch)
{
	g_autoptr(GPtrArray) entries = patch_collect_requests (state, patch, 1u << GS_REQUEST_NEED);
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	for (guint i = 0; i < entries->len; i++) {
		const GsNeedEntry *old = g_ptr_array_index (entries, i);

		need_go_stale (state, patch, patch_edit_request (patch, state, GS_REQUEST_NEED, old->key),
			       FALSE, &sums);
	}
	prune_requests (state, patch);
}

/* The object of @from moved to @to: what was read of it, and is still
 * current, is the new key's, unless the new key has its own already */
static void
needs_key_moved (const GsState *state,
		 GsPatch       *patch,
		 GRefString    *from,
		 GRefString    *to)
{
	const GsNeedEntry *old = patch_lookup_request (patch, state, GS_REQUEST_NEED, from);
	GsNeedEntry *entry;

	if (old == NULL || old->stale || old->answered == 0 ||
	    patch_lookup_request (patch, state, GS_REQUEST_NEED, to) != NULL)
		return;
	entry = patch_edit_request (patch, state, GS_REQUEST_NEED, to);
	entry->answered = old->answered;
	entry->ever = old->ever;
}

/* Where a watch at @priority counts in #GsRequest:n_watchers */
static GsQueryPriority
need_priority_index (GsNeedPriority priority)
{
	return (priority == GS_NEED_PRIORITY_FOCUS) ? GS_QUERY_PRIORITY_FOCUS : GS_QUERY_PRIORITY_VISIBLE;
}

/* The watch of @entry the need of @msg names, if any */
static gboolean
need_entry_find_watch (const GsNeedEntry *entry,
		       const GsMsg       *msg,
		       guint             *out_pos)
{
	for (guint i = 0; i < entry->watches->len; i++) {
		const GsNeedWatch *watch = &g_array_index (entry->watches, GsNeedWatch, i);

		if (watch->flags != msg->need.flags ||
		    watch->lookup_state != msg->need.lookup_state ||
		    watch->priority != msg->need.priority)
			continue;
		*out_pos = i;
		return TRUE;
	}
	return FALSE;
}

/* A view shows the fields of a need, and needs them again whenever they
 * go stale: a watched need is asked for now as any need is, so a view
 * which comes back to the key tries again what failed before */
static void
reduce_need_watch (const GsState *state,
		   const GsMsg   *msg,
		   GsPatch       *patch)
{
	GsNeedEntry *entry = patch_edit_request (patch, state, GS_REQUEST_NEED, msg->need.key);
	guint pos;

	if (need_entry_find_watch (entry, msg, &pos)) {
		g_array_index (entry->watches, GsNeedWatch, pos).n_watchers++;
	} else {
		GsNeedWatch watch = { msg->need.flags, msg->need.lookup_state, msg->need.priority, 1 };

		g_array_append_val (entry->watches, watch);
	}
	entry->n_watchers[need_priority_index (msg->need.priority)]++;
	need_ask (state, patch, msg->need.key, msg->need.flags,
		  msg->need.lookup_state, msg->need.priority, FALSE);
}

static void
reduce_need_unwatch (const GsState *state,
		     const GsMsg   *msg,
		     GsPatch       *patch)
{
	const GsNeedEntry *old = patch_lookup_request (patch, state, GS_REQUEST_NEED, msg->need.key);
	GsNeedEntry *entry;
	GsNeedWatch *watch;
	guint pos;

	if (old == NULL || !need_entry_find_watch (old, msg, &pos))
		return;
	entry = patch_edit_request (patch, state, GS_REQUEST_NEED, msg->need.key);
	watch = &g_array_index (entry->watches, GsNeedWatch, pos);
	if (--watch->n_watchers == 0)
		g_array_remove_index (entry->watches, pos);
	entry->n_watchers[need_priority_index (msg->need.priority)]--;
	prune_requests (state, patch);
}

static void
reduce_need (const GsState *state,
	     const GsMsg   *msg,
	     GsPatch       *patch)
{
	switch (msg->need.op) {
	case GS_NEED_OP_NEED:
		need_ask (state, patch, msg->need.key, msg->need.flags,
			  msg->need.lookup_state, msg->need.priority, FALSE);
		break;
	case GS_NEED_OP_WATCH:
		reduce_need_watch (state, msg, patch);
		break;
	case GS_NEED_OP_UNWATCH:
		reduce_need_unwatch (state, msg, patch);
		break;
	case GS_NEED_OP_DONE:
		reduce_need_done (state, msg, patch);
		break;
	default:
		g_assert_not_reached ();
	}
}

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

		/* only facts read after the operation settle it: older ones
		 * are dropped by the merge too */
		if (facts->install != NULL && facts->install->gen >= current.install)
			settle_awaiting_ops (state, facts, patch);
		if (merged == old)
			continue;

		/* a looked-up presence keeps the kept results live too, as an
		 * operation does: the end of an operation job which the store
		 * did not observe looks its apps up */
		if (merged->install != NULL &&
		    merged->install->provenance != GS_PROVENANCE_CARRIED &&
		    (old == NULL || old->install != merged->install))
			update_live_results_for_presence (state, patch, facts->key, merged->install->presence);
		patch_replace_record (state, patch, old, g_steal_pointer (&merged));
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

/* The live results, which operations and lookups keep up to date */
static gboolean
result_is_live (const gchar *query)
{
	return g_str_equal (query, GS_QUERY_INSTALLED) || g_str_equal (query, GS_QUERY_FOR_UPDATE);
}

/* Whether a load of @result was asked for or runs */
static gboolean
result_is_busy (const GsResultSet *result)
{
	return result->n_loading > 0 || result->requested;
}

/* Whether a load now could read other keys than @result has, at the
 * sums of the generations of every source @sums: one read before a change
 * of a generation it depends on (9.1) */
static gboolean
result_is_stale_at (const GsResultSet *result,
		    const GsGens      *sums)
{
	if (!result->loaded)
		return TRUE;
	if (result->gens.meta < sums->meta)
		return TRUE;
	return (result->deps & GS_SOURCE_CHANGED_INSTALL) && result->gens.install < sums->install;
}

/* Whether keys read at @gens are older than @than for @result: a change
 * between them could change them */
static gboolean
result_read_before (const GsResultSet *result,
		    const GsGens      *gens,
		    const GsGens      *than)
{
	if (gens->meta < than->meta)
		return TRUE;
	return (result->deps & GS_SOURCE_CHANGED_INSTALL) && gens->install < than->install;
}

static gboolean
record_is_installed (const GsAppRecord *record)
{
	return record != NULL && record->install != NULL &&
	       (record->install->presence == GS_APP_STATE_INSTALLED ||
		record->install->presence == GS_APP_STATE_UPDATABLE ||
		record->install->presence == GS_APP_STATE_UPDATABLE_LIVE);
}

/* The key of the duplicates @group a result lists: the first installed
 * one, in the order of priority, else the first, as the dedupe flags'
 * %GS_APP_LIST_FILTER_FLAG_PREFER_INSTALLED keeps it (9.1) */
static GRefString *
choose_duplicate (const GsState *state,
		  const GsPatch *patch,
		  GPtrArray     *group)
{
	for (guint i = 0; i < group->len; i++) {
		GRefString *key = g_ptr_array_index (group, i);

		if (record_is_installed (gs_patch_lookup_record (patch, state, key)))
			return key;
	}
	return g_ptr_array_index (group, 0);
}

/* Lists in @result, an unpublished copy, the duplicates the records
 * prefer now. Returns: whether its keys changed */
static gboolean
result_choose_duplicates (const GsState *state,
			  const GsPatch *patch,
			  GsResultSet   *result)
{
	g_autoptr(GPtrArray) keys = NULL;

	if (result->alternates == NULL)
		return FALSE;
	for (guint i = 0; i < result->keys->len; i++) {
		GRefString *key = g_ptr_array_index (result->keys, i);
		GPtrArray *group = g_hash_table_lookup (result->alternates, key);
		GRefString *chosen = (group != NULL) ? choose_duplicate (state, patch, group) : key;

		if (keys == NULL && chosen == key)
			continue;
		if (keys == NULL) {
			keys = g_ptr_array_new_full (result->keys->len, (GDestroyNotify) g_ref_string_release);
			for (guint j = 0; j < i; j++)
				g_ptr_array_add (keys, g_ref_string_acquire (g_ptr_array_index (result->keys, j)));
		}
		g_ptr_array_add (keys, g_ref_string_acquire (chosen));
	}
	if (keys == NULL)
		return FALSE;
	g_ptr_array_unref (result->keys);
	result->keys = g_steal_pointer (&keys);
	return TRUE;
}

/* The install state of @key changed: the results which list one of its
 * duplicates list the one the records prefer now, without a load (9.1) */
static void
rechoose_duplicates_of (const GsState *state,
			GsPatch       *patch,
			GRefString    *key)
{
	g_autoptr(GPtrArray) affected = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer query, value;

	g_hash_table_iter_init (&iter, state->results);
	while (g_hash_table_iter_next (&iter, &query, &value)) {
		const GsResultSet *result = value;

		if (!g_hash_table_contains (patch->results, query) &&
		    result->alternates != NULL && g_hash_table_contains (result->alternates, key))
			g_ptr_array_add (affected, value);
	}
	g_hash_table_iter_init (&iter, patch->results);
	while (g_hash_table_iter_next (&iter, &query, &value)) {
		const GsResultSet *result = value;

		if (value != &result_removed &&
		    result->alternates != NULL && g_hash_table_contains (result->alternates, key))
			g_ptr_array_add (affected, value);
	}

	for (guint i = 0; i < affected->len; i++) {
		GsResultSet *result = result_set_copy (g_ptr_array_index (affected, i));

		if (!result_choose_duplicates (state, patch, result)) {
			gs_result_set_unref (result);
			continue;
		}
		/* not a use: a change is not a reason to keep a result */
		g_hash_table_replace (patch->results, g_strdup (result->query), result);
	}
}

/* Whether the state may drop @result: no view watches it, nothing loads
 * it, and it is not live */
static gboolean
result_is_prunable (const GsResultSet *result)
{
	return gs_result_set_get_n_watchers (result) == 0 &&
	       !result_is_busy (result) &&
	       !result_is_live (result->query);
}

/* The highest priority a view watches @result with */
static GsQueryPriority
result_get_priority (const GsResultSet *result)
{
	for (gint i = GS_QUERY_PRIORITY_LAST - 1; i > 0; i--) {
		if (result->n_watchers[i] > 0)
			return (GsQueryPriority) i;
	}
	return GS_QUERY_PRIORITY_BACKGROUND;
}

/* Asks for a load of @result, an unpublished copy the patch will hold */
static void
patch_add_run_query (GsPatch     *patch,
		     GsResultSet *result)
{
	GsCommand *command = g_new0 (GsCommand, 1);

	command->type = GS_COMMAND_RUN_QUERY;
	command->query = g_strdup (result->query);
	command->query_priority = result_get_priority (result);
	g_ptr_array_add (patch->commands, command);
	result->requested = TRUE;
	result->requested_priority = command->query_priority;
	result->rerun = FALSE;
}

/* Asks for the records of @result, an unpublished copy the patch will
 * hold, whose last load posted its keys only: the runner posts them from
 * the objects that load noted, as the load would have, or loads it again.
 * It is busy meanwhile, so it is promoted once, and it is not asked for
 * again at a higher priority, as a promote does not wait in a queue. */
static void
patch_add_promote_query (GsPatch     *patch,
			 GsResultSet *result)
{
	GsCommand *command = g_new0 (GsCommand, 1);

	command->type = GS_COMMAND_PROMOTE_QUERY;
	command->query = g_strdup (result->query);
	command->query_priority = result_get_priority (result);
	g_ptr_array_add (patch->commands, command);
	result->requested = TRUE;
	result->requested_priority = GS_QUERY_PRIORITY_LAST - 1;
	result->rerun = FALSE;
}

/* Whether a view shows @result, which is current, from keys only, so that
 * it asks for its records */
static gboolean
result_wants_promote (const GsResultSet *result)
{
	return result->keys_only && !result_is_busy (result) &&
	       result_get_priority (result) > GS_QUERY_PRIORITY_BACKGROUND;
}

/* A load of @result ended: when a source changed while it ran, a watched
 * result which is still stale is loaded once more. A burst of changes
 * during a load so costs one more load, not one per change (9.5).
 * @loaded is whether the load returned keys: then a result which is still
 * stale, as one read before a change, is loaded again too; a failed load
 * is tried again only after a change. */
static void
result_load_ended (const GsState *state,
		   GsPatch       *patch,
		   GsResultSet   *result,
		   gboolean       loaded)
{
	GsGens sums;

	if (result_is_busy (result))
		return;
	patch_sum_gens (patch, state, &sums);
	if ((result->rerun || loaded) &&
	    gs_result_set_get_n_watchers (result) > 0 &&
	    result_is_stale_at (result, &sums))
		patch_add_run_query (patch, result);
	/* a prefetch which ended while a view already showed it */
	else if (loaded && result_wants_promote (result))
		patch_add_promote_query (patch, result);
	result->rerun = FALSE;
}

static guint64
patch_take_use (GsPatch       *patch,
		const GsState *state)
{
	guint64 use = (patch->next_use != 0) ? patch->next_use : state->next_use;

	patch->next_use = use + 1;
	return use;
}

/* Publishes @result (transfer full) in the patch, as used now. */
static void
patch_set_result (GsPatch       *patch,
		  const GsState *state,
		  GsResultSet   *result)
{
	result->last_used = patch_take_use (patch, state);
	g_hash_table_replace (patch->results, g_strdup (result->query), result);
}

static gint
compare_last_used (gconstpointer a,
		   gconstpointer b)
{
	const GsResultSet *ra = *(const GsResultSet * const *) a;
	const GsResultSet *rb = *(const GsResultSet * const *) b;

	return (ra->last_used > rb->last_used) - (ra->last_used < rb->last_used);
}

/* Keeps at most GS_STATE_MAX_UNWATCHED_RESULTS result sets which could be
 * dropped, dropping the least recently used, so that typing a long search
 * term does not grow the state without a bound. */
static void
prune_results (const GsState *state,
	       GsPatch       *patch)
{
	g_autoptr(GPtrArray) prunable = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer query, value;

	g_hash_table_iter_init (&iter, state->results);
	while (g_hash_table_iter_next (&iter, &query, &value)) {
		if (!g_hash_table_contains (patch->results, query) && result_is_prunable (value))
			g_ptr_array_add (prunable, value);
	}
	g_hash_table_iter_init (&iter, patch->results);
	while (g_hash_table_iter_next (&iter, &query, &value)) {
		if (value != &result_removed && result_is_prunable (value))
			g_ptr_array_add (prunable, value);
	}
	if (prunable->len <= GS_STATE_MAX_UNWATCHED_RESULTS)
		return;

	g_ptr_array_sort (prunable, compare_last_used);
	for (guint i = 0; i < prunable->len - GS_STATE_MAX_UNWATCHED_RESULTS; i++) {
		const GsResultSet *result = g_ptr_array_index (prunable, i);

		g_hash_table_replace (patch->results, g_strdup (result->query), &result_removed);
	}
}

static void
reduce_result (const GsState *state,
	       const GsMsg   *msg,
	       GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_result (patch, state, msg->result.query);
	GsResultSet *result;
	gboolean out_of_date = FALSE;
	GsGens sums;

	/* a result read before the one there is not newer, and one read
	 * before a change it could not see is out of date when it arrives:
	 * the keys there stay until the load after the change (9.5) */
	patch_sum_gens (patch, state, &sums);
	if (old != NULL && old->loaded &&
	    (result_read_before (old, &msg->gens, &old->gens) ||
	     result_read_before (old, &msg->gens, &sums)))
		out_of_date = TRUE;

	if (!out_of_date && old != NULL && old->loaded &&
	    msg->result.installed && msg->gens.install > old->gens.install)
		add_lookups_for_moved_keys (patch, old, msg);

	result = (old != NULL) ? result_set_copy (old) : result_set_new (msg->result.query, msg->result.installed);
	if (result->n_loading > 0)
		result->n_loading--;
	if (!out_of_date) {
		result->source = msg->source;
		result->gens = msg->gens;
		result->installed = msg->result.installed;
		g_ptr_array_unref (result->keys);
		result->keys = g_ptr_array_ref (msg->result.keys);
		result->truncated = msg->result.truncated;
		result->keys_only = msg->result.keys_only;
		result->size_peak = MAX (msg->result.size_peak, msg->result.keys->len);
		result->loaded = TRUE;
		result->failed = FALSE;
		g_clear_pointer (&result->alternates, g_hash_table_unref);
		g_clear_pointer (&result->candidates, g_ptr_array_unref);
		/* a result which depends on the install state is loaded
		 * again for its change anyway */
		if (msg->result.alternates != NULL && !(result->deps & GS_SOURCE_CHANGED_INSTALL)) {
			result->alternates = g_hash_table_ref (msg->result.alternates);
			result->candidates = g_ptr_array_ref (msg->result.candidates);
			result_choose_duplicates (state, patch, result);
		}
	}
	result_load_ended (state, patch, result, TRUE);
	patch_set_result (patch, state, result);
	prune_results (state, patch);
}

static void
reduce_result_started (const GsState *state,
		       const GsMsg   *msg,
		       GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_result (patch, state, msg->result.query);
	GsResultSet *result;

	result = (old != NULL) ? result_set_copy (old) : result_set_new (msg->result.query, msg->result.installed);
	result->n_loading++;
	/* the job a GS_COMMAND_RUN_QUERY asked for, or one which does its work */
	result->requested = FALSE;
	patch_set_result (patch, state, result);
}

static void
reduce_result_failed (const GsState *state,
		      const GsMsg   *msg,
		      GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_result (patch, state, msg->result.query);
	GsResultSet *result;

	if (old == NULL)
		return;
	result = result_set_copy (old);
	if (result->n_loading > 0)
		result->n_loading--;
	result->failed = TRUE;
	result_load_ended (state, patch, result, FALSE);
	patch_set_result (patch, state, result);
	prune_results (state, patch);
}

/* A view shows the result: it is loaded if it has no keys, or keys read
 * before a change, and no load runs (9.5). */
static void
reduce_watch (const GsState *state,
	      const GsMsg   *msg,
	      GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_result (patch, state, msg->watch.query);
	GsResultSet *result;
	GsGens sums;

	g_return_if_fail (msg->watch.priority < GS_QUERY_PRIORITY_LAST);

	result = (old != NULL) ? result_set_copy (old) : result_set_new (msg->watch.query, msg->watch.installed);
	result->n_watchers[msg->watch.priority]++;
	patch_sum_gens (patch, state, &sums);
	if (!result_is_busy (result) && result_is_stale_at (result, &sums))
		patch_add_run_query (patch, result);
	/* a load asked for at a lower priority, which has not started, as a
	 * prefetch queued behind the others: asked for again at the view's,
	 * which the runner takes out of its queue */
	else if (result->requested && result->n_loading == 0 &&
		 msg->watch.priority > result->requested_priority)
		patch_add_run_query (patch, result);
	/* a prefetch posted no records, which a view shows: shown, they
	 * are posted from the objects it noted */
	else if (result_wants_promote (result))
		patch_add_promote_query (patch, result);
	patch_set_result (patch, state, result);
}

/* The keys stay: they are what a view shows at once when it watches the
 * query again, until a load replaces them. */
static void
reduce_unwatch (const GsState *state,
		const GsMsg   *msg,
		GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_result (patch, state, msg->watch.query);
	GsResultSet *result;

	g_return_if_fail (msg->watch.priority < GS_QUERY_PRIORITY_LAST);

	if (old == NULL || old->n_watchers[msg->watch.priority] == 0)
		return;
	result = result_set_copy (old);
	result->n_watchers[msg->watch.priority]--;
	patch_set_result (patch, state, result);
	prune_results (state, patch);
}

/* Every watched result read before the change is loaded again, once a load
 * which runs has ended if there is one. */
static void
rerun_watched_results (const GsState *state,
		       GsPatch       *patch)
{
	g_autoptr(GPtrArray) stale = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer query, value;
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	g_hash_table_iter_init (&iter, state->results);
	while (g_hash_table_iter_next (&iter, &query, &value)) {
		if (!g_hash_table_contains (patch->results, query) &&
		    gs_result_set_get_n_watchers (value) > 0 &&
		    result_is_stale_at (value, &sums))
			g_ptr_array_add (stale, value);
	}
	g_hash_table_iter_init (&iter, patch->results);
	while (g_hash_table_iter_next (&iter, &query, &value)) {
		if (value != &result_removed &&
		    gs_result_set_get_n_watchers (value) > 0 &&
		    result_is_stale_at (value, &sums))
			g_ptr_array_add (stale, value);
	}

	for (guint i = 0; i < stale->len; i++) {
		const GsResultSet *old = g_ptr_array_index (stale, i);
		GsResultSet *result;

		if (result_is_busy (old) && old->rerun)
			continue;
		result = result_set_copy (old);
		if (result_is_busy (result))
			result->rerun = TRUE;
		else
			patch_add_run_query (patch, result);
		/* not a use: a change is not a reason to keep a result */
		g_hash_table_replace (patch->results, g_strdup (result->query), result);
	}
}

/* Keeps the membership of @key in the result of @query as an operation or
 * a lookup left it (ARCHITECTURE.md, 9.1): added if @member and @may_add,
 * removed if not @member. After an operation, whose change @before is the
 * sums of the generations from before, a result which was current then
 * holds what it changed, so a load dispatched before it is out of date
 * when it arrives. One which was stale then, as after another program's
 * change whose load still runs, stays stale, like
 * keep_live_result_current() keeps it: that load, out of date when it
 * arrives, is run again, and the other change is not lost. A lookup
 * (@before %NULL) changes the keys only. */
static void
set_live_membership (const GsState *state,
		     GsPatch       *patch,
		     const gchar   *query,
		     GRefString    *key,
		     gboolean       member,
		     gboolean       may_add,
		     const GsGens  *before)
{
	const GsResultSet *old = patch_lookup_result (patch, state, query);
	GsResultSet *result;
	gboolean has;
	gboolean changes;
	gboolean current;

	if (old == NULL || !old->loaded)
		return;

	has = g_ptr_array_find (old->keys, key, NULL);
	changes = has != member && (has || may_add);
	current = before != NULL && old->gens.install >= before->install;
	if (!changes && !current)
		return;

	result = result_set_copy (old);
	if (changes) {
		GPtrArray *keys = g_ptr_array_new_full (old->keys->len + 1, (GDestroyNotify) g_ref_string_release);

		for (guint i = 0; i < old->keys->len; i++) {
			GRefString *k = g_ptr_array_index (old->keys, i);

			if (k != key)
				g_ptr_array_add (keys, g_ref_string_acquire (k));
		}
		if (member)
			g_ptr_array_add (keys, g_ref_string_acquire (key));
		g_ptr_array_unref (result->keys);
		result->keys = keys;
	}
	if (current)
		result->gens.install = patch_sum_install (patch, state);
	g_hash_table_replace (patch->results, g_strdup (result->query), result);
}

static void
update_live_results_full (const GsState *state,
			  GsPatch       *patch,
			  GRefString    *key,
			  gboolean       installed,
			  gboolean       updatable,
			  const GsGens  *before)
{
	set_live_membership (state, patch, GS_QUERY_INSTALLED, key, installed, TRUE, before);
	/* an update found by an operation or a lookup is listed by the next load */
	set_live_membership (state, patch, GS_QUERY_FOR_UPDATE, key, updatable, FALSE, before);
}

static gboolean
presence_is_updatable (GsAppState presence)
{
	return presence == GS_APP_STATE_UPDATABLE || presence == GS_APP_STATE_UPDATABLE_LIVE;
}

/* A lookup found @key with @presence */
static void
update_live_results_for_presence (const GsState *state,
				  GsPatch       *patch,
				  GRefString    *key,
				  GsAppState     presence)
{
	gboolean updatable = presence_is_updatable (presence);

	update_live_results_full (state, patch, key,
				  updatable || presence == GS_APP_STATE_INSTALLED,
				  updatable, NULL);
}

/* An operation on @key ended with @presence (GS_APP_STATE_UNKNOWN if it
 * does not know, which only an uninstall leaves unknown); @before is the
 * sums of the generations before its change */
static void
update_live_results (const GsState     *state,
		     GsPatch           *patch,
		     const GsJobRecord *job,
		     GRefString        *key,
		     GsAppState         presence,
		     const GsGens      *before)
{
	gboolean updatable = presence_is_updatable (presence);

	if (presence == GS_APP_STATE_UNKNOWN && job->kind != GS_JOB_KIND_UNINSTALL)
		return;
	update_live_results_full (state, patch, key,
				  updatable || presence == GS_APP_STATE_INSTALLED,
				  updatable, before);
}

typedef struct {
	GsSourceId	 source;
	gboolean	 found;
} FindOperationData;

static void
find_operation_cb (const GsJobRecord *job,
		   gpointer           user_data)
{
	FindOperationData *data = user_data;

	if (!data->found && job->source == data->source && job_has_started_op (job))
		data->found = TRUE;
}

/* Whether @source runs an operation of the application which started,
 * not one which waits, or ran one whose job is not settled yet or whose
 * tail runs */
static gboolean
source_has_operation (const GsState *state,
		      const GsPatch *patch,
		      GsSourceId     source)
{
	FindOperationData data = { source, FALSE };
	GHashTableIter iter;
	gpointer id, value;

	g_hash_table_iter_init (&iter, patch->tails);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (GPOINTER_TO_UINT (value) == source + 1)
			return TRUE;
	}
	g_hash_table_iter_init (&iter, state->tails);
	while (g_hash_table_iter_next (&iter, &id, &value)) {
		if (!g_hash_table_contains (patch->tails, id) &&
		    GPOINTER_TO_UINT (value) == source + 1)
			return TRUE;
	}
	patch_foreach_job (patch, state, find_operation_cb, &data);
	return data.found;
}

/* Keeps the live result of @query current across a change of the
 * installation which an operation of the application made: the operation
 * applied it (update_live_results()), or the lookup of its app will, so a
 * load would read the same keys. A result which was not current before
 * the change, at @before, stays stale. */
static void
keep_live_result_current (const GsState *state,
			  GsPatch       *patch,
			  const gchar   *query,
			  const GsGens  *before)
{
	const GsResultSet *old = patch_lookup_result (patch, state, query);
	GsResultSet *result;
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	if (old == NULL || result_is_stale_at (old, before) || !result_is_stale_at (old, &sums))
		return;
	result = result_set_copy (old);
	result->gens = sums;
	g_hash_table_replace (patch->results, g_strdup (result->query), result);
}

static void
keep_live_results_current (const GsState *state,
			   GsPatch       *patch,
			   const GsGens  *before)
{
	keep_live_result_current (state, patch, GS_QUERY_INSTALLED, before);
	keep_live_result_current (state, patch, GS_QUERY_FOR_UPDATE, before);
}

/* A change of the installation which a source reports while it runs an
 * operation of the application is taken as the operation's own, which the
 * reducer applied to the live results when the operation reported its end
 * (JOB_OP_DONE, or the lookup at DONE_AWAITING_FACTS): they are not loaded
 * again for it. The metadata part of such a change, as a plugin's reload
 * carries both, is taken with it. A change of metadata alone, and any
 * change while no operation runs, as another program installing an app,
 * loads them again; the other watched results are loaded again either way. */
static void
reduce_source_changed (const GsState *state,
		       const GsMsg   *msg,
		       GsPatch       *patch)
{
	GsGens *gens = g_new0 (GsGens, 1);
	GsGens before;
	gboolean own = (msg->source_changed.what & GS_SOURCE_CHANGED_INSTALL) &&
		       source_has_operation (state, patch, msg->source_changed.cause);

	patch_sum_gens (patch, state, &before);
	gs_patch_get_gens (patch, state, msg->source, gens);
	if (msg->source_changed.what & GS_SOURCE_CHANGED_META)
		gens->meta++;
	if (msg->source_changed.what & GS_SOURCE_CHANGED_INSTALL)
		gens->install++;
	g_hash_table_replace (patch->gens, GUINT_TO_POINTER (msg->source), gens);
	if (own)
		keep_live_results_current (state, patch, &before);
	rerun_watched_results (state, patch);
	run_stale_loads (state, patch);
	if (msg->source_changed.what & GS_SOURCE_CHANGED_META)
		needs_meta_changed (state, patch);
}

/* ------------------------------------------------------------------------ */
/* a view's watched loads (ARCHITECTURE.md, 9.5) */

static const GsLoad *
patch_lookup_load (const GsPatch *patch,
		   const GsState *state,
		   const gchar   *key)
{
	const GsLoad *load = g_hash_table_lookup (patch->loads, key);

	if (load == &load_removed)
		return NULL;
	return (load != NULL) ? load : gs_state_lookup_load (state, key);
}

/* Publishes @load (transfer full) in the patch. */
static void
patch_set_load (GsPatch *patch,
		GsLoad  *load)
{
	g_hash_table_replace (patch->loads, g_strdup (load->key), load);
}

/* @load, an unpublished copy, starts a load now: what it reads is what the
 * sources hold as the patch leaves them. A view posts what it loads after
 * the plugins' caches reflect every change posted before, as a plugin
 * posts a change only then (5.3), so a later change makes it stale. */
static void
load_start (const GsState *state,
	    GsPatch       *patch,
	    GsLoad        *load)
{
	patch_sum_gens (patch, state, &load->started_gens);
	load->started_serial = load->serial;
	load->running = TRUE;
	load->forced = FALSE;
}

/* Asks for a load of @load, an unpublished copy, if a view waits for it,
 * it is stale and none runs: a change during a load is so loaded once the
 * load ended, however many there were. */
static void
load_maybe_run (const GsState *state,
		GsPatch       *patch,
		GsLoad        *load)
{
	GsCommand *command;
	GsGens sums;

	if (load->running || !(load->watched || load->forced))
		return;
	patch_sum_gens (patch, state, &sums);
	if (!load_is_stale_at (load, &sums))
		return;

	load_start (state, patch, load);
	command = g_new0 (GsCommand, 1);
	command->type = GS_COMMAND_RUN_LOAD;
	command->load = g_strdup (load->key);
	g_ptr_array_add (patch->commands, command);
}

/* The loads as the patch leaves them; the caller may replace each in the
 * patch once it read it */
static GPtrArray *
patch_collect_loads (const GsState *state,
		     const GsPatch *patch)
{
	GPtrArray *loads = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer key, value;

	g_hash_table_iter_init (&iter, state->loads);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		if (!g_hash_table_contains (patch->loads, key))
			g_ptr_array_add (loads, value);
	}
	g_hash_table_iter_init (&iter, patch->loads);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		if (value != &load_removed)
			g_ptr_array_add (loads, value);
	}
	return loads;
}

/* An operation on @subject ended: what the loads about it read changed,
 * whether or not a generation they read did */
static void
invalidate_subject_loads (const GsState *state,
			  GsPatch       *patch,
			  GRefString    *subject)
{
	g_autoptr(GPtrArray) loads = patch_collect_loads (state, patch);

	for (guint i = 0; i < loads->len; i++) {
		const GsLoad *old = g_ptr_array_index (loads, i);
		GsLoad *load;

		if (old->subject != subject)
			continue;
		load = load_copy (old);
		load->serial++;
		patch_set_load (patch, load);
	}
}

/* A generation changed, or an operation ended: every stale load a view
 * watches is loaded, once the load which runs ended if there is one */
static void
run_stale_loads (const GsState *state,
		 GsPatch       *patch)
{
	g_autoptr(GPtrArray) loads = patch_collect_loads (state, patch);
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	for (guint i = 0; i < loads->len; i++) {
		const GsLoad *old = g_ptr_array_index (loads, i);
		GsLoad *load;

		if (old->running || !(old->watched || old->forced) ||
		    !load_is_stale_at (old, &sums))
			continue;
		load = load_copy (old);
		load_maybe_run (state, patch, load);
		patch_set_load (patch, load);
	}
}

static void
reduce_load (const GsState *state,
	     const GsMsg   *msg,
	     GsPatch       *patch)
{
	const GsLoad *old = patch_lookup_load (patch, state, msg->load.key);
	GsLoad *load;

	/* what ends or leaves a load nobody added changes nothing */
	if (old == NULL &&
	    (msg->load.op == GS_LOAD_OP_UNWATCH ||
	     msg->load.op == GS_LOAD_OP_END ||
	     msg->load.op == GS_LOAD_OP_REMOVE))
		return;
	if (msg->load.op == GS_LOAD_OP_REMOVE) {
		g_hash_table_replace (patch->loads, g_strdup (msg->load.key), &load_removed);
		return;
	}

	load = (old != NULL) ? load_copy (old) : load_new (msg->load.key);
	switch (msg->load.op) {
	case GS_LOAD_OP_WATCH:
		load->watched = TRUE;
		load->deps = msg->load.deps;
		g_clear_pointer (&load->subject, g_ref_string_release);
		if (msg->load.subject != NULL)
			load->subject = g_ref_string_acquire (msg->load.subject);
		break;
	case GS_LOAD_OP_UNWATCH:
		load->watched = FALSE;
		break;
	case GS_LOAD_OP_INVALIDATE:
		load->serial++;
		if (msg->load.flag)
			load->forced = TRUE;
		break;
	case GS_LOAD_OP_BEGIN:
		load_start (state, patch, load);
		break;
	case GS_LOAD_OP_END:
		/* a declined load leaves it as it was; one which loaded
		 * read what the last load started read: a view which starts
		 * a load drops the one before */
		load->running = FALSE;
		if (msg->load.flag) {
			load->loaded = TRUE;
			load->gens = load->started_gens;
			load->loaded_serial = load->started_serial;
		}
		break;
	case GS_LOAD_OP_REMOVE:
	default:
		g_assert_not_reached ();
	}
	load_maybe_run (state, patch, load);
	patch_set_load (patch, load);
}

static GRefString *
patch_lookup_forward (const GsPatch *patch,
		      const GsState *state,
		      GRefString    *key)
{
	gpointer to = g_hash_table_lookup (patch->forwards, key);

	if (to == &forward_removed)
		return NULL;
	return (to != NULL) ? to : gs_state_lookup_forward (state, key);
}

/* An object the store holds moved to another key (ARCHITECTURE.md, 9.3):
 * the old key forwards to the new one, so its handle follows. The key an
 * object moved to last is the one it has, so it forwards nowhere; each
 * forward then points at a key without one when it is added, which keeps
 * the forwards free of cycles. A move to %NULL forgets the forward: the
 * store dropped the object of the old key, and with it the handle. */
static void
reduce_key_moved (const GsState *state,
		  const GsMsg   *msg,
		  GsPatch       *patch)
{
	GRefString *from = msg->moved.from;
	GRefString *to = msg->moved.to;

	if (from == to)
		return;
	if (to == NULL) {
		if (patch_lookup_forward (patch, state, from) != NULL)
			g_hash_table_replace (patch->forwards, g_ref_string_acquire (from), &forward_removed);
		return;
	}
	needs_key_moved (state, patch, from, to);
	if (patch_lookup_forward (patch, state, to) != NULL)
		g_hash_table_replace (patch->forwards, g_ref_string_acquire (to), &forward_removed);
	if (patch_lookup_forward (patch, state, from) != to)
		g_hash_table_replace (patch->forwards, g_ref_string_acquire (from), g_ref_string_acquire (to));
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
	case GS_MSG_RESULT_STARTED:
		reduce_result_started (state, msg, patch);
		break;
	case GS_MSG_RESULT_FAILED:
		reduce_result_failed (state, msg, patch);
		break;
	case GS_MSG_SOURCE_CHANGED:
		reduce_source_changed (state, msg, patch);
		break;
	case GS_MSG_INTENT:
		if (msg->intent.kind == GS_INTENT_CANCEL)
			reduce_cancel_intent (state, msg, patch);
		else
			reduce_operation_intent (state, msg, patch);
		break;
	case GS_MSG_JOB_OP_STARTED:
	case GS_MSG_JOB_PROGRESS:
	case GS_MSG_JOB_OP_FAILED:
		reduce_job_op (state, msg, patch);
		break;
	case GS_MSG_JOB_OP_DONE:
		reduce_job_op_done (state, msg, patch);
		break;
	case GS_MSG_JOB_FINISHED:
		reduce_job_finished (state, msg, patch);
		break;
	case GS_MSG_JOB_TAIL_ENDED:
		reduce_job_tail_ended (state, msg, patch);
		break;
	case GS_MSG_ENVIRONMENT:
		reduce_environment (state, msg, patch);
		break;
	case GS_MSG_NEED:
		reduce_need (state, msg, patch);
		break;
	case GS_MSG_WATCH:
		reduce_watch (state, msg, patch);
		break;
	case GS_MSG_UNWATCH:
		reduce_unwatch (state, msg, patch);
		break;
	case GS_MSG_LOAD:
		reduce_load (state, msg, patch);
		break;
	case GS_MSG_KEY_MOVED:
		reduce_key_moved (state, msg, patch);
		break;
	default:
		g_assert_not_reached ();
	}
}
