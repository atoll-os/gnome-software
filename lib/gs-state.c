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
	GArray		*sources;	/* (owned) (element-type GsGens), indexed by GsSourceId */
	GHashTable	*jobs;		/* (owned) guint64 id → (owned) GsJobRecord */
	GHashTable	*requests[GS_REQUEST_KIND_LAST];	/* (owned), per GsRequestKind:
					 * key → (owned) GsRequest, keyed by the
					 * request's own key */
	GHashTable	*op_ends;	/* (owned) GsSourceId → the last change request of any
					 * plugin when an operation job of the source whose
					 * operation started ended (reduce_job_finished()) */
	GHashTable	*upgrades;	/* (owned) (element-type GRefString) the keys of the distro
					 * upgrades downloaded (reduce_job_op_done()), until their
					 * presence changed otherwise (patch_replace_record()) */
	guint64		 next_job_id;
	guint64		 next_use;	/* the next GsRequest.last_used */
	guint64		 next_need_serial;	/* the next GsNeedRefine.serial */
	gboolean	 online;
	gboolean	 metered;
	gboolean	 shown;		/* a window shows the views (GS_MSG_SHOWN) */
	guint64		 version;	/* increases with every commit */
};

struct _GsPatch {
	GHashTable	*records;	/* (owned) GRefString key → (owned) GsAppRecord */
	GHashTable	*gens;		/* (owned) GsSourceId → (owned) GsGens */
	GHashTable	*jobs;		/* (owned) guint64 id → (owned) GsJobRecord, or job_removed */
	GHashTable	*requests[GS_REQUEST_KIND_LAST];	/* (owned), per GsRequestKind:
					 * (owned) GRefString key → (owned) GsRequest,
					 * or &request_removed */
	GHashTable	*asked[GS_REQUEST_KIND_LAST];	/* (owned), per GsRequestKind:
					 * (owned) GRefString key → (unowned) GsCommand,
					 * what the batch asks for a request, until it is
					 * committed: a second ask merges into it
					 * (patch_find_asked()) */
	GHashTable	*op_ends;	/* (owned) GsSourceId → change request, or NULL to remove it */
	GHashTable	*upgrades;	/* (owned) GRefString key → whether its upgrade is downloaded */
	guint64		 next_job_id;	/* 0 if unchanged */
	guint64		 next_use;	/* 0 if unchanged */
	guint64		 next_need_serial;	/* 0 if unchanged */
	gint		 online;	/* -1 if unchanged */
	gint		 metered;	/* -1 if unchanged */
	gint		 shown;		/* -1 if unchanged */
	GHashTable	*forget;	/* (owned) GRefString set: records to drop, unless
					 * the patch replaces them (GS_MSG_FORGET) */
	gboolean	 prune;		/* whether the commit prunes the requests first
					 * (prune_requests()) */
	GPtrArray	*icons;		/* (owned) (element-type GRefString), of GS_MSG_ICON_READY */
	GPtrArray	*ended;		/* (owned) (nullable) (element-type GsJobEnd), of
					 * GS_MSG_JOB_FINISHED; %NULL while none ended */
	GArray		*refused;	/* (owned) (nullable) (element-type guint64), of
					 * GS_MSG_INTENT; %NULL while none was refused */
	GHashTable	*icons_seen;	/* (unowned) GRefString set of @icons */
	GPtrArray	*commands;	/* (owned) (element-type GsCommand) */
};

/* The value of a job the patch removes. */
static GsJobRecord job_removed;

/* The value of a request the patch removes. */
static GsRequest request_removed;

static gpointer
job_id_key (guint64 id)
{
	return g_memdup2 (&id, sizeof (id));
}

/* ------------------------------------------------------------------------ */
/* requests (ARCHITECTURE.md, 6.7) */

static gboolean result_is_live (const gchar *query);
static void prune_requests (const GsState *state,
			    GsPatch       *patch);
static GPtrArray *patch_collect_requests (const GsState *state,
					  const GsPatch *patch,
					  GsRequestKind  kind);

static GsRequest *
request_new (GsRequestKind  kind,
	     GRefString    *key)
{
	GsRequest *request = g_new0 (GsRequest, 1);

	g_atomic_ref_count_init (&request->ref_count);
	request->kind = kind;
	request->key = g_ref_string_acquire (key);
	switch (kind) {
	case GS_REQUEST_QUERY:
		request->deps = gs_query_get_deps (key);
		request->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
		break;
	case GS_REQUEST_NEED:
		request->running = g_array_new (FALSE, FALSE, sizeof (GsNeedRefine));
		request->watches = g_array_new (FALSE, FALSE, sizeof (GsNeedWatch));
		request->owns_running = TRUE;
		request->owns_watches = TRUE;
		break;
	case GS_REQUEST_LOAD:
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
	case GS_REQUEST_QUERY:
		/* its keys, alternates and candidates are never modified */
		g_ptr_array_ref (request->keys);
		if (request->alternates != NULL)
			g_hash_table_ref (request->alternates);
		if (request->candidates != NULL)
			g_ptr_array_ref (request->candidates);
		break;
	case GS_REQUEST_NEED:
		/* shared until the copy changes them (need_entry_edit_running()) */
		g_array_ref (request->running);
		g_array_ref (request->watches);
		request->owns_running = FALSE;
		request->owns_watches = FALSE;
		break;
	case GS_REQUEST_LOAD:
		if (request->subject != NULL)
			g_ref_string_acquire (request->subject);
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
	case GS_REQUEST_QUERY:
		g_ptr_array_unref (request->keys);
		g_clear_pointer (&request->alternates, g_hash_table_unref);
		g_clear_pointer (&request->candidates, g_ptr_array_unref);
		break;
	case GS_REQUEST_NEED:
		g_array_unref (request->running);
		g_array_unref (request->watches);
		break;
	case GS_REQUEST_LOAD:
		g_clear_pointer (&request->subject, g_ref_string_release);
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

/**
 * gs_request_get_n_watchers:
 * @request: a request
 *
 * Returns: how many views watch @request, at any priority; for a need
 *   entry, how many different needs of it views watch
 */
guint
gs_request_get_n_watchers (const GsRequest *request)
{
	guint n = 0;

	if (request->kind == GS_REQUEST_NEED)
		return request->watches->len;
	for (guint i = 0; i < GS_QUERY_PRIORITY_LAST; i++)
		n += request->n_watchers[i];
	return n;
}

/* Whether something asked for for @request has not ended */
static gboolean
request_is_busy (const GsRequest *request)
{
	if (request->kind == GS_REQUEST_NEED)
		return request->running->len > 0;
	return request->n_running > 0 || request->requested;
}

/* Whether a view waits for @request, or it was invalidated to be asked
 * for anyway */
static gboolean
request_is_wanted (const GsRequest *request)
{
	return gs_request_get_n_watchers (request) > 0 || request->forced;
}

/* Whether an answer read at @gens is older than @than for a request which
 * depends on @deps: a change between them could change it */
static gboolean
gens_read_before (GsSourceChanged  deps,
		  const GsGens    *gens,
		  const GsGens    *than)
{
	if ((deps & GS_SOURCE_CHANGED_META) && gens->meta < than->meta)
		return TRUE;
	return (deps & GS_SOURCE_CHANGED_INSTALL) && gens->install < than->install;
}

/* Whether asking for @request now could answer otherwise than its last
 * answer did, at the sums of the generations of every source @sums: it was
 * never answered, or read before a change it depends on (9.1), or what it
 * reads changed otherwise since (#GsRequest:serial) */
static gboolean
request_is_stale_at (const GsRequest *request,
		     const GsGens    *sums)
{
	return !request->loaded || request->answered_serial < request->serial ||
	       gens_read_before (request->deps, &request->gens, sums);
}

/* Whether the state may drop @request: no view watches it, nothing runs
 * for it, and its kind keeps nothing of it: a need entry keeps a failure,
 * and fields read which are not stale */
static gboolean
request_is_prunable (const GsRequest *request)
{
	if (gs_request_get_n_watchers (request) > 0 || request_is_busy (request))
		return FALSE;
	switch (request->kind) {
	case GS_REQUEST_QUERY:
		return !result_is_live (request->key);
	case GS_REQUEST_LOAD:
		/* the view removes it */
		return FALSE;
	case GS_REQUEST_NEED:
		return request->failed_fields == 0 && (request->stale || request->answered == 0);
	default:
		g_assert_not_reached ();
	}
}

/* How many prunable requests of @kind the state keeps, the least recently
 * used dropped first: while no window is shown none, as nothing will show
 * them before the window is opened again */
static guint
request_kind_keeps (GsRequestKind kind,
		    gboolean      shown)
{
	return (kind == GS_REQUEST_QUERY && shown) ? GS_STATE_MAX_UNWATCHED_RESULTS : 0;
}

/* The fields of a refine which runs for @entry */
static GsPluginRefineRequireFlags
need_entry_get_pending (const GsNeedEntry *entry)
{
	GsPluginRefineRequireFlags pending = 0;

	for (guint i = 0; i < entry->running->len; i++)
		pending |= g_array_index (entry->running, GsNeedRefine, i).flags;
	return pending;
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
	GsPluginRefineRequireFlags pending;

	if (entry == NULL)
		return GS_NEED_STATUS_NEVER;

	missing = flags & ~(entry->stale ? 0 : entry->answered);
	if (missing == 0)
		return GS_NEED_STATUS_READY;

	pending = need_entry_get_pending (entry);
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

/**
 * gs_result_set_get_status:
 * @result: a result set
 *
 * Returns: what a view of @result shows (ARCHITECTURE.md, 9.5)
 */
GsResultStatus
gs_result_set_get_status (const GsResultSet *result)
{
	if (request_is_busy (result))
		return result->loaded ? GS_RESULT_STATUS_REFRESHING : GS_RESULT_STATUS_LOADING;
	return result->failed ? GS_RESULT_STATUS_FAILED : GS_RESULT_STATUS_READY;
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
 * gs_request_is_stale:
 * @request: a request
 * @state: the state
 *
 * Returns: whether @request was never answered, or a run now could answer
 *   otherwise than its last one did: it read before the current generation
 *   of a source it depends on (#GsRequest:deps), or what it reads changed
 *   otherwise since
 */
gboolean
gs_request_is_stale (const GsRequest *request,
		     const GsState   *state)
{
	GsGens sums;

	gs_state_sum_gens (state, &sums);
	return request_is_stale_at (request, &sums);
}

/**
 * gs_result_set_is_stale:
 * @result: a result set
 * @state: the state
 *
 * Returns: gs_request_is_stale() of @result
 */
gboolean
gs_result_set_is_stale (const GsResultSet *result,
			const GsState     *state)
{
	return gs_request_is_stale (result, state);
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
	g_free (command);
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
	state->sources = g_array_new (FALSE, TRUE, sizeof (GsGens));
	state->jobs = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, job_value_free);
	for (guint i = 0; i < GS_REQUEST_KIND_LAST; i++)
		state->requests[i] = g_hash_table_new_full (g_str_hash, g_str_equal, NULL,
							    (GDestroyNotify) gs_request_unref);
	state->op_ends = g_hash_table_new (g_direct_hash, g_direct_equal);
	state->upgrades = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						 (GDestroyNotify) g_ref_string_release, NULL);
	state->next_job_id = 1;
	state->next_use = 1;
	state->next_need_serial = 1;
	state->online = TRUE;
	state->shown = TRUE;
	return state;
}

void
gs_state_free (GsState *state)
{
	g_hash_table_unref (state->records);
	g_array_unref (state->sources);
	g_hash_table_unref (state->jobs);
	for (guint i = 0; i < GS_REQUEST_KIND_LAST; i++)
		g_hash_table_unref (state->requests[i]);
	g_hash_table_unref (state->op_ends);
	g_hash_table_unref (state->upgrades);
	g_free (state);
}

const GsAppRecord *
gs_state_lookup_record (const GsState *state,
			GRefString    *key)
{
	return g_hash_table_lookup (state->records, key);
}

/* The request of @kind and @key, or %NULL if none asked for it, or the
 * state dropped it */
static const GsRequest *
state_lookup_request (const GsState *state,
		      GsRequestKind  kind,
		      const gchar   *key)
{
	if (key == NULL)
		return NULL;
	return g_hash_table_lookup (state->requests[kind], key);
}

const GsResultSet *
gs_state_lookup_result (const GsState *state,
			const gchar   *query)
{
	return state_lookup_request (state, GS_REQUEST_QUERY, query);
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
	return state_lookup_request (state, GS_REQUEST_NEED, key);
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
	return state_lookup_request (state, GS_REQUEST_LOAD, key);
}

/**
 * gs_state_load_is_running:
 * @state: the state
 * @key: (nullable): a watched load's key
 *
 * Returns: whether a load of @key was asked for, and did not end
 */
gboolean
gs_state_load_is_running (const GsState *state,
			  const gchar   *key)
{
	const GsLoad *load = gs_state_lookup_load (state, key);

	return load != NULL && request_is_busy (load);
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
	gs_gens_array_get (state->sources, source, out_gens);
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

/**
 * gs_state_get_n_requests:
 * @state: the state
 * @kind: a kind of request
 *
 * Returns: how many requests of @kind the state keeps
 */
guint
gs_state_get_n_requests (const GsState *state,
			 GsRequestKind  kind)
{
	return g_hash_table_size (state->requests[kind]);
}

guint64
gs_state_get_version (const GsState *state)
{
	return state->version;
}

/**
 * gs_state_get_shown:
 * @state: the state
 *
 * Whether a window shows the views (%GS_MSG_SHOWN).
 *
 * Returns: %TRUE if it does
 */
gboolean
gs_state_get_shown (const GsState *state)
{
	return state->shown;
}

guint
gs_state_get_n_records (const GsState *state)
{
	return g_hash_table_size (state->records);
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

/* Names @key in @changes once; @seen holds the keys it names */
static void
changeset_add_key (GsChangeset *changes,
		   GHashTable  *seen,
		   GRefString  *key)
{
	if (!g_hash_table_add (seen, key))
		return;
	g_ptr_array_add (changes->keys, g_ref_string_acquire (key));
}

/* Whether @a and @b, need entries of one key, show the same status for
 * any fields (gs_need_entry_get_status()): one differing only in what
 * counts its watches changes nothing a handle shows */
static gboolean
need_entry_shows_same (const GsNeedEntry *a,
		       const GsNeedEntry *b)
{
	return a->answered == b->answered &&
	       a->ever == b->ever &&
	       a->failed_fields == b->failed_fields &&
	       a->stale == b->stale &&
	       need_entry_get_pending (a) == need_entry_get_pending (b);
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
	g_autoptr(GHashTable) keys_seen = g_hash_table_new (g_direct_hash, g_direct_equal);
	GHashTableIter iter;
	gpointer k, v;

	/* what the batch no longer keeps goes once, after its last message */
	if (patch->prune)
		prune_requests (state, patch);
	patch->prune = FALSE;

	changes->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	changes->sources = g_array_new (FALSE, FALSE, sizeof (GsSourceId));
	for (guint i = 0; i < GS_REQUEST_KIND_LAST; i++)
		changes->requests[i] = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	/* the patch's list is handed over whole; the patch starts a new one */
	changes->icons = g_steal_pointer (&patch->icons);
	patch->icons = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	changes->ended = g_steal_pointer (&patch->ended);
	changes->refused = g_steal_pointer (&patch->refused);
	g_hash_table_remove_all (patch->icons_seen);

	g_hash_table_iter_init (&iter, patch->records);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		g_hash_table_replace (state->records, g_ref_string_acquire (k), gs_app_record_ref (v));
		changeset_add_key (changes, keys_seen, k);
	}
	/* no handle shows a forgotten record, so no handle is told */
	g_hash_table_iter_init (&iter, patch->forget);
	while (g_hash_table_iter_next (&iter, &k, NULL)) {
		if (!g_hash_table_contains (patch->records, k))
			g_hash_table_remove (state->records, k);
	}
	g_hash_table_remove_all (patch->forget);
	g_hash_table_remove_all (patch->records);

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

		for (guint i = 0; job != NULL && i < job->keys->len; i++)
			changeset_add_key (changes, keys_seen, g_ptr_array_index (job->keys, i));
		if (job != NULL && (v == &job_removed || !g_hash_table_contains (state->jobs, k)))
			changes->job_kinds |= 1u << job->kind;
		if (v == &job_removed)
			g_hash_table_remove (state->jobs, k);
		else
			g_hash_table_replace (state->jobs, job_id_key (*(guint64 *) k), gs_job_record_ref (v));
	}
	g_hash_table_remove_all (patch->jobs);

	for (GsRequestKind kind = 0; kind < GS_REQUEST_KIND_LAST; kind++) {
		g_hash_table_iter_init (&iter, patch->requests[kind]);
		while (g_hash_table_iter_next (&iter, &k, &v)) {
			const GsRequest *old = g_hash_table_lookup (state->requests[kind], k);
			gboolean shown = kind == GS_REQUEST_NEED &&
					 (old == NULL || v == &request_removed || !need_entry_shows_same (old, v));

			/* the handle of a key shows the status of its needs */
			if (shown)
				changeset_add_key (changes, keys_seen, k);
			if (v == &request_removed)
				g_hash_table_remove (state->requests[kind], k);
			else
				g_hash_table_replace (state->requests[kind], ((GsRequest *) v)->key, gs_request_ref (v));
			g_ptr_array_add (changes->requests[kind], g_ref_string_acquire (k));
		}
		g_hash_table_remove_all (patch->requests[kind]);
		/* what the batch asked for is handed out with this commit's
		 * commands: a later batch asks for its own */
		g_hash_table_remove_all (patch->asked[kind]);
	}

	/* the end of an operation changes nothing a view shows */
	g_hash_table_iter_init (&iter, patch->op_ends);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		if (v == NULL)
			g_hash_table_remove (state->op_ends, k);
		else
			g_hash_table_replace (state->op_ends, k, v);
	}
	g_hash_table_remove_all (patch->op_ends);

	/* and neither does the mark of a downloaded upgrade */
	g_hash_table_iter_init (&iter, patch->upgrades);
	while (g_hash_table_iter_next (&iter, &k, &v)) {
		if (GPOINTER_TO_INT (v))
			g_hash_table_add (state->upgrades, g_ref_string_acquire (k));
		else
			g_hash_table_remove (state->upgrades, k);
	}
	g_hash_table_remove_all (patch->upgrades);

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
	if (patch->shown >= 0)
		state->shown = patch->shown;
	patch->shown = -1;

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
	return gs_changeset_has_request (changes, GS_REQUEST_QUERY, query);
}

/**
 * gs_changeset_has_request:
 * @changes: what a commit changed
 * @kind: a kind of request
 * @key: (nullable): its key
 *
 * Returns: whether the commit replaced or removed the request
 */
gboolean
gs_changeset_has_request (const GsChangeset *changes,
			  GsRequestKind      kind,
			  const gchar       *key)
{
	if (key == NULL)
		return FALSE;
	for (guint i = 0; i < changes->requests[kind]->len; i++) {
		if (g_str_equal (g_ptr_array_index (changes->requests[kind], i), key))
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
	return gs_changeset_has_request (changes, GS_REQUEST_LOAD, key);
}

void
gs_changeset_free (GsChangeset *changes)
{
	for (guint i = 0; i < GS_REQUEST_KIND_LAST; i++)
		g_ptr_array_unref (changes->requests[i]);
	g_ptr_array_unref (changes->icons);
	g_clear_pointer (&changes->ended, g_ptr_array_unref);
	g_clear_pointer (&changes->refused, g_array_unref);
	g_ptr_array_unref (changes->keys);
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
	patch->gens = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
	patch->jobs = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, job_value_free);
	for (guint i = 0; i < GS_REQUEST_KIND_LAST; i++) {
		patch->requests[i] = g_hash_table_new_full (g_str_hash, g_str_equal,
							    (GDestroyNotify) g_ref_string_release,
							    request_value_free);
		patch->asked[i] = g_hash_table_new_full (g_str_hash, g_str_equal,
							 (GDestroyNotify) g_ref_string_release, NULL);
	}
	patch->op_ends = g_hash_table_new (g_direct_hash, g_direct_equal);
	patch->upgrades = g_hash_table_new_full (g_direct_hash, g_direct_equal,
						 (GDestroyNotify) g_ref_string_release, NULL);
	patch->online = -1;
	patch->metered = -1;
	patch->shown = -1;
	patch->forget = g_hash_table_new_full (g_direct_hash, g_direct_equal,
					       (GDestroyNotify) g_ref_string_release, NULL);
	patch->icons = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	patch->icons_seen = g_hash_table_new (g_direct_hash, g_direct_equal);
	patch->commands = g_ptr_array_new_with_free_func ((GDestroyNotify) command_free);
	return patch;
}

void
gs_patch_free (GsPatch *patch)
{
	g_hash_table_unref (patch->records);
	g_hash_table_unref (patch->forget);
	g_hash_table_unref (patch->gens);
	g_hash_table_unref (patch->jobs);
	for (guint i = 0; i < GS_REQUEST_KIND_LAST; i++) {
		g_hash_table_unref (patch->requests[i]);
		g_hash_table_unref (patch->asked[i]);
	}
	g_hash_table_unref (patch->op_ends);
	g_hash_table_unref (patch->upgrades);
	g_ptr_array_unref (patch->icons);
	g_clear_pointer (&patch->ended, g_ptr_array_unref);
	g_clear_pointer (&patch->refused, g_array_unref);
	g_hash_table_unref (patch->icons_seen);
	g_ptr_array_unref (patch->commands);
	g_free (patch);
}

const GsAppRecord *
gs_patch_lookup_record (const GsPatch *patch,
			const GsState *state,
			GRefString    *key)
{
	const GsAppRecord *record = g_hash_table_lookup (patch->records, key);

	if (record != NULL)
		return record;
	if (g_hash_table_contains (patch->forget, key))
		return NULL;
	return gs_state_lookup_record (state, key);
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

/* Increases the generations @what of @source in @patch.
 *
 * Returns: (transfer none): the generations of @source the patch holds now */
static const GsGens *
patch_bump_gens (GsPatch         *patch,
		 const GsState   *state,
		 GsSourceId       source,
		 GsSourceChanged  what)
{
	GsGens *gens = g_new0 (GsGens, 1);

	gs_patch_get_gens (patch, state, source, gens);
	if (what & GS_SOURCE_CHANGED_META)
		gens->meta++;
	if (what & GS_SOURCE_CHANGED_INSTALL)
		gens->install++;
	g_hash_table_replace (patch->gens, GUINT_TO_POINTER (source), gens);
	return gens;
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
/* Whether @key holds a distro upgrade whose download ended, as the patch
 * leaves it (ARCHITECTURE.md, 8.4) */
static gboolean
patch_upgrade_is_downloaded (const GsPatch *patch,
			     const GsState *state,
			     GRefString    *key)
{
	gpointer value;

	if (g_hash_table_lookup_extended (patch->upgrades, key, NULL, &value))
		return GPOINTER_TO_INT (value);
	return g_hash_table_contains (state->upgrades, key);
}

static void
patch_set_upgrade_downloaded (GsPatch       *patch,
			      const GsState *state,
			      GRefString    *key,
			      gboolean       downloaded)
{
	if (patch_upgrade_is_downloaded (patch, state, key) == downloaded)
		return;
	g_hash_table_replace (patch->upgrades, g_ref_string_acquire (key), GINT_TO_POINTER (downloaded));
}

static void
patch_replace_record (const GsState     *state,
		      GsPatch           *patch,
		      const GsAppRecord *old,
		      GsAppRecord       *record)
{
	gboolean was_installed = record_is_installed (old);
	GRefString *key = record->key;

	/* a downloaded upgrade is one while it is updatable: a trigger, a
	 * reset or a lookup which found it available ends it */
	if (record->install == NULL || record->install->presence != GS_APP_STATE_UPDATABLE)
		patch_set_upgrade_downloaded (patch, state, key, FALSE);
	patch_set_record (patch, record);
	if (record_is_installed (record) != was_installed)
		rechoose_duplicates_of (state, patch, key);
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

static GsCommand *
patch_add_command (GsPatch       *patch,
		   GsCommandType  type,
		   GRefString    *key,
		   guint64        job_id)
{
	GsCommand *command = g_new0 (GsCommand, 1);

	command->type = type;
	command->key = (key != NULL) ? g_ref_string_acquire (key) : NULL;
	command->job_id = job_id;
	g_ptr_array_add (patch->commands, command);
	return command;
}

/* Whether the batch asks for a lookup of @key already */
static gboolean
patch_asks_lookup (const GsPatch *patch,
		   GRefString    *key)
{
	for (guint i = 0; i < patch->commands->len; i++) {
		const GsCommand *command = g_ptr_array_index (patch->commands, i);

		if (command->type == GS_COMMAND_LOOKUP_STATE && command->key == key)
			return TRUE;
	}
	return FALSE;
}

static gboolean
patch_get_shown (const GsPatch *patch,
		 const GsState *state)
{
	return (patch->shown >= 0) ? patch->shown : state->shown;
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

/* The id of the job @msg, an operation intent, makes: the one the store
 * chose when it was posted, or the next one if it chose none */
static guint64
patch_take_job_id (GsPatch       *patch,
		   const GsState *state,
		   const GsMsg   *msg)
{
	guint64 next = (patch->next_job_id != 0) ? patch->next_job_id : state->next_job_id;
	guint64 id = (msg->intent.job_id != 0) ? msg->intent.job_id : next;

	patch->next_job_id = MAX (next, id + 1);
	return id;
}

/* @msg, an operation intent, makes no job: the views which posted it learn
 * so from the commit by the id the store chose for it */
static void
patch_refuse_intent (GsPatch     *patch,
		     const GsMsg *msg)
{
	if (msg->intent.job_id == 0)
		return;
	if (patch->refused == NULL)
		patch->refused = g_array_new (FALSE, FALSE, sizeof (guint64));
	g_array_append_val (patch->refused, msg->intent.job_id);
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
		patch_add_command (patch, GS_COMMAND_RUN_JOB, NULL, job->id);
		patch_set_job (patch, job);
	}
	if (offline->len > 0)
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, NULL, 0);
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
		patch_add_command (patch, GS_COMMAND_CANCEL_JOB, NULL, queued->id);
		patch_set_job (patch, job);
		return TRUE;
	}

	if (queued->status != GS_JOB_QUEUED_OFFLINE && queued->status != GS_JOB_WAITING)
		return FALSE;

	if (queued->status == GS_JOB_QUEUED_OFFLINE)
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, NULL, 0);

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

	if (asked == NULL) {
		patch_refuse_intent (patch, msg);
		return;
	}

	switch (msg->intent.kind) {
	case GS_INTENT_INSTALL:
		kind = GS_JOB_KIND_INSTALL;
		break;
	case GS_INTENT_UNINSTALL:
		kind = GS_JOB_KIND_UNINSTALL;
		break;
	case GS_INTENT_DOWNLOAD_UPGRADE:
		kind = GS_JOB_KIND_UPGRADE_DOWNLOAD;
		break;
	case GS_INTENT_DOWNLOAD_UPDATES:
		kind = GS_JOB_KIND_UPDATE_DOWNLOAD;
		break;
	case GS_INTENT_TRIGGER_UPGRADE:
		kind = GS_JOB_KIND_UPGRADE_TRIGGER;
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
	if (keys->len == 0) {
		patch_refuse_intent (patch, msg);
		return;
	}

	/* the plugin runs the operations on one installation one at a time,
	 * as its long running worker always did, while the rest of a job, such
	 * as refining its apps, overlaps the next: so a job runs at once, and
	 * its operation shows as pending until the plugin starts it */
	if (kind == GS_JOB_KIND_INSTALL && !patch_get_online (patch, state))
		status = GS_JOB_QUEUED_OFFLINE;
	else
		status = GS_JOB_RUNNING;

	job = gs_job_record_new (patch_take_job_id (patch, state, msg), kind, status, source, keys);
	if (status == GS_JOB_QUEUED_OFFLINE)
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, NULL, 0);
	else if (status == GS_JOB_RUNNING)
		patch_add_command (patch, GS_COMMAND_RUN_JOB, NULL, job->id);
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
		patch_add_command (patch, GS_COMMAND_PERSIST_OFFLINE_QUEUE, NULL, 0);
		patch_remove_job (patch, old->id);
		break;
	case GS_JOB_WAITING:
		patch_remove_job (patch, old->id);
		break;
	case GS_JOB_RUNNING:
		job = gs_job_record_copy (old);
		job->status = GS_JOB_CANCELLING;
		patch_add_command (patch, GS_COMMAND_CANCEL_JOB, NULL, old->id);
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

static void update_live_results (const GsState *state,
				 GsPatch       *patch,
				 GRefString    *key,
				 GsAppState     presence,
				 const GsGens  *before);
static void keep_live_results_current (const GsState *state,
				       GsPatch       *patch,
				       const GsGens  *before);
static void requests_invalidated (const GsState *state,
				  GsPatch       *patch,
				  GRefString    *subject);
static void rerun_stale_requests (const GsState *state,
				  GsPatch       *patch,
				  guint          kinds);

/* Merges @install, as an operation reports it, with @presence, into the
 * record of @key at the generations @gens of @source */
static void
patch_report_install (const GsState      *state,
		      GsPatch            *patch,
		      const GsAppRecord  *old,
		      GRefString         *key,
		      AsComponentKind     kind,
		      GsSourceId          source,
		      const GsAppInstall *from,
		      GsAppState          presence,
		      const GsGens       *gens)
{
	GsAppInstall *install = gs_app_install_new (gens->install, GS_PROVENANCE_OPERATION, presence);
	g_autoptr(GsAppFacts) reported = NULL;
	g_autoptr(GsAppRecord) merged = NULL;

	if (from->version != NULL)
		install->version = g_ref_string_acquire (from->version);
	if (from->update_version != NULL)
		install->update_version = g_ref_string_acquire (from->update_version);
	install->urgency = from->urgency;
	install->size_installed = from->size_installed;
	install->size_download = from->size_download;
	install->size_user_data = from->size_user_data;
	install->size_cache_data = from->size_cache_data;
	install->size_download_dependencies_type = from->size_download_dependencies_type;
	install->size_download_dependencies = from->size_download_dependencies;
	reported = gs_app_facts_new (key, kind, 0, NULL, install);
	reported->source = source;
	merged = gs_app_record_merge (old, reported, gens);
	if (merged != old)
		patch_replace_record (state, patch, old, g_steal_pointer (&merged));
}

static void
reduce_job_op_done (const GsState *state,
		    const GsMsg   *msg,
		    GsPatch       *patch)
{
	g_autoptr(GsJobRecord) job = NULL;
	const GsAppFacts *facts = msg->job.facts;
	const GsGens *gens;
	GsGens before;
	GsOpState op;

	job = copy_job_for_op (state, msg, patch, &op);
	if (job == NULL)
		return;

	/* the end of a download is what makes a distro upgrade downloaded,
	 * and the end of the preparation of its install what makes it no
	 * longer a download to reset (8.4); a cancelled one changes neither,
	 * the presence it reports decides */
	if (job->status != GS_JOB_CANCELLING) {
		if (job->kind == GS_JOB_KIND_UPGRADE_DOWNLOAD)
			patch_set_upgrade_downloaded (patch, state, msg->job.key, TRUE);
		else if (job->kind == GS_JOB_KIND_UPGRADE_TRIGGER)
			patch_set_upgrade_downloaded (patch, state, msg->job.key, FALSE);
	}

	/* the operation changed the installation */
	patch_sum_gens (patch, state, &before);
	gens = patch_bump_gens (patch, state, job->source, GS_SOURCE_CHANGED_INSTALL);

	if (facts != NULL && facts->install != NULL) {
		/* what the operation reported, at the new generation */
		const GsAppRecord *old = gs_patch_lookup_record (patch, state, msg->job.key);

		patch_report_install (state, patch, old, msg->job.key, facts->kind, job->source,
				      facts->install, facts->install->presence, gens);
		op.status = GS_OP_DONE;
		/* a download, or anything done to a distro upgrade, which is
		 * no app of the installation, changes no app's membership:
		 * the results hold what they held, and stay current if they
		 * were */
		if (gs_job_kind_changes_installation (job->kind))
			update_live_results (state, patch, msg->job.key, facts->install->presence, &before);
		else
			keep_live_results_current (state, patch, &before);
	} else {
		/* the lookup below applies the operation to the live results;
		 * until then they hold what they held, but an uninstall
		 * leaves them at once */
		if (job->kind == GS_JOB_KIND_UNINSTALL)
			update_live_results (state, patch, msg->job.key, GS_APP_STATE_UNKNOWN, &before);
		else
			keep_live_results_current (state, patch, &before);

		/* an uninstall does not know whether the app can be installed
		 * again: its state stays until a lookup tells (R7, I2) */
		op.status = GS_OP_DONE_AWAITING_FACTS;
		patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, msg->job.key, 0);
	}
	gs_job_record_set_op (job, msg->job.key, &op);
	set_or_remove_job (patch, g_steal_pointer (&job));

	requests_invalidated (state, patch, msg->job.key);
	rerun_stale_requests (state, patch, 1u << GS_REQUEST_LOAD);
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

/* The last change request when an operation job of @source ended whose
 * operation started, or 0 */
static guint
patch_lookup_op_end (const GsPatch *patch,
		     const GsState *state,
		     GsSourceId     source)
{
	gpointer value;

	if (g_hash_table_lookup_extended (patch->op_ends, GUINT_TO_POINTER (source), NULL, &value))
		return GPOINTER_TO_UINT (value);
	return GPOINTER_TO_UINT (g_hash_table_lookup (state->op_ends, GUINT_TO_POINTER (source)));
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

	/* the views learn how it ended from the commit, as the job may be
	 * gone from the table by then */
	if (patch->ended == NULL)
		patch->ended = g_ptr_array_new_with_free_func ((GDestroyNotify) gs_job_end_free);
	g_ptr_array_add (patch->ended, gs_job_end_new (old, msg->job.outcome, msg->job.error,
						      msg->job.plugin_job));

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

		if (op.status == GS_OP_PENDING) {
			op.status = GS_OP_FAILED;
			gs_job_record_set_op (job, key, &op);
			continue;
		}
		if (op.status != GS_OP_RUNNING)
			continue;
		op.status = GS_OP_DONE_AWAITING_FACTS;
		gs_job_record_set_op (job, key, &op);
		patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, key, 0);
		requests_invalidated (state, patch, key);
		patch_bump_gens (patch, state, source, GS_SOURCE_CHANGED_INSTALL);
	}
	/* as after an operation which reported no presence (reduce_job_op_done()) */
	keep_live_results_current (state, patch, &before);

	/* the plugin may report the change the job made after the job ended:
	 * a report of a change requested by its end is the job's
	 * (change_is_own()) */
	if (job_has_started_op (job) && msg->job.serial > patch_lookup_op_end (patch, state, source))
		g_hash_table_replace (patch->op_ends, GUINT_TO_POINTER (source), GUINT_TO_POINTER (msg->job.serial));
	set_or_remove_job (patch, job);
	rerun_stale_requests (state, patch, 1u << GS_REQUEST_LOAD);
}

/* A change requested after a check for updates started is the check's;
 * so, conservatively, is one requested before it and reported after */
static void
reduce_refresh_started (const GsState *state,
			GsPatch       *patch)
{
	GHashTableIter iter;
	gpointer source;

	g_hash_table_iter_init (&iter, state->op_ends);
	while (g_hash_table_iter_next (&iter, &source, NULL))
		g_hash_table_replace (patch->op_ends, source, NULL);
	g_hash_table_iter_init (&iter, patch->op_ends);
	while (g_hash_table_iter_next (&iter, &source, NULL))
		g_hash_table_iter_replace (&iter, NULL);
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

/* The window was shown or hidden: a hidden one drops the result sets no
 * view watches (request_kind_keeps()), and with them the objects of their
 * keys (gs_store_flush()) */
static void
reduce_shown (const GsState *state,
	      const GsMsg   *msg,
	      GsPatch       *patch)
{
	if (msg->shown.shown == patch_get_shown (patch, state))
		return;
	patch->shown = msg->shown.shown;
	patch->prune = TRUE;
}

/* Adds the keys @request names to @named: a result set's keys, the key of
 * a need, the subject of a load */
static void
add_request_keys (const GsRequest *request,
		  GHashTable      *named)
{
	GPtrArray *keys;

	switch (request->kind) {
	case GS_REQUEST_QUERY:
		keys = (request->candidates != NULL) ? request->candidates : request->keys;
		for (guint i = 0; keys != NULL && i < keys->len; i++)
			g_hash_table_add (named, g_ptr_array_index (keys, i));
		break;
	case GS_REQUEST_NEED:
		g_hash_table_add (named, request->key);
		break;
	case GS_REQUEST_LOAD:
		if (request->subject != NULL)
			g_hash_table_add (named, request->subject);
		break;
	default:
		g_assert_not_reached ();
	}
}

/* Drops the records of the keys the store found nothing to name while no
 * window is shown (gs_store_flush()): unless a request, a job or a
 * downloaded upgrade names one by now, or this batch wrote it. A list
 * makes the record again, with the facts it posts with its result, once a
 * view shows it. */
static void
reduce_forget (const GsState *state,
	       const GsMsg   *msg,
	       GsPatch       *patch)
{
	g_autoptr(GHashTable) named = NULL;

	if (patch_get_shown (patch, state))
		return;

	named = g_hash_table_new (g_direct_hash, g_direct_equal);
	for (GsRequestKind kind = 0; kind < GS_REQUEST_KIND_LAST; kind++) {
		g_autoptr(GPtrArray) requests = patch_collect_requests (state, patch, kind);

		for (guint i = 0; i < requests->len; i++)
			add_request_keys (g_ptr_array_index (requests, i), named);
	}

	for (guint i = 0; i < msg->forget.keys->len; i++) {
		GRefString *key = g_ptr_array_index (msg->forget.keys, i);

		if (g_hash_table_contains (named, key) ||
		    g_hash_table_contains (patch->records, key) ||
		    g_hash_table_contains (state->upgrades, key) ||
		    g_hash_table_contains (patch->upgrades, key) ||
		    patch_lookup_job_for_key (patch, state, key, NULL) != NULL ||
		    gs_state_lookup_record (state, key) == NULL)
			continue;
		g_hash_table_add (patch->forget, g_ref_string_acquire (key));
	}
}

/* ------------------------------------------------------------------------ */
/* requests in the patch (ARCHITECTURE.md, 6.7) */

static const GsRequest *
patch_lookup_request (const GsPatch *patch,
		      const GsState *state,
		      GsRequestKind  kind,
		      const gchar   *key)
{
	const GsRequest *request = g_hash_table_lookup (patch->requests[kind], key);

	if (request == &request_removed)
		return NULL;
	return (request != NULL) ? request : state_lookup_request (state, kind, key);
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
	GsRequest *request = g_hash_table_lookup (patch->requests[kind], key);
	const GsRequest *old;

	if (request != NULL && request != &request_removed)
		return request;
	old = (request == NULL) ? state_lookup_request (state, kind, key) : NULL;
	request = (old != NULL) ? request_copy (old) : request_new (kind, key);
	g_hash_table_replace (patch->requests[kind], g_ref_string_acquire (key), request);
	return request;
}

/* The patch removes the request of @kind and @key */
static void
patch_remove_request (GsPatch       *patch,
		      GsRequestKind  kind,
		      GRefString    *key)
{
	g_hash_table_replace (patch->requests[kind], g_ref_string_acquire (key), &request_removed);
}

/* The command the batch asked for for @request, if any: what asks for it
 * again in the same batch merges into it */
static GsCommand *
patch_find_asked (const GsPatch   *patch,
		  const GsRequest *request)
{
	return g_hash_table_lookup (patch->asked[request->kind], request->key);
}

/* @command, which the batch asks for for @request, is the one
 * patch_find_asked() finds until the commit */
static void
patch_add_asked (GsPatch         *patch,
		 const GsRequest *request,
		 GsCommand       *command)
{
	g_ptr_array_add (patch->commands, command);
	g_hash_table_replace (patch->asked[request->kind], g_ref_string_acquire (request->key), command);
}

/* The requests of @kind, as the patch leaves them; the caller may edit
 * each once it read it. Each kind has a table of its own, so that a pass
 * over the queries or the loads never walks the needs. */
static GPtrArray *
patch_collect_requests (const GsState *state,
			const GsPatch *patch,
			GsRequestKind  kind)
{
	GPtrArray *requests = g_ptr_array_new ();
	GHashTableIter iter;
	gpointer key, value;

	g_hash_table_iter_init (&iter, state->requests[kind]);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		if (!g_hash_table_contains (patch->requests[kind], key))
			g_ptr_array_add (requests, value);
	}
	g_hash_table_iter_init (&iter, patch->requests[kind]);
	while (g_hash_table_iter_next (&iter, NULL, &value)) {
		if (value != &request_removed)
			g_ptr_array_add (requests, value);
	}
	return requests;
}

static gint
compare_use (gconstpointer a,
	     gconstpointer b)
{
	const GsRequest *ra = *(const GsRequest * const *) a;
	const GsRequest *rb = *(const GsRequest * const *) b;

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
	for (GsRequestKind kind = 0; kind < GS_REQUEST_KIND_LAST; kind++) {
		g_autoptr(GPtrArray) all = patch_collect_requests (state, patch, kind);
		g_autoptr(GPtrArray) prunable = g_ptr_array_new ();
		guint keeps = request_kind_keeps (kind, patch_get_shown (patch, state));

		for (guint i = 0; i < all->len; i++) {
			if (request_is_prunable (g_ptr_array_index (all, i)))
				g_ptr_array_add (prunable, g_ptr_array_index (all, i));
		}
		/* only what it keeps needs an order */
		if (keeps > 0)
			g_ptr_array_sort (prunable, compare_use);
		for (guint i = 0; i + keeps < prunable->len; i++) {
			const GsRequest *request = g_ptr_array_index (prunable, i);

			patch_remove_request (patch, kind, request->key);
		}
	}
}

/* ------------------------------------------------------------------------ */
/* needs (ARCHITECTURE.md, 6.6) */

/* The refines which run for @entry, an unpublished copy, to change: a copy
 * shares the arrays of the entry it copies until it changes one */
static GArray *
need_entry_edit_running (GsNeedEntry *entry)
{
	GArray *running;

	if (entry->owns_running)
		return entry->running;
	running = g_array_copy (entry->running);
	g_array_unref (entry->running);
	entry->running = running;
	entry->owns_running = TRUE;
	return running;
}

/* The needs views watch of @entry, an unpublished copy, to change, as
 * need_entry_edit_running() */
static GArray *
need_entry_edit_watches (GsNeedEntry *entry)
{
	GArray *watches;

	if (entry->owns_watches)
		return entry->watches;
	watches = g_array_copy (entry->watches);
	g_array_unref (entry->watches);
	entry->watches = watches;
	entry->owns_watches = TRUE;
	return watches;
}

static guint64
patch_next_need_serial (GsPatch       *patch,
			const GsState *state)
{
	guint64 serial = (patch->next_need_serial != 0) ? patch->next_need_serial : state->next_need_serial;

	patch->next_need_serial = serial + 1;
	return serial;
}

/* The fields @record has, read at @current */
static GsPluginRefineRequireFlags
need_record_has (const GsAppRecord *record,
		 const GsGens      *current)
{
	if (record == NULL || record->meta->gen < current->meta)
		return 0;
	return record->have;
}

/* Whether a refine read @flags of @entry's key since it was last stale */
static gboolean
need_entry_covers (const GsNeedEntry          *entry,
		   GsPluginRefineRequireFlags  flags)
{
	return entry != NULL && !entry->stale && (entry->answered & flags) == flags;
}

/* Whether @refine, of @entry, reads what the sources hold at @sums, and
 * no operation on the key ended since it was asked for */
static gboolean
need_refine_is_current (const GsNeedRefine *refine,
			const GsNeedEntry  *entry,
			const GsGens       *sums)
{
	return refine->sums.meta >= sums->meta && refine->serial_at == entry->serial;
}

/* Whether a refine of @entry runs which reads @flags; with @sums, only
 * one which reads what the sources hold at @sums counts */
static gboolean
need_refine_runs_for (const GsNeedEntry          *entry,
		      GsPluginRefineRequireFlags  flags,
		      const GsGens               *sums)
{
	for (guint i = 0; entry != NULL && i < entry->running->len; i++) {
		const GsNeedRefine *refine = &g_array_index (entry->running, GsNeedRefine, i);

		if (sums != NULL && !need_refine_is_current (refine, entry, sums))
			continue;
		if ((refine->flags & flags) == flags)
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
 * to it (6.6). The refine runs after the commit, so it reads what the
 * sources hold as the patch leaves them. */
static void
patch_add_need_refine (GsPatch                    *patch,
		       const GsState              *state,
		       GsNeedEntry                *entry,
		       GsPluginRefineRequireFlags  flags,
		       const GsGens               *sums)
{
	GsCommand *command = patch_find_asked (patch, entry);
	GsNeedRefine added = { 0, };
	guint pos;

	if (command != NULL && need_entry_find_refine (entry, command->need_serial, &pos)) {
		GsNeedRefine *refine = &g_array_index (need_entry_edit_running (entry), GsNeedRefine, pos);

		command->flags |= flags;
		refine->flags = command->flags;
		refine->sums = *sums;
		refine->serial_at = entry->serial;
		return;
	}

	added.serial = patch_next_need_serial (patch, state);
	added.flags = flags;
	added.sums = *sums;
	added.serial_at = entry->serial;
	g_array_append_val (need_entry_edit_running (entry), added);

	command = g_new0 (GsCommand, 1);
	command->type = GS_COMMAND_REFINE;
	command->key = g_ref_string_acquire (entry->key);
	command->flags = flags;
	command->need_serial = added.serial;
	patch_add_asked (patch, entry, command);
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
	  gboolean                    watched)
{
	const GsAppRecord *record = gs_patch_lookup_record (patch, state, key);
	GsSourceId source = (record != NULL) ? record->source : 0;
	const GsNeedEntry *old = patch_lookup_request (patch, state, GS_REQUEST_NEED, key);
	GsPluginRefineRequireFlags have;
	GsNeedEntry *entry;
	GsGens current;
	GsGens sums;

	if (need_entry_covers (old, flags))
		return;
	if (watched && old != NULL && (old->failed_fields & flags) != 0)
		return;

	/* the record and the refines have them between them: read now, as
	 * far as the status says */
	gs_patch_get_gens (patch, state, source, &current);
	have = need_record_has (record, &current);
	if (old != NULL && !old->stale)
		have |= old->answered;
	if ((flags & ~have) == 0) {
		need_entry_answer (patch_edit_request (patch, state, GS_REQUEST_NEED, key), flags);
		return;
	}

	patch_sum_gens (patch, state, &sums);
	if (need_refine_runs_for (old, flags, &sums))
		return;
	if (watched && need_refine_runs_for (old, flags, NULL))
		return;

	entry = patch_edit_request (patch, state, GS_REQUEST_NEED, key);
	patch_add_need_refine (patch, state, entry, flags, &sums);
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

		need_ask (state, patch, key, watch->flags, TRUE);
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
	g_array_remove_index (need_entry_edit_running (entry), pos);
	patch_sum_gens (patch, state, &sums);

	if (!msg->need.ok) {
		/* a refine which failed, or was cancelled, is not asked for
		 * again by a watch until the fields go stale */
		entry->failed_fields |= refine.flags & ~(entry->stale ? 0 : entry->answered);
	} else {
		entry->ever |= refine.flags;
		if (need_refine_is_current (&refine, entry, &sums))
			need_entry_answer (entry, refine.flags);
	}

	/* a watched need which went stale while the refine ran, or which
	 * waited for it, is asked for again now */
	if (entry->watches->len > 0) {
		need_run_watches (state, patch, msg->need.key);
		return;
	}
	patch->prune = TRUE;
}

/* What @entry, the patch's, read went stale: the metadata changed, or an
 * operation on the key ended. A refine the patch asks for still reads what
 * the patch leaves, as it runs after the commit. */
static void
need_go_stale (const GsState *state,
	       GsPatch       *patch,
	       GsNeedEntry   *entry,
	       const GsGens  *sums)
{
	GsCommand *command = patch_find_asked (patch, entry);
	guint pos;

	entry->stale = TRUE;
	entry->failed_fields = 0;
	if (command != NULL && need_entry_find_refine (entry, command->need_serial, &pos)) {
		GsNeedRefine *refine = &g_array_index (need_entry_edit_running (entry), GsNeedRefine, pos);

		refine->sums = *sums;
		refine->serial_at = entry->serial;
	}
	need_run_watches (state, patch, entry->key);
}

/* The watch of @entry the need of @msg names, if any */
static gboolean
need_entry_find_watch (const GsNeedEntry *entry,
		       const GsMsg       *msg,
		       guint             *out_pos)
{
	for (guint i = 0; i < entry->watches->len; i++) {
		const GsNeedWatch *watch = &g_array_index (entry->watches, GsNeedWatch, i);

		if (watch->flags != msg->need.flags)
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
		g_array_index (need_entry_edit_watches (entry), GsNeedWatch, pos).n_watchers++;
	} else {
		GsNeedWatch watch = { msg->need.flags, 1 };

		g_array_append_val (need_entry_edit_watches (entry), watch);
	}
	need_ask (state, patch, msg->need.key, msg->need.flags, FALSE);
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
	watch = &g_array_index (need_entry_edit_watches (entry), GsNeedWatch, pos);
	if (--watch->n_watchers == 0)
		g_array_remove_index (entry->watches, pos);
	patch->prune = TRUE;
}

static void
reduce_need (const GsState *state,
	     const GsMsg   *msg,
	     GsPatch       *patch)
{
	switch (msg->need.op) {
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

/* Whether an operation on @key ended and waits for its facts */
static gboolean
key_awaits_facts (const GsState *state,
		  const GsPatch *patch,
		  GRefString    *key)
{
	GHashTableIter iter;
	gpointer id;

	g_hash_table_iter_init (&iter, state->jobs);
	while (g_hash_table_iter_next (&iter, &id, NULL)) {
		const GsJobRecord *job = patch_lookup_job (patch, state, *(guint64 *) id);
		const GsOpState *op = (job != NULL) ? gs_job_record_get_op (job, key) : NULL;

		if (op != NULL && op->status == GS_OP_DONE_AWAITING_FACTS)
			return TRUE;
	}
	return FALSE;
}

/* Whether @facts found @old's update installed while the list of updates
 * names the key, and they cannot know better than the list: neither an
 * operation's, nor an operation job's lookup at its end (it reports what
 * the job did, also one the store did not observe), nor the lookup which
 * settles an operation, nor the list of updates itself. A lookup the store
 * asked for and the other lists (the installed apps) do not know whether
 * an update is available. */
static gboolean
lookup_cannot_refute_update (const GsState     *state,
			     const GsPatch     *patch,
			     const GsAppFacts  *facts,
			     const GsAppRecord *old)
{
	const GsResultSet *updates;

	if (facts->install == NULL ||
	    facts->install->provenance == GS_PROVENANCE_OPERATION ||
	    (facts->install->provenance == GS_PROVENANCE_LOOKUP && !facts->install->update_unknown) ||
	    facts->install->from_update_list ||
	    facts->install->presence != GS_APP_STATE_INSTALLED ||
	    old == NULL || old->install == NULL ||
	    (old->install->presence != GS_APP_STATE_UPDATABLE &&
	     old->install->presence != GS_APP_STATE_UPDATABLE_LIVE))
		return FALSE;
	updates = patch_lookup_request (patch, state, GS_REQUEST_QUERY, GS_QUERY_FOR_UPDATE);
	return updates != NULL && updates->loaded && g_ptr_array_find (updates->keys, facts->key, NULL) &&
	       !key_awaits_facts (state, patch, facts->key);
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
		g_autoptr(GsAppRecord) merged = NULL;

		/* only an operation and the list of updates know whether an
		 * update is available (5.3): while the list names the key, a
		 * lookup the store asked for or another list leaves the update
		 * as it is, and the list decides, as upstream's refines and
		 * lists leave an app's update state to its list of updates. A
		 * key which leaves the list is looked up again, and then this
		 * does not hold. */
		if (lookup_cannot_refute_update (state, patch, facts, old)) {
			GsAppFacts without_install = *facts;

			without_install.install = NULL;
			merged = gs_app_record_merge (old, &without_install, &current);
		} else {
			merged = gs_app_record_merge (old, facts, &current);
		}

		/* only facts read after the operation settle it: older ones
		 * are dropped by the merge too */
		if (facts->install != NULL && facts->install->gen >= current.install)
			settle_awaiting_ops (state, facts, patch);
		/* a distro upgrade its list reports updatable is downloaded,
		 * also by a previous run of the application (8.4); unless the
		 * record keeps another presence, as after a reset */
		if (msg->facts.upgrades &&
		    facts->install != NULL && facts->install->presence == GS_APP_STATE_UPDATABLE &&
		    merged->install != NULL && merged->install->presence == GS_APP_STATE_UPDATABLE)
			patch_set_upgrade_downloaded (patch, state, facts->key, TRUE);
		if (merged == old)
			continue;

		/* a looked-up presence keeps the kept results live too, as an
		 * operation does: the end of an operation job which the store
		 * did not observe looks its apps up */
		if (merged->install != NULL &&
		    merged->install->provenance != GS_PROVENANCE_CARRIED &&
		    (old == NULL || old->install != merged->install))
			update_live_results (state, patch, facts->key, merged->install->presence, NULL);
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

/* Whether @a and @b hold the same keys, in any order */
static gboolean
same_key_set (GPtrArray *a,
	      GPtrArray *b)
{
	g_autoptr(GHashTable) set = NULL;

	if (a == b)
		return TRUE;
	if (a->len != b->len)
		return FALSE;
	set = key_set (a);
	for (guint i = 0; i < b->len; i++) {
		if (!g_hash_table_contains (set, g_ptr_array_index (b, i)))
			return FALSE;
	}
	return TRUE;
}

/* The updates changed: a downloaded distro upgrade may lack what the new
 * updates bring, so it is available to be downloaded again (ARCHITECTURE.md,
 * 8.4), as an operation would report. One on which a job runs is left to
 * the job's end. The plugin's object is told too (GS_COMMAND_RESET_UPGRADE):
 * a plugin which recovers the object's state after a failed or cancelled
 * download would otherwise recover the stale download, and a lookup would
 * read it. */
static void
invalidate_downloaded_upgrades (const GsState *state,
				GsPatch       *patch)
{
	g_autoptr(GPtrArray) upgrades = NULL;
	GHashTableIter iter;
	gpointer key, value;

	if (g_hash_table_size (state->upgrades) == 0 && g_hash_table_size (patch->upgrades) == 0)
		return;

	/* collected first: the resets change the patch's marks */
	upgrades = g_ptr_array_new_with_free_func ((GDestroyNotify) g_ref_string_release);
	g_hash_table_iter_init (&iter, state->upgrades);
	while (g_hash_table_iter_next (&iter, &key, NULL)) {
		if (patch_upgrade_is_downloaded (patch, state, key))
			g_ptr_array_add (upgrades, g_ref_string_acquire (key));
	}
	g_hash_table_iter_init (&iter, patch->upgrades);
	while (g_hash_table_iter_next (&iter, &key, &value)) {
		if (GPOINTER_TO_INT (value) && !g_hash_table_contains (state->upgrades, key))
			g_ptr_array_add (upgrades, g_ref_string_acquire (key));
	}

	for (guint i = 0; i < upgrades->len; i++) {
		GRefString *upgrade = g_ptr_array_index (upgrades, i);
		const GsAppRecord *record = gs_patch_lookup_record (patch, state, upgrade);
		g_autoptr(GsAppRecord) old = NULL;
		GsGens gens;

		if (patch_lookup_job_for_key (patch, state, upgrade, NULL) != NULL)
			continue;
		patch_set_upgrade_downloaded (patch, state, upgrade, FALSE);
		patch_add_command (patch, GS_COMMAND_RESET_UPGRADE, upgrade, 0);
		if (record == NULL || record->install == NULL)
			continue;

		/* kept: the report replaces it in the patch */
		old = gs_app_record_ref ((GsAppRecord *) record);
		gs_patch_get_gens (patch, state, old->source, &gens);
		patch_report_install (state, patch, old, upgrade, old->kind, old->source,
				      old->install, GS_APP_STATE_AVAILABLE, &gens);
	}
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
			patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, key, 0);
	}
	for (guint i = 0; i < old->keys->len; i++) {
		GRefString *key = g_ptr_array_index (old->keys, i);

		if (!g_hash_table_contains (new_set, key))
			patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, key, 0);
	}
}

/* The live results, which operations and lookups keep up to date */
static gboolean
result_is_live (const gchar *query)
{
	return g_str_equal (query, GS_QUERY_INSTALLED) || g_str_equal (query, GS_QUERY_FOR_UPDATE);
}

static gboolean
record_is_installed (const GsAppRecord *record)
{
	return record != NULL && record->install != NULL &&
	       gs_app_state_is_installed (record->install->presence);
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

/* The keys @result lists with the duplicates the records prefer now, or
 * %NULL if those are its keys */
static GPtrArray *
result_choose_duplicates (const GsState     *state,
			  const GsPatch     *patch,
			  const GsResultSet *result)
{
	g_autoptr(GPtrArray) keys = NULL;

	if (result->alternates == NULL)
		return NULL;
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
	return g_steal_pointer (&keys);
}

/* The install state of @key changed: the results which list one of its
 * duplicates list the one the records prefer now, without a load (9.1) */
static void
rechoose_duplicates_of (const GsState *state,
			GsPatch       *patch,
			GRefString    *key)
{
	g_autoptr(GPtrArray) results = patch_collect_requests (state, patch, GS_REQUEST_QUERY);

	for (guint i = 0; i < results->len; i++) {
		const GsResultSet *old = g_ptr_array_index (results, i);
		g_autoptr(GPtrArray) keys = NULL;
		GsResultSet *result;

		if (old->alternates == NULL || !g_hash_table_contains (old->alternates, key))
			continue;
		keys = result_choose_duplicates (state, patch, old);
		if (keys == NULL)
			continue;
		/* not a use: a change is not a reason to keep a result */
		result = patch_edit_request (patch, state, GS_REQUEST_QUERY, old->key);
		g_ptr_array_unref (result->keys);
		result->keys = g_steal_pointer (&keys);
	}
}

static guint64
patch_take_use (GsPatch       *patch,
		const GsState *state)
{
	guint64 use = (patch->next_use != 0) ? patch->next_use : state->next_use;

	patch->next_use = use + 1;
	return use;
}

/* @request, the patch's, is used now: by a view, or by what runs for it.
 * A change is not a use, and no reason to keep it. */
static void
request_use (GsPatch       *patch,
	     const GsState *state,
	     GsRequest     *request)
{
	request->last_used = patch_take_use (patch, state);
}

/* The highest priority a view watches @request with */
static GsQueryPriority
request_get_priority (const GsRequest *request)
{
	for (gint i = GS_QUERY_PRIORITY_LAST - 1; i > 0; i--) {
		if (request->n_watchers[i] > 0)
			return (GsQueryPriority) i;
	}
	return GS_QUERY_PRIORITY_BACKGROUND;
}

/* Asks for a command of @type for @request at @priority: once per batch,
 * at the highest priority the batch asks for it with */
static void
patch_ask (GsPatch         *patch,
	   const GsRequest *request,
	   GsCommandType    type,
	   GsQueryPriority  priority)
{
	GsCommand *command = patch_find_asked (patch, request);

	if (command != NULL && command->type == type) {
		command->query_priority = MAX (command->query_priority, priority);
		return;
	}
	command = g_new0 (GsCommand, 1);
	command->type = type;
	command->key = g_ref_string_acquire (request->key);
	command->query_priority = priority;
	patch_add_asked (patch, request, command);
}

/* Asks for an answer to @request, the patch's, at the highest priority a
 * view watches it with */
static void load_start (const GsState *state,
			GsPatch       *patch,
			GsLoad        *load);

static void
request_run (const GsState *state,
	     GsPatch       *patch,
	     GsRequest     *request)
{
	GsQueryPriority priority = request_get_priority (request);

	request->requested = TRUE;
	request->requested_priority = priority;
	request->rerun = FALSE;
	switch (request->kind) {
	case GS_REQUEST_QUERY:
		patch_ask (patch, request, GS_COMMAND_RUN_QUERY, priority);
		break;
	case GS_REQUEST_LOAD:
		load_start (state, patch, request);
		patch_ask (patch, request, GS_COMMAND_RUN_LOAD, priority);
		break;
	case GS_REQUEST_NEED:
	default:
		g_assert_not_reached ();
	}
}

/* A view watches @request, the patch's, at @priority now (9.5): it is
 * asked for if it is stale and nothing runs for it. One asked for at a
 * lower priority which has not started, as a prefetch queued behind the
 * others, is asked for again at the view's, which the runner takes out of
 * its queue. */
static void
request_watched (const GsState   *state,
		 GsPatch         *patch,
		 GsRequest       *request,
		 GsQueryPriority  priority)
{
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	if (!request_is_busy (request) && request_is_stale_at (request, &sums))
		request_run (state, patch, request);
	else if (request->kind == GS_REQUEST_QUERY && request->requested && request->n_running == 0 &&
		 priority > (GsQueryPriority) request->requested_priority)
		request_run (state, patch, request);
}

/* What ran for @request, the patch's, ended (9.5): when what it reads
 * changed while it ran, a watched request which is still stale is asked
 * for once more. A burst of changes during a run so costs one more run,
 * not one per change. @answered is whether the run answered it: then one
 * which is still stale, as one read before a change, is asked for again
 * too; one which failed is tried again only after a change. */
static void
request_ended (const GsState *state,
	       GsPatch       *patch,
	       GsRequest     *request,
	       gboolean       answered)
{
	GsGens sums;

	if (request_is_busy (request))
		return;
	patch_sum_gens (patch, state, &sums);
	if ((request->rerun || answered) && request_is_wanted (request) &&
	    request_is_stale_at (request, &sums))
		request_run (state, patch, request);
	else
		request->rerun = FALSE;
}

/* What @request, the patch's, reads changed, at the sums of the
 * generations @sums: if a view waits for it and it is stale, it is asked
 * for again, or once what runs for it ended if something does */
static void
request_changed (const GsState   *state,
		 GsPatch         *patch,
		 GsRequest       *request,
		 const GsGens    *sums)
{
	if (!request_is_wanted (request) || !request_is_stale_at (request, sums))
		return;
	if (request_is_busy (request))
		request->rerun = TRUE;
	else
		request_run (state, patch, request);
}

/* An operation on @subject ended: what the requests about it read changed,
 * whether or not a generation they read did. With %NULL, a source's
 * metadata changed: what every need read is stale, as a request which
 * reads the metadata is. A need goes stale at once; the others are asked
 * about by a rerun of the stale ones (rerun_stale_requests()). */
static void
requests_invalidated (const GsState *state,
		      GsPatch       *patch,
		      GRefString    *subject)
{
	g_autoptr(GPtrArray) requests = NULL;
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	patch->prune = TRUE;
	if (subject == NULL) {
		requests = patch_collect_requests (state, patch, GS_REQUEST_NEED);
		for (guint i = 0; i < requests->len; i++) {
			const GsRequest *old = g_ptr_array_index (requests, i);

			need_go_stale (state, patch, patch_edit_request (patch, state, GS_REQUEST_NEED, old->key), &sums);
		}
		return;
	}

	/* the need of @subject is its own key; a load names its subject */
	if (patch_lookup_request (patch, state, GS_REQUEST_NEED, subject) != NULL) {
		GsNeedEntry *entry = patch_edit_request (patch, state, GS_REQUEST_NEED, subject);

		entry->serial++;
		need_go_stale (state, patch, entry, &sums);
	}
	requests = patch_collect_requests (state, patch, GS_REQUEST_LOAD);
	for (guint i = 0; i < requests->len; i++) {
		const GsRequest *old = g_ptr_array_index (requests, i);

		if (old->subject == subject)
			patch_edit_request (patch, state, GS_REQUEST_LOAD, old->key)->serial++;
	}
}

/* What the requests of @kinds (bits 1 << GsRequestKind) read changed:
 * every watched one which is stale now is asked for again, once what runs
 * for it ended if something does */
static void
rerun_stale_requests (const GsState *state,
		      GsPatch       *patch,
		      guint          kinds)
{
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	for (GsRequestKind kind = 0; kind < GS_REQUEST_KIND_LAST; kind++) {
		g_autoptr(GPtrArray) requests = NULL;

		if ((kinds & (1u << kind)) == 0)
			continue;
		requests = patch_collect_requests (state, patch, kind);
		for (guint i = 0; i < requests->len; i++) {
			const GsRequest *old = g_ptr_array_index (requests, i);

			if (!request_is_wanted (old) || !request_is_stale_at (old, &sums))
				continue;
			if (request_is_busy (old) && old->rerun)
				continue;
			/* not a use: a change is not a reason to keep it */
			request_changed (state, patch, patch_edit_request (patch, state, kind, old->key), &sums);
		}
	}
}

/* A view does not watch @kind and @key at @priority any more. What was
 * read stays: it is what a view shows at once when it watches it again,
 * until it is asked for again. */
static void
request_unwatch (const GsState   *state,
		 GsPatch         *patch,
		 GsRequestKind    kind,
		 GRefString      *key,
		 GsQueryPriority  priority)
{
	const GsRequest *old = patch_lookup_request (patch, state, kind, key);
	GsRequest *request;

	if (old == NULL || old->n_watchers[priority] == 0)
		return;
	request = patch_edit_request (patch, state, kind, key);
	request->n_watchers[priority]--;
	request_use (patch, state, request);
	patch->prune = TRUE;
}

/* The result set of @query as the patch publishes it, created if there is
 * none, listing installed apps if @installed */
static GsResultSet *
patch_edit_result (GsPatch       *patch,
		   const GsState *state,
		   GRefString    *query,
		   gboolean       installed)
{
	gboolean known = patch_lookup_request (patch, state, GS_REQUEST_QUERY, query) != NULL;
	GsResultSet *result = patch_edit_request (patch, state, GS_REQUEST_QUERY, query);

	if (!known)
		result->installed = installed;
	return result;
}

static void
reduce_result (const GsState *state,
	       const GsMsg   *msg,
	       GsPatch       *patch)
{
	const GsResultSet *old = patch_lookup_request (patch, state, GS_REQUEST_QUERY, msg->result.query);
	g_autoptr(GPtrArray) old_updates = NULL;
	GsResultSet *result;
	gboolean out_of_date = FALSE;
	GsGens sums;

	/* a result read before the one there is not newer, and one read
	 * before a change it could not see is out of date when it arrives:
	 * the keys there stay until the load after the change (9.5) */
	patch_sum_gens (patch, state, &sums);
	if (old != NULL && old->loaded &&
	    (gens_read_before (old->deps, &msg->gens, &old->gens) ||
	     gens_read_before (old->deps, &msg->gens, &sums)))
		out_of_date = TRUE;

	if (!out_of_date && old != NULL && old->loaded &&
	    msg->result.installed && msg->gens.install > old->gens.install)
		add_lookups_for_moved_keys (patch, old, msg);
	/* the updates the user saw before, as the edit below may free @old */
	if (!out_of_date && old != NULL && old->loaded && g_str_equal (msg->result.query, GS_QUERY_FOR_UPDATE))
		old_updates = g_ptr_array_ref (old->keys);

	result = patch_edit_result (patch, state, msg->result.query, msg->result.installed);
	if (result->n_running > 0)
		result->n_running--;
	if (!out_of_date) {
		result->gens = msg->gens;
		result->installed = msg->result.installed;
		g_ptr_array_unref (result->keys);
		result->keys = g_ptr_array_ref (msg->result.keys);
		result->truncated = msg->result.truncated;
		result->size_peak = MAX (msg->result.size_peak, msg->result.keys->len);
		result->loaded = TRUE;
		result->failed = FALSE;
		g_clear_pointer (&result->alternates, g_hash_table_unref);
		g_clear_pointer (&result->candidates, g_ptr_array_unref);
		/* a result which depends on the install state is loaded
		 * again for its change anyway */
		if (msg->result.alternates != NULL && !(result->deps & GS_SOURCE_CHANGED_INSTALL)) {
			g_autoptr(GPtrArray) keys = NULL;

			result->alternates = g_hash_table_ref (msg->result.alternates);
			result->candidates = g_ptr_array_ref (msg->result.candidates);
			keys = result_choose_duplicates (state, patch, result);
			if (keys != NULL) {
				g_ptr_array_unref (result->keys);
				result->keys = g_steal_pointer (&keys);
			}
		}
	}
	if (old_updates != NULL && !same_key_set (old_updates, result->keys))
		invalidate_downloaded_upgrades (state, patch);
	request_ended (state, patch, result, TRUE);
	request_use (patch, state, result);
	patch->prune = TRUE;
}

static void
reduce_result_started (const GsState *state,
		       const GsMsg   *msg,
		       GsPatch       *patch)
{
	GsResultSet *result = patch_edit_result (patch, state, msg->result.query, msg->result.installed);

	result->n_running++;
	/* the job a GS_COMMAND_RUN_QUERY asked for, or one which does its work */
	result->requested = FALSE;
	request_use (patch, state, result);
}

static void
reduce_result_failed (const GsState *state,
		      const GsMsg   *msg,
		      GsPatch       *patch)
{
	GsResultSet *result;

	if (patch_lookup_request (patch, state, GS_REQUEST_QUERY, msg->result.query) == NULL)
		return;
	result = patch_edit_request (patch, state, GS_REQUEST_QUERY, msg->result.query);
	if (result->n_running > 0)
		result->n_running--;
	result->failed = TRUE;
	request_ended (state, patch, result, FALSE);
	request_use (patch, state, result);
	patch->prune = TRUE;
}

/* A view shows the result: it is loaded if it has no keys, or keys read
 * before a change, and no load runs (9.5). */
static void
reduce_watch (const GsState *state,
	      const GsMsg   *msg,
	      GsPatch       *patch)
{
	GsResultSet *result;

	g_return_if_fail (msg->watch.priority < GS_QUERY_PRIORITY_LAST);

	result = patch_edit_result (patch, state, msg->watch.query, msg->watch.installed);
	result->n_watchers[msg->watch.priority]++;
	request_watched (state, patch, result, msg->watch.priority);
	request_use (patch, state, result);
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
	const GsResultSet *old = patch_lookup_request (patch, state, GS_REQUEST_QUERY, query);
	g_autoptr(GPtrArray) keys = NULL;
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

	if (changes) {
		keys = g_ptr_array_new_full (old->keys->len + 1, (GDestroyNotify) g_ref_string_release);
		for (guint i = 0; i < old->keys->len; i++) {
			GRefString *k = g_ptr_array_index (old->keys, i);

			if (k != key)
				g_ptr_array_add (keys, g_ref_string_acquire (k));
		}
		if (member)
			g_ptr_array_add (keys, g_ref_string_acquire (key));
	}
	result = patch_edit_request (patch, state, GS_REQUEST_QUERY, old->key);
	if (keys != NULL) {
		g_ptr_array_unref (result->keys);
		result->keys = g_steal_pointer (&keys);
		if (g_str_equal (query, GS_QUERY_FOR_UPDATE))
			invalidate_downloaded_upgrades (state, patch);
	}
	if (current)
		result->gens.install = patch_sum_install (patch, state);
}

/* @key was found with @presence: by an operation, with @before the sums
 * of the generations before its change (GS_APP_STATE_UNKNOWN after an
 * uninstall, which does not know it), or by a lookup (@before %NULL) */
static void
update_live_results (const GsState *state,
		     GsPatch       *patch,
		     GRefString    *key,
		     GsAppState     presence,
		     const GsGens  *before)
{
	gboolean updatable = gs_app_state_is_updatable (presence);

	set_live_membership (state, patch, GS_QUERY_INSTALLED, key,
			     updatable || presence == GS_APP_STATE_INSTALLED, TRUE, before);
	/* an update found by an operation or a lookup is listed by the next load */
	set_live_membership (state, patch, GS_QUERY_FOR_UPDATE, key, updatable, FALSE, before);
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

/* Whether a change @source reports is an operation's of the application:
 * one which runs and started, not one which waits, or one whose job is not
 * settled yet; or one whose job ended after the change was requested, at
 * @serial, as a plugin reports the change from an idle after the job's
 * end, however late. A report of an unknown request, at 0, is no ended
 * operation's. */
static gboolean
change_is_own (const GsState *state,
	       const GsPatch *patch,
	       GsSourceId     source,
	       guint          serial)
{
	FindOperationData data = { source, FALSE };

	if (serial != 0 && serial <= patch_lookup_op_end (patch, state, source))
		return TRUE;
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
	const GsResultSet *old = patch_lookup_request (patch, state, GS_REQUEST_QUERY, query);
	GsGens sums;

	patch_sum_gens (patch, state, &sums);
	if (old == NULL || request_is_stale_at (old, before) || !request_is_stale_at (old, &sums))
		return;
	patch_edit_request (patch, state, GS_REQUEST_QUERY, old->key)->gens = sums;
}

static void
keep_live_results_current (const GsState *state,
			   GsPatch       *patch,
			   const GsGens  *before)
{
	keep_live_result_current (state, patch, GS_QUERY_INSTALLED, before);
	keep_live_result_current (state, patch, GS_QUERY_FOR_UPDATE, before);
}

/* The state of an app a view shows may have changed with the installation
 * of its @source, as when a repository is disabled: the keys of @source
 * which views watch are looked up, and no other, once per batch however
 * many changes it holds. A source may report one change several times in
 * a burst (PackageKit reloads twice and reports the updates changed for
 * one repository disabled): the lookups wait for the burst to settle
 * (GsCommand.settle). The runner runs one lookup of a key at a time, and
 * one more after it for the lookups asked meanwhile. A plugin's objects
 * keep the state they had until a lookup asks for it (ARCHITECTURE.md,
 * 5.3). */
static void
lookup_watched_keys_of_source (const GsState *state,
			       GsPatch       *patch,
			       GsSourceId     source)
{
	g_autoptr(GPtrArray) needs = patch_collect_requests (state, patch, GS_REQUEST_NEED);

	for (guint i = 0; i < needs->len; i++) {
		const GsNeedEntry *entry = g_ptr_array_index (needs, i);
		const GsAppRecord *record;
		GsCommand *command;

		if (entry->watches->len == 0)
			continue;
		record = gs_patch_lookup_record (patch, state, entry->key);
		if (record == NULL || record->source != source)
			continue;
		if (patch_asks_lookup (patch, entry->key))
			continue;
		command = patch_add_command (patch, GS_COMMAND_LOOKUP_STATE, entry->key, 0);
		command->settle = TRUE;
	}
}

/* A change of the installation which a source reports for an operation of
 * the application (change_is_own()) is taken as the operation's own, which
 * the reducer applied to the live results when the operation reported its
 * end (JOB_OP_DONE, or the lookup at DONE_AWAITING_FACTS): they are not
 * loaded again for it. An operation changes the installation, not the
 * catalogues: the metadata part of such a change, which a plugin's reload
 * carries as it cannot say which changed, is no change, so it neither
 * makes the needs stale nor loads a result which selects by the
 * catalogues alone. The other watched results which select by the
 * installation are loaded again. A change of metadata alone, and any
 * other change, as another program installing an app, loads every
 * watched result it makes stale; such another change of the installation
 * also looks up the watched keys of the source, which an operation's
 * change leaves to its own lookup. */
static void
reduce_source_changed (const GsState *state,
		       const GsMsg   *msg,
		       GsPatch       *patch)
{
	GsSourceChanged what = msg->source_changed.what;
	GsGens before;
	gboolean own = (what & GS_SOURCE_CHANGED_INSTALL) &&
		       change_is_own (state, patch, msg->source_changed.cause,
				      msg->source_changed.serial);

	if (own)
		what = GS_SOURCE_CHANGED_INSTALL;
	patch_sum_gens (patch, state, &before);
	patch_bump_gens (patch, state, msg->source, what);
	if (own)
		keep_live_results_current (state, patch, &before);
	rerun_stale_requests (state, patch, (1u << GS_REQUEST_QUERY) | (1u << GS_REQUEST_LOAD));
	if (what & GS_SOURCE_CHANGED_META)
		requests_invalidated (state, patch, NULL);
	if ((msg->source_changed.what & GS_SOURCE_CHANGED_INSTALL) && !own)
		lookup_watched_keys_of_source (state, patch, msg->source);
}

/* ------------------------------------------------------------------------ */
/* a view's watched loads (ARCHITECTURE.md, 9.5) */

/* @load, the patch's, starts a load now: what it reads is what the sources
 * hold as the patch leaves them. A view posts what it loads after the
 * plugins' caches reflect every change posted before, as a plugin posts a
 * change only then (5.3), so a later change makes it stale. */
static void
load_start (const GsState *state,
	    GsPatch       *patch,
	    GsLoad        *load)
{
	patch_sum_gens (patch, state, &load->started_gens);
	load->started_serial = load->serial;
	load->forced = FALSE;
}

static void
reduce_load (const GsState *state,
	     const GsMsg   *msg,
	     GsPatch       *patch)
{
	const GsLoad *old = patch_lookup_request (patch, state, GS_REQUEST_LOAD, msg->load.key);
	GsLoad *load;
	GsGens sums;

	/* what ends or leaves a load nobody added changes nothing */
	if (old == NULL &&
	    (msg->load.op == GS_LOAD_OP_UNWATCH ||
	     msg->load.op == GS_LOAD_OP_END ||
	     msg->load.op == GS_LOAD_OP_REMOVE))
		return;
	if (msg->load.op == GS_LOAD_OP_REMOVE) {
		patch_remove_request (patch, GS_REQUEST_LOAD, old->key);
		return;
	}

	load = patch_edit_request (patch, state, GS_REQUEST_LOAD, msg->load.key);
	switch (msg->load.op) {
	case GS_LOAD_OP_WATCH:
		/* a load has one view: a second watch only replaces the subject */
		load->n_watchers[GS_QUERY_PRIORITY_VISIBLE] = 1;
		load->deps = msg->load.deps;
		g_clear_pointer (&load->subject, g_ref_string_release);
		if (msg->load.subject != NULL)
			load->subject = g_ref_string_acquire (msg->load.subject);
		request_watched (state, patch, load, GS_QUERY_PRIORITY_VISIBLE);
		break;
	case GS_LOAD_OP_UNWATCH:
		load->n_watchers[GS_QUERY_PRIORITY_VISIBLE] = 0;
		break;
	case GS_LOAD_OP_INVALIDATE:
		load->serial++;
		if (msg->load.flag)
			load->forced = TRUE;
		patch_sum_gens (patch, state, &sums);
		request_changed (state, patch, load, &sums);
		break;
	case GS_LOAD_OP_END:
		/* a declined load leaves it as it was; one which loaded
		 * read what the sources held when it started */
		load->requested = FALSE;
		if (msg->load.flag) {
			load->loaded = TRUE;
			load->gens = load->started_gens;
			load->answered_serial = load->started_serial;
		}
		request_ended (state, patch, load, msg->load.flag);
		break;
	case GS_LOAD_OP_REMOVE:
	default:
		g_assert_not_reached ();
	}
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
	case GS_MSG_REFRESH_STARTED:
		reduce_refresh_started (state, patch);
		break;
	case GS_MSG_ENVIRONMENT:
		reduce_environment (state, msg, patch);
		break;
	case GS_MSG_SHOWN:
		reduce_shown (state, msg, patch);
		break;
	case GS_MSG_FORGET:
		reduce_forget (state, msg, patch);
		break;
	case GS_MSG_NEED:
		reduce_need (state, msg, patch);
		break;
	case GS_MSG_WATCH:
		reduce_watch (state, msg, patch);
		break;
	case GS_MSG_UNWATCH:
		g_return_if_fail (msg->watch.priority < GS_QUERY_PRIORITY_LAST);
		request_unwatch (state, patch, GS_REQUEST_QUERY, msg->watch.query, msg->watch.priority);
		break;
	case GS_MSG_LOAD:
		reduce_load (state, msg, patch);
		break;
	case GS_MSG_ICON_READY:
		/* nothing of the state: the commit names the key, once */
		if (g_hash_table_add (patch->icons_seen, msg->icon.key))
			g_ptr_array_add (patch->icons, g_ref_string_acquire (msg->icon.key));
		break;
	default:
		g_assert_not_reached ();
	}
}
